#pragma once
// Gangstar Rio: the cars' pictures at four times the size (tools/car_pictures.py, tools/car_sheets.py). All cars share a few big sheets. When the game loads one of them it is known by its
// contents; from then on whoever binds the game's texture gets ours, as soon as it is in the graphics memory: read by a thread, handed over about a megabyte a picture. What the game
// loads into its own texture still goes there. files/rio_cars.bin; files/rio_carpics = 0 turns it off.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace rio_sheets {
inline std::uint64_t Key(const void* data, std::size_t size) {       // 256 samples of 8 bytes: enough to tell the sheets apart, quick enough for every picture that is loaded
    std::uint64_t h = 0xcbf29ce484222325ull;
    const auto* p = static_cast<const unsigned char*>(data);
    const std::size_t step = size / 256 & ~std::size_t{7};
    for (std::size_t i = 0; i < 256; ++i) { std::uint64_t v; std::memcpy(&v, p + i * step, 8); h = (h ^ v) * 0x100000001b3ull; h ^= h >> 31; }
    return h;
}
struct Entry { std::uint64_t key; std::uint32_t bytes, side, levels, block, at, size; };    // bytes = of the game's picture; at, size = where ours lies in the file
static_assert(sizeof(Entry) == 32);
inline std::uint32_t Blocks(std::uint32_t side, std::uint32_t block) { return (side + block - 1) / block; }

class Sheets {
public:
    std::vector<Entry> list;
    bool Read(const std::string& path) {
        path_ = path;
        std::FILE* const f = std::fopen(path.c_str(), "rb");
        if (f == nullptr) return false;
        char head[8]; std::uint32_t n = 0;
        if (std::fread(head, 1, 8, f) == 8 && std::memcmp(head, "RIOC", 4) == 0) std::memcpy(&n, head + 4, 4);
        if (n > 0 && n <= 32) { list.resize(n); if (std::fread(list.data(), sizeof(Entry), n, f) != n) list.clear(); }
        std::fseek(f, 0, SEEK_END);
        const long end = std::ftell(f);
        std::fclose(f);
        for (const Entry& e : list) {
            std::uint64_t need = 0;
            for (std::uint32_t l = 0; l < e.levels; ++l) { const std::uint64_t b = Blocks(std::max(e.side >> l, 1u), e.block); need += b * b * 16; }
            if ((e.block != 4 && e.block != 5 && e.block != 6 && e.block != 8) || e.side > 8192 || e.levels == 0 || e.levels > 14 || need != e.size || static_cast<std::uint64_t>(e.at) + e.size > static_cast<std::uint64_t>(end)) { list.clear(); break; }
        }
        return !list.empty();
    }
    int Find(const void* data, std::size_t size) const {
        bool maybe = false;
        for (const Entry& e : list) maybe |= e.bytes == size;
        if (!maybe) return -1;
        const std::uint64_t key = Key(data, size);
        for (std::size_t i = 0; i < list.size(); ++i) if (list[i].bytes == size && list[i].key == key) return static_cast<int>(i);
        return -1;
    }
    // The next piece to hand over, or false. done(entry) once all of it is there.
    struct Piece { int entry; std::uint32_t level, y, rows, width; const char* data; std::uint32_t size; bool last; };
    void Ask(int entry) { for (int e : asked_) if (e == entry) return; asked_.push_back(entry); }
    bool Next(Piece& out) {
        if (at_ >= asked_.size()) return false;
        const int i = asked_[at_];
        const Entry& e = list[static_cast<std::size_t>(i)];
        if (load_ == nullptr) {
            load_ = std::make_shared<Load>();
            std::thread([load = load_, path = path_, e] {
                load->data.resize(e.size);
                std::FILE* const f = std::fopen(path.c_str(), "rb");
                const bool good = f != nullptr && std::fseek(f, static_cast<long>(e.at), SEEK_SET) == 0 && std::fread(load->data.data(), 1, e.size, f) == e.size;
                if (f != nullptr) std::fclose(f);
                load->state = good ? 1 : 2;
            }).detach();
            level_ = row_ = from_ = 0;
        }
        const int state = load_->state;
        if (state == 0) return false;
        if (state == 2) { ++at_; load_.reset(); return false; }
        const std::uint32_t side = std::max(e.side >> level_, 1u), across = Blocks(side, e.block), rows = std::min(std::max(1u, (1u << 20) / (across * 16)), across - row_);
        out = {i, level_, row_ * e.block, std::min(rows * e.block, side - row_ * e.block), side, load_->data.data() + from_, across * rows * 16, false};
        from_ += out.size; row_ += rows;
        if (row_ == across) { row_ = 0; if (++level_ == e.levels) out.last = true; }
        held_ = load_;
        if (out.last) { ++at_; load_.reset(); }
        return true;
    }
    void Forget() { asked_.clear(); at_ = 0; load_.reset(); held_.reset(); }        // the graphics memory is gone (new context)

private:
    struct Load { std::vector<char> data; std::atomic<int> state{0}; };
    std::string path_;
    std::vector<int> asked_;
    std::size_t at_ = 0;
    std::shared_ptr<Load> load_, held_;
    std::uint32_t level_ = 0, row_ = 0, from_ = 0;
};
}  // namespace rio_sheets
