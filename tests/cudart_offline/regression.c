// Adapted from bridge/regression.c and bridge/contention.c in Bambu-Scan-for-Mac
// v1.2.0 by TommyZihao and contributors. See packaging/S1_HELPER_NOTICE.txt.
#include "test.h"
#include "cudart_unixlib.h"

#include <dlfcn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <time.h>

enum {
    STREAMS = 3, WORKERS = STREAMS + 2, REQUESTS = 256,
    ROUNDS = 24, BURST = 8, WAIT_US = 6000,
    BATCHES = 12, IPC_REPS = 500, CACHE_REPS = 50000
};

typedef int (*entry)(void *);
static const entry *api;
static bool timing;
static atomic_uint ready, burst_started, query_ready;
static atomic_bool start;

static const struct {
    uint32_t status;
    int cuda_error;
} outcomes[] = {
    { BS_OK, 0 },
    { BS_ERR_INVALID_ARGUMENT, 1 },
    { BS_ERR_OUT_OF_MEMORY, 2 },
    { BS_ERR_NOT_FOUND, 600 },
    { BS_ERR_NOT_SUPPORTED, 801 },
    { BS_ERR_UNSUPPORTED_PTX, 98 },
    { BS_ERR_COMPILE_FAILED, 98 },
    { BS_ERR_IO, 999 }
};
enum { OUTCOMES = sizeof outcomes / sizeof outcomes[0] };

static const BsInitResp profile = {
    .total_unified_mem_bytes = 4096,
    .free_unified_mem_bytes = 2048,
    .max_threadgroup_mem_bytes = 16384,
    .max_threads_per_threadgroup = 512,
    .simd_width = 32,
    .supports_metal3 = 1,
    .gpu_core_count = 8,
    .device_name = "offline-bridge-test"
};

static BsMsgHeader receive_request(int fd) {
    static uint64_t serial;
    BsMsgHeader h;
    CHECK(bs_ipc_read_exact(fd, &h, sizeof h) == 0);
    CHECK(h.magic == BAMBUSCAN_PROTOCOL_MAGIC && h.version == BAMBUSCAN_PROTOCOL_VERSION);
    CHECK(h.request_id == ++serial && !h.flags && !h.status);
    if (h.cmd == BS_CMD_INIT || h.cmd == BS_CMD_DEVICE_SYNC) CHECK(h.payload_size == 0);
    return h;
}

static uint64_t read_stream(int fd, BsMsgHeader h) {
    BsStreamOpReq req;
    CHECK(h.cmd == BS_CMD_STREAM_SYNC && h.payload_size == sizeof req);
    CHECK(bs_ipc_read_exact(fd, &req, sizeof req) == 0);
    return req.stream_id;
}

static void respond(int fd, BsMsgHeader h, uint32_t status) {
    h.status = status;
    h.payload_size = h.cmd == BS_CMD_INIT && status == BS_OK ? sizeof profile : 0;
    CHECK(bs_ipc_write_full(fd, &h, sizeof h) == 0);
    if (h.payload_size) {
        BsInitResp reply = profile;
        if (h.request_id > 2) reply.free_unified_mem_bytes = 1024;
        CHECK(bs_ipc_write_full(fd, &reply, sizeof reply) == 0);
    }
}

static void serve_workers(int fd) {
    unsigned devices = 0, queries = 0, per_stream[STREAMS] = {0};
    for (unsigned i = 0; i < WORKERS * REQUESTS; ++i) {
        BsMsgHeader h = receive_request(fd);
        uint32_t status = BS_OK;
        if (h.cmd == BS_CMD_INIT) {
            ++queries;
        } else if (h.cmd == BS_CMD_DEVICE_SYNC) {
            status = outcomes[devices++ % OUTCOMES].status;
        } else {
            uint64_t tag = read_stream(fd, h);
            unsigned slot = tag >> 32;
            uint32_t seq = (uint32_t)tag;
            CHECK(slot >= 1 && slot <= STREAMS);
            CHECK(seq == per_stream[slot - 1]++);
            status = outcomes[(slot + seq) % OUTCOMES].status;
        }
        respond(fd, h, status);
    }
    CHECK(devices == REQUESTS && queries == REQUESTS);
    for (unsigned i = 0; i < STREAMS; ++i) CHECK(per_stream[i] == REQUESTS);
}

static void serve_burst(int fd, unsigned round) {
    unsigned syncs = 0, queries = 0;
    for (unsigned i = 0; i < BURST + 1; ++i) {
        BsMsgHeader h = receive_request(fd);
        if (h.cmd == BS_CMD_INIT) {
            CHECK(syncs > 0);
            ++queries;
        } else {
            if (round % 2) CHECK(h.cmd == BS_CMD_DEVICE_SYNC);
            else CHECK(read_stream(fd, h) == 17);
            if (++syncs == 1) {
                // Keep the first sync in flight until both callers are ready.
                atomic_store(&burst_started, round);
                while (atomic_load(&query_ready) < round) usleep(50);
            }
            usleep(WAIT_US);
        }
        respond(fd, h, BS_OK);
    }
    CHECK(syncs == BURST && queries == 1);
}

static void *service(void *unused) {
    (void)unused;
    int fd = accept(listener, NULL, NULL);
    CHECK(fd >= 0);
    // Fail the first initialization and the first memory refresh.
    for (int i = 0; i < 4; ++i) {
        BsMsgHeader h = receive_request(fd);
        CHECK(h.cmd == BS_CMD_INIT);
        respond(fd, h, i % 2 ? BS_OK : BS_ERR_IO);
    }
    serve_workers(fd);
    for (unsigned round = 1; round <= ROUNDS; ++round) serve_burst(fd, round);

    unsigned devices = 0, streams = 0, queries = 0;
    BsMsgHeader h = receive_request(fd);
    while (h.cmd != BS_CMD_CLIENT_RESET) {
        if (h.cmd == BS_CMD_INIT) ++queries;
        else if (h.cmd == BS_CMD_DEVICE_SYNC) ++devices;
        else {
            CHECK(read_stream(fd, h) == 17);
            ++streams;
        }
        respond(fd, h, BS_OK);
        h = receive_request(fd);
    }
    unsigned samples = timing ? (BATCHES + 1) * IPC_REPS : 0;
    CHECK(queries == samples && streams == samples);
    CHECK(devices == samples + 1);  // Shutdown flushes the device before reset.
    BsClientResetReq reset;
    CHECK(h.payload_size == sizeof reset);
    CHECK(bs_ipc_read_exact(fd, &reset, sizeof reset) == 0);
    CHECK(reset.reset_modules == 1 && reset.reserved == 0);
    respond(fd, h, BS_OK);
    expect_eof(fd);
    return NULL;
}

static void init_client(int expected) {
    CudartInitArgs a = { .cuda_err = -1 };
    CHECK(api[CUDART_UNIX_INIT](&a) == 0 && a.cuda_err == expected);
    if (expected) return;
    CHECK(a.total_global_mem == 4096 && a.free_global_mem == 2048);
    CHECK(a.mp_count == 8 && a.simd_width == 32 && a.supports_metal3 == 1);
    CHECK(a.max_threads_per_block == 512 && a.max_threadgroup_mem == 16384);
    CHECK(strcmp(a.device_name, profile.device_name) == 0);
}

static void memory_info(uint64_t expected) {
    CudartMemInfoArgs a = { .cuda_err = -1 };
    CHECK(api[CUDART_UNIX_MEM_INFO](&a) == 0);
    CHECK(a.cuda_err == 0 && a.free_bytes == expected && a.total_bytes == 4096);
}

static void sync_check(int method, uint64_t stream, int expected) {
    CudartStreamArgs a = { .stream_handle = stream, .cuda_err = -1 };
    CHECK(api[method](&a) == 0);
    CHECK(a.cuda_err == expected && a.stream_handle == stream);
}

static void *worker(void *arg) {
    unsigned id = *(unsigned *)arg;
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&start)) usleep(50);
    for (unsigned i = 0; i < REQUESTS; ++i) {
        if (id == 0) {
            sync_check(CUDART_UNIX_DEVICE_SYNC, 0, outcomes[i % OUTCOMES].cuda_error);
        } else if (id <= STREAMS) {
            uint64_t tag = ((uint64_t)id << 32) | i;
            sync_check(CUDART_UNIX_STREAM_SYNC, tag, outcomes[(id + i) % OUTCOMES].cuda_error);
        } else {
            memory_info(1024);
        }
    }
    return NULL;
}

static void check_concurrent(void) {
    pthread_t threads[WORKERS];
    unsigned ids[WORKERS];
    for (unsigned i = 0; i < WORKERS; ++i) {
        ids[i] = i;
        CHECK(pthread_create(&threads[i], NULL, worker, &ids[i]) == 0);
    }
    while (atomic_load(&ready) < WORKERS) usleep(50);
    atomic_store(&start, true);
    for (unsigned i = 0; i < WORKERS; ++i) CHECK(pthread_join(threads[i], NULL) == 0);
}

static uint64_t now_ns(void) {
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

struct burst {
    int method;
    double elapsed_ms;
};

static void *synchronize(void *arg) {
    struct burst *burst = arg;
    uint64_t stream = burst->method == CUDART_UNIX_STREAM_SYNC ? 17 : 0;
    uint64_t before = now_ns();
    for (int i = 0; i < BURST; ++i) sync_check(burst->method, stream, 0);
    burst->elapsed_ms = (now_ns() - before) / 1e6;
    return NULL;
}

static void check_contention(void) {
    if (timing) puts("sync,round,query_ms,burst_ms");
    for (unsigned round = 1; round <= ROUNDS; ++round) {
        bool device = round % 2;
        struct burst burst = { .method = device ? CUDART_UNIX_DEVICE_SYNC : CUDART_UNIX_STREAM_SYNC };
        pthread_t thread;
        CHECK(pthread_create(&thread, NULL, synchronize, &burst) == 0);
        while (atomic_load(&burst_started) < round) usleep(50);
        atomic_store(&query_ready, round);
        uint64_t before = now_ns();
        memory_info(1024);
        double elapsed_ms = (now_ns() - before) / 1e6;
        CHECK(pthread_join(thread, NULL) == 0);
        if (timing) {
            printf("%s,%u,%.4f,%.4f\n", device ? "device" : "stream", round,
                   elapsed_ms, burst.elapsed_ms);
        }
    }
}

static void time_uncontended(void) {
    const char *names[] = {"init_cached", "device", "stream", "memory"};
    puts("operation,batch,count,ns_per_call");
    // Warm up in batch zero and rotate the starting operation in each batch.
    for (int batch = 0; batch <= BATCHES; ++batch) {
        for (int offset = 0; offset < 4; ++offset) {
            int op = (batch + offset) % 4;
            int count = op ? IPC_REPS : CACHE_REPS;
            uint64_t before = now_ns();
            for (int i = 0; i < count; ++i) {
                switch (op) {
                    case 0: init_client(0); break;
                    case 1: sync_check(CUDART_UNIX_DEVICE_SYNC, 0, 0); break;
                    case 2: sync_check(CUDART_UNIX_STREAM_SYNC, 17, 0); break;
                    case 3: memory_info(1024); break;
                }
            }
            double elapsed = now_ns() - before;
            if (batch) printf("%s,%d,%d,%.3f\n", names[op], batch, count, elapsed / count);
        }
    }
}

int main(int argc, char **argv) {
    timing = argc == 2 && strcmp(argv[1], "--timing") == 0;
    CHECK(argc == 1 || timing);
    start_listener();
    void *library = dlopen("./cudart64_12.so", RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        fprintf(stderr, "%s\n", dlerror());
        return EXIT_FAILURE;
    }
    api = dlsym(library, "__wine_unix_call_funcs");
    CHECK(api);
    for (int i = 0; i <= CUDART_UNIX_ARRAY_GET_INFO; ++i) CHECK(api[i]);

    pthread_t server;
    CHECK(pthread_create(&server, NULL, service, NULL) == 0);
    init_client(3);
    init_client(0);
    init_client(0);       // Cached initialization consumes no request.
    memory_info(2048);    // Use cached memory on a transient failure.
    memory_info(1024);
    check_concurrent();
    puts("PASS CUDA initialization, memory fallback and concurrent status mapping");
    check_contention();
    if (timing) time_uncontended();
    CHECK(api[CUDART_UNIX_SHUTDOWN](NULL) == 0);
    CHECK(pthread_join(server, NULL) == 0);
    stop_listener();
    CHECK(dlclose(library) == 0);
    puts("PASS CUDA device and stream lock contention and shutdown");
    return 0;
}
