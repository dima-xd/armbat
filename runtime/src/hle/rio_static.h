// The city stays on the graphics chip (29 Dec). The game keeps its streets and houses in its own memory and hands all of it over at every draw: 340 draws and 5.4 MB copied for one picture of the high street,
// though hardly a corner changes from one picture to the next. Here every such array has a copy in a buffer that the chip reads, and only pieces that changed are written again; a draw sends its indices, no corners.
// Nobody tells when the game's loader writes a new house into an array, so every piece (16 corners) is looked at whole whenever it is drawn.
// (Up to 30 Dec only two corners were looked at, the whole piece every 16th picture: new streets stood in the picture with the corners of old ones, huge plates.)
// The chip may still be reading a piece for some pictures after the last draw with it. A piece that changed is therefore left alone until kRest pictures have passed without it, and its draws go the old way.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>
namespace rio_static {
constexpr unsigned kPiece = 16;
constexpr std::uint32_t kRest = 5;

struct Stream {              // one array of a draw: where the game has it, and (answer) where its first corner lies in the buffer
    std::uint32_t base = 0, stride = 0;
    const std::byte* data = nullptr;
    std::size_t at = 0;
};

class Store {
public:
    std::uint64_t written = 0, used = 0, refused = 0;        // bytes copied, draws served, draws that went the old way
    void Reset(std::byte* pool, std::size_t size) { pool_ = pool; size_ = size; taken_ = 0; areas_.clear(); closed_ = 0; }
    bool Ready() const { return pool_ != nullptr; }

    /** True when all corners the indices name lie in the buffer as they are in memory now. */
    bool Place(Stream* streams, int n, const std::uint16_t* index, int count, std::uint32_t top, std::uint32_t picture) {
        if (pool_ == nullptr) return false;
        if (closed_ != 0) {                                                           // was full: when the chip has let go of everything it starts again
            if (picture - closed_ <= kRest * 2) { ++refused; return false; }
            areas_.clear(); taken_ = 0; closed_ = 0;
        }
        const std::uint32_t pieces = top / kPiece + 1;
        Area* area[8];
        if (n > 8) return false;
        for (int s = 0; s < n; ++s) {
            area[s] = Get(streams[s], pieces, picture);
            if (area[s] == nullptr || static_cast<std::int32_t>(area[s]->off - picture) > 0) { ++refused; return false; }
        }
        // which pieces: one byte each, then as a list
        std::memset(mark_, 0, pieces);
        for (int i = 0; i < count; ++i) mark_[index[i] / kPiece] = 1;
        list_.clear();
        for (std::uint32_t p = 0; p < pieces; ++p) if (mark_[p]) list_.push_back(static_cast<std::uint16_t>(p));
        bool good = true;
        for (int s = 0; s < n; ++s) {
            bool all = true;
            const std::size_t size = std::size_t{kPiece} * streams[s].stride;
            for (std::size_t i = 0; i < list_.size(); ++i) {
                if (i + 4 < list_.size()) { const std::byte* const soon = streams[s].data + list_[i + 4] * size; for (std::size_t o = 0; o < size; o += 64) __builtin_prefetch(soon + o); }     // the time goes into waiting for the memory
                all = Look(*area[s], streams[s], list_[i], picture) && all;
            }
            if (!all) Trouble(*area[s], picture);
            good = good && all;
        }
        if (!good) { ++refused; return false; }
        for (int s = 0; s < n; ++s) {
            for (const std::uint16_t p : list_) area[s]->pieces[p].drawn = picture;
            streams[s].at = area[s]->at;
        }
        ++used;
        return true;
    }

private:
    struct Piece { std::uint64_t whole = 0; std::uint32_t drawn = 0; bool good = false, ever = false; };
    struct Area { std::uint32_t base, stride; std::size_t at; std::vector<Piece> pieces; std::uint32_t off = 0, since = 0, seen = 0; int trouble = 0; };

    static std::uint64_t Word(const std::byte* p) { std::uint64_t v; std::memcpy(&v, p, 8); return v; }
    static std::uint64_t Whole(const std::byte* p, std::size_t size) {                 // four rows side by side: 32 bytes in the time of one step
        std::uint64_t h[4] = {0x9e3779b97f4a7c15ull, 0xc2b2ae3d27d4eb4full, 0x165667b19e3779f9ull, 0x27d4eb2f165667c5ull}; std::size_t i = 0;
        const auto step = [&h](int k, std::uint64_t v) { h[k] = (h[k] ^ v) * 0xff51afd7ed558ccdull; h[k] ^= h[k] >> 32; };
        for (; i + 32 <= size; i += 32) { step(0, Word(p + i)); step(1, Word(p + i + 8)); step(2, Word(p + i + 16)); step(3, Word(p + i + 24)); }
        for (; i + 8 <= size; i += 8) step(0, Word(p + i));
        for (; i < size; ++i) step(1, static_cast<unsigned char>(p[i]));
        for (int k = 1; k < 4; ++k) step(0, h[k] + static_cast<std::uint64_t>(k));
        return h[0];
    }
    Area* Get(const Stream& s, std::uint32_t pieces, std::uint32_t picture) {
        Area* found = nullptr;
        for (Area& a : areas_) if (a.base == s.base && a.stride == s.stride) { found = &a; break; }
        if (found != nullptr && found->pieces.size() >= pieces) { found->seen = picture; return found; }
        const std::uint32_t room = std::min<std::uint32_t>(4096, pieces + pieces / 4 + 8);
        const std::size_t bytes = (std::size_t{room} * kPiece * s.stride + 255) & ~std::size_t{255};
        if (taken_ + bytes > size_) { closed_ = picture == 0 ? 1 : picture; return nullptr; }
        if (found == nullptr) { areas_.reserve(256); areas_.push_back({}); found = &areas_.back(); found->base = s.base; found->stride = s.stride; }
        found->at = taken_; taken_ += bytes;                                          // an array that grew moves; its old place is lost until everything starts again
        found->pieces.assign(room, {}); found->seen = picture; found->trouble = 0;
        return found;
    }
    /** One piece: still the same, or written now if the chip is done with it. */
    bool Look(Area& a, const Stream& s, std::uint32_t p, std::uint32_t picture) {
        Piece& piece = a.pieces[p]; const std::size_t size = std::size_t{kPiece} * a.stride; const std::byte* const from = s.data + p * size;
        if (piece.good) {
            if (Whole(from, size) == piece.whole) return true;
            piece.good = false;
        }
        if (piece.ever && picture - piece.drawn <= kRest) return false;
        std::byte copy[kPiece * 64];
        std::memcpy(copy, from, size);                                                // what is noted is what was written, even if the loader is at work right now
        piece.whole = Whole(copy, size);
        std::memcpy(pool_ + a.at + p * size, copy, size);
        written += size; piece.good = true; piece.ever = true; piece.drawn = picture - kRest - 1;
        return true;
    }
    /** An array that changes all the time is not a street: it goes the old way for a while without being looked at. */
    static void Trouble(Area& a, std::uint32_t picture) {
        if (picture - a.since > 120) { a.since = picture; a.trouble = 0; }
        if (++a.trouble > 60) { a.off = picture + 300; a.trouble = 0; }
    }

    std::byte* pool_ = nullptr;
    std::size_t size_ = 0, taken_ = 0;
    std::uint32_t closed_ = 0;
    std::vector<Area> areas_;
    std::vector<std::uint16_t> list_;
    unsigned char mark_[4097] = {};
};
}  // namespace rio_static
