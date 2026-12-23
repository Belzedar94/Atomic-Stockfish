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

#if defined(__clang__)
    #define SFNN_UNROLL_FULL _Pragma("clang loop unroll(full)")
#else
    #define SFNN_UNROLL_FULL
#endif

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

inline void prefetch_next_tile([[maybe_unused]] const i8* row) noexcept {
    #if defined(USE_PEXT) || (!defined(USE_AVX2) && defined(USE_SSE41))
    if constexpr (L1 / Tiling::TileHeight > 2)
        for (IndexType i = 0; i < Tiling::TileHeight; i += CacheLineSize)
            prefetch(row + Tiling::TileHeight + i);
    #endif
}

template<bool Add>
inline void apply_acc_tile(vec_t* acc, const i16* tilePtr) noexcept {
    const auto* col = reinterpret_cast<const vec_t*>(tilePtr);
    SFNN_UNROLL_FULL
    for (IndexType k = 0; k < Tiling::NumRegs; ++k)
        acc[k] = Add ? vec_add_16(acc[k], col[k]) : vec_sub_16(acc[k], col[k]);
}

template<bool Add>
inline void apply_row(vec_t* acc, const i8* row) noexcept {
    prefetch_next_tile(row);
    #if defined(USE_SSSE3)
    const vec_t zero = vec_zero();
    SFNN_UNROLL_FULL
    for (IndexType k = 0; k < Tiling::NumRegs; k += 2)
    {
        const vec_t w  = reinterpret_cast<const vec_t*>(row)[k / 2];
        const vec_t lo = vec_srai_16(vec_unpacklo_8(zero, w), 8);
        const vec_t hi = vec_srai_16(vec_unpackhi_8(zero, w), 8);
        acc[k]         = Add ? vec_add_16(acc[k], lo) : vec_sub_16(acc[k], lo);
        acc[k + 1]     = Add ? vec_add_16(acc[k + 1], hi) : vec_sub_16(acc[k + 1], hi);
    }
    #elif defined(USE_NEON)
    const auto* w = reinterpret_cast<const vec_i8_t*>(row);
    SFNN_UNROLL_FULL
    for (IndexType k = 0; k < Tiling::NumRegs; k += 2)
    {
        acc[k]     = Add ? vaddw_s8(acc[k], vget_low_s8(w[k / 2]))
                         : vsubw_s8(acc[k], vget_low_s8(w[k / 2]));
        acc[k + 1] = Add ? vaddw_high_s8(acc[k + 1], w[k / 2])
                         : vsubw_high_s8(acc[k + 1], w[k / 2]);
    }
    #else
    const auto* w = reinterpret_cast<const vec_i8_t*>(row);
    SFNN_UNROLL_FULL
    for (IndexType k = 0; k < Tiling::NumRegs; ++k)
        acc[k] = Add ? vec_add_16(acc[k], vec_convert_8_16(w[k]))
                     : vec_sub_16(acc[k], vec_convert_8_16(w[k]));
    #endif
}

    #if defined(USE_SSSE3)
template<bool Add>
inline void apply_pair(vec_t* acc, const i8* row0, const i8* row1) noexcept {
    prefetch_next_tile(row0);
    prefetch_next_tile(row1);
    const vec_t ones = vec_set_16(0x0101);
    SFNN_UNROLL_FULL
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

inline void apply_difference(vec_t* acc, const i8* addRow, const i8* subRow) noexcept {
    prefetch_next_tile(addRow);
    prefetch_next_tile(subRow);
    const vec_t bias  = vec_set_16(i16(0x8080));
    const vec_t signs = vec_set_16(i16(0xFF01));
    SFNN_UNROLL_FULL
    for (IndexType k = 0; k < Tiling::NumRegs; k += 2)
    {
        const vec_t a = vec_xor(reinterpret_cast<const vec_t*>(addRow)[k / 2], bias);
        const vec_t s = vec_xor(reinterpret_cast<const vec_t*>(subRow)[k / 2], bias);
        acc[k]        = vec_add_16(acc[k], vec_maddubs_16(vec_unpacklo_8(a, s), signs));
        acc[k + 1]    = vec_add_16(acc[k + 1], vec_maddubs_16(vec_unpackhi_8(a, s), signs));
    }
}

struct PairedSidePlan {
    const u16* psqBegin  = nullptr;
    usize      psqPairs  = 0;
    const i8*  bridgeA   = nullptr;
    const i8*  bridgeB   = nullptr;
    const u16* thrBegin  = nullptr;
    usize      thrPairs  = 0;
    const i8*  oddRow    = nullptr;
};

inline PairedSidePlan plan_paired_side(const u16* psq,
                                       usize      psqLen,
                                       const i8*  psqBase,
                                       const u16* thr,
                                       usize      thrLen,
                                       const i8*  thrBase) noexcept {
    PairedSidePlan plan;
    plan.psqBegin = psq;
    plan.psqPairs = psqLen / 2;

    if (psqLen & 1)
    {
        const i8* oddPsq = psqBase + usize(psq[psqLen - 1]) * L1;
        if (thrLen == 0)
        {
            plan.oddRow = oddPsq;
            return plan;
        }
        plan.bridgeA = oddPsq;
        plan.bridgeB = thrBase + usize(thr[0]) * L1;
        ++thr;
        --thrLen;
    }

    plan.thrBegin = thr;
    plan.thrPairs = thrLen / 2;
    if (thrLen & 1)
        plan.oddRow = thrBase + usize(thr[thrLen - 1]) * L1;
    return plan;
}

template<bool Add>
inline void execute_paired_plan(vec_t*                acc,
                                const PairedSidePlan& plan,
                                const i8*             psqTile,
                                const i8*             thrTile,
                                IndexType             tile) noexcept {
    for (usize p = 0; p < plan.psqPairs; ++p)
        apply_pair<Add>(acc, psqTile + usize(plan.psqBegin[2 * p]) * L1,
                        psqTile + usize(plan.psqBegin[2 * p + 1]) * L1);
    if (plan.bridgeA)
        apply_pair<Add>(acc, plan.bridgeA + tile, plan.bridgeB + tile);
    for (usize p = 0; p < plan.thrPairs; ++p)
        apply_pair<Add>(acc, thrTile + usize(plan.thrBegin[2 * p]) * L1,
                        thrTile + usize(plan.thrBegin[2 * p + 1]) * L1);
}

inline void execute_odd_pair(vec_t*    acc,
                             const i8* remOdd,
                             const i8* addOdd,
                             IndexType tile) noexcept {
    if (remOdd && addOdd)
    {
        apply_difference(acc, addOdd + tile, remOdd + tile);
        return;
    }
    if (remOdd)
        apply_row<false>(acc, remOdd + tile);
    if (addOdd)
        apply_row<true>(acc, addOdd + tile);
}
    #endif

template<bool Add>
inline void apply_list_tile(vec_t* acc, const i8* weightsTile, const u16* list, usize len) noexcept {
    #if defined(USE_SSSE3)
    const usize pairs = len / 2;
    for (usize p = 0; p < pairs; ++p)
        apply_pair<Add>(acc, weightsTile + usize(list[2 * p]) * L1,
                        weightsTile + usize(list[2 * p + 1]) * L1);
    if (len & 1)
        apply_row<Add>(acc, weightsTile + usize(list[len - 1]) * L1);
    #else
    for (usize i = 0; i < len; ++i)
        apply_row<Add>(acc, weightsTile + usize(list[i]) * L1);
    #endif
}

inline void apply_changed_single_table_tile(vec_t*     acc,
                                            const i8*  weightsBase,
                                            IndexType  tile,
                                            const u16* rem,
                                            usize      remLen,
                                            const u16* add,
                                            usize      addLen) noexcept {
    const i8* wTile = weightsBase + tile;
    #if defined(USE_SSSE3)
    const usize remPairs = remLen / 2;
    const usize addPairs = addLen / 2;
    for (usize p = 0; p < remPairs; ++p)
        apply_pair<false>(acc, wTile + usize(rem[2 * p]) * L1,
                          wTile + usize(rem[2 * p + 1]) * L1);
    for (usize p = 0; p < addPairs; ++p)
        apply_pair<true>(acc, wTile + usize(add[2 * p]) * L1,
                         wTile + usize(add[2 * p + 1]) * L1);
    const i8* remOdd = (remLen & 1) ? (weightsBase + usize(rem[remLen - 1]) * L1) : nullptr;
    const i8* addOdd = (addLen & 1) ? (weightsBase + usize(add[addLen - 1]) * L1) : nullptr;
    execute_odd_pair(acc, remOdd, addOdd, tile);
    #else
    apply_list_tile<false>(acc, wTile, rem, remLen);
    apply_list_tile<true>(acc, wTile, add, addLen);
    #endif
}
#endif

// Combined incremental update across PSQ block weights and threat+PP weights.
void apply_combined(const i8*                  psqBase,
                    const i8*                  thrBase,
                    const std::array<i16, L1>& source,
                    std::array<i16, L1>&       target,
                    const PsqIndexList&        psqRemoved,
                    const PsqIndexList&        psqAdded,
                    const ThreatIndexList&     thrRemoved,
                    const ThreatIndexList&     thrAdded) noexcept {
#ifdef VECTOR
    vec_t acc[Tiling::NumRegs];

    #if defined(USE_SSSE3)
    const auto remPlan = plan_paired_side(psqRemoved.begin(), psqRemoved.size(), psqBase,
                                          thrRemoved.begin(), thrRemoved.size(), thrBase);
    const auto addPlan = plan_paired_side(psqAdded.begin(), psqAdded.size(), psqBase,
                                          thrAdded.begin(), thrAdded.size(), thrBase);
    #endif

    for (IndexType tile = 0; tile < L1; tile += Tiling::TileHeight)
    {
        const auto* from = reinterpret_cast<const vec_t*>(&source[tile]);
        auto*       to   = reinterpret_cast<vec_t*>(&target[tile]);

        SFNN_UNROLL_FULL
        for (IndexType k = 0; k < Tiling::NumRegs; ++k)
            acc[k] = from[k];

        const i8* psqTile = psqBase + tile;
        const i8* thrTile = thrBase + tile;

    #if defined(USE_SSSE3)
        execute_paired_plan<false>(acc, remPlan, psqTile, thrTile, tile);
        execute_paired_plan<true>(acc, addPlan, psqTile, thrTile, tile);
        execute_odd_pair(acc, remPlan.oddRow, addPlan.oddRow, tile);
    #else
        apply_list_tile<false>(acc, psqTile, psqRemoved.begin(), psqRemoved.size());
        apply_list_tile<false>(acc, thrTile, thrRemoved.begin(), thrRemoved.size());
        apply_list_tile<true>(acc, psqTile, psqAdded.begin(), psqAdded.size());
        apply_list_tile<true>(acc, thrTile, thrAdded.begin(), thrAdded.size());
    #endif

        SFNN_UNROLL_FULL
        for (IndexType k = 0; k < Tiling::NumRegs; ++k)
            vec_store(&to[k], acc[k]);
    }
#else
    if (&target != &source)
        target = source;
    for (const u16 index : psqRemoved)
        for (IndexType j = 0; j < L1; ++j)
            target[j] = i16(target[j] - psqBase[usize(index) * L1 + j]);
    for (const u16 index : thrRemoved)
        for (IndexType j = 0; j < L1; ++j)
            target[j] = i16(target[j] - thrBase[usize(index) * L1 + j]);
    for (const u16 index : psqAdded)
        for (IndexType j = 0; j < L1; ++j)
            target[j] = i16(target[j] + psqBase[usize(index) * L1 + j]);
    for (const u16 index : thrAdded)
        for (IndexType j = 0; j < L1; ++j)
            target[j] = i16(target[j] + thrBase[usize(index) * L1 + j]);
#endif
}

Bitboard changed_squares(const std::array<Piece, SQUARE_NB>& a,
                         const std::array<Piece, SQUARE_NB>& b) noexcept {
    static_assert(sizeof(Piece) == 1);
#if defined(USE_AVX2)
    u64 same = 0;
    for (int i : {0, 32})
    {
        const __m256i eq =
          _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(&a[i])),
                            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&b[i])));
        same |= u64(u32(_mm256_movemask_epi8(eq))) << i;
    }
    return Bitboard(~same);
#elif defined(USE_SSE2)
    u64 same = 0;
    for (int i : {0, 16, 32, 48})
    {
        const __m128i eq =
          _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(&a[i])),
                         _mm_loadu_si128(reinterpret_cast<const __m128i*>(&b[i])));
        same |= u64(u32(_mm_movemask_epi8(eq))) << i;
    }
    return Bitboard(~same);
#else
    Bitboard changed = 0;
    for (Square s = SQ_A1; s <= SQ_H8; ++s)
        changed |= Bitboard(a[s] != b[s]) << s;
    return changed;
#endif
}

inline usize king_half(Square ksq) noexcept { return usize((int(ksq) & 4) != 0); }

usize raw_layer_stack(const Position& pos) noexcept {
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
    for (auto& side : pairs)
        for (auto& pairEntry : side)
        {
            pairEntry.accumulation.fill(0);
            pairEntry.pawns = {0, 0};
        }
}

void AccumulatorStack::reset() noexcept {
    accumulators[0].computed.fill(false);
    accumulators[0].hasDelta = false;
    size                     = 1;
}

DirtyPiece& AccumulatorStack::push() noexcept {
    assert(size < MaxSize);
    auto& state    = accumulators[size++];
    state.computed = {false, false};
    state.hasDelta = false;
    return state.dirtyPiece;
}

void AccumulatorStack::pop() noexcept {
    assert(size > 1);
    --size;
}

void AccumulatorStack::prepare_deltas(const Position& pos,
                                      u8              whiteBlock,
                                      u8              blackBlock,
                                      bool            canHybrid) noexcept {
    if (size <= 1)
        return;

    auto& top = accumulators[size - 1];
    if (top.computed[WHITE] && top.computed[BLACK])
        return;

    // Fast path (>75% of evaluations): parent ply already has both sides computed.
    if (accumulators[size - 2].computed[WHITE] && accumulators[size - 2].computed[BLACK])
    {
        if (!top.hasDelta)
        {
            const auto& dp = top.dirtyPiece;
            if (!dp.atomicBlast.size() && dp.add_sq == SQ_NONE)
                compute_quiet_delta(pos, dp, whiteBlock, blackBlock, top.delta);
            else
            {
                MoveBoard board(pos);
                board.undo(dp, top.delta);
            }
            top.hasDelta = true;
        }
        return;
    }

    auto advance_side = [&](const AccumulatorState& st,
                            Color                   c,
                            u8&                     curBlock,
                            Square&                 curKsq,
                            bool&                   hybridUsed,
                            bool&                   done) {
        if (done)
            return;
        if (st.computed[c])
        {
            done = true;
            return;
        }
        if (requires_refresh(st.dirtyPiece, st.delta, c, curBlock))
        {
            if (!canHybrid || hybridUsed || st.delta.refresh || st.delta.kingExploded[c])
            {
                done = true;
                return;
            }
            const Square oldKsq =
              (st.dirtyPiece.pc == make_piece(c, KING)) ? st.dirtyPiece.from : curKsq;
            if (((int(oldKsq) ^ int(curKsq)) & 4) != 0)
            {
                done = true;
                return;
            }
            hybridUsed = true;
            curBlock   = st.delta.blockBefore[c];
            curKsq     = oldKsq;
        }
    };

    const Square wKsq0 = pos.square<KING>(WHITE);
    const Square bKsq0 = pos.square<KING>(BLACK);

    bool missing = false;
    {
        std::array<bool, COLOR_NB>   done{};
        std::array<bool, COLOR_NB>   hybridUsed{};
        std::array<u8, COLOR_NB>     curBlock = {whiteBlock, blackBlock};
        std::array<Square, COLOR_NB> curKsq   = {wKsq0, bKsq0};

        for (usize i = size - 1; i > 0; --i)
        {
            const auto& st = accumulators[i];
            if ((!done[WHITE] && !st.computed[WHITE] && !st.hasDelta)
                || (!done[BLACK] && !st.computed[BLACK] && !st.hasDelta))
            {
                missing = true;
                break;
            }
            for (Color c : {WHITE, BLACK})
                advance_side(st, c, curBlock[c], curKsq[c], hybridUsed[c], done[c]);
            if (done[WHITE] && done[BLACK])
                break;
        }
    }
    if (!missing)
        return;

    MoveBoard                    board(pos);
    std::array<bool, COLOR_NB>   done{};
    std::array<bool, COLOR_NB>   hybridUsed{};
    std::array<u8, COLOR_NB>     curBlock = {whiteBlock, blackBlock};
    std::array<Square, COLOR_NB> curKsq   = {wKsq0, bKsq0};

    for (usize i = size - 1; i > 0; --i)
    {
        auto& st = accumulators[i];
        if ((done[WHITE] || st.computed[WHITE]) && (done[BLACK] || st.computed[BLACK]))
            return;
        if (st.hasDelta)
            board.undo(st.dirtyPiece);
        else
        {
            board.undo(st.dirtyPiece, st.delta);
            st.hasDelta = true;
        }
        for (Color c : {WHITE, BLACK})
            advance_side(st, c, curBlock[c], curKsq[c], hybridUsed[c], done[c]);
        if (done[WHITE] && done[BLACK])
            return;
    }
}

usize AccumulatorStack::find_last_usable(Color perspective,
                                         u8    targetBlock,
                                         usize startIdx) const noexcept {
    for (usize idx = startIdx; idx > 0; --idx)
    {
        const auto& st = accumulators[idx];
        if (st.computed[perspective])
            return idx;
        assert(st.hasDelta);
        if (requires_refresh(st.dirtyPiece, st.delta, perspective, targetBlock))
            return idx;
    }
    return 0;
}

void AccumulatorStack::forward_update_range(Color          perspective,
                                            Square         ksq,
                                            u8             block,
                                            const Network& network,
                                            usize          begin,
                                            usize          end) noexcept {
    const i8* psqBase = network.psq_weights(block);
    const i8* thrBase = network.threat_and_pp_weights();

    for (usize i = begin + 1; i < end; ++i)
    {
        auto&           state = accumulators[i];
        PsqIndexList    psqRem, psqAdd;
        ThreatIndexList thrRem, thrAdd;

        append_changed_threats_and_pairs(perspective, ksq, state.dirtyPiece, state.delta, thrRem,
                                         thrAdd, thrBase);
        append_changed_psq(perspective, ksq, state.dirtyPiece, psqRem, psqAdd, psqBase);
        apply_combined(psqBase, thrBase, accumulators[i - 1].accumulation[perspective],
                       state.accumulation[perspective], psqRem, psqAdd, thrRem, thrAdd);
        state.computed[perspective] = true;
    }
}

void AccumulatorStack::backward_update_range(Color          perspective,
                                             Square         ksq,
                                             u8             block,
                                             const Network& network,
                                             usize          end) noexcept {
    const i8* psqBase = network.psq_weights(block);
    const i8* thrBase = network.threat_and_pp_weights();

    for (usize i = size - 1; i > end; --i)
    {
        const auto&     state = accumulators[i];
        PsqIndexList    psqGone, psqCome;
        ThreatIndexList thrGone, thrCome;

        append_changed_threats_and_pairs(perspective, ksq, state.dirtyPiece, state.delta, thrGone,
                                         thrCome, thrBase);
        append_changed_psq(perspective, ksq, state.dirtyPiece, psqGone, psqCome, psqBase);
        apply_combined(psqBase, thrBase, state.accumulation[perspective],
                       accumulators[i - 1].accumulation[perspective], psqCome, psqGone, thrCome,
                       thrGone);
        accumulators[i - 1].computed[perspective] = true;
    }
}

void AccumulatorStack::forward_update_both(const Position& pos,
                                           const Network&  network,
                                           usize           whiteBegin,
                                           usize           blackBegin,
                                           u8              whiteBlock,
                                           u8              blackBlock) noexcept {
    const Square wKsq   = pos.square<KING>(WHITE);
    const Square bKsq   = pos.square<KING>(BLACK);
    const usize  shared = std::max(whiteBegin, blackBegin);

    if (whiteBegin < shared)
        forward_update_range(WHITE, wKsq, whiteBlock, network, whiteBegin, shared + 1);
    if (blackBegin < shared)
        forward_update_range(BLACK, bKsq, blackBlock, network, blackBegin, shared + 1);

    const i8* wPsqBase = network.psq_weights(whiteBlock);
    const i8* bPsqBase = network.psq_weights(blackBlock);
    const i8* thrBase  = network.threat_and_pp_weights();

    for (usize i = shared + 1; i < size; ++i)
    {
        auto&                                  state = accumulators[i];
        std::array<PsqIndexList, COLOR_NB>     psqRem, psqAdd;
        std::array<ThreatIndexList, COLOR_NB>  thrRem, thrAdd;

        append_changed_both(wKsq, bKsq, state.dirtyPiece, state.delta, psqRem, psqAdd, thrRem,
                            thrAdd, wPsqBase, bPsqBase, thrBase);

        apply_combined(wPsqBase, thrBase, accumulators[i - 1].accumulation[WHITE],
                       state.accumulation[WHITE], psqRem[WHITE], psqAdd[WHITE], thrRem[WHITE],
                       thrAdd[WHITE]);
        apply_combined(bPsqBase, thrBase, accumulators[i - 1].accumulation[BLACK],
                       state.accumulation[BLACK], psqRem[BLACK], psqAdd[BLACK], thrRem[BLACK],
                       thrAdd[BLACK]);
        state.computed = {true, true};
    }
}

bool AccumulatorStack::try_hybrid_update(Color              perspective,
                                         const Position&    pos,
                                         const Network&     network,
                                         AccumulatorCaches& caches,
                                         usize              idx,
                                         u8                 block,
                                         bool               canHybrid) noexcept {
    if (idx == 0 || !canHybrid)
        return false;

    auto& st = accumulators[idx];
    if (!st.hasDelta || st.delta.refresh || st.delta.kingExploded[perspective])
        return false;

    const Square ksq    = pos.square<KING>(perspective);
    const Piece  king   = make_piece(perspective, KING);
    const Square oldKsq = (st.dirtyPiece.pc == king) ? st.dirtyPiece.from : ksq;
    const u8     oldBlk = st.delta.blockBefore[perspective];

    if (((int(oldKsq) ^ int(ksq)) & 4) != 0 || (oldKsq == ksq && oldBlk == block))
        return false;

    if (!accumulators[idx - 1].computed[perspective])
    {
        const usize begin = find_last_usable(perspective, oldBlk, idx - 1);
        if (!accumulators[begin].computed[perspective])
            return false;
        for (usize k = begin + 1; k < idx; ++k)
            if (!accumulators[k].hasDelta)
                return false;
        forward_update_range(perspective, oldKsq, oldBlk, network, begin, idx);
    }

    std::array<Piece, SQUARE_NB> pieces  = pieces_of(pos);
    Bitboard                     pieceBB = pos.pieces();
    for (usize i = size - 1; i > idx; --i)
        undo_move_pieces(accumulators[i].dirtyPiece, pieces, pieceBB);

    std::array<Piece, SQUARE_NB> prevPieces  = pieces;
    Bitboard                     prevPieceBB = pieceBB;
    undo_move_pieces(st.dirtyPiece, prevPieces, prevPieceBB);

    auto&     oldEntry      = caches.entries[oldBlk][oldKsq][perspective];
    auto&     newEntry      = caches.entries[block][ksq][perspective];
    const i8* oldPsqWeights = network.psq_weights(oldBlk);
    const i8* newPsqWeights = network.psq_weights(block);
    const i8* thrWeights    = network.threat_and_pp_weights();

    PsqIndexList oldRem, oldAdd, newRem, newAdd;
    {
        const Bitboard oldDiff = changed_squares(oldEntry.pieces, prevPieces);
        for (Bitboard b = oldDiff & oldEntry.pieceBB; b;)
        {
            const Square s   = pop_lsb(b);
            const u16    ind = psq_local_index(perspective, s, oldEntry.pieces[s], oldKsq);
            prefetch(&oldPsqWeights[usize(ind) * L1]);
            oldRem.push_back(ind);
        }
        for (Bitboard b = oldDiff & prevPieceBB; b;)
        {
            const Square s   = pop_lsb(b);
            const u16    ind = psq_local_index(perspective, s, prevPieces[s], oldKsq);
            prefetch(&oldPsqWeights[usize(ind) * L1]);
            oldAdd.push_back(ind);
        }
    }
    {
        const Bitboard newDiff = changed_squares(newEntry.pieces, pieces);
        for (Bitboard b = newDiff & newEntry.pieceBB; b;)
        {
            const Square s   = pop_lsb(b);
            const u16    ind = psq_local_index(perspective, s, newEntry.pieces[s], ksq);
            prefetch(&newPsqWeights[usize(ind) * L1]);
            newRem.push_back(ind);
        }
        for (Bitboard b = newDiff & pieceBB; b;)
        {
            const Square s   = pop_lsb(b);
            const u16    ind = psq_local_index(perspective, s, pieces[s], ksq);
            prefetch(&newPsqWeights[usize(ind) * L1]);
            newAdd.push_back(ind);
        }
    }

    if (oldRem.size() || oldAdd.size())
    {
#ifdef VECTOR
        vec_t acc[Tiling::NumRegs];
        for (IndexType tile = 0; tile < L1; tile += Tiling::TileHeight)
        {
            auto* entryVec = reinterpret_cast<vec_t*>(&oldEntry.accumulation[tile]);
            SFNN_UNROLL_FULL
            for (IndexType k = 0; k < Tiling::NumRegs; ++k)
                acc[k] = entryVec[k];
            apply_changed_single_table_tile(acc, oldPsqWeights, tile, oldRem.begin(), oldRem.size(),
                                            oldAdd.begin(), oldAdd.size());
            SFNN_UNROLL_FULL
            for (IndexType k = 0; k < Tiling::NumRegs; ++k)
                vec_store(&entryVec[k], acc[k]);
        }
#else
        for (const u16 ind : oldRem)
            for (IndexType j = 0; j < L1; ++j)
                oldEntry.accumulation[j] =
                  i16(oldEntry.accumulation[j] - oldPsqWeights[usize(ind) * L1 + j]);
        for (const u16 ind : oldAdd)
            for (IndexType j = 0; j < L1; ++j)
                oldEntry.accumulation[j] =
                  i16(oldEntry.accumulation[j] + oldPsqWeights[usize(ind) * L1 + j]);
#endif
        oldEntry.pieces  = prevPieces;
        oldEntry.pieceBB = prevPieceBB;
    }

    ThreatIndexList thrRem, thrAdd;
    append_changed_threats_and_pairs(perspective, ksq, st.dirtyPiece, st.delta, thrRem, thrAdd,
                                     thrWeights);

    const auto& prevAcc = accumulators[idx - 1].accumulation[perspective];
    auto&       toAcc   = st.accumulation[perspective];

#ifdef VECTOR
    vec_t acc[Tiling::NumRegs];
    for (IndexType tile = 0; tile < L1; tile += Tiling::TileHeight)
    {
        auto* newVec = reinterpret_cast<vec_t*>(&newEntry.accumulation[tile]);
        auto* outVec = reinterpret_cast<vec_t*>(&toAcc[tile]);

        SFNN_UNROLL_FULL
        for (IndexType k = 0; k < Tiling::NumRegs; ++k)
            acc[k] = newVec[k];

        apply_changed_single_table_tile(acc, newPsqWeights, tile, newRem.begin(), newRem.size(),
                                        newAdd.begin(), newAdd.size());

        SFNN_UNROLL_FULL
        for (IndexType k = 0; k < Tiling::NumRegs; ++k)
            vec_store(&newVec[k], acc[k]);

        apply_acc_tile<true>(acc, &prevAcc[tile]);
        apply_acc_tile<false>(acc, &oldEntry.accumulation[tile]);
        apply_changed_single_table_tile(acc, thrWeights, tile, thrRem.begin(), thrRem.size(),
                                        thrAdd.begin(), thrAdd.size());

        SFNN_UNROLL_FULL
        for (IndexType k = 0; k < Tiling::NumRegs; ++k)
            vec_store(&outVec[k], acc[k]);
    }
#else
    for (const u16 ind : newRem)
        for (IndexType j = 0; j < L1; ++j)
            newEntry.accumulation[j] =
              i16(newEntry.accumulation[j] - newPsqWeights[usize(ind) * L1 + j]);
    for (const u16 ind : newAdd)
        for (IndexType j = 0; j < L1; ++j)
            newEntry.accumulation[j] =
              i16(newEntry.accumulation[j] + newPsqWeights[usize(ind) * L1 + j]);
    for (IndexType j = 0; j < L1; ++j)
        toAcc[j] = i16(newEntry.accumulation[j] + prevAcc[j] - oldEntry.accumulation[j]);
    for (const u16 ind : thrRem)
        for (IndexType j = 0; j < L1; ++j)
            toAcc[j] = i16(toAcc[j] - thrWeights[usize(ind) * L1 + j]);
    for (const u16 ind : thrAdd)
        for (IndexType j = 0; j < L1; ++j)
            toAcc[j] = i16(toAcc[j] + thrWeights[usize(ind) * L1 + j]);
#endif

    newEntry.pieces          = pieces;
    newEntry.pieceBB         = pieceBB;
    st.computed[perspective] = true;
    return true;
}

void AccumulatorStack::refresh_side(Color              perspective,
                                    const Position&    pos,
                                    const Network&     network,
                                    AccumulatorCaches& caches,
                                    u8                 block) noexcept {
    const Square ksq        = pos.square<KING>(perspective);
    const i8*    psqWeights = network.psq_weights(block);
    const i8*    thrWeights = network.threat_and_pp_weights();
    auto&        entry      = caches.entries[block][ksq][perspective];
    auto&        last       = accumulators[size - 1];

    PsqIndexList psqRem, psqAdd;
    const auto   pieces  = pieces_of(pos);
    const auto   changed = changed_squares(entry.pieces, pieces);

    for (Bitboard b = changed & entry.pieceBB; b;)
    {
        const Square s   = pop_lsb(b);
        const u16    ind = psq_local_index(perspective, s, entry.pieces[s], ksq);
        prefetch(&psqWeights[usize(ind) * L1]);
        psqRem.push_back(ind);
    }
    for (Bitboard b = changed & pos.pieces(); b;)
    {
        const Square s   = pop_lsb(b);
        const u16    ind = psq_local_index(perspective, s, pieces[s], ksq);
        prefetch(&psqWeights[usize(ind) * L1]);
        psqAdd.push_back(ind);
    }
    entry.pieces  = pieces;
    entry.pieceBB = pos.pieces();

    ThreatIndexList activeThreats;
    append_active_threats(perspective, pos, activeThreats);
    for (const u16 ind : activeThreats)
        prefetch(&thrWeights[usize(ind) * L1]);

    const std::array<Bitboard, COLOR_NB> pawns = {pos.pieces(WHITE, PAWN), pos.pieces(BLACK, PAWN)};
    const bool                           hasPawns     = bool(pawns[WHITE] | pawns[BLACK]);
    bool                                 pairsChanged = false;
    ThreatIndexList                      pairsRem, pairsAdd;
    auto& pairEntry = caches.pairs[perspective][king_half(ksq)];

    if (hasPawns && pairEntry.pawns != pawns)
    {
        append_changed_pairs(perspective, ksq, pairEntry.pawns, pawns, pairsRem, pairsAdd,
                             thrWeights);
        pairEntry.pawns = pawns;
        pairsChanged    = true;
    }

    auto& toAcc = last.accumulation[perspective];

#ifdef VECTOR
    vec_t acc[Tiling::NumRegs];
    for (IndexType tile = 0; tile < L1; tile += Tiling::TileHeight)
    {
        if (pairsChanged)
        {
            auto* pairVec = reinterpret_cast<vec_t*>(&pairEntry.accumulation[tile]);
            vec_t pAcc[Tiling::NumRegs];
            SFNN_UNROLL_FULL
            for (IndexType k = 0; k < Tiling::NumRegs; ++k)
                pAcc[k] = pairVec[k];
            apply_changed_single_table_tile(pAcc, thrWeights, tile, pairsRem.begin(),
                                            pairsRem.size(), pairsAdd.begin(), pairsAdd.size());
            SFNN_UNROLL_FULL
            for (IndexType k = 0; k < Tiling::NumRegs; ++k)
                vec_store(&pairVec[k], pAcc[k]);
        }

        auto* entryVec = reinterpret_cast<vec_t*>(&entry.accumulation[tile]);
        auto* outVec   = reinterpret_cast<vec_t*>(&toAcc[tile]);

        SFNN_UNROLL_FULL
        for (IndexType k = 0; k < Tiling::NumRegs; ++k)
            acc[k] = entryVec[k];

        apply_changed_single_table_tile(acc, psqWeights, tile, psqRem.begin(), psqRem.size(),
                                        psqAdd.begin(), psqAdd.size());

        SFNN_UNROLL_FULL
        for (IndexType k = 0; k < Tiling::NumRegs; ++k)
            vec_store(&entryVec[k], acc[k]);

        apply_list_tile<true>(acc, thrWeights + tile, activeThreats.begin(), activeThreats.size());
        if (hasPawns)
            apply_acc_tile<true>(acc, &pairEntry.accumulation[tile]);

        SFNN_UNROLL_FULL
        for (IndexType k = 0; k < Tiling::NumRegs; ++k)
            vec_store(&outVec[k], acc[k]);
    }
#else
    if (pairsChanged)
    {
        for (const u16 ind : pairsRem)
            for (IndexType j = 0; j < L1; ++j)
                pairEntry.accumulation[j] =
                  i16(pairEntry.accumulation[j] - thrWeights[usize(ind) * L1 + j]);
        for (const u16 ind : pairsAdd)
            for (IndexType j = 0; j < L1; ++j)
                pairEntry.accumulation[j] =
                  i16(pairEntry.accumulation[j] + thrWeights[usize(ind) * L1 + j]);
    }
    for (const u16 ind : psqRem)
        for (IndexType j = 0; j < L1; ++j)
            entry.accumulation[j] = i16(entry.accumulation[j] - psqWeights[usize(ind) * L1 + j]);
    for (const u16 ind : psqAdd)
        for (IndexType j = 0; j < L1; ++j)
            entry.accumulation[j] = i16(entry.accumulation[j] + psqWeights[usize(ind) * L1 + j]);
    toAcc = entry.accumulation;
    for (const u16 ind : activeThreats)
        for (IndexType j = 0; j < L1; ++j)
            toAcc[j] = i16(toAcc[j] + thrWeights[usize(ind) * L1 + j]);
    if (hasPawns)
        for (IndexType j = 0; j < L1; ++j)
            toAcc[j] = i16(toAcc[j] + pairEntry.accumulation[j]);
#endif

    last.computed[perspective] = true;
}

void AccumulatorStack::evaluate_side(Color              perspective,
                                     const Position&    pos,
                                     const Network&     network,
                                     AccumulatorCaches& caches,
                                     usize              lastUsable,
                                     u8                 block,
                                     bool               canHybrid) noexcept {
    const Square ksq = pos.square<KING>(perspective);
    if (accumulators[lastUsable].computed[perspective]
        || try_hybrid_update(perspective, pos, network, caches, lastUsable, block, canHybrid))
    {
        forward_update_range(perspective, ksq, block, network, lastUsable, size);
        return;
    }

    refresh_side(perspective, pos, network, caches, block);
    backward_update_range(perspective, ksq, block, network, lastUsable);
}

void AccumulatorStack::evaluate(const Position&    pos,
                                const Network&     network,
                                AccumulatorCaches& caches) noexcept {
    auto& top = accumulators[size - 1];
    if (top.computed[WHITE] && top.computed[BLACK])
        return;

    const u8   whiteBlock = psq_block(pos, WHITE);
    const u8   blackBlock = psq_block(pos, BLACK);
    const bool canHybrid  = popcount(pos.pieces()) >= 15;

    prepare_deltas(pos, whiteBlock, blackBlock, canHybrid);

    const usize lastWhite = find_last_usable(WHITE, whiteBlock, size - 1);
    const usize lastBlack = find_last_usable(BLACK, blackBlock, size - 1);

    if (accumulators[lastWhite].computed[WHITE] && accumulators[lastBlack].computed[BLACK])
    {
        forward_update_both(pos, network, lastWhite, lastBlack, whiteBlock, blackBlock);
        return;
    }

    evaluate_side(WHITE, pos, network, caches, lastWhite, whiteBlock, canHybrid);
    evaluate_side(BLACK, pos, network, caches, lastBlack, blackBlock, canHybrid);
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
            SFNN_UNROLL_FULL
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
    AtomicV2::NNZInfo<L1>                         nnzInfo;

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

NnueEvalTrace Network::trace_evaluate(const Position&    pos,
                                      AccumulatorStack&  stack,
                                      AccumulatorCaches& caches) const {
    NnueEvalTrace trace{};
    trace.shownBuckets                           = 1;
    std::tie(trace.psqt[0], trace.positional[0]) = evaluate(pos, stack, caches);
    trace.total[0]                               = trace.psqt[0] + trace.positional[0];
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
    stream.read(reinterpret_cast<char*>(threatAndPPWeights.data()),
                std::streamsize(threatAndPPWeights.size()));
    for (auto& blockWeights : psqWeights)
        stream.read(reinterpret_cast<char*>(blockWeights.data()),
                    std::streamsize(blockWeights.size()));
    if (!stream)
        return fail("truncated feature transformer");

    AtomicV2::permute<16>(biases, PackusOrder);
    if constexpr (PermutedRows)
    {
        AtomicV2::permute<8>(threatAndPPWeights, PackusOrder);
        for (auto& blockWeights : psqWeights)
            AtomicV2::permute<8>(blockWeights, PackusOrder);
    }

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
    {
        AtomicV2::permute<8>(file->threatAndPPWeights, InversePackusOrder);
        for (auto& blockWeights : file->psqWeights)
            AtomicV2::permute<8>(blockWeights, InversePackusOrder);
    }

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
    stream.write(reinterpret_cast<const char*>(file->threatAndPPWeights.data()),
                 std::streamsize(file->threatAndPPWeights.size()));
    for (const auto& blockWeights : file->psqWeights)
        stream.write(reinterpret_cast<const char*>(blockWeights.data()),
                     std::streamsize(blockWeights.size()));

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
    hash_combine(hash, get_raw_data_hash(threatAndPPWeights));
    for (const auto& blockWeights : psqWeights)
        hash_combine(hash, get_raw_data_hash(blockWeights));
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
