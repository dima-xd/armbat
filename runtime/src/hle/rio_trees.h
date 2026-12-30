#pragma once
// Trees in one piece (30 Dec). The game's city file cuts every crown into 4 to 28 clumps of leaves (35,438 of its 45,000 near pieces), and each is loaded, looked at, sorted and handed on by itself in every picture:
// between 250 and 500 m that was 4 ms of the 16 at the beach. Here the pieces of one tree that share a material become one, in the expansion file itself: the same corners and triangles in the same order,
// in the same place of the file, which keeps its length. The old bytes go to files/rio_trees.old first; files/rio_trees with a 0 puts them back at the next start.
// lod_table.bin: N, N times {offset, size} of a record in lod_data.bin. A record: kind, box, number of levels, for each level a byte, the number of pieces, the pieces of 50 bytes; a byte at the end.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>
namespace armbat::rio_trees {
using u32 = std::uint32_t; using u8 = std::uint8_t;
constexpr long long kTable = 0x61989e82, kData = 0x619dba04;            // in main.12030
constexpr u32 kTableSize = 334680, kDataSize = 67126356, kPiece = 50;
inline u32 Get(const u8* p) { u32 v; std::memcpy(&v, p, 4); return v; }
inline void Put(u8* p, u32 v) { std::memcpy(p, &v, 4); }
struct Change { u32 at; std::vector<u8> bytes; };                       // in lod_data.bin; at >= 0x80000000: in lod_table.bin
struct Result { std::vector<Change> changes; int records = 0, before = 0, after = 0, passed = 0; };

inline bool Make(const std::vector<u8>& table, const std::vector<u8>& data, Result& out) {
    const u32 n = Get(table.data());
    if (n == 0 || 4 + 8ull * n > table.size()) return false;
    std::vector<u8> sizes(table.begin() + 4, table.begin() + 4 + 8 * n);
    for (u32 k = 0; k < n; ++k) {
        const u32 at = Get(&table[4 + 8 * k]), size = Get(&table[8 + 8 * k]);
        if (static_cast<unsigned long long>(at) + size > data.size() || size < 33) return false;
        const u8* const r = &data[at];
        const u32 levels = Get(r + 28);
        if (levels == 0 || levels > 8) { ++out.passed; continue; }
        // the whole record has to be as expected, or it is left alone
        struct Level { u32 at, count; }; std::array<Level, 8> level{}; u32 i = 32; bool fits = true;
        for (u32 l = 0; l < levels && fits; ++l) {
            if (i + 5 > size) { fits = false; break; }
            level[l] = {i, Get(r + i + 1)};
            if (level[l].count > 4000 || i + 5 + level[l].count * kPiece > size) { fits = false; break; }
            i += 5 + level[l].count * kPiece;
        }
        if (!fits || i + 1 != size) { ++out.passed; continue; }
        std::vector<u8> made(r, r + 32); std::vector<Change> moved; bool any = false;
        for (u32 l = 0; l < levels; ++l) {
            const u8* const p0 = r + level[l].at + 5; const u32 count = level[l].count;
            made.push_back(r[level[l].at]); const std::size_t number = made.size(); made.resize(number + 4); u32 left = 0;
            std::vector<char> done(count, 0);
            for (u32 a = 0; a < count; ++a) {
                if (done[a]) continue;
                const u8* const p = p0 + a * kPiece; done[a] = 1;
                std::vector<u32> with{a};
                const auto plain = [&](const u8* q) { return Get(q + 36) == 1 && Get(q + 40) != 0 && Get(q + 44) != 0 && Get(q + 40) % 24 == 0 && Get(q + 44) % 6 == 0 && q[48] == 0 && q[49] == 0
                    && static_cast<unsigned long long>(Get(q + 32)) + 1 + Get(q + 40) + Get(q + 44) <= data.size(); };
                u32 end = plain(p) ? Get(p + 32) + 1 + Get(p + 40) + Get(p + 44) : 0, corners = Get(p + 40) / 24;
                // only what lies one behind the other in the file: then the joined piece fits where they were
                if (Get(p + 4) == 233 && plain(p)) for (u32 b = a + 1; b < count; ++b) {
                    const u8* const q = p0 + b * kPiece;
                    if (Get(q + 4) != 233 || !plain(q) || Get(q + 32) != end || corners + Get(q + 40) / 24 > 6000) break;
                    corners += Get(q + 40) / 24; end += 1 + Get(q + 40) + Get(q + 44); with.push_back(b); done[b] = 1;
                }
                const std::size_t to = made.size(); made.insert(made.end(), p, p + kPiece); ++left;
                if (with.size() < 2) continue;
                any = true; out.before += static_cast<int>(with.size()); ++out.after;
                Change c{Get(p + 32), {}}; c.bytes.push_back(data[Get(p + 32)]);
                float box[6]; std::memcpy(box, p + 8, 24); u32 vb = 0, ib = 0;
                for (const u32 b : with) {
                    const u8* const q = p0 + b * kPiece; const u8* const from = &data[Get(q + 32) + 1]; float w[6]; std::memcpy(w, q + 8, 24);
                    for (int x = 0; x < 3; ++x) { box[x] = std::min(box[x], w[x]); box[x + 3] = std::max(box[x + 3], w[x + 3]); }
                    c.bytes.insert(c.bytes.end(), from, from + Get(q + 40)); vb += Get(q + 40);
                }
                u32 first = 0;
                for (const u32 b : with) {
                    const u8* const q = p0 + b * kPiece; const u8* const from = &data[Get(q + 32) + 1 + Get(q + 40)]; const u32 own = Get(q + 40) / 24;
                    for (u32 x = 0; x < Get(q + 44); x += 2) {
                        const u32 v = from[x] | from[x + 1] << 8;
                        if (v >= own) return false;
                        c.bytes.push_back(static_cast<u8>(v + first)); c.bytes.push_back(static_cast<u8>((v + first) >> 8));
                    }
                    ib += Get(q + 44); first += own;
                }
                std::memcpy(&made[to + 8], box, 24); Put(&made[to + 40], vb); Put(&made[to + 44], ib);
                moved.push_back(std::move(c));
            }
            Put(&made[number], left);
        }
        made.push_back(r[size - 1]);
        if (!any) continue;
        ++out.records; Put(&sizes[8 * k + 4], static_cast<u32>(made.size()));
        out.changes.push_back({at, std::move(made)});
        for (Change& c : moved) out.changes.push_back(std::move(c));
    }
    out.changes.push_back({0x80000004u, std::move(sizes)});
    return true;
}

// The file with the old bytes: "RIOT", 1 = whole, number, then {at, size, old bytes}.
inline long long Place(u32 at) { return at >= 0x80000000u ? kTable + (at - 0x80000000u) : kData + at; }
inline bool Read(std::FILE* f, long long at, void* to, std::size_t size) { return fseeko(f, at, SEEK_SET) == 0 && std::fread(to, 1, size, f) == size; }
inline bool Write(std::FILE* f, long long at, const void* from, std::size_t size) { return fseeko(f, at, SEEK_SET) == 0 && std::fwrite(from, 1, size, f) == size; }
inline bool Settle(std::FILE* f) { return std::fflush(f) == 0 && fsync(fileno(f)) == 0; }

inline bool PutBack(const char* city, const char* old) {                 // true: the file is as Gameloft made it
    std::FILE* const o = std::fopen(old, "rb"); if (o == nullptr) return true;
    char head[4]; u32 whole = 0, n = 0;
    if (std::fread(head, 1, 4, o) != 4 || std::memcmp(head, "RIOT", 4) != 0 || std::fread(&whole, 4, 1, o) != 1 || std::fread(&n, 4, 1, o) != 1 || whole != 1) { std::fclose(o); std::remove(old); return true; }     // stopped before anything was changed
    std::FILE* const f = std::fopen(city, "r+b"); if (f == nullptr) { std::fclose(o); return false; }
    bool ok = true; std::vector<u8> b;
    for (u32 i = 0; i < n && ok; ++i) { u32 h[2]; ok = std::fread(h, 4, 2, o) == 2 && h[1] <= kDataSize; if (ok) { b.resize(h[1]); ok = std::fread(b.data(), 1, h[1], o) == h[1] && Write(f, Place(h[0]), b.data(), h[1]); } }
    ok = Settle(f) && ok; std::fclose(f); std::fclose(o);
    if (ok) std::remove(old);
    return ok;
}
// city: the expansion file; old: where the old bytes are kept; done: a small file that says it is finished. Returns a line for the log, or nothing when there was nothing to do.
inline std::string Prepare(const std::string& city, const std::string& old, const std::string& done, bool on) {
    std::FILE* d = std::fopen(done.c_str(), "rb"); const bool finished = d != nullptr; if (d != nullptr) std::fclose(d);
    if (on && finished) {                                                // a new expansion file under the old mark?
        std::FILE* const f = std::fopen(city.c_str(), "rb"); std::FILE* const m = std::fopen(done.c_str(), "rb"); u8 now[64]{}, then[64]{};
        const bool same = f != nullptr && m != nullptr && Read(f, kTable + 4 + 8 * 17, now, 64) && std::fread(then, 1, 64, m) == 64 && std::memcmp(now, then, 64) == 0;
        if (f != nullptr) std::fclose(f);
        if (m != nullptr) std::fclose(m);
        if (same) return {};
        std::remove(done.c_str()); std::remove(old.c_str());             // the file is fresh: the old bytes belong to one that is gone
    } else if (!on || !finished) {
        std::FILE* const o = std::fopen(old.c_str(), "rb"); const bool begun = o != nullptr; if (o != nullptr) std::fclose(o);
        if (begun) { if (!PutBack(city.c_str(), old.c_str())) return "trees: the old bytes could not be put back"; std::remove(done.c_str()); if (!on) return "trees: as in the original again"; }
        if (!on) return {};
    }
    std::FILE* const f = std::fopen(city.c_str(), "r+b"); if (f == nullptr) return "trees: the city file cannot be written, " + city;
    char name[13]{};
    std::vector<u8> table(kTableSize), data;
    Result r; bool ok = Read(f, kData - 12, name, 12) && std::memcmp(name, "lod_data.bin", 12) == 0 && Read(f, kTable - 13, name, 13) && std::memcmp(name, "lod_table.bin", 13) == 0 && Read(f, kTable, table.data(), kTableSize);
    if (!ok) { std::fclose(f); return "trees: not the city file that is known, left alone"; }
    data.resize(kDataSize); ok = Read(f, kData, data.data(), kDataSize) && Make(table, data, r);
    if (!ok) { std::fclose(f); return "trees: the city file is not as expected, left alone"; }
    std::FILE* const o = std::fopen(old.c_str(), "wb"); if (o == nullptr) { std::fclose(f); return "trees: no room for the old bytes"; }
    const u32 head[2] = {0, static_cast<u32>(r.changes.size())}; ok = std::fwrite("RIOT", 1, 4, o) == 4 && std::fwrite(head, 4, 2, o) == 2;
    for (const Change& c : r.changes) {
        if (!ok) break;
        const u32 h[2] = {c.at, static_cast<u32>(c.bytes.size())}; const u8* const from = c.at >= 0x80000000u ? &table[c.at - 0x80000000u] : &data[c.at];
        ok = std::fwrite(h, 4, 2, o) == 2 && std::fwrite(from, 1, c.bytes.size(), o) == c.bytes.size();
    }
    const u32 whole = 1; ok = ok && Settle(o) && Write(o, 4, &whole, 4) && Settle(o); std::fclose(o);
    if (!ok) { std::fclose(f); std::remove(old.c_str()); return "trees: no room for the old bytes"; }
    for (const Change& c : r.changes) if (ok) ok = Write(f, Place(c.at), c.bytes.data(), c.bytes.size());
    ok = Settle(f) && ok; std::fclose(f);
    if (!ok) { PutBack(city.c_str(), old.c_str()); return "trees: writing failed, put back"; }
    std::FILE* const c = std::fopen(city.c_str(), "rb"); u8 mark[64]{}; ok = c != nullptr && Read(c, kTable + 4 + 8 * 17, mark, 64); if (c != nullptr) std::fclose(c);
    std::FILE* const m = std::fopen(done.c_str(), "wb"); if (m != nullptr) { std::fwrite(mark, 1, 64, m); Settle(m); std::fclose(m); }
    char line[160]; std::snprintf(line, sizeof line, "trees: %d pieces of leaves are now %d, in %d records (%d records of another kind)", r.before, r.after, r.records, r.passed);
    return line;
}
}  // namespace armbat::rio_trees
