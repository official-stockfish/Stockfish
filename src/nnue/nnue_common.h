/*
  Stockfish, a UCI chess playing engine derived from Glaurung 2.1
  Copyright (C) 2004-2027 The Stockfish developers (see AUTHORS file)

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

// Constants used in NNUE evaluation function

#ifndef NNUE_COMMON_H_INCLUDED
#define NNUE_COMMON_H_INCLUDED

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <type_traits>

#include "../misc.h"
#include "../types.h"

#if defined(USE_AVX2)
    #include <immintrin.h>

#elif defined(USE_SSE41)
    #include <smmintrin.h>

#elif defined(USE_SSSE3)
    #include <tmmintrin.h>

#elif defined(USE_SSE2)
    #include <emmintrin.h>

#elif defined(USE_LASX)
    #include <lasxintrin.h>
    #include <lsxintrin.h>

#elif defined(USE_LSX)
    #include <lsxintrin.h>

#elif defined(USE_NEON)
    #include <arm_neon.h>
#endif

namespace Stockfish::Eval::NNUE {

using BiasType         = i16;
using ThreatWeightType = i8;
using WeightType       = i8;
using IndexType        = u32;

// Version of the evaluation file
constexpr u32 Version = 0x6A448AFAu;

// Constant used in evaluation value calculation
constexpr int WeightScaleBits = 6;
constexpr int FtMaxVal        = 255;
constexpr int HiddenOneVal    = 128;

// Size of cache line (in bytes)
constexpr usize CacheLineSize = 64;

// clang-format off
// Orient a square according to perspective
// Reflect kings on files a..d, so that it lands on e..h
alignas(CacheLineSize) inline constexpr u8 OrientTBL[SQUARE_NB] = {
    SQ_H1, SQ_H1, SQ_H1, SQ_H1, SQ_A1, SQ_A1, SQ_A1, SQ_A1,
    SQ_H1, SQ_H1, SQ_H1, SQ_H1, SQ_A1, SQ_A1, SQ_A1, SQ_A1,
    SQ_H1, SQ_H1, SQ_H1, SQ_H1, SQ_A1, SQ_A1, SQ_A1, SQ_A1,
    SQ_H1, SQ_H1, SQ_H1, SQ_H1, SQ_A1, SQ_A1, SQ_A1, SQ_A1,
    SQ_H1, SQ_H1, SQ_H1, SQ_H1, SQ_A1, SQ_A1, SQ_A1, SQ_A1,
    SQ_H1, SQ_H1, SQ_H1, SQ_H1, SQ_A1, SQ_A1, SQ_A1, SQ_A1,
    SQ_H1, SQ_H1, SQ_H1, SQ_H1, SQ_A1, SQ_A1, SQ_A1, SQ_A1,
    SQ_H1, SQ_H1, SQ_H1, SQ_H1, SQ_A1, SQ_A1, SQ_A1, SQ_A1,
};
// clang-format on


constexpr usize MaxSimdWidth = 32;

// Type of input feature after conversion
using TransformedFeatureType = u8;

// Round n up to be a multiple of base
template<typename IntType>
constexpr IntType ceil_to_multiple(IntType n, IntType base) {
    return (n + base - 1) / base * base;
}


// Utility to read an integer (signed or unsigned, any size)
// from a stream in little-endian order. We swap the byte order after the read if
// necessary to return a result with the byte ordering of the compiling machine.
template<typename IntType>
inline IntType read_little_endian(std::istream& stream) {
    IntType result;

    if (IsLittleEndian)
        stream.read(reinterpret_cast<char*>(&result), sizeof(IntType));
    else
    {
        u8                            u[sizeof(IntType)];
        std::make_unsigned_t<IntType> v = 0;

        stream.read(reinterpret_cast<char*>(u), sizeof(IntType));
        for (usize i = 0; i < sizeof(IntType); ++i)
            v = (v << 8) | u[sizeof(IntType) - i - 1];

        std::memcpy(&result, &v, sizeof(IntType));
    }

    return result;
}


// Read integers in bulk from a little-endian stream.
// This reads N integers from stream s and puts them in array out.
template<typename IntType>
inline void read_little_endian(std::istream& stream, IntType* out, usize count) {
    if (IsLittleEndian)
        stream.read(reinterpret_cast<char*>(out), sizeof(IntType) * count);
    else
        for (usize i = 0; i < count; ++i)
            out[i] = read_little_endian<IntType>(stream);
}


// The rows of weights that an update of an accumulator subtracts and adds. Both lists begin in the
// middle and grow outwards, so that in the end they lie side by side, whatever their sizes are.
struct RowLists {
    // Of each kind: 32 pieces, 256 threats and pawn pairs, and 96 trio rows. With the material
    // that Position::set() allows, a refresh has at most 232 threats and pawn pairs:
    // 80 + 8 * (16 - P) + 2 * P + P * (P - 1) / 2, for P <= 16 pawns.
    // An update has at most 96 threats and 120 pairs.
    static constexpr int   MaxRows = 32 + 256 + 96;
    static constexpr usize RowSize = 1024;

    const i8** removed = rows + MaxRows;  // the row listed last
    const i8** added   = rows + MaxRows;  // behind the row listed last
    const i8*  rows[2 * MaxRows + 1];

    // Points into itself, so there are no copies
    RowLists()                = default;
    RowLists(const RowLists&) = delete;

    // Lists a row to add or to subtract, if it is a valid one. There are no branches, as they
    // would be hard to predict: the row is written to both ends, and one of them moves on or none.
    void push(const i8* row, bool add, bool valid = true) {
        removed[-1] = row;
        *added      = row;
        removed -= valid & !add;
        added += valid & add;
    }

    // The index can be out of range, so don't form a pointer into the array
    static const i8* row(const i8* weights, usize index) {
        return reinterpret_cast<const i8*>(reinterpret_cast<std::uintptr_t>(weights)
                                           + index * RowSize);
    }

    // The same, and starts loading the row. The rows are spread over tables that don't fit in the
    // caches, so the hardware prefetcher can't predict where a row starts, but it follows once
    // the first lines are requested. An update walks all of its rows side by side, so these lines
    // are what it waits for. With AVX2 two of them are faster than four.
    static const i8* fetched_row(const i8* weights, usize index) {
#if defined(USE_AVX2)
        constexpr usize FetchedLines = 2;
#else
        constexpr usize FetchedLines = 4;
#endif
        const i8* r = row(weights, index);
        for (usize line = 0; line < FetchedLines; ++line)
            prefetch(r + line * CacheLineSize);
        return r;
    }

    // Changes the rows of threats and pawn pairs over to those of the other perspective: another
    // one of the same block of four, see FullThreats
    void turn(bool sameHalf) {
        const std::uintptr_t change = (sameHalf ? 1 : 3) * RowSize;

        for (const i8** r = removed; r < added; ++r)
            *r = reinterpret_cast<const i8*>(reinterpret_cast<std::uintptr_t>(*r) ^ change);
    }
};

}  // namespace Stockfish::Eval::NNUE

#endif  // #ifndef NNUE_COMMON_H_INCLUDED
