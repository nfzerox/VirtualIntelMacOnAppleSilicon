// Host driver for Monitor/x87_trig.h. Reads "m e cos" lines (m hex, e unbiased) and prints
// "ok neg mag_hi mag_lo" or "fallback". Tests/test-x87-trig.py checks the results.
#include <stdio.h>
#include <stdlib.h>
#include "../Monitor/x87_trig.h"

int main(void) {
    char line[256];
    while (fgets(line, sizeof line, stdin)) {
        unsigned long long m;
        int e, want;
        if (sscanf(line, "%llx %d %d", &m, &e, &want) != 3)
            return 2;
        trig_u128 mag;
        bool neg;
        if (x87_trig_q127(m, e, want != 0, &mag, &neg))
            printf("ok %d %016llx %016llx\n", neg, (unsigned long long)(mag >> 64), (unsigned long long)mag);
        else
            printf("fallback\n");
    }
    return 0;
}
