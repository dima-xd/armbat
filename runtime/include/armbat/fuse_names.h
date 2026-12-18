#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace armbat {
namespace fuse_names {

// Emulated storage on Android is backed by a FUSE daemon that rejects file
// names with FAT-forbidden characters (notably ':'), even though the private
// data these paths represent would allow them on a real device. Encode only
// components that need it, using a leading '~' escape marker, and decode in
// getdents so guests see the names they created. A literal component starting
// with '~' is escaped too, which keeps the mapping unambiguous.
inline bool IsInvalidFuseByte(unsigned char c) {
    if (c < 0x20 || c == 0x7f) {
        return true;
    }
    switch (c) {
    case '\\':
    case '/':
    case ':':
    case '*':
    case '?':
    case '"':
    case '<':
    case '>':
    case '|':
        return true;
    default:
        return false;
    }
}

inline bool NeedsEncoding(std::string_view name) {
    if (name.empty() || name == "." || name == "..") {
        return false;
    }
    if (name.front() == '~') {
        return true;
    }
    if (name.back() == '.' || name.back() == ' ') {
        return true;
    }
    for (const unsigned char c : name) {
        if (IsInvalidFuseByte(c)) {
            return true;
        }
    }
    return false;
}

inline std::string EncodeName(std::string_view name) {
    if (!NeedsEncoding(name)) {
        return std::string(name);
    }
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(name.size() + 8);
    out.push_back('~');
    for (const unsigned char c : name) {
        if (c == '~' || IsInvalidFuseByte(c)) {
            out.push_back('~');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0f]);
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

inline int HexValue(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    return -1;
}

inline std::string DecodeName(std::string_view name) {
    if (name.empty() || name.front() != '~') {
        return std::string(name);
    }
    std::string out;
    out.reserve(name.size());
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (name[i] != '~') {
            out.push_back(name[i]);
            continue;
        }
        if (i + 2 >= name.size()) {
            return std::string(name);
        }
        const int high = HexValue(name[i + 1]);
        const int low = HexValue(name[i + 2]);
        if (high < 0 || low < 0) {
            return std::string(name);
        }
        out.push_back(static_cast<char>((high << 4) | low));
        i += 2;
    }
    return out;
}

inline std::string EncodePath(std::string_view path) {
    if (path.empty()) {
        return std::string(path);
    }
    std::string out;
    out.reserve(path.size() + 8);
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t slash = path.find('/', start);
        const std::size_t end = slash == std::string_view::npos ? path.size() : slash;
        if (end > start) {
            out += EncodeName(path.substr(start, end - start));
        }
        if (slash == std::string_view::npos) {
            break;
        }
        out.push_back('/');
        start = slash + 1;
    }
    return out;
}

}  // namespace fuse_names
}  // namespace armbat
