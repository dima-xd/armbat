// POSIX timers and queued signals, through the guest's own C library. Each
// Java_test_* function answers PASSED, or the line of the check that failed.

#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define PASSED 0x600d  // guest_tests.cpp
#define CHECK(condition) \
    if (!(condition)) return __LINE__

static struct itimerspec After(long milliseconds, long interval_milliseconds) {
    const struct itimerspec when = {
        .it_interval = {0, interval_milliseconds * 1000000L},
        .it_value = {0, milliseconds * 1000000L},
    };
    return when;
}

static int WaitOneSecond(sem_t* semaphore) {
    struct timespec end;
    clock_gettime(CLOCK_REALTIME, &end);
    end.tv_sec += 1;
    int result;
    do {
        result = sem_timedwait(semaphore, &end);
    } while (result != 0 && errno == EINTR);
    return result;
}

static sem_t g_called;
static volatile int g_value;
static volatile int g_calls;
static volatile pid_t g_thread;

static void OnThreadTimer(union sigval value) {
    g_value = value.sival_int;
    g_thread = gettid();
    ++g_calls;
    sem_post(&g_called);
}

// The C library makes a thread for the callback, and ends it with the timer.
int Java_test_timer_1calls_1on_1a_1thread(void) {
    struct sigevent event;
    memset(&event, 0, sizeof(event));
    event.sigev_notify = SIGEV_THREAD;
    event.sigev_notify_function = OnThreadTimer;
    event.sigev_value.sival_int = 0x1234;
    sem_init(&g_called, 0, 0);
    timer_t timer;
    CHECK(timer_create(CLOCK_MONOTONIC, &event, &timer) == 0);
    const struct itimerspec every = After(10, 20);
    CHECK(timer_settime(timer, 0, &every, NULL) == 0);
    for (int call = 0; call < 3; ++call) {
        CHECK(WaitOneSecond(&g_called) == 0);
    }
    CHECK(g_value == 0x1234);
    struct itimerspec left;
    CHECK(timer_gettime(timer, &left) == 0);
    CHECK(left.it_interval.tv_nsec == every.it_interval.tv_nsec);
    CHECK(left.it_value.tv_sec == 0 && left.it_value.tv_nsec <= every.it_interval.tv_nsec);

    CHECK(timer_delete(timer) == 0);
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/task/%d", g_thread);
    for (int wait = 0; wait < 100 && access(path, F_OK) == 0; ++wait) {
        usleep(10000);
    }
    CHECK(access(path, F_OK) != 0);
    const int calls = g_calls;
    usleep(50000);
    CHECK(g_calls == calls);
    return PASSED;
}

static sem_t g_handled;
static volatile siginfo_t g_info;

static void OnSignal(int number, siginfo_t* info, void* context) {
    (void)number;
    (void)context;
    memcpy((void*)&g_info, info, sizeof(g_info));
    sem_post(&g_handled);
}

// The handler learns which timer called it from the value the timer carries.
int Java_test_timer_1signal_1carries_1its_1value(void) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = OnSignal;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    CHECK(sigaction(SIGRTMIN, &action, NULL) == 0);
    sem_init(&g_handled, 0, 0);
    int marker = 0;
    struct sigevent event;
    memset(&event, 0, sizeof(event));
    event.sigev_notify = SIGEV_SIGNAL;
    event.sigev_signo = SIGRTMIN;
    event.sigev_value.sival_ptr = &marker;
    timer_t timer;
    CHECK(timer_create(CLOCK_REALTIME, &event, &timer) == 0);
    const struct itimerspec once = After(10, 0);
    CHECK(timer_settime(timer, 0, &once, NULL) == 0);
    CHECK(WaitOneSecond(&g_handled) == 0);
    CHECK(g_info.si_signo == SIGRTMIN);
    CHECK(g_info.si_code == SI_TIMER);
    CHECK(g_info.si_value.sival_ptr == &marker);
    CHECK(timer_delete(timer) == 0);
    return PASSED;
}

static int TakeSignal(int number, siginfo_t* info, const struct timespec* timeout) {
    unsigned long long set = 1ull << (number - 1);
    return (int)syscall(__NR_rt_sigtimedwait, &set, info, timeout, sizeof(set));
}

// Expirations that nobody took count as overruns of the one that is waiting.
int Java_test_blocked_1timer_1signal_1counts_1overruns(void) {
    unsigned long long set = 1ull << (SIGUSR1 - 1);
    CHECK(syscall(__NR_rt_sigprocmask, SIG_BLOCK, &set, NULL, sizeof(set)) == 0);
    struct sigevent event;
    memset(&event, 0, sizeof(event));
    event.sigev_notify = SIGEV_THREAD_ID;
    event.sigev_signo = SIGUSR1;
    event._sigev_un._tid = gettid();
    timer_t timer;
    CHECK(timer_create(CLOCK_MONOTONIC, &event, &timer) == 0);
    const struct itimerspec every = After(1, 1);
    CHECK(timer_settime(timer, 0, &every, NULL) == 0);
    usleep(50000);
    siginfo_t info;
    CHECK(TakeSignal(SIGUSR1, &info, NULL) == SIGUSR1);
    CHECK(info.si_code == SI_TIMER);
    CHECK(info.si_overrun > 0);
    CHECK(timer_getoverrun(timer) == info.si_overrun);
    CHECK(timer_delete(timer) == 0);
    const struct timespec none = {0, 0};
    TakeSignal(SIGUSR1, NULL, &none);  // one more may have been on its way
    return PASSED;
}

// A blocked signal waits for the thread, although its default is to end the
// process, and sigtimedwait() gives up when its time is over.
int Java_test_blocked_1signal_1waits_1for_1sigtimedwait(void) {
    unsigned long long set = 1ull << (SIGUSR2 - 1);
    CHECK(syscall(__NR_rt_sigprocmask, SIG_BLOCK, &set, NULL, sizeof(set)) == 0);
    const struct timespec wait = {0, 20000000};
    CHECK(TakeSignal(SIGUSR2, NULL, &wait) == -1 && errno == EAGAIN);
    CHECK(syscall(__NR_tkill, gettid(), SIGUSR2) == 0);
    siginfo_t info;
    CHECK(TakeSignal(SIGUSR2, &info, NULL) == SIGUSR2);
    CHECK(info.si_code == SI_TKILL);
    return PASSED;
}
