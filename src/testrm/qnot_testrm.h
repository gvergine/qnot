/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The devctl commands of qnot-testrm, one for each form that devctl() has.
 */
#ifndef QNOT_TESTRM_H
#define QNOT_TESTRM_H

#include <devctl.h>
#include <stdint.h>

#define TEST_BLOCK  8192

/* In: seq and data. Out: seq + 1 and every byte inverted, in reverse order.
 * The status that devctl() returns separately is the sum of the input bytes. */
struct test_block {
    uint32_t seq;
    uint8_t  data[TEST_BLOCK];
};

#define DCMD_QNOT_TEST   __DIOTF(_DCMD_MISC, 0x51, struct test_block)
#define DCMD_TEST_NONE   __DION(_DCMD_MISC, 0x53)       /* status 77 */
#define DCMD_TEST_TO     __DIOT(_DCMD_MISC, 0x54, struct test_block)
                                        /* status: sum of the input bytes */
#define DCMD_TEST_FROM   __DIOF(_DCMD_MISC, 0x55, struct test_block)
                                        /* seq 1, byte i is 3 * i */
#define DCMD_TEST_SHORT  __DIOTF(_DCMD_MISC, 0x56, struct test_block)
                                        /* as QNOT_TEST, but 100 bytes only */
#define DCMD_TEST_ANY    __DIO_RAW(_DCMD_MISC, 0x57, 0, DEVDIR_TOFROM)
                                        /* any size: every byte inverted */
#define DCMD_TEST_ERROR  __DIOTF(_DCMD_MISC, 0x58, uint32_t)
                                        /* fails with the errno value given */
#define DCMD_TEST_PRIO   __DION(_DCMD_MISC, 0x59)
                                        /* status: priority of the caller */

#endif /* QNOT_TESTRM_H */
