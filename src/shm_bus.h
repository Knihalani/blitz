#ifndef BLITZ_SHM_BUS_H
#define BLITZ_SHM_BUS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sched.h>
#ifdef __linux__
#include <sys/syscall.h>
#include <linux/futex.h>
#endif

/* =========================================================================
 * Frontier 4: Sub-Microsecond Lock-Free Shared-Memory SPSC Agent Bus
 * Uses /dev/shm mmap + acquire/release atomics + spin-then-futex wait.
 * Eliminates socket/pipe/exec syscalls on warm local agent calls!
 * ========================================================================= */

#define BLITZ_BUS_MAGIC    0x424C5A42U /* "BLZB" */
#define BLITZ_BUS_REQ_CAP  4096
#define BLITZ_BUS_RESP_CAP (120 * 1024)

typedef struct __attribute__((aligned(64))) {
    uint32_t magic;
    uint32_t req_seq;
    uint32_t resp_seq;
    int32_t  resp_rc;
    uint32_t resp_len;
    uint32_t req_len;
    char     pad[40];
    char     req_buf[BLITZ_BUS_REQ_CAP];
    char     resp_buf[BLITZ_BUS_RESP_CAP];
} BlitzShmBus;

static inline void bus_futex_wait(uint32_t *addr, uint32_t expected) {
    /* Spin briefly (~2000 pauses = ~10us) for sub-microsecond hot latency before kernel sleep */
    for (int s = 0; s < 2000; s++) {
        if (__atomic_load_n(addr, __ATOMIC_ACQUIRE) != expected) return;
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#endif
    }
#ifdef __linux__
    (void)syscall(__NR_futex, addr, FUTEX_WAIT, expected, NULL, NULL, 0);
#else
    sched_yield();
    usleep(50);
#endif
}

static inline void bus_futex_wake(uint32_t *addr) {
#ifdef __linux__
    (void)syscall(__NR_futex, addr, FUTEX_WAKE, 1, NULL, NULL, 0);
#else
    (void)addr;
#endif
}

static inline BlitzShmBus *blitz_bus_open(const char *name, bool create) {
    char path[256];
    const char *dir = (access("/dev/shm", W_OK) == 0) ? "/dev/shm" : "/tmp";
    snprintf(path, sizeof(path), "%s/blitz-bus-%u-%s.shm", dir, getuid(), name);
    int flags = O_RDWR | (create ? O_CREAT : 0);
    int fd = open(path, flags, 0600);
    if (fd < 0) return NULL;
    if (create && ftruncate(fd, (off_t)sizeof(BlitzShmBus)) != 0) {
        close(fd);
        return NULL;
    }
    void *m = mmap(NULL, sizeof(BlitzShmBus), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return NULL;
    BlitzShmBus *bus = (BlitzShmBus *)m;
    if (create) {
        memset(bus, 0, sizeof(*bus));
        __atomic_store_n(&bus->magic, BLITZ_BUS_MAGIC, __ATOMIC_RELEASE);
    } else if (__atomic_load_n(&bus->magic, __ATOMIC_ACQUIRE) != BLITZ_BUS_MAGIC) {
        munmap(bus, sizeof(BlitzShmBus));
        return NULL;
    }
    return bus;
}

static inline void blitz_bus_close(BlitzShmBus *bus) {
    if (bus) munmap(bus, sizeof(BlitzShmBus));
}

#endif /* BLITZ_SHM_BUS_H */
