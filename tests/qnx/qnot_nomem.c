/* SPDX-License-Identifier: Apache-2.0 */
/*
 * qnot-nomem.so: makes memory allocations of a program fail, for tests.
 *
 *   LD_PRELOAD=qnot-nomem.so qnotd ... &
 *   echo 20 > /tmp/nomem       from now on, one of 20 allocations fails
 *   echo 0 > /tmp/nomem        none fails; prints how many did
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static atomic_uint g_rate, g_failed, g_total, g_random = 1;

static bool fails(void)
{
    unsigned rate = atomic_load(&g_rate);
    if (rate == 0)
        return false;
    atomic_fetch_add(&g_total, 1);
    /* Random: with a counter, the same allocation of a sequence could fail
     * every time, and others never. */
    unsigned x = atomic_fetch_add(&g_random, 0x9e3779b9u);
    x = (x ^ x >> 16) * 0x45d9f3bu;
    x = (x ^ x >> 16) * 0x45d9f3bu;
    if ((x ^ x >> 16) % rate != 0)
        return false;
    atomic_fetch_add(&g_failed, 1);
    errno = ENOMEM;
    return true;
}

/* The next definition of a function, that of the C library. */
#define NEXT(name)                                                      \
    static __typeof__(&name) next;                                      \
    if (!next)                                                          \
        next = (__typeof__(&name))dlsym(RTLD_NEXT, #name)

void *malloc(size_t size)
{
    NEXT(malloc);
    return fails() ? NULL : next(size);
}

void *calloc(size_t n, size_t size)
{
    NEXT(calloc);
    return fails() ? NULL : next(n, size);
}

void *realloc(void *old, size_t size)
{
    NEXT(realloc);
    return fails() ? NULL : next(old, size);
}

char *strdup(const char *s)
{
    size_t len = strlen(s) + 1;
    char *copy = malloc(len);
    return copy ? memcpy(copy, s, len) : NULL;
}

static void *control(void *arg)
{
    (void)arg;
    for (;;) {
        char text[16] = "";
        int fd = open("/dev/shmem/nomem", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            ssize_t n = read(fd, text, sizeof text - 1);
            close(fd);
            unsigned rate = n > 0 ? (unsigned)strtoul(text, NULL, 10) : 0;
            /* n is 0 while the shell writes the file */
            if (n > 0 && atomic_exchange(&g_rate, rate) != rate && rate == 0)
                dprintf(2, "nomem: %u of %u allocations failed\n",
                        atomic_load(&g_failed), atomic_load(&g_total));
        }
        usleep(100000);
    }
    return NULL;
}

__attribute__((constructor)) static void start(void)
{
    pthread_t th;
    sigset_t all, old;

    sigfillset(&all);                   /* signals are for the program */
    pthread_sigmask(SIG_SETMASK, &all, &old);
    if (pthread_create(&th, NULL, control, NULL) == 0)
        pthread_detach(th);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
}
