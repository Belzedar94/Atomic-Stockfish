#include "sure_tables.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>
#ifdef _WIN32
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#else
    #include <fcntl.h>
    #include <sys/mman.h>
    #include <unistd.h>
#endif

#include "bitboard.h"
#include "position.h"
#include "types.h"

namespace Stockfish::SureTables {

bool on = false;

namespace {

struct Table {
    std::vector<std::pair<Color, PieceType>> whole;  // the kings first
    std::vector<std::pair<Color, File>>      pawns;  // White's first
    const std::uint8_t *                     sure = nullptr, *could = nullptr;

    std::size_t slice() const { return (std::size_t(2) << (6 * whole.size())) / 8; }
    std::size_t bytes() const {
        std::size_t n = slice();
        for (std::size_t j = 0; j < pawns.size(); ++j)
            n *= 6;
        return n;
    }
};

std::unordered_map<std::uint64_t, Table> tables;
unsigned                                 men = 0;  // a bit for every number of men

// The key of an ending: 3 bits for each kind of man, 2 for the pawns of each
// file.  The kings are always there.
std::uint64_t man_bit(Color c, PieceType pt) {
    return 1ULL << (32 + 3 * (4 * int(c) + int(pt) - int(KNIGHT)));
}
std::uint64_t pawn_bit(Color c, File f) { return 1ULL << (16 * int(c) + 2 * int(f)); }

// Mapped, not read: every process shares the pages and none is committed.
// A file stays mapped until the process ends.
const std::uint8_t* map(const std::filesystem::path& path, std::size_t bytes) {
#ifdef _WIN32
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return nullptr;
    LARGE_INTEGER n;
    HANDLE        m = GetFileSizeEx(f, &n) && std::size_t(n.QuadPart) == bytes
                      ? CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr)
                      : nullptr;
    CloseHandle(f);
    if (!m)
        return nullptr;
    const void* p = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(m);
    return static_cast<const std::uint8_t*>(p);
#else
    int f = open(path.c_str(), O_RDONLY);
    if (f < 0)
        return nullptr;
    const void* p = lseek(f, 0, SEEK_END) == off_t(bytes)
                    ? mmap(nullptr, bytes, PROT_READ, MAP_SHARED, f, 0)
                    : MAP_FAILED;
    close(f);
    return p == MAP_FAILED ? nullptr : static_cast<const std::uint8_t*>(p);
#endif
}

// "KPPPvKBP_agh-b"
std::optional<Table> named(const std::string& name) {
    const std::size_t under = name.find('_'), v = name.find('v'), dash = name.find('-');
    if (under == std::string::npos || v > under || dash == std::string::npos || dash < under)
        return std::nullopt;
    const std::string side[2] = {name.substr(0, v), name.substr(v + 1, under - v - 1)};
    const std::string file[2] = {name.substr(under + 1, dash - under - 1), name.substr(dash + 1)};
    Table             t;
    t.whole = {{WHITE, KING}, {BLACK, KING}};
    for (Color c : {WHITE, BLACK})
    {
        std::size_t next = 0;
        if (side[c].empty() || side[c][0] != 'K')
            return std::nullopt;
        for (char x : side[c].substr(1))
            if (x == 'P')
            {
                if (next >= file[c].size() || file[c][next] < 'a' || file[c][next] > 'h')
                    return std::nullopt;
                t.pawns.emplace_back(c, File(file[c][next++] - 'a'));
            }
            else
            {
                const std::size_t kind = std::string("NBRQ").find(x);
                if (kind == std::string::npos)
                    return std::nullopt;
                t.whole.emplace_back(c, PieceType(int(KNIGHT) + int(kind)));
            }
        if (next != file[c].size())
            return std::nullopt;
    }
    return t.whole.size() + t.pawns.size() <= 8 ? std::optional<Table>(t) : std::nullopt;
}

}

std::string init(const std::string& path) {
    on = false;
    tables.clear();
    men = 0;
    if (path.empty() || path == "<empty>")
        return "Sure tables off";
    std::error_code e;
    std::size_t     bad = 0;
    for (std::filesystem::directory_iterator f(path, e), end; !e && f != end; f.increment(e))
    {
        std::filesystem::path p = f->path();
        if (p.extension() != ".sure")
            continue;
        std::optional<Table> t = named(p.stem().string());
        if (!t || !(t->sure = map(p, t->bytes())))
        {
            ++bad;
            continue;
        }
        t->could          = map(p.replace_extension(".could"), t->bytes());
        std::uint64_t key = 0;
        for (std::size_t j = 2; j < t->whole.size(); ++j)
            key += man_bit(t->whole[j].first, t->whole[j].second);
        for (const auto& [c, file] : t->pawns)
            key += pawn_bit(c, file);
        men |= 1u << (t->whole.size() + t->pawns.size());
        tables.insert_or_assign(key, std::move(*t));
    }
    on = !tables.empty();
    return "Sure tables: " + std::to_string(tables.size()) + " endings"
         + (bad ? ", " + std::to_string(bad) + " files are not tables" : "")
         + (e ? ", " + path + ": " + e.message() : "");
}

Answer probe(const Position& pos) {
    if (!(men >> pos.count<ALL_PIECES>() & 1) || pos.rule50_count() != 0
        || pos.ep_square() != SQ_NONE || pos.can_castle(ANY_CASTLING))
        return NOTHING;

    std::uint64_t kinds = 0, files[2] = {0, 0};
    for (Color c : {WHITE, BLACK})
    {
        for (PieceType pt : {KNIGHT, BISHOP, ROOK, QUEEN})
            kinds += man_bit(c, pt) * popcount(pos.pieces(c, pt));
        for (Bitboard b = pos.pieces(c, PAWN); b;)
        {
            const File f = file_of(pop_lsb(b));
            files[0] += pawn_bit(c, f);
            files[1] += pawn_bit(c, File(int(f) ^ 7));
        }
    }
    for (int mirror : {0, 7})
    {
        const auto it = tables.find(kinds + files[mirror != 0]);
        if (it == tables.end())
            continue;

        const Table& t    = it->second;
        Bitboard     left = pos.pieces();
        std::size_t  s = 0, i = 0, six = 1;
        for (std::size_t j = 0; j < t.whole.size(); ++j)
        {
            const Square sq = lsb(left & pos.pieces(t.whole[j].first, t.whole[j].second));
            left ^= square_bb(sq);
            i |= std::size_t(int(sq) ^ mirror) << (6 * j);
        }
        for (const auto& [c, file] : t.pawns)
        {
            const Square sq = lsb(left & pos.pieces(c, PAWN) & file_bb(File(int(file) ^ mirror)));
            left ^= square_bb(sq);
            s += six * std::size_t(int(rank_of(sq)) - 1);
            six *= 6;
        }
        i |= std::size_t(pos.side_to_move() == BLACK) << (6 * t.whole.size());
        const std::size_t byte = s * t.slice() + i / 8;
        if (t.sure[byte] >> (i % 8) & 1)
            return WHITE_WINS;
        return t.could && !(t.could[byte] >> (i % 8) & 1) ? WHITE_CANNOT_WIN : NOTHING;
    }
    return NOTHING;
}

}
