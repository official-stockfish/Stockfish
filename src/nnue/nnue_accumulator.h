/*
  Stockfish, a UCI chess playing engine derived from Glaurung 2.1
  Copyright (C) 2004-2026 The Stockfish developers (see AUTHORS file)

  Stockfish is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Stockfish is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

// Class for difference calculation of NNUE evaluation function

#ifndef NNUE_ACCUMULATOR_H_INCLUDED
#define NNUE_ACCUMULATOR_H_INCLUDED

#include <array>
#include <cstddef>
#include <cstring>

#include "../types.h"
#include "../misc.h"
#include "nnue_architecture.h"
#include "nnue_common.h"

namespace Stockfish {
class Position;
}

namespace Stockfish::Eval::NNUE {

class FeatureTransformer;

// Class that holds the result of affine transformation of input features,
// combined HalfKA + Threats
struct alignas(CacheLineSize) Accumulator {
    std::array<std::array<i16, L1>, COLOR_NB> accumulation;
};


// AccumulatorCaches struct provides per-thread accumulator caches, where each
// cache contains multiple entries for each of the possible king squares.
// When the accumulator needs to be refreshed, the cached entry is used to more
// efficiently update the accumulator, instead of rebuilding it from scratch.
// This idea was first described by Luecx (author of Koivisto) and
// is commonly referred to as "Finny Tables".
struct AccumulatorCaches {
    template<typename Network>
    AccumulatorCaches(const Network& network) {
        clear(network);
    }

    struct alignas(CacheLineSize) Entry {
        std::array<BiasType, L1>     accumulation;
        std::array<Piece, SQUARE_NB> pieces;
        Bitboard                     pieceBB;

        // To initialize a refresh entry, we set all its bitboards empty,
        // so we put the biases in the accumulation, without any weights on top
        void clear(const std::array<BiasType, L1>& biases) {
            accumulation = biases;
            std::memset(reinterpret_cast<std::byte*>(this) + offsetof(Entry, pieces), 0,
                        sizeof(Entry) - offsetof(Entry, pieces));
        }
    };

    template<typename Network>
    void clear(const Network& network) {
        for (auto& entries2D : entries)
            for (auto& entries1D : entries2D)
                for (auto& entry : entries1D)
                    entry.clear(network.featureTransformer.biases);
    }

    auto&       operator[](int psqBlock) { return entries[psqBlock]; }
    const auto& operator[](int psqBlock) const { return entries[psqBlock]; }

    std::array<std::array<std::array<Entry, COLOR_NB>, SQUARE_NB>, PSQFeatureSet::NumBlocks>
      entries;
};


struct AccumulatorState: public Accumulator, Dirties {
    PSQFeatureSet::BlockState blockBefore;

    // The position that the accumulation of each side was last computed for. It may be the current
    // one without an update: when a move is searched again with more depth or an open window, it is
    // often still the last one that was tried at this ply.
    std::array<Key, COLOR_NB> computedKey;

    bool computed(Color perspective) const { return computedKey[perspective] == key; }
    void set_computed(Color perspective) { computedKey[perspective] = key; }
};

class AccumulatorStack {
   public:
    static constexpr usize MaxSize = MAX_PLY + 1;

    AccumulatorStack() noexcept { reset(); }

    [[nodiscard]] const AccumulatorState& latest() const noexcept;

    void     reset() noexcept;
    Dirties& push(const Position& pos) noexcept;
    void     pop() noexcept;

    void evaluate(const Position&           pos,
                  const FeatureTransformer& featureTransformer,
                  // Silence spurious warning on GCC 10
                  [[maybe_unused]] AccumulatorCaches& cache) noexcept;

   private:
    [[nodiscard]] AccumulatorState& mut_latest() noexcept;

    void evaluate_side(Color                     perspective,
                       const Position&           pos,
                       const FeatureTransformer& featureTransformer,
                       // Silence spurious warning on GCC 10
                       [[maybe_unused]] AccumulatorCaches& cache,
                       usize                               last_usable_accum) noexcept;

    [[nodiscard]] bool try_hybrid_update(Color                     perspective,
                                         const Position&           pos,
                                         const FeatureTransformer& featureTransformer,
                                         AccumulatorCaches&        cache,
                                         usize                     idx) noexcept;

    [[nodiscard]] usize find_last_usable_accumulator(Color           perspective,
                                                     const Position& pos) const noexcept;

    [[nodiscard]] usize
    find_last_usable_accumulator(Color perspective, int psqBlock, usize idx) const noexcept;

    void forward_update_incremental(Color                     perspective,
                                    const Position&           pos,
                                    const FeatureTransformer& featureTransformer,
                                    const usize               begin) noexcept;

    void forward_update_incremental(Color                     perspective,
                                    Square                    ksq,
                                    int                       psqBlock,
                                    const FeatureTransformer& featureTransformer,
                                    const usize               begin,
                                    const usize               end) noexcept;

    void backward_update_incremental(Color                     perspective,
                                     const Position&           pos,
                                     const FeatureTransformer& featureTransformer,
                                     const usize               end) noexcept;

    void forward_update_incremental_both(const Position&           pos,
                                         const FeatureTransformer& featureTransformer,
                                         usize                     white_begin,
                                         usize                     black_begin) noexcept;

    std::array<AccumulatorState, MaxSize> accumulators;
    usize                                 size = 1;
};

}  // namespace Stockfish::Eval::NNUE

#endif  // NNUE_ACCUMULATOR_H_INCLUDED
