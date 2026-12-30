// API 26 bionic entry points that the API 24 guest sysroot's libc does not export.

#include <langinfo.h>
#include <stdlib.h>
#include <sys/socket.h>

_Static_assert(sizeof(int) == 4, "32-bit int required");

char* nl_langinfo(nl_item item) {
    static char kAscii[] = "ASCII";
    static char kUtf8[] = "UTF-8";
    static char kDateTime[] = "%F %T %z";
    static char kDate[] = "%F";
    static char kTime[] = "%T";
    static char kTimeAmPm[] = "%I:%M:%S %p";
    static char kAm[] = "AM";
    static char kPm[] = "PM";
    static char kDays[][10] = {"Sunday",   "Monday", "Tuesday", "Wednesday",
                               "Thursday", "Friday", "Saturday"};
    static char kShortDays[][4] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static char kMonths[][10] = {"January", "February", "March",     "April",
                                 "May",     "June",     "July",      "August",
                                 "September", "October", "November", "December"};
    static char kShortMonths[][4] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                     "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    static char kEmpty[] = "";
    static char kRadix[] = ".";
    static char kYes[] = "^[yY]";
    static char kNo[] = "^[nN]";

    switch (item) {
    case CODESET:
        return MB_CUR_MAX == 1 ? kAscii : kUtf8;
    case D_T_FMT:
        return kDateTime;
    case D_FMT:
        return kDate;
    case T_FMT:
        return kTime;
    case T_FMT_AMPM:
        return kTimeAmPm;
    case AM_STR:
        return kAm;
    case PM_STR:
        return kPm;
    case DAY_1 ... DAY_7:
        return kDays[item - DAY_1];
    case ABDAY_1 ... ABDAY_7:
        return kShortDays[item - ABDAY_1];
    case MON_1 ... MON_12:
        return kMonths[item - MON_1];
    case ABMON_1 ... ABMON_12:
        return kShortMonths[item - ABMON_1];
    case ERA:
    case ERA_D_FMT:
    case ERA_D_T_FMT:
    case ERA_T_FMT:
    case ALT_DIGITS:
    case THOUSEP:
    case CRNCYSTR:
        return kEmpty;
    case RADIXCHAR:
        return kRadix;
    case YESEXPR:
        return kYes;
    case NOEXPR:
        return kNo;
    default:
        return kEmpty;
    }
}

ssize_t __sendto_chk(int fd, const void* buf, size_t len, size_t buflen, int flags,
                     const struct sockaddr* dest, socklen_t addrlen) {
    if (len > buflen) {
        abort();
    }
    return sendto(fd, buf, len, flags, dest, addrlen);
}

int mallopt(int param, int value) {
    (void)param;
    (void)value;
    return 0;
}
