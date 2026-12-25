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

// Active feature list for full refreshes, and compact list for 1-move deltas
// (<= 128 threats + <= 30 pawn pairs + <= 10 piece-squares = 168 < 192).
using ActiveIndexList = ValueList<IndexType, 384>;
using ChangeIndexList = ValueList<IndexType, 192>;
using PsqIndexList    = ValueList<IndexType, 64>;

// One attack that a move creates or removes (upstream 32-bit layout).
struct DirtyThreat {
    DirtyThreat() = default;
    DirtyThreat(Piece pc, Piece threatenedPc, Square pcSq, Square threatenedSq, bool add) :
        data((u32(add) << 31) | (u32(pc) << 20) | (u32(threatenedPc) << 16)
             | (u32(threatenedSq) << 8) | u32(pcSq)) {}

    u32    raw() const noexcept { return data; }
    Piece  pc() const noexcept { return Piece((data >> 20) & 0xf); }
    Piece  threatened_pc() const noexcept { return Piece((data >> 16) & 0xf); }
    Square threatened_sq() const noexcept { return Square((data >> 8) & 0xff); }
    Square pc_sq() const noexcept { return Square(data & 0xff); }
    bool   add() const noexcept { return data >> 31; }

   private:
    u32 data;
};

// Simultaneous blast removal emits no cancelling intermediate slider threats,
// so 128 comfortably holds real Atomic explosions while keeping AccumulatorState
// compact; any overflow falls back to a full refresh.
inline constexpr usize DirtyThreatCapacity = 128;

// Metadata fields sit ahead of the threat list so refresh/block checks share
// one cache line with DirtyPiece.
struct MoveDelta {
    std::array<u8, COLOR_NB>                    blockBefore;
    std::array<bool, COLOR_NB>                  kingExploded;
    bool                                        refresh;
    std::array<Bitboard, COLOR_NB>              pawnsBefore;
    ValueList<DirtyThreat, DirtyThreatCapacity> threats;
};

std::array<Piece, SQUARE_NB> pieces_of(const Position& pos) noexcept;

void undo_move_pieces(const DirtyPiece&             dp,
                      std::array<Piece, SQUARE_NB>& pieces,
                      Bitboard&                     pieceBB) noexcept;

// The pieces of a position, on which moves are undone in a single pass to
// extract exact threat and pawn-pair deltas without second board copies.
class MoveBoard {
   public:
    explicit MoveBoard(const Position& pos) noexcept;

    void undo(const DirtyPiece& dp) noexcept;

    // Undoes the move in one pass and fills delta with what it had changed.
    void undo(const DirtyPiece& dp, MoveDelta& delta) noexcept;

   private:
    Bitboard pieces() const noexcept { return byType[ALL_PIECES]; }
    Bitboard pieces(PieceType pt) const noexcept { return byType[pt]; }
    template<typename... PieceTypes>
    Bitboard pieces(PieceType pt, PieceTypes... pts) const noexcept {
        return byType[pt] | pieces(pts...);
    }
    Bitboard pieces(Color c, PieceType pt) const noexcept { return byColor[c] & byType[pt]; }

    u8 psq_block(Color perspective) const noexcept;

    void put(Piece pc, Square s) noexcept;
    void remove(Square s) noexcept;

    void update_threats(Piece      pc,
                        bool       addThreats,
                        Square     s,
                        MoveDelta& delta,
                        Bitboard   noRaysContaining = ~Bitboard(0)) noexcept;

    void remove_blast_threats(Bitboard exploded, MoveDelta& delta) noexcept;

    std::array<Piece, SQUARE_NB>        board;
    std::array<Bitboard, PIECE_TYPE_NB> byType;
    std::array<Bitboard, COLOR_NB>      byColor;
};

// 0: no rook or queen on the board, 1: some, but the opponent has no queen,
// 2: the opponent has a queen.
u8 psq_block(const Position& pos, Color perspective) noexcept;

IndexType psq_index(Color perspective, Square s, Piece pc, Square ksq, u8 block) noexcept;

bool requires_refresh(const DirtyPiece& dp,
                      const MoveDelta&  delta,
                      Color             perspective,
                      u8                blockAfter) noexcept;

// Active threat indices of the position (excluding pawn pairs, which use their
// own Finny cache).
void append_active_threats(Color perspective, const Position& pos, ActiveIndexList& active) noexcept;

// Pawn-pair indices changed between `before` and `after` for `perspective`.
void append_changed_pairs(Color                                 perspective,
                          Square                                ksq,
                          const std::array<Bitboard, COLOR_NB>& before,
                          const std::array<Bitboard, COLOR_NB>& after,
                          ActiveIndexList&                      removed,
                          ActiveIndexList&                      added,
                          const i8*                             weights) noexcept;

// Threat + pawn-pair changes for one perspective (used by hybrid updates).
void append_changed_threats_and_pairs(Color             perspective,
                                      Square            ksq,
                                      const DirtyPiece& dp,
                                      const MoveDelta&  delta,
                                      ChangeIndexList&  removed,
                                      ChangeIndexList&  added,
                                      const i8*         weights) noexcept;

// Full feature changes (PSQ + threats + pawn pairs) for one perspective.
void append_changed(Color             perspective,
                    Square            ksq,
                    u8                block,
                    const DirtyPiece& dp,
                    const MoveDelta&  delta,
                    ChangeIndexList&  removed,
                    ChangeIndexList&  added,
                    const i8*         weights) noexcept;

// Single-pass dual-perspective PSQ + threat + pawn-pair index extraction.
void append_changed_both(Square                                  whiteKsq,
                         Square                                  blackKsq,
                         u8                                      whiteBlock,
                         u8                                      blackBlock,
                         const DirtyPiece&                       dp,
                         const MoveDelta&                        delta,
                         std::array<ChangeIndexList, COLOR_NB>&  removed,
                         std::array<ChangeIndexList, COLOR_NB>&  added,
                         const i8*                               weights) noexcept;

}  // namespace Stockfish::Eval::NNUE::SFNNv20

#endif  // SFNN_V20_FEATURES_H_INCLUDED
