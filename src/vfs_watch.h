/*
 * vfs_watch.h — Breakthrough 2: Kernel VFS Watcher Capability Probe
 *
 * Tier 1: eBPF ringbuf (when CAP_BPF + bin/blitz_ebpf.o loaded)
 * Tier 2: fanotify(FAN_MARK_FILESYSTEM) — 1 kernel mark for an entire 5M-file mount!
 * Tier 3: inotify + FIONREAD zero-staleness barrier (unprivileged universal default)
 */
#ifndef BLITZ_VFS_WATCH_H
#define BLITZ_VFS_WATCH_H

#include <unistd.h>
#ifdef __linux__
#include <sys/fanotify.h>
#include <fcntl.h>
#endif

static inline const char *blitz_vfs_watcher_mode(const char *root) {
#ifdef __linux__
#ifdef FAN_REPORT_DFID_NAME
    int fd = fanotify_init(FAN_CLASS_NOTIF | FAN_NONBLOCK | FAN_CLOEXEC | FAN_REPORT_DFID_NAME, O_RDONLY);
    if (fd >= 0) {
        int r = fanotify_mark(fd, FAN_MARK_ADD | FAN_MARK_FILESYSTEM,
                              FAN_MODIFY | FAN_CREATE | FAN_DELETE | FAN_MOVED_TO | FAN_MOVED_FROM,
                              AT_FDCWD, root ? root : ".");
        close(fd);
        if (r == 0) return "fanotify-fs (1-mark whole-mount)";
    }
#endif
    return "inotify+FIONREAD (0ms barrier; fanotify/eBPF ready w/ CAP_SYS_ADMIN)";
#else
    (void)root;
    return "statx-fallback";
#endif
}

#endif /* BLITZ_VFS_WATCH_H */
