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

// All rows live in file order: threats, pawn pairs, piece-squares (3 blocks).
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

inline constexpr IndexType ThreatAndPPDimensions = FullThreats::Dimensions + PP3Wide::Dimensions;
static_assert(ThreatAndPPDimensions < 65536);

struct K32H3 {
    static constexpr u32       HashValue       = 0xab005cefu;
    static constexpr IndexType NumBlocks       = 3;
    static constexpr IndexType BlockDimensions = SQUARE_NB / 2 * 11 * SQUARE_NB;
    static constexpr IndexType Dimensions      = NumBlocks * BlockDimensions;
    static constexpr IndexType Base            = ThreatAndPPDimensions;
};
static_assert(K32H3::BlockDimensions < 65536);

inline constexpr IndexType TotalDimensions = K32H3::Base + K32H3::Dimensions;

// Weights of a feature.
inline constexpr IndexType RowSize = 1024;

// Compact 16-bit indices within a PSQ block (0..22527) or within the combined
// threat + pawn-pair table (0..64367).
using PsqIndexList    = ValueList<u16, 64>;
using ThreatIndexList = ValueList<u16, 384>;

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
// so 256 comfortably holds even a 10-piece explosion; overflow falls back to a
// full refresh.
inline constexpr usize DirtyThreatCapacity = 256;

// Metadata fields sit ahead of the 1 KB threat list so refresh/block checks
// share one cache line with DirtyPiece.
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

// Zero-copy 1-ply quiet move threat/pawn delta directly from `pos`.
void compute_quiet_delta(const Position&   pos,
                         const DirtyPiece& dp,
                         u8                whiteBlock,
                         u8                blackBlock,
                         MoveDelta&        delta) noexcept;

// The pieces of a position, on which moves are undone in a single pass to
// extract exact threat and pawn-pair deltas without board copies.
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

// Block-local piece-square feature index (0..22527).
u16 psq_local_index(Color perspective, Square s, Piece pc, Square ksq) noexcept;

bool requires_refresh(const DirtyPiece& dp,
                      const MoveDelta&  delta,
                      Color             perspective,
                      u8                blockAfter) noexcept;

// Active threat indices of the position (excluding pawn pairs, which use their
// own Finny cache).
void append_active_threats(Color perspective, const Position& pos, ThreatIndexList& active) noexcept;

// Pawn-pair indices changed between `before` and `after` for `perspective`.
void append_changed_pairs(Color                                 perspective,
                          Square                                ksq,
                          const std::array<Bitboard, COLOR_NB>& before,
                          const std::array<Bitboard, COLOR_NB>& after,
                          ThreatIndexList&                      removed,
                          ThreatIndexList&                      added,
                          const i8*                             thrWeights) noexcept;

// Threat + pawn-pair changes for one perspective (used by hybrid updates and
// single-side updates).
void append_changed_threats_and_pairs(Color             perspective,
                                      Square            ksq,
                                      const DirtyPiece& dp,
                                      const MoveDelta&  delta,
                                      ThreatIndexList&  thrRemoved,
                                      ThreatIndexList&  thrAdded,
                                      const i8*         thrWeights) noexcept;

// Piece-square changes for one perspective, prefetching `psqBlockWeights`.
void append_changed_psq(Color             perspective,
                        Square            ksq,
                        const DirtyPiece& dp,
                        PsqIndexList&     psqRemoved,
                        PsqIndexList&     psqAdded,
                        const i8*         psqBlockWeights) noexcept;

// Single-pass dual-perspective threat + pawn-pair + PSQ index extraction.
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
                         const i8*                               thrWeights) noexcept;

}  // namespace Stockfish::Eval::NNUE::SFNNv20

#endif  // SFNN_V20_FEATURES_H_INCLUDED
