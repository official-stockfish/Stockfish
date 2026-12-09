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

// Input features and network structure used in NNUE evaluation function

#ifndef NNUE_ARCHITECTURE_H_INCLUDED
#define NNUE_ARCHITECTURE_H_INCLUDED

#include <algorithm>
#include <array>
#include <cstdint>
#include <iosfwd>

#include "features/k32h3.h"
#include "features/full_threats.h"
#include "features/pp_3wide.h"
#include "layers/affine_transform.h"
#include "layers/affine_transform_sparse_input.h"
#include "nnue_common.h"
#include "nnz_helper.h"

namespace Stockfish::Eval::NNUE {

// Input features used in evaluation function
using ThreatFeatureSet = Features::FullThreats;
using PairFeatureSet   = Features::PP_3Wide;
using PSQFeatureSet    = Features::K32H3;

// Number of input feature dimensions after conversion
constexpr IndexType L1 = 1024;
constexpr int       L2 = 32;
constexpr int       L3 = 16;

constexpr IndexType RawLayerStacks = 192;
constexpr IndexType LayerStacks    = RawLayerStacks;

struct NetworkArchitecture {
    static constexpr IndexType TransformedFeatureDimensions = L1;
    static constexpr int       ResidualBlocks               = 1;

    using First   = Layers::AffineTransformSparseInput<L1, L2>;
    using Reduce  = Layers::AffineTransform<2 * L2, L3, false>;
    using Project = Layers::AffineTransform<L3, L2, false>;
    using Readout = Layers::AffineTransform<2 * L2, 1, false>;

    struct Block {
        Reduce  reduce;
        Project project;
    };

    First                             first;
    std::array<Block, ResidualBlocks> blocks;
    Readout                           readout;

    static constexpr u32 get_hash_value() {
        constexpr u32 activationHash = 0x538D24C7u;
        u32           hash = First::get_hash_value(0xEC42E90Du ^ (L1 * 2)) + activationHash;
        for (int i = 0; i < ResidualBlocks; ++i)
        {
            hash = Reduce::get_hash_value(hash) + activationHash;
            hash = Project::get_hash_value(hash) + activationHash;
        }
        // Distinguish the sign-split activation layout.
        return Readout::get_hash_value(hash) ^ 0x6654121Cu;
    }

    bool read_parameters(std::istream& stream) {
        if (!first.read_parameters(stream))
            return false;
        for (auto& block : blocks)
            if (!block.reduce.read_parameters(stream) || !block.project.read_parameters(stream))
                return false;
        return readout.read_parameters(stream);
    }

    bool write_parameters(std::ostream& stream) const {
        if (!first.write_parameters(stream))
            return false;
        for (const auto& block : blocks)
            if (!block.reduce.write_parameters(stream) || !block.project.write_parameters(stream))
                return false;
        return readout.write_parameters(stream);
    }

    i32 propagate(const TransformedFeatureType* transformedFeatures,
                  const NNZInfo<L1>&            nnzInfo) const {
        alignas(CacheLineSize) First::OutputBuffer   state;
        alignas(CacheLineSize) Reduce::OutputBuffer  hidden;
        alignas(CacheLineSize) Project::OutputBuffer branch;
        alignas(CacheLineSize) Readout::OutputBuffer score;
        alignas(CacheLineSize) u8                    clipped[2 * L2];
        alignas(CacheLineSize) u8                    squared[Project::PaddedInputDimensions]{};

        constexpr int ResidualScaleBits = WeightScaleBits + 1;
        constexpr int HiddenOne          = HiddenOneVal << WeightScaleBits;
        constexpr int SquareShift       = 2 * WeightScaleBits + 7;
        constexpr i32 ResidualClipBound = (HiddenOneVal - 1) << ResidualScaleBits;
        auto          clip_state        = [&] {
            for (int i = 0; i < L2; ++i)
            {
                const i32 value = std::clamp(state[i], -ResidualClipBound, ResidualClipBound);
                clipped[i]      = u8(std::max(value, 0) >> ResidualScaleBits);
                clipped[i + L2] = u8(std::max(-value, 0) >> ResidualScaleBits);
            }
        };

        first.propagate(transformedFeatures, state, nnzInfo);
        for (const auto& block : blocks)
        {
            clip_state();
            block.reduce.propagate(clipped, hidden);
            for (int i = 0; i < L3; ++i)
            {
                const i32 positive = std::clamp(hidden[i], 0, HiddenOne);
                squared[i] = u8(std::min((positive * positive) >> SquareShift, HiddenOneVal - 1));
            }
            block.project.propagate(squared, branch);
            // The state is at scale 128 and the branch is at scale 64.
            for (int i = 0; i < L2; ++i)
                state[i] = (state[i] >> 1) + branch[i];
        }

        clip_state();
        readout.propagate(clipped, score);
        constexpr i64 denominator = HiddenOneVal * (1 << ResidualScaleBits);
        const i64     result      = i64(score[0]) + state[L2 - 2] - state[L2 - 1];
        return i32(result * 600 / denominator);
    }

    usize get_content_hash() const {
        usize h = 0;
        hash_combine(h, first.get_content_hash());
        for (const auto& block : blocks)
        {
            hash_combine(h, block.reduce.get_content_hash());
            hash_combine(h, block.project.get_content_hash());
        }
        hash_combine(h, readout.get_content_hash());
        hash_combine(h, get_hash_value());
        return h;
    }
};

}  // namespace Stockfish::Eval::NNUE

template<>
struct std::hash<Stockfish::Eval::NNUE::NetworkArchitecture> {
    Stockfish::usize
    operator()(const Stockfish::Eval::NNUE::NetworkArchitecture& arch) const noexcept {
        return arch.get_content_hash();
    }
};

#endif  // #ifndef NNUE_ARCHITECTURE_H_INCLUDED
