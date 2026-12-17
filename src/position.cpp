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

#include "position.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <tuple>
#include <string_view>

#include "bitboard.h"
#include "history.h"
#include "misc.h"
#include "movegen.h"
#include "syzygy/tbprobe.h"
#include "uci.h"
#include "zobrist.h"

using std::string;

namespace Stockfish {

using namespace Attacks;

namespace Zobrist {

// The least significant bit of keys is used to store the side to move.
// The psq, enpassant and castling keys should have that bit set to zero.
constexpr Key side = 1ULL;

// No combination of ep and castling key components may cancel, so that a
// matching piecePlacement and Zobrist key guarantee a unique position.
static_assert(
  [] {
      for (int a = 0; a < CASTLING_RIGHT_NB; ++a)
          for (int b = a; b < CASTLING_RIGHT_NB; ++b)
              for (int f1 = 0; f1 <= FILE_NB; ++f1)  // 0 means no ep component
                  for (int f2 = f1; f2 <= FILE_NB; ++f2)
                  {
                      Key cr = castling[a] ^ castling[b];
                      Key ep = (f1 ? enpassant[f1 - 1] : 0) ^ (f2 ? enpassant[f2 - 1] : 0);
                      if (a == b && f1 == f2)
                          continue;  // identical components
                      if ((cr ^ ep) == 0)
                          return false;  // a cancellation exists
                  }
      return true;
  }(),
  "Zobrist ep/castling keys must not cancel: matching piecePlacement "
  "and key guarantee a unique position");

// the least significant bit is reserved for the side to move
static_assert(
  [] {
      bool any = false;
      for (auto& row : psq)
          for (Key e : row)
              any |= (e & 1ULL);
      for (Key e : castling)
          any |= (e & 1ULL);
      for (Key e : enpassant)
          any |= (e & 1ULL);
      return !any;
  }(),
  "Least significant bit of psq, castling and ep keys must be zero");
}

namespace {

constexpr std::string_view PieceToChar(" PNBRQK  pnbrqk");

static constexpr Piece Pieces[] = {W_PAWN, W_KNIGHT, W_BISHOP, W_ROOK, W_QUEEN, W_KING,
                                   B_PAWN, B_KNIGHT, B_BISHOP, B_ROOK, B_QUEEN, B_KING};

// Pack pieces into nibbles: lower half of the board to even nibbles, upper half to odd nibbles
inline std::array<u8, 32> pack_pieces(const std::array<Piece, SQUARE_NB>& arr) {
    std::array<u8, 32> p;
    for (int k = 0; k < 32; k += 8)
    {
        u64 a, b;
        memcpy(&a, &arr[k], 8);
        memcpy(&b, &arr[k + 32], 8);
        a |= b << 4;
        memcpy(&p[k], &a, 8);
    }
    return p;
}

inline void swap_nibble(std::array<u8, 32>& p, Square s1, Square s2) {
    int i1 = int(s1) & 31, sh1 = (int(s1) & 0x20) >> 3;
    int i2 = int(s2) & 31, sh2 = (int(s2) & 0x20) >> 3;
    int swap = ((p[i1] >> sh1) ^ (p[i2] >> sh2)) & 0xF;
    p[i1] ^= swap << sh1;
    p[i2] ^= swap << sh2;
}

}  // namespace


// Returns an ASCII representation of the position
std::ostream& operator<<(std::ostream& os, const Position& pos) {

    os << "\n +---+---+---+---+---+---+---+---+\n";

    for (Rank r = RANK_8;; --r)
    {
        for (File f = FILE_A; f <= FILE_H; ++f)
            os << " | " << PieceToChar[pos.piece_on(make_square(f, r))];

        os << " | " << (1 + r) << "\n +---+---+---+---+---+---+---+---+\n";

        if (r == RANK_1)
            break;
    }

    os << "   a   b   c   d   e   f   g   h\n"
       << "\nFen: " << pos.fen() << "\nKey: " << std::hex << std::uppercase << std::setfill('0')
       << std::setw(16) << pos.key() << std::setfill(' ') << std::dec << "\nCheckers: ";

    for (Bitboard b = pos.checkers(); b;)
        os << UCIEngine::square(pop_lsb(b)) << " ";

    if (Tablebases::MaxCardinality >= popcount(pos.pieces()) && !pos.can_castle(ANY_CASTLING))
    {
        std::unique_ptr<Position> p = std::make_unique<Position>();
        p->set(pos.fen(), pos.is_chess960());
        Tablebases::ProbeState s1, s2;
        Tablebases::WDLScore   wdl = Tablebases::probe_wdl(*p, &s1);
        int                    dtz = Tablebases::probe_dtz(*p, &s2);
        os << "\nTablebases WDL: " << std::setw(4) << wdl << " (" << s1 << ")"
           << "\nTablebases DTZ: " << std::setw(4) << dtz << " (" << s2 << ")";
    }

    return os;
}


// Compile-time Robin Hood table of Zobrist hashes on top of Marcel van Kervinck's
// upcoming repetition algorithm for reversible moves.

// Robin Hood hashing is a variant of open addressing that reduces the variance of
// probe sequence lengths by moving keys with shorter probe sequences to make room
// for keys with longer probe sequences.
// It's O(1) on average, and O(n) in the worst case (extremely unlikely)

// References:
//   Upcoming repetition: http://web.archive.org/web/20201107002606/https://marcelk.net/2013-04-06/paper/upcoming-rep-v2.pdf
//   Robin hood hashing:  https://cs.uwaterloo.ca/research/tr/1986/CS-86-14.pdf
constexpr int REPETITION_TABLE_SIZE = 8192;
constexpr int REPETITION_TABLE_MASK = REPETITION_TABLE_SIZE - 1;
constexpr int repetition_hash(Key key) { return key & REPETITION_TABLE_MASK; }

struct RepetitionTable {
    std::array<Key, REPETITION_TABLE_SIZE>  keys;
    std::array<Move, REPETITION_TABLE_SIZE> moves;
    // Similar to probe sequence length. Zero marks an empty slot; occupied distances are one-based.
    std::array<u8, REPETITION_TABLE_SIZE> distances;
    int                                   count;
    int                                   maxDistance;
};

constexpr RepetitionTable generate_repetition_table() {
    std::array<Key, REPETITION_TABLE_SIZE>  keys{};
    std::array<Move, REPETITION_TABLE_SIZE> moves{};
    std::array<u8, REPETITION_TABLE_SIZE>   distances{};
    int                                     count       = 0;
    int                                     maxDistance = 0;
    for (Piece pc : Pieces)
    {
        // only non-pawn moves are reversible relocations
        if (type_of(pc) == PAWN)
            continue;

        for (Square s1 = SQ_A1; s1 <= SQ_H8; ++s1)
        {
            const Bitboard attacks = attacks_bb(type_of(pc), s1);
            for (Square s2 = Square(s1 + 1); s2 <= SQ_H8; ++s2)
                if (attacks & s2)
                {
                    Move move     = Move(s1, s2);
                    Key  key      = Zobrist::psq[pc][s1] ^ Zobrist::psq[pc][s2] ^ Zobrist::side;
                    int  i        = repetition_hash(key);
                    int  distance = 1;
                    while (true)
                    {
                        // If the distance is too large, return an invalid table
                        if (distance > 255)
                            return {keys, moves, distances, -1, distance};

                        // If the slot is empty, insert the key and move
                        if (distances[i] == 0)
                        {
                            keys[i]      = key;
                            moves[i]     = move;
                            distances[i] = u8(distance);
                            maxDistance  = std::max(maxDistance, distance);
                            break;
                        }

                        // If the current slot has a smaller distance than the new key, swap the
                        // smaller ("poorer") key and continue probing with the displaced
                        // ("richer") key.
                        if (distances[i] < distance)
                        {
                            swap_constexpr(keys[i], key);
                            swap_constexpr(moves[i], move);
                            int displacedDistance = distances[i];
                            distances[i]          = u8(distance);
                            distance              = displacedDistance;
                            maxDistance           = std::max(maxDistance, int(distances[i]));
                        }

                        // Advance to the next slot in the probe sequence
                        ++distance;
                        i = (i + 1) & REPETITION_TABLE_MASK;
                    }
                    count++;
                }
        }
    }
    return {keys, moves, distances, count, maxDistance};
}

constexpr RepetitionTable repetitionTable = generate_repetition_table();

constexpr bool repetition_table_is_valid() {
    int count       = 0;
    int maxDistance = 0;
    for (int i = 0; i < REPETITION_TABLE_SIZE; ++i)
    {
        int distance = repetitionTable.distances[i];
        if (!distance)
            continue;

        ++count;
        maxDistance       = std::max(maxDistance, distance);
        int j             = repetition_hash(repetitionTable.keys[i]);
        int probeDistance = 1;
        for (; j != i; ++probeDistance)
        {
            if (repetitionTable.distances[j] < probeDistance
                || repetitionTable.keys[j] == repetitionTable.keys[i])
                return false;
            j = (j + 1) & REPETITION_TABLE_MASK;
        }

        if (distance != probeDistance)
            return false;
    }

    return count == repetitionTable.count && maxDistance == repetitionTable.maxDistance;
}

// Check if the repetition table is valid.
static_assert(repetitionTable.count == 3668, "repetition table insertion count must be stable");
static_assert(repetitionTable.maxDistance <= 255,
              "repetition table displacement must fit in one byte");
static_assert(repetition_table_is_valid(), "repetition table lookup invariants must hold");

// Initializes the position object with the given FEN string.
// The FEN string is strictly validated; if it is invalid or inconsistent,
// a PositionSetError describing the problem is returned, otherwise std::nullopt.
std::optional<PositionSetError> Position::set(const string& fenStr, bool isChess960) {
    /*
   A FEN string defines a particular position using only the ASCII character set.

   A FEN string contains six fields separated by a space. The fields are:

   1) Piece placement (from white's perspective). Each rank is described, starting
      with rank 8 and ending with rank 1. Within each rank, the contents of each
      square are described from file A through file H. Following the Standard
      Algebraic Notation (SAN), each piece is identified by a single letter taken
      from the standard English names. White pieces are designated using upper-case
      letters ("PNBRQK") whilst Black uses lowercase ("pnbrqk"). Blank squares are
      noted using digits 1 through 8 (the number of blank squares), and "/"
      separates ranks.

   2) Active color. "w" means white moves next, "b" means black.

   3) Castling availability. If neither side can castle, this is "-". Otherwise,
      this has one or more letters: "K" (White can castle kingside), "Q" (White
      can castle queenside), "k" (Black can castle kingside), and/or "q" (Black
      can castle queenside).

   4) En passant target square (in algebraic notation). If there's no en passant
      target square, this is "-". If a pawn has just made a 2-square move, this
      is the position "behind" the pawn. Following X-FEN standard, this is recorded
      only if there is a pawn in position to make an en passant capture, and if
      there really is a pawn that might have advanced two squares.

   5) Halfmove clock. This is the number of halfmoves since the last pawn advance
      or capture. This is used to determine if a draw can be claimed under the
      fifty-move rule.

   6) Fullmove number. The number of the full move. It starts at 1, and is
      incremented after Black's move.
*/

    unsigned char      token;
    std::istringstream ss(fenStr);
    std::memset(reinterpret_cast<char*>(this), 0, sizeof(Position));

    st = &stateInfos[stateIdx];


    ss >> std::noskipws;

    int numPieces = 0;
    int file      = FILE_A;
    int rank      = RANK_8;

    // 1. Piece placement
    for (;;)
    {
        if (!(ss >> token))
            return PositionSetError("Invalid FEN. Unexpected end of stream.");

        if (isspace(token))
            break;

        if (isdigit(token))
        {
            const int diff = token - '0';
            if (diff < 1 || diff > 8)
                return PositionSetError("Invalid FEN. Invalid number of squares to skip.");

            file += diff;
            if (file > FILE_NB)
                return PositionSetError("Invalid FEN. Invalid file reached.");
        }
        else if (token == '/')
        {
            if (file != FILE_NB)
                return PositionSetError(
                  "Invalid FEN. Trying to end rank when not at the end of it.");

            --rank;
            file = FILE_A;

            if (rank < RANK_1)
                return PositionSetError("Invalid FEN. Invalid rank reached.");
        }
        else
        {
            if (file >= FILE_NB)
                return PositionSetError("Invalid FEN. Invalid file reached.");

            const usize idx = PieceToChar.find(token);
            if (idx == string::npos)
                return PositionSetError(std::string("Invalid FEN. Invalid piece: ")
                                        + std::string(1, token));

            if (++numPieces > 32)
                return PositionSetError("Invalid FEN. More than 32 pieces on the board.");

            const Square sq = make_square(File(file), Rank(rank));
            put_piece(Piece(idx), sq);

            ++file;
        }
    }

    if (rank != RANK_1 || file != FILE_NB)
        return PositionSetError("Invalid FEN. Board state encoding ended but cursor not at end.");

    if (pieces(PAWN) & (Rank1BB | Rank8BB))
        return PositionSetError("Unsupported position. Pawns on the first or eighth rank.");

    if (count<KING>(WHITE) != 1 || count<KING>(BLACK) != 1)
        return PositionSetError("Unsupported position. Incorrect number of kings.");

    for (Color c : {WHITE, BLACK})
    {
        if (count<PAWN>(c) > 8)
            return PositionSetError(std::string("Unsupported position. ")
                                    + (c == WHITE ? "WHITE" : "BLACK") + " has more than 8 pawns.");

        int additional = std::max(count<KNIGHT>(c) - 2, 0) + std::max(count<BISHOP>(c) - 2, 0)
                       + std::max(count<ROOK>(c) - 2, 0) + std::max(count<QUEEN>(c) - 1, 0);
        if (additional > 8 - count<PAWN>(c))
            return PositionSetError(std::string("Unsupported position. Too many pieces for ")
                                    + (c == WHITE ? "WHITE." : "BLACK."));
    }

    // 2. Active color
    if (!(ss >> token))
        return PositionSetError("Invalid FEN. Unexpected end of stream.");
    if (token != 'w' && token != 'b')
        return PositionSetError(std::string("Invalid FEN. Invalid side to move: ")
                                + std::string(1, token));
    sideToMove = token == 'w' ? WHITE : BLACK;
    if (!(ss >> token) || !isspace(token) || ss.eof())
        return PositionSetError("Invalid FEN. Expected whitespace after side to move.");

    // 3. Castling availability. Compatible with 3 standards: Normal FEN standard,
    // Shredder-FEN that uses the letters of the columns on which the rooks began
    // the game instead of KQkq and also X-FEN standard that, in case of Chess960,
    // if an inner rook is associated with the castling right, the castling tag is
    // replaced by the file letter of the involved rook, as for the Shredder-FEN.
    //
    // NOTE: Due to the prevalence of incorrect (or missing) castling rights the
    // validation is less strict. However, incorrect castling rights are still sanitized.
    int num_castling_rights = 0;
    for (;;)
    {
        if (!(ss >> token))
            break;

        if (isspace(token))
            break;

        if (num_castling_rights == 0 && token == '-')
        {
            ss >> std::ws;
            break;
        }

        if (++num_castling_rights > 4)
            return PositionSetError("Invalid FEN. Maximum of 4 castling rights can be specified.");

        char upper = toupper(token);
        if (upper != 'K' && upper != 'Q' && (upper < 'A' || upper > 'H'))
            return PositionSetError(std::string("Invalid FEN. Expected castling rights. Got: ")
                                    + std::string(1, token));

        Color  c   = islower(token) ? BLACK : WHITE;
        Square ksq = square<KING>(c);

        if (rank_of(ksq) != relative_rank(c, RANK_1) || file_of(ksq) == FILE_A
            || file_of(ksq) == FILE_H)
            continue;

        Bitboard rooks = pieces(c, ROOK);
        if (upper == 'K')
            rooks &= between_bb(ksq, relative_square(c, SQ_H1));
        else if (upper == 'Q')
            rooks &= between_bb(ksq, relative_square(c, SQ_A1));
        else
            rooks &=
              square_bb(make_square(static_cast<File>(upper - 'A'), relative_rank(c, RANK_1)));

        if (rooks)
        {
            Square rsq = upper == 'K' ? msb(rooks) : lsb(rooks);
            set_castling_right(c, rsq);
        }
    }

    // 4. En passant square.
    // Ignore if square is invalid or not on side to move relative rank 6.
    bool          legalEP = false;
    unsigned char col     = '-', row;
    ss >> col;
    if (col != '-')
    {
        if (!(ss >> row))
            return PositionSetError("Invalid FEN. Unexpected end of stream.");

        if ((col >= 'a' && col <= 'h') && (row == (sideToMove == WHITE ? '6' : '3')))
        {
            st->epSquare = make_square(File(col - 'a'), Rank(row - '1'));

            Bitboard pawns = attacks_bb(PAWN, st->epSquare, ~sideToMove) & pieces(sideToMove, PAWN);
            Bitboard target = pieces(~sideToMove, PAWN) & (st->epSquare + pawn_push(~sideToMove));
            Bitboard occ    = pieces() ^ target ^ st->epSquare;

            // En passant square will be considered only if
            // a) side to move have a pawn threatening epSquare
            // b) there is an enemy pawn in front of epSquare
            // c) there is no piece on epSquare or behind epSquare
            const bool enpassant =
              pawns && target
              && !(pieces() & (st->epSquare | (st->epSquare + pawn_push(sideToMove))));

            // If no pawn can execute the en passant capture without leaving the king in check, don't record the epSquare
            while (enpassant && pawns && !legalEP)
                legalEP = !(attackers_to(square<KING>(sideToMove), occ ^ pop_lsb(pawns))
                            & pieces(~sideToMove) & ~target);
        }
        else
            return PositionSetError("Invalid FEN. Invalid en-passant square.");
    }

    if (!legalEP)
        st->epSquare = SQ_NONE;

    // 5-6. Halfmove clock and fullmove number
    ss >> std::skipws >> st->rule50 >> gamePly;

    // Normally values larger than 99 would be pointless but we do support ignoring 50 move rule for TB purposes.
    // Limit at 2**15 as it's used multiplicatively with position evaluation during search.
    if (st->rule50 < 0 || st->rule50 > 32767)
        return PositionSetError("Unsupported position. Rule50 counter out of range.");

    if (gamePly < 0 || gamePly > 100000)
        return PositionSetError("Unsupported position. Game ply out of range.");

    // Convert from fullmove starting from 1 to gamePly starting from 0,
    // handle also common incorrect FEN with fullmove = 0.
    gamePly = std::max(2 * (gamePly - 1), 0) + (sideToMove == BLACK);

    chess960 = isChess960;
    set_state();

    if (attackers_to(square<KING>(~sideToMove)) & pieces(sideToMove))
        return PositionSetError("Unsupported position. King can be captured.");

    assert(pos_is_ok());

    return std::nullopt;
}


// Helper function used to set castling
// rights given the corresponding color and the rook starting square.
void Position::set_castling_right(Color c, Square rfrom) {

    Square         kfrom = square<KING>(c);
    CastlingRights cr    = c & (kfrom < rfrom ? KING_SIDE : QUEEN_SIDE);

    st->castlingRights |= cr;
    castlingRightsMask[kfrom] |= cr;
    castlingRightsMask[rfrom] |= cr;
    castlingRookSquare[cr] = rfrom;

    Square kto = relative_square(c, cr & KING_SIDE ? SQ_G1 : SQ_C1);
    Square rto = relative_square(c, cr & KING_SIDE ? SQ_F1 : SQ_D1);

    castlingPath[cr] = (between_bb(rfrom, rto) | between_bb(kfrom, kto)) & ~(kfrom | rfrom);
}


// Sets pinners and where stm can give check. Squares threatened by ~stm are
// computed lazily by compute_threats().
void Position::set_extra_bitboards() const {

    update_slider_blockers(WHITE);
    update_slider_blockers(BLACK);

    Square ksq                              = square<KING>(~sideToMove);
    const auto [bishopAttacks, rookAttacks] = both_attacks_bb(ksq, pieces());

    st->checkSquares[PAWN]   = attacks_bb(PAWN, ksq, ~sideToMove);
    st->checkSquares[KNIGHT] = attacks_bb(KNIGHT, ksq);
    st->checkSquares[BISHOP] = bishopAttacks;
    st->checkSquares[ROOK]   = rookAttacks;
    st->checkSquares[QUEEN]  = st->checkSquares[BISHOP] | st->checkSquares[ROOK];
    st->checkSquares[KING]   = 0;

    st->threats[ALL_PIECES] = 0;
}


void Position::compute_threats() const {

    Bitboard occ            = pieces() ^ square<KING>(sideToMove);
    st->threats[ALL_PIECES] = st->threats[PAWN]    = xattacks_by(PAWN, ~sideToMove, occ);
    st->threats[ALL_PIECES] |= st->threats[KNIGHT] = xattacks_by(KNIGHT, ~sideToMove, occ);
    st->threats[ALL_PIECES] |= st->threats[BISHOP] = xattacks_by(BISHOP, ~sideToMove, occ);
    st->threats[ALL_PIECES] |= st->threats[ROOK]   = xattacks_by(ROOK, ~sideToMove, occ);
    st->threats[ALL_PIECES] |= st->threats[QUEEN]  = xattacks_by(QUEEN, ~sideToMove, occ);
    st->threats[ALL_PIECES] |= st->threats[KING]   = xattacks_by(KING, ~sideToMove, occ);
}


// Computes the hash keys of the position, and other
// data that once computed is updated incrementally as moves are made.
// The function is only used when a new position is set up
void Position::set_state() const {

    st->key               = sideToMove;
    st->minorPieceKey     = 0ULL;
    st->nonPawnKey[WHITE] = st->nonPawnKey[BLACK] = 0ULL;
    st->pawnKey                                   = 0ULL;
    st->nonPawnMaterial[WHITE] = st->nonPawnMaterial[BLACK] = VALUE_ZERO;
    st->checkersBB = attackers_to(square<KING>(sideToMove)) & pieces(~sideToMove);

    set_extra_bitboards();

    for (Bitboard b = pieces(); b;)
    {
        Square s  = pop_lsb(b);
        Piece  pc = piece_on(s);
        st->key ^= Zobrist::psq[pc][s];

        if (type_of(pc) == PAWN)
            st->pawnKey ^= Zobrist::psq[pc][s];

        else
        {
            st->nonPawnKey[color_of(pc)] ^= Zobrist::psq[pc][s];

            if (type_of(pc) != KING)
            {
                st->nonPawnMaterial[color_of(pc)] += PieceValue[pc];

                if (type_of(pc) <= BISHOP)
                    st->minorPieceKey ^= Zobrist::psq[pc][s];
            }
        }
    }

    if (st->epSquare != SQ_NONE)
        st->key ^= Zobrist::enpassant[file_of(st->epSquare)];

    st->key ^= Zobrist::castling[st->castlingRights];
    st->materialKey = compute_material_key();

    st->piecePlacement = pack_pieces(board);
}

Key Position::compute_material_key() const {
    Key k = 0;
    for (Piece pc : Pieces)
        for (int cnt = 0; cnt < pieceCount[pc]; ++cnt)
            k ^= Zobrist::material(pc, cnt);
    return k;
}


// Overload to initialize the position object with the given endgame code string
// like "KBPKN". It's mainly a helper to get the material key out of an endgame code.
std::optional<PositionSetError> Position::set(const string& code, Color c) {

    assert(code[0] == 'K');

    string sides[] = {code.substr(code.find('K', 1)),                                // Weak
                      code.substr(0, std::min(code.find('v'), code.find('K', 1)))};  // Strong

    assert(sides[0].length() > 0 && sides[0].length() < 8);
    assert(sides[1].length() > 0 && sides[1].length() < 8);

    std::transform(sides[c].begin(), sides[c].end(), sides[c].begin(), tolower);

    string fenStr = "8/" + sides[0] + char(8 - sides[0].length() + '0') + "/8/8/8/8/" + sides[1]
                  + char(8 - sides[1].length() + '0') + "/8 w - - 0 10";

    return set(fenStr, false);
}


// Returns a FEN representation of the position. In case of
// Chess960 the Shredder-FEN notation is used. This is mainly a debugging function.
string Position::fen() const {

    int                emptyCnt;
    std::ostringstream ss;

    for (Rank r = RANK_8;; --r)
    {
        for (File f = FILE_A; f <= FILE_H; ++f)
        {
            for (emptyCnt = 0; f <= FILE_H && empty(make_square(f, r)); ++f)
                ++emptyCnt;

            if (emptyCnt)
                ss << emptyCnt;

            if (f <= FILE_H)
                ss << PieceToChar[piece_on(make_square(f, r))];
        }

        if (r == RANK_1)
            break;
        ss << '/';
    }

    ss << (sideToMove == WHITE ? " w " : " b ");

    if (can_castle(WHITE_OO))
        ss << (chess960 ? char('A' + file_of(castling_rook_square(WHITE_OO))) : 'K');

    if (can_castle(WHITE_OOO))
        ss << (chess960 ? char('A' + file_of(castling_rook_square(WHITE_OOO))) : 'Q');

    if (can_castle(BLACK_OO))
        ss << (chess960 ? char('a' + file_of(castling_rook_square(BLACK_OO))) : 'k');

    if (can_castle(BLACK_OOO))
        ss << (chess960 ? char('a' + file_of(castling_rook_square(BLACK_OOO))) : 'q');

    if (!can_castle(ANY_CASTLING))
        ss << '-';

    ss << (ep_square() == SQ_NONE ? " - " : " " + UCIEngine::square(ep_square()) + " ")
       << st->rule50 << " " << 1 + (gamePly - (sideToMove == BLACK)) / 2;

    return ss.str();
}

// Calculates st->blockersForKing[c] and st->pinners[~c],
// which store respectively the pieces preventing king of color c from being in check
// and the slider pieces of color ~c pinning pieces of color c to the king.
void Position::update_slider_blockers(Color c) const {

    Square ksq = square<KING>(c);

    st->blockersForKing[c] = 0;
    st->pinners[~c]        = 0;

    // Snipers are sliders that attack 's' when a piece and other snipers are removed
    Bitboard snipers   = ((attacks_bb(ROOK, ksq) & pieces(QUEEN, ROOK))
                          | (attacks_bb(BISHOP, ksq) & pieces(QUEEN, BISHOP)))
                       & pieces(~c);
    Bitboard occupancy = pieces() ^ snipers;

    while (snipers)
    {
        Square   sniperSq = pop_lsb(snipers);
        Bitboard b        = between_bb(ksq, sniperSq) & occupancy;

        if (b && !more_than_one(b))
        {
            st->blockersForKing[c] |= b;
            if (b & pieces(c))
                st->pinners[~c] |= sniperSq;
        }
    }
}


// Computes a bitboard of all pieces which attack a given square.
// Slider attacks use the occupied bitboard to indicate occupancy.
Bitboard Position::attackers_to(Square s, Bitboard occupied) const {

    const auto [bishopAttacks, rookAttacks] = both_attacks_bb(s, occupied);

    return (rookAttacks & pieces(ROOK, QUEEN)) | (bishopAttacks & pieces(BISHOP, QUEEN))
         | (attacks_bb(PAWN, s, BLACK) & pieces(WHITE, PAWN))
         | (attacks_bb(PAWN, s, WHITE) & pieces(BLACK, PAWN))
         | (attacks_bb(KNIGHT, s) & pieces(KNIGHT)) | (attacks_bb(KING, s) & pieces(KING));
}

// Takes a random move and tests whether the move is legal. It is used to validate moves
// from TT that can be corrupted due to SMP concurrent access or hash position key aliasing.
bool Position::legal(Move m) const {

    Color  us   = sideToMove;
    Square from = m.from_sq();
    Square to   = m.to_sq();
    Piece  pc   = moved_piece(m);

    // Use a slower but simpler function for uncommon cases
    if (m.type_of() != NORMAL)
        return MoveList<ALL>(*this).contains(m);

    // Is not a promotion, so the promotion piece must be empty
    assert(m.promotion_type() - KNIGHT == NO_PIECE_TYPE);

    // If the 'from' square is not occupied by a piece belonging to the side to
    // move, the move is obviously not legal.
    if (pc == NO_PIECE || color_of(pc) != us)
        return false;

    // The destination square cannot be occupied by a friendly piece
    if (pieces(us) & to)
        return false;

    // Handle the special case of a pawn move
    if (type_of(pc) == PAWN)
    {
        // We have already handled promotion moves, so destination cannot be on the 8th/1st rank
        if ((Rank8BB | Rank1BB) & to)
            return false;

        // Check if it's a valid capture, single push, or double push
        const bool isCapture    = bool(attacks_bb(PAWN, from, us) & pieces(~us) & to);
        const bool isSinglePush = (from + pawn_push(us) == to) && empty(to);
        const bool isDoublePush = (from + 2 * pawn_push(us) == to)
                               && (relative_rank(us, from) == RANK_2) && empty(to)
                               && empty(to - pawn_push(us));

        if (!(isCapture || isSinglePush || isDoublePush))
            return false;
    }
    else if (!(attacks_bb(type_of(pc), from, pieces()) & to))
        return false;


    if (type_of(pc) != KING)
    {
        if (checkers())
        {
            // In double check, only a king move can evade
            if (more_than_one(checkers()))
                return false;

            // The move must block the check or capture the checker
            if (!(between_bb(square<KING>(us), lsb(checkers())) & to))
                return false;
        }
        // When not in check, a non-king move is legal if and only if it is not pinned
        // or it is moving along the ray towards or away from the king.
        return !(blockers_for_king(us) & from) || line_bb(from, to) & pieces(us, KING);
    }
    else
        // If the moving piece is a king, check whether the destination square is
        // attacked by the opponent.
        return !(to & threats_by(ALL_PIECES));
}


// Tests whether a legal move gives a check
bool Position::gives_check(Move m) const {

    assert(m.is_ok());
    assert(color_of(moved_piece(m)) == sideToMove);

    Square from = m.from_sq();
    Square to   = m.to_sq();

    // Is there a direct check?
    if (check_squares(type_of(piece_on(from))) & to)
        return true;

    // Is there a discovered check?
    if (blockers_for_king(~sideToMove) & from)
        return !(line_bb(from, to) & pieces(~sideToMove, KING)) || m.type_of() == CASTLING;

    switch (m.type_of())
    {
    case NORMAL :
        return false;

    case PROMOTION :
        return attacks_bb(m.promotion_type(), to, pieces() ^ from) & pieces(~sideToMove, KING);

    // En passant capture with check? We have already handled the case of direct
    // checks and ordinary discovered check, so the only case we need to handle
    // is the unusual case of a discovered check through the captured pawn.
    case EN_PASSANT : {
        Square   capsq                          = make_square(file_of(to), rank_of(from));
        Bitboard b                              = (pieces() ^ from ^ capsq) | to;
        const auto [bishopAttacks, rookAttacks] = both_attacks_bb(square<KING>(~sideToMove), b);

        return (rookAttacks & pieces(sideToMove, QUEEN, ROOK))
             | (bishopAttacks & pieces(sideToMove, QUEEN, BISHOP));
    }
    default :  //CASTLING
    {
        // Castling is encoded as 'king captures the rook'
        Square rto = relative_square(sideToMove, to > from ? SQ_F1 : SQ_D1);

        return check_squares(ROOK) & rto;
    }
    }
}


// Makes a move, and saves all information necessary
// to a StateInfo object. The move is assumed to be legal.
// If a pointer to the shared histories is passed, their entries for the
// new position will be prefetched.
void Position::do_move(Move m, bool givesCheck, Dirties& dirties, const SharedHistories* history) {

    assert(m.is_ok());

    StateInfo* previousSt = st;
    stateIdx              = (stateIdx + 1) & (MAX_HIST - 1);
    st                    = &stateInfos[stateIdx];

    // Copy some fields of the old state to our new StateInfo object except the
    // ones which are going to be recalculated from scratch anyway
    std::memcpy(st, previousSt, offsetof(StateInfo, key));

    Key k = previousSt->key ^ Zobrist::side;

    // Increment ply counters. In particular, rule50 will be reset to zero later on
    // in case of a capture or a pawn move.
    ++gamePly;
    ++st->rule50;
    st->repWindow = std::min(st->repWindow + 1, MAX_HIST - 1);

    auto& dpps = dirties.dirtyPawnPairs;
    auto& dts  = dirties.dirtyThreats;
    auto& dp   = dirties.dirtyPiece;

    dpps.before[WHITE] = pieces(WHITE, PAWN);
    dpps.before[BLACK] = pieces(BLACK, PAWN);

    Color  us       = sideToMove;
    Color  them     = ~us;
    Square from     = m.from_sq();
    Square to       = m.to_sq();
    Piece  pc       = piece_on(from);
    Piece  captured = m.type_of() == EN_PASSANT ? make_piece(them, PAWN) : piece_on(to);

    dp.pc     = pc;
    dp.from   = from;
    dp.to     = to;
    dp.add_sq = SQ_NONE;

    assert(color_of(pc) == us);
    assert(captured == NO_PIECE || color_of(captured) == (m.type_of() != CASTLING ? them : us));
    assert(type_of(captured) != KING);

    if (m.type_of() == CASTLING)
    {
        assert(pc == make_piece(us, KING));
        assert(captured == make_piece(us, ROOK));

        Square rfrom, rto;
        do_castling<true>(us, from, to, rfrom, rto, &dts, &dp);

        k ^= Zobrist::psq[captured][rfrom] ^ Zobrist::psq[captured][rto];
        st->nonPawnKey[us] ^= Zobrist::psq[captured][rfrom] ^ Zobrist::psq[captured][rto];
        captured = NO_PIECE;
    }
    else if (captured)
    {
        Square capsq = to;

        // If the captured piece is a pawn, update pawn hash key, otherwise
        // update non-pawn material.
        if (type_of(captured) == PAWN)
        {
            if (m.type_of() == EN_PASSANT)
            {
                capsq -= pawn_push(us);

                assert(pc == make_piece(us, PAWN));
                assert(to == st->epSquare);
                assert(relative_rank(us, to) == RANK_6);
                assert(piece_on(to) == NO_PIECE);
                assert(piece_on(capsq) == make_piece(them, PAWN));

                // Update board and piece lists in ep case, normal captures are updated later
                remove_piece(capsq, &dts);
            }

            st->pawnKey ^= Zobrist::psq[captured][capsq];
        }
        else
        {
            st->nonPawnMaterial[them] -= PieceValue[captured];
            st->nonPawnKey[them] ^= Zobrist::psq[captured][capsq];

            if (type_of(captured) <= BISHOP)
                st->minorPieceKey ^= Zobrist::psq[captured][capsq];
        }

        dp.remove_pc = captured;
        dp.remove_sq = capsq;

        k ^= Zobrist::psq[captured][capsq];
        st->materialKey ^=
          Zobrist::material(captured, pieceCount[captured] - (m.type_of() != EN_PASSANT));

        // Reset rule 50 counter
        st->rule50    = 0;
        st->repWindow = 0;
    }
    else
        dp.remove_sq = SQ_NONE;

    // Update hash key
    k ^= Zobrist::psq[pc][from] ^ Zobrist::psq[pc][to];

    // Reset en passant square
    if (st->epSquare != SQ_NONE)
    {
        k ^= Zobrist::enpassant[file_of(st->epSquare)];
        st->epSquare = SQ_NONE;
    }

    // Update castling rights.
    k ^= Zobrist::castling[st->castlingRights];
    st->castlingRights &= ~(castlingRightsMask[from] | castlingRightsMask[to]);
    k ^= Zobrist::castling[st->castlingRights];

    // If the moving piece is a pawn do some special extra work
    if (type_of(pc) == PAWN)
    {
        // Check if the en passant square needs to be set. Accurate e.p. info is needed
        // for correct zobrist key generation and 3-fold checking.
        if ((int(to) ^ int(from)) == 16)
        {
            Square   epSquare = to - pawn_push(us);
            Bitboard pawns    = attacks_bb(PAWN, epSquare, us) & pieces(them, PAWN);

            // If there are no pawns attacking the ep square, ep is not possible.
            if (pawns)
            {
                Square   ksq         = square<KING>(them);
                Bitboard notBlockers = ~previousSt->blockersForKing[them];
                bool     noDiscovery = (from & notBlockers) || file_of(from) == file_of(ksq);

                // If the pawn gives discovered check, ep is never legal. Else, if at least one
                // pawn was not a blocker for the enemy king or lies on the same line as the
                // enemy king and en passant square, a legal capture exists.
                if (noDiscovery && (pawns & (notBlockers | line_bb(epSquare, ksq))))
                {
                    st->epSquare = epSquare;
                    k ^= Zobrist::enpassant[file_of(epSquare)];
                }
            }
        }

        else if (m.type_of() == PROMOTION)
        {
            PieceType pt        = m.promotion_type();
            Piece     promotion = make_piece(us, pt);

            assert(relative_rank(us, to) == RANK_8);
            assert(pt >= KNIGHT && pt <= QUEEN);

            dp.add_pc = promotion;
            dp.add_sq = to;
            dp.to     = SQ_NONE;

            // Update hash keys
            // Zobrist::psq[pc][to] is zero, so we don't need to clear it
            k ^= Zobrist::psq[promotion][to];
            st->materialKey ^= Zobrist::material(promotion, pieceCount[promotion])
                             ^ Zobrist::material(pc, pieceCount[pc] - 1);
            st->nonPawnKey[us] ^= Zobrist::psq[promotion][to];

            if (pt <= BISHOP)
                st->minorPieceKey ^= Zobrist::psq[promotion][to];

            // Update material
            st->nonPawnMaterial[us] += PieceValue[promotion];
        }

        // Update pawn hash key
        st->pawnKey ^= Zobrist::psq[pc][from] ^ Zobrist::psq[pc][to];

        // Reset rule 50 draw counter
        st->rule50    = 0;
        st->repWindow = 0;
    }

    else
    {
        st->nonPawnKey[us] ^= Zobrist::psq[pc][from] ^ Zobrist::psq[pc][to];

        if (type_of(pc) <= BISHOP)
            st->minorPieceKey ^= Zobrist::psq[pc][from] ^ Zobrist::psq[pc][to];
    }

    // Update the key with the final value
    st->key = k;

    // Switch side before prefetching to get correct history entries
    sideToMove = ~sideToMove;

    if (history)
    {
        prefetch(&history->pawn_entry(*this)[pc][to]);
        prefetch(&history->pawn_correction_entry(*this));
        prefetch(&history->minor_piece_correction_entry(*this));
        prefetch(&history->nonpawn_correction_entry<WHITE>(*this));
        prefetch(&history->nonpawn_correction_entry<BLACK>(*this));
    }

    // Move the piece. The tricky Chess960 castling is handled earlier
    if (m.type_of() != CASTLING)
    {
        const Piece toPc = m.type_of() == PROMOTION ? make_piece(us, m.promotion_type()) : pc;

        if (captured && m.type_of() != EN_PASSANT)
        {
            remove_piece(from, &dts);
            swap_piece(to, toPc, &dts);
        }
        else if (pc == toPc)
            move_piece(from, to, &dts);
        else
        {
            remove_piece(from, &dts);
            put_piece(toPc, to, &dts);
        }
    }

    // Set capture piece
    st->capturedPiece = captured;

    // Calculate checkers bitboard (if move gives check)
    st->checkersBB = givesCheck ? attackers_to(square<KING>(them)) & pieces(us) : 0;

    // Update king attacks used for fast check detection
    set_extra_bitboards();

    st->piecePlacement = pack_pieces(board);

    // Calculate the repetition info. It is the ply distance from the previous
    // occurrence of the same position, negative in the 3-fold case, or zero
    // if the position was not repeated.
    st->repetition = 0;
    for (int i = 4; i <= st->repWindow; i += 2)
    {
        StateInfo* stp = &stateInfos[(stateIdx - i) & (MAX_HIST - 1)];
        if (stp->key == st->key && stp->piecePlacement == st->piecePlacement)
        {
            st->repetition = stp->repetition ? -i : i;
            break;
        }
    }

    assert(pos_is_ok());

    dpps.after[WHITE] = pieces(WHITE, PAWN);
    dpps.after[BLACK] = pieces(BLACK, PAWN);

    assert(dp.pc != NO_PIECE);
    assert(!(bool(captured) || m.type_of() == CASTLING) ^ (dp.remove_sq != SQ_NONE));
    assert(dp.from != SQ_NONE);
    assert(!(dp.add_sq != SQ_NONE) ^ (m.type_of() == PROMOTION || m.type_of() == CASTLING));
}


// Unmakes a move. When it returns, the position should
// be restored to exactly the same state as before the move was made.
void Position::undo_move(Move m) {

    assert(m.is_ok());

    sideToMove = ~sideToMove;

    Color  us   = sideToMove;
    Square from = m.from_sq();
    Square to   = m.to_sq();
    Piece  pc   = piece_on(to);

    assert(empty(from) || m.type_of() == CASTLING);
    assert(type_of(st->capturedPiece) != KING);

    if (m.type_of() == PROMOTION)
    {
        assert(relative_rank(us, to) == RANK_8);
        assert(type_of(pc) == m.promotion_type());
        assert(type_of(pc) >= KNIGHT && type_of(pc) <= QUEEN);

        pc = make_piece(us, PAWN);
        swap_piece(to, pc);
    }

    if (m.type_of() == CASTLING)
    {
        Square rfrom, rto;
        do_castling<false>(us, from, to, rfrom, rto);
    }
    else
    {
        move_piece(to, from);  // Put the piece back at the source square

        if (st->capturedPiece)
        {
            Square capsq = to;

            if (m.type_of() == EN_PASSANT)
            {
                capsq -= pawn_push(us);

                assert(type_of(pc) == PAWN);
                assert(to == stateInfos[(stateIdx - 1) & (MAX_HIST - 1)].epSquare);
                assert(relative_rank(us, to) == RANK_6);
                assert(piece_on(capsq) == NO_PIECE);
                assert(st->capturedPiece == make_piece(~us, PAWN));
            }

            put_piece(st->capturedPiece, capsq);  // Restore the captured piece
        }
    }

    // Finally point our state pointer back to the previous state
    stateIdx = (stateIdx - 1) & (MAX_HIST - 1);
    st       = &stateInfos[stateIdx];
    --gamePly;

    assert(pos_is_ok());
}

#ifdef USE_AVX512ICL

namespace Geometry {

constexpr auto Permuations = []() constexpr {
    constexpr std::array<std::tuple<i8, i8>, 64> offsets{{
      {2, -1},  {1, 0},   {2, 0},   {3, 0},   {4, 0},   {5, 0},   {6, 0},   {7, 0},    // N
      {2, 1},   {1, 1},   {2, 2},   {3, 3},   {4, 4},   {5, 5},   {6, 6},   {7, 7},    // NE
      {1, 2},   {0, 1},   {0, 2},   {0, 3},   {0, 4},   {0, 5},   {0, 6},   {0, 7},    // E
      {-1, 2},  {-1, 1},  {-2, 2},  {-3, 3},  {-4, 4},  {-5, 5},  {-6, 6},  {-7, 7},   // SE
      {-2, 1},  {-1, 0},  {-2, 0},  {-3, 0},  {-4, 0},  {-5, 0},  {-6, 0},  {-7, 0},   // S
      {-2, -1}, {-1, -1}, {-2, -2}, {-3, -3}, {-4, -4}, {-5, -5}, {-6, -6}, {-7, -7},  // SW
      {-1, -2}, {0, -1},  {0, -2},  {0, -3},  {0, -4},  {0, -5},  {0, -6},  {0, -7},   // W
      {1, -2},  {1, -1},  {2, -2},  {3, -3},  {4, -4},  {5, -5},  {6, -6},  {7, -7},   // NW
    }};

    std::array<std::array<Square, SQUARE_NB>, SQUARE_NB> permutations{};
    for (Square focus = SQ_A1; focus <= SQ_H8; ++focus)
    {
        for (int i = 0; i < 64; ++i)
        {
            const auto rank = static_cast<Rank>(rank_of(focus) + std::get<0>(offsets[i]));
            const auto file = static_cast<File>(file_of(focus) + std::get<1>(offsets[i]));
            permutations[focus][i] =
              (rank >= RANK_NB || file >= FILE_NB) ? SQ_NONE : make_square(file, rank);
        }
    }
    return permutations;
}();

enum PieceBit : u8 {
    PBIT_WHITE_PAWN = 0b00000001,
    PBIT_BLACK_PAWN = 0b00000010,
    PBIT_PAWN       = 0b00000011,
    PBIT_KNIGHT     = 0b00000100,
    PBIT_BISHOP     = 0b00001000,
    PBIT_ROOK       = 0b00010000,
    PBIT_QUEEN      = 0b00100000,
    PBIT_KING       = 0b01000000,
    PBIT_NONE       = 0b10000000,
};

constexpr PieceBit operator|(PieceBit a, PieceBit b) {
    return static_cast<PieceBit>(static_cast<u8>(a) | static_cast<u8>(b));
}

constexpr auto PieceToPieceBit = [] {
    std::array<PieceBit, 16> lut{};
    lut[W_PAWN]   = PBIT_WHITE_PAWN;
    lut[B_PAWN]   = PBIT_BLACK_PAWN;
    lut[W_KNIGHT] = PBIT_KNIGHT;
    lut[B_KNIGHT] = PBIT_KNIGHT;
    lut[W_BISHOP] = PBIT_BISHOP;
    lut[B_BISHOP] = PBIT_BISHOP;
    lut[W_ROOK]   = PBIT_ROOK;
    lut[B_ROOK]   = PBIT_ROOK;
    lut[W_QUEEN]  = PBIT_QUEEN;
    lut[B_QUEEN]  = PBIT_QUEEN;
    lut[W_KING]   = PBIT_KING;
    lut[B_KING]   = PBIT_KING;
    return lut;
}();

constexpr auto IncomingThreatsMask = [] {
    // PBIT_KING removed due to no king threats
    constexpr auto ORTH      = PBIT_QUEEN | PBIT_ROOK;
    constexpr auto DIAG      = PBIT_QUEEN | PBIT_BISHOP;
    constexpr auto ORTH_NEAR = PBIT_QUEEN | PBIT_ROOK;
    constexpr auto WHTE_PAWN = PBIT_QUEEN | PBIT_BISHOP | PBIT_WHITE_PAWN;
    constexpr auto BLCK_PAWN = PBIT_QUEEN | PBIT_BISHOP | PBIT_BLACK_PAWN;

    return std::array<PieceBit, 64>{
      PBIT_KNIGHT, ORTH_NEAR, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // N
      PBIT_KNIGHT, BLCK_PAWN, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // NE
      PBIT_KNIGHT, ORTH_NEAR, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // E
      PBIT_KNIGHT, WHTE_PAWN, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // SE
      PBIT_KNIGHT, ORTH_NEAR, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // S
      PBIT_KNIGHT, WHTE_PAWN, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // SW
      PBIT_KNIGHT, ORTH_NEAR, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // W
      PBIT_KNIGHT, BLCK_PAWN, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // NW
    };
}();

constexpr auto OutgoingThreatsMask = [] {
    std::array<u64, 16> mask{};
    mask[W_PAWN]   = 0b00000010'00000000'00000000'00000000'00000000'00000000'00000010'00000000;
    mask[B_PAWN]   = 0b00000000'00000000'00000010'00000000'00000010'00000000'00000000'00000000;
    mask[W_KNIGHT] = 0b00000001'00000001'00000001'00000001'00000001'00000001'00000001'00000001;
    mask[B_KNIGHT] = 0b00000001'00000001'00000001'00000001'00000001'00000001'00000001'00000001;
    mask[W_BISHOP] = 0b11111110'00000000'11111110'00000000'11111110'00000000'11111110'00000000;
    mask[B_BISHOP] = 0b11111110'00000000'11111110'00000000'11111110'00000000'11111110'00000000;
    mask[W_ROOK]   = 0b00000000'11111110'00000000'11111110'00000000'11111110'00000000'11111110;
    mask[B_ROOK]   = 0b00000000'11111110'00000000'11111110'00000000'11111110'00000000'11111110;
    mask[W_QUEEN]  = 0b11111110'11111110'11111110'11111110'11111110'11111110'11111110'11111110;
    mask[B_QUEEN]  = 0b11111110'11111110'11111110'11111110'11111110'11111110'11111110'11111110;
    mask[W_KING]   = 0;  // excluded
    mask[B_KING]   = 0;  // excluded
    return mask;
}();

constexpr auto SliderMask = [] {
    // PBIT_KING removed due to no king threats
    constexpr auto ORTH = PBIT_QUEEN | PBIT_ROOK;
    constexpr auto DIAG = PBIT_QUEEN | PBIT_BISHOP;

    return std::array<PieceBit, 64>{
      PBIT_NONE, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // N
      PBIT_NONE, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // NE
      PBIT_NONE, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // E
      PBIT_NONE, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // SE
      PBIT_NONE, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // S
      PBIT_NONE, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // SW
      PBIT_NONE, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH, ORTH,  // W
      PBIT_NONE, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG, DIAG,  // NW
    };
}();

constexpr auto OutgoingInclusions = [] {
    // Indexed by attacker
    std::array<PieceBit, 16> lut{};
    lut[W_PAWN]   = PBIT_KNIGHT | PBIT_ROOK;
    lut[B_PAWN]   = PBIT_KNIGHT | PBIT_ROOK;
    lut[W_KNIGHT] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[B_KNIGHT] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[W_BISHOP] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK;
    lut[B_BISHOP] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK;
    lut[W_ROOK]   = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK;
    lut[B_ROOK]   = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK;
    lut[W_QUEEN]  = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[B_QUEEN]  = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[W_KING]   = PBIT_NONE;
    lut[B_KING]   = PBIT_NONE;
    return lut;
}();

constexpr auto IncomingInclusions = [] {
    // Indexed by victim
    std::array<PieceBit, 16> lut{};
    lut[W_PAWN]   = PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[B_PAWN]   = PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[W_KNIGHT] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[B_KNIGHT] = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[W_BISHOP] = PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[B_BISHOP] = PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[W_ROOK]   = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[B_ROOK]   = PBIT_PAWN | PBIT_KNIGHT | PBIT_BISHOP | PBIT_ROOK | PBIT_QUEEN;
    lut[W_QUEEN]  = PBIT_KNIGHT | PBIT_QUEEN;
    lut[B_QUEEN]  = PBIT_KNIGHT | PBIT_QUEEN;
    lut[W_KING]   = PBIT_NONE;
    lut[B_KING]   = PBIT_NONE;
    return lut;
}();

static u64 non_zero(__m512i v) { return _mm512_test_epi8_mask(v, v); }
static u64 non_king(__m512i v) {
    return non_zero(_mm512_and_si512(v, _mm512_set1_epi8(~Geometry::PBIT_KING)));
}

static u64 ray_flip(u64 br) { return (br << 32) | (br >> 32); }
static u64 ray_fill(u64 br) {
    br = (br + 0x7E7E7E7E7E7E7E7EULL) & 0x8080808080808080ULL;
    return br - (br >> 7);
}

inline std::tuple<__m512i, u64> rayspace_permutation_for(Square s) {
    const auto squares = _mm512_loadu_epi8(Permuations[s].data());
    return {squares, _mm512_cmpneq_epi8_mask(squares, _mm512_set1_epi8(SQ_NONE))};
}

inline __m512i permute_board(__m512i squares, __m512i board) {
    return _mm512_permutexvar_epi8(squares, board);
}

inline __m512i permute_board(__m512i squares, const std::array<Piece, SQUARE_NB>& board) {
    return permute_board(squares, _mm512_loadu_epi8(board.data()));
}

inline u64 exclusion_mask(__m512i squares, Square s) {
    return _mm512_cmpneq_epi8_mask(squares, _mm512_set1_epi8(s));
}

inline __m512i convert_pieces_to_pbit(u64 valid, __m512i pieces) {
    return _mm512_maskz_shuffle_epi8(
      valid, _mm512_broadcast_i32x4(_mm_loadu_epi8(PieceToPieceBit.data())), pieces);
}

inline u64 find_closest(__m512i pbit) {
    const u64 occupied = non_zero(pbit);
    const u64 o        = occupied | 0x8181818181818181ULL;
    return (o ^ (o - 0x0303030303030303ULL)) & occupied;
}

inline u64 outgoing_threats(Piece pc, __m512i pbit, u64 closest) {
    return OutgoingThreatsMask[pc]
         & non_zero(_mm512_and_si512(pbit, _mm512_set1_epi8(OutgoingInclusions[pc]))) & closest;
}

inline u64 incoming_threats(Piece pc, __m512i pbit, u64 closest) {
    return non_zero(
             _mm512_and_si512(_mm512_and_si512(pbit, _mm512_loadu_epi8(IncomingThreatsMask.data())),
                              _mm512_set1_epi8(IncomingInclusions[pc])))
         & closest;
}

inline u64 find_sliders(__m512i pbit, u64 closest) {
    return non_zero(_mm512_and_si512(pbit, _mm512_loadu_epi8(SliderMask.data()))) & closest;
}

}

template<bool PutPiece, bool Incoming>
void write_multiple_dirties(
  __m512i squares, __m512i pieces, u64 br, Piece pc, Square s, DirtyThreats* dts) {
    static_assert(sizeof(DirtyThreat) == 4);

    const int dt_count = popcount(br);
    assert(dt_count <= 16);

    const DirtyThreat dt_template = Incoming ? DirtyThreat{NO_PIECE, pc, Square(0), s, PutPiece}
                                             : DirtyThreat{pc, NO_PIECE, s, Square(0), PutPiece};

    const __m512i template_v = _mm512_set1_epi32(dt_template.raw());
    auto*         write      = dts->list.make_space(dt_count);

    // Extract the list of squares and upconvert to 32 bits. There are never more than 16
    // incoming threats so this is sufficient.
    __m512i threat_squares = _mm512_maskz_compress_epi8(br, squares);
    threat_squares         = _mm512_cvtepi8_epi32(_mm512_castsi512_si128(threat_squares));

    __m512i threat_pieces = _mm512_maskz_compress_epi8(br, pieces);
    threat_pieces         = _mm512_cvtepi8_epi32(_mm512_castsi512_si128(threat_pieces));

    // Shift the piece and square into place
    threat_squares = _mm512_slli_epi32(threat_squares, Incoming ? DirtyThreat::PcSqOffset
                                                                : DirtyThreat::ThreatenedSqOffset);
    threat_pieces  = _mm512_slli_epi32(threat_pieces, Incoming ? DirtyThreat::PcOffset
                                                               : DirtyThreat::ThreatenedPcOffset);

    const __m512i dirties =
      _mm512_ternarylogic_epi32(template_v, threat_squares, threat_pieces, 254 /* A | B | C */);
    _mm512_storeu_si512(write, dirties);
}

template<bool PutPiece>
void write_slider_dirties(
  __m512i squares, __m512i pieces, u64 sliders, u64 victims, DirtyThreats* dts) {
    static_assert(sizeof(DirtyThreat) == 4);

    const int dt_count = popcount(victims);
    assert(popcount(victims) == popcount(sliders) && dt_count <= 8);

    const auto compress = [](u64 m, __m512i v) {
        return _mm256_cvtepu8_epi32(_mm512_castsi512_si128(_mm512_maskz_compress_epi8(m, v)));
    };
    const auto flip = [](__m512i v) { return _mm512_shuffle_i64x2(v, v, 0b01001110); };

    auto* write = dts->list.make_space(dt_count);

    auto p1  = compress(sliders, pieces);
    auto sq1 = compress(sliders, squares);
    auto p2  = compress(victims, flip(pieces));
    auto sq2 = compress(victims, flip(squares));

    p1  = _mm256_slli_epi32(p1, DirtyThreat::PcOffset);
    sq1 = _mm256_slli_epi32(sq1, DirtyThreat::PcSqOffset);
    p2  = _mm256_slli_epi32(p2, DirtyThreat::ThreatenedPcOffset);
    sq2 = _mm256_slli_epi32(sq2, DirtyThreat::ThreatenedSqOffset);

    auto dirties = _mm256_or_si256(_mm256_or_si256(p1, sq1), _mm256_or_si256(p2, sq2));
    if constexpr (!PutPiece)
        dirties = _mm256_or_si256(dirties, _mm256_set1_epi32(0x80000000));
    _mm256_storeu_si256((__m256i*) write, dirties);
}

template<bool PutPiece, bool ComputeRay, class NoRaysContaining>
void Position::update_piece_threats(Piece               pc,
                                    Square              s,
                                    DirtyThreats* const dts,
                                    // Silence spurious warning on GCC 10
                                    [[maybe_unused]] NoRaysContaining noRaysContaining) const {
    using namespace Geometry;

    const auto [squares, valid] = rayspace_permutation_for(s);
    const auto pieces           = permute_board(squares, board);
    const auto pbit             = convert_pieces_to_pbit(valid, pieces);
    const u64  closest          = find_closest(pbit);

    if (type_of(pc) != KING)
    {
        const u64 outgoing = outgoing_threats(pc, pbit, closest);
        const u64 incoming = incoming_threats(pc, pbit, closest);

        write_multiple_dirties<PutPiece, false>(squares, pieces, outgoing, pc, s, dts);
        write_multiple_dirties<PutPiece, true>(squares, pieces, incoming, pc, s, dts);
    }

    if constexpr (ComputeRay)
    {
        const u64 closest2 = [&] {
            if constexpr (std::is_same_v<NoRaysContaining, std::nullptr_t>)
                return closest;
            else
                return closest & exclusion_mask(squares, noRaysContaining);
        }();

        const u64 victims     = ray_flip(closest2 & non_king(pbit) & 0xFEFEFEFEFEFEFEFE);
        const u64 sliders     = find_sliders(pbit, closest2);
        const u64 discoveries = ray_fill(victims) & ray_fill(sliders);

        write_slider_dirties<PutPiece>(squares, pieces, sliders & discoveries,
                                       victims & discoveries, dts);
    }
}

void update_piece_threats_on_move(
  std::array<Piece, SQUARE_NB>& board, Piece pc, Square from, Square to, DirtyThreats* const dts) {
    using namespace Geometry;

    __m512i    mb        = _mm512_loadu_si512(board.data());
    const auto src_board = mb;

    mb = _mm512_mask_blend_epi8(square_bb(from), mb, _mm512_set1_epi8(NO_PIECE));
    mb = _mm512_mask_blend_epi8(square_bb(to), mb, _mm512_set1_epi8(pc));
    _mm512_storeu_si512(board.data(), mb);
    const auto dst_board = mb;

    const auto [src_squares, src_valid] = rayspace_permutation_for(from);
    const auto [dst_squares, dst_valid] = rayspace_permutation_for(to);
    const auto src_pieces               = permute_board(src_squares, src_board);
    const auto dst_pieces               = permute_board(dst_squares, dst_board);
    const auto src_pbit                 = convert_pieces_to_pbit(src_valid, src_pieces);
    const auto dst_pbit                 = convert_pieces_to_pbit(dst_valid, dst_pieces);
    const u64  src_closest              = find_closest(src_pbit);
    const u64  dst_closest              = find_closest(dst_pbit);
    const u64  src_closest2             = src_closest & exclusion_mask(src_squares, to);
    const u64  dst_closest2             = dst_closest & exclusion_mask(dst_squares, from);
    const u64  src_victims     = ray_flip(src_closest2 & non_king(src_pbit) & 0xFEFEFEFEFEFEFEFE);
    const u64  dst_victims     = ray_flip(dst_closest2 & non_king(dst_pbit) & 0xFEFEFEFEFEFEFEFE);
    const u64  src_sliders     = find_sliders(src_pbit, src_closest2);
    const u64  dst_sliders     = find_sliders(dst_pbit, dst_closest2);
    const u64  src_discoveries = ray_fill(src_victims) & ray_fill(src_sliders);
    const u64  dst_discoveries = ray_fill(dst_victims) & ray_fill(dst_sliders);

    if (type_of(pc) != KING)
    {
        const u64 src_outgoing = outgoing_threats(pc, src_pbit, src_closest);
        const u64 dst_outgoing = outgoing_threats(pc, dst_pbit, dst_closest);
        const u64 src_incoming = incoming_threats(pc, src_pbit, src_closest);
        const u64 dst_incoming = incoming_threats(pc, dst_pbit, dst_closest);

        write_multiple_dirties<false, false>(src_squares, src_pieces, src_outgoing, pc, from, dts);
        write_multiple_dirties<false, true>(src_squares, src_pieces, src_incoming, pc, from, dts);
        write_multiple_dirties<true, false>(dst_squares, dst_pieces, dst_outgoing, pc, to, dts);
        write_multiple_dirties<true, true>(dst_squares, dst_pieces, dst_incoming, pc, to, dts);
    }

    write_slider_dirties<false>(src_squares, src_pieces, src_sliders & src_discoveries,
                                src_victims & src_discoveries, dts);
    write_slider_dirties<true>(dst_squares, dst_pieces, dst_sliders & dst_discoveries,
                               dst_victims & dst_discoveries, dts);
}

void update_piece_threats_on_mutate(
  std::array<Piece, SQUARE_NB>& board, Piece oldPc, Piece pc, Square s, DirtyThreats* const dts) {
    using namespace Geometry;

    __m512i    mb        = _mm512_loadu_si512(board.data());
    const auto src_board = mb;

    mb = _mm512_mask_blend_epi8(square_bb(s), mb, _mm512_set1_epi8(pc));
    _mm512_storeu_si512(board.data(), mb);

    const auto [squares, valid] = rayspace_permutation_for(s);
    const auto pieces           = permute_board(squares, src_board);
    const auto pbit             = convert_pieces_to_pbit(valid, pieces);
    const u64  closest          = find_closest(pbit);

    const u64 old_outgoing = outgoing_threats(oldPc, pbit, closest);
    const u64 old_incoming = incoming_threats(oldPc, pbit, closest);
    const u64 new_outgoing = outgoing_threats(pc, pbit, closest);
    const u64 new_incoming = incoming_threats(pc, pbit, closest);

    write_multiple_dirties<false, false>(squares, pieces, old_outgoing, oldPc, s, dts);
    write_multiple_dirties<false, true>(squares, pieces, old_incoming, oldPc, s, dts);
    write_multiple_dirties<true, false>(squares, pieces, new_outgoing, pc, s, dts);
    write_multiple_dirties<true, true>(squares, pieces, new_incoming, pc, s, dts);
}

#else

inline void add_dirty_threat(DirtyThreats* const dts,
                             bool                putPiece,
                             Piece               pc,
                             Piece               threatened,
                             Square              s,
                             Square              threatenedSq) {
    dts->list.push_back({pc, threatened, s, threatenedSq, putPiece});
}

constexpr bool can_slider_threat(Piece pc, Piece slider) {
    return type_of(pc) != QUEEN || type_of(slider) == QUEEN;
}

template<bool PutPiece, bool ComputeRay, class NoRaysContaining>
void Position::update_piece_threats(Piece               pc,
                                    Square              s,
                                    DirtyThreats* const dts,
                                    // Silence spurious warning on GCC 10
                                    [[maybe_unused]] NoRaysContaining noRaysContaining) const {
    const Bitboard occupied         = pieces();
    const auto [bAttacks, rAttacks] = both_attacks_bb(s, occupied);
    const Bitboard  sliderAttacks   = bAttacks | rAttacks;
    const Bitboard  occupiedNoK     = occupied ^ pieces(KING);
    const PieceType pt              = type_of(pc);
    const Bitboard  sliders = (pieces(BISHOP, QUEEN) & bAttacks) | (pieces(ROOK, QUEEN) & rAttacks);

    auto process_sliders = [&](bool addDirectAttacks) {
        const Bitboard noRaysContainingBB = [&] {
            if constexpr (std::is_same_v<NoRaysContaining, std::nullptr_t>)
                return -1;
            else
                return s | noRaysContaining;
        }();

        Bitboard b = sliders;
        while (b)
        {
            Square sliderSq = pop_lsb(b);
            Piece  slider   = piece_on(sliderSq);

            const Bitboard ray        = ray_pass_bb(sliderSq, s);
            const Bitboard discovered = ray & sliderAttacks & occupiedNoK;

            assert(!more_than_one(discovered));
            if (discovered && (ray & noRaysContainingBB) != noRaysContainingBB)
            {
                const Square threatenedSq = lsb(discovered);
                const Piece  threatenedPc = piece_on(threatenedSq);
                if (can_slider_threat(threatenedPc, slider))
                    add_dirty_threat(dts, !PutPiece, slider, threatenedPc, sliderSq, threatenedSq);
            }

            if (addDirectAttacks && can_slider_threat(pc, slider))
                add_dirty_threat(dts, PutPiece, slider, pc, sliderSq, s);
        }
    };

    // Kings emit no direct threats
    if (pt == KING)
    {
        if constexpr (ComputeRay)
            process_find_sliders(false);
        return;
    }

    const Bitboard threatTargets   = pt == PAWN                 ? pieces(KNIGHT, ROOK)
                                   : pt == BISHOP || pt == ROOK ? pieces(PAWN, KNIGHT, BISHOP, ROOK)
                                                                : occupiedNoK;
    Bitboard       threatened      = (pt == BISHOP  ? bAttacks
                                      : pt == ROOK  ? rAttacks
                                      : pt == QUEEN ? sliderAttacks
                                                    : attacks_bb(pt, s, color_of(pc)))
                                   & threatTargets;
    Bitboard       incomingThreats = attacks_bb(KNIGHT, s) & pieces(KNIGHT);

    if (pt == KNIGHT || pt == ROOK)
        incomingThreats |= (attacks_bb(PAWN, s, WHITE) & pieces(BLACK, PAWN))
                         | (attacks_bb(PAWN, s, BLACK) & pieces(WHITE, PAWN));

    while (threatened)
    {
        Square threatenedSq = pop_lsb(threatened);
        Piece  threatenedPc = piece_on(threatenedSq);
        assert(threatenedSq != s);
        assert(threatenedPc != NO_PIECE);

        add_dirty_threat(dts, PutPiece, pc, threatenedPc, s, threatenedSq);
    }

    if constexpr (ComputeRay)
        process_find_sliders(true);
    else
        incomingThreats |= pt == QUEEN ? sliders & pieces(QUEEN) : sliders;

    while (incomingThreats)
    {
        Square srcSq = pop_lsb(incomingThreats);
        Piece  srcPc = piece_on(srcSq);
        assert(srcSq != s);
        assert(srcPc != NO_PIECE);

        add_dirty_threat(dts, PutPiece, srcPc, pc, srcSq, s);
    }
}

#endif

Key Position::prefetch_key(Move m) const {
    Square from     = m.from_sq();
    Square to       = m.to_sq();
    Piece  pc       = piece_on(from);
    Piece  captured = piece_on(to);
    Key    k        = st->key ^ Zobrist::side;

    k ^= Zobrist::psq[captured][to] ^ Zobrist::psq[pc][to] ^ Zobrist::psq[pc][from];

    if (captured || type_of(pc) == PAWN)
        return k;

    return adjust_key50<true>(k);
}

// Helper used to do/undo a castling move. This is a bit
// tricky in Chess960 where from/to squares can overlap.
template<bool Do>
void Position::do_castling(Color                              us,
                           Square                             from,
                           Square&                            to,
                           Square&                            rfrom,
                           Square&                            rto,
                           DirtyThreats* const                dts,
                           [[maybe_unused]] DirtyPiece* const dp) {

    bool kingSide = to > from;
    rfrom         = to;  // Castling is encoded as "king captures friendly rook"
    rto           = relative_square(us, kingSide ? SQ_F1 : SQ_D1);
    to            = relative_square(us, kingSide ? SQ_G1 : SQ_C1);

    assert(!Do || dp);

    if constexpr (Do)
    {
        dp->to        = to;
        dp->remove_pc = dp->add_pc = make_piece(us, ROOK);
        dp->remove_sq              = rfrom;
        dp->add_sq                 = rto;
    }

    // Remove both pieces first since squares could overlap in Chess960
    remove_piece(Do ? from : to, dts);
    remove_piece(Do ? rfrom : rto, dts);
    put_piece(make_piece(us, KING), Do ? to : from, dts);
    put_piece(make_piece(us, ROOK), Do ? rto : rfrom, dts);
}


// Used to do a "null move": it flips
// the side to move without executing any move on the board.
void Position::do_null_move() {

    assert(!checkers());

    StateInfo* previousSt = st;
    stateIdx              = (stateIdx + 1) & (MAX_HIST - 1);
    st                    = &stateInfos[stateIdx];

    // Remaining fields are recomputed, invalidated or overwritten below.
    std::memcpy(st, previousSt, offsetof(StateInfo, blockersForKing));
    st->piecePlacement = previousSt->piecePlacement;


    if (st->epSquare != SQ_NONE)
    {
        st->key ^= Zobrist::enpassant[file_of(st->epSquare)];
        st->epSquare = SQ_NONE;
    }

    st->key ^= Zobrist::side;

    st->repWindow = 0;

    st->capturedPiece = NO_PIECE;

    sideToMove = ~sideToMove;

    set_extra_bitboards();

    st->repetition = 0;

    assert(pos_is_ok());
}


// Must be used to undo a "null move"
void Position::undo_null_move() {

    assert(!checkers());

    stateIdx   = (stateIdx - 1) & (MAX_HIST - 1);
    st         = &stateInfos[stateIdx];
    sideToMove = ~sideToMove;
}


// Tests if the SEE (Static Exchange Evaluation)
// value of the move is greater or equal to the given threshold. We'll use an
// algorithm similar to alpha-beta pruning with a null window.
bool Position::see_ge(Move m, int threshold) const {

    assert(m.is_ok());

    // Only deal with normal moves, assume others pass a simple SEE
    if (m.type_of() != NORMAL)
        return VALUE_ZERO >= threshold;

    Square from = m.from_sq(), to = m.to_sq();

    assert(piece_on(from) != NO_PIECE);

    int swap = PieceValue[piece_on(to)] - threshold;
    if (swap < 0)
        return false;

    swap = PieceValue[piece_on(from)] - swap;
    if (swap <= 0)
        return true;

    assert(color_of(piece_on(from)) == sideToMove);
    Bitboard occupied  = pieces() ^ from ^ to;  // xoring to is important for pinned piece logic
    Color    stm       = sideToMove;
    Bitboard attackers = attackers_to(to, occupied);
    Bitboard stmAttackers, bb;
    int      res = 1;

    while (true)
    {
        stm = ~stm;
        attackers &= occupied;

        // If stm has no more attackers then give up: stm loses
        if (!(stmAttackers = attackers & pieces(stm)))
            break;

        // Don't allow pinned pieces to attack as long as there are
        // pinners on their original square.
        if (pinners(~stm) & occupied)
        {
            stmAttackers &= ~blockers_for_king(stm);

            if (!stmAttackers)
                break;
        }

        res ^= 1;

        // Locate and remove the next least valuable attacker, and add to
        // the bitboard 'attackers' any X-ray attackers behind it.
        if ((bb = stmAttackers & pieces(PAWN)))
        {
            if ((swap = PawnValue - swap) < res)
                break;
            occupied ^= least_significant_square_bb(bb);

            attackers |= attacks_bb(BISHOP, to, occupied) & pieces(BISHOP, QUEEN);
        }

        else if ((bb = stmAttackers & pieces(KNIGHT)))
        {
            if ((swap = KnightValue - swap) < res)
                break;
            occupied ^= least_significant_square_bb(bb);
        }

        else if ((bb = stmAttackers & pieces(BISHOP)))
        {
            if ((swap = BishopValue - swap) < res)
                break;
            occupied ^= least_significant_square_bb(bb);

            attackers |= attacks_bb(BISHOP, to, occupied) & pieces(BISHOP, QUEEN);
        }

        else if ((bb = stmAttackers & pieces(ROOK)))
        {
            if ((swap = RookValue - swap) < res)
                break;
            occupied ^= least_significant_square_bb(bb);

            attackers |= attacks_bb(ROOK, to, occupied) & pieces(ROOK, QUEEN);
        }

        else if ((bb = stmAttackers & pieces(QUEEN)))
        {
            swap = QueenValue - swap;
            //  implies that the previous recapture was done by a higher rated piece than a Queen (King is excluded)
            assert(swap >= res);
            occupied ^= least_significant_square_bb(bb);

            const auto [bishopAttacks, rookAttacks] = both_attacks_bb(to, occupied);
            attackers |=
              (bishopAttacks & pieces(BISHOP, QUEEN)) | (rookAttacks & pieces(ROOK, QUEEN));
        }

        else  // KING
              // If we "capture" with the king but the opponent still has attackers,
              // reverse the result.
            return (attackers & ~pieces(stm)) ? res ^ 1 : res;
    }

    return bool(res);
}

// Tests whether the position is drawn by 50-move rule
// or by repetition. It does not detect stalemates.
bool Position::is_draw(int ply) const {

    if (st->rule50 > 99 && (!checkers() || MoveList<ALL>(*this).size()))
        return true;

    return is_repetition(ply);
}

// Return a draw score if a position repeats once earlier but strictly
// after the root, or repeats twice before or at the root.
bool Position::is_repetition(int ply) const { return st->repetition && st->repetition < ply; }

// Tests whether there has been at least one repetition
// of positions since the last capture or pawn move.
bool Position::has_repeated() const {
    for (int i = 0; i <= st->repWindow - 4; ++i)
        if (stateInfos[(stateIdx - i) & (MAX_HIST - 1)].repetition)
            return true;
    return false;
}


// Tests if the position has a move which draws by repetition.
// This function accurately matches the outcome of is_draw() over all legal moves.
bool Position::upcoming_repetition(int ply) const {
    Key originalKey = st->key;
    Key other       = originalKey ^ stateInfos[(stateIdx - 1) & (MAX_HIST - 1)].key ^ Zobrist::side;

    for (int i = 3; i <= st->repWindow; i += 2)
    {
        const StateInfo* stp0 = &stateInfos[(stateIdx - i + 1) & (MAX_HIST - 1)];
        const StateInfo* stp  = &stateInfos[(stateIdx - i) & (MAX_HIST - 1)];
        other ^= stp0->key ^ stp->key ^ Zobrist::side;

        if (other != 0)
            continue;

        Key moveKey = originalKey ^ stp->key;

        int j        = repetition_hash(moveKey);
        int distance = 1;

        // Probe the repetition table for a move with the same key and distance from the current position.
        while (repetitionTable.distances[j] >= distance)
        {
            // If the keys match, check if the move is a repetition of the current position.
            if (repetitionTable.keys[j] == moveKey)
            {
                Move   move = repetitionTable.moves[j];
                Square s1   = move.from_sq();
                Square s2   = move.to_sq();

                // The path must be clear of pieces for a move to be legal.
                if (!((between_bb(s1, s2) ^ s2) & pieces()))
                {
                    auto b = st->piecePlacement;
                    swap_nibble(b, s1, s2);

                    if (b == stp->piecePlacement)
                    {
                        // For nodes before or at the root, check that the move is a
                        // repetition rather than a move to the current position.
                        if (ply > i || stp->repetition)
                            return true;
                    }
                }

                break;
            }

            // Advance to the next slot in the probe sequence
            ++distance;
            j = (j + 1) & REPETITION_TABLE_MASK;
        }
    }
    return false;
}


// Flips position with the white and black sides reversed. This
// is only useful for debugging e.g. for finding evaluation symmetry bugs.
std::optional<PositionSetError> Position::flip() {

    string            f, token;
    std::stringstream ss(fen());

    for (Rank r = RANK_8;; --r)  // Piece placement
    {
        std::getline(ss, token, r > RANK_1 ? '/' : ' ');
        f.insert(0, token + (f.empty() ? " " : "/"));

        if (r == RANK_1)
            break;
    }

    ss >> token;                        // Active color
    f += (token == "w" ? "B " : "W ");  // Will be lowercased later

    ss >> token;  // Castling availability
    f += token + " ";

    std::transform(f.begin(), f.end(), f.begin(),
                   [](unsigned char c) { return char(islower(c) ? toupper(c) : tolower(c)); });

    ss >> token;  // En passant square
    f += (token == "-" ? token : token.replace(1, 1, token[1] == '3' ? "6" : "3"));

    std::getline(ss, token);  // Half and full moves
    f += token;

    return set(f, is_chess960());
}

void Position::copy_state_infos(const Position& other) {
    std::memcpy(stateInfos, other.stateInfos, sizeof(stateInfos));
    stateIdx = other.stateIdx;
    st       = &stateInfos[stateIdx];
}


bool Position::material_key_is_ok() const { return compute_material_key() == st->materialKey; }


// Performs some consistency checks for the position object
// and raise an assert if something wrong is detected.
// This is meant to be helpful when debugging.
bool Position::pos_is_ok() const {

    if ((sideToMove != WHITE && sideToMove != BLACK) || piece_on(square<KING>(WHITE)) != W_KING
        || piece_on(square<KING>(BLACK)) != B_KING
        || (ep_square() != SQ_NONE && relative_rank(sideToMove, ep_square()) != RANK_6))
        assert(0 && "pos_is_ok: Default");

    if (count<KING>(WHITE) != 1 || count<KING>(BLACK) != 1
        || attackers_to(square<KING>(~sideToMove)) & pieces(sideToMove))
        assert(0 && "pos_is_ok: Kings");

    if ((pieces(PAWN) & (Rank1BB | Rank8BB)) || count<PAWN>(WHITE) > 8 || count<PAWN>(BLACK) > 8)
        assert(0 && "pos_is_ok: Pawns");


    if (ep_square() != SQ_NONE)
    {
        Square ksq = square<KING>(sideToMove);

        Bitboard captured = (ep_square() + pawn_push(~sideToMove)) & pieces(~sideToMove, PAWN);
        Bitboard pawns    = attacks_bb(PAWN, ep_square(), ~sideToMove) & pieces(sideToMove, PAWN);
        Bitboard potentialCheckers = pieces(~sideToMove) ^ captured;

        if (!captured || !pawns
            || ((attackers_to(ksq, pieces() ^ captured ^ ep_square() ^ lsb(pawns))
                 & potentialCheckers)
                && (attackers_to(ksq, pieces() ^ captured ^ ep_square() ^ msb(pawns))
                    & potentialCheckers)))
            assert(0 && "pos_is_ok: En passant square");
    }

    if ((pieces(WHITE) & pieces(BLACK)) || (pieces(WHITE) | pieces(BLACK)) != pieces()
        || popcount(pieces(WHITE)) > 16 || popcount(pieces(BLACK)) > 16)
        assert(0 && "pos_is_ok: Bitboards");

    for (PieceType p1 = PAWN; p1 <= KING; ++p1)
        for (PieceType p2 = PieceType(p1 + 1); p2 <= KING; ++p2)
            if (pieces(p1) & pieces(p2))
                assert(0 && "pos_is_ok: Bitboards");

    for (Piece pc : Pieces)
        if (pieceCount[pc] != popcount(pieces(color_of(pc), type_of(pc)))
            || pieceCount[pc] != std::count(board.begin(), board.end(), pc))
            assert(0 && "pos_is_ok: Pieces");

    for (Color c : {WHITE, BLACK})
        for (CastlingRights cr : {c & KING_SIDE, c & QUEEN_SIDE})
        {
            if (!can_castle(cr))
                continue;

            if (piece_on(castling_rook_square(cr)) != make_piece(c, ROOK)
                || castlingRightsMask[castlingRookSquare[cr]] != cr
                || (castlingRightsMask[square<KING>(c)] & cr) != cr)
                assert(0 && "pos_is_ok: Castling");
        }

    assert(material_key_is_ok() && "pos_is_ok: materialKey");

    return true;
}

}  // namespace Stockfish
