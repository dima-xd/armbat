#pragma once

#include <functional>
#include <string_view>

namespace armbat {

// Where bytes written to guest stdout (fd 1) and stderr (fd 2) end up. The CLI
// leaves it alone and the process fds are used; an Android app installs a sink
// that forwards to logcat, because a zygote child's stdout goes nowhere. The fd
// write always happens too, so installing a sink cannot hide output from a
// terminal run.
using StdioWriteSink = std::function<void(int fd, std::string_view text)>;

// Installs a new sink and returns the previous one.
StdioWriteSink SetStdioSink(StdioWriteSink sink);

// Sends already-decoded guest output to the installed sink. The kernel uses it
// for guest `write(1/2)`: with the real bionic libc, printf and the linker's
// own diagnostics go through the write syscall, not through the HLE stdio
// table, so both paths have to reach logcat.
void ForwardStdio(int fd, std::string_view text);

}  // namespace armbat
