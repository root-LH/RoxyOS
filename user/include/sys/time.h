#ifndef _SYS_TIME_H
#define _SYS_TIME_H

#include <time.h>

struct timeval
{
    time_t tv_sec;
    long tv_usec;
};

struct timezone
{
    int tz_minuteswest;
    int tz_dsttime;
};

/*
 * The current time with millisecond steps: the RTC's seconds when first
 * called, then advanced by the timer, so it never goes backwards. tz is
 * filled with zeros (the clock has no time zone).
 */
int gettimeofday(struct timeval *tv, void *tz);

#endif
