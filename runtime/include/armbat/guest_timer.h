#pragma once

#include <cstdint>
#include <ctime>

namespace armbat {

struct GuestSigevent;
struct GuestSignalInfo;

// The kernel's POSIX timers: timer_create() and its four companions. The
// host's C library keeps the time, and every expiration queues the signal the
// guest asked for. The guest's own C library builds SIGEV_THREAD on them, with
// a thread that waits for the signal in sigtimedwait().
//
// Each answers what the system call does: 0 or a value, or -errno.

// `event` null asks for SIGALRM, as in the kernel.
std::int32_t CreateGuestTimer(clockid_t clock, const GuestSigevent* event, std::uint32_t* id);
std::int32_t SetGuestTimer(std::uint32_t id, int flags, const itimerspec& value,
                           itimerspec* previous);
std::int32_t GetGuestTimer(std::uint32_t id, itimerspec* value);
std::int32_t GetGuestTimerOverrun(std::uint32_t id);
std::int32_t DeleteGuestTimer(std::uint32_t id);

// Called for each signal a guest thread takes: timer_getoverrun() answers the
// count that the last signal of its timer carried.
void NoteGuestTimerSignal(const GuestSignalInfo& signal);

}  // namespace armbat
