#include "bambuscan_protocol.h"
#include "bambuscan_unix_ipc.h"
#include "bs_sr.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static volatile sig_atomic_t g_running = 1;
static char g_sock_path[1024] = {0};

static void on_sig(int) {
    g_running = 0;
}

static void *client_thread(void *arg) {
    int cfd = *static_cast<int *>(arg);
    free(arg);

    while (g_running) {
        BsMsgHeader hdr;
        if (bs_ipc_read_exact(cfd, &hdr, sizeof(hdr)) != 0) break;
        if (hdr.magic != BAMBUSCAN_PROTOCOL_MAGIC || hdr.version != BAMBUSCAN_PROTOCOL_VERSION) {
            break;
        }
        void *req = nullptr;
        if (hdr.payload_size > 0) {
            if (hdr.payload_size > 256u * 1024u * 1024u) break;
            req = malloc(hdr.payload_size);
            if (!req) break;
            if (bs_ipc_read_exact(cfd, req, hdr.payload_size) != 0) {
                free(req);
                break;
            }
        }

        uint32_t status = BS_ERR_NOT_SUPPORTED;
        void    *resp = nullptr;
        uint32_t resp_len = 0;

        if (hdr.cmd == BS_CMD_PING) {
            status = BS_OK;
        } else if (hdr.cmd == BS_CMD_INIT) {
            BsInitResp *ir = static_cast<BsInitResp *>(calloc(1, sizeof(BsInitResp)));
            if (ir) {
                snprintf(ir->device_name, sizeof(ir->device_name), "Apple Silicon Metal SR Test Server");
                ir->supports_metal3 = 1;
                resp = ir;
                resp_len = sizeof(BsInitResp);
                status = BS_OK;
            } else {
                status = BS_ERR_OUT_OF_MEMORY;
            }
        } else if (hdr.cmd == BS_CMD_SR_INIT ||
                   hdr.cmd == BS_CMD_SR_PROCESS ||
                   hdr.cmd == BS_CMD_SR_DESTROY) {
            bs_sr_handle_request(hdr.cmd, req, hdr.payload_size, &status, &resp, &resp_len);
        }

        free(req);

        BsMsgHeader rhdr{};
        rhdr.magic        = BAMBUSCAN_PROTOCOL_MAGIC;
        rhdr.version      = BAMBUSCAN_PROTOCOL_VERSION;
        rhdr.cmd          = hdr.cmd;
        rhdr.status       = status;
        rhdr.request_id   = hdr.request_id;
        rhdr.payload_size = resp_len;

        if (bs_ipc_write_full(cfd, &rhdr, sizeof(rhdr)) != 0 ||
            (resp_len > 0 && bs_ipc_write_full(cfd, resp, resp_len) != 0)) {
            free(resp);
            break;
        }
        free(resp);
    }

    close(cfd);
    return nullptr;
}

int main(int argc, char **argv) {
    bs_ipc_default_sock_path(g_sock_path, sizeof(g_sock_path));
    for (int i = 1; i + 1 < argc; ++i) {
        if (strcmp(argv[i], "--socket") == 0) {
            snprintf(g_sock_path, sizeof(g_sock_path), "%s", argv[i + 1]);
            ++i;
        }
    }

    struct sigaction sa{};
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Do NOT set SA_RESTART so SIGTERM/SIGINT wakes accept() */

    signal(SIGPIPE, SIG_IGN);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    bs_ipc_ensure_parent_dir(g_sock_path);
    unlink(g_sock_path);

    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0) {
        perror("socket");
        return 1;
    }

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (strlen(g_sock_path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "socket path too long: %s\n", g_sock_path);
        close(lfd);
        return 1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_sock_path);

    if (bind(lfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        perror("bind");
        close(lfd);
        return 1;
    }
    if (listen(lfd, 16) != 0) {
        perror("listen");
        close(lfd);
        unlink(g_sock_path);
        return 1;
    }

    fprintf(stdout, "sr_test_server listening on %s\n", g_sock_path);
    fflush(stdout);

    while (g_running) {
        int cfd = accept(lfd, nullptr, nullptr);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int *pfd = static_cast<int *>(malloc(sizeof(int)));
        if (!pfd) {
            close(cfd);
            continue;
        }
        *pfd = cfd;
        pthread_t th;
        if (pthread_create(&th, nullptr, client_thread, pfd) == 0) {
            pthread_detach(th);
        } else {
            close(cfd);
            free(pfd);
        }
    }

    close(lfd);
    unlink(g_sock_path);
    return 0;
}
