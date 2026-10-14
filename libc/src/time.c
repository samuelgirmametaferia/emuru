#include <time.h>
#include <stdio.h>
#include <string.h>
#include <emuru/object.h>

time_t time(time_t *out) { time_t t = (time_t)emuru_wall_seconds(); if (out) *out = t; return t; }
clock_t clock(void) { return (clock_t)emuru_time_us(); }
double difftime(time_t a, time_t b) { return (double)(a - b); }
int timespec_get(struct timespec *out, int base) {
    if (base != TIME_UTC) return 0;
    uint64_t us = emuru_time_us();
    out->tv_sec = (time_t)emuru_wall_seconds();
    out->tv_nsec = (long)(us % 1000000) * 1000;
    return base;
}

static int leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
static const int month_days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};

static struct tm *breakdown(time_t t, struct tm *tm) {
    long days = t / 86400, rem = t % 86400;
    if (rem < 0) { rem += 86400; days--; }
    tm->tm_hour = (int)(rem / 3600);
    tm->tm_min = (int)(rem % 3600 / 60);
    tm->tm_sec = (int)(rem % 60);
    tm->tm_wday = (int)((days + 4) % 7);
    if (tm->tm_wday < 0) tm->tm_wday += 7;
    int year = 1970;
    for (;;) {
        int len = leap(year) ? 366 : 365;
        if (days >= len) { days -= len; year++; }
        else if (days < 0) { year--; days += leap(year) ? 366 : 365; }
        else break;
    }
    tm->tm_year = year - 1900;
    tm->tm_yday = (int)days;
    int month = 0;
    for (;; ++month) {
        int len = month_days[month] + (month == 1 && leap(year));
        if (days < len) break;
        days -= len;
    }
    tm->tm_mon = month;
    tm->tm_mday = (int)days + 1;
    tm->tm_isdst = 0;
    tm->tm_gmtoff = 0;
    tm->tm_zone = "UTC";
    return tm;
}
struct tm *gmtime(const time_t *t) { static struct tm tm; return breakdown(*t, &tm); }
struct tm *localtime(const time_t *t) { return gmtime(t); }
time_t mktime(struct tm *tm) {
    long year = tm->tm_year + 1900, days = 0;
    for (long y = 1970; y < year; ++y) days += leap((int)y) ? 366 : 365;
    for (long y = year; y < 1970; ++y) days -= leap((int)y) ? 366 : 365;
    for (int m = 0; m < tm->tm_mon; ++m) days += month_days[m] + (m == 1 && leap((int)year));
    days += tm->tm_mday - 1;
    time_t t = days * 86400 + tm->tm_hour * 3600 + tm->tm_min * 60 + tm->tm_sec;
    breakdown(t, tm);
    return t;
}

static const char *weekday[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
static const char *month_name[] = {"January", "February", "March", "April", "May", "June", "July",
                                   "August", "September", "October", "November", "December"};

size_t strftime(char *out, size_t size, const char *fmt, const struct tm *tm) {
    size_t n = 0;
    char tmp[64];
    for (; *fmt && n + 1 < size; ++fmt) {
        if (*fmt != '%') { out[n++] = *fmt; continue; }
        ++fmt;
        tmp[0] = 0;
        switch (*fmt) {
        case 'Y': snprintf(tmp, sizeof tmp, "%d", tm->tm_year + 1900); break;
        case 'y': snprintf(tmp, sizeof tmp, "%02d", tm->tm_year % 100); break;
        case 'm': snprintf(tmp, sizeof tmp, "%02d", tm->tm_mon + 1); break;
        case 'd': snprintf(tmp, sizeof tmp, "%02d", tm->tm_mday); break;
        case 'e': snprintf(tmp, sizeof tmp, "%2d", tm->tm_mday); break;
        case 'H': snprintf(tmp, sizeof tmp, "%02d", tm->tm_hour); break;
        case 'I': snprintf(tmp, sizeof tmp, "%02d", tm->tm_hour % 12 ? tm->tm_hour % 12 : 12); break;
        case 'l': snprintf(tmp, sizeof tmp, "%d", tm->tm_hour % 12 ? tm->tm_hour % 12 : 12); break;
        case 'M': snprintf(tmp, sizeof tmp, "%02d", tm->tm_min); break;
        case 'S': snprintf(tmp, sizeof tmp, "%02d", tm->tm_sec); break;
        case 'p': snprintf(tmp, sizeof tmp, "%s", tm->tm_hour < 12 ? "AM" : "PM"); break;
        case 'A': snprintf(tmp, sizeof tmp, "%s", weekday[tm->tm_wday]); break;
        case 'a': snprintf(tmp, sizeof tmp, "%.3s", weekday[tm->tm_wday]); break;
        case 'B': snprintf(tmp, sizeof tmp, "%s", month_name[tm->tm_mon]); break;
        case 'b': case 'h': snprintf(tmp, sizeof tmp, "%.3s", month_name[tm->tm_mon]); break;
        case 'j': snprintf(tmp, sizeof tmp, "%03d", tm->tm_yday + 1); break;
        case 'Z': snprintf(tmp, sizeof tmp, "UTC"); break;
        case 'z': snprintf(tmp, sizeof tmp, "+0000"); break;
        case 'F': snprintf(tmp, sizeof tmp, "%d-%02d-%02d", tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday); break;
        case 'T': snprintf(tmp, sizeof tmp, "%02d:%02d:%02d", tm->tm_hour, tm->tm_min, tm->tm_sec); break;
        case 'R': snprintf(tmp, sizeof tmp, "%02d:%02d", tm->tm_hour, tm->tm_min); break;
        case 'c': snprintf(tmp, sizeof tmp, "%.3s %.3s %2d %02d:%02d:%02d %d", weekday[tm->tm_wday], month_name[tm->tm_mon],
                           tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec, tm->tm_year + 1900); break;
        case 'n': snprintf(tmp, sizeof tmp, "\n"); break;
        case 't': snprintf(tmp, sizeof tmp, "\t"); break;
        case '%': snprintf(tmp, sizeof tmp, "%%"); break;
        default: snprintf(tmp, sizeof tmp, "%%%c", *fmt); break;
        }
        for (char *p = tmp; *p && n + 1 < size; ++p) out[n++] = *p;
    }
    if (size) out[n] = 0;
    return n;
}
char *asctime(const struct tm *tm) { static char b[32]; strftime(b, sizeof b, "%c\n", tm); return b; }
char *ctime(const time_t *t) { return asctime(localtime(t)); }
