#ifndef _TIME_H
#define _TIME_H
#include <stddef.h>
typedef long time_t;
typedef long clock_t;
#define CLOCKS_PER_SEC 1000000L
#define TIME_UTC 1
struct timespec { time_t tv_sec; long tv_nsec; };
struct tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
    long tm_gmtoff; const char *tm_zone;
};
time_t time(time_t *out);
clock_t clock(void);
double difftime(time_t a, time_t b);
int timespec_get(struct timespec *out, int base);
struct tm *gmtime(const time_t *t);
struct tm *localtime(const time_t *t);
time_t mktime(struct tm *tm);
size_t strftime(char *buffer, size_t size, const char *format, const struct tm *tm);
char *asctime(const struct tm *tm); char *ctime(const time_t *t);
#endif
