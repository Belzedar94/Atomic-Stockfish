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

#ifndef UCI_H_INCLUDED
#define UCI_H_INCLUDED

#include <atomic>
#include <iostream>
#include <string>
#include <string_view>

#include "engine.h"
#include "misc.h"
#include "search.h"

namespace Stockfish {

class Position;
class Move;
class Score;
enum Square : u8;
using Value = int;

constexpr auto StartFEN = "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1";

class UCIEngine {
   public:
    UCIEngine(CommandLine cli);

    void loop();
    bool execute(std::string_view command);

    static int to_cp(Value v, const Position& pos);
    // The internal value printed as one pawn, or 0 to print 100 centipawns for a 50% win
    // probability, as Stockfish does. The win rate model was fitted on an SFNNv20 network,
    // so the Legacy Atomic V1 networks keep PawnValue. AtomicDB compares positions of
    // different searches, so its workers ask for one number for every material count
    // (option "AtomicDB Eval Scale"). Only what is printed changes.
    static void set_cp_unit(bool sfnnv20, bool atomicdbScale) {
        cpUnit.store(!sfnnv20        ? PawnValue
                     : atomicdbScale ? PawnValue * 7 / 5
                                     : 0,
                     std::memory_order_relaxed);
    }
    static std::string format_score(const Score& s);
    // Compatibility wrappers. New protocol/binding code should include
    // uci_move.h and call the Engine/Search-independent UCI namespace.
    static std::string square(Square s);
    static std::string move(Move m, bool chess960 = false);
    static std::string wdl(Value v, const Position& pos);
    static std::string to_lower(std::string str);
    static Move        to_move(const Position& pos, std::string str);

    static Search::LimitsType parse_limits(std::istream& is);

    auto& engine_options() { return engine.get_options(); }

   private:
    static inline std::atomic<int> cpUnit{PawnValue};

    Engine      engine;
    CommandLine cli;

    static void print_info_string(std::string_view str);

    void go(std::istringstream& is);
    void bench(std::istream& args);
    void benchmark(std::istream& args);
    void position(std::istringstream& is);
    void setoption(std::istringstream& is);
    u64  perft(const Search::LimitsType&);

    static void on_update_no_moves(const Engine::InfoShort& info);
    static void on_update_full(const Engine::InfoFull& info, bool showWDL);
    static void on_iter(const Engine::InfoIter& info);
    static void on_bestmove(std::string_view bestmove, std::string_view ponder);

    void init_search_update_listeners();

    [[noreturn]] void terminate_on_critical_error(const std::string& fullCommand,
                                                  const std::string& message);
};

}  // namespace Stockfish

#endif  // #ifndef UCI_H_INCLUDED
