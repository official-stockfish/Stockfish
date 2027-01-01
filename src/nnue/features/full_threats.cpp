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

//Definition of input features FullThreats of NNUE evaluation function

#include "full_threats.h"

#include <array>
#include <initializer_list>
#include <vector>

#include "../../attacks.h"
#include "../../bitboard.h"
#include "../../misc.h"
#include "../../position.h"
#include "../../types.h"
#include "../nnue_common.h"

namespace Stockfish::Eval::NNUE::Features {

struct alignas(64) ThreatLUTs {
    // [attacker][attacked][from < to]
    std::array<std::array<std::array<u32, 2>, PIECE_NB>, PIECE_NB> lut1{};
    // [pt][from][to]
    std::array<std::array<std::array<u16, SQUARE_NB>, SQUARE_NB>, PIECE_TYPE_NB> lut2{};
    // [pt][from]: threats of such a piece on the squares of the files a to d before this one
    std::array<std::array<u16, SQUARE_NB>, PIECE_TYPE_NB> before{};
};

constexpr std::array<Piece, 12> AllPieces = {
  W_PAWN, W_KNIGHT, W_BISHOP, W_ROOK, W_QUEEN, W_KING,
  B_PAWN, B_KNIGHT, B_BISHOP, B_ROOK, B_QUEEN, B_KING,
};

constexpr auto init_threat_luts() {
    ThreatLUTs                     tables{};
    std::array<u16, PIECE_TYPE_NB> offsets{};

    for (PieceType pt : {PAWN, KNIGHT, BISHOP, ROOK, QUEEN, KING})
    {
        u16 offset = 0, before = 0;
        for (Square from = SQ_A1; from <= SQ_H8; ++from)
        {
            // Pawns attack downward for lower targets, upward for higher ones
            const Bitboard below = Attacks::attacks_bb(pt, from, BLACK);
            const Bitboard above = Attacks::attacks_bb(pt, from, WHITE);
            auto&          row   = tables.lut2[pt][from];

            for (Square to = SQ_A1; to <= SQ_H8; ++to)
                row[to] =
                  offset + constexpr_popcount(((1ULL << to) - 1) & (to < from ? below : above));

            tables.before[pt][from] = before;

            if (pt != PAWN || (from >= SQ_A2 && from <= SQ_H7))
            {
                offset += constexpr_popcount(above);
                before += file_of(from) < FILE_E ? constexpr_popcount(above) : 0;
            }
        }

        offsets[pt] = offset;
    }

    IndexType cumulativeOffset = 0;
    for (Piece attacker : AllPieces)
    {
        const PieceType attackerType          = type_of(attacker);
        const IndexType cumulativePieceOffset = offsets[attackerType];
        const IndexType validTargets          = numValidTargets[attacker];

        for (Piece attacked : AllPieces)
        {
            bool      enemy        = (attacker ^ attacked) == 8;
            PieceType attackedType = type_of(attacked);

            int  map           = FullThreats::map[attackerType - 1][attackedType - 1];
            bool semi_excluded = attackerType == attackedType && (enemy || attackerType != PAWN);
            IndexType feature =
              cumulativeOffset
              + (color_of(attacked) * (validTargets / 2) + map) * cumulativePieceOffset;

            bool excluded                      = map < 0;
            tables.lut1[attacker][attacked][0] = excluded ? FullThreats::Dimensions : feature;
            tables.lut1[attacker][attacked][1] =
              excluded || semi_excluded ? FullThreats::Dimensions : feature;
        }

        cumulativeOffset += validTargets * cumulativePieceOffset;
    }

    return tables;
}

constexpr ThreatLUTs threat_luts = init_threat_luts();

// Number of a feature for White with her king on the files e to h, Dimensions or more if there is
// no such feature. Two pieces of the same type threaten each other, and of these two threats only
// the one downwards is a feature.
// Not inlined: MSVC would calculate wrong rows in the loop of features_of_rows().
static sf_never_inline IndexType feature_index(Piece  attacker,
                                               Square from,
                                               Square to,
                                               Piece  attacked) {
    return threat_luts.lut1[attacker][attacked][from < to]
         + threat_luts.lut2[type_of(attacker)][from][to];
}

// Number of the row for the same threat, see the header
static IndexType row_index(Piece attacker, Square from, Square to, Piece attacked) {
    const Color     us     = color_of(attacker);
    const PieceType pt     = type_of(attacker);
    const int       mirror = file_of(from) >= FILE_E;
    const int       turn   = (56 * us) ^ (7 * mirror);
    const int       f = int(from) ^ turn, t = int(to) ^ turn;

    // Half of the features of two pieces have the attacker on the files a to d
    const IndexType first  = threat_luts.lut1[attacker ^ (8 * us)][attacked ^ (8 * us)][0] / 2;
    const auto&     row    = threat_luts.lut2[pt][f];
    const IndexType threat = first + threat_luts.before[pt][f] + row[t] - row[0];

    return 4 * threat + 2 * (mirror ^ (threat & 1)) + us;
}

std::vector<u16> FullThreats::features_of_rows() {
    std::vector<u16> features(Dimensions);

    for (Piece attacker : AllPieces)
        for (Piece attacked : AllPieces)
        {
            const PieceType pt = type_of(attacker);
            if (map[pt - 1][type_of(attacked) - 1] < 0)
                continue;

            for (Square from = pt == PAWN ? SQ_A2 : SQ_A1; from <= (pt == PAWN ? SQ_H7 : SQ_H8);
                 ++from)
                for (Bitboard b = Attacks::attacks_bb(pt, from, color_of(attacker)); b;)
                {
                    const Square    to      = pop_lsb(b);
                    const IndexType feature = feature_index(attacker, from, to, attacked);

                    features[row_index(attacker, from, to, attacked)] = u16(
                      feature < Dimensions ? feature : feature_index(attacked, to, from, attacker));
                }
        }

    return features;
}

namespace {

// Number of a row = that of the first one for the two pieces + that of the squares among those of
// the attacking piece. Both parts are stored times 4, and what is left over says whether there is
// such a row: not if the sum has bit 1 set. Two pieces of the same type threaten each other, and
// one of these two threats stands for both: that of the white piece or, if they have the same
// color, the one downwards.
struct alignas(64) RowTables {
    std::array<u32, PIECE_NB * PIECE_NB> pieces{};  // [attacked][attacker]
    // [type of the attacker][from][to], squares as the side of the attacker sees them
    std::array<u16, PIECE_TYPE_NB * SQUARE_NB * SQUARE_NB> squares{};
};

constexpr RowTables row_tables = [] {
    RowTables t{};

    for (Piece attacker : AllPieces)
        for (Piece attacked : AllPieces)
        {
            const Color us     = color_of(attacker);
            const auto& first  = threat_luts.lut1[attacker ^ (8 * us)][attacked ^ (8 * us)];
            const bool  mutual = first[0] != first[1];
            const bool  enemy  = color_of(attacked) != us;
            const bool  none =
              first[0] == FullThreats::Dimensions || (mutual && enemy && us == BLACK);

            t.pieces[attacked * PIECE_NB + attacker] =
              none ? 2 : 4 * (2 * first[0] + us) + (mutual && !enemy);
        }

    for (PieceType pt : {PAWN, KNIGHT, BISHOP, ROOK, QUEEN})
        for (int from = 0; from < SQUARE_NB; ++from)
        {
            const int       mirror  = (from & 7) >= FILE_E;
            const auto&     row     = threat_luts.lut2[pt][from ^ (7 * mirror)];
            const IndexType first   = threat_luts.before[pt][from ^ (7 * mirror)] - row[0];
            u16* const      squares = &t.squares[(pt * SQUARE_NB + from) * SQUARE_NB];

            for (int to = 0; to < SQUARE_NB; ++to)
            {
                // The number of the first threat of two pieces is even
                const IndexType threat = first + row[to ^ (7 * mirror)];

                squares[to] = u16(4 * (4 * threat + 2 * (mirror ^ (threat & 1))) + (from < to));
            }
        }

    return t;
}();

// Four times the number of the row for White, with bit 1 set if there is no such row.
// The bits of a threat, from the lowest: 6 to, 6 from, 4 attacker, 4 attacked.
u32 row_number(u32 threat) {
    const u32 turn = (threat >> 15 & 1) * (56 << 6 | 56);  // black attackers

    return row_tables.squares[(threat ^ turn) & 0x7fff] + row_tables.pieces[u8(threat >> 12)];
}

// What to change in a threat if the king of the perspective stands on the files a to d
u32 mirror_of(Square ksq) { return OrientTBL[ksq] * (1 << 6 | 1); }

}  // namespace

void FullThreats::list_active_rows(Color                   perspective,
                                   const Position&         pos,
                                   const ThreatWeightType* weights,
                                   RowLists&               lists) {
    const u32      mirror   = mirror_of(pos.square<KING>(perspective));
    const Bitboard occupied = pos.pieces();

    const auto list = [&](Square from, Square to) {
        const u32 threat =
          u32(pos.piece_on(to)) << 16 | u32(pos.piece_on(from)) << 12 | u32(from) << 6 | u32(to);
        const u32 number = row_number(threat ^ mirror);

        lists.push(RowLists::row(weights, number / 4 ^ perspective), true, ~number >> 1 & 1);
    };

    const auto list_pawns = [&](Color c, Direction direction) {
        Bitboard attacks = shift(pos.pieces(c, PAWN), direction) & pos.pieces(KNIGHT, ROOK);
        while (attacks)
        {
            const Square to = pop_lsb(attacks);
            list(to - direction, to);
        }
    };

    list_pawns(WHITE, NORTH_EAST);
    list_pawns(WHITE, NORTH_WEST);
    list_pawns(BLACK, SOUTH_WEST);
    list_pawns(BLACK, SOUTH_EAST);

    const Bitboard minorSliderTargets = pos.pieces(PAWN, KNIGHT, BISHOP, ROOK);

    for (PieceType pt : {KNIGHT, BISHOP, ROOK, QUEEN})
    {
        const Bitboard targets =
          minorSliderTargets | (pt == KNIGHT || pt == QUEEN ? pos.pieces(QUEEN) : 0);

        for (Bitboard attackers = pos.pieces(pt); attackers;)
        {
            const Square from = pop_lsb(attackers);
            for (Bitboard attacks = Attacks::attacks_bb(pt, from, occupied) & targets; attacks;)
                list(from, pop_lsb(attacks));
        }
    }
}

// No branches but the loop itself: what is listed where is a surprise
void FullThreats::list_changed_rows(Color                   perspective,
                                    Square                  ksq,
                                    const DiffType&         diff,
                                    const ThreatWeightType* weights,
                                    RowLists&               lists,
                                    bool                    takeBack) {
    const u32 mirror = mirror_of(ksq);

    for (const auto& dirty : diff.list)
    {
        const u32 number = row_number(dirty.raw() ^ mirror);

        lists.push(RowLists::fetched_row(weights, number / 4 ^ perspective),
                   dirty.add() != takeBack, ~number >> 1 & 1);
    }
}

}  // namespace Stockfish::Eval::NNUE::Features
