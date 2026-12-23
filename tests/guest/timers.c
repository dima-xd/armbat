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

static sem_t g_release;
static timer_t g_own_timer;
static volatile int g_deleted;

static void OnTimerHeld(union sigval value) {
    (void)value;
    ++g_calls;
    g_thread = gettid();
    sem_post(&g_called);
    WaitOneSecond(&g_release);
    sem_post(&g_called);
}

static void OnTimerDeletesItself(union sigval value) {
    (void)value;
    g_deleted = timer_delete(g_own_timer) == 0;
    sem_post(&g_called);
}

// The callback that is running when its timer goes ends normally, and is the
// last one, whoever deletes the timer.
int Java_test_timer_1deleted_1during_1its_1callback(void) {
    struct sigevent event;
    memset(&event, 0, sizeof(event));
    event.sigev_notify = SIGEV_THREAD;
    event.sigev_notify_function = OnTimerHeld;
    sem_init(&g_called, 0, 0);
    sem_init(&g_release, 0, 0);
    g_calls = 0;
    timer_t timer;
    CHECK(timer_create(CLOCK_MONOTONIC, &event, &timer) == 0);
    const struct itimerspec every = After(5, 5);
    CHECK(timer_settime(timer, 0, &every, NULL) == 0);
    CHECK(WaitOneSecond(&g_called) == 0);
    CHECK(timer_delete(timer) == 0);
    sem_post(&g_release);
    CHECK(WaitOneSecond(&g_called) == 0);
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/task/%d", g_thread);
    for (int wait = 0; wait < 100 && access(path, F_OK) == 0; ++wait) {
        usleep(10000);
    }
    CHECK(access(path, F_OK) != 0);
    CHECK(g_calls == 1);

    event.sigev_notify_function = OnTimerDeletesItself;
    CHECK(timer_create(CLOCK_MONOTONIC, &event, &g_own_timer) == 0);
    CHECK(timer_settime(g_own_timer, 0, &every, NULL) == 0);
    CHECK(WaitOneSecond(&g_called) == 0);
    CHECK(g_deleted);

    // Expirations and deletions that meet.
    event.sigev_notify_function = OnThreadTimer;
    for (int round = 0; round < 100; ++round) {
        const struct itimerspec soon = {{0, 50000}, {0, 50000}};
        CHECK(timer_create(CLOCK_MONOTONIC, &event, &timer) == 0);
        CHECK(timer_settime(timer, 0, &soon, NULL) == 0);
        usleep(round * 5);
        CHECK(timer_delete(timer) == 0);
    }
    usleep(20000);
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

static unsigned long long SetOf(int number) { return 1ull << (number - 1); }

static int TakeOneOf(unsigned long long set, siginfo_t* info, const struct timespec* timeout) {
    return (int)syscall(__NR_rt_sigtimedwait, &set, info, timeout, sizeof(set));
}

static int TakeSignal(int number, siginfo_t* info, const struct timespec* timeout) {
    return TakeOneOf(SetOf(number), info, timeout);
}

static int Block(unsigned long long set) {
    return (int)syscall(__NR_rt_sigprocmask, SIG_BLOCK, &set, NULL, sizeof(set));
}

static const struct timespec kNow = {0, 0};
static const struct timespec kOneSecond = {1, 0};

// A timer that sends `number`, blocked here, to this thread.
static int CreateTimerFor(int number, int value, clockid_t clock, timer_t* timer) {
    struct sigevent event;
    memset(&event, 0, sizeof(event));
    event.sigev_notify = SIGEV_THREAD_ID;
    event.sigev_signo = number;
    event.sigev_value.sival_int = value;
    event._sigev_un._tid = gettid();
    return Block(SetOf(number)) != 0 ? -1 : timer_create(clock, &event, timer);
}

// SIGEV_NONE: the timer runs and only answers how much is left.
int Java_test_timer_1without_1notification(void) {
    struct sigevent event;
    memset(&event, 0, sizeof(event));
    event.sigev_notify = SIGEV_NONE;
    timer_t timer;
    CHECK(timer_create(CLOCK_MONOTONIC, &event, &timer) == 0);
    struct itimerspec when = After(500, 0);
    struct itimerspec left;
    CHECK(timer_settime(timer, 0, &when, NULL) == 0);
    usleep(5000);
    CHECK(timer_gettime(timer, &left) == 0);
    CHECK(left.it_value.tv_sec == 0 && left.it_value.tv_nsec > 0);
    CHECK(left.it_value.tv_nsec <= 495000000);
    when = After(1, 0);
    CHECK(timer_settime(timer, 0, &when, NULL) == 0);
    usleep(20000);
    CHECK(timer_gettime(timer, &left) == 0);
    CHECK(left.it_value.tv_sec == 0 && left.it_value.tv_nsec == 0);
    CHECK(timer_delete(timer) == 0);
    return PASSED;
}

static long long Nanoseconds(struct timespec time) {
    return time.tv_sec * 1000000000LL + time.tv_nsec;
}

static struct timespec Now(clockid_t clock) {
    struct timespec now;
    clock_gettime(clock, &now);
    return now;
}

// TIMER_ABSTIME: the value is a time of the timer's clock.
int Java_test_timer_1at_1an_1absolute_1time(void) {
    const int number = SIGRTMIN + 1;
    const clockid_t clocks[] = {CLOCK_MONOTONIC, CLOCK_REALTIME};
    for (int i = 0; i < 2; ++i) {
        timer_t timer;
        siginfo_t info;
        CHECK(CreateTimerFor(number, i, clocks[i], &timer) == 0);
        const long long due = Nanoseconds(Now(clocks[i])) + 30000000;
        struct itimerspec at = {{0, 0}, {due / 1000000000, due % 1000000000}};
        CHECK(timer_settime(timer, TIMER_ABSTIME, &at, NULL) == 0);
        struct itimerspec left;
        CHECK(timer_gettime(timer, &left) == 0);
        CHECK(Nanoseconds(left.it_value) <= 30000000);
        CHECK(TakeSignal(number, &info, &kOneSecond) == number);
        CHECK(info.si_value.sival_int == i);
        CHECK(Nanoseconds(Now(clocks[i])) >= due);
        // One that has passed is due at once.
        CHECK(timer_settime(timer, TIMER_ABSTIME, &at, NULL) == 0);
        const struct timespec soon = {0, 200000000};
        CHECK(TakeSignal(number, &info, &soon) == number);
        CHECK(timer_delete(timer) == 0);
    }
    return PASSED;
}

// Timers that send one signal each have their own entry in the queue.
int Java_test_timers_1that_1share_1a_1signal(void) {
    const int numbers[] = {SIGRTMIN + 1, SIGUSR1};
    for (int i = 0; i < 2; ++i) {
        timer_t timers[3];
        for (int t = 0; t < 3; ++t) {
            CHECK(CreateTimerFor(numbers[i], 100 + t, CLOCK_MONOTONIC, &timers[t]) == 0);
        }
        // The last one is due first.
        for (int t = 0; t < 3; ++t) {
            const struct itimerspec once = After(50 - 20 * t, 0);
            CHECK(timer_settime(timers[t], 0, &once, NULL) == 0);
        }
        usleep(100000);
        for (int t = 2; t >= 0; --t) {
            siginfo_t info;
            CHECK(TakeSignal(numbers[i], &info, &kNow) == numbers[i]);
            CHECK(info.si_value.sival_int == 100 + t);
            CHECK(info.si_overrun == 0);
        }
        CHECK(TakeSignal(numbers[i], NULL, &kNow) == -1 && errno == EAGAIN);
        for (int t = 0; t < 3; ++t) {
            CHECK(timer_delete(timers[t]) == 0);
        }
    }
    return PASSED;
}

int Java_test_timer_1set_1again_1and_1stopped(void) {
    const int number = SIGRTMIN + 1;
    timer_t timer;
    CHECK(CreateTimerFor(number, 0, CLOCK_MONOTONIC, &timer) == 0);
    struct itimerspec when = After(900, 0);
    struct itimerspec before;
    CHECK(timer_settime(timer, 0, &when, &before) == 0);
    CHECK(Nanoseconds(before.it_value) == 0);
    // Sooner than it was set to, and only once.
    when = After(10, 0);
    CHECK(timer_settime(timer, 0, &when, &before) == 0);
    CHECK(Nanoseconds(before.it_value) > 500000000 && Nanoseconds(before.it_value) <= 900000000);
    const struct timespec soon = {0, 500000000};
    CHECK(TakeSignal(number, NULL, &soon) == number);
    CHECK(TakeSignal(number, NULL, &soon) == -1 && errno == EAGAIN);
    // Stopped before it is due.
    when = After(30, 30);
    CHECK(timer_settime(timer, 0, &when, NULL) == 0);
    when = After(0, 0);
    CHECK(timer_settime(timer, 0, &when, NULL) == 0);
    struct itimerspec left;
    CHECK(timer_gettime(timer, &left) == 0);
    CHECK(Nanoseconds(left.it_value) == 0);
    const struct timespec later = {0, 80000000};
    CHECK(TakeSignal(number, NULL, &later) == -1 && errno == EAGAIN);
    // And started again.
    when = After(10, 0);
    CHECK(timer_settime(timer, 0, &when, NULL) == 0);
    CHECK(TakeSignal(number, NULL, &soon) == number);
    CHECK(timer_delete(timer) == 0);
    return PASSED;
}

static int RefusedEvent(clockid_t clock, int notify, int number, pid_t thread) {
    struct sigevent event;
    memset(&event, 0, sizeof(event));
    event.sigev_notify = notify;
    event.sigev_signo = number;
    event._sigev_un._tid = thread;
    int id;
    errno = 0;
    return syscall(__NR_timer_create, clock, &event, &id) == -1 && errno == EINVAL;
}

static int RefusedTimer(int id) {
    const struct itimerspec when = After(10, 0);
    struct itimerspec left;
    return syscall(__NR_timer_settime, id, 0, &when, NULL) == -1 && errno == EINVAL &&
           syscall(__NR_timer_gettime, id, &left) == -1 && errno == EINVAL &&
           syscall(__NR_timer_getoverrun, id) == -1 && errno == EINVAL &&
           syscall(__NR_timer_delete, id) == -1 && errno == EINVAL;
}

// Straight to the kernel: the C library's timer_t is a pointer it follows.
int Java_test_timer_1arguments_1the_1kernel_1refuses(void) {
    CHECK(RefusedEvent(99, SIGEV_SIGNAL, SIGUSR1, 0));
    CHECK(RefusedEvent(CLOCK_MONOTONIC, 77, SIGUSR1, 0));
    CHECK(RefusedEvent(CLOCK_MONOTONIC, SIGEV_SIGNAL, 0, 0));
    CHECK(RefusedEvent(CLOCK_MONOTONIC, SIGEV_SIGNAL, 65, 0));
    CHECK(RefusedEvent(CLOCK_MONOTONIC, SIGEV_THREAD_ID, 0, gettid()));
    CHECK(RefusedEvent(CLOCK_MONOTONIC, SIGEV_THREAD_ID, SIGUSR1, 1));
    CHECK(RefusedTimer(0x7fffffff));

    struct sigevent event;
    memset(&event, 0, sizeof(event));
    event.sigev_notify = SIGEV_NONE;
    int id;
    CHECK(syscall(__NR_timer_create, CLOCK_MONOTONIC, &event, &id) == 0);
    struct itimerspec when = After(10, 0);
    when.it_value.tv_nsec = 1000000000;
    CHECK(syscall(__NR_timer_settime, id, 0, &when, NULL) == -1 && errno == EINVAL);
    when.it_value.tv_nsec = -1;
    CHECK(syscall(__NR_timer_settime, id, 0, &when, NULL) == -1 && errno == EINVAL);
    CHECK(syscall(__NR_timer_delete, id) == 0);
    CHECK(RefusedTimer(id));
    return PASSED;
}

// The lowest number goes first. Only a real-time signal waits more than once.
int Java_test_several_1pending_1signals(void) {
    const int real_time = SIGRTMIN + 1;
    const unsigned long long set = SetOf(SIGUSR1) | SetOf(SIGUSR2) | SetOf(real_time);
    CHECK(Block(set) == 0);
    const int sent[] = {real_time, SIGUSR2, SIGUSR1, real_time, SIGUSR1};
    for (int i = 0; i < 5; ++i) {
        CHECK(syscall(__NR_tkill, gettid(), sent[i]) == 0);
    }
    // One that is not asked for stays.
    CHECK(TakeSignal(SIGUSR2, NULL, &kNow) == SIGUSR2);
    CHECK(TakeOneOf(set, NULL, &kNow) == SIGUSR1);
    CHECK(TakeOneOf(set, NULL, &kNow) == real_time);
    CHECK(TakeOneOf(set, NULL, &kNow) == real_time);
    CHECK(TakeOneOf(set, NULL, &kNow) == -1 && errno == EAGAIN);
    return PASSED;
}

// Expirations that nobody took count as overruns of the one that is waiting.
int Java_test_blocked_1timer_1signal_1counts_1overruns(void) {
    timer_t timer;
    CHECK(CreateTimerFor(SIGUSR1, 0, CLOCK_MONOTONIC, &timer) == 0);
    const struct itimerspec every = After(1, 1);
    CHECK(timer_settime(timer, 0, &every, NULL) == 0);
    usleep(50000);
    siginfo_t info;
    CHECK(TakeSignal(SIGUSR1, &info, NULL) == SIGUSR1);
    CHECK(info.si_code == SI_TIMER);
    CHECK(info.si_overrun > 0);
    CHECK(timer_getoverrun(timer) == info.si_overrun);
    CHECK(timer_delete(timer) == 0);
    TakeSignal(SIGUSR1, NULL, &kNow);  // one more may have been on its way
    return PASSED;
}

// A blocked signal waits for the thread, although its default is to end the
// process, and sigtimedwait() gives up when its time is over.
int Java_test_blocked_1signal_1waits_1for_1sigtimedwait(void) {
    CHECK(Block(SetOf(SIGUSR2)) == 0);
    const struct timespec wait = {0, 20000000};
    CHECK(TakeSignal(SIGUSR2, NULL, &wait) == -1 && errno == EAGAIN);
    CHECK(syscall(__NR_tkill, gettid(), SIGUSR2) == 0);
    siginfo_t info;
    CHECK(TakeSignal(SIGUSR2, &info, NULL) == SIGUSR2);
    CHECK(info.si_code == SI_TKILL);
    return PASSED;
}
