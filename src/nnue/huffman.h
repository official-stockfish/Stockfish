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

// Canonical Huffman decoding for NNUE weight arrays

#ifndef NNUE_HUFFMAN_H_INCLUDED
#define NNUE_HUFFMAN_H_INCLUDED

#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>
#include <limits>
#include <type_traits>
#include <vector>

#include "nnue_common.h"

namespace Stockfish::Eval::NNUE {

// Each compressed block is stored as:
//   magic string, i32 min, i32 max, u32 byteCount,
//   (max - min + 1) code lengths (one byte each, 0 marks an unused symbol),
//   three u32 byte lengths for the first three streams,
//   byteCount bytes of four byte-aligned MSB-first streams sharing one codebook.
constexpr const char  HuffmanMagicString[]   = "COMPRESSED_HUFFMAN";
constexpr const usize HuffmanMagicStringSize = sizeof(HuffmanMagicString) - 1;
constexpr usize       HuffmanStreams         = 4;

// A decode table entry packs the code length above the symbol, so this bounds
// the value range an array may span
constexpr u32 HuffmanSymbolBits  = 24;
constexpr u32 HuffmanMaxAlphabet = 1u << HuffmanSymbolBits;

// Three maximum-length codes fit in a 64-bit window at any bit offset.
constexpr u32 HuffmanMaxLength = 16;
constexpr u32 HuffmanTableSize = 1u << HuffmanMaxLength;

// Long arrays are coded as independent blocks of about this many symbols, each
// with its own table, since the statistics drift along the larger ones. Both
// sides derive the split from the element count alone, so it cannot desync.
constexpr usize HuffmanBlockSymbols = 1 << 17;

// Symbols in the block starting at done, of an array of count elements
inline usize huffman_block_size(usize count, usize done) {
    const usize base = count / std::max<usize>(1, count / HuffmanBlockSymbols);
    return count - done < 2 * base ? count - done : base;
}

// Split at symbol boundaries so the decoder knows each stream's output range.
inline std::array<usize, HuffmanStreams + 1> huffman_stream_offsets(usize count) {
    std::array<usize, HuffmanStreams + 1> offsets{};
    for (usize i = 1; i <= HuffmanStreams; ++i)
        offsets[i] = i * count / HuffmanStreams;
    return offsets;
}

// Reverses the byte order of a 64 bit value, compiled to a single bswap
inline u64 huffman_byte_swap(u64 v) {
    v = ((v & 0x00ff00ff00ff00ffull) << 8) | ((v >> 8) & 0x00ff00ff00ff00ffull);
    v = ((v & 0x0000ffff0000ffffull) << 16) | ((v >> 16) & 0x0000ffff0000ffffull);
    return (v << 32) | (v >> 32);
}

struct HuffmanBitReader {
    const u8* data;
    u32       byteCount;
    u32       bitPos = 0;
    u64       acc    = 0;

    // Align the next bit to the MSB. Zero-extend lookahead at the stream boundary.
    void refill() {
        const u32 pos   = bitPos / 8;
        u64       chunk = 0;
        if (pos + sizeof(chunk) <= byteCount)
            std::memcpy(&chunk, data + pos, sizeof(chunk));
        else if (pos < byteCount)
            std::memcpy(&chunk, data + pos, byteCount - pos);

        if (IsLittleEndian)
            chunk = huffman_byte_swap(chunk);
        acc = chunk << (bitPos % 8);
    }

    u32 peek(u32 bits) const { return u32(acc >> (64 - bits)); }

    void consume(u32 length) {
        acc <<= length;
        bitPos += length;
    }

    bool at_end() const { return (bitPos + 7) / 8 == byteCount; }
};

// Visits symbols in canonical-code order
template<typename Func>
inline void huffman_for_each_code(const std::vector<u8>& lengths, Func&& func) {

    std::array<u32, HuffmanMaxLength + 2> countOfLength{};
    for (u8 length : lengths)
        if (length != 0)
            ++countOfLength[length];

    std::array<u32, HuffmanMaxLength + 2> nextCode{};
    u32                                   code = 0;
    for (u32 length = 1; length <= HuffmanMaxLength; ++length)
    {
        code             = (code + countOfLength[length - 1]) << 1;
        nextCode[length] = code;
    }

    for (usize s = 0; s < lengths.size(); ++s)
        if (lengths[s] != 0)
        {
            const u32 length = lengths[s];
            func(s, nextCode[length]++, length);
        }
}

template<typename IntType>
inline void read_huffman_block(std::istream&     stream,
                               IntType*          out,
                               usize             count,
                               std::vector<u32>& table,
                               std::vector<u8>&  payload) {

    static_assert(std::is_signed_v<IntType>, "Not implemented for unsigned types");
    static_assert(sizeof(IntType) <= 4, "Not implemented for types larger than 32 bit");

    char magic[HuffmanMagicStringSize];
    stream.read(magic, HuffmanMagicStringSize);
    if (!stream || std::memcmp(HuffmanMagicString, magic, HuffmanMagicStringSize) != 0)
    {
        stream.setstate(std::ios::failbit);
        return;
    }

    const i32 lo        = read_little_endian<i32>(stream);
    const i32 hi        = read_little_endian<i32>(stream);
    const u32 byteCount = read_little_endian<u32>(stream);

    const i64 alphabetSize = i64(hi) - lo + 1;
    if (!stream || lo < std::numeric_limits<IntType>::min()
        || hi > std::numeric_limits<IntType>::max() || alphabetSize <= 0
        || alphabetSize > HuffmanMaxAlphabet || byteCount < (count + 7) / 8
        || byteCount > (count * HuffmanMaxLength + 7) / 8)
    {
        stream.setstate(std::ios::failbit);
        return;
    }

    std::vector<u8> lengths(static_cast<usize>(alphabetSize));
    stream.read(reinterpret_cast<char*>(lengths.data()), lengths.size());
    if (!stream)
        return;

    const u32 tableBits = *std::max_element(lengths.begin(), lengths.end());
    if (tableBits > HuffmanMaxLength)
    {
        stream.setstate(std::ios::failbit);
        return;
    }

    u64 occupied = 0;
    for (u8 length : lengths)
        if (length != 0)
            occupied += u64(1) << (tableBits - length);

    // A single symbol uses code 0 of length 1. All other valid tables are complete.
    if (tableBits == 1 && occupied == 1)
        table[1] = 0;
    else if (occupied != (u64(1) << tableBits))
    {
        stream.setstate(std::ios::failbit);
        return;
    }

    huffman_for_each_code(lengths, [&](usize s, u32 code, u32 length) {
        const u32 shift = tableBits - length;
        std::fill_n(table.begin() + (code << shift), usize(1) << shift,
                    (length << HuffmanSymbolBits) | u32(s));
    });

    std::array<u32, HuffmanStreams - 1> sizes{};
    read_little_endian(stream, sizes.data(), sizes.size());
    if (!stream)
        return;

    const auto                                  offsets = huffman_stream_offsets(count);
    std::array<HuffmanBitReader, HuffmanStreams> readers;
    payload.resize(byteCount);
    u32 pos = 0;
    for (usize lane = 0; lane < HuffmanStreams; ++lane)
    {
        const usize n    = offsets[lane + 1] - offsets[lane];
        const u32   size = lane < sizes.size() ? sizes[lane] : byteCount - pos;
        if (size > byteCount - pos || size < (n + 7) / 8 || size > (n * tableBits + 7) / 8)
        {
            stream.setstate(std::ios::failbit);
            return;
        }
        readers[lane] = {payload.data() + pos, size};
        pos += size;
    }

    stream.read(reinterpret_cast<char*>(payload.data()), byteCount);
    if (!stream)
        return;

    bool       valid  = true;
    const auto decode = [&](usize lane, usize i) {
        auto&     reader = readers[lane];
        const u32 entry  = table[reader.peek(tableBits)];
        valid &= entry != 0;
        out[offsets[lane] + i] = IntType(i64(entry & (HuffmanMaxAlphabet - 1)) + lo);
        reader.consume(entry >> HuffmanSymbolBits);
    };

    // Interleave four independent lookup chains, three symbols per refill.
    usize i = 0;
    for (; i + 3 <= count / HuffmanStreams; i += 3)
    {
        UNROLLED_FOR (usize lane = 0; lane < HuffmanStreams; ++lane)
            readers[lane].refill();
        UNROLLED_FOR (usize j = 0; j < 3; ++j)
        {
            UNROLLED_FOR (usize lane = 0; lane < HuffmanStreams; ++lane)
                decode(lane, i + j);
        }
    }

    for (usize lane = 0; lane < HuffmanStreams; ++lane)
    {
        for (usize j = i; j < offsets[lane + 1] - offsets[lane]; ++j)
        {
            readers[lane].refill();
            decode(lane, j);
        }
        valid &= readers[lane].at_end();
    }
    if (!valid)
        stream.setstate(std::ios::failbit);
}

// Read signed integers from a stream compressed with canonical Huffman coding.
template<typename IntType>
inline void read_huffman(std::istream& stream, IntType* out, usize count) {
    std::vector<u32> table(HuffmanTableSize);
    std::vector<u8>  payload;

    for (usize done = 0; stream && done < count;)
    {
        const usize n = huffman_block_size(count, done);
        read_huffman_block(stream, out + done, n, table, payload);
        done += n;
    }
}

}  // namespace Stockfish::Eval::NNUE

#endif  // #ifndef NNUE_HUFFMAN_H_INCLUDED
