/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Sets the clock from the PL031 clock of the QEMU board "virt", which startup
 * does not read. Without it, an aarch64le lab node starts in 1970, and accepts
 * no certificate. Needs root.
 */
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <time.h>

#define PL031_BASE 0x09010000u          /* of QEMU virt */

int main(void)
{
    volatile uint32_t *rtc = mmap_device_memory(NULL, 4096, PROT_READ | PROT_NOCACHE,
                                                0, PL031_BASE);
    if (rtc == MAP_FAILED) {
        perror("qnot-rtc: mmap_device_memory");
        return 1;
    }
    struct timespec ts = { .tv_sec = (time_t)rtc[0] };   /* RTCDR: seconds */
    if (ts.tv_sec < 1000000000 || clock_settime(CLOCK_REALTIME, &ts) != 0) {
        perror("qnot-rtc: no time from the PL031");
        return 1;
    }
    return 0;
}
