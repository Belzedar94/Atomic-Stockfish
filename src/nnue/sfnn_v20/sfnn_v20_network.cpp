/*
  Atomic-Stockfish, a specialized Atomic Chess engine derived from Stockfish
  Copyright (C) 2004-2026 The Stockfish developers (see AUTHORS file)

  Atomic-Stockfish is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "network.h"

#include <algorithm>
#include <cassert>
#include <istream>
#include <memory>
#include <ostream>

#include "../../bitboard.h"
#include "../../position.h"
#include "../atomic_v2/feature_transformer.h"
#include "../atomic_v2/io.h"
#include "../nnue_misc.h"
#include "../simd.h"

namespace Stockfish::Eval::NNUE::SFNNv20 {

using namespace SIMD;
namespace IO = AtomicV2::IO;

namespace {

constexpr u32 MaxDescriptionSize = 1U << 20;

constexpr auto PackusOrder        = AtomicV2::FeatureTransformer::PackusEpi16Order;
constexpr auto InversePackusOrder = AtomicV2::FeatureTransformer::InversePackusEpi16Order;

#if defined(USE_SSSE3)
// Two rows of 8-bit weights are widened and summed by one maddubs, after
// interleaving their bytes, as in varifish. Interleaving works within 128-bit
// lanes and leaves the weights in the very order that the permuted biases have,
// so the rows themselves stay in file order.
constexpr bool PermutedRows = false;

    #if defined(USE_AVX512)
        #define vec_unpacklo_8(a, b) _mm512_unpacklo_epi8(a, b)
        #define vec_unpackhi_8(a, b) _mm512_unpackhi_epi8(a, b)
        #define vec_maddubs_16(a, b) _mm512_maddubs_epi16(a, b)
        #define vec_srai_16(a, b) _mm512_srai_epi16(a, b)
        #define vec_xor(a, b) _mm512_xor_si512(a, b)
    #elif defined(USE_AVX2)
        #define vec_unpacklo_8(a, b) _mm256_unpacklo_epi8(a, b)
        #define vec_unpackhi_8(a, b) _mm256_unpackhi_epi8(a, b)
        #define vec_maddubs_16(a, b) _mm256_maddubs_epi16(a, b)
        #define vec_srai_16(a, b) _mm256_srai_epi16(a, b)
        #define vec_xor(a, b) _mm256_xor_si256(a, b)
    #else
        #define vec_unpacklo_8(a, b) _mm_unpacklo_epi8(a, b)
        #define vec_unpackhi_8(a, b) _mm_unpackhi_epi8(a, b)
        #define vec_maddubs_16(a, b) _mm_maddubs_epi16(a, b)
        #define vec_srai_16(a, b) _mm_srai_epi16(a, b)
        #define vec_xor(a, b) _mm_xor_si128(a, b)
    #endif
#else
constexpr bool PermutedRows = true;
#endif

#ifdef VECTOR
using Tiling = SIMDTiling<L1, L1, PSQTBuckets>;

// The rows are walked together, a tile at a time, too many for the hardware
// prefetcher. Past the last tile this is harmless.
inline void prefetch_next_tile([[maybe_unused]] const i8* row) {
    if constexpr (L1 / Tiling::TileHeight > 2)
        for (IndexType i = 0; i < Tiling::TileHeight; i += CacheLineSize)
            prefetch(row + Tiling::TileHeight + i);
}

// acc += or -= the tile of a row
template<bool Add>
inline void apply_row(vec_t* acc, const i8* row) {
    prefetch_next_tile(row);
    #if defined(USE_SSSE3)
    for (IndexType k = 0; k < Tiling::NumRegs; k += 2)
    {
        const vec_t w  = reinterpret_cast<const vec_t*>(row)[k / 2];
        const vec_t lo = vec_srai_16(vec_unpacklo_8(vec_zero(), w), 8);
        const vec_t hi = vec_srai_16(vec_unpackhi_8(vec_zero(), w), 8);
        acc[k]         = Add ? vec_add_16(acc[k], lo) : vec_sub_16(acc[k], lo);
        acc[k + 1]     = Add ? vec_add_16(acc[k + 1], hi) : vec_sub_16(acc[k + 1], hi);
    }
    #elif defined(USE_NEON)
    const auto* w = reinterpret_cast<const vec_i8_t*>(row);
    for (IndexType k = 0; k < Tiling::NumRegs; k += 2)
    {
        acc[k]     = Add ? vaddw_s8(acc[k], vget_low_s8(w[k / 2])) :  //
                           vsubw_s8(acc[k], vget_low_s8(w[k / 2]));
        acc[k + 1] = Add ? vaddw_high_s8(acc[k + 1], w[k / 2]) :  //
                           vsubw_high_s8(acc[k + 1], w[k / 2]);
    }
    #else
    const auto* w = reinterpret_cast<const vec_i8_t*>(row);
    for (IndexType k = 0; k < Tiling::NumRegs; ++k)
        acc[k] = Add ? vec_add_16(acc[k], vec_convert_8_16(w[k]))
                     : vec_sub_16(acc[k], vec_convert_8_16(w[k]));
    #endif
}

    #if defined(USE_SSSE3)
// acc += or -= the tiles of two rows
template<bool Add>
inline void apply_pair(vec_t* acc, const i8* row0, const i8* row1) {
    prefetch_next_tile(row0);
    prefetch_next_tile(row1);
    const vec_t ones = vec_set_16(0x0101);
    for (IndexType k = 0; k < Tiling::NumRegs; k += 2)
    {
        const vec_t w0 = reinterpret_cast<const vec_t*>(row0)[k / 2];
        const vec_t w1 = reinterpret_cast<const vec_t*>(row1)[k / 2];
        const vec_t lo = vec_maddubs_16(ones, vec_unpacklo_8(w0, w1));
        const vec_t hi = vec_maddubs_16(ones, vec_unpackhi_8(w0, w1));
        acc[k]         = Add ? vec_add_16(acc[k], lo) : vec_sub_16(acc[k], lo);
        acc[k + 1]     = Add ? vec_add_16(acc[k + 1], hi) : vec_sub_16(acc[k + 1], hi);
    }
}

// acc += the tile of one row minus that of another. Both are biased to
// unsigned, the bias cancels, and the difference cannot saturate.
inline void apply_difference(vec_t* acc, const i8* add, const i8* sub) {
    prefetch_next_tile(add);
    prefetch_next_tile(sub);
    const vec_t bias  = vec_set_16(i16(0x8080));
    const vec_t signs = vec_set_16(i16(0xFF01));  // +1, -1
    for (IndexType k = 0; k < Tiling::NumRegs; k += 2)
    {
        const vec_t a = vec_xor(reinterpret_cast<const vec_t*>(add)[k / 2], bias);
        const vec_t s = vec_xor(reinterpret_cast<const vec_t*>(sub)[k / 2], bias);
        acc[k]        = vec_add_16(acc[k], vec_maddubs_16(vec_unpacklo_8(a, s), signs));
        acc[k + 1]    = vec_add_16(acc[k + 1], vec_maddubs_16(vec_unpackhi_8(a, s), signs));
    }
}
    #endif

template<bool Add>
inline void apply_rows(vec_t* acc, const i8* weights, const IndexType* it, const IndexType* end) {
    #if defined(USE_SSSE3)
    for (; end - it >= 2; it += 2)
        apply_pair<Add>(acc, &weights[usize(it[0]) * L1], &weights[usize(it[1]) * L1]);
    #endif
    for (; it != end; ++it)
        apply_row<Add>(acc, &weights[usize(*it) * L1]);
}
#endif

// target = source - removed rows + added rows
void apply(const i8*                  weights,
           const std::array<i16, L1>& source,
           std::array<i16, L1>&       target,
           const IndexList&           removed,
           const IndexList&           added) noexcept {
#ifdef VECTOR
    vec_t acc[Tiling::NumRegs];

    for (IndexType tile = 0; tile < L1; tile += Tiling::TileHeight)
    {
        const auto* from = reinterpret_cast<const vec_t*>(&source[tile]);
        auto*       to   = reinterpret_cast<vec_t*>(&target[tile]);

        for (IndexType k = 0; k < Tiling::NumRegs; ++k)
            acc[k] = from[k];

        const i8* const  rows = weights + tile;
        const IndexType *sub = removed.begin(), *add = added.begin();
    #if defined(USE_SSSE3)
        for (; sub != removed.end() && add != added.end(); ++sub, ++add)
            apply_difference(acc, &rows[usize(*add) * L1], &rows[usize(*sub) * L1]);
    #endif
        apply_rows<false>(acc, rows, sub, removed.end());
        apply_rows<true>(acc, rows, add, added.end());

        for (IndexType k = 0; k < Tiling::NumRegs; ++k)
            vec_store(&to[k], acc[k]);
    }
#else
    if (&target != &source)
        target = source;
    for (const IndexType index : removed)
        for (IndexType j = 0; j < L1; ++j)
            target[j] = i16(target[j] - weights[usize(index) * L1 + j]);
    for (const IndexType index : added)
        for (IndexType j = 0; j < L1; ++j)
            target[j] = i16(target[j] + weights[usize(index) * L1 + j]);
#endif
}

Bitboard changed_squares(const std::array<Piece, SQUARE_NB>& a,
                         const std::array<Piece, SQUARE_NB>& b) {
    Bitboard changed = 0;
#if defined(USE_AVX2)
    static_assert(sizeof(Piece) == 1);
    for (int i = 0; i < 64; i += 32)
    {
        const __m256i same =
          _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(&a[i])),
                            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&b[i])));
        changed |= Bitboard(~u32(_mm256_movemask_epi8(same))) << i;
    }
#else
    for (Square s = SQ_A1; s <= SQ_H8; ++s)
        changed |= Bitboard(a[s] != b[s]) << s;
#endif
    return changed;
}

// The raw layer stack of a position: by its number of pieces, which sides have
// a queen, whether its pawns stand on both halves of the board, one or none, and
// whether a side has two pieces other than pawns and the king.
usize raw_layer_stack(const Position& pos) {
    constexpr Bitboard QueenSide = FileABB | FileBBB | FileCBB | FileDBB;

    const Color    us      = pos.side_to_move();
    const Bitboard pawns   = pos.pieces(PAWN);
    const Bitboard pieces  = pos.pieces() ^ pos.pieces(PAWN, KING);
    const usize    count   = std::clamp(popcount(pos.pieces()), 1, 32);
    const usize    queens  = 2 * bool(pos.pieces(us, QUEEN)) + bool(pos.pieces(~us, QUEEN));
    const usize    layout  = !(pawns & QueenSide) + !(pawns & ~QueenSide);
    const bool     several = more_than_one(pieces & pos.pieces(WHITE))
                      || more_than_one(pieces & pos.pieces(BLACK));

    return (((count - 1) / 4 * 4 + queens) * 3 + layout) * 2 + several;
}

}  // namespace

// ---------------------------------------------------------------------------
// Accumulators

void AccumulatorCaches::clear(const Network& network) {
    for (auto& block : entries)
        for (auto& square : block)
            for (auto& entry : square)
            {
                entry.accumulation = network.biases;
                entry.pieces.fill(NO_PIECE);
                entry.pieceBB = 0;
            }
}

void AccumulatorStack::reset() noexcept {
    accumulators[0].computed.fill(false);
    size = 1;
}

DirtyPiece& AccumulatorStack::push() noexcept {
    assert(size < MaxSize);
    auto& state = accumulators[size++];
    state.computed.fill(false);
    state.hasDelta = false;
    return state.dirtyPiece;
}

void AccumulatorStack::pop() noexcept {
    assert(size > 1);
    --size;
}

// Most positions of a search are never evaluated, so what a move changed is only
// worked out here, undoing moves from the current position as far as needed.
void AccumulatorStack::prepare_deltas(const Position& pos) noexcept {
    bool missing = false;
    auto walk    = [&](auto&& visit) {
        std::array<bool, COLOR_NB> done{};
        for (usize i = size - 1; i > 0; --i)
        {
            auto& state = accumulators[i];
            for (Color c : {WHITE, BLACK})
                done[c] |= state.computed[c];
            if ((done[WHITE] && done[BLACK]) || !visit(state))
                return;
            for (Color c : {WHITE, BLACK})
                done[c] |= requires_refresh(state.dirtyPiece, state.delta, c);
        }
    };

    walk([&](const AccumulatorState& state) {
        missing = !state.hasDelta;
        return !missing;
    });
    if (!missing)
        return;

    MoveBoard board(pos);
    walk([&](AccumulatorState& state) {
        if (state.hasDelta)
            board.undo(state.dirtyPiece);
        else
            board.undo(state.dirtyPiece, state.delta);
        state.hasDelta = true;
        return true;
    });
}

void AccumulatorStack::evaluate(const Position&    pos,
                                const Network&     network,
                                AccumulatorCaches& caches) noexcept {
    prepare_deltas(pos);
    evaluate_side(WHITE, pos, network, caches);
    evaluate_side(BLACK, pos, network, caches);
}

void AccumulatorStack::evaluate_side(Color              perspective,
                                     const Position&    pos,
                                     const Network&     network,
                                     AccumulatorCaches& caches) noexcept {
    const Square    ksq     = pos.square<KING>(perspective);
    const IndexType block   = psq_block(pos, perspective);
    const i8*       weights = network.weights.data();

    usize base = size - 1;
    while (base > 0 && !accumulators[base].computed[perspective]
           && !requires_refresh(accumulators[base].dirtyPiece, accumulators[base].delta,
                                perspective))
        --base;

    if (accumulators[base].computed[perspective])
    {
        for (usize i = base + 1; i < size; ++i)
        {
            auto&     state = accumulators[i];
            IndexList removed, added;
            append_changed(perspective, ksq, block, state.dirtyPiece, state.delta, removed, added,
                           weights);
            apply(weights, accumulators[i - 1].accumulation[perspective],
                  state.accumulation[perspective], removed, added);
            state.computed[perspective] = true;
        }
        return;
    }

    // Refresh: bring the cached piece-squares up to date, then add the threats
    // and the pawn pairs on top.
    auto&     entry = caches.entries[block][ksq][perspective];
    auto&     last  = accumulators[size - 1];
    IndexList removed, added, active;

    auto prefetched = [&](IndexType index) {
        prefetch(&weights[usize(index) * L1]);
        return index;
    };

    const auto     pieces  = pieces_of(pos);
    const Bitboard changed = changed_squares(entry.pieces, pieces);
    for (Bitboard b = changed & entry.pieceBB; b;)
    {
        const Square s = pop_lsb(b);
        removed.push_back(prefetched(psq_index(perspective, s, entry.pieces[s], ksq, block)));
    }
    for (Bitboard b = changed & pos.pieces(); b;)
    {
        const Square s = pop_lsb(b);
        added.push_back(prefetched(psq_index(perspective, s, pos.piece_on(s), ksq, block)));
    }
    apply(weights, entry.accumulation, entry.accumulation, removed, added);
    entry.pieces  = pieces;
    entry.pieceBB = pos.pieces();

    append_active(perspective, pos, active);
    for (const IndexType index : active)
        prefetched(index);
    apply(weights, entry.accumulation, last.accumulation[perspective], IndexList{}, active);
    last.computed[perspective] = true;

    // No move after base needs a refresh, so walk back down to it: the other
    // positions of this subtree can then start from there.
    for (usize i = size - 1; i > base; --i)
    {
        const auto& state = accumulators[i];
        IndexList   gone, come;
        append_changed(perspective, ksq, block, state.dirtyPiece, state.delta, gone, come, weights);
        apply(weights, state.accumulation[perspective], accumulators[i - 1].accumulation[perspective],
              come, gone);
        accumulators[i - 1].computed[perspective] = true;
    }
}

// ---------------------------------------------------------------------------
// Evaluation

void Network::transform(const AccumulatorState& state,
                        Color                   sideToMove,
                        TransformedFeatureType* output,
                        AtomicV2::NNZInfo<L1>&  nnzInfo) const {
    const Color perspectives[2] = {sideToMove, ~sideToMove};

    for (IndexType p = 0; p < 2; ++p)
    {
        const auto&           accumulation = state.accumulation[perspectives[p]];
        const IndexType       offset       = (L1 / 2) * p;
        [[maybe_unused]] auto cursor       = nnzInfo.make_cursor(p);

#if defined(VECTOR)
        constexpr IndexType NumOutputChunks = L1 / 2 / MaxChunkSize;
        static_assert((L1 / 2) % MaxChunkSize == 0 && NumOutputChunks % 2 == 0);

        [[maybe_unused]] const vec_t   Zero  = vec_zero();
        [[maybe_unused]] const vec_t   FtMax = vec_set_16(FtMaxVal);
        [[maybe_unused]] constexpr int shift = 7;

        const auto* in0 = reinterpret_cast<const vec_t*>(&accumulation[0]);
        const auto* in1 = reinterpret_cast<const vec_t*>(&accumulation[L1 / 2]);
        auto*       out = reinterpret_cast<vec_t*>(output + offset);

        for (IndexType j = 0; j < NumOutputChunks; j += 2)
        {
            vec_t packed[2];
            for (IndexType k = 0; k < 2; ++k)
            {
                const IndexType i = (j + k) * 2;

                const vec_t acc0a = in0[i + 0];
                const vec_t acc0b = in0[i + 1];
                const vec_t acc1a = in1[i + 0];
                const vec_t acc1b = in1[i + 1];

                static_assert(FtMaxVal == 255);

    #if defined(USE_NEON)
                const uint16x8_t   mul0 = vmull_u8(vqmovun_s16(acc0a), vqmovun_s16(acc1a));
                const uint16x8_t   mul1 = vmull_u8(vqmovun_s16(acc0b), vqmovun_s16(acc1b));
                const uint8x16x2_t uzp =
                  vuzpq_u8(vreinterpretq_u8_u16(mul0), vreinterpretq_u8_u16(mul1));
                const vec_t result = reinterpret_cast<vec_t>(vshrq_n_u8(uzp.val[1], 1));
    #elif defined(USE_LSX) || defined(USE_LASX)
                const vec_t result = vec_srli_8(
                  vec_mulhi_8(vec_packus_16(acc0a, acc0b), vec_packus_16(acc1a, acc1b)), 1);
    #elif defined(__wasm__)
                const vec_t mul0 = vec_packus_16(acc0a, acc0b);
                const vec_t mul1 = vec_packus_16(acc1a, acc1b);
                const vec_t low  = wasm_u16x8_extmul_low_u8x16(mul0, mul1);
                const vec_t high = wasm_u16x8_extmul_high_u8x16(mul0, mul1);
                const vec_t result =
                  wasm_u8x16_shr(wasm_i8x16_shuffle(low, high, 1, 3, 5, 7, 9, 11, 13, 15, 17, 19,
                                                    21, 23, 25, 27, 29, 31),
                                 1);
    #else
                const vec_t sum0a = vec_slli_16(vec_max_16(vec_min_16(acc0a, FtMax), Zero), shift);
                const vec_t sum0b = vec_slli_16(vec_max_16(vec_min_16(acc0b, FtMax), Zero), shift);
                const vec_t sum1a = vec_min_16(acc1a, FtMax);
                const vec_t sum1b = vec_min_16(acc1b, FtMax);
                const vec_t result =
                  vec_packus_16(vec_mulhi_16(sum0a, sum1a), vec_mulhi_16(sum0b, sum1b));
    #endif

                packed[k] = out[j + k] = result;
            }

            cursor.record2(packed[0], packed[1]);
        }
#else
        for (IndexType j = 0; j < L1 / 2; ++j)
        {
            const int a        = std::clamp<int>(accumulation[j], 0, FtMaxVal);
            const int b        = std::clamp<int>(accumulation[j + L1 / 2], 0, FtMaxVal);
            output[offset + j] = static_cast<TransformedFeatureType>(unsigned(a * b) / 512);
        }
#endif
    }
}

RawNetworkOutput Network::evaluate_raw(const Position&    pos,
                                       AccumulatorStack&  stack,
                                       AccumulatorCaches& caches) const {
    assert(initialized());
    alignas(CacheLineSize) TransformedFeatureType transformed[L1];
    AtomicV2::NNZInfo<L1>                         nnzInfo{};

    stack.evaluate(pos, *this, caches);
    transform(stack.latest(), pos.side_to_move(), transformed, nnzInfo);
    return {0, stacks[stored[raw_layer_stack(pos)]].propagate(transformed, nnzInfo)};
}

NetworkOutput Network::evaluate(const Position&    pos,
                                AccumulatorStack&  stack,
                                AccumulatorCaches& caches) const {
    const auto [psqt, positional] = evaluate_raw(pos, stack, caches);
    return {static_cast<Value>(psqt / OutputScale), static_cast<Value>(positional / OutputScale)};
}

// With so many stacks, only the one in use is shown.
NnueEvalTrace Network::trace_evaluate(const Position&    pos,
                                      AccumulatorStack&  stack,
                                      AccumulatorCaches& caches) const {
    NnueEvalTrace trace{};
    trace.shownBuckets                   = 1;
    std::tie(trace.psqt[0], trace.positional[0]) = evaluate(pos, stack, caches);
    trace.total[0]                       = trace.psqt[0] + trace.positional[0];
    return trace;
}

// ---------------------------------------------------------------------------
// File

bool Network::probe(std::istream& stream) {
    const auto  start = stream.tellg();
    std::string header(8, 0);
    const bool  ok = bool(stream.read(header.data(), std::streamsize(header.size())));
    stream.clear();
    stream.seekg(start);
    return ok && probe(std::string_view(header));
}

bool Network::probe(std::string_view file) {
    auto u32_at = [&](usize i) {
        u32 value = 0;
        for (usize b = 0; b < 4; ++b)
            value |= u32(static_cast<unsigned char>(file[i + b])) << (8 * b);
        return value;
    };
    return file.size() >= 8 && u32_at(0) == FileVersion && u32_at(4) == NetworkHash;
}

bool Network::load(std::istream& stream, std::string& description, std::string& error) {
    storedStacks = 0;

    auto fail = [&](const char* why) {
        error = why;
        return false;
    };
    auto expect = [&](u32 value) {
        u32 read = 0;
        return IO::read_little_endian(stream, read) && read == value;
    };

    u32 length = 0;
    if (!expect(FileVersion) || !expect(NetworkHash))
        return fail("incompatible version or network hash");
    if (!IO::read_little_endian(stream, length) || length > MaxDescriptionSize)
        return fail("invalid description");
    description.resize(length);
    stream.read(description.data(), std::streamsize(length));

    u32 count = 0;
    if (!expect(LayerStackTableHash) || !expect(RawLayerStacks)
        || !IO::read_little_endian(stream, count) || count == 0 || count > RawLayerStacks)
        return fail("invalid layer stack table");
    for (u16& f : fallback)
        if (!IO::read_little_endian(stream, f) || f >= RawLayerStacks)
            return fail("invalid layer stack table");

    // The stored stacks are those that stand for themselves, in order.
    u32 found = 0;
    for (usize s = 0; s < RawLayerStacks; ++s)
        if (fallback[s] == s)
            stored[s] = u16(found++);
    if (found != count)
        return fail("inconsistent layer stack table");
    for (usize s = 0; s < RawLayerStacks; ++s)
    {
        if (fallback[fallback[s]] != fallback[s])
            return fail("inconsistent layer stack table");
        stored[s] = stored[fallback[s]];
    }

    if (!expect(FeatureTransformerHash))
        return fail("incompatible feature transformer hash");
    for (i16& bias : biases)
        IO::read_little_endian(stream, bias);
    stream.read(reinterpret_cast<char*>(weights.data()), std::streamsize(weights.size()));
    if (!stream)
        return fail("truncated feature transformer");
    AtomicV2::permute<16>(biases, PackusOrder);
    if constexpr (PermutedRows)
        AtomicV2::permute<8>(weights, PackusOrder);

    for (u32 s = 0; s < count; ++s)
        if (!expect(ArchitectureHash) || !stacks[s].read_parameters(stream))
            return fail("invalid layer stack");
    if (stream.peek() != std::istream::traits_type::eof())
        return fail("trailing bytes");

    storedStacks = count;
    return true;
}

bool Network::save(std::ostream& stream, std::string_view description) const {
    if (!initialized() || description.size() > MaxDescriptionSize)
        return false;

    auto file = std::make_unique<Network>(*this);
    AtomicV2::permute<16>(file->biases, InversePackusOrder);
    if constexpr (PermutedRows)
        AtomicV2::permute<8>(file->weights, InversePackusOrder);

    for (u32 value : {FileVersion, NetworkHash, u32(description.size())})
        IO::write_little_endian(stream, value);
    stream.write(description.data(), std::streamsize(description.size()));

    for (u32 value : {LayerStackTableHash, u32(RawLayerStacks), storedStacks})
        IO::write_little_endian(stream, value);
    for (u16 f : fallback)
        IO::write_little_endian(stream, f);

    IO::write_little_endian(stream, FeatureTransformerHash);
    for (i16 bias : file->biases)
        IO::write_little_endian(stream, bias);
    stream.write(reinterpret_cast<const char*>(file->weights.data()),
                 std::streamsize(file->weights.size()));

    for (u32 s = 0; s < storedStacks; ++s)
        if (!IO::write_little_endian(stream, ArchitectureHash)
            || !stacks[s].write_parameters(stream))
            return false;
    return bool(stream);
}

usize Network::get_content_hash() const noexcept {
    if (!initialized())
        return 0;

    usize hash = 0;
    hash_combine(hash, usize(NetworkHash));
    hash_combine(hash, get_raw_data_hash(biases));
    hash_combine(hash, get_raw_data_hash(weights));
    hash_combine(hash, get_raw_data_hash(fallback));
    for (u32 s = 0; s < storedStacks; ++s)
        hash_combine(hash, stacks[s].get_content_hash());
    return hash;
}

std::string Network::shape() const {
    return "(" + std::to_string(sizeof(Network) / (1024 * 1024)) + "MiB, ("
         + std::to_string(TotalDimensions) + ", " + std::to_string(L1) + ", "
         + std::to_string(NetworkArchitecture::FC_0_OUTPUTS) + ", "
         + std::to_string(NetworkArchitecture::FC_1_OUTPUTS) + ", 1) x "
         + std::to_string(storedStacks) + ")";
}

}  // namespace Stockfish::Eval::NNUE::SFNNv20
