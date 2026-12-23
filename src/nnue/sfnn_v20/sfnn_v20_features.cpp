/*
  Atomic-Stockfish, a specialized Atomic Chess engine derived from Stockfish
  Copyright (C) 2004-2026 The Stockfish developers (see AUTHORS file)

  Atomic-Stockfish is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

#include "features.h"

#include <algorithm>
#include <cassert>

#if defined(USE_AVX512ICL)
    #include <immintrin.h>
#endif

#include "../../attacks.h"
#include "../../bitboard.h"
#include "../../position.h"

namespace Stockfish::Eval::NNUE::SFNNv20 {

using namespace Attacks;

namespace {

constexpr std::array<Piece, 12> AllPieces = {
  W_PAWN, W_KNIGHT, W_BISHOP, W_ROOK, W_QUEEN, W_KING,
  B_PAWN, B_KNIGHT, B_BISHOP, B_ROOK, B_QUEEN, B_KING,
};

struct KingOrientEntry {
    u16 bucketBase;
    u8  orient;
};

constexpr auto KingOrient = []() constexpr {
    std::array<std::array<KingOrientEntry, SQUARE_NB>, COLOR_NB> table{};
    for (int c = 0; c < COLOR_NB; ++c)
        for (int s = SQ_A1; s <= SQ_H8; ++s)
        {
            const u8     orient = u8(((s & 7) < FILE_E ? 7 : 0) ^ (56 * c));
            const int    k      = s ^ (56 * c);
            const int    f      = k & 7;
            const int    r      = k >> 3;
            const int    bucket = 4 * (7 - r) + (f < 7 - f ? f : 7 - f);
            table[c][s]         = {u16(bucket * 11 * SQUARE_NB), orient};
        }
    return table;
}();

constexpr auto PlaneOffset = []() constexpr {
    std::array<std::array<u16, PIECE_NB>, COLOR_NB> table{};
    for (int c = 0; c < COLOR_NB; ++c)
        for (Piece pc : AllPieces)
        {
            const int plane =
              type_of(pc) == KING ? 10 : 2 * (int(type_of(pc)) - 1) + int(color_of(pc) != Color(c));
            table[c][pc] = u16(plane * SQUARE_NB);
        }
    return table;
}();

// ---------------------------------------------------------------------------
// FullThreats (compact 48 KB PieceType-indexed offset LUT, matching varifish)

constexpr int NumValidTargets[PIECE_NB] = {0, 4, 10, 8, 8, 10, 0, 0, 0, 4, 10, 8, 8, 10, 0, 0};

constexpr int TargetMap[6][6] = {
  {-1, 0, -1, 1, -1, -1},
  {0, 1, 2, 3, 4, -1},
  {0, 1, 2, 3, -1, -1},
  {0, 1, 2, 3, -1, -1},
  {0, 1, 2, 3, 4, -1},
  {-1, -1, -1, -1, -1, -1}};

struct alignas(64) ThreatTables {
    // Flattened [attacker * 16 + attacked][from < to] so XOR 0x88 swaps both colors.
    std::array<std::array<u32, 2>, PIECE_NB * PIECE_NB>                           lut1Flat{};
    // Indexed by PieceType (1..5 = 40 KB instead of 128 KB): for PAWN, to < from is Black.
    std::array<std::array<std::array<u16, SQUARE_NB>, SQUARE_NB>, PIECE_TYPE_NB> lut2{};

    ThreatTables() {
        std::array<int, PIECE_TYPE_NB> pieceOffsets{};

        for (int pt = PAWN; pt <= KING; ++pt)
        {
            int offset = 0;
            for (Square from = SQ_A1; from <= SQ_H8; ++from)
            {
                for (Square to = SQ_A1; to <= SQ_H8; ++to)
                {
                    const Bitboard attacks = pt != PAWN  ? PseudoAttacks[pt][from]
                                           : (to < from) ? PseudoAttacks[BLACK][from]
                                                         : PseudoAttacks[WHITE][from];
                    lut2[pt][from][to] =
                      u16(offset + constexpr_popcount((square_bb(to) - 1) & attacks));
                }

                if (pt != PAWN)
                    offset += constexpr_popcount(PseudoAttacks[pt][from]);
                else if (from >= SQ_A2 && from <= SQ_H7)
                    offset += constexpr_popcount(PseudoAttacks[WHITE][from]);
            }
            pieceOffsets[pt] = offset;
        }

        int total = 0;
        for (Piece attacker : AllPieces)
        {
            const int pt      = type_of(attacker);
            const int attacks = pieceOffsets[pt];
            for (Piece attacked : AllPieces)
            {
                const int  map     = TargetMap[pt - 1][type_of(attacked) - 1];
                const bool enemy   = (attacker ^ attacked) == 8;
                const bool sameWay = pt == int(type_of(attacked)) && (enemy || pt != PAWN);
                const u32  feature = u32(
                  total + (color_of(attacked) * (NumValidTargets[attacker] / 2) + map) * attacks);
                const usize pair = (usize(attacker) << 4) | usize(attacked);

                lut1Flat[pair][0] = map < 0 ? FullThreats::Dimensions : feature;
                lut1Flat[pair][1] = map < 0 || sameWay ? FullThreats::Dimensions : feature;
            }
            total += NumValidTargets[attacker] * attacks;
        }
        assert(total == int(FullThreats::Dimensions));
    }
};

const ThreatTables Threats;

inline u32
threat_index(Color perspective, u8 orient, Piece attacker, Square from, Square to, Piece attacked) noexcept {
    const int   f    = int(from) ^ orient;
    const int   t    = int(to) ^ orient;
    const usize pair = ((usize(attacker) << 4) | usize(attacked)) ^ (0x88u * usize(perspective));
    return Threats.lut1Flat[pair][f < t] + Threats.lut2[type_of(attacker)][f][t];
}

// ---------------------------------------------------------------------------
// PP_3Wide

constexpr u16 PawnPairEnd = u16(PP3Wide::Base + PP3Wide::Dimensions);

constexpr auto PawnPairBB = []() constexpr {
    std::array<Bitboard, SQUARE_NB> result{};
    for (Square s = SQ_A1; s <= SQ_H8; ++s)
    {
        const Bitboard file = file_bb(s);
        result[s]           = (file | shift<EAST>(file) | shift<WEST>(file)) & ~(Rank1BB | Rank8BB)
                  & ~square_bb(s);
    }
    return result;
}();

inline u32 make_pawn_id(Color c, int orientedSq) noexcept {
    return u32(48 * int(c) + orientedSq - SQ_A2);
}

inline u32 pp_idx(u32 a, u32 b) noexcept {
    const u32 hi = a > b ? a : b;
    const u32 lo = a < b ? a : b;
    return PP3Wide::Base + hi * (hi - 1) / 2 + lo;
}

inline bool pawns_changed(const DirtyPiece& dp) noexcept {
    return type_of(dp.pc) == PAWN || (dp.remove_sq != SQ_NONE && type_of(dp.remove_pc) == PAWN);
}

// Blasts spare adjacent pawns, so pawns only change where DirtyPiece says.
inline std::array<Bitboard, COLOR_NB>
pawns_after(const DirtyPiece& dp, const std::array<Bitboard, COLOR_NB>& before) noexcept {
    auto after = before;
    if (type_of(dp.pc) == PAWN)
    {
        Bitboard& own = after[color_of(dp.pc)];
        own ^= square_bb(dp.from);
        if (dp.to != SQ_NONE && !dp.atomicBlast.size())
            own |= square_bb(dp.to);
    }
    if (dp.remove_sq != SQ_NONE && type_of(dp.remove_pc) == PAWN)
        after[color_of(dp.remove_pc)] ^= square_bb(dp.remove_sq);
    return after;
}

#if defined(USE_AVX512ICL)
alignas(64) constexpr auto AllSquaresVec = []() constexpr {
    std::array<i8, 64> sq{};
    for (int i = 0; i < 64; ++i)
        sq[i] = i8(i);
    return sq;
}();

inline __m256i pp_idx_epi16(__m256i a, __m256i b) noexcept {
    const __m256i hi   = _mm256_max_epu16(a, b);
    const __m256i lo   = _mm256_min_epu16(a, b);
    const __m256i prod = _mm256_mullo_epi16(hi, _mm256_sub_epi16(hi, _mm256_set1_epi16(1)));
    return _mm256_add_epi16(_mm256_add_epi16(_mm256_srli_epi16(prod, 1), lo),
                            _mm256_set1_epi16(i16(PP3Wide::Base)));
}
#endif

template<usize N>
inline void append_pairs_impl(Color                                    perspective,
                              const std::array<u8, N>&                 orient,
                              Bitboard                                 updated,
                              Bitboard                                 pawnsW,
                              Bitboard                                 pawnsB,
                              const std::array<ThreatIndexList*, N>&   out,
                              const i8*                                thrWeights) noexcept {
    static_assert(N == 1 || N == 2);
    if (!updated)
        return;

#if defined(USE_AVX512ICL)
    (void) thrWeights;
    const __m512i allSq = _mm512_load_si512(AllSquaresVec.data());
    Bitboard      enemy[N];
    __m512i       ids[N];
    for (usize i = 0; i < N; ++i)
    {
        const Color p = Color(int(perspective) ^ int(i));
        enemy[i]      = (p == WHITE) ? pawnsB : pawnsW;
        const __m512i adj =
          _mm512_sub_epi8(_mm512_xor_si512(allSq, _mm512_set1_epi8(i8(orient[i]))),
                          _mm512_set1_epi8(8));
        ids[i] = _mm512_mask_add_epi8(adj, __mmask64(enemy[i]), adj, _mm512_set1_epi8(48));
    }

    const Bitboard unchanged = (pawnsW | pawnsB) & ~updated;
    Bitboard       u         = updated;
    while (u)
    {
        const Square   a        = pop_lsb(u);
        const Bitboard partners = PawnPairBB[a] & (unchanged | u);
        if (!partners)
            continue;
        const int n = popcount(partners);
        for (usize i = 0; i < N; ++i)
        {
            const u16 aId =
              u16((int(a) ^ orient[i]) - 8) + u16(48 * bool(enemy[i] & square_bb(a)));
            const __m256i pids = _mm256_cvtepu8_epi16(
              _mm512_castsi512_si128(_mm512_maskz_compress_epi8(__mmask64(partners), ids[i])));
            __m256i indices = pp_idx_epi16(_mm256_set1_epi16(i16(aId)), pids);
            indices         = _mm256_min_epu16(indices, _mm256_set1_epi16(i16(PawnPairEnd - 1)));
            alignas(32) u16 tmp[16];
            _mm256_store_si256(reinterpret_cast<__m256i*>(tmp), indices);
            for (int k = 0; k < n; ++k)
                out[i]->push_back(tmp[k]);
        }
    }
#else
    const Bitboard unchanged = (pawnsW | pawnsB) & ~updated;
    Bitboard       u         = updated;
    while (u)
    {
        const Square   a        = pop_lsb(u);
        const Bitboard partners = PawnPairBB[a] & (unchanged | u);
        if (!partners)
            continue;

        const Color aColor = (pawnsB & square_bb(a)) ? BLACK : WHITE;
        u32         aId[N];
        for (usize i = 0; i < N; ++i)
            aId[i] = make_pawn_id(Color(int(aColor) ^ int(perspective) ^ int(i)),
                                  int(a) ^ orient[i]);

        auto push_partners = [&](Bitboard group, Color bColor) {
            while (group)
            {
                const Square to = pop_lsb(group);
                for (usize i = 0; i < N; ++i)
                {
                    const u32 bId = make_pawn_id(Color(int(bColor) ^ int(perspective) ^ int(i)),
                                                 int(to) ^ orient[i]);
                    const u32 idx = pp_idx(aId[i], bId);
                    if (idx < PawnPairEnd)
                    {
                        if (thrWeights)
                            prefetch(&thrWeights[usize(idx) * RowSize]);
                        out[i]->push_back(u16(idx));
                    }
                }
            }
        };

        push_partners(pawnsB & partners, BLACK);
        push_partners(pawnsW & partners, WHITE);
    }
#endif
}

// ---------------------------------------------------------------------------
// Strict ray-beyond table (excludes s2 itself, serving both single-piece and
// simultaneous blast discovery).

struct RayPassTable {
    std::array<std::array<Bitboard, SQUARE_NB>, SQUARE_NB> bb{};

    RayPassTable() {
        for (PieceType pt : {BISHOP, ROOK})
            for (Square s1 = SQ_A1; s1 <= SQ_H8; ++s1)
                for (Square s2 = SQ_A1; s2 <= SQ_H8; ++s2)
                    if (sliding_attack(pt, s1, 0) & s2)
                        bb[s1][s2] = sliding_attack(pt, s1, 0)
                                   & sliding_attack(pt, s2, square_bb(s1));
    }
};

const RayPassTable RayPass;

inline bool can_slider_threat(Piece target, Piece slider) noexcept {
    return type_of(target) != QUEEN || type_of(slider) == QUEEN;
}

}  // namespace

// ---------------------------------------------------------------------------

u8 psq_block(const Position& pos, Color perspective) noexcept {
    return pos.pieces(~perspective, QUEEN) ? 2 : pos.pieces(ROOK, QUEEN) ? 1 : 0;
}

u16 psq_local_index(Color perspective, Square s, Piece pc, Square ksq) noexcept {
    const auto& ko = KingOrient[perspective][ksq];
    return u16(ko.bucketBase + PlaneOffset[perspective][pc] + (int(s) ^ ko.orient));
}

bool requires_refresh(const DirtyPiece& dp,
                      const MoveDelta&  delta,
                      Color             perspective,
                      u8                blockAfter) noexcept {
    const Piece king      = make_piece(perspective, KING);
    const bool  kingMoved = dp.pc == king && (dp.to != dp.from || dp.atomicBlast.size() != 0);
    return delta.refresh || delta.kingExploded[perspective]
        || delta.blockBefore[perspective] != blockAfter || kingMoved;
}

void append_active_threats(Color perspective, const Position& pos, ThreatIndexList& active) noexcept {
    const u8       orient      = KingOrient[perspective][pos.square<KING>(perspective)].orient;
    const Bitboard occupied    = pos.pieces();
    const Bitboard pawnTargets = pos.pieces(KNIGHT, ROOK);
    const Bitboard minorSliders = pos.pieces(PAWN, KNIGHT) | pos.pieces(BISHOP, ROOK);
    const Bitboard queenTargets = minorSliders | pos.pieces(QUEEN);

    auto process_pawn_dir = [&](Color c, Direction dir) {
        const Piece attacker = make_piece(c, PAWN);
        Bitboard    attacks  = (dir == NORTH_EAST   ? shift<NORTH_EAST>(pos.pieces(c, PAWN))
                              : dir == NORTH_WEST   ? shift<NORTH_WEST>(pos.pieces(c, PAWN))
                              : dir == SOUTH_WEST   ? shift<SOUTH_WEST>(pos.pieces(c, PAWN))
                                                    : shift<SOUTH_EAST>(pos.pieces(c, PAWN)))
                          & pawnTargets;
        while (attacks)
        {
            const Square to   = pop_lsb(attacks);
            const Square from = Square(int(to) - int(dir));
            const u32    idx  = threat_index(perspective, orient, attacker, from, to, pos.piece_on(to));
            active.push_back_if_lt(u16(idx), u16(FullThreats::Dimensions));
        }
    };

    process_pawn_dir(WHITE, NORTH_EAST);
    process_pawn_dir(WHITE, NORTH_WEST);
    process_pawn_dir(BLACK, SOUTH_WEST);
    process_pawn_dir(BLACK, SOUTH_EAST);

    auto process_pieces = [&](Color c, PieceType pt, Bitboard targets) {
        const Piece attacker = make_piece(c, pt);
        for (Bitboard bb = pos.pieces(c, pt); bb;)
        {
            const Square from = pop_lsb(bb);
            for (Bitboard att = attacks_bb(pt, from, occupied) & targets; att;)
            {
                const Square to = pop_lsb(att);
                const u32    idx =
                  threat_index(perspective, orient, attacker, from, to, pos.piece_on(to));
                active.push_back_if_lt(u16(idx), u16(FullThreats::Dimensions));
            }
        }
    };

    for (Color c : {WHITE, BLACK})
    {
        process_pieces(c, KNIGHT, queenTargets);
        process_pieces(c, BISHOP, minorSliders);
        process_pieces(c, ROOK, minorSliders);
        process_pieces(c, QUEEN, queenTargets);
    }
}

void append_changed_pairs(Color                                 perspective,
                          Square                                ksq,
                          const std::array<Bitboard, COLOR_NB>& before,
                          const std::array<Bitboard, COLOR_NB>& after,
                          ThreatIndexList&                      removed,
                          ThreatIndexList&                      added,
                          const i8*                             thrWeights) noexcept {
    if (before[WHITE] == after[WHITE] && before[BLACK] == after[BLACK])
        return;

    const std::array<u8, 1> orient = {KingOrient[perspective][ksq].orient};
    append_pairs_impl<1>(perspective, orient,
                         (before[WHITE] & ~after[WHITE]) | (before[BLACK] & ~after[BLACK]),
                         before[WHITE], before[BLACK], {&removed}, thrWeights);
    append_pairs_impl<1>(perspective, orient,
                         (after[WHITE] & ~before[WHITE]) | (after[BLACK] & ~before[BLACK]),
                         after[WHITE], after[BLACK], {&added}, thrWeights);
}

void append_changed_threats_and_pairs(Color             perspective,
                                      Square            ksq,
                                      const DirtyPiece& dp,
                                      const MoveDelta&  delta,
                                      ThreatIndexList&  thrRemoved,
                                      ThreatIndexList&  thrAdded,
                                      const i8*         thrWeights) noexcept {
    const u8    orient   = KingOrient[perspective][ksq].orient;
    const usize pairSwap = 0x88u * usize(perspective);

    for (const DirtyThreat& t : delta.threats)
    {
        const int   from  = int(t.pc_sq()) ^ orient;
        const int   to    = int(t.threatened_sq()) ^ orient;
        const usize pair  = usize(u8(t.raw() >> 16));
        const auto& plut2 = Threats.lut2[(pair >> 4) & 7];
        const u32   idx   = Threats.lut1Flat[pair ^ pairSwap][from < to] + plut2[from][to];

        if (idx < FullThreats::Dimensions)
        {
            prefetch(&thrWeights[usize(idx) * RowSize]);
            (t.add() ? thrAdded : thrRemoved).push_back(u16(idx));
        }
    }

    if (pawns_changed(dp))
    {
        const auto after = pawns_after(dp, delta.pawnsBefore);
        append_changed_pairs(perspective, ksq, delta.pawnsBefore, after, thrRemoved, thrAdded,
                             thrWeights);
    }
}

void append_changed_psq(Color             perspective,
                        Square            ksq,
                        const DirtyPiece& dp,
                        PsqIndexList&     psqRemoved,
                        PsqIndexList&     psqAdded,
                        const i8*         psqBlockWeights) noexcept {
    const auto& ko    = KingOrient[perspective][ksq];
    const auto& plane = PlaneOffset[perspective];

    auto psq = [&](Square s, Piece pc) {
        const u16 idx = u16(ko.bucketBase + plane[pc] + (int(s) ^ ko.orient));
        prefetch(&psqBlockWeights[usize(idx) * RowSize]);
        return idx;
    };

    if (dp.atomicBlast.size())
    {
        psqRemoved.push_back(psq(dp.from, dp.pc));
        if (dp.remove_sq != SQ_NONE)
            psqRemoved.push_back(psq(dp.remove_sq, dp.remove_pc));
        const Square arrival = dp.to != SQ_NONE ? dp.to : dp.add_sq;
        for (const auto& blasted : dp.atomicBlast)
            if (blasted.square != arrival)
                psqRemoved.push_back(psq(blasted.square, blasted.pc));
        return;
    }

    if (dp.to != dp.from)
    {
        psqRemoved.push_back(psq(dp.from, dp.pc));
        if (dp.to != SQ_NONE)
            psqAdded.push_back(psq(dp.to, dp.pc));
    }
    if (dp.remove_sq != SQ_NONE)
        psqRemoved.push_back(psq(dp.remove_sq, dp.remove_pc));
    if (dp.add_sq != SQ_NONE)
        psqAdded.push_back(psq(dp.add_sq, dp.add_pc));
}

void append_changed_both(Square                                  whiteKsq,
                         Square                                  blackKsq,
                         const DirtyPiece&                       dp,
                         const MoveDelta&                        delta,
                         std::array<PsqIndexList, COLOR_NB>&     psqRemoved,
                         std::array<PsqIndexList, COLOR_NB>&     psqAdded,
                         std::array<ThreatIndexList, COLOR_NB>&  thrRemoved,
                         std::array<ThreatIndexList, COLOR_NB>&  thrAdded,
                         const i8*                               whitePsqWeights,
                         const i8*                               blackPsqWeights,
                         const i8*                               thrWeights) noexcept {
    const u8 wOrient = KingOrient[WHITE][whiteKsq].orient;
    const u8 bOrient = KingOrient[BLACK][blackKsq].orient;

    for (const DirtyThreat& t : delta.threats)
    {
        const int   rawFrom = int(t.pc_sq());
        const int   rawTo   = int(t.threatened_sq());
        const usize pair    = usize(u8(t.raw() >> 16));
        const auto& plut2   = Threats.lut2[(pair >> 4) & 7];

        const int wFrom = rawFrom ^ wOrient;
        const int wTo   = rawTo ^ wOrient;
        const u32 wIdx  = Threats.lut1Flat[pair][wFrom < wTo] + plut2[wFrom][wTo];

        const int bFrom = rawFrom ^ bOrient;
        const int bTo   = rawTo ^ bOrient;
        const u32 bIdx  = Threats.lut1Flat[pair ^ 0x88u][bFrom < bTo] + plut2[bFrom][bTo];

        const bool isAdd = t.add();
        if (wIdx < FullThreats::Dimensions)
        {
            prefetch(&thrWeights[usize(wIdx) * RowSize]);
            (isAdd ? thrAdded[WHITE] : thrRemoved[WHITE]).push_back(u16(wIdx));
        }
        if (bIdx < FullThreats::Dimensions)
        {
            prefetch(&thrWeights[usize(bIdx) * RowSize]);
            (isAdd ? thrAdded[BLACK] : thrRemoved[BLACK]).push_back(u16(bIdx));
        }
    }

    if (pawns_changed(dp))
    {
        const auto& before = delta.pawnsBefore;
        const auto  after  = pawns_after(dp, before);
        if (before[WHITE] != after[WHITE] || before[BLACK] != after[BLACK])
        {
            const std::array<u8, 2> orient = {wOrient, bOrient};
            append_pairs_impl<2>(WHITE, orient,
                                 (before[WHITE] & ~after[WHITE]) | (before[BLACK] & ~after[BLACK]),
                                 before[WHITE], before[BLACK],
                                 {&thrRemoved[WHITE], &thrRemoved[BLACK]}, thrWeights);
            append_pairs_impl<2>(WHITE, orient,
                                 (after[WHITE] & ~before[WHITE]) | (after[BLACK] & ~before[BLACK]),
                                 after[WHITE], after[BLACK],
                                 {&thrAdded[WHITE], &thrAdded[BLACK]}, thrWeights);
        }
    }

    append_changed_psq(WHITE, whiteKsq, dp, psqRemoved[WHITE], psqAdded[WHITE], whitePsqWeights);
    append_changed_psq(BLACK, blackKsq, dp, psqRemoved[BLACK], psqAdded[BLACK], blackPsqWeights);
}

// ---------------------------------------------------------------------------
// MoveBoard

std::array<Piece, SQUARE_NB> pieces_of(const Position& pos) noexcept {
    std::array<Piece, SQUARE_NB> pieces;
    for (Square s = SQ_A1; s <= SQ_H8; ++s)
        pieces[s] = pos.piece_on(s);
    return pieces;
}

void compute_quiet_delta(const Position&   pos,
                         const DirtyPiece& dp,
                         u8                whiteBlock,
                         u8                blackBlock,
                         MoveDelta&        delta) noexcept {
    assert(!dp.atomicBlast.size() && dp.add_sq == SQ_NONE && dp.remove_sq == SQ_NONE);
    delta.threats.clear();
    delta.refresh      = false;
    delta.kingExploded = {false, false};
    delta.blockBefore  = {whiteBlock, blackBlock};
    delta.pawnsBefore  = {pos.pieces(WHITE, PAWN), pos.pieces(BLACK, PAWN)};

    const Piece     pc     = dp.pc;
    const PieceType pt     = type_of(pc);
    const Bitboard  fromBB = square_bb(dp.from);
    const Bitboard  toBB   = square_bb(dp.to);
    const Bitboard  fromTo = fromBB | toBB;
    const bool      isKing = pt == KING;

    if (pt == PAWN)
        delta.pawnsBefore[color_of(pc)] ^= fromTo;

    auto emit_for_square = [&](Square s, bool addThreats, Bitboard occupied, Bitboard maskOut) {
        const Bitboard occupiedNoK = (occupied ^ (pos.pieces(KING) & ~maskOut)) & ~ (isKing ? square_bb(s) : Bitboard(0));
        const Bitboard rAttacks    = attacks_bb<ROOK>(s, occupied);
        const Bitboard bAttacks    = attacks_bb<BISHOP>(s, occupied);

        if (!isKing)
        {
            Bitboard targets;
            switch (pt)
            {
            case PAWN :
                targets = PseudoAttacks[color_of(pc)][s] & pos.pieces(KNIGHT, ROOK) & ~maskOut;
                break;
            case KNIGHT :
                targets = PseudoAttacks[KNIGHT][s] & occupiedNoK;
                break;
            case BISHOP :
                targets = bAttacks & occupiedNoK & ~(pos.pieces(QUEEN) & ~maskOut);
                break;
            case ROOK :
                targets = rAttacks & occupiedNoK & ~(pos.pieces(QUEEN) & ~maskOut);
                break;
            default :
                targets = (bAttacks | rAttacks) & occupiedNoK;
            }
            while (targets)
            {
                const Square to = pop_lsb(targets);
                delta.threats.push_back({pc, pos.piece_on(to), s, to, addThreats});
            }

            Bitboard attackers = PseudoAttacks[KNIGHT][s] & pos.pieces(KNIGHT) & ~maskOut;
            if (pt == KNIGHT || pt == ROOK)
                attackers |= ((PseudoAttacks[WHITE][s] & pos.pieces(BLACK, PAWN))
                              | (PseudoAttacks[BLACK][s] & pos.pieces(WHITE, PAWN)))
                           & ~maskOut;
            while (attackers)
            {
                const Square from = pop_lsb(attackers);
                delta.threats.push_back({pos.piece_on(from), pc, from, s, addThreats});
            }
        }

        Bitboard sliders =
          ((pos.pieces(ROOK, QUEEN) & rAttacks) | (pos.pieces(BISHOP, QUEEN) & bAttacks))
          & ~maskOut;
        while (sliders)
        {
            const Square   sliderSq   = pop_lsb(sliders);
            const Piece    slider     = pos.piece_on(sliderSq);
            const Bitboard ray        = RayPass.bb[sliderSq][s];
            const Bitboard discovered = ray & (rAttacks | bAttacks) & occupiedNoK;

            assert(!more_than_one(discovered));
            if (discovered && (ray & fromTo) != fromTo)
            {
                const Square to     = lsb(discovered);
                const Piece  target = pos.piece_on(to);
                if (can_slider_threat(target, slider))
                    delta.threats.push_back({slider, target, sliderSq, to, !addThreats});
            }
            if (!isKing && can_slider_threat(pc, slider))
                delta.threats.push_back({slider, pc, sliderSq, s, addThreats});
        }
    };

    const Bitboard occAfter = pos.pieces();
    emit_for_square(dp.to, true, occAfter, Bitboard(0));
    emit_for_square(dp.from, false, occAfter ^ fromTo, toBB);
}

void undo_move_pieces(const DirtyPiece&             dp,
                      std::array<Piece, SQUARE_NB>& pieces,
                      Bitboard&                     pieceBB) noexcept {
    if (dp.atomicBlast.size())
    {
        const Square arrival = dp.to != SQ_NONE ? dp.to : dp.add_sq;
        for (const auto& blasted : dp.atomicBlast)
            if (blasted.square != arrival)
            {
                pieces[blasted.square] = blasted.pc;
                pieceBB |= square_bb(blasted.square);
            }
    }
    else
    {
        if (dp.to != SQ_NONE)
        {
            pieces[dp.to] = NO_PIECE;
            pieceBB &= ~square_bb(dp.to);
        }
        if (dp.add_sq != SQ_NONE)
        {
            pieces[dp.add_sq] = NO_PIECE;
            pieceBB &= ~square_bb(dp.add_sq);
        }
    }
    pieces[dp.from] = dp.pc;
    pieceBB |= square_bb(dp.from);
    if (dp.remove_sq != SQ_NONE)
    {
        pieces[dp.remove_sq] = dp.remove_pc;
        pieceBB |= square_bb(dp.remove_sq);
    }
}

MoveBoard::MoveBoard(const Position& pos) noexcept :
    board(pieces_of(pos)) {
    byType[ALL_PIECES] = pos.pieces();
    for (PieceType pt = PAWN; pt <= KING; ++pt)
        byType[pt] = pos.pieces(pt);
    byColor[WHITE] = pos.pieces(WHITE);
    byColor[BLACK] = pos.pieces(BLACK);
}

u8 MoveBoard::psq_block(Color perspective) const noexcept {
    return pieces(~perspective, QUEEN) ? 2 : pieces(ROOK, QUEEN) ? 1 : 0;
}

inline void MoveBoard::put(Piece pc, Square s) noexcept {
    board[s] = pc;
    const Bitboard sb = square_bb(s);
    byType[ALL_PIECES] |= sb;
    byType[type_of(pc)] |= sb;
    byColor[color_of(pc)] |= sb;
}

inline void MoveBoard::remove(Square s) noexcept {
    const Piece    pc = board[s];
    const Bitboard sb = square_bb(s);
    byType[ALL_PIECES] ^= sb;
    byType[type_of(pc)] ^= sb;
    byColor[color_of(pc)] ^= sb;
    board[s] = NO_PIECE;
}

void MoveBoard::update_threats(
  Piece pc, bool addThreats, Square s, MoveDelta& delta, Bitboard noRaysContaining) noexcept {
    const Bitboard occupied    = pieces();
    const Bitboard occupiedNoK = occupied ^ pieces(KING);
    const Bitboard rAttacks    = attacks_bb<ROOK>(s, occupied);
    const Bitboard bAttacks    = attacks_bb<BISHOP>(s, occupied);
    const bool     isKing      = type_of(pc) == KING;

    if (!isKing)
    {
        Bitboard targets;
        switch (type_of(pc))
        {
        case PAWN :
            targets = PseudoAttacks[color_of(pc)][s] & pieces(KNIGHT, ROOK);
            break;
        case KNIGHT :
            targets = PseudoAttacks[KNIGHT][s] & occupiedNoK;
            break;
        case BISHOP :
            targets = bAttacks & occupiedNoK & ~pieces(QUEEN);
            break;
        case ROOK :
            targets = rAttacks & occupiedNoK & ~pieces(QUEEN);
            break;
        default :
            targets = (bAttacks | rAttacks) & occupiedNoK;
        }
        while (targets)
        {
            const Square to = pop_lsb(targets);
            delta.threats.push_back({pc, board[to], s, to, addThreats});
        }

        Bitboard attackers = PseudoAttacks[KNIGHT][s] & pieces(KNIGHT);
        if (type_of(pc) == KNIGHT || type_of(pc) == ROOK)
            attackers |= (PseudoAttacks[WHITE][s] & pieces(BLACK, PAWN))
                       | (PseudoAttacks[BLACK][s] & pieces(WHITE, PAWN));
        while (attackers)
        {
            const Square from = pop_lsb(attackers);
            delta.threats.push_back({board[from], pc, from, s, addThreats});
        }
    }

    Bitboard sliders = (pieces(ROOK, QUEEN) & rAttacks) | (pieces(BISHOP, QUEEN) & bAttacks);
    while (sliders)
    {
        const Square   sliderSq   = pop_lsb(sliders);
        const Piece    slider     = board[sliderSq];
        const Bitboard ray        = RayPass.bb[sliderSq][s];
        const Bitboard discovered = ray & (rAttacks | bAttacks) & occupiedNoK;

        assert(!more_than_one(discovered));
        if (discovered && (ray & noRaysContaining) != noRaysContaining)
        {
            const Square to = lsb(discovered);
            if (can_slider_threat(board[to], slider))
                delta.threats.push_back({slider, board[to], sliderSq, to, !addThreats});
        }
        if (!isKing && can_slider_threat(pc, slider))
            delta.threats.push_back({slider, pc, sliderSq, s, addThreats});
    }
}

// Simultaneous blast threat delta on the restored pre-move board, avoiding
// cancelling intermediate slider threats between co-exploded pieces.
void MoveBoard::remove_blast_threats(Bitboard exploded, MoveDelta& delta) noexcept {
    const Bitboard occBefore     = pieces();
    const Bitboard occAfter      = occBefore & ~exploded;
    const Bitboard kingsBefore   = pieces(KING);
    const Bitboard occBeforeNoK  = occBefore ^ kingsBefore;
    const Bitboard occBeforeNoKQ = occBeforeNoK ^ pieces(QUEEN);
    const Bitboard occAfterNoK   = occAfter & ~kingsBefore;
    const Bitboard surviving     = ~exploded;
    const Bitboard knights       = pieces(KNIGHT);
    const Bitboard knightOrRook  = knights | pieces(ROOK);
    const Bitboard bq            = pieces(BISHOP, QUEEN);
    const Bitboard rq            = pieces(ROOK, QUEEN);
    const Bitboard wPawns        = pieces(WHITE, PAWN);
    const Bitboard bPawns        = pieces(BLACK, PAWN);
    const Bitboard queens        = pieces(QUEEN);

    for (Bitboard rem = exploded; rem;)
    {
        if (delta.threats.size() + 40 > DirtyThreatCapacity)
        {
            delta.refresh = true;
            return;
        }

        const Square    s  = pop_lsb(rem);
        const Piece     pc = board[s];
        const PieceType pt = type_of(pc);

        const Bitboard bAttacks = attacks_bb<BISHOP>(s, occBefore);
        const Bitboard rAttacks = attacks_bb<ROOK>(s, occBefore);
        const Bitboard survivingSliders = ((bq & bAttacks) | (rq & rAttacks)) & surviving;

        if (pt != KING)
        {
            Bitboard threatened;
            switch (pt)
            {
            case PAWN :
                threatened = PseudoAttacks[color_of(pc)][s] & knightOrRook;
                break;
            case KNIGHT :
                threatened = PseudoAttacks[KNIGHT][s] & occBeforeNoK;
                break;
            case BISHOP :
                threatened = bAttacks & occBeforeNoKQ;
                break;
            case ROOK :
                threatened = rAttacks & occBeforeNoKQ;
                break;
            default :
                threatened = (bAttacks | rAttacks) & occBeforeNoK;
            }
            while (threatened)
            {
                const Square to = pop_lsb(threatened);
                delta.threats.push_back({pc, board[to], s, to, false});
            }

            Bitboard incoming = PseudoAttacks[KNIGHT][s] & knights;
            if (pt == KNIGHT || pt == ROOK)
                incoming |= (PseudoAttacks[WHITE][s] & bPawns)
                          | (PseudoAttacks[BLACK][s] & wPawns);
            const Bitboard directSliders =
              pt == QUEEN ? (survivingSliders & queens) : survivingSliders;
            for (Bitboard inc = (incoming & surviving) | directSliders; inc;)
            {
                const Square src = pop_lsb(inc);
                delta.threats.push_back({board[src], pc, src, s, false});
            }
        }

        for (Bitboard sl = survivingSliders; sl;)
        {
            const Square   sliderSq = pop_lsb(sl);
            const Bitboard beyond   = RayPass.bb[sliderSq][s] & occAfter;
            if (beyond)
            {
                const Square hit = s > sliderSq ? lsb(beyond) : msb(beyond);
                if (occAfterNoK & square_bb(hit))
                {
                    const Piece slider = board[sliderSq];
                    const Piece target = board[hit];
                    if (can_slider_threat(target, slider))
                        delta.threats.push_back({slider, target, sliderSq, hit, true});
                }
            }
        }
    }
}

void MoveBoard::undo(const DirtyPiece& dp) noexcept {
    if (dp.atomicBlast.size())
    {
        const Square arrival = dp.to != SQ_NONE ? dp.to : dp.add_sq;
        for (const auto& blasted : dp.atomicBlast)
            if (blasted.square != arrival)
                put(blasted.pc, blasted.square);
    }
    else
    {
        if (dp.to != SQ_NONE)
            remove(dp.to);
        if (dp.add_sq != SQ_NONE)
            remove(dp.add_sq);
    }
    put(dp.pc, dp.from);
    if (dp.remove_sq != SQ_NONE)
        put(dp.remove_pc, dp.remove_sq);
}

void MoveBoard::undo(const DirtyPiece& dp, MoveDelta& delta) noexcept {
    delta.threats.clear();
    delta.refresh      = false;
    delta.kingExploded = {false, false};

    if (dp.atomicBlast.size())
    {
        const Square arrival  = dp.to != SQ_NONE ? dp.to : dp.add_sq;
        Bitboard     exploded = square_bb(dp.from) | square_bb(dp.remove_sq);
        for (const auto& blasted : dp.atomicBlast)
            if (blasted.square != arrival)
            {
                put(blasted.pc, blasted.square);
                exploded |= square_bb(blasted.square);
            }
        put(dp.pc, dp.from);
        put(dp.remove_pc, dp.remove_sq);

        delta.blockBefore  = {psq_block(WHITE), psq_block(BLACK)};
        delta.pawnsBefore  = {pieces(WHITE, PAWN), pieces(BLACK, PAWN)};
        delta.kingExploded = {bool(exploded & pieces(WHITE, KING)),
                              bool(exploded & pieces(BLACK, KING))};
        remove_blast_threats(exploded, delta);
        return;
    }

    if (dp.add_sq == SQ_NONE)
    {
        // Single-pass quiet move undo: post-move threats at `to` (add=true),
        // move back `to -> from`, pre-move threats at `from` (add=false).
        const Bitboard fromTo = square_bb(dp.from) | square_bb(dp.to);
        update_threats(dp.pc, true, dp.to, delta, fromTo);
        remove(dp.to);
        put(dp.pc, dp.from);
        update_threats(dp.pc, false, dp.from, delta, fromTo);
    }
    else
    {
        // Single-pass promotion or castling (safe for overlapping Chess960 squares).
        update_threats(board[dp.add_sq], true, dp.add_sq, delta);
        remove(dp.add_sq);
        if (dp.to != SQ_NONE)
        {
            update_threats(board[dp.to], true, dp.to, delta);
            remove(dp.to);
        }
        if (dp.remove_sq != SQ_NONE)
        {
            put(dp.remove_pc, dp.remove_sq);
            update_threats(dp.remove_pc, false, dp.remove_sq, delta);
        }
        put(dp.pc, dp.from);
        update_threats(dp.pc, false, dp.from, delta);
    }

    delta.blockBefore = {psq_block(WHITE), psq_block(BLACK)};
    delta.pawnsBefore = {pieces(WHITE, PAWN), pieces(BLACK, PAWN)};
}

}  // namespace Stockfish::Eval::NNUE::SFNNv20
