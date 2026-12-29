// The game's own Options menu shows our settings (29 Dec). Its Flash page asks for its texts through NativeGetString with the sheet "RIO"; the game's hook (tools/gate) hands the question on with
// glPixelStorei(0x52490040, buffer), 256 bytes, question in, answer out. What there is comes from the app as one text (ModMenu.options): "P<tab>name" starts a section, "R<tab>name<tab>now<tab>a|b|c" is a row.
//   P = how many sections   P:s = name   N:s = rows   T:s:r = name of a row   V:s:r = what it says now   S:s:r:1 or S:s:r:-1 = one further or back, answers the new text and tells the app
#pragma once
#include <cctype>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>
#include <vector>
namespace rio_options {
struct Row { std::string name; std::vector<std::string> list; int now = 0; };
struct Part { std::string name; std::vector<Row> rows; };
inline std::mutex lock; inline std::vector<Part> parts; inline std::deque<int> chosen;
inline std::vector<std::string> Cut(const std::string& s, char by) {
    std::vector<std::string> o(1);
    for (char c : s) if (c == by) o.emplace_back(); else o.back() += c;
    return o;
}
inline void Set(const std::string& table) {
    std::vector<Part> fresh;
    for (const std::string& line : Cut(table, '\n')) {
        const std::vector<std::string> w = Cut(line, '\t');
        if (w[0] == "P" && w.size() > 1) fresh.push_back({w[1], {}});
        if (w[0] == "R" && w.size() > 3 && !fresh.empty()) { Row r{w[1], Cut(w[3], '|'), std::atoi(w[2].c_str())}; if (r.now < 0 || r.now >= static_cast<int>(r.list.size())) r.now = 0; fresh.back().rows.push_back(std::move(r)); }
    }
    std::lock_guard<std::mutex> hold(lock); parts = std::move(fresh);
}
inline std::string Ask(const std::string& question) {
    std::lock_guard<std::mutex> hold(lock); const std::vector<std::string> w = Cut(question, ':');
    const char what = w[0].empty() ? ' ' : static_cast<char>(std::toupper(static_cast<unsigned char>(w[0][0]))); const auto num = [&](std::size_t i) { return i < w.size() && !w[i].empty() ? std::atoi(w[i].c_str()) : -1; };
    if (what == 'P' && w.size() == 1) return std::to_string(parts.size());
    const int s = num(1), r = num(2); if (s < 0 || s >= static_cast<int>(parts.size())) return "";
    if (what == 'P') return parts[s].name;
    if (what == 'N') return std::to_string(parts[s].rows.size());
    if (r < 0 || r >= static_cast<int>(parts[s].rows.size())) return "";
    Row& row = parts[s].rows[r];
    if (what == 'T') return row.name;
    if (what == 'S') { const int n = static_cast<int>(row.list.size()), by = num(3) < 0 ? n - 1 : 1; row.now = (row.now + by) % n; if (chosen.size() < 64) chosen.push_back(s << 16 | r << 8 | row.now); }
    return row.list[row.now];
}
/** What was chosen, oldest first: section, row, which (8 bits each), -1 = nothing. */
inline int Take() { std::lock_guard<std::mutex> hold(lock); if (chosen.empty()) return -1; const int v = chosen.front(); chosen.pop_front(); return v; }
}  // namespace rio_options
