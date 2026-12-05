#include "ipfs/util/weeble.h"
#include <math.h>

double ipfs_weeble(double logical_ts, unsigned long long height) {
    if (height == 0)
        return 0.0;
    return floor(logical_ts / (double)height);
}

double ipfs_wobble(double logical_ts, unsigned long long height) {
    if (height == 0)
        return 0.0;
    return floor(fmod(logical_ts, (double)height));
}
