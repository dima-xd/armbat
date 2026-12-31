// /proc/self is a symlink to the calling process's directory.
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define PASSED 0x600d  // guest_tests.cpp

static int RefusedLink(int fd) {
    if (fd >= 0) {
        close(fd);
        return 0;
    }
    return errno == ELOOP;
}

int Java_test_open_1nofollow(void) {
    // Bionic implements open() with openat(). Exercise the older ARM syscall too.
    const int fd = syscall(SYS_open, "/proc/self", O_RDONLY | O_NOFOLLOW, 0);
    return RefusedLink(fd) ? PASSED : __LINE__;
}

int Java_test_openat_1nofollow(void) {
    const int dir = open("/proc", O_PATH | O_DIRECTORY);
    if (dir < 0) {
        return __LINE__;
    }
    if (!RefusedLink(openat(dir, "self", O_RDONLY | O_NOFOLLOW))) {
        close(dir);
        return __LINE__;
    }
    // With O_PATH the descriptor should refer to the link itself.
    const int fd = openat(dir, "self", O_PATH | O_NOFOLLOW);
    close(dir);
    if (fd < 0) {
        return __LINE__;
    }
    struct stat st;
    const int link = fstat(fd, &st) == 0 && S_ISLNK(st.st_mode);
    close(fd);
    return link ? PASSED : __LINE__;
}
