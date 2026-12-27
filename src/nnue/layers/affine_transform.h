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

// Definition of layer AffineTransform of NNUE evaluation function

#ifndef NNUE_LAYERS_AFFINE_TRANSFORM_H_INCLUDED
#define NNUE_LAYERS_AFFINE_TRANSFORM_H_INCLUDED

#include <cstdint>
#include <cstring>
#include <iostream>

#include "../../bitboard.h"
#include "../../memory.h"
#include "../nnue_common.h"
#include "../simd.h"

/*
  This file contains the definition for a fully connected layer (aka affine transform).

    - expected use-case is for when PaddedInputDimensions == 32 and InputDimensions <= 32.
      - that's why AVX512 is hard to implement
    - expected use-case is small layers
    - inputs are processed in chunks of 4, weights are respectively transposed
    - accumulation happens directly to int32s
*/

namespace Stockfish::Eval::NNUE::Layers {

#if defined(USE_SSSE3) || defined(USE_NEON_DOTPROD) || defined(USE_LSX) || defined(USE_LASX)
    #define ENABLE_SEQ_OPT
#endif

// Fallback implementation for older/other architectures.
// Requires the input to be padded to at least 16 values.
#if !defined(ENABLE_SEQ_OPT) && !defined(USE_RVV)

template<IndexType InputDimensions, IndexType PaddedInputDimensions, IndexType OutputDimensions>
static void
affine_transform_non_ssse3(i32* output, const i8* weights, const i32* biases, const u8* input) {
    #if defined(USE_SSE2) || defined(USE_NEON)
        #if defined(USE_SSE2)
    // At least a multiple of 16, with SSE2.
    constexpr IndexType NumChunks   = ceil_to_multiple<IndexType>(InputDimensions, 16) / 16;
    const __m128i       Zeros       = _mm_setzero_si128();
    const auto          inputVector = reinterpret_cast<const __m128i*>(input);

        #elif defined(USE_NEON)
    constexpr IndexType NumChunks   = ceil_to_multiple<IndexType>(InputDimensions, 16) / 16;
    const auto          inputVector = reinterpret_cast<const int8x8_t*>(input);
        #endif

    for (IndexType i = 0; i < OutputDimensions; ++i)
    {
        const IndexType offset = i * PaddedInputDimensions;

        #if defined(USE_SSE2)
        __m128i    sumLo = _mm_cvtsi32_si128(biases[i]);
        __m128i    sumHi = Zeros;
        const auto row   = reinterpret_cast<const __m128i*>(&weights[offset]);
        for (IndexType j = 0; j < NumChunks; ++j)
        {
            __m128i row_j           = _mm_load_si128(&row[j]);
            __m128i input_j         = _mm_load_si128(&inputVector[j]);
            __m128i extendedRowLo   = _mm_srai_epi16(_mm_unpacklo_epi8(row_j, row_j), 8);
            __m128i extendedRowHi   = _mm_srai_epi16(_mm_unpackhi_epi8(row_j, row_j), 8);
            __m128i extendedInputLo = _mm_unpacklo_epi8(input_j, Zeros);
            __m128i extendedInputHi = _mm_unpackhi_epi8(input_j, Zeros);
            __m128i productLo       = _mm_madd_epi16(extendedRowLo, extendedInputLo);
            __m128i productHi       = _mm_madd_epi16(extendedRowHi, extendedInputHi);
            sumLo                   = _mm_add_epi32(sumLo, productLo);
            sumHi                   = _mm_add_epi32(sumHi, productHi);
        }
        __m128i sum           = _mm_add_epi32(sumLo, sumHi);
        __m128i sumHigh_64    = _mm_shuffle_epi32(sum, _MM_SHUFFLE(1, 0, 3, 2));
        sum                   = _mm_add_epi32(sum, sumHigh_64);
        __m128i sum_second_32 = _mm_shufflelo_epi16(sum, _MM_SHUFFLE(1, 0, 3, 2));
        sum                   = _mm_add_epi32(sum, sum_second_32);
        output[i]             = _mm_cvtsi128_si32(sum);

        #elif defined(USE_NEON)

        int32x4_t  sum = {biases[i]};
        const auto row = reinterpret_cast<const SIMD::vec_i8x8_t*>(&weights[offset]);
        for (IndexType j = 0; j < NumChunks; ++j)
        {
            int16x8_t product = vmull_s8(inputVector[j * 2], row[j * 2]);
            product           = vmlal_s8(product, inputVector[j * 2 + 1], row[j * 2 + 1]);
            sum               = vpadalq_s16(sum, product);
        }
        output[i] = SIMD::neon_m128_reduce_add_epi32(sum);

        #endif
    }
    #else
    if constexpr (OutputDimensions == 1)
    {
        i32 sum = biases[0];
        for (IndexType i = 0; i < InputDimensions; ++i)
            sum += input[i] * weights[i];
        output[0] = sum;
        return;
    }

    std::memcpy(output, biases, sizeof(i32) * OutputDimensions);

    IndexType i = 0;
    if constexpr (Is64Bit)
    {
        for (; i + 8 <= InputDimensions; i += 8)
        {
            // Inputs are at most 127, so adding 127 sets each nonzero byte's high bit without carry.
            u64 group;
            std::memcpy(&group, input + i, sizeof(group));
            u64 bits = (group + 0x7F7F7F7F7F7F7F7FULL) & 0x8080808080808080ULL;
            while (bits)
            {
                const IndexType lane = pop_lsb(bits) / 8;
                const IndexType idx  = i + (IsLittleEndian ? lane : 7 - lane);
                const i8*       w    = &weights[idx * OutputDimensions];
                const int       in   = input[idx];
                for (IndexType j = 0; j < OutputDimensions; ++j)
                    output[j] += w[j] * in;
            }
        }
    }

    // Remaining inputs, or all inputs on 32-bit builds.
    for (; i < InputDimensions; ++i)
        if (input[i])
        {
            const i8* w  = &weights[i * OutputDimensions];
            const int in = input[i];
            for (IndexType j = 0; j < OutputDimensions; ++j)
                output[j] += w[j] * in;
        }
    #endif
}

#endif  // !ENABLE_SEQ_OPT

template<IndexType InDims, IndexType OutDims>
class AffineTransform {
   public:
    // Input/output type
    using InputType  = u8;
    using OutputType = i32;

    // Number of input/output dimensions
    static constexpr IndexType InputDimensions  = InDims;
    static constexpr IndexType OutputDimensions = OutDims;

    static constexpr IndexType PaddedInputDimensions =
      ceil_to_multiple<IndexType>(InputDimensions, MaxSimdWidth);
    static constexpr IndexType PaddedOutputDimensions =
      ceil_to_multiple<IndexType>(OutputDimensions, MaxSimdWidth);

    using OutputBuffer = OutputType[PaddedOutputDimensions];

    // Hash value embedded in the evaluation file
    static constexpr u32 get_hash_value(u32 prevHash) {
        u32 hashValue = 0xCC03DAE4u;
        hashValue += OutputDimensions;
        hashValue ^= prevHash >> 1;
        hashValue ^= prevHash << 31;
        return hashValue;
    }

    static constexpr IndexType get_weight_index_scrambled(IndexType i) {
        IndexType inputIndex = i % PaddedInputDimensions;

#if defined(USE_PAIR_ACTIVATIONS) || defined(USE_LASX)
        // At load time, pre-permute the weights to match the per-128-bit-lane interleaving that
        // the previous layer produces, either via SqrClippedReLU::propagate_pair() or via the
        // separate SqrClippedReLU/ClippedReLU propagate() calls, so no shuffle is needed at runtime.
        const IndexType block = inputIndex / 32;
        const IndexType chunk = (inputIndex % 32) / 4;
    #if defined(USE_AVX512)
        inputIndex = block * 32 + ((chunk % 4) * 2 + chunk / 4) * 4 + inputIndex % 4;
    #else
        inputIndex = block * 32 + ((chunk % 2) * 4 + chunk / 2) * 4 + inputIndex % 4;
    #endif
#endif
        return inputIndex / 4 * OutputDimensions * 4 + i / PaddedInputDimensions * 4
             + inputIndex % 4;
    }

    static constexpr IndexType get_weight_index(IndexType i) {
#ifdef ENABLE_SEQ_OPT
        return get_weight_index_scrambled(i);
#elif defined(USE_SSE2) || defined(USE_NEON) || defined(USE_RVV)
        return i;
#else
        return i % PaddedInputDimensions * OutputDimensions + i / PaddedInputDimensions;
#endif
    }

    // Tells in which order the weights lie in memory
    static usize get_layout_hash() {
        usize h = 0;
        for (IndexType i = 0; i < OutputDimensions * PaddedInputDimensions; ++i)
            hash_combine(h, get_weight_index(i));
        return h;
    }

    // Read network parameters
    bool read_parameters(std::istream& stream) {
        read_little_endian<BiasType>(stream, biases, OutputDimensions);

        // Read in bulk, as reading one weight at a time is slow
        WeightType buffer[OutputDimensions * PaddedInputDimensions];
        read_little_endian<WeightType>(stream, buffer, OutputDimensions * PaddedInputDimensions);
        for (IndexType i = 0; i < OutputDimensions * PaddedInputDimensions; ++i)
            weights[get_weight_index(i)] = buffer[i];

        return !stream.fail();
    }

    usize get_content_hash() const {
        usize h = 0;
        hash_combine(h, get_raw_data_hash(biases));
        hash_combine(h, get_raw_data_hash(weights));
        hash_combine(h, get_hash_value(0));
        return h;
    }

    // Forward propagation
    void propagate(const InputType* input, OutputType* output) const {

#ifdef ENABLE_SEQ_OPT

        if constexpr (OutputDimensions > 1)
        {
    #if defined(USE_AVX512)
            using vec_t = __m512i;
        #define vec_set_32 _mm512_set1_epi32
        #define vec_add_32 _mm512_add_epi32
        #define vec_add_dpbusd_32 SIMD::m512_add_dpbusd_epi32
    #elif defined(USE_AVX2)
            using vec_t = __m256i;
        #define vec_set_32 _mm256_set1_epi32
        #define vec_add_32 _mm256_add_epi32
        #define vec_add_dpbusd_32 SIMD::m256_add_dpbusd_epi32
    #elif defined(USE_SSSE3)
            using vec_t = __m128i;
        #define vec_set_32 _mm_set1_epi32
        #define vec_add_dpbusd_32 SIMD::m128_add_dpbusd_epi32
    #elif defined(USE_NEON_DOTPROD)
            using vec_t = int32x4_t;
        #define vec_set_32 vdupq_n_s32
        #define vec_add_dpbusd_32(acc, a, b) \
            SIMD::dotprod_m128_add_dpbusd_epi32(acc, vreinterpretq_s8_s32(a), \
                                                vreinterpretq_s8_s32(b))
    #elif defined(USE_LASX)
            using vec_t = __m256i;
        #define vec_set_32 __lasx_xvreplgr2vr_w
        #define vec_add_32 __lasx_xvadd_w
        #define vec_add_dpbusd_32 SIMD::lasx_m256_add_dpbusd_epi32
    #elif defined(USE_LSX)
            using vec_t = __m128i;
        #define vec_set_32 __lsx_vreplgr2vr_w
        #define vec_add_32 __lsx_vadd_w
        #define vec_add_dpbusd_32 SIMD::lsx_m128_add_dpbusd_epi32
    #endif
    #if defined(USE_LASX)
        #define vec_load_32(a) __lasx_xvldrepl_w(reinterpret_cast<const void*>(a), 0)
    #elif defined(USE_LSX)
        #define vec_load_32(a) __lsx_vldrepl_w(reinterpret_cast<const void*>(a), 0)
    #else
        #define vec_load_32(a) vec_set_32(load_as<i32>(a))
    #endif

            static constexpr IndexType OutputSimdWidth = sizeof(vec_t) / sizeof(OutputType);

            static_assert(OutputDimensions % OutputSimdWidth == 0);

            constexpr IndexType NumChunks = ceil_to_multiple<IndexType>(InputDimensions, 8) / 4;
            constexpr IndexType NumAccums = OutputDimensions / OutputSimdWidth;

    #if defined(USE_VNNI) || defined(USE_NEON_DOTPROD)
            constexpr IndexType NumRegs = 2 * NumAccums;
    #else
            constexpr IndexType NumRegs = NumAccums;
    #endif

            const vec_t* biasvec = reinterpret_cast<const vec_t*>(biases);
            vec_t        acc[NumRegs];
            UNROLLED_FOR (IndexType k = 0; k < NumAccums; ++k)
                acc[k] = biasvec[k];
            UNROLLED_FOR (IndexType k = NumAccums; k < NumRegs; ++k)
                acc[k] = vec_set_32(0);

            IndexType i = 0;
    #if defined(USE_VNNI) || defined(USE_NEON_DOTPROD)
            for (; i < NumChunks; i += 2)
            {
                const vec_t in0 = vec_load_32(input + i * sizeof(i32));
                const vec_t in1 = vec_load_32(input + (i + 1) * sizeof(i32));
                const auto  col0 =
                  reinterpret_cast<const vec_t*>(&weights[i * OutputDimensions * 4]);
                const auto col1 =
                  reinterpret_cast<const vec_t*>(&weights[(i + 1) * OutputDimensions * 4]);

                UNROLLED_FOR (IndexType k = 0; k < NumAccums; ++k)
                {
                    vec_add_dpbusd_32(acc[k], in0, col0[k]);
                    vec_add_dpbusd_32(acc[k + NumAccums], in1, col1[k]);
                }
            }

            UNROLLED_FOR (IndexType k = 0; k < NumAccums; ++k)
        #if defined(USE_NEON_DOTPROD)
                acc[k] = vaddq_s32(acc[k], acc[k + NumAccums]);
        #else
                acc[k] = vec_add_32(acc[k], acc[k + NumAccums]);
        #endif
    #endif
            for (; i < NumChunks; ++i)
            {
                const vec_t in0 = vec_load_32(input + i * sizeof(i32));
                const auto  col0 =
                  reinterpret_cast<const vec_t*>(&weights[i * OutputDimensions * 4]);

                UNROLLED_FOR (IndexType k = 0; k < NumAccums; ++k)
                    vec_add_dpbusd_32(acc[k], in0, col0[k]);
            }

            vec_t* outptr = reinterpret_cast<vec_t*>(output);
            UNROLLED_FOR (IndexType k = 0; k < NumAccums; ++k)
                outptr[k] = acc[k];

    #undef vec_set_32
    #undef vec_load_32
    #undef vec_add_dpbusd_32
        }
        else if constexpr (OutputDimensions == 1)
        {
    #if defined(USE_AVX2)
            using vec_t = __m256i;
        #define vec_setzero() _mm256_setzero_si256()
        #define vec_add_dpbusd_32 SIMD::m256_add_dpbusd_epi32
        #define vec_hadd SIMD::m256_hadd
    #elif defined(USE_SSSE3)
            using vec_t = __m128i;
        #define vec_setzero() _mm_setzero_si128()
        #define vec_add_dpbusd_32 SIMD::m128_add_dpbusd_epi32
        #define vec_hadd SIMD::m128_hadd
    #elif defined(USE_NEON_DOTPROD)
            using vec_t = int32x4_t;
        #define vec_setzero() vdupq_n_s32(0)
        #define vec_add_dpbusd_32(acc, a, b) \
            SIMD::dotprod_m128_add_dpbusd_epi32(acc, vreinterpretq_s8_s32(a), \
                                                vreinterpretq_s8_s32(b))
        #define vec_hadd SIMD::neon_m128_hadd
    #elif defined(USE_LASX)
            using vec_t = __m256i;
        #define vec_setzero() __lasx_xvldi(0)
        #define vec_add_dpbusd_32 SIMD::lasx_m256_add_dpbusd_epi32
        #define vec_hadd SIMD::lasx_m256_hadd
    #elif defined(USE_LSX)
            using vec_t = __m128i;
        #define vec_setzero() __lsx_vldi(0)
        #define vec_add_dpbusd_32 SIMD::lsx_m128_add_dpbusd_epi32
        #define vec_hadd SIMD::lsx_m128_hadd
    #endif

            const auto inputVector = reinterpret_cast<const vec_t*>(input);

            static constexpr IndexType InputSimdWidth = sizeof(vec_t) / sizeof(InputType);

            static_assert(PaddedInputDimensions % InputSimdWidth == 0);

            constexpr IndexType NumChunks = PaddedInputDimensions / InputSimdWidth;
            vec_t               sum0      = vec_setzero();
            const auto          row0      = reinterpret_cast<const vec_t*>(&weights[0]);

            for (int j = 0; j < int(NumChunks); ++j)
            {
                const vec_t in = inputVector[j];
                vec_add_dpbusd_32(sum0, in, row0[j]);
            }
            output[0] = vec_hadd(sum0, biases[0]);

    #undef vec_setzero
    #undef vec_add_dpbusd_32
    #undef vec_hadd
        }
#elif defined(USE_RVV)
        const i8* wIt = weights;

    #define RVV_PROPAGATE_SINGLE(m2, m1) \
        do \
        { \
            vint32m1_t     zero = __riscv_vmv_s_x_i32m1(0, 1); \
            usize          vl   = __riscv_vsetvl_e8##m1(InputDimensions); \
            vuint8##m1##_t in   = __riscv_vle8_v_u8##m1(input, vl); \
            for (IndexType i = 0; i < OutputDimensions; ++i, wIt += PaddedInputDimensions) \
            { \
                vint8##m1##_t  w    = __riscv_vle8_v_i8##m1(wIt, vl); \
                vint16##m2##_t prod = __riscv_vwmulsu(w, in, vl); \
                output[i]           = biases[i] + __riscv_vmv_x(__riscv_vwredsum(prod, zero, vl)); \
            } \
        } while (0)

        static usize VL1 = __riscv_vsetvlmax_e16m1();
        if (InputDimensions <= VL1)
            RVV_PROPAGATE_SINGLE(m1, mf2);
        else if (InputDimensions <= VL1 * 2)
            RVV_PROPAGATE_SINGLE(m2, m1);
        else if (InputDimensions <= VL1 * 4)
            RVV_PROPAGATE_SINGLE(m4, m2);
        else
        {
            for (IndexType i = 0; i < OutputDimensions; ++i, wIt += PaddedInputDimensions)
            {
                vint32m1_t sum = __riscv_vmv_s_x_i32m1(0, 1);
                for (IndexType vl, j = 0; j < InputDimensions; j += vl)
                {
                    vl              = __riscv_vsetvl_e8m2(InputDimensions - j);
                    vuint8m2_t in   = __riscv_vle8_v_u8m2(input + j, vl);
                    vint8m2_t  w    = __riscv_vle8_v_i8m2(wIt + j, vl);
                    vint16m4_t prod = __riscv_vwmulsu(w, in, vl);
                    sum             = __riscv_vwredsum(prod, sum, vl);
                }
                output[i] = biases[i] + __riscv_vmv_x(sum);
            }
        }

    #undef RVV_PROPAGATE_SINGLE
#else
        // Use old implementation for the other architectures.
        affine_transform_non_ssse3<InputDimensions, PaddedInputDimensions, OutputDimensions>(
          output, weights, biases, input);
#endif
    }

   private:
    using BiasType   = OutputType;
    using WeightType = i8;

    alignas(CacheLineSize) BiasType biases[OutputDimensions];
    alignas(CacheLineSize) WeightType weights[OutputDimensions * PaddedInputDimensions];
};

}  // namespace Stockfish::Eval::NNUE::Layers

#endif  // #ifndef NNUE_LAYERS_AFFINE_TRANSFORM_H_INCLUDED
