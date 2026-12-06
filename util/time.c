#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ipfs/util/time.h"

int ipfs_util_time_parse_RFC3339 (struct timespec *ts, char *s)
{
    char *r;
    struct tm tm;
    size_t len;

    if (!ts || !s)
        return 1;
    /* 30 = canonical RFC3339Nano "…Z"; 35 = the legacy "…Z00:00" form old
     * records carry (#11) */
    len = strlen(s);
    if (len != 30 && len != 35) {
        return 1;
    }
    memset(&tm, 0, sizeof(tm));
    r = strptime (s, "%Y-%m-%dT%H:%M:%S", &tm);
    if (!r || *r != '.') {
        return 2;
    }
    tm.tm_isdst = 0;
    ts->tv_sec = timegm(&tm);
    ts->tv_nsec = atoll(++r);
    return 0;
}

char *ipfs_util_time_format_RFC3339 (struct timespec *ts)
{
    /* RFC3339Nano with a bare Z — Go's time.Parse rejects a numeric offset
     * after "Z": the old "Z00:00" form failed kubo's IPNS validity check
     * ('extra text: "00:00"', #11). */
    char buf[32], *ret;

    ret = malloc(32);
    if (!ret) {
        return NULL;
    }

    if (strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S.", gmtime(&(ts->tv_sec))) != 20 ||
        snprintf(ret, 32, "%s%09ldZ", buf, (long)ts->tv_nsec) != 30) {
        free (ret);
        return NULL;
    }
    return ret;
}
