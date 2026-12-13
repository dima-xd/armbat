#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace armbat {

// Names an offset inside a loaded image, e.g.
// "DBStorage::syncAndSuspendStorage+0x0", so a fault report reads like the
// symbol a person would look up by hand.
//
// The image is read from its host path and parsed once; the symbols stay in
// memory for the rest of the session. An empty string means the file is not an
// ELF32 image, has no symbol table, or the offset lies outside every symbol --
// the caller then prints the bare `module+0xoffset` it had before.
std::string SymbolizeModuleOffset(const std::string& host_path, std::uint32_t offset);

// One function of a loaded image, for a caller that wants the whole list rather
// than a single name: function tracing arms a trap at every entry point of a
// module, and that list is the map of the module.
struct SymbolEntry {
    std::uint32_t offset = 0;
    std::uint32_t size = 0;
    // Thumb code carries bit 0 in st_value; the trap has to be the right width.
    bool thumb = false;
    std::string name;
};

std::vector<SymbolEntry> ModuleSymbols(const std::string& host_path, std::size_t limit);

// Drops the parsed images; a new session may load different builds of the same
// soname, and the old symbol table would name the wrong functions.
void ForgetSymbols();

}  // namespace armbat
