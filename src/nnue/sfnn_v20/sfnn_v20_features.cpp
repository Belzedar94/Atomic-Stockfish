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

// Kings on files a to d are reflected onto e to h.
constexpr int orientation(Color perspective, Square ksq) {
    return (file_of(ksq) < FILE_E ? 7 : 0) ^ (56 * perspective);
}

// ---------------------------------------------------------------------------
// FullThreats

constexpr int NumValidTargets[PIECE_NB] = {0, 4, 10, 8, 8, 10, 0, 0, 0, 4, 10, 8, 8, 10, 0, 0};

// The place of each attacked type among an attacker's targets, -1 for none.
// Pawns only attack knights and rooks here: PP_3Wide covers pawns.
constexpr int TargetMap[6][6] = {
  {-1, 0, -1, 1, -1, -1},  //
  {0, 1, 2, 3, 4, -1},     //
  {0, 1, 2, 3, -1, -1},    //
  {0, 1, 2, 3, -1, -1},    //
  {0, 1, 2, 3, 4, -1},     //
  {-1, -1, -1, -1, -1, -1}};

Bitboard empty_board_attacks(Piece pc, Square s) {
    return type_of(pc) == PAWN ? PseudoAttacks[color_of(pc)][s] : PseudoAttacks[type_of(pc)][s];
}

struct ThreatTables {
    // [attacker][attacked][from < to]
    std::array<std::array<std::array<u32, 2>, PIECE_NB>, PIECE_NB> base{};
    // [attacker][from][to]
    std::array<std::array<std::array<u16, SQUARE_NB>, SQUARE_NB>, PIECE_NB> offset{};

    // Runs before main, when the table that popcount reads on CPUs without the
    // instruction is still empty: hence constexpr_popcount.
    ThreatTables() {
        int total = 0;
        for (Piece attacker : AllPieces)
        {
            int attacks = 0;
            for (Square from = SQ_A1; from <= SQ_H8; ++from)
            {
                const Bitboard targets = empty_board_attacks(attacker, from);
                for (Square to = SQ_A1; to <= SQ_H8; ++to)
                    offset[attacker][from][to] =
                      u16(attacks + constexpr_popcount((square_bb(to) - 1) & targets));

                if (type_of(attacker) != PAWN || (from >= SQ_A2 && from <= SQ_H7))
                    attacks += constexpr_popcount(targets);
            }

            for (Piece attacked : AllPieces)
            {
                const int  map     = TargetMap[type_of(attacker) - 1][type_of(attacked) - 1];
                const bool enemy   = (attacker ^ attacked) == 8;
                const bool sameWay = type_of(attacker) == type_of(attacked)
                                  && (enemy || type_of(attacker) != PAWN);
                const u32  feature = u32(
                  total + (color_of(attacked) * (NumValidTargets[attacker] / 2) + map) * attacks);

                // Two pieces of one type attack each other: only one way counts.
                base[attacker][attacked][0] = map < 0 ? FullThreats::Dimensions : feature;
                base[attacker][attacked][1] =
                  map < 0 || sameWay ? FullThreats::Dimensions : feature;
            }
            total += NumValidTargets[attacker] * attacks;
        }
        assert(total == int(FullThreats::Dimensions));
    }
};

const ThreatTables Threats;

// Dimensions or more when the attack has no feature.
inline IndexType
threat_index(Color perspective, int orient, Piece attacker, Square from, Square to, Piece attacked) {
    const int f = int(from) ^ orient, t = int(to) ^ orient, swap = 8 * perspective;
    const int a = attacker ^ swap;
    return Threats.base[a][attacked ^ swap][f < t] + Threats.offset[a][f][t];
}

// ---------------------------------------------------------------------------
// PP_3Wide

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

inline IndexType pawn_id(Color perspective, int orient, Color c, Square s) {
    return IndexType(48 * (c ^ perspective) + (int(s) ^ orient) - SQ_A2);
}

// The pairs that the pawns `updated` make with each other and with the rest.
void append_pairs(Color                                 perspective,
                  int                                   orient,
                  Bitboard                              updated,
                  const std::array<Bitboard, COLOR_NB>& pawns,
                  IndexList&                            out) {
    auto id_of = [&](Square s) {
        return pawn_id(perspective, orient, pawns[BLACK] & square_bb(s) ? BLACK : WHITE, s);
    };

    Bitboard candidates = pawns[WHITE] | pawns[BLACK];
    while (updated)
    {
        const Square    a   = pop_lsb(updated);
        const IndexType idA = id_of(a);
        candidates &= ~square_bb(a);  // each pair once

        for (Bitboard partners = PawnPairBB[a] & candidates; partners;)
        {
            const IndexType idB = id_of(pop_lsb(partners));
            const IndexType hi = std::max(idA, idB), lo = std::min(idA, idB);
            out.push_back(PP3Wide::Base + hi * (hi - 1) / 2 + lo);
        }
    }
}

// ---------------------------------------------------------------------------
// MoveBoard

struct RayPassTable {
    std::array<std::array<Bitboard, SQUARE_NB>, SQUARE_NB> bb{};

    RayPassTable() {
        for (PieceType pt : {BISHOP, ROOK})
            for (Square s1 = SQ_A1; s1 <= SQ_H8; ++s1)
                for (Square s2 = SQ_A1; s2 <= SQ_H8; ++s2)
                    if (sliding_attack(pt, s1, 0) & s2)
                        bb[s1][s2] = sliding_attack(pt, s1, 0)
                                   & (sliding_attack(pt, s2, square_bb(s1)) | s2);
    }
};

// From s2, seen from s1, to the edge of the board.
const RayPassTable RayPass;

}  // namespace

// ---------------------------------------------------------------------------

IndexType psq_block(const Position& pos, Color perspective) {
    return pos.pieces(~perspective, QUEEN) ? 2 : pos.pieces(ROOK, QUEEN) ? 1 : 0;
}

IndexType psq_index(Color perspective, Square s, Piece pc, Square ksq, IndexType block) {
    // Ours then theirs for each type; both kings share the last plane.
    const IndexType plane =
      type_of(pc) == KING ? 10 : 2 * (type_of(pc) - 1) + (color_of(pc) != perspective);

    // King buckets run from 28..31 on the own first rank to 0..3 on the last,
    // files a to d and h to e alike.
    const Square    k      = Square(int(ksq) ^ (56 * perspective));
    const IndexType bucket = 4 * (7 - int(rank_of(k))) + std::min(int(file_of(k)), 7 - file_of(k));

    return K32H3::Base + block * K32H3::BlockDimensions + (bucket * 11 + plane) * SQUARE_NB
         + IndexType(int(s) ^ orientation(perspective, ksq));
}

bool requires_refresh(const DirtyPiece& dp, const MoveDelta& delta, Color perspective) {
    return delta.refresh || delta.blockChanged[perspective]
        || dp.pc == make_piece(perspective, KING);
}

void append_active(Color perspective, const Position& pos, IndexList& active) {
    const int      orient   = orientation(perspective, pos.square<KING>(perspective));
    const Bitboard occupied = pos.pieces();
    const Bitboard noKings  = occupied ^ pos.pieces(KING);
    const Bitboard noQueens = noKings ^ pos.pieces(QUEEN);

    for (Bitboard attackers = noKings; attackers;)
    {
        const Square from     = pop_lsb(attackers);
        const Piece  attacker = pos.piece_on(from);

        Bitboard targets;
        switch (type_of(attacker))
        {
        case PAWN :
            targets = PseudoAttacks[color_of(attacker)][from] & pos.pieces(KNIGHT, ROOK);
            break;
        case BISHOP :
        case ROOK :
            targets = attacks_bb(type_of(attacker), from, occupied) & noQueens;
            break;
        default :
            targets = attacks_bb(type_of(attacker), from, occupied) & noKings;
        }
        while (targets)
        {
            const Square to = pop_lsb(targets);
            active.push_back_if_lt(
              threat_index(perspective, orient, attacker, from, to, pos.piece_on(to)),
              FullThreats::Dimensions);
        }
    }

    append_pairs(perspective, orient, pos.pieces(PAWN),
                 {pos.pieces(WHITE, PAWN), pos.pieces(BLACK, PAWN)}, active);
}

void append_changed(Color             perspective,
                    Square            ksq,
                    IndexType         block,
                    const DirtyPiece& dp,
                    const MoveDelta&  delta,
                    IndexList&        removed,
                    IndexList&        added,
                    const i8*         weights) {
    const int orient = orientation(perspective, ksq);

    for (const DirtyThreat& t : delta.threats)
    {
        const IndexType index = threat_index(perspective, orient, t.pc(), t.pc_sq(),
                                             t.threatened_sq(), t.threatened_pc());
        prefetch(&weights[usize(index) * RowSize]);
        (t.add() ? added : removed).push_back_if_lt(index, FullThreats::Dimensions);
    }

    const auto &before = delta.pawnsBefore, &after = delta.pawnsAfter;
    append_pairs(perspective, orient,
                 (before[WHITE] & ~after[WHITE]) | (before[BLACK] & ~after[BLACK]), before, removed);
    append_pairs(perspective, orient,
                 (after[WHITE] & ~before[WHITE]) | (after[BLACK] & ~before[BLACK]), after, added);

    auto psq = [&](Square s, Piece pc) {
        const IndexType index = psq_index(perspective, s, pc, ksq, block);
        prefetch(&weights[usize(index) * RowSize]);
        return index;
    };

    removed.push_back(psq(dp.from, dp.pc));
    if (dp.remove_sq != SQ_NONE)
        removed.push_back(psq(dp.remove_sq, dp.remove_pc));

    if (dp.atomicBlast.size())
    {
        // The capturer explodes where it lands, so it is never added.
        const Square arrival = dp.to != SQ_NONE ? dp.to : dp.add_sq;
        for (const auto& blasted : dp.atomicBlast)
            if (blasted.square != arrival)
                removed.push_back(psq(blasted.square, blasted.pc));
        return;
    }

    if (dp.to != SQ_NONE)
        added.push_back(psq(dp.to, dp.pc));
    if (dp.add_sq != SQ_NONE)
        added.push_back(psq(dp.add_sq, dp.add_pc));
}

// ---------------------------------------------------------------------------

std::array<Piece, SQUARE_NB> pieces_of(const Position& pos) {
    std::array<Piece, SQUARE_NB> pieces;
    for (Square s = SQ_A1; s <= SQ_H8; ++s)
        pieces[s] = pos.piece_on(s);
    return pieces;
}

MoveBoard::MoveBoard(const Position& pos) :
    board(pieces_of(pos)) {
    byType[ALL_PIECES] = pos.pieces();
    for (PieceType pt = PAWN; pt <= KING; ++pt)
        byType[pt] = pos.pieces(pt);
    byColor[WHITE] = pos.pieces(WHITE);
    byColor[BLACK] = pos.pieces(BLACK);
}

IndexType MoveBoard::psq_block(Color perspective) const {
    return pieces(~perspective, QUEEN) ? 2 : pieces(ROOK, QUEEN) ? 1 : 0;
}

inline void MoveBoard::put(Piece pc, Square s) {
    board[s] = pc;
    byType[ALL_PIECES] |= square_bb(s);
    byType[type_of(pc)] |= square_bb(s);
    byColor[color_of(pc)] |= square_bb(s);
}

inline void MoveBoard::remove(Square s) {
    const Piece pc = board[s];
    byType[ALL_PIECES] ^= square_bb(s);
    byType[type_of(pc)] ^= square_bb(s);
    byColor[color_of(pc)] ^= square_bb(s);
    board[s] = NO_PIECE;
}

inline void MoveBoard::put(Piece pc, Square s, MoveDelta& delta) {
    put(pc, s);
    update_threats(pc, true, s, delta);
}

inline void MoveBoard::remove(Square s, MoveDelta& delta) {
    update_threats(board[s], false, s, delta);
    remove(s);
}

inline void MoveBoard::move(Square from, Square to, MoveDelta& delta) {
    const Piece    pc     = board[from];
    const Bitboard fromTo = square_bb(from) | square_bb(to);
    update_threats(pc, false, from, delta, fromTo);
    remove(from);
    put(pc, to);
    update_threats(pc, true, to, delta, fromTo);
}

// Upstream Position::update_piece_threats, for these features.
void MoveBoard::update_threats(
  Piece pc, bool putPiece, Square s, MoveDelta& delta, Bitboard noRaysContaining) const {
    const Bitboard occupied    = pieces();
    const Bitboard occupiedNoK = occupied ^ pieces(KING);
    const Bitboard rAttacks    = attacks_bb<ROOK>(s, occupied);
    const Bitboard bAttacks    = attacks_bb<BISHOP>(s, occupied);
    const bool     isKing      = type_of(pc) == KING;

    auto slider_threatens = [](Piece target, Piece slider) {
        return type_of(target) != QUEEN || type_of(slider) == QUEEN;
    };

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
            delta.threats.push_back({pc, board[to], s, to, putPiece});
        }

        Bitboard attackers = PseudoAttacks[KNIGHT][s] & pieces(KNIGHT);
        if (type_of(pc) == KNIGHT || type_of(pc) == ROOK)
            attackers |= (PseudoAttacks[WHITE][s] & pieces(BLACK, PAWN))
                       | (PseudoAttacks[BLACK][s] & pieces(WHITE, PAWN));
        while (attackers)
        {
            const Square from = pop_lsb(attackers);
            delta.threats.push_back({board[from], pc, from, s, putPiece});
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
        // A piece moving along the ray blocks it before and after.
        if (discovered && (ray & noRaysContaining) != noRaysContaining)
        {
            const Square to = lsb(discovered);
            if (slider_threatens(board[to], slider))
                delta.threats.push_back({slider, board[to], sliderSq, to, !putPiece});
        }
        if (!isKing && slider_threatens(pc, slider))
            delta.threats.push_back({slider, pc, sliderSq, s, putPiece});
    }
}

void MoveBoard::undo(const DirtyPiece& dp) {
    if (dp.atomicBlast.size())
    {
        // The capturer exploded where it landed.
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

void MoveBoard::undo(const DirtyPiece& dp, MoveDelta& delta) {
    delta.threats.clear();
    delta.refresh = false;

    const IndexType whiteBlock = psq_block(WHITE), blackBlock = psq_block(BLACK);
    delta.pawnsAfter = {pieces(WHITE, PAWN), pieces(BLACK, PAWN)};
    undo(dp);
    delta.pawnsBefore  = {pieces(WHITE, PAWN), pieces(BLACK, PAWN)};
    delta.blockChanged = {psq_block(WHITE) != whiteBlock, psq_block(BLACK) != blackBlock};

    // Make the move again, piece by piece. Any order gives the exact total.
    MoveBoard replay(*this);

    if (dp.atomicBlast.size())
    {
        const Square arrival = dp.to != SQ_NONE ? dp.to : dp.add_sq;

        auto explode = [&](Square s) {
            if (delta.threats.size() + MaxThreatsPerPiece > DirtyThreatCapacity)
                delta.refresh = true;
            else
                replay.remove(s, delta);
        };
        explode(dp.from);
        explode(dp.remove_sq);
        for (const auto& blasted : dp.atomicBlast)
            if (blasted.square != arrival)
                explode(blasted.square);
    }
    else if (dp.add_sq == SQ_NONE)
        replay.move(dp.from, dp.to, delta);
    else
    {
        // Promotion, or castling, where remove_sq and add_sq are the rook's.
        replay.remove(dp.from, delta);
        if (dp.remove_sq != SQ_NONE)
            replay.remove(dp.remove_sq, delta);
        if (dp.to != SQ_NONE)
            replay.put(dp.pc, dp.to, delta);
        replay.put(dp.add_pc, dp.add_sq, delta);
    }
}

}  // namespace Stockfish::Eval::NNUE::SFNNv20
