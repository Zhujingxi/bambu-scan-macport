/* Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
 * See packaging/S1_HELPER_NOTICE.txt. */
/* Optional timing build only. All events use the existing bridge mutex.
 * No pointers, arguments, kernel names or scan contents enter the trace. */
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>

enum {
    S1_START = 100, S1_LAUNCH, S1_GPU_COPY, S1_CPU_COPY, S1_ROWS, S1_NARROW,
    S1_LOCK, S1_BATCH_WAIT, S1_FULL, S1_END
};
typedef struct {
    uint64_t end_epoch_ns, duration_ns, units;
    uint32_t kind, error;
} S1Sample;
_Static_assert(sizeof(S1Sample) == 32, "unexpected record size");
static int s1_fd = -1;
static S1Sample s1_samples[256];
static unsigned s1_count;
static uint64_t s1_written, s1_last_flush;
#define S1_LIMIT (128ull * 1024 * 1024)

static inline uint64_t s1_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static void s1_flush(void) {
    if (s1_fd < 0 || !s1_count) return;
    size_t offset = 0, length = s1_count * sizeof(S1Sample);
    while (offset < length) {
        ssize_t n = write(s1_fd, (const char *)s1_samples + offset, length - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            close(s1_fd);
            s1_fd = -1;
            break;
        }
        offset += (size_t)n;
    }
    s1_written += offset;
    s1_count = 0;
    s1_last_flush = s1_now();
}

static inline void s1_log(uint32_t kind, uint64_t start, uint64_t units, uint32_t error) {
    if (s1_fd < 0) return;
    int saved = errno;
    uint64_t end = s1_now();
    if (s1_written + (s1_count + 1) * sizeof(S1Sample) >= S1_LIMIT) kind = S1_FULL;
    s1_samples[s1_count++] = (S1Sample){clock_gettime_nsec_np(CLOCK_REALTIME),
                                        start ? end - start : 0, units, kind, error};
    if (s1_count == 256 || end - s1_last_flush >= 2000000 || kind == S1_FULL) s1_flush();
    if (kind == S1_FULL && s1_fd >= 0) { close(s1_fd); s1_fd = -1; }
    errno = saved;
}

__attribute__((constructor)) static void s1_open(void) {
    const char *path = getenv("S1_BRIDGE_TRACE_DIR");
    if (!path || *path != '/') return;
    int dir = open(path, O_DIRECTORY | O_RDONLY | O_NOFOLLOW_ANY | O_CLOEXEC);
    if (dir < 0) return;
    struct stat st;
    if (!fstat(dir, &st) && st.st_uid == geteuid() && !(st.st_mode & 077)) {
        char name[64];
        snprintf(name, sizeof(name), "bridge-%d-%08x.s1trace", getpid(), arc4random());
        s1_fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    }
    close(dir);
    s1_log(S1_START, 0, 1, 0);
    s1_flush();
}

__attribute__((destructor)) static void s1_close(void) {
    if (s1_fd < 0) return;
    s1_log(S1_END, 0, 0, 0);
    s1_flush();
    if (s1_fd >= 0) { close(s1_fd); s1_fd = -1; }
}

// LOCK.units is a stable, coarse call-site code. Existing v1 records use 0.
// No symbol, pointer, thread ID, stream ID or argument is written to disk.
static inline unsigned s1_origin(const char *site) {
    if (!strcmp(site, "unix_init")) return 1;
    if (!strcmp(site, "unix_launch_kernel")) return 2;
    if (!strcmp(site, "unix_memcpy") || !strcmp(site, "unix_memcpy_2d")) return 3;
    if (!strcmp(site, "unix_stream_sync")) return 4;
    if (!strcmp(site, "unix_device_sync")) return 5;
    if (!strcmp(site, "unix_alloc") || !strcmp(site, "unix_free")) return 6;
    if (!strcmp(site, "unix_mem_info")) return 7;
    if (!strcmp(site, "unix_memset")) return 8;
    if (!strncmp(site, "unix_event_", 11)) return 9;
    return 10;
}

static inline int s1_acquire(pthread_mutex_t *lock, const char *site) {
    if (lock != &g_lock) return pthread_mutex_lock(lock);
    uint64_t start = s1_now();
    int result = pthread_mutex_lock(lock);
    if (!result && s1_now() - start >= 1000) s1_log(S1_LOCK, start, s1_origin(site), 0);
    return result;
}

static int s1_call(BsIpcClient *client, uint32_t cmd, const void *payload, uint32_t n,
                   uint32_t *status, void **resp, uint32_t *len, int *fd) {
    uint64_t units = 0;
    uint32_t kind = cmd;
    if (cmd == BS_CMD_LAUNCH_BATCH && payload && n >= sizeof(BsBatchHeader)) {
        const BsBatchHeader *b = (const BsBatchHeader *)payload;
        units = b->op_count;
        if (b->sync_after) kind = S1_BATCH_WAIT;
    }
    uint64_t start = s1_now();
    int result = bs_ipc_call(client, cmd, payload, n, status, resp, len, fd);
    s1_log(kind, start, units, result ? UINT32_MAX : (status ? *status : 0));
    return result;
}

/* The production copy helper is defined later in this translation unit. */
static inline size_t contiguous_2d_bytes(uintptr_t dst, uint64_t dpitch, uintptr_t src,
                                         uint64_t spitch, uint64_t width, uint64_t rows);

static inline void s1_rows(uint64_t start, const void *dst, const void *src,
                           uint64_t width, uint64_t rows, uint64_t dpitch, uint64_t spitch) {
    uint64_t bytes = width && rows <= SIZE_MAX / width ? width * rows : 0;
    size_t eligible = contiguous_2d_bytes((uintptr_t)dst, dpitch, (uintptr_t)src, spitch, width, rows);
    s1_log(eligible ? S1_NARROW : S1_ROWS, start, bytes, 0);
}

/* Defined after the upstream includes, for this translation unit only. */
#define pthread_mutex_lock(lock) s1_acquire((lock), __func__)
#define bs_ipc_call s1_call
