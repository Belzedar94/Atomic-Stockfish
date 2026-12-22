/*
  Atomic-Stockfish, a specialized Atomic Chess engine derived from Stockfish
  Copyright (C) 2004-2026 The Stockfish developers (see AUTHORS file)

  Atomic-Stockfish is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

// Input features of Stockfish's SFNNv20 networks (FullThreats + PP_3Wide +
// K32H3), under Atomic's rules. The indexing is upstream's; what differs is how
// a move changes them, since a capture removes up to ten pieces:
//  - K32H3: piece-squares by own king bucket and by the heavy pieces left.
//  - FullThreats: attacks between pieces. Kings neither attack nor are attacked.
//  - PP_3Wide: pairs of pawns on the same or adjacent files. Blasts spare pawns.
// A capture that would explode the capturer's own king is still a threat, as in
// the networks varifish trains (https://github.com/aiorla/varifish).

#ifndef SFNN_V20_FEATURES_H_INCLUDED
#define SFNN_V20_FEATURES_H_INCLUDED

#include <array>

#include "../../misc.h"
#include "../../types.h"
#include "../nnue_common.h"

namespace Stockfish {
class Position;
}

namespace Stockfish::Eval::NNUE::SFNNv20 {

// All rows live in one table, in file order: threats, pawn pairs, piece-squares.
struct FullThreats {
    static constexpr u32       HashValue  = 0x2c41eaeau;
    static constexpr IndexType Dimensions = 59808;
};

struct PP3Wide {
    static constexpr u32       HashValue  = 0x5c80fa69u;
    static constexpr IndexType PawnIds    = COLOR_NB * 48;
    static constexpr IndexType Dimensions = PawnIds * (PawnIds - 1) / 2;
    static constexpr IndexType Base       = FullThreats::Dimensions;
};

struct K32H3 {
    static constexpr u32       HashValue       = 0xab005cefu;
    static constexpr IndexType NumBlocks       = 3;
    static constexpr IndexType BlockDimensions = SQUARE_NB / 2 * 11 * SQUARE_NB;
    static constexpr IndexType Dimensions      = NumBlocks * BlockDimensions;
    static constexpr IndexType Base            = PP3Wide::Base + PP3Wide::Dimensions;
};

inline constexpr IndexType TotalDimensions = K32H3::Base + K32H3::Dimensions;

// Weights of a feature.
inline constexpr IndexType RowSize = 1024;

// Threats and pawn pairs of a crowded position, with room to spare.
using IndexList = ValueList<IndexType, 384>;

// One attack that a move creates or removes (upstream layout).
struct DirtyThreat {
    DirtyThreat() = default;
    DirtyThreat(Piece pc, Piece threatenedPc, Square pcSq, Square threatenedSq, bool add) :
        data((u32(add) << 31) | (u32(pc) << 20) | (u32(threatenedPc) << 16)
             | (u32(threatenedSq) << 8) | u32(pcSq)) {}

    Piece  pc() const { return Piece(data >> 20 & 0xf); }
    Piece  threatened_pc() const { return Piece(data >> 16 & 0xf); }
    Square threatened_sq() const { return Square(data >> 8 & 0xff); }
    Square pc_sq() const { return Square(data & 0xff); }
    bool   add() const { return data >> 31; }

   private:
    u32 data;
};

// Placing or removing one piece changes at most 8 outgoing, 16 incoming and 8
// discovered threats (upstream bound). A capture whose list could overflow
// refreshes the accumulator instead.
inline constexpr usize MaxThreatsPerPiece  = 32;
inline constexpr usize DirtyThreatCapacity = 160;

// What a move changed besides the DirtyPiece itself.
struct MoveDelta {
    ValueList<DirtyThreat, DirtyThreatCapacity> threats;
    std::array<Bitboard, COLOR_NB>              pawnsBefore, pawnsAfter;
    std::array<bool, COLOR_NB>                  blockChanged;
    bool                                        refresh;
};

std::array<Piece, SQUARE_NB> pieces_of(const Position& pos);

// The pieces of a position, on which the moves that led to it can be undone,
// to find what each of them changed.
class MoveBoard {
   public:
    explicit MoveBoard(const Position& pos);

    void undo(const DirtyPiece& dp);

    // Undoes the move and fills delta with what it had changed.
    void undo(const DirtyPiece& dp, MoveDelta& delta);

   private:
    Bitboard pieces() const { return byType[ALL_PIECES]; }
    Bitboard pieces(PieceType pt) const { return byType[pt]; }
    template<typename... PieceTypes>
    Bitboard pieces(PieceType pt, PieceTypes... pts) const {
        return byType[pt] | pieces(pts...);
    }
    Bitboard pieces(Color c, PieceType pt) const { return byColor[c] & byType[pt]; }

    IndexType psq_block(Color perspective) const;

    void put(Piece pc, Square s);
    void remove(Square s);

    // The same, noting the threats that appear and disappear.
    void put(Piece pc, Square s, MoveDelta& delta);
    void remove(Square s, MoveDelta& delta);
    void move(Square from, Square to, MoveDelta& delta);
    void update_threats(Piece      pc,
                        bool       putPiece,
                        Square     s,
                        MoveDelta& delta,
                        Bitboard   noRaysContaining = ~Bitboard(0)) const;

    std::array<Piece, SQUARE_NB>        board;
    std::array<Bitboard, PIECE_TYPE_NB> byType;
    std::array<Bitboard, COLOR_NB>      byColor;
};

// 0: no rook or queen on the board, 1: some, but the opponent has no queen,
// 2: the opponent has a queen.
IndexType psq_block(const Position& pos, Color perspective);

IndexType psq_index(Color perspective, Square s, Piece pc, Square ksq, IndexType block);

bool requires_refresh(const DirtyPiece& dp, const MoveDelta& delta, Color perspective);

// Threats and pawn pairs of the position.
void append_active(Color perspective, const Position& pos, IndexList& active);

// Every row that the move removes and adds, piece-squares included. The rows of
// weights are only prefetched.
void append_changed(Color             perspective,
                    Square            ksq,
                    IndexType         block,
                    const DirtyPiece& dp,
                    const MoveDelta&  delta,
                    IndexList&        removed,
                    IndexList&        added,
                    const i8*         weights);

}  // namespace Stockfish::Eval::NNUE::SFNNv20

#endif  // SFNN_V20_FEATURES_H_INCLUDED
