#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include <android/log.h>

#include "armbat/a32_machine.h"
#include "armbat/guest_stdio.h"
#include "armbat/hle.h"
#include "armbat/log.h"

namespace armbat {
namespace {

double DoubleOf(HleCall& call, std::size_t index) {
    const std::uint64_t bits = static_cast<std::uint64_t>(call.Arg(index)) |
                               (static_cast<std::uint64_t>(call.Arg(index + 1)) << 32);
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// Minimal printf for __android_log_print: the guest passes 32-bit words, and a
// wrong width between the worlds would garble every log line.
//
// The same walk serves a va_list, which on ARM is a pointer to a block of
// consecutive 32-bit words: the guest's own va_start spilled the registers and
// the stack there. The only difference is that the block places a double on an
// eight-byte boundary.
class GuestArgs {
public:
    GuestArgs(HleCall& call, std::size_t first, bool block)
        : call_(call), block_(block), index_(first), offset_(first) {}

    std::uint32_t Word() {
        if (!block_) {
            return call_.Arg(index_++);
        }
        std::uint32_t value = 0;
        if (!call_.CopyIn(offset_, &value, sizeof(value))) {
            offset_ += sizeof(value);
            return 0;
        }
        offset_ += sizeof(value);
        return value;
    }

    double Double() {
        if (!block_) {
            const double value = DoubleOf(call_, index_);
            index_ += 2;
            return value;
        }
        if ((offset_ % 8) != 0) {
            offset_ += 4;
        }
        std::uint64_t bits = 0;
        if (!call_.CopyIn(offset_, &bits, sizeof(bits))) {
            offset_ += sizeof(bits);
            return 0.0;
        }
        offset_ += sizeof(bits);
        double value = 0.0;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

private:
    HleCall& call_;
    bool block_;
    std::size_t index_;
    std::uint32_t offset_;
};

std::string FormatArgs(HleCall& call, const std::string& format, GuestArgs args) {
    std::string out;
    for (std::size_t i = 0; i < format.size(); ++i) {
        if (format[i] != '%' || i + 1 >= format.size()) {
            out += format[i];
            continue;
        }
        ++i;
        if (format[i] == '%') {
            out += '%';
            continue;
        }
        if (format[i] == 's') {
            std::string text;
            call.ReadCString(args.Word(), text, 4096);
            out += text;
            continue;
        }
        if (format[i] == 'l' && i + 1 < format.size() && format[i + 1] == 'l') {
            i += 1;
        }
        if (format[i] == 'l' || format[i] == 'z') {
            ++i;
        }
        if (i >= format.size()) {
            break;
        }
        char buffer[64];
        switch (format[i]) {
        case 'd':
        case 'i':
            std::snprintf(buffer, sizeof(buffer), "%d", static_cast<std::int32_t>(args.Word()));
            out += buffer;
            break;
        case 'u':
            std::snprintf(buffer, sizeof(buffer), "%u", args.Word());
            out += buffer;
            break;
        case 'x':
            std::snprintf(buffer, sizeof(buffer), "%x", args.Word());
            out += buffer;
            break;
        case 'p':
            std::snprintf(buffer, sizeof(buffer), "0x%x", args.Word());
            out += buffer;
            break;
        case 'f':
            std::snprintf(buffer, sizeof(buffer), "%f", args.Double());
            out += buffer;
            break;
        case 'c':
            out += static_cast<char>(args.Word());
            break;
        default:
            out += format[i];
            break;
        }
    }
    return out;
}

std::string FormatGuest(HleCall& call, const std::string& format, std::size_t first_arg) {
    return FormatArgs(call, format, GuestArgs(call, first_arg, false));
}

// Arguments of a va_list that the guest built, read from its own block.
std::string FormatVaList(HleCall& call, const std::string& format, std::uint32_t list) {
    return FormatArgs(call, format, GuestArgs(call, list, true));
}

// A guest pointer that is not mapped is a bug in the guest. Ignoring it makes the
// symptom appear far away from the cause, so name the import and the arguments.
// The first few are logged loudly; a loop would otherwise flood logd.
void ReportGuestMemoryFault(const char* function, std::uint32_t first, std::uint32_t second,
                            std::uint32_t length) {
    static std::atomic<unsigned> reported{0};
    const unsigned count = reported.fetch_add(1, std::memory_order_relaxed);
    if (count >= 64) {
        return;
    }
    ARMBAT_LOG_ERROR("Armbat",
                     "guest memory fault in %s(0x%08x, 0x%08x, 0x%08x)%s", function, first,
                     second, length,
                     count + 1 == 64 ? " (further faults suppressed)" : "");
}

}  // namespace

void RegisterExtraFunctions(HleRegistry& registry) {
    // ---- logging ----------------------------------------------------------
    registry.Add("__android_log_print", [](HleCall& call) {
        std::string tag, format;
        call.ReadCString(call.Arg(1), tag, 256);
        call.ReadCString(call.Arg(2), format, 4096);
        const std::string text = FormatGuest(call, format, 3);
        LogWriteAndroid(static_cast<int>(call.Arg(0)), tag.empty() ? "guest" : tag.c_str(), "%s",
                        text.c_str());
        call.Return(static_cast<std::uint32_t>(text.size()));
    });
    registry.Add("__android_log_write", [](HleCall& call) {
        std::string tag, text;
        call.ReadCString(call.Arg(1), tag, 256);
        call.ReadCString(call.Arg(2), text, 8192);
        LogWriteAndroid(static_cast<int>(call.Arg(0)), tag.empty() ? "guest" : tag.c_str(), "%s",
                        text.c_str());
        call.Return(static_cast<std::uint32_t>(text.size()));
    });
    // A library that logs through a va_list hands over its own argument block,
    // not the values in the ABI registers: reading it is the only way the line
    // reaches the journal, and a message a guest writes just before it stops is
    // often the only account of why.
    const auto log_vprint = [&registry](const char* name, std::size_t format_argument) {
        registry.Add(name, [format_argument](HleCall& call) {
            std::string tag, format;
            call.ReadCString(call.Arg(1), tag, 256);
            call.ReadCString(call.Arg(format_argument), format, 4096);
            const std::string text = FormatVaList(call, format, call.Arg(format_argument + 1));
            LogWriteAndroid(static_cast<int>(call.Arg(0)), tag.empty() ? "guest" : tag.c_str(),
                            "%s", text.c_str());
            call.Return(static_cast<std::uint32_t>(text.size()));
        });
    };
    log_vprint("__android_log_vprint", 2);
    // __android_log_buf_vprint(buffer, priority, tag, format, arguments)
    registry.Add("__android_log_buf_vprint", [](HleCall& call) {
        std::string tag, format;
        call.ReadCString(call.Arg(2), tag, 256);
        call.ReadCString(call.Arg(3), format, 4096);
        const std::string text = FormatVaList(call, format, call.Arg(4));
        LogWriteAndroid(static_cast<int>(call.Arg(1)), tag.empty() ? "guest" : tag.c_str(), "%s",
                        text.c_str());
        call.Return(static_cast<std::uint32_t>(text.size()));
    });
    registry.Add("__google_potentially_blocking_region_begin", [](HleCall&) {});
    registry.Add("__google_potentially_blocking_region_end", [](HleCall&) {});

    // ---- minimal compatibility for embedded helpers -----------------------
    // The guest's own bionic serves the application and the platform shims.
    // These symbols stay because the container loads its unwind/attach helpers
    // before bionic is available.
    registry.Add("__cxa_atexit", [](HleCall& call) { call.Return(0); });
    registry.Add("__cxa_finalize", [](HleCall& call) { call.Return(0); });

    for (const char* name : {"__aeabi_memcpy", "__aeabi_memcpy4", "__aeabi_memcpy8"}) {
        registry.Add(name, [name](HleCall& call) {
            const std::uint32_t destination = call.Arg(0);
            if (!call.CopyWithin(destination, call.Arg(1), call.Arg(2))) {
                ReportGuestMemoryFault(name, call.Arg(0), call.Arg(1), call.Arg(2));
            }
            call.Return(destination);
        });
    }
    for (const char* name : {"__aeabi_memmove", "__aeabi_memmove4", "__aeabi_memmove8"}) {
        registry.Add(name, [name](HleCall& call) {
            const std::uint32_t destination = call.Arg(0);
            if (!call.CopyWithin(destination, call.Arg(1), call.Arg(2))) {
                ReportGuestMemoryFault(name, call.Arg(0), call.Arg(1), call.Arg(2));
            }
            call.Return(destination);
        });
    }
    for (const char* name : {"__aeabi_memclr", "__aeabi_memclr4", "__aeabi_memclr8"}) {
        registry.Add(name, [name](HleCall& call) {
            if (!call.Zero(call.Arg(0), call.Arg(1))) {
                ReportGuestMemoryFault(name, call.Arg(0), 0, call.Arg(1));
            }
            call.Return(call.Arg(0));
        });
    }
    for (const char* name : {"__aeabi_memset", "__aeabi_memset4", "__aeabi_memset8"}) {
        registry.Add(name, [name](HleCall& call) {
            const std::uint32_t destination = call.Arg(0);
            if (!call.Fill(destination, static_cast<std::uint8_t>(call.Arg(2)), call.Arg(1))) {
                ReportGuestMemoryFault(name, call.Arg(0), call.Arg(2), call.Arg(1));
            }
            call.Return(destination);
        });
    }

    // bionic's arm32 FILE is 84 bytes; the __sF array is three standard streams.
    const std::uint32_t standard_files = registry.AddData("__sF", 3 * 84);
    registry.Add("fflush", [](HleCall& call) { call.Return(0); });
    registry.Add("fprintf", [standard_files](HleCall& call) {
        std::string format;
        call.ReadCString(call.Arg(1), format, 4096);
        const std::string text = FormatGuest(call, format, 2);
        int fd = 2;
        const std::uint32_t stream = call.Arg(0);
        if (standard_files != 0 && stream >= standard_files) {
            const std::uint32_t offset = stream - standard_files;
            if (offset % 84 == 0 && offset / 84 <= 2) {
                fd = static_cast<int>(offset / 84);
            }
        }
        if (fd == 1 || fd == 2) {
            std::size_t written = 0;
            while (written < text.size()) {
                const ssize_t chunk = ::write(fd, text.data() + written, text.size() - written);
                if (chunk <= 0) {
                    break;
                }
                written += static_cast<std::size_t>(chunk);
            }
            ForwardStdio(fd, text);
        }
        call.Return(static_cast<std::uint32_t>(text.size()));
    });

    registry.Add("android_set_abort_message", [](HleCall& call) {
        std::string message;
        call.ReadCString(call.Arg(0), message, 8192);
        ARMBAT_LOG_ERROR("Armbat", "guest abort message: %s", message.c_str());
    });
    registry.Add("abort", [&registry](HleCall& call) {
        NoteGuestAbort(call.Machine().Reg(14));
        ARMBAT_LOG_ERROR("Armbat", "guest abort at pc=0x%08x lr=0x%08x",
                         call.Machine().Reg(15), call.Machine().Reg(14));
        {
            std::string trail;
            for (const std::string& name : registry.RecentFunctions(::gettid())) {
                trail += name;
                trail += ' ';
            }
            std::size_t offset = 0;
            while (offset < trail.size()) {
                ARMBAT_LOG_ERROR("Armbat", "abort trail: %s",
                                 trail.substr(offset, 900).c_str());
                offset += 900;
            }
        }
        {
            const std::uint32_t sp = call.Machine().Reg(13);
            std::string frames;
            char text[16];
            for (std::uint32_t offset = 0; offset < 16384; offset += 4) {
                const std::byte* cell = call.Mapped(sp + offset, 4);
                if (cell == nullptr) {
                    break;
                }
                std::uint32_t word = 0;
                std::memcpy(&word, cell, sizeof(word));
                if (word < 0x06000000u || word >= 0x09000000u) {
                    continue;
                }
                std::snprintf(text, sizeof(text), " %08x", word & ~1u);
                frames += text;
            }
            ARMBAT_LOG_ERROR("Armbat", "abort stack:%s", frames.c_str());
        }
        call.Return(0);
        call.Machine().Stop();
    });
}

}  // namespace armbat
