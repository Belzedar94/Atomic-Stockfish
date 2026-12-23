/*
  Atomic-Stockfish, a specialized Atomic Chess engine derived from Stockfish
  Copyright (C) 2004-2026 The Stockfish developers (see AUTHORS file)

  Atomic-Stockfish is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.
*/

// Reader and evaluation of Atomic networks in Stockfish's SFNNv20 design, the
// file format of varifish's Atomic networks: chess's, with its feature hash
// xored with "Atom". There is no PSQT output, all weights are 8-bit, and a file
// stores some of 192 layer stacks and says which one replaces each of the rest.

#ifndef SFNN_V20_NETWORK_H_INCLUDED
#define SFNN_V20_NETWORK_H_INCLUDED

#include <array>
#include <iosfwd>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>

#include "../../types.h"
#include "../atomic_v2/architecture.h"
#include "../atomic_v2/nnz_helper.h"
#include "../nnue_common.h"
#include "features.h"

namespace Stockfish {
class Position;
}

namespace Stockfish::Eval::NNUE {
struct NnueEvalTrace;
}

namespace Stockfish::Eval::NNUE::SFNNv20 {

// The dense layers and their arithmetic are the ones AtomicNNUEV2 already uses.
using NetworkArchitecture = AtomicV2::NetworkArchitecture;
using NetworkOutput       = std::tuple<Value, Value>;
using RawNetworkOutput    = std::tuple<i32, i32>;

inline constexpr IndexType L1             = NetworkArchitecture::TransformedFeatureDimensions;
inline constexpr IndexType RawLayerStacks = 192;
static_assert(L1 == RowSize);
inline constexpr int       FtMaxVal       = 255;

inline constexpr u32 FileVersion         = 0x6A448AFAu;
inline constexpr u32 AtomicHash          = 0x41746F6Du;  // "Atom"
inline constexpr u32 LayerStackTableHash = 0x5A7AB1E5u;

constexpr u32 combine_hash(u32 h, u32 component) { return ((h << 1) | (h >> 31)) ^ component; }

inline constexpr u32 FeatureTransformerHash =
  combine_hash(combine_hash(FullThreats::HashValue, PP3Wide::HashValue), K32H3::HashValue)
  ^ (L1 * 2) ^ AtomicHash;
inline constexpr u32 ArchitectureHash = NetworkArchitecture::get_hash_value();
inline constexpr u32 NetworkHash = FeatureTransformerHash ^ ArchitectureHash ^ LayerStackTableHash;

class Network;

struct AccumulatorState {
    alignas(CacheLineSize) std::array<std::array<i16, L1>, COLOR_NB> accumulation;
    std::array<bool, COLOR_NB> computed{};
    bool                       hasDelta = false;
    DirtyPiece                 dirtyPiece;
    MoveDelta                  delta;
};

// Finny tables of the piece-squares (by block and king square) plus 4 pawn-pair
// Finny cache entries (by perspective and king half of the board).
struct AccumulatorCaches {
    struct alignas(CacheLineSize) Entry {
        std::array<i16, L1>          accumulation;
        std::array<Piece, SQUARE_NB> pieces;
        Bitboard                     pieceBB;
    };

    struct alignas(CacheLineSize) PairEntry {
        std::array<i16, L1>            accumulation;
        std::array<Bitboard, COLOR_NB> pawns;
    };

    explicit AccumulatorCaches(const Network& network) { clear(network); }
    void clear(const Network& network);

    std::array<std::array<std::array<Entry, COLOR_NB>, SQUARE_NB>, K32H3::NumBlocks> entries;
    std::array<std::array<PairEntry, 2>, COLOR_NB>                                   pairs;
};

class AccumulatorStack {
   public:
    static constexpr usize MaxSize = MAX_PLY + 1;

    [[nodiscard]] const AccumulatorState& latest() const noexcept { return accumulators[size - 1]; }

    void        reset() noexcept;
    DirtyPiece& push() noexcept;
    void        pop() noexcept;

    void evaluate(const Position& pos, const Network& network, AccumulatorCaches& caches) noexcept;

   private:
    void prepare_deltas(const Position& pos, u8 whiteBlock, u8 blackBlock, bool canHybrid) noexcept;

    usize find_last_usable(Color perspective, u8 targetBlock, usize startIdx) const noexcept;

    void forward_update_range(Color          perspective,
                              Square         ksq,
                              u8             block,
                              const Network& network,
                              usize          begin,
                              usize          end) noexcept;

    void backward_update_range(Color          perspective,
                               Square         ksq,
                               u8             block,
                               const Network& network,
                               usize          end) noexcept;

    void forward_update_both(const Position& pos,
                             const Network&  network,
                             usize           whiteBegin,
                             usize           blackBegin,
                             u8              whiteBlock,
                             u8              blackBlock) noexcept;

    bool try_hybrid_update(Color              perspective,
                           const Position&    pos,
                           const Network&     network,
                           AccumulatorCaches& caches,
                           usize              idx,
                           u8                 block,
                           bool               canHybrid) noexcept;

    void refresh_side(Color              perspective,
                      const Position&    pos,
                      const Network&     network,
                      AccumulatorCaches& caches,
                      u8                 block) noexcept;

    void evaluate_side(Color              perspective,
                       const Position&    pos,
                       const Network&     network,
                       AccumulatorCaches& caches,
                       usize              lastUsable,
                       u8                 block,
                       bool               canHybrid) noexcept;

    std::array<AccumulatorState, MaxSize> accumulators;
    usize                                 size = 1;
};

class Network {
   public:
    Network() = default;

    // Whether the file starts as one of these. A stream is rewound.
    static bool probe(std::string_view file);
    static bool probe(std::istream& stream);

    bool load(std::istream& stream, std::string& description, std::string& error);
    bool save(std::ostream& stream, std::string_view description) const;

    [[nodiscard]] bool        initialized() const noexcept { return storedStacks != 0; }
    [[nodiscard]] usize       get_content_hash() const noexcept;
    [[nodiscard]] std::string shape() const;

    [[nodiscard]] const i8* threat_and_pp_weights() const noexcept {
        return threatAndPPWeights.data();
    }
    [[nodiscard]] const i8* psq_weights(u8 block) const noexcept {
        return psqWeights[block].data();
    }

    [[nodiscard]] RawNetworkOutput
    evaluate_raw(const Position& pos, AccumulatorStack& stack, AccumulatorCaches& caches) const;
    [[nodiscard]] NetworkOutput
    evaluate(const Position& pos, AccumulatorStack& stack, AccumulatorCaches& caches) const;
    [[nodiscard]] NnueEvalTrace
    trace_evaluate(const Position& pos, AccumulatorStack& stack, AccumulatorCaches& caches) const;

   private:
    friend class AccumulatorStack;
    friend struct AccumulatorCaches;

    void transform(const AccumulatorState& state,
                   Color                   sideToMove,
                   TransformedFeatureType* output,
                   AtomicV2::NNZInfo<L1>&  nnzInfo) const;

    // Split into threat+PP weights (64368 rows) and 3 PSQ block slices (22528
    // rows each) so all feature index lists fit in 16-bit integers.
    alignas(CacheLineSize) std::array<i16, L1> biases;
    alignas(CacheLineSize) std::array<i8, usize(ThreatAndPPDimensions) * L1> threatAndPPWeights;
    alignas(CacheLineSize)
      std::array<std::array<i8, usize(K32H3::BlockDimensions) * L1>, K32H3::NumBlocks> psqWeights;

    std::array<NetworkArchitecture, RawLayerStacks> stacks;
    std::array<u16, RawLayerStacks>                 fallback;  // the raw stack used instead
    std::array<u16, RawLayerStacks>                 stored;    // its place in `stacks`
    u32                                             storedStacks = 0;
};

static_assert(std::is_trivially_copyable_v<Network>);
static_assert(std::is_trivially_destructible_v<Network>);

}  // namespace Stockfish::Eval::NNUE::SFNNv20

#endif  // SFNN_V20_NETWORK_H_INCLUDED
