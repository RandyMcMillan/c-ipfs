#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "ipfs/util/time.h"

static int parse_ndigits(const char *s, int n) {
    int v = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        v = v * 10 + (s[i] - '0');
    }
    return v;
}

static int days_in_month(int year, int month) {
    static const int days[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0))
        return 29;
    return days[month - 1];
}

int ipfs_util_time_parse_RFC3339 (struct timespec *ts, char *s)
{
    struct tm tm;
    size_t len;

    if (!ts || !s)
        return 1;
    /* 30 = canonical RFC3339Nano "YYYY-MM-DDTHH:MM:SS.fffffffffZ";
     * 35 = the legacy "…Z00:00" form old records carry (#11).
     * Validate every field strictly: atoll() used to silently accept
     * non-digit fractions ("…12345678aZ") and negative nanoseconds, and
     * timegm() normalized impossible dates ("2026-02-30", hour 25). */
    len = strlen(s);
    if (len != 30 && len != 35)
        return 1;
    if (s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' ||
        s[16] != ':' || s[19] != '.' || s[29] != 'Z')
        return 2;
    if (len == 35 && memcmp(s + 30, "00:00", 5) != 0)
        return 2;

    int year = parse_ndigits(s, 4);
    int month = parse_ndigits(s + 5, 2);
    int day = parse_ndigits(s + 8, 2);
    int hour = parse_ndigits(s + 11, 2);
    int min = parse_ndigits(s + 14, 2);
    int sec = parse_ndigits(s + 17, 2);
    int nsec = parse_ndigits(s + 20, 9);
    if (year < 0 || month < 1 || month > 12 || day < 1 ||
        day > days_in_month(year, month) || hour < 0 || hour > 23 ||
        min < 0 || min > 59 || sec < 0 || sec > 59 || nsec < 0)
        return 2;

    memset(&tm, 0, sizeof(tm));
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = min;
    tm.tm_sec = sec;
    tm.tm_isdst = 0;
    time_t sec_epoch = timegm(&tm);
    if (sec_epoch == (time_t)-1)
        return 2;
    ts->tv_sec = sec_epoch;
    ts->tv_nsec = nsec;
    return 0;
}

char *ipfs_util_time_format_RFC3339 (struct timespec *ts)
{
    /* RFC3339Nano with a bare Z — Go's time.Parse rejects a numeric offset
     * after "Z": the old "Z00:00" form failed kubo's IPNS validity check
     * ('extra text: "00:00"', #11). */
    char buf[32], *ret;
    struct tm tm_utc;

    ret = malloc(32);
    if (!ret) {
        return NULL;
    }

    if (gmtime_r(&(ts->tv_sec), &tm_utc) == NULL ||
        strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S.", &tm_utc) != 20 ||
        snprintf(ret, 32, "%s%09ldZ", buf, (long)ts->tv_nsec) != 30) {
        free (ret);
        return NULL;
    }
    return ret;
}
