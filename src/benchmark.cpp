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

#include "benchmark.h"
#include "numa.h"
#include "misc.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <vector>

namespace {

// clang-format off
const std::vector<std::string> AtomicDefaults = {
  "setoption name UCI_Chess960 value false",
  "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",
  "rn2kb1r/1pp1p2p/p2q1pp1/3P4/2P3b1/4PN2/PP3PPP/R2QKB1R b KQkq - 0 1",
  "rn1qkb1r/p5pp/2p5/3p4/N3P3/5P2/PPP4P/R1BQK3 w Qkq - 0 1",
  "r4b1r/2kb1N2/p2Bpnp1/8/2Pp3p/1P1PPP2/P5PP/R3K2R b KQ - 0 1",
  "4K1R1/RR6/8/8/8/8/qqq3p1/7k b - - 0 1",
  "7k/8/8/3pP3/8/8/8/K7 w - d6 0 1",
  "6kr/6P1/8/8/8/8/8/K7 w - - 0 1",
  "6rk/8/8/8/8/8/8/K5R1 w - - 0 1",
  "5BBB/8/8/8/8/8/6k1/7K w - - 0 1",
  "8/8/8/8/8/8/NkN5/1K6 w - - 0 1",
  "setoption name UCI_Chess960 value true",
  "bbqnnrkr/pppppppp/8/8/8/8/PPPPPPPP/BBQNNRKR w HFhf - 0 1",
  "Rr2k1rR/3K4/3p4/8/8/8/7P/8 w kq - 0 1",
  "1R4kr/4K3/8/8/8/8/8/8 b k - 0 1",
  "setoption name UCI_Chess960 value false",

  // Decided positions, mates proven in AtomicDB. Within the default depth their
  // root score passes the seekMate threshold before the search finds the mate,
  // so changes that act only while seeking a mate move the bench.
  "rnb1k1nr/pp4pp/2p5/1B1pp3/1b2q3/2P1PPP1/PP1P3P/RNB1K1R1 b Qkq - 0 1",  // Black mates in 6
  "4k3/1Qr1b3/3pppp1/p6p/Pp5P/1P2P3/2PP1PP1/R1B1KB1R w KQ - 0 1",         // White mates in 22
  "6k1/4b1p1/rp2ppB1/p2p3p/2P2Q2/4P3/PP1P1PPP/R1B1K2R w KQ - 0 1",        // White mates in 5
  "2k5/7n/3p3p/pppP1Pp1/8/2N5/PPPB2PP/4R1K1 w - - 0 1",                   // White mates in 12
  "3r1kn1/5B2/3pp1p1/pp6/3PPp1p/N6P/PPPQ1PP1/2R1K2R b K - 0 1",           // Black is mated in 10
  "6k1/p7/6p1/3n3p/3P4/P7/1P3r2/7K w - - 0 1"                             // White is mated in 4
};
// clang-format on

// Positions of one side from 7 games between Atomic-Stockfish and Varifish,
// as long as neither engine saw the game as decided.
// clang-format off
const std::vector<std::vector<std::string>> AtomicBenchmarkPositions = {
  {
    "rnbqkbnr/ppppp2p/5pp1/8/8/4PP2/PPPP2PP/RNBQKBNR w KQkq - 0 1",
    "rnbqkbnr/pp1pp2p/2p2pp1/8/8/2N1PP2/PPPP2PP/R1BQKBNR w KQkq - 0 2",
    "rnbqkbnr/pp1p3p/2p1ppp1/8/3P4/2N1PP2/PPP3PP/R1BQKBNR w KQkq - 0 3",
    "rnbqkbnr/pp1p3p/4ppp1/8/3P4/4PP2/PPP3PP/R1BQKBNR w KQkq - 0 4",
    "rnbqkbnr/1p1p3p/p3ppp1/8/3P4/4PP1N/PPP3PP/R1BQKB1R w KQkq - 0 5",
    "rnbqkb1r/1p1p3p/p3pppn/3P4/8/4PP1N/PPP3PP/R1BQKB1R w KQkq - 1 6",
    "rnbqkb1r/1p1p3p/p3ppp1/3P2N1/6n1/4PP2/PPP3PP/R1BQKB1R w KQkq - 3 7",
    "rnb1kb1r/1p1p1N1p/p3ppp1/q2P4/6n1/4PP2/PPP3PP/R1BQKB1R w KQkq - 5 8",
    "rnb1kb1r/1p1p1N1p/4ppp1/3P4/8/4PP2/PPP2nPP/R1BQK2R w KQkq - 1 9",
    "rnb1k2r/1p1p1N1p/4ppp1/3P4/1b6/3QPP2/PPP2nPP/R1B1K2R w KQkq - 3 10",
    "rnb1k2r/3p1N1p/1p2ppp1/3P4/1b6/3QPP2/PPP2nPP/R1B2K1R w kq - 0 11",
    "rnb1k2r/3p3p/1p2ppp1/3P4/8/3QPP2/PPP2nPP/R1B2K1R w kq - 0 12",
    "1nb1k2r/3p3p/1p2ppp1/3P4/8/4PP2/PPP2nPP/R1B2K1R w k - 0 13",
    "1nb1k2r/3p3p/1p3pp1/8/P7/4PP2/1PP2nPP/R1B2K1R w k - 0 14",
    "1nb1k2r/3p3p/5pp1/8/8/4PP2/1PP2nPP/R1B2K1R w k - 0 15",
    "1n2k2r/Rb1p3p/5pp1/8/8/4PP2/1PP2nPP/2B2K1R w k - 2 16",
    "1n2k2r/Rb5p/5pp1/3p4/1P6/4PP2/2P2nPP/2B2K1R w k d6 0 17",
    "4k2r/Rb1n3p/5pp1/1P1p4/8/4PP2/2P2nPP/2B2K1R w k - 1 18",
    "4k2r/Rb5p/5pp1/1Pnp4/8/B3PP2/2P2nPP/5K1R w k - 3 19",
    "4k2r/Rb5p/5pp1/1P1p4/n1P5/B3PP2/5nPP/5K1R w k - 1 20",
    "4kB1r/Rb5p/5pp1/1P6/n7/4PP2/5nPP/5K1R w k - 0 21",
    "4kB1r/Rb5p/5p2/1P4p1/n7/4PP2/5nPP/5KR1 w k - 0 22",
    "4kB1r/Rb5p/5p2/1P4p1/n3P3/3n1P2/6PP/5KR1 w k - 1 23",
    "4kB1r/Rb5p/5p2/1P4p1/n3P1P1/5P2/7P/4nKR1 w k - 1 24",
    "4kB1r/Rb6/5p2/1P4pp/n3P1PP/5P2/8/4nKR1 w k h6 0 25",
    "4kBr1/Rb6/5p2/1P4pp/n3P1PP/5P2/8/4nK1R w - - 2 26",
    "4kBr1/Rb6/5p2/1P5p/4P1P1/2n2P2/8/4nK1R w - - 1 27",
    "4kBr1/Rb6/1P3p2/7p/4P1P1/5P2/4n3/4nK1R w - - 1 28",
    "4kBr1/Rb6/1P3p2/8/4P3/5P2/4n2R/4nK2 w - - 0 29",
    "4k1r1/Rb4B1/1P3p2/8/4P3/5P2/2n1n2R/5K2 w - - 2 30",
    "4k1r1/1b4B1/1P6/R4p2/4P3/5P2/2n1n2R/5K2 w - - 0 31",
    "4k1r1/1b4B1/1P6/R4p2/4PP2/6n1/2n4R/5K2 w - - 1 32",
    "4k1r1/1b4B1/1P6/R4p2/4PP2/8/2n1n2R/6K1 w - - 3 33",
    "4k1r1/1b4B1/1P6/R4p2/1n2PP2/8/4nK1R/8 w - - 5 34",
    "4k1r1/1b4B1/1P6/R7/1n3P2/7R/4nK2/8 w - - 0 35",
    "4k1r1/1b4B1/1P6/2Rn4/5P2/7R/4nK2/8 w - - 2 36",
    "4k1r1/1b4B1/1P6/3n4/2R2P2/7R/5K2/6n1 w - - 4 37",
    "6r1/1b3kB1/1P6/3n4/2R2P2/3R4/5K2/6n1 w - - 6 38",
    "2b3r1/5kB1/1P6/3n1P2/2R5/3R4/5K2/6n1 w - - 1 39",
    "2b3r1/5kB1/1P6/3n1P2/2R5/6Rn/5K2/8 w - - 3 40",
    "2b3r1/5kB1/1P6/3n1Pn1/2R5/6R1/8/4K3 w - - 5 41",
    "6r1/5kB1/8/3n1Pn1/2R5/6R1/8/4K3 w - - 0 42",
    "6r1/5kB1/2R5/3n1P2/8/5nR1/8/4K3 w - - 2 43",
    "r7/5kB1/2R5/3n1P2/8/5nR1/5K2/8 w - - 4 44"
  },
  {
    "rnbqkbnr/1p1ppppp/p1p5/8/6P1/3P1N2/PPP1PP1P/RNBQKB1R b KQkq - 1 1",
    "rnbqkbnr/1p2pppp/p1pp4/8/6P1/3PBN2/PPP1PP1P/RN1QKB1R b KQkq - 1 2",
    "rnbqkbnr/4pppp/pppp4/8/6P1/2NPBN2/PPP1PP1P/R2QKB1R b KQkq - 1 3",
    "rnbqkbnr/4ppp1/pppp4/7p/4N1P1/3PBN2/PPP1PP1P/R2QKB1R b KQkq - 1 4",
    "rnbqkbnr/4p1p1/pppp1p2/8/4N3/3PBN2/PPP1PP1P/R2QKB1R b KQkq - 0 5",
    "rn1qkbnr/4p1p1/pppp1p2/8/4N3/3PBN2/PPP1PP1P/R2QK2R b KQkq - 0 6",
    "rn1qkbnr/6p1/pppppp2/8/4N3/3PBN2/PPP1PP1P/R2QK1R1 b Qkq - 1 7",
    "rn1qkbn1/6p1/pppppp2/6N1/8/3PBN2/PPP1PP2/R2QK3 b Qq - 1 8",
    "rn1qkb2/6pN/pppppp1n/8/8/3PBN2/PPP1PP2/R2QK3 b Qq - 3 9",
    "rn1qk3/4b1pN/pppppp1n/8/8/3PBN2/PPPKPP2/R2Q4 b q - 5 10",
    "rn1qk3/4b1pN/ppp1pp1n/3p4/8/3PBN2/PPP1PP2/R1KQ4 b q - 1 11",
    "rn1qk3/4b1pN/ppp1pp1n/8/3p1B2/3P1N2/PPP1PP2/R1KQ4 b q - 1 12",
    "rn1qk3/6pN/pppbpp1n/8/3p1B2/3P1N2/PPP1PP2/R1K3Q1 b q - 3 13",
    "rn1qk3/6pN/pppbpp2/8/3p1Bn1/3P1N2/PPP1PP2/R1K4Q b q - 5 14",
    "rn1qk3/6pN/pppbpp2/8/3p1B1N/3P4/PPP1PP1n/R1K4Q b q - 7 15",
    "rn1qkN2/6p1/1ppbpp2/p7/3p1B1N/3P4/PPP1PP1n/R1K4Q b q - 1 16",
    "r2qkN2/6p1/nppbpp2/p7/3p1B1N/3P4/PPP1PPQn/R1K5 b q - 3 17",
    "r2qkN2/6p1/nppbpp2/p7/3p1BnN/3P3Q/PPP1PP2/R1K5 b q - 5 18",
    "r2qkN2/6p1/nppbp3/p4pB1/3p2nN/3P3Q/PPP1PP2/R1K5 b q - 1 19",
    "r3kN2/2q3p1/nppbp1N1/p4pB1/3p2n1/3P3Q/PPP1PP2/R1K5 b q - 3 20",
    "r3kN2/2q3p1/npp1p1N1/p4pB1/3p2n1/3P3Q/P1P1PP2/R1K5 b q - 0 21",
    "r3kN2/6p1/npp1p1N1/p4pB1/3p2n1/2PP3Q/P3PP1q/R1K5 b q - 0 22",
    "r3kN1N/6p1/npp1p3/5pB1/p2p2n1/2PP3Q/P3PP1q/R1K5 b q - 1 23",
    "r3kN1N/6p1/npp1p3/5pB1/p2p2n1/2PP4/P3PP2/R1K2Qq1 b q - 3 24",
    "r3kN2/5Np1/npp1pn2/5pB1/p2p4/2PP4/P3PP2/R1K2Qq1 b q - 5 25",
    "r3kN2/5Np1/npp1pn2/5pB1/3pP3/p1PP4/P4P2/R1K2Qq1 b q e3 0 26",
    "r3kN2/5Np1/npp1pn2/5pB1/4P3/p2P4/P4P2/R2K1Qq1 b q - 1 27",
    "r3kN2/5Np1/1pp1pn2/2n2pB1/4P3/p2P4/P4P2/R2K4 b q - 0 28",
    "r3kN2/6p1/1ppNpn2/2n3B1/8/p2P4/P4P2/R2K4 b q - 1 29",
    "r2k1N2/6p1/1ppNpn2/2n3B1/8/p2P1P2/P7/R2K4 b - - 0 30",
    "3k1N2/6p1/1pp1pn2/1Nn3B1/r7/p2P1P2/P7/R2K4 b - - 2 31",
    "3k4/6p1/1pp5/1Nn3B1/6r1/p2P1P2/P7/R2K4 b - - 0 32",
    "8/3k2p1/1pp5/1Nn5/8/p2P4/P7/R2K4 b - - 0 33",
    "8/N2k2p1/1pp1n3/8/8/p2P4/P7/R2K4 b - - 2 34",
    "8/N2k2p1/1p2n3/2p5/3P4/p7/P7/R2K4 b - - 0 35",
    "8/N2k2p1/1p2n3/8/8/p7/P7/2RK4 b - - 1 36",
    "8/N2k2p1/1p6/2n5/8/p1R5/P7/3K4 b - - 3 37",
    "8/N5p1/1p2k3/2n5/8/p4R2/P7/3K4 b - - 5 38",
    "8/N5p1/1p2k3/5R2/n7/p7/P7/3K4 b - - 7 39",
    "8/N5p1/1p2k3/5R2/8/p1n5/P7/4K3 b - - 9 40"
  },
  {
    "rnbqkb1r/pp1ppppp/7n/2p5/3P4/P7/1PP1PPPP/RNBQKBNR w KQkq - 0 1",
    "rnb1kb1r/pp1ppppp/7n/q1p5/3P4/P4P2/1PP1P1PP/RNBQKBNR w KQkq - 1 2",
    "rnb1kb1r/pp1ppppp/7n/q7/2pP4/P1N2P2/1PP1P1PP/R1BQKBNR w KQkq - 0 3",
    "rnb1kb1r/pp1ppp1p/6pn/q7/2pPP3/P1N2P2/1PP3PP/R1BQKBNR w KQkq - 0 4",
    "rnb1kb1r/pp1p1p1p/6pn/q3p3/2pPP1P1/P1N2P2/1PP4P/R1BQKBNR w KQkq e6 0 5",
    "rnb1kb1r/pp1p1p1p/6p1/q3p3/2pPP3/P1N2P2/1PP4P/R2QKBNR w KQkq - 0 6",
    "rnb1kb1r/pp1p3p/6p1/q3pp2/2pPP3/P1N2P1B/1PP4P/R2QK1NR w KQkq f6 0 7",
    "rnb1kb1r/pp5p/6p1/q2pp3/2pP4/P1N2P1B/1PP4P/R2QK1NR w KQkq d6 0 8",
    "rnb2b1r/pp1Bk2p/6p1/q2pp3/2pP4/P1N2P2/1PP4P/R2QK1NR w KQ - 2 9",
    "rnb2b1r/pp1Bk2p/6p1/q2p4/2p2P2/P7/1PP4P/R2QK1NR w KQ - 0 10",
    "rnb2b1r/pp1Bk2p/6p1/q2p4/5P2/P7/2P4P/R2QK1NR w KQ - 0 11",
    "rnb4r/pp1Bk1bp/6p1/q2p4/5P2/P1P5/7P/R2QK1NR w KQ - 1 12",
    "rnb4r/pp1Bk2p/6p1/q2p4/3b1P2/P1P5/7P/1R1QK1NR w K - 3 13",
    "rnb4r/pp1Bk2p/6p1/q2p4/5P2/P1P2N2/5b1P/1R1QK2R w K - 5 14",
    "rnb4r/pp1Bk2p/6p1/3p4/q4P2/P1P2N2/5b1P/1R1Q1K1R w - - 7 15",
    "7r/p2Bk2p/6p1/3p4/5P2/P1P2N2/2q2b1P/3Q1K1R w - - 1 16",
    "1r6/p2Bk2p/6p1/3p4/5P2/P1P2N2/5b1P/5K1R w - - 1 17",
    "1r6/p3k2p/6p1/1B6/3p1P2/P1P2N2/5b1P/5K1R w - - 0 18",
    "1r6/4k2p/p5p1/1B6/3p1P1P/P1P2N2/5b2/5K1R w - - 0 19",
    "1r6/4k2p/p5p1/1B6/3p1P1P/P1P2N2/6K1/6bR w - - 2 20",
    "8/4k2p/p5p1/8/B2p1P1P/P1P2N2/1r4K1/6bR w - - 4 21",
    "8/4k2p/p5p1/8/B2p1P1P/P1P5/2rN2K1/6bR w - - 6 22",
    "8/4k2p/p7/8/B2p3P/P1P5/2rN2K1/6bR w - - 0 23",
    "8/4k2p/p7/7P/B2p4/P1P5/3N2K1/2r3bR w - - 1 24",
    "8/4k2p/p7/7P/B7/P4N2/6K1/2r3bR w - - 0 25",
    "8/4k3/p6p/7P/8/P4N2/2B3K1/2r3bR w - - 0 26",
    "8/4k3/7p/p6P/8/P4NK1/2B5/2r3bR w - - 0 27",
    "8/4k3/7p/p6P/5K2/P4N2/2B2b2/2r4R w - - 2 28",
    "8/4k3/7p/p4K1P/8/P4N2/2B2b2/8 w - - 0 29",
    "8/8/3kK2p/p6P/8/P4N2/2B2b2/8 w - - 2 30",
    "8/3K4/3k3p/p6P/8/P4Nb1/2B5/8 w - - 4 31",
    "8/3K4/7p/p1k4P/4B3/P4Nb1/8/8 w - - 6 32",
    "8/3K4/6Bp/p1k4P/5b2/P4N2/8/8 w - - 8 33",
    "8/3K4/6Bp/p1k4P/3N4/P3b3/8/8 w - - 10 34",
    "8/3K4/2k3Bp/p4N1P/8/P3b3/8/8 w - - 12 35",
    "8/8/4K1Bp/p1k2N1P/8/P3b3/8/8 w - - 14 36",
    "8/8/6Bp/p1kK1N1P/5b2/P7/8/8 w - - 16 37",
    "8/8/6Bp/p4N1P/2kK1b2/P7/8/8 w - - 18 38",
    "8/8/6Bp/p1k2N1P/5b2/P2K4/8/8 w - - 20 39",
    "8/8/6Bp/p4N1P/2k2b2/P7/4K3/8 w - - 22 40",
    "8/8/6Bp/p4N1P/3k1b2/P2K4/8/8 w - - 24 41",
    "8/8/6Bp/p4N1P/P2k4/3K4/3b4/8 w - - 1 42",
    "8/8/8/p6P/P7/2kK4/3b4/8 w - - 1 43",
    "8/8/8/p6P/P3K3/2k5/8/2b5 w - - 3 44",
    "8/8/7b/p3K2P/P7/2k5/8/8 w - - 5 45",
    "8/8/3K4/p6P/P4b2/2k5/8/8 w - - 7 46",
    "8/4K3/8/p6P/Pk3b2/8/8/8 w - - 9 47"
  },
  {
    "rnbqkbnr/p1p1pppp/8/1p1p4/5P2/5NP1/PPPPP2P/RNBQKB1R b KQkq - 1 1",
    "rn1qkbnr/p1p1pppp/8/1p1p4/3P1Pb1/5NP1/PPP1P2P/RNBQKB1R b KQkq d3 0 2",
    "rn1qkbnr/p1p1p1pp/8/1p1p1p2/3P1PbP/5NP1/PPP1P3/RNBQKB1R b KQkq h3 0 3",
    "rn1qkb1r/p1p1p1pp/5n2/1p1p1p2/2PP1PbP/5NP1/PP2P3/RNBQKB1R b KQkq c3 0 4",
    "rn1qkb1r/p1p3pp/4pn2/1p1p1p2/2PP1PbP/5NPB/PP2P3/RNBQK2R b KQkq - 1 5",
    "rn1qkb1r/p1p3pp/4pn2/1p3p2/3P1PbP/2N2NPB/PP2P3/R1BQK2R b KQkq - 1 6",
    "rn2kb1r/p1p3pp/4pn2/1p1q1p2/3PPPbP/2N2NPB/PP6/R1BQK2R b KQkq e3 0 7",
    "rn2kb1r/p1p3pp/4pn2/1p3p2/3PPPbP/5NPB/1P6/R1BQK2R b KQkq - 0 8",
    "rn2k2r/p1p3pp/4pn2/1p3p2/1b1PPPbP/5NPB/1P6/R1BQ1K1R b kq - 2 9",
    "rn2k2r/p1p3pp/4pn2/1p6/1b1P1P1P/6P1/1P6/R1BQ1K1R b kq - 0 10",
    "rn2k2r/p1p3pp/4pn2/1p6/3P1P1P/6P1/1P1bQ3/R1B2K1R b kq - 2 11",
    "4k2r/2p3pp/2n1pn2/1p6/3P1P1P/6P1/1P1bQ3/2B2K1R b k - 0 12",
    "4k2r/2p3pp/2n1p3/1p1P3n/5P1P/6P1/1P1bQ3/2B2K1R b k - 0 13",
    "4k2r/2p3pp/8/1p5n/1n3P1P/6P1/1P1bQ3/2B2K1R b k - 0 14",
    "4k2r/2p3pp/8/1p3P1n/1n5P/4b1P1/1P2Q3/2B2K1R b k - 0 15",
    "5rk1/2p3pp/8/1p3P1n/1n5P/3Qb1P1/1P6/2B2K1R b - - 2 16",
    "5rk1/2p3pp/5n2/1p3P2/1n5P/1Q2b1P1/1P6/2B2K1R b - - 4 17",
    "5rk1/2p3pp/5n2/1p1n1P2/7P/Q3b1P1/1P6/2B2K1R b - - 6 18",
    "5rk1/2p3pp/Q4n2/1pbn1P2/7P/6P1/1P6/2B2K1R b - - 8 19",
    "5rk1/2p3pp/Q2b1n2/1p1n1P1P/8/6P1/1P6/2B2K1R b - - 0 20",
    "5rk1/2p3p1/Q2b1n1p/1p1n1P1P/5B2/6P1/1P6/5K1R b - - 1 21",
    "4r1k1/2p3p1/Q2b1n1p/1p1nBP1P/8/6P1/1P6/5K1R b - - 3 22",
    "4r1k1/2p3p1/Q2b1n1p/1p2BP1P/8/4n1P1/1P6/6KR b - - 5 23",
    "r5k1/2p3p1/Q2b1n1p/1p2BP1P/6P1/4n3/1P6/6KR b - - 0 24",
    "6k1/2p3p1/3b1n1p/1p2BPPP/8/4n3/1P6/6KR b - - 0 25",
    "6k1/2p3p1/3b1n1p/4BPPP/1p6/4n3/1P3K2/7R b - - 1 26",
    "6k1/2p3p1/3b1n1p/4BPPP/8/1p2n3/1P2K3/7R b - - 1 27",
    "6k1/6p1/3b1n1p/2p1BPPP/8/1p2n3/1P2K3/R7 b - - 1 28",
    "R5k1/6p1/3b3p/2p3PP/8/1p6/1P2K3/8 b - - 1 29",
    "1b4k1/6p1/R6p/2p3PP/8/1p6/1P2K3/8 b - - 3 30",
    "R5k1/6p1/3b3p/2p3PP/8/1p6/1P2K3/8 b - - 5 31",
    "1b4k1/6p1/R6p/2p3PP/8/1p6/1P2K3/8 b - - 7 32"
  },
  {
    "rnbqkbnr/pppppp1p/8/P7/6p1/8/1PPPPPPP/RNBQKBNR w KQkq - 0 1",
    "rnbqkbnr/pppp1p1p/8/P3p3/3P2p1/8/1PP1PPPP/RNBQKBNR w KQkq e6 0 2",
    "r1bqkbnr/pppp1p1p/n7/P3p3/3PP1p1/8/1PP2PPP/RNBQKBNR w KQkq - 1 3",
    "r1bqkbnr/pppp1p1p/8/P3p3/1n1PP1p1/5N2/1PP2PPP/RNBQKB1R w KQkq - 3 4",
    "r1bqkbnr/pppp3p/5p2/P3p1N1/1n1PP1p1/8/1PP2PPP/RNBQKB1R w KQkq - 0 5",
    "r1bqkbnr/pp1p3p/2p2p2/PB2p1N1/1n1PP1p1/8/1PP2PPP/RNBQK2R w KQkq - 0 6",
    "r1b1kbnr/pp1pqN1p/2p2p2/PB2p3/1n1PP1p1/8/1PP2PPP/RNBQK2R w KQkq - 2 7",
    "r1b1kbnr/pp1pqN1p/2p2p2/PB2p3/3PP1p1/2P5/1Pn2PPP/RNBQK2R w KQkq - 1 8",
    "r1b1k1nr/pp1pqN1p/2p2p1b/PB2p3/3PP1p1/2P5/1Pn2PPP/RNBQ1K1R w kq - 3 9",
    "r1b1k1nr/pp2qN1p/2p2p1b/PB1pp1B1/3PP1p1/2P5/1Pn2PPP/RN1Q1K1R w kq d6 0 10",
    "r1b2knr/pp2q2p/2pN1p1b/PB1pp1B1/3PP1p1/2P5/1Pn2PPP/RN1Q1K1R w - - 2 11",
    "r1b2knr/pp5p/2pN4/PB1pp3/3PP1p1/2P1b3/1Pn2PPP/RN1Q1K1R w - - 1 12",
    "r1b2knr/p6p/1ppN4/PB1pp3/3PPPp1/2P1b3/1Pn3PP/RN1Q1K1R w - - 0 13",
    "r1b2k1r/p3nN1p/1pp5/PB1pp3/3PPPp1/2P1b3/1Pn3PP/RN1Q1K1R w - - 2 14",
    "r1b2k1r/p3nN2/1pp5/PB1pp2p/1P1PPPp1/2P1b3/2n3PP/RN1Q1K1R w - h6 0 15",
    "r1b2k1r/p4N2/1pp3n1/PB1ppP1p/1P1PP1p1/2P1b3/2n3PP/RN1Q1K1R w - - 1 16",
    "r1b2k1r/p4N2/1pp5/PB1ppP1p/1P1PP1pn/2P1b3/2n1K1PP/RN1Q3R w - - 3 17",
    "r1b2k1r/p4N2/1pp5/PB1ppP1p/1P1PP1p1/2P1bnP1/2n1K2P/RN1Q3R w - - 1 18",
    "r1b2k1r/p4N2/1pp5/PB1ppP1p/1P1PP3/2P1bnP1/2n1K3/RN1Q3R w - - 0 19",
    "r1b2k2/p7/1p6/P2ppP1p/1P1PP3/2P1bnP1/2n1K3/RN1Q3R w - - 0 20",
    "r4k2/p2b4/1p6/P2ppP1p/1P1PP3/N1P1bnP1/2n1K3/R2Q3R w - - 2 21",
    "r4k2/p2b4/8/3ppP1p/1P1PP3/2P1bnP1/2n1K3/R2Q3R w - - 0 22",
    "5k2/8/8/1b1ppP1p/1P1PP3/2P1bnP1/2n1K3/3Q3R w - - 1 23",
    "5k2/8/8/3ppP1p/bPPPP3/4bnP1/2n1K3/3Q3R w - - 1 24",
    "5k2/8/8/1P1ppP1p/b1PPP3/4b1P1/2nnK3/3Q3R w - - 1 25",
    "5k2/8/8/1P2pP1p/b2PP3/1n2b1P1/2n1K3/3Q3R w - - 1 26",
    "5k2/8/8/1P2pP1p/b3P3/1n4P1/2n1K3/7R w - - 0 27",
    "5k2/8/1P6/4pP1p/b2nP3/6P1/2n1K3/7R w - - 1 28",
    "5k2/8/1P6/4pP1p/bn1nP3/6P1/3K4/7R w - - 3 29",
    "5k2/1P6/n7/4pP1p/b2nP3/6P1/3K4/7R w - - 1 30",
    "5k2/1P6/n7/4pP2/b2nP3/8/3K4/7R w - - 0 31"
  },
  {
    "rnbqkbnr/1pppppp1/7p/p7/7P/BP6/P1PPPPP1/RN1QKBNR b KQkq - 1 1",
    "rnbqkbnr/1pp1ppp1/3p3p/p7/7P/BP2P3/P1PP1PP1/RN1QKBNR b KQkq - 0 2",
    "rn1qkbnr/1pp1ppp1/3p3p/p7/6bP/BP2PP2/P1PP2P1/RN1QKBNR b KQkq - 0 3",
    "rn1qkb1r/1pp1ppp1/3p1n1p/p7/2B3bP/BP2PP2/P1PP2P1/RN1QK1NR b KQkq - 2 4",
    "rn1qkb1r/1pp2pp1/3p3p/p7/6bP/BP2PP2/P1PP2P1/RN1QK1NR b KQkq - 0 5",
    "rn1qkb1r/1pp2pp1/3p3p/p4b2/4P2P/BP3P2/P1PP2P1/RN1QK1NR b KQkq - 0 6",
    "r2qkb1r/1pp2pp1/2np3p/p4b2/3PP2P/BP3P2/P1P3P1/RN1QK1NR b KQkq d3 0 7",
    "r2qkb1r/1pp2pp1/3p3p/p4b2/3PP2P/1P3P2/P1P3P1/RN1QK1NR b KQkq - 0 8",
    "r2qkb1r/1pp2pp1/7p/p2p1b2/3PP2P/1P3P1N/P1P3P1/RN1QK2R b KQkq - 1 9",
    "r2qk2r/1pp2pp1/7p/p2p1b2/1b1PP2P/1PP2P1N/P5P1/RN1QK2R b KQkq - 0 10",
    "r2q1rk1/1pp2pp1/7p/p2p1bN1/1b1PP2P/1PP2P2/P5P1/RN1QK2R b KQ - 2 11",
    "r2q1r1k/1pp2pp1/7p/p2p1bN1/1b1PP2P/NPP2P2/P5P1/R2QK2R b KQ - 4 12",
    "r2q1r1k/1p3pp1/7p/p1pp1bN1/1b1PP2P/NPP2P2/P3Q1P1/R3K2R b KQ - 1 13",
    "r2q1r1k/1p3pp1/7p/pQ1p1bN1/1b2P2P/NPP2P2/P5P1/R3K2R b KQ - 1 14",
    "r2q1r1k/1p1Q1pp1/7p/p1bp1bN1/4P2P/NPP2P2/P5P1/R3K2R b KQ - 3 15",
    "r2q1r1k/1p1Q1pp1/7p/p2p1bN1/4P2P/NPP2P2/P4bP1/R4K1R b - - 5 16",
    "r6k/1p4p1/7p/p2p1b2/4P2P/NPP2P2/P4bP1/R4K1R b - - 0 17",
    "r6k/6p1/7p/pp1p1b2/4P1PP/NPP2P2/P4b2/R4K1R b - g3 0 18",
    "4r2k/6p1/7p/pp1p1b1P/4P1P1/NPP2P2/P4b2/R4K1R b - - 0 19",
    "4r2k/6p1/7p/pp1p1b1P/4P1P1/NPP2P2/P7/4RKbR b - - 2 20",
    "4r2k/6p1/4b2p/pp1p3P/4P1P1/NPP2P2/P7/3R1KbR b - - 4 21",
    "4r2k/6p1/4b2p/1p1p3P/p1P1P1P1/NP3P2/P7/3R1KbR b - - 0 22",
    "4r2k/6p1/4b2p/1p5P/p1PpP1P1/1P3P2/P7/1N1R1KbR b - - 1 23",
    "4r2k/6p1/4b2p/1p5P/2PpPPP1/8/P7/1N1R1KbR b - - 0 24",
    "4r2k/6p1/4b2p/7P/3pPPP1/N7/P7/3R1KbR b - - 1 25",
    "5r1k/6p1/4b2p/7P/3pPPP1/N6R/P7/3R1Kb1 b - - 3 26",
    "5r1k/6p1/4b2p/5P1P/3pP1P1/N6R/P6b/3R1K2 b - - 0 27",
    "5r1k/6p1/4b2p/5P1P/3pP1P1/N5bR/P5K1/3R4 b - - 2 28",
    "5r1k/6p1/4b2p/5P1P/2N1P1P1/3p2bR/P5K1/3R4 b - - 1 29",
    "5r1k/6p1/3Nb2p/5P1P/4P1P1/6bR/P2p2K1/3R4 b - - 1 30",
    "5r1k/3b2p1/3N3p/5PPP/4P3/6bR/P2p2K1/3R4 b - - 0 31"
  },
  {
    "rnbqk1nr/ppppbppp/4p3/8/8/3P3P/PPP1PPP1/RNBQKBNR w KQkq - 0 1",
    "r1bqk1nr/ppppbppp/n3p3/8/8/3P2PP/PPP1PP2/RNBQKBNR w KQkq - 1 2",
    "r1bqk1nr/ppppb1pp/n3pp2/8/8/3P1NPP/PPP1PP2/RNBQKB1R w KQkq - 0 3",
    "r1bqk2r/ppppb1pp/n3pp1n/8/8/2PP1NPP/PP2PP2/RNBQKB1R w KQkq - 1 4",
    "r1bqk2r/p1ppb1pp/n3pp1n/1p6/Q7/2PP1NPP/PP2PP2/RNB1KB1R w KQkq b6 0 5",
    "r1bqk2r/p1ppb1pp/n3pp2/1p4N1/Q5n1/2PP2PP/PP2PP2/RNB1KB1R w KQkq - 2 6",
    "r1bq1k1r/p1ppb1pp/n3pp2/1p4N1/Q5n1/2PP2PP/PP2PP2/RNBK1B1R w - - 4 7",
    "r1b1qk1r/p1ppbNpp/n3pp2/1p6/Q5n1/2PP2PP/PP2PP2/RNBK1B1R w - - 6 8",
    "r3qk1r/pbppbNpp/n3pp2/Qp6/6n1/2PP2PP/PP2PP2/RNBK1B1R w - - 8 9",
    "r3qk1r/p1ppbNpp/n3pp2/Qp6/8/2PP2P1/PP2PP2/RNBK1B2 w - - 0 10",
    "r3qk1r/p1ppbNpp/4pp2/Qp6/1n6/2PPB1P1/PP2PP2/RN1K1B2 w - - 2 11",
    "r3qk1r/p1p1bNpp/3ppp2/QpB5/1n6/2PP2P1/PP2PP2/RN1K1B2 w - - 0 12",
    "r3qk1r/2p1bNpp/p2ppp2/QpB5/1n6/2PP2P1/PP1NPP2/R2K1B2 w - - 0 13",
    "r3qk1r/2p2N1p/p3pp2/Qp4p1/1n6/2PP2P1/PP1NPP2/R2K1B2 w - g6 0 14",
    "r3qk1r/2p2N2/p3pp2/Qp4pp/1n6/2PP2P1/PP1NPPB1/R2K4 w - h6 0 15",
    "r4k1r/2p1qN2/p1B1pp2/Qp4pp/1n6/2PP2P1/PP1NPP2/R2K4 w - - 2 16",
    "r4k1r/2p1qN2/p3p3/Qp3ppp/1n6/2PP2P1/PP1NPP2/R2K3B w - - 0 17",
    "r4k1r/2p1qN2/p3p3/Qp3pp1/1n1P3p/2P3P1/PP1NPP2/R2K3B w - - 0 18",
    "r4k1r/2p1qN2/p3p3/Qp3pp1/1nNP4/2P5/PP2PP2/R2K3B w - - 0 19",
    "r4k2/2p1qN2/p3p3/Qp2Npp1/1n1P4/2P5/PP2PP1r/R2K3B w - - 2 20",
    "r7/2p1qNk1/p3p3/Qp2Npp1/1nPP4/8/PP2PP1r/R2K3B w - - 1 21",
    "r3q3/2p3k1/p3p2N/Qp2Npp1/1nPP4/8/PP2PP1r/R2K3B w - - 3 22",
    "r3q3/2p2Nk1/p3p3/Qp2Np2/1nPP2p1/8/PP2PP1r/R2K3B w - - 0 23",
    "r3q3/2p2Nk1/p3p3/QpP1N3/1n1P1pp1/8/PP2PP1r/R2K3B w - - 0 24",
    "r3q3/2p2Nk1/p3p3/QpP1N3/1n1P2p1/8/PP3P1r/R2K3B w - - 0 25",
    "r3q3/2p2Nk1/p3p3/QpP1N3/3P2p1/8/PPn2P1r/2RK3B w - - 2 26",
    "r5q1/2p2Nk1/p3p3/QpP1N3/3P2p1/8/PPn2P1r/R2K3B w - - 4 27",
    "r7/2p3kq/p3p2N/QpP1N3/3P2p1/8/PPn2P1r/R2K3B w - - 6 28",
    "r7/2p3kq/p3p1NN/QpP5/3P2p1/7r/PPn2P2/R2K3B w - - 8 29",
    "r7/2p3kq/p3p1NN/1pP5/3P2p1/4n2r/PP1Q1P2/R2K3B w - - 10 30",
    "3r4/2p3kq/p3p1NN/1pP5/3P2p1/4n2r/PP1Q1P2/R3K2B w - - 12 31",
    "8/2p3kq/p3p1NN/1pPr4/3P2p1/4n2r/PP1Q1PB1/R3K3 w - - 14 32",
    "5N2/2p3k1/p3p2N/1pPr4/3P2p1/4n2r/PPqQ1PB1/R3K3 w - - 16 33",
    "5N2/2p3k1/p3p2N/1pPr4/3P2p1/7r/PP3PB1/R2nK3 w - - 1 34"
  }
};
// clang-format on

}  // namespace

namespace Stockfish::Benchmark {

// Builds a list of UCI commands to be run by bench. There
// are five parameters: TT size in MB, number of search threads that
// should be used, the limit value spent for each position, a file name
// where to look for positions in FEN format, and the type of the limit:
// depth, perft, nodes and movetime (in milliseconds). Examples:
//
// bench                            : search default positions up to depth 13
// bench 64 1 15                    : search default positions up to depth 15 (TT = 64MB)
// bench 64 1 100000 default nodes  : search default positions for 100K nodes each
// bench 64 4 5000 current movetime : search current position with 4 threads for 5 sec
// bench 16 1 5 blah perft          : run a perft 5 on positions in file "blah"
std::vector<std::string> setup_bench(const std::string& currentFen, std::istream& is) {

    std::vector<std::string> fens, list;
    std::string              go, token;

    // Assign default values to missing arguments
    std::string ttSize    = (is >> token) ? token : "16";
    std::string threads   = (is >> token) ? token : "1";
    std::string limit     = (is >> token) ? token : "13";
    std::string fenFile   = (is >> token) ? token : "default";
    std::string limitType = (is >> token) ? token : "depth";

    go = limitType == "eval" ? "eval" : "go " + limitType + " " + limit;

    if (fenFile == "default")
        fens = AtomicDefaults;

    else if (fenFile == "current")
        fens.push_back(currentFen);

    else
    {
        std::string   fen;
        std::ifstream file(fenFile);

        if (!file.is_open())
        {
            std::cerr << "Unable to open file " << fenFile << std::endl;
            exit(EXIT_FAILURE);
        }

        while (getline(file, fen))
            if (!fen.empty())
                fens.push_back(fen);

        file.close();
    }

    list.emplace_back("setoption name Threads value " + threads);
    list.emplace_back("setoption name Hash value " + ttSize);
    list.emplace_back("ucinewgame");

    for (const std::string& fen : fens)
        if (fen.find("setoption") != std::string::npos)
            list.emplace_back(fen);
        else
        {
            list.emplace_back("position fen " + fen);
            list.emplace_back(go);
        }

    return list;
}

BenchmarkSetup setup_benchmark(std::istream& is) {
    // TT_SIZE_PER_THREAD is chosen such that roughly half of the hash is used all positions
    // for the current sequence have been searched.
    static constexpr int TT_SIZE_PER_THREAD = 128;

    static constexpr int DEFAULT_DURATION_S = 150;

    BenchmarkSetup setup{};

    // Assign default values to missing arguments
    int desiredTimeS;

    if (!(is >> setup.threads))
        setup.threads = int(get_hardware_concurrency());
    else
        setup.originalInvocation += std::to_string(setup.threads);

    if (!(is >> setup.ttSize))
        setup.ttSize = TT_SIZE_PER_THREAD * setup.threads;
    else
        setup.originalInvocation += " " + std::to_string(setup.ttSize);

    if (!(is >> desiredTimeS))
        desiredTimeS = DEFAULT_DURATION_S;
    else
        setup.originalInvocation += " " + std::to_string(desiredTimeS);

    setup.filledInvocation += std::to_string(setup.threads) + " " + std::to_string(setup.ttSize)
                            + " " + std::to_string(desiredTimeS);

    auto getCorrectedTime = [&](int ply) {
        // time per move is fit roughly based on LTC games
        // seconds = 50/{ply+15}
        // ms = 50000/{ply+15}
        // with this fit 10th move gets 2000ms
        // adjust for desired 10th move time
        return 50000.0 / (static_cast<double>(ply) + 15.0);
    };

    float totalTime = 0;
    for (const auto& game : AtomicBenchmarkPositions)
        for (usize i = 0; i < game.size(); ++i)
            totalTime += float(getCorrectedTime(i + 1));

    float timeScaleFactor = static_cast<float>(desiredTimeS * 1000) / totalTime;

    for (const auto& game : AtomicBenchmarkPositions)
    {
        setup.commands.emplace_back("ucinewgame");
        int ply = 1;
        for (const std::string& fen : game)
        {
            setup.commands.emplace_back("position fen " + fen);
            const int correctedTime = static_cast<int>(getCorrectedTime(ply++) * timeScaleFactor);
            setup.commands.emplace_back("go movetime " + std::to_string(correctedTime));
        }
    }

    return setup;
}

}  // namespace Stockfish
