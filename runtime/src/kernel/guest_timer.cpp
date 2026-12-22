#include "armbat/guest_timer.h"

#include <signal.h>
#include <unistd.h>

#include <cerrno>
#include <mutex>
#include <unordered_map>

#include "armbat/guest_abi.h"
#include "armbat/guest_pthread.h"
#include "armbat/guest_signal.h"

namespace armbat {
namespace {

struct GuestTimer {
    timer_t host{};
    // The thread the guest named, or the one that made the timer.
    std::uint32_t tid = 0;
    bool to_process = false;
    GuestSignalInfo signal;
    int last_overrun = 0;
};

std::mutex g_timers_mutex;
std::unordered_map<std::uint32_t, GuestTimer> g_timers;
std::uint32_t g_next_timer = 0;

// Runs on the host timer's own thread. A guest may delete the timer while this
// call is on its way, so it gets the id and looks the timer up.
void TimerExpired(sigval id) {
    GuestTimer timer;
    {
        const std::lock_guard lock(g_timers_mutex);
        const auto found = g_timers.find(static_cast<std::uint32_t>(id.sival_int));
        if (found == g_timers.end()) {
            return;
        }
        timer = found->second;
        timer.signal.overrun = static_cast<std::uint32_t>(::timer_getoverrun(timer.host));
    }
    const std::uint32_t tid =
        timer.to_process ? GuestThreadFor(timer.tid, static_cast<int>(timer.signal.signal))
                         : timer.tid;
    SendGuestSignal(tid, timer.signal);
}

}  // namespace

std::int32_t CreateGuestTimer(clockid_t clock, const GuestSigevent* event, std::uint32_t* id) {
    const std::lock_guard lock(g_timers_mutex);
    const std::uint32_t number = g_next_timer;
    GuestTimer timer;
    timer.signal = {SIGALRM, SI_TIMER, number, 0, number};
    timer.to_process = true;
    timer.tid = static_cast<std::uint32_t>(::gettid());
    struct sigevent host{};
    host.sigev_notify = SIGEV_THREAD;
    host.sigev_notify_function = TimerExpired;
    host.sigev_value.sival_int = static_cast<int>(number);
    if (event != nullptr) {
        timer.signal.signal = static_cast<std::uint32_t>(event->signal);
        timer.signal.value = event->value;
        if (event->notify == SIGEV_NONE) {
            host.sigev_notify = SIGEV_NONE;
        } else if (event->signal <= 0 || event->signal > 64) {
            return -EINVAL;
        } else if (event->notify == SIGEV_THREAD_ID) {
            timer.to_process = false;
            timer.tid = static_cast<std::uint32_t>(event->thread_id);
            if (FindLiveGuestThread(timer.tid) == nullptr) {
                return -EINVAL;
            }
        } else if (event->notify != SIGEV_SIGNAL && event->notify != SIGEV_THREAD) {
            return -EINVAL;
        }
    }
    if (::timer_create(clock, &host, &timer.host) != 0) {
        return -errno;
    }
    ++g_next_timer;
    g_timers.emplace(number, timer);
    *id = number;
    return 0;
}

std::int32_t SetGuestTimer(std::uint32_t id, int flags, const itimerspec& value,
                           itimerspec* previous) {
    const std::lock_guard lock(g_timers_mutex);
    const auto timer = g_timers.find(id);
    if (timer == g_timers.end()) {
        return -EINVAL;
    }
    return ::timer_settime(timer->second.host, flags, &value, previous) != 0 ? -errno : 0;
}

std::int32_t GetGuestTimer(std::uint32_t id, itimerspec* value) {
    const std::lock_guard lock(g_timers_mutex);
    const auto timer = g_timers.find(id);
    if (timer == g_timers.end()) {
        return -EINVAL;
    }
    return ::timer_gettime(timer->second.host, value) != 0 ? -errno : 0;
}

std::int32_t GetGuestTimerOverrun(std::uint32_t id) {
    const std::lock_guard lock(g_timers_mutex);
    const auto timer = g_timers.find(id);
    return timer == g_timers.end() ? -EINVAL : timer->second.last_overrun;
}

std::int32_t DeleteGuestTimer(std::uint32_t id) {
    const std::lock_guard lock(g_timers_mutex);
    const auto timer = g_timers.find(id);
    if (timer == g_timers.end()) {
        return -EINVAL;
    }
    ::timer_delete(timer->second.host);
    g_timers.erase(timer);
    return 0;
}

void NoteGuestTimerSignal(const GuestSignalInfo& signal) {
    if (signal.code != SI_TIMER) {
        return;
    }
    const std::lock_guard lock(g_timers_mutex);
    if (const auto timer = g_timers.find(signal.timer); timer != g_timers.end()) {
        timer->second.last_overrun = static_cast<int>(signal.overrun);
    }
}

}  // namespace armbat
