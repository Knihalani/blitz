#ifndef BLITZ_IOURING_MINI_H
#define BLITZ_IOURING_MINI_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <unistd.h>
#include <sys/syscall.h>

#if defined(__linux__) && defined(__NR_io_uring_setup) && defined(__NR_io_uring_enter)
#include <linux/io_uring.h>
#include <sys/mman.h>
#include <string.h>

typedef struct {
    int       ring_fd;
    void     *sq_ptr;
    size_t    sq_sz;
    void     *cq_ptr;
    size_t    cq_sz;
    struct io_uring_sqe *sqes;
    size_t    sqes_sz;
    uint32_t *sq_head;
    uint32_t *sq_tail;
    uint32_t *sq_mask;
    uint32_t *sq_array;
    uint32_t *cq_head;
    uint32_t *cq_tail;
    uint32_t *cq_mask;
    struct io_uring_cqe *cqes;
    bool      available;
} BlitzIoRing;

static inline bool blitz_ioring_init(BlitzIoRing *r, uint32_t entries) {
    memset(r, 0, sizeof(*r));
    r->ring_fd = -1;
    struct io_uring_params p;
    memset(&p, 0, sizeof(p));
    int fd = (int)syscall(__NR_io_uring_setup, entries, &p);
    if (fd < 0) return false;
    r->ring_fd = fd;
    r->sq_sz = p.sq_off.array + p.sq_entries * sizeof(uint32_t);
    r->cq_sz = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
    r->sq_ptr = mmap(NULL, r->sq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQ_RING);
    r->cq_ptr = mmap(NULL, r->cq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_CQ_RING);
    r->sqes_sz = p.sq_entries * sizeof(struct io_uring_sqe);
    r->sqes = (struct io_uring_sqe *)mmap(NULL, r->sqes_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES);
    if (r->sq_ptr == MAP_FAILED || r->cq_ptr == MAP_FAILED || r->sqes == MAP_FAILED) {
        if (r->sq_ptr && r->sq_ptr != MAP_FAILED) munmap(r->sq_ptr, r->sq_sz);
        if (r->cq_ptr && r->cq_ptr != MAP_FAILED) munmap(r->cq_ptr, r->cq_sz);
        if (r->sqes && r->sqes != MAP_FAILED) munmap(r->sqes, r->sqes_sz);
        close(fd);
        r->ring_fd = -1;
        return false;
    }
    r->sq_head  = (uint32_t *)((uint8_t *)r->sq_ptr + p.sq_off.head);
    r->sq_tail  = (uint32_t *)((uint8_t *)r->sq_ptr + p.sq_off.tail);
    r->sq_mask  = (uint32_t *)((uint8_t *)r->sq_ptr + p.sq_off.ring_mask);
    r->sq_array = (uint32_t *)((uint8_t *)r->sq_ptr + p.sq_off.array);
    r->cq_head  = (uint32_t *)((uint8_t *)r->cq_ptr + p.cq_off.head);
    r->cq_tail  = (uint32_t *)((uint8_t *)r->cq_ptr + p.cq_off.tail);
    r->cq_mask  = (uint32_t *)((uint8_t *)r->cq_ptr + p.cq_off.ring_mask);
    r->cqes     = (struct io_uring_cqe *)((uint8_t *)r->cq_ptr + p.cq_off.cqes);
    r->available = true;
    return true;
}

static inline void blitz_ioring_close(BlitzIoRing *r) {
    if (!r || !r->available) return;
    munmap(r->sqes, r->sqes_sz);
    munmap(r->cq_ptr, r->cq_sz);
    munmap(r->sq_ptr, r->sq_sz);
    close(r->ring_fd);
    r->available = false;
    r->ring_fd = -1;
}

/* Batch-read N open file descriptors in a single io_uring_enter syscall (or pread fallback) */
static inline void blitz_ioring_read_batch(BlitzIoRing *r, const int *fds, void **bufs,
                                           const size_t *lens, ssize_t *res_out, int n) {
    if (!r || !r->available || n <= 0) {
        for (int i = 0; i < n; i++) res_out[i] = pread(fds[i], bufs[i], lens[i], 0);
        return;
    }
    uint32_t tail = *r->sq_tail;
    uint32_t mask = *r->sq_mask;
    for (int i = 0; i < n; i++) {
        uint32_t idx = tail & mask;
        struct io_uring_sqe *sqe = &r->sqes[idx];
        memset(sqe, 0, sizeof(*sqe));
        sqe->opcode = IORING_OP_READ;
        sqe->fd = fds[i];
        sqe->addr = (uint64_t)(uintptr_t)bufs[i];
        sqe->len = (uint32_t)lens[i];
        sqe->off = 0;
        sqe->user_data = (uint64_t)i;
        r->sq_array[idx] = idx;
        tail++;
    }
    __atomic_store_n(r->sq_tail, tail, __ATOMIC_RELEASE);
    (void)syscall(__NR_io_uring_enter, r->ring_fd, (uint32_t)n, (uint32_t)n, IORING_ENTER_GETEVENTS, NULL, 0);
    uint32_t head = __atomic_load_n(r->cq_head, __ATOMIC_ACQUIRE);
    uint32_t cmask = *r->cq_mask;
    for (int k = 0; k < n; k++) {
        struct io_uring_cqe *cqe = &r->cqes[head & cmask];
        int i = (int)cqe->user_data;
        if (i >= 0 && i < n) res_out[i] = (ssize_t)cqe->res;
        head++;
    }
    __atomic_store_n(r->cq_head, head, __ATOMIC_RELEASE);
}

#else

typedef struct { bool available; } BlitzIoRing;
static inline bool blitz_ioring_init(BlitzIoRing *r, uint32_t entries) { (void)entries; r->available = false; return false; }
static inline void blitz_ioring_close(BlitzIoRing *r) { (void)r; }
static inline void blitz_ioring_read_batch(BlitzIoRing *r, const int *fds, void **bufs,
                                           const size_t *lens, ssize_t *res_out, int n) {
    (void)r;
    for (int i = 0; i < n; i++) res_out[i] = pread(fds[i], bufs[i], lens[i], 0);
}

#endif

#endif /* BLITZ_IOURING_MINI_H */
