#include "armbat/debug_server.h"

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <dynarmic/interface/A32/disassembler.h>

#include "armbat/a32_machine.h"
#include "armbat/debug_core.h"
#include "armbat/guest_arena.h"
#include "armbat/guest_kernel.h"
#include "armbat/guest_modules.h"
#include "armbat/guest_pthread.h"
#include "armbat/symbolizer.h"
#include "armbat/log.h"

namespace armbat {
namespace {

constexpr std::size_t kMaxRead = 4096;
constexpr std::size_t kMaxWords = 1024;
constexpr std::size_t kMaxString = 1024;
constexpr std::size_t kMaxDisasm = 256;
constexpr std::size_t kMaxLine = 1024;
constexpr std::size_t kMaxFind = 512;
constexpr std::uint32_t kMaxFuncs = 4096;
constexpr std::uint32_t kDefaultTraceFuncs = 2048;
constexpr std::uint32_t kMaxTraceFuncs = 8192;

GuestArena* g_arena = nullptr;
GuestKernel* g_kernel = nullptr;

// A memory scan keeps its own copy of the region, so "what changed since" is a
// comparison and not a second read of memory the guest may have moved on from.
std::vector<std::uint32_t> g_candidates;
std::vector<std::uint8_t> g_snapshot;
std::uint32_t g_snapshot_address = 0;
std::uint32_t g_snapshot_length = 0;

std::uint32_t PageSize() {
    static const std::uint32_t page = static_cast<std::uint32_t>(::sysconf(_SC_PAGESIZE));
    return page;
}

std::uint32_t ReadGuest(std::uint32_t address, void* out, std::uint32_t length) {
    GuestArena* arena = g_arena;
    if (arena == nullptr) {
        return 0;
    }
    auto* bytes = static_cast<std::uint8_t*>(out);
    std::uint32_t done = 0;
    const std::uint32_t page = PageSize();
    while (done < length) {
        const std::uint32_t at = address + done;
        if (at < address) {
            break;
        }
        const std::uint32_t room = page - (at % page);
        const std::uint32_t chunk = std::min<std::uint32_t>(room, length - done);
        if (!arena->IsMapped(at, chunk)) {
            break;
        }
        std::memcpy(bytes + done, arena->Ptr(at), chunk);
        done += chunk;
    }
    return done;
}

bool WriteGuest(std::uint32_t address, const std::uint8_t* bytes, std::uint32_t length) {
    GuestArena* arena = g_arena;
    if (arena == nullptr) {
        return false;
    }
    const std::uint32_t page = PageSize();
    const std::uint32_t start = address & ~(page - 1);
    const std::uint32_t end = (address + length + page - 1) & ~(page - 1);
    if (!arena->IsMapped(address, length)) {
        return false;
    }
    // Writing guest data is not the same as writing guest code: a writable page
    // stays writable, and this only makes a read-only one accept the store.
    arena->Protect(start, end - start, 0x3);
    std::memcpy(arena->Ptr(address), bytes, length);
    return true;
}

std::string Quote(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char escaped[8];
                    std::snprintf(escaped, sizeof(escaped), "\\u%04x",
                                  static_cast<unsigned>(static_cast<unsigned char>(c)));
                    out += escaped;
                } else {
                    out += c;
                }
        }
    }
    out += '"';
    return out;
}

std::string Quote(const char* text) {
    if (text == nullptr) {
        return "null";
    }
    return Quote(std::string(text));
}

std::string Hex(std::uint32_t value) {
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "0x%08x", value);
    return buffer;
}

std::string At(std::uint32_t address) { return Quote(DescribeGuestAddress(address)); }

std::string Error(const std::string& message) {
    return "{\"ok\":false,\"error\":" + Quote(message) + "}";
}

std::vector<std::string> Split(const std::string& line) {
    std::vector<std::string> parts;
    std::size_t index = 0;
    while (index < line.size()) {
        while (index < line.size() && (line[index] == ' ' || line[index] == '\t')) {
            ++index;
        }
        std::size_t start = index;
        while (index < line.size() && line[index] != ' ' && line[index] != '\t') {
            ++index;
        }
        if (index > start) {
            parts.push_back(line.substr(start, index - start));
        }
    }
    return parts;
}

bool ParseNumber(const std::string& text, std::uint32_t* value) {
    if (text.empty()) {
        return false;
    }
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(text.c_str(), &end, 0);
    if (end == nullptr || *end != '\0') {
        return false;
    }
    *value = static_cast<std::uint32_t>(parsed);
    return true;
}

// --- commands ---------------------------------------------------------------

std::string CommandThreads() {
    const std::vector<GuestThreadState> threads = LiveGuestThreads();
    std::string out = "{\"ok\":true,\"stopped\":" +
                      std::string(DebugStopRequested() ? "true" : "false") + ",\"threads\":[";
    for (std::size_t index = 0; index < threads.size(); ++index) {
        const GuestThreadState& thread = threads[index];
        if (index != 0) {
            out += ',';
        }
        out += "{\"tid\":" + std::to_string(thread.tid);
        out += ",\"pc\":\"" + Hex(thread.pc) + "\",\"at\":" + At(thread.pc);
        out += ",\"sp\":\"" + Hex(thread.sp) + "\",\"lr\":\"" + Hex(thread.lr) + "\"";
        out += ",\"cpsr\":\"" + Hex(thread.cpsr) + "\",\"thumb\":";
        out += (thread.cpsr & 0x20u) != 0 ? "true" : "false";
        out += ",\"tp\":\"" + Hex(thread.thread_pointer) + "\"";
        out += ",\"busy\":";
        out += thread.busy ? "true" : "false";
        out += ",\"blocked\":";
        out += thread.blocked ? "true" : "false";
        out += ",\"hle\":";
        out += thread.hle != nullptr ? Quote(thread.hle) : "null";
        out += ",\"hle_ms\":" + std::to_string(thread.hle_millis);
        out += ",\"syscall\":" + std::to_string(thread.syscall);
        out += ",\"calls\":" + std::to_string(thread.syscalls);
        out += ",\"ticks\":" + std::to_string(thread.ticks);
        out += '}';
    }
    out += "]}";
    return out;
}

std::string CommandRegs(std::int32_t tid) {
    A32Machine* machine = FindLiveGuestThread(static_cast<std::uint32_t>(tid));
    if (machine == nullptr) {
        return Error("no live guest thread with that tid");
    }
    std::string out = "{\"ok\":true,\"tid\":" + std::to_string(tid);
    out += ",\"cpsr\":\"" + Hex(machine->Cpsr()) + "\"";
    out += ",\"thumb\":";
    out += (machine->Cpsr() & 0x20u) != 0 ? "true" : "false";
    out += ",\"pc_at\":" + At(machine->Reg(15));
    out += ",\"hle\":";
    const char* hle = machine->HleCallName();
    out += hle != nullptr ? Quote(hle) : "null";
    out += ",\"r\":[";
    for (std::size_t index = 0; index < 16; ++index) {
        if (index != 0) {
            out += ',';
        }
        out += Quote(Hex(machine->Reg(index)));
    }
    out += "],\"r_dec\":[";
    for (std::size_t index = 0; index < 16; ++index) {
        if (index != 0) {
            out += ',';
        }
        out += std::to_string(static_cast<std::uint32_t>(machine->Reg(index)));
    }
    out += "]}";
    return out;
}

std::string CommandSetReg(std::int32_t tid, std::uint32_t index, std::uint32_t value) {
    A32Machine* machine = FindLiveGuestThread(static_cast<std::uint32_t>(tid));
    if (machine == nullptr) {
        return Error("no live guest thread with that tid");
    }
    if (index >= 15) {
        return Error("only r0..r14 can be written; pc and cpsr have their own commands");
    }
    machine->SetReg(index, value);
    return "{\"ok\":true,\"tid\":" + std::to_string(tid) + ",\"r" + std::to_string(index) +
           "\":\"" + Hex(value) + "\"}";
}

std::string CommandMem(std::uint32_t address, std::uint32_t length) {
    if (length > kMaxRead) {
        return Error("read is limited to " + std::to_string(kMaxRead) + " bytes");
    }
    std::vector<std::uint8_t> bytes(length);
    const std::uint32_t read = ReadGuest(address, bytes.data(), length);
    std::string hex;
    for (std::uint32_t index = 0; index < read; ++index) {
        char pair[3];
        std::snprintf(pair, sizeof(pair), "%02x", bytes[index]);
        hex += pair;
    }
    return "{\"ok\":true,\"addr\":\"" + Hex(address) + "\",\"at\":" + At(address) +
           ",\"requested\":" + std::to_string(length) + ",\"read\":" + std::to_string(read) +
           ",\"hex\":\"" + hex + "\"}";
}

std::string CommandWriteMem(std::uint32_t address, const std::string& hex) {
    if (hex.size() % 2 != 0 || hex.empty()) {
        return Error("expected an even number of hex digits");
    }
    std::vector<std::uint8_t> bytes;
    for (std::size_t index = 0; index < hex.size(); index += 2) {
        const std::string pair = hex.substr(index, 2);
        char* end = nullptr;
        const long value = std::strtol(pair.c_str(), &end, 16);
        if (end == nullptr || *end != '\0') {
            return Error("bad hex digit");
        }
        bytes.push_back(static_cast<std::uint8_t>(value));
    }
    if (!WriteGuest(address, bytes.data(), static_cast<std::uint32_t>(bytes.size()))) {
        return Error("that range is not mapped");
    }
    return "{\"ok\":true,\"addr\":\"" + Hex(address) + "\",\"written\":" +
           std::to_string(bytes.size()) + "}";
}

std::string CommandWords(std::uint32_t address, std::uint32_t count) {
    if (count > kMaxWords) {
        return Error("word count is limited to " + std::to_string(kMaxWords));
    }
    std::string out = "{\"ok\":true,\"addr\":\"" + Hex(address) + "\",\"at\":" + At(address) +
                      ",\"words\":[";
    for (std::uint32_t index = 0; index < count; ++index) {
        const std::uint32_t at = address + index * 4u;
        std::uint32_t value = 0;
        if (ReadGuest(at, &value, sizeof(value)) != sizeof(value)) {
            break;
        }
        if (index != 0) {
            out += ',';
        }
        out += "{\"at\":\"" + Hex(at) + "\",\"described\":" + At(at) + ",\"value\":\"" +
               Hex(value) + "\",\"dec\":" + std::to_string(value) + "}";
    }
    out += "]}";
    return out;
}

std::string CommandStr(std::uint32_t address, std::uint32_t limit) {
    limit = std::min<std::uint32_t>(limit, static_cast<std::uint32_t>(kMaxString));
    std::string text;
    for (std::uint32_t index = 0; index < limit; ++index) {
        char c = 0;
        if (ReadGuest(address + index, &c, 1) != 1 || c == 0) {
            break;
        }
        text += c;
    }
    return "{\"ok\":true,\"addr\":\"" + Hex(address) + "\",\"text\":" + Quote(text) + "}";
}

// The kernel's path ring is the only record of what the guest asked the file
// system for. A loader retrying one file, or a guest path that resolved to
// nothing, shows up here as the same line many times and nowhere else.
std::string CommandPaths() {
    if (g_kernel == nullptr) {
        return Error("no guest kernel yet");
    }
    const std::string text = g_kernel->RecentPaths();
    std::string out = "{\"ok\":true,\"paths\":[";
    std::size_t start = 0;
    bool first = true;
    while (start < text.size()) {
        std::size_t stop = text.find('\n', start);
        if (stop == std::string::npos) {
            stop = text.size();
        }
        std::string line = text.substr(start, stop - start);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
            line.pop_back();
        }
        if (!line.empty()) {
            if (!first) {
                out += ',';
            }
            out += Quote(line);
            first = false;
        }
        start = stop + 1;
    }
    out += "]}";
    return out;
}

std::string CommandModules() {
    const std::vector<GuestModule> modules = GuestModules();
    std::string out = "{\"ok\":true,\"count\":" + std::to_string(modules.size()) + ",\"modules\":[";
    for (std::size_t index = 0; index < modules.size(); ++index) {
        const GuestModule& module = modules[index];
        if (index != 0) {
            out += ',';
        }
        out += "{\"path\":" + Quote(module.path) + ",\"base\":\"" + Hex(module.base) +
               "\",\"end\":\"" + Hex(module.end) + "\",\"size\":" +
               std::to_string(module.end - module.base) + "}";
    }
    out += "]}";
    return out;
}

// Resolving a module by a piece of its name is what makes the channel usable:
// the base moves on every run, and nothing should have to be copied out of a log.
bool FindModule(const std::string& spec, GuestModule* out) {
    const std::vector<GuestModule> modules = GuestModules();
    for (const GuestModule& module : modules) {
        const std::size_t slash = module.path.find_last_of('/');
        const std::string name =
            slash == std::string::npos ? module.path : module.path.substr(slash + 1);
        if (name == spec || module.path == spec) {
            *out = module;
            return true;
        }
    }
    for (const GuestModule& module : modules) {
        if (module.path.find(spec) != std::string::npos) {
            *out = module;
            return true;
        }
    }
    return false;
}

std::string CommandFuncs(const std::string& spec, std::uint32_t limit) {
    GuestModule module;
    if (!FindModule(spec, &module)) {
        return Error("no guest module matches " + spec);
    }
    if (limit == 0) {
        limit = kMaxFuncs;
    }
    const std::vector<SymbolEntry> symbols = ModuleSymbols(module.path, limit);
    std::string out = "{\"ok\":true,\"module\":" + Quote(module.path) + ",\"base\":\"" +
                      Hex(module.base) + "\",\"count\":" + std::to_string(symbols.size()) +
                      ",\"funcs\":[";
    for (std::size_t index = 0; index < symbols.size(); ++index) {
        const SymbolEntry& symbol = symbols[index];
        const std::uint32_t entry = module.base + symbol.offset;
        if (index != 0) {
            out += ',';
        }
        out += "{\"name\":" + Quote(symbol.name) + ",\"address\":\"" + Hex(entry) +
               "\",\"at\":" + Quote(DescribeGuestAddress(entry)) + ",\"offset\":\"" +
               Hex(symbol.offset) + "\",\"size\":" + std::to_string(symbol.size) +
               ",\"thumb\":" + (symbol.thumb ? "true" : "false") + "}";
    }
    out += "]}";
    return out;
}

// Arms a tracepoint at every entry point of a module. This is the cheap half of
// a function tracer: the traps cost one SVC per call, the record carries the
// register file and the caller chain, and nothing has to be single-stepped.
std::string CommandTraceFunc(const std::string& spec, std::uint32_t limit) {
    GuestModule module;
    if (!FindModule(spec, &module)) {
        return Error("no guest module matches " + spec);
    }
    if (limit == 0) {
        limit = kDefaultTraceFuncs;
    }
    if (limit > kMaxTraceFuncs) {
        return Error("function tracing is limited to " + std::to_string(kMaxTraceFuncs) +
                     " entry points");
    }
    const std::vector<SymbolEntry> symbols = ModuleSymbols(module.path, limit);
    std::size_t armed = 0;
    std::size_t skipped = 0;
    std::string first_error;
    for (const SymbolEntry& symbol : symbols) {
        const std::uint32_t entry = module.base + symbol.offset;
        if (symbol.offset == 0 || entry < module.base || entry >= module.end) {
            ++skipped;
            continue;
        }
        std::string error;
        if (DebugAddBreakpoint(entry, symbol.thumb, true, &error)) {
            ++armed;
        } else {
            ++skipped;
            if (first_error.empty()) {
                first_error = symbol.name + ": " + error;
            }
        }
    }
    std::string out = "{\"ok\":true,\"module\":" + Quote(module.path) + ",\"armed\":" +
                      std::to_string(armed) + ",\"skipped\":" + std::to_string(skipped);
    if (!first_error.empty()) {
        out += ",\"first_error\":" + Quote(first_error);
    }
    out += "}";
    return out;
}

std::string CommandDisasm(std::uint32_t address, std::uint32_t count, bool thumb) {
    if (count > kMaxDisasm) {
        return Error("disassembly is limited to " + std::to_string(kMaxDisasm) + " instructions");
    }
    std::string out = "{\"ok\":true,\"mode\":";
    out += thumb ? "\"thumb\"" : "\"arm\"";
    out += ",\"insns\":[";
    std::uint32_t at = address;
    for (std::uint32_t index = 0; index < count; ++index) {
        std::string text;
        std::uint32_t size = 0;
        if (thumb) {
            std::uint16_t half = 0;
            if (ReadGuest(at, &half, sizeof(half)) != sizeof(half)) {
                break;
            }
            size = 2;
            if ((half & 0xf800u) >= 0xe800u) {
                // A 32-bit Thumb encoding. Dynarmic exposes no decoder for it, and
                // reading it as two 16-bit instructions prints nonsense.
                std::uint32_t word = 0;
                if (ReadGuest(at, &word, sizeof(word)) == sizeof(word)) {
                    char buffer[32];
                    std::snprintf(buffer, sizeof(buffer), "thumb32 0x%08x", word);
                    text = buffer;
                    size = 4;
                }
            } else {
                text = Dynarmic::A32::DisassembleThumb16(half);
            }
        } else {
            std::uint32_t word = 0;
            if (ReadGuest(at, &word, sizeof(word)) != sizeof(word)) {
                break;
            }
            size = 4;
            text = Dynarmic::A32::DisassembleArm(word);
        }
        if (text.empty()) {
            break;
        }
        if (index != 0) {
            out += ',';
        }
        out += "{\"at\":\"" + Hex(at) + "\",\"described\":" + At(at) + ",\"size\":" +
               std::to_string(size) + ",\"text\":" + Quote(text) + "}";
        at += size;
    }
    out += "]}";
    return out;
}

std::string CommandStop(std::uint32_t timeout_ms) {
    const int parked = DebugRequestStop(static_cast<int>(std::min<std::uint32_t>(timeout_ms, 10000)));
    const std::vector<GuestThreadState> threads = LiveGuestThreads();
    std::string out = "{\"ok\":true,\"parked\":" + std::to_string(parked) + ",\"running\":[";
    bool first = true;
    for (const GuestThreadState& thread : threads) {
        if (!thread.busy || thread.hle == nullptr) {
            continue;
        }
        if (!first) {
            out += ',';
        }
        first = false;
        out += "{\"tid\":" + std::to_string(thread.tid) + ",\"hle\":" + Quote(thread.hle) +
               ",\"at\":" + At(thread.pc) + "}";
    }
    out += "]}";
    return out;
}

// The events an agent actually reads: what stopped, where, and with what state.
// One instruction, for the record of a hit. It is the same decoder the `disasm`
// command uses; the difference is that a record has to stay readable when the
// bytes were changed after the fact.
std::string InstructionAt(std::uint32_t address, bool thumb) {
    if (thumb) {
        std::uint16_t half = 0;
        if (ReadGuest(address, &half, sizeof(half)) != sizeof(half)) {
            return {};
        }
        if ((half & 0xf800u) >= 0xe800u) {
            std::uint32_t word = 0;
            if (ReadGuest(address, &word, sizeof(word)) != sizeof(word)) {
                return {};
            }
            char text[32];
            std::snprintf(text, sizeof(text), "thumb32 0x%08x", word);
            return text;
        }
        return Dynarmic::A32::DisassembleThumb16(half);
    }
    std::uint32_t word = 0;
    if (ReadGuest(address, &word, sizeof(word)) != sizeof(word)) {
        return {};
    }
    return Dynarmic::A32::DisassembleArm(word);
}

std::string CommandEvents(std::uint64_t since) {
    const std::vector<DebugEvent> events = DebugEventsSince(since);
    std::string out = "{\"ok\":true,\"seq\":" + std::to_string(DebugEventSeq()) + ",\"events\":[";
    for (std::size_t index = 0; index < events.size(); ++index) {
        const DebugEvent& event = events[index];
        if (index != 0) {
            out += ',';
        }
        out += "{\"seq\":" + std::to_string(event.seq);
        out += ",\"ms\":" + std::to_string(event.wall_ms);
        out += ",\"kind\":";
        switch (event.kind) {
            case DebugEventKind::kStop: out += "\"stop\""; break;
            case DebugEventKind::kBreakpoint: out += "\"breakpoint\""; break;
            case DebugEventKind::kTracepoint: out += "\"trace\""; break;
            case DebugEventKind::kWatch: out += "\"watch\""; break;
            default: out += "\"event\""; break;
        }
        out += ",\"tid\":" + std::to_string(event.tid);
        out += ",\"address\":\"" + Hex(event.address) + "\",\"at\":" + At(event.address);
        out += ",\"pc\":\"" + Hex(event.pc) + "\",\"pc_at\":" + At(event.pc);
        out += ",\"sp\":\"" + Hex(event.sp) + "\",\"lr\":\"" + Hex(event.lr) + "\"";
        out += ",\"cpsr\":\"" + Hex(event.cpsr) + "\"";
        out += ",\"thumb\":";
        out += event.thumb ? "true" : "false";
        out += ",\"r0\":\"" + Hex(event.r0) + "\",\"r1\":\"" + Hex(event.r1) + "\"";
        out += ",\"r2\":\"" + Hex(event.r2) + "\",\"r3\":\"" + Hex(event.r3) + "\"";
        out += ",\"r12\":\"" + Hex(event.r12) + "\"";
        out += ",\"regs\":[";
        for (std::size_t index = 0; index < 16; ++index) {
            if (index != 0) {
                out += ',';
            }
            out += "\"" + Hex(event.regs[index]) + "\"";
        }
        out += "]";
        const std::string instruction = InstructionAt(event.pc, event.thumb);
        if (!instruction.empty()) {
            out += ",\"insn\":" + Quote(instruction);
        }
        if (event.frame_count != 0) {
            out += ",\"callstack\":[";
            for (std::uint32_t index = 0; index < event.frame_count; ++index) {
                if (index != 0) {
                    out += ',';
                }
                out += At(event.frames[index]);
            }
            out += "]";
        }
        if (event.kind == DebugEventKind::kWatch) {
            out += ",\"write\":";
            out += event.write ? "true" : "false";
            out += ",\"size\":" + std::to_string(event.size);
            out += ",\"old\":\"" + Hex(static_cast<std::uint32_t>(event.old_value)) + "\"";
            out += ",\"new\":\"" + Hex(static_cast<std::uint32_t>(event.new_value)) + "\"";
        }
        if (event.approximate) {
            // A hardware watch reports from the fault, between blocks: the address
            // and the value are exact, the register file is wherever the thread was.
            out += ",\"approximate\":true";
        }
        out += '}';
    }
    out += "]}";
    return out;
}

std::string CommandStep(std::int32_t tid, std::uint32_t count) {
    if (count == 0) {
        count = 1;
    }
    if (!DebugStepThread(tid, count, false)) {
        return Error("that thread is not stopped; stop the world first");
    }
    return CommandRegs(tid);
}

std::string CommandTrace(std::int32_t tid, std::uint32_t count) {
    if (count == 0 || count > 4096) {
        return Error("trace count must be 1..4096");
    }
    DebugTraceTake();
    if (!DebugStepThread(tid, count, true)) {
        return Error("that thread is not stopped; stop the world first");
    }
    const std::vector<DebugTraceEntry> trace = DebugTraceTake();
    std::string out = "{\"ok\":true,\"tid\":" + std::to_string(tid) + ",\"trace\":[";
    for (std::size_t index = 0; index < trace.size(); ++index) {
        if (index != 0) {
            out += ',';
        }
        out += "{\"pc\":\"" + Hex(trace[index].pc) + "\",\"at\":" + At(trace[index].pc) +
               ",\"next\":\"" + Hex(trace[index].next) + "\",\"lr\":\"" +
               Hex(trace[index].lr) + "\"}";
    }
    out += "]}";
    return out;
}

std::string CommandBreakpointAdd(std::uint32_t address, bool thumb, bool trace,
                                 std::string* error) {
    if (!DebugAddBreakpoint(address, thumb, trace, error)) {
        return Error(error != nullptr ? *error : "could not set the breakpoint");
    }
    return "{\"ok\":true,\"address\":\"" + Hex(address) + "\",\"at\":" + At(address) +
           ",\"thumb\":" + (thumb ? "true" : "false") +
           ",\"trace\":" + (trace ? "true" : "false") + "}";
}

std::string CommandBreakpointList() {
    const std::vector<DebugPoint> points = DebugBreakpoints();
    std::string out = "{\"ok\":true,\"breakpoints\":[";
    for (std::size_t index = 0; index < points.size(); ++index) {
        if (index != 0) {
            out += ',';
        }
        out += "{\"address\":\"" + Hex(points[index].address) + "\",\"at\":" +
               At(points[index].address) + ",\"thumb\":" +
               (points[index].thumb ? "true" : "false") + ",\"trace\":" +
               (points[index].trace ? "true" : "false") + "}";
    }
    out += "]}";
    return out;
}

std::string CommandWatchAdd(std::uint32_t address, std::uint32_t size, bool read, bool write,
                            bool stop, bool hardware) {
    std::string error;
    // A hardware watch needs no slow-memory session: it protects the page and reads
    // the host fault instead of the JIT callbacks. A software one is only offered
    // when slow memory is on, because otherwise no callback ever runs.
    const bool added = hardware ? DebugAddHardwareWatch(address, size, read, write, stop, &error)
                                : DebugAddWatch(address, size, read, write, stop, &error);
    if (!added) {
        return Error(error);
    }
    return "{\"ok\":true,\"address\":\"" + Hex(address) + "\",\"size\":" + std::to_string(size) +
           ",\"read\":" + (read ? "true" : "false") + ",\"write\":" +
           (write ? "true" : "false") + ",\"stop\":" + (stop ? "true" : "false") +
           ",\"mode\":" + (hardware ? "\"hardware\"" : "\"software\"") + "}";
}

std::string CommandWatchList() {
    const std::vector<DebugWatch> watches = DebugWatches();
    std::string out = "{\"ok\":true,\"watchpoints\":[";
    for (std::size_t index = 0; index < watches.size(); ++index) {
        if (index != 0) {
            out += ',';
        }
        out += "{\"address\":\"" + Hex(watches[index].address) + "\",\"size\":" +
               std::to_string(watches[index].size) + ",\"read\":" +
               (watches[index].read ? "true" : "false") + ",\"write\":" +
               (watches[index].write ? "true" : "false") +
               ",\"stop\":" + (watches[index].stop ? "true" : "false") + ",\"mode\":" +
               (watches[index].hardware ? "\"hardware\"" : "\"software\"") + "}";
    }
    out += "]}";
    return out;
}

// A scan is the tool an agent uses when it does not know the address yet: take a
// copy, let the guest run, then ask what changed.
std::string CommandSnapshot(std::uint32_t address, std::uint32_t length) {
    if (length == 0 || length > (16u << 20)) {
        return Error("snapshot length must be 1..16 MiB");
    }
    std::vector<std::uint8_t> bytes(length);
    const std::uint32_t read = ReadGuest(address, bytes.data(), length);
    if (read == 0) {
        return Error("that range is not mapped");
    }
    bytes.resize(read);
    g_snapshot = std::move(bytes);
    g_snapshot_address = address;
    g_snapshot_length = read;
    g_candidates.clear();
    return "{\"ok\":true,\"address\":\"" + Hex(address) + "\",\"length\":" +
           std::to_string(read) + "}";
}

std::uint32_t LoadTyped(const std::uint8_t* at, std::uint32_t type) {
    switch (type) {
        case 1: return *at;
        case 2: {
            std::uint16_t value = 0;
            std::memcpy(&value, at, sizeof(value));
            return value;
        }
        case 4: {
            std::uint32_t value = 0;
            std::memcpy(&value, at, sizeof(value));
            return value;
        }
        default: return 0;
    }
}

std::string CommandFind(std::uint32_t address, std::uint32_t length, std::uint32_t type,
                        std::uint32_t value) {
    if (type != 1 && type != 2 && type != 4) {
        return Error("type must be 1, 2 or 4");
    }
    if (length == 0 || length > (16u << 20)) {
        return Error("scan length must be 1..16 MiB");
    }
    std::vector<std::uint8_t> bytes(length);
    const std::uint32_t read = ReadGuest(address, bytes.data(), length);
    if (read < type) {
        return Error("that range is not mapped");
    }
    g_candidates.clear();
    g_snapshot = std::move(bytes);
    g_snapshot.resize(read);
    g_snapshot_address = address;
    g_snapshot_length = read;
    for (std::uint32_t offset = 0; offset + type <= read; offset += type) {
        if (LoadTyped(g_snapshot.data() + offset, type) != value) {
            continue;
        }
        g_candidates.push_back(address + offset);
        if (g_candidates.size() >= kMaxFind) {
            break;
        }
    }
    return "{\"ok\":true,\"matches\":" + std::to_string(g_candidates.size()) +
           ",\"truncated\":" + (g_candidates.size() >= kMaxFind ? "true" : "false") + "}";
}

std::string CommandFilter(const std::string& mode, std::uint32_t type, std::uint32_t value) {
    if (g_snapshot.empty()) {
        return Error("run find or snapshot first");
    }
    if (mode == "changed" || mode == "unchanged") {
        const bool changed = mode == "changed";
        std::vector<std::uint32_t> kept;
        std::vector<std::uint8_t> current(g_snapshot_length);
        const std::uint32_t read = ReadGuest(g_snapshot_address, current.data(), g_snapshot_length);
        for (const std::uint32_t candidate : g_candidates) {
            const std::uint32_t offset = candidate - g_snapshot_address;
            if (offset + type > read) {
                continue;
            }
            const bool differs =
                std::memcmp(current.data() + offset, g_snapshot.data() + offset, type) != 0;
            if (differs == changed) {
                kept.push_back(candidate);
            }
        }
        g_candidates.swap(kept);
        if (read == g_snapshot_length) {
            g_snapshot = std::move(current);
        }
        return "{\"ok\":true,\"matches\":" + std::to_string(g_candidates.size());
    }
    if (mode == "eq") {
        std::vector<std::uint32_t> kept;
        for (const std::uint32_t candidate : g_candidates) {
            const std::uint32_t offset = candidate - g_snapshot_address;
            if (offset + type > g_snapshot_length) {
                continue;
            }
            if (LoadTyped(g_snapshot.data() + offset, type) == value) {
                kept.push_back(candidate);
            }
        }
        g_candidates.swap(kept);
        return "{\"ok\":true,\"matches\":" + std::to_string(g_candidates.size());
    }
    return Error("mode must be changed, unchanged or eq");
}

std::string CommandCandidates() {
    std::string out = "{\"ok\":true,\"candidates\":[";
    for (std::size_t index = 0; index < g_candidates.size(); ++index) {
        if (index != 0) {
            out += ',';
        }
        out += "{\"address\":\"" + Hex(g_candidates[index]) + "\",\"at\":" +
               At(g_candidates[index]) + "}";
    }
    out += "]}";
    return out;
}

std::string HandleLine(const std::string& line) {
    const std::vector<std::string> parts = Split(line);
    if (parts.empty()) {
        return Error("empty command");
    }
    const std::string& command = parts[0];
    std::uint32_t numbers[4] = {};
    const auto number_at = [&](std::size_t index, std::uint32_t* out) {
        return index < parts.size() && ParseNumber(parts[index], out);
    };

    if (command == "help") {
        return "{\"ok\":true,\"commands\":[\"threads\",\"regs <tid>\",\"regs.set <tid> <index> "
               "<value>\",\"step <tid> [count]\",\"trace <tid> <count>\",\"stop [ms]\",\"resume\","
               "\"mem <addr> <len>\",\"mem.write <addr> <hex>\",\"words <addr> <count>\","
               "\"str <addr> <max>\",\"modules\",\"paths\",\"disasm <addr> <count> [arm|thumb]\","
               "\"funcs <module> [limit]\",\"trace.func <module> [limit]\","
               "\"bp.add <addr> [thumb|arm] [trace]\",\"bp.del <addr>\",\"bp.list\","
               "\"watch.add <addr> <size> [r|w|rw] [log|stop] [hw|sw]\",\"watch.del <addr>\","
               "\"watch.list\","
               "\"snap <addr> <len>\",\"find <addr> <len> <type> <value>\","
               "\"filter changed|unchanged|eq [value]\",\"candidates\",\"events [seq]\"]}";
    }
    if (command == "threads") {
        return CommandThreads();
    }
    if (command == "modules") {
        return CommandModules();
    }
    if (command == "funcs" && parts.size() >= 2) {
        std::uint32_t limit = 0;
        number_at(2, &limit);
        return CommandFuncs(parts[1], limit);
    }
    if (command == "trace.func" && parts.size() >= 2) {
        std::uint32_t limit = 0;
        number_at(2, &limit);
        return CommandTraceFunc(parts[1], limit);
    }
    if (command == "paths") {
        return CommandPaths();
    }
    if (command == "regs" && number_at(1, &numbers[0])) {
        return CommandRegs(static_cast<std::int32_t>(numbers[0]));
    }
    if (command == "regs.set" && number_at(1, &numbers[0]) && number_at(2, &numbers[1]) &&
        number_at(3, &numbers[2])) {
        return CommandSetReg(static_cast<std::int32_t>(numbers[0]), numbers[1], numbers[2]);
    }
    if (command == "mem" && number_at(1, &numbers[0]) && number_at(2, &numbers[1])) {
        return CommandMem(numbers[0], numbers[1]);
    }
    if (command == "mem.write" && number_at(1, &numbers[0]) && parts.size() >= 3) {
        return CommandWriteMem(numbers[0], parts[2]);
    }
    if (command == "words" && number_at(1, &numbers[0])) {
        std::uint32_t count = 16;
        number_at(2, &count);
        return CommandWords(numbers[0], count);
    }
    if (command == "str" && number_at(1, &numbers[0])) {
        std::uint32_t limit = 256;
        number_at(2, &limit);
        return CommandStr(numbers[0], limit);
    }
    if (command == "disasm" && number_at(1, &numbers[0])) {
        std::uint32_t count = 16;
        number_at(2, &count);
        bool thumb = (numbers[0] & 1u) != 0;
        std::uint32_t address = numbers[0] & ~1u;
        if (parts.size() >= 4) {
            thumb = parts[3] == "thumb";
        }
        return CommandDisasm(address, count, thumb);
    }
    if (command == "stop") {
        std::uint32_t timeout = 200;
        number_at(1, &timeout);
        return CommandStop(timeout);
    }
    if (command == "resume") {
        DebugResumeAll();
        return "{\"ok\":true}";
    }
    if (command == "step" && number_at(1, &numbers[0])) {
        std::uint32_t count = 1;
        number_at(2, &count);
        return CommandStep(static_cast<std::int32_t>(numbers[0]), count);
    }
    if (command == "trace" && number_at(1, &numbers[0]) && number_at(2, &numbers[1])) {
        return CommandTrace(static_cast<std::int32_t>(numbers[0]), numbers[1]);
    }
    if (command == "events") {
        std::uint32_t since = 0;
        number_at(1, &since);
        return CommandEvents(since);
    }
    if (command == "bp.add" && number_at(1, &numbers[0])) {
        bool thumb = (numbers[0] & 1u) != 0;
        std::uint32_t address = numbers[0] & ~1u;
        bool trace = false;
        for (std::size_t index = 2; index < parts.size(); ++index) {
            if (parts[index] == "thumb") {
                thumb = true;
            } else if (parts[index] == "arm") {
                thumb = false;
            } else if (parts[index] == "trace") {
                trace = true;
            }
        }
        std::string error;
        return CommandBreakpointAdd(address, thumb, trace, &error);
    }
    if (command == "bp.del" && number_at(1, &numbers[0])) {
        if (!DebugRemoveBreakpoint(numbers[0] & ~1u)) {
            return Error("no breakpoint at that address");
        }
        return "{\"ok\":true}";
    }
    if (command == "bp.list") {
        return CommandBreakpointList();
    }
    if (command == "watch.add" && number_at(1, &numbers[0]) && number_at(2, &numbers[1])) {
        bool read = true;
        bool write = true;
        // Log by default: a watch that parks the world stops every thread, and
        // Android kills an app whose world stays parked past the input watchdog.
        bool stop = false;
        // A software watch needs the JIT callbacks, which only exist without
        // fastmem; everywhere else the hardware page watch is the only one that
        // can see anything, so that is the default.
        bool hardware = !DebugSlowMemory();
        for (std::size_t index = 3; index < parts.size(); ++index) {
            if (parts[index] == "w") {
                read = false;
            } else if (parts[index] == "r") {
                write = false;
            } else if (parts[index] == "rw") {
                read = true;
                write = true;
            } else if (parts[index] == "stop") {
                stop = true;
            } else if (parts[index] == "log") {
                stop = false;
            } else if (parts[index] == "hw") {
                hardware = true;
            } else if (parts[index] == "sw") {
                hardware = false;
            } else {
                return Error("watch.add takes [r|w|rw] [log|stop] [hw|sw]");
            }
        }
        return CommandWatchAdd(numbers[0], numbers[1], read, write, stop, hardware);
    }
    if (command == "watch.del" && number_at(1, &numbers[0])) {
        if (!DebugRemoveWatch(numbers[0])) {
            return Error("no watchpoint at that address");
        }
        return "{\"ok\":true}";
    }
    if (command == "watch.list") {
        return CommandWatchList();
    }
    if (command == "snap" && number_at(1, &numbers[0]) && number_at(2, &numbers[1])) {
        return CommandSnapshot(numbers[0], numbers[1]);
    }
    if (command == "find" && number_at(1, &numbers[0]) && number_at(2, &numbers[1]) &&
        number_at(3, &numbers[2]) && number_at(4, &numbers[3])) {
        return CommandFind(numbers[0], numbers[1], numbers[2], numbers[3]);
    }
    if (command == "filter" && parts.size() >= 2) {
        std::uint32_t type = 4;
        std::uint32_t value = 0;
        number_at(2, &type);
        number_at(3, &value);
        return CommandFilter(parts[1], type, value);
    }
    if (command == "candidates") {
        return CommandCandidates();
    }
    return Error("unknown command: " + command);
}

bool SendAll(int socket, const std::string& text) {
    std::size_t sent = 0;
    while (sent < text.size()) {
        const ssize_t written =
            ::send(socket, text.data() + sent, text.size() - sent, MSG_NOSIGNAL);
        if (written <= 0) {
            return false;
        }
        sent += static_cast<std::size_t>(written);
    }
    return true;
}

void Serve(int client) {
    std::string pending;
    char buffer[1024];
    for (;;) {
        const ssize_t got = ::recv(client, buffer, sizeof(buffer), 0);
        if (got <= 0) {
            return;
        }
        pending.append(buffer, static_cast<std::size_t>(got));
        std::size_t newline = 0;
        while ((newline = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, newline);
            pending.erase(0, newline + 1);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
                line.pop_back();
            }
            if (line.empty()) {
                continue;
            }
            std::string reply;
            if (line.size() > kMaxLine) {
                reply = Error("command too long");
            } else {
                reply = HandleLine(line);
            }
            reply += '\n';
            if (!SendAll(client, reply)) {
                return;
            }
        }
        if (pending.size() > kMaxLine) {
            pending.clear();
        }
    }
}

}  // namespace

void StartDebugServerIfEnabled(GuestArena* arena, GuestKernel* kernel) {
    g_arena = arena;
    g_kernel = kernel;
    DebugAttachArena(arena);
    static std::atomic<bool> started{false};
    if (started.load(std::memory_order_acquire)) {
        return;
    }
    char value[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.armbat.port", value) <= 0) {
        return;
    }
    const int port = std::atoi(value);
    if (port <= 0 || port > 65535) {
        ARMBAT_LOG_WARN("Armbat", "debug: ignoring a bad port %s", value);
        return;
    }
    started.store(true, std::memory_order_release);
    std::thread([port] {
        const int server = ::socket(AF_INET, SOCK_STREAM, 0);
        if (server < 0) {
            ARMBAT_LOG_WARN("Armbat", "debug: socket failed");
            return;
        }
        int reuse = 1;
        ::setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<std::uint16_t>(port));
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
            ::listen(server, 4) != 0) {
            ARMBAT_LOG_WARN("Armbat", "debug: cannot listen on 127.0.0.1:%d", port);
            ::close(server);
            return;
        }
        ARMBAT_LOG_INFO("Armbat", "debug: listening on 127.0.0.1:%d", port);
        for (;;) {
            const int client = ::accept(server, nullptr, nullptr);
            if (client < 0) {
                continue;
            }
            Serve(client);
            ::close(client);
        }
    }).detach();
}

}  // namespace armbat
