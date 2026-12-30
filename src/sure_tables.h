// Our own tables of endings beyond Syzygy's men (av2-sure, in the AtomicDB
// tree): which positions White wins for sure.  One file an ending with the
// files of its pawns, each also for the mirror image; one bit a position:
//   KPPPvKBP_agh-b.sure    White wins for sure, counted from rule50 = 0
//   KPPPvKBP_agh-b.could   not set: White cannot win (not needed)
// Slice = sum of (rank - 2) * 6^j over the pawns, White's first, as named.
// Inside: black to move, then 6 bits a man: ..., black king, white king.
#ifndef SURE_TABLES_H_INCLUDED
#define SURE_TABLES_H_INCLUDED

#include <string>

namespace Stockfish {

class Position;

namespace SureTables {

enum Answer {
    NOTHING,
    WHITE_WINS,
    WHITE_CANNOT_WIN
};

extern bool on;

// Opens the tables of a directory; an empty path closes them.  Returns what
// happened, for the console.
std::string init(const std::string& path);

Answer probe(const Position& pos);

}
}

#endif
