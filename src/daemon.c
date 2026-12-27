#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "daemon.h"
#include "index.h"
#include "simd.h"
#include "symbols.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/mman.h>
#ifdef __linux__
#include <sys/epoll.h>
#include <sys/inotify.h>
#endif
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <limits.h>

#ifdef __linux__
#define MAX_WATCHES 32768
#define MAX_CLIENTS 64
#define IDLE_TIMEOUT_MS (30 * 60 * 1000) /* 30 minutes */

typedef struct {
    int   wd;
    char *rel_dir; /* "" for root, else "src/foo" */
} WatchEntry;

typedef struct {
    char root[PATH_MAX];
    uint64_t root_hash;
    char idx_path[256];
    char delta_path[256];
    char sock_path[256];

    int ifd;
    int sfd;
    int epfd;

    WatchEntry *watches;
    size_t watch_cnt;
    size_t watch_cap;

    void *base_map;
    size_t base_size;
    BlitzHeader *hdr;
    const FileEntry *files;
    const char *paths;
    uint64_t *tombstones;

    void *delta_map;
    size_t delta_size;
    DeltaRegion *delta;
    uint8_t *delta_arena;

    int clients[MAX_CLIENTS];
    int num_clients;
    bool running;
} DaemonState;

static void daemon_add_watch_recursive(DaemonState *ds, const char *rel) {
    if (ds->watch_cnt >= MAX_WATCHES) return;
    char full[PATH_MAX * 2];
    int fn = rel[0] ? snprintf(full, sizeof(full), "%s/%s", ds->root, rel)
                    : snprintf(full, sizeof(full), "%s", ds->root);
    if (fn < 0 || (size_t)fn >= sizeof(full)) return;

    uint32_t mask = IN_CLOSE_WRITE | IN_MODIFY | IN_MOVED_TO | IN_MOVED_FROM |
                    IN_CREATE | IN_DELETE | IN_DELETE_SELF | IN_ATTRIB;
    int wd = inotify_add_watch(ds->ifd, full, mask);
    if (wd < 0) return;

    if (ds->watch_cnt >= ds->watch_cap) {
        ds->watch_cap = ds->watch_cap ? ds->watch_cap * 2 : 256;
        ds->watches = (WatchEntry *)realloc(ds->watches, ds->watch_cap * sizeof(WatchEntry));
    }
    ds->watches[ds->watch_cnt].wd = wd;
    ds->watches[ds->watch_cnt].rel_dir = strdup(rel);
    ds->watch_cnt++;

    DIR *d = opendir(full);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        if (name[0] == '.') continue;
        if (blitz_is_ignored_name(name, true)) continue;
        bool is_dir = (de->d_type == DT_DIR);
        if (de->d_type == DT_UNKNOWN) {
            char sub[PATH_MAX * 2 + 260];
            int sn = snprintf(sub, sizeof(sub), "%s/%s", full, name);
            struct stat st;
            if (sn > 0 && (size_t)sn < sizeof(sub) && lstat(sub, &st) == 0 && S_ISDIR(st.st_mode)) is_dir = true;
        }
        if (is_dir) {
            char child[PATH_MAX];
            int cn = rel[0] ? snprintf(child, sizeof(child), "%s/%s", rel, name)
                            : snprintf(child, sizeof(child), "%s", name);
            if (cn > 0 && (size_t)cn < sizeof(child)) daemon_add_watch_recursive(ds, child);
        }
    }
    closedir(d);
}

static const char *daemon_wd_to_rel(const DaemonState *ds, int wd) {
    for (size_t i = 0; i < ds->watch_cnt; i++) {
        if (ds->watches[i].wd == wd) return ds->watches[i].rel_dir;
    }
    return NULL;
}

static bool daemon_map_base(DaemonState *ds) {
    int fd = open(ds->idx_path, O_RDWR);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(BlitzHeader)) {
        close(fd);
        return false;
    }
    void *m = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return false;

    if (ds->base_map && ds->base_map != MAP_FAILED) munmap(ds->base_map, ds->base_size);
    ds->base_map = m;
    ds->base_size = (size_t)st.st_size;
    ds->hdr = (BlitzHeader *)m;
    uint8_t *b = (uint8_t *)m;
    ds->files = (const FileEntry *)(b + ds->hdr->off_files);
    ds->paths = (const char *)(b + ds->hdr->off_paths);
    ds->tombstones = (uint64_t *)(b + ds->hdr->off_tombstones);
    return true;
}

static int32_t daemon_find_base_fid(const DaemonState *ds, const char *rel_path) {
    uint32_t lo = 0, hi = ds->hdr->num_files;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        int c = strcmp(ds->paths + ds->files[mid].path_off, rel_path);
        if (c == 0) return (int32_t)mid;
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return -1;
}

static void daemon_update_file(DaemonState *ds, const char *rel_path) {
    if (!ds->delta || !ds->hdr) return;

    char full[PATH_MAX * 2];
    int fn = snprintf(full, sizeof(full), "%s/%s", ds->root, rel_path);
    if (fn < 0 || (size_t)fn >= sizeof(full)) return;

    struct stat st;
    bool exists = (lstat(full, &st) == 0 && S_ISREG(st.st_mode));
    int32_t base_fid = daemon_find_base_fid(ds, rel_path);

    /* Read file content if it exists */
    uint8_t *buf = NULL;
    size_t sz = 0;
    if (exists && st.st_size <= (2 * 1024 * 1024)) {
        int fd = open(full, O_RDONLY);
        if (fd >= 0) {
            sz = (size_t)st.st_size;
            buf = (uint8_t *)malloc(sz + 64);
            if (buf) {
                size_t got = 0;
                while (got < sz) {
                    ssize_t r = read(fd, buf + got, sz - got);
                    if (r <= 0) break;
                    got += (size_t)r;
                }
                sz = got;
                memset(buf + sz, 0, 64);
                if (simd_is_binary(buf, sz)) {
                    free(buf);
                    buf = NULL;
                    exists = false; /* binary file */
                }
            }
            close(fd);
        } else {
            exists = false;
        }
    } else if (exists) {
        exists = false; /* too big for delta */
    }

    /* Check if we need compaction */
    if (ds->delta->count >= DELTA_MAX_FILES - 4 ||
        ds->delta->arena_used + align_up(sz + 32, 64) >= DELTA_ARENA_CAP - 4096) {
        free(buf);
        __atomic_store_n(&ds->delta->updating, 1, __ATOMIC_RELEASE);
        if (blitz_build_index(ds->root, true)) {
            daemon_map_base(ds);
            ds->delta->base_gen = ds->hdr->generation;
            ds->delta->count = 0;
            ds->delta->arena_used = 0;
            ds->delta->paths_used = 0;
            __atomic_fetch_add(&ds->delta->gen, 1, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&ds->delta->updating, 0, __ATOMIC_RELEASE);
        return;
    }

    __atomic_store_n(&ds->delta->updating, 1, __ATOMIC_RELEASE);

    /* Tombstone old base file_id if present */
    if (base_fid >= 0) {
        uint32_t fid = (uint32_t)base_fid;
        __atomic_fetch_or(&ds->tombstones[fid >> 6], 1ULL << (fid & 63), __ATOMIC_RELEASE);
    }

    /* Check if rel_path is already in delta */
    int existing_idx = -1;
    for (uint32_t i = 0; i < ds->delta->count; i++) {
        DeltaEntry *de = &ds->delta->entries[i];
        if (strcmp(ds->delta->paths + de->path_off, rel_path) == 0) {
            existing_idx = (int)i;
            break;
        }
    }

    size_t plen = strlen(rel_path);
    DeltaEntry *de = NULL;
    if (existing_idx >= 0) {
        de = &ds->delta->entries[existing_idx];
    } else if (ds->delta->count < DELTA_MAX_FILES && ds->delta->paths_used + plen + 1 < DELTA_PATH_CAP) {
        de = &ds->delta->entries[ds->delta->count++];
        de->path_off = ds->delta->paths_used;
        de->path_len = (uint16_t)plen;
        memcpy(ds->delta->paths + ds->delta->paths_used, rel_path, plen + 1);
        ds->delta->paths_used += (uint32_t)(plen + 1);
        const char *slash = strrchr(rel_path, '/');
        de->dir_len = slash ? (uint32_t)(slash - rel_path + 1) : 0;
        de->lang = blitz_detect_lang(rel_path, plen);
        de->base_fid = base_fid;
    }

    if (de) {
        if (!exists || !buf) {
            de->deleted = 1;
            de->size = 0;
        } else {
            uint32_t aoff = (uint32_t)align_up(ds->delta->arena_used, 64);
            memcpy(ds->delta_arena + aoff, buf, sz);
            memset(ds->delta_arena + aoff + sz, 0, 32);
            ds->delta->arena_used = aoff + (uint32_t)align_up(sz + 32, 64);
            de->deleted = 0;
            de->arena_off = aoff;
            de->size = (uint32_t)sz;
            de->mtime_sec = (uint32_t)st.st_mtim.tv_sec;
            de->mtime_nsec = (uint32_t)st.st_mtim.tv_nsec;
        }
    }

    __atomic_fetch_add(&ds->delta->gen, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&ds->delta->updating, 0, __ATOMIC_RELEASE);
    free(buf);
}

static void daemon_drain_inotify(DaemonState *ds) {
    char evbuf[16384] __attribute__((aligned(__alignof__(struct inotify_event))));
    while (1) {
        ssize_t len = read(ds->ifd, evbuf, sizeof(evbuf));
        if (len <= 0) break;
        const char *ptr = evbuf;
        while (ptr < evbuf + len) {
            const struct inotify_event *ev = (const struct inotify_event *)ptr;
            ptr += sizeof(struct inotify_event) + ev->len;
            if (ev->len == 0) continue;
            const char *name = ev->name;
            if (name[0] == '.') continue;
            const char *rel_dir = daemon_wd_to_rel(ds, ev->wd);
            if (!rel_dir) continue;

            char rel_path[PATH_MAX];
            if (rel_dir[0]) snprintf(rel_path, sizeof(rel_path), "%s/%s", rel_dir, name);
            else            snprintf(rel_path, sizeof(rel_path), "%s", name);

            if (ev->mask & IN_ISDIR) {
                if ((ev->mask & (IN_CREATE | IN_MOVED_TO)) && !blitz_is_ignored_name(name, true)) {
                    daemon_add_watch_recursive(ds, rel_path);
                }
            } else {
                if (!blitz_is_ignored_name(name, false)) {
                    daemon_update_file(ds, rel_path);
                }
            }
        }
    }
}

static void daemon_send_inotify_fd(int client_fd, int ifd) {
    char dummy = 'I';
    struct iovec iov = { .iov_base = &dummy, .iov_len = 1 };
    char cbuf[CMSG_SPACE(sizeof(int))];
    memset(cbuf, 0, sizeof(cbuf));
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &ifd, sizeof(int));

    (void)sendmsg(client_fd, &msg, MSG_NOSIGNAL);
}

int blitz_run_daemon(const char *root, uint64_t root_hash) {
    DaemonState ds;
    memset(&ds, 0, sizeof(ds));
    strncpy(ds.root, root, sizeof(ds.root) - 1);
    ds.root_hash = root_hash;
    blitz_shm_paths(root_hash, ds.idx_path, ds.delta_path, ds.sock_path);
    ds.running = true;

    signal(SIGPIPE, SIG_IGN);

    if (!daemon_map_base(&ds)) return 1;

    size_t dsize = sizeof(DeltaRegion) + DELTA_ARENA_CAP;
    int dfd = open(ds.delta_path, O_RDWR | O_CREAT, 0600);
    if (dfd < 0) return 1;
    if (ftruncate(dfd, (off_t)dsize) != 0) { close(dfd); return 1; }
    ds.delta_map = mmap(NULL, dsize, PROT_READ | PROT_WRITE, MAP_SHARED, dfd, 0);
    close(dfd);
    if (ds.delta_map == MAP_FAILED) return 1;
    ds.delta_size = dsize;
    ds.delta = (DeltaRegion *)ds.delta_map;
    ds.delta_arena = (uint8_t *)ds.delta_map + sizeof(DeltaRegion);
    ds.delta->daemon_pid = (uint32_t)getpid();
    ds.delta->base_gen = ds.hdr->generation;

    ds.ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ds.ifd < 0) return 1;
    daemon_add_watch_recursive(&ds, "");

    unlink(ds.sock_path);
    ds.sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (ds.sfd < 0) return 1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, ds.sock_path, sizeof(addr.sun_path) - 1);
    if (bind(ds.sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(ds.sfd);
        return 1;
    }
    listen(ds.sfd, 32);

    ds.epfd = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = ds.ifd;
    epoll_ctl(ds.epfd, EPOLL_CTL_ADD, ds.ifd, &ev);
    ev.data.fd = ds.sfd;
    epoll_ctl(ds.epfd, EPOLL_CTL_ADD, ds.sfd, &ev);

    struct epoll_event events[32];
    while (ds.running) {
        int n = epoll_wait(ds.epfd, events, 32, IDLE_TIMEOUT_MS);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break; /* idle timeout */
        struct stat rst;
        if (stat(ds.root, &rst) != 0) break; /* repo root deleted: exit cleanly */

        for (int i = 0; i < n; i++) {
            int fd = events[i].data.fd;
            if (fd == ds.ifd) {
                daemon_drain_inotify(&ds);
            } else if (fd == ds.sfd) {
                while (1) {
                    int cfd = accept4(ds.sfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (cfd < 0) break;
                    daemon_send_inotify_fd(cfd, ds.ifd);
                    struct epoll_event cev;
                    cev.events = EPOLLIN;
                    cev.data.fd = cfd;
                    epoll_ctl(ds.epfd, EPOLL_CTL_ADD, cfd, &cev);
                }
            } else {
                char cmd = 0;
                ssize_t r = read(fd, &cmd, 1);
                if (r <= 0) {
                    epoll_ctl(ds.epfd, EPOLL_CTL_DEL, fd, NULL);
                    close(fd);
                } else if (cmd == 'S') {
                    /* Synchronous freshness barrier: drain all pending inotify events right now */
                    daemon_drain_inotify(&ds);
                    char ok = 'K';
                    (void)write(fd, &ok, 1);
                } else if (cmd == 'Q') {
                    char ok = 'K';
                    (void)write(fd, &ok, 1);
                    ds.running = false;
                }
            }
        }
    }

    unlink(ds.sock_path);
    close(ds.sfd);
    close(ds.ifd);
    close(ds.epfd);
    for (size_t i = 0; i < ds.watch_cnt; i++) free(ds.watches[i].rel_dir);
    free(ds.watches);
    if (ds.base_map) munmap(ds.base_map, ds.base_size);
    if (ds.delta_map) munmap(ds.delta_map, ds.delta_size);
    return 0;
}

bool blitz_daemon_alive(uint64_t root_hash) {
    char sock_path[256];
    blitz_shm_paths(root_hash, NULL, NULL, sock_path);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return false;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    bool ok = (connect(s, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    close(s);
    return ok;
}

bool blitz_stop_daemon(uint64_t root_hash) {
    char sock_path[256];
    blitz_shm_paths(root_hash, NULL, NULL, sock_path);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return false;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(s);
        return false;
    }
    /* Read initial SCM_RIGHTS byte, then send 'Q' */
    char buf[16];
    struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)read(s, buf, sizeof(buf));
    char q = 'Q';
    (void)write(s, &q, 1);
    (void)read(s, buf, 1);
    close(s);
    return true;
}

void blitz_spawn_daemon(const char *root, uint64_t root_hash) {
    if (blitz_daemon_alive(root_hash)) return;

    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        /* Double-fork to fully detach from parent shell / job control */
        setsid();
        pid_t pid2 = fork();
        if (pid2 != 0) _exit(0);

        /* Close stdin/stdout/stderr and any inherited pipe FDs */
        for (int fd = 3; fd < 256; fd++) close(fd);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, 0);
            dup2(devnull, 1);
            dup2(devnull, 2);
            if (devnull > 2) close(devnull);
        }
        int rc = blitz_run_daemon(root, root_hash);
        _exit(rc);
    }
    /* Reap intermediate child immediately */
    int status = 0;
    waitpid(pid, &status, 0);

    /* Wait briefly (up to 15ms) for daemon socket to come online (1ms poll!) */
    for (int i = 0; i < 15; i++) {
        if (blitz_daemon_alive(root_hash)) break;
        usleep(1000);
    }
}
#else
/* Portable macOS / BSD fallback: index freshness is validated on open without Linux inotify */
int blitz_run_daemon(const char *root, uint64_t root_hash) {
    (void)root; (void)root_hash;
    return 0;
}
bool blitz_daemon_alive(uint64_t root_hash) {
    (void)root_hash;
    return false;
}
bool blitz_stop_daemon(uint64_t root_hash) {
    (void)root_hash;
    return false;
}
void blitz_spawn_daemon(const char *root, uint64_t root_hash) {
    (void)root; (void)root_hash;
}
#endif
