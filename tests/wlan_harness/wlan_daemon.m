#import <Foundation/Foundation.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "bambuscan_protocol.h"
#include "bambuscan_unix_ipc.h"
#include "bs_wlan.h"

static volatile sig_atomic_t g_running = 1;
static int g_listen_fd = -1;
static char g_sock_path[1024];

static void handle_sig(int sig) {
    (void)sig;
    g_running = 0;
    int lfd = g_listen_fd;
    g_listen_fd = -1;
    if (lfd >= 0) {
        shutdown(lfd, SHUT_RDWR);
        close(lfd);
    }
}

static void *client_thread(void *arg) {
    int cfd = (int)(intptr_t)arg;
    for (;;) {
        BsMsgHeader hdr;
        if (bs_ipc_read_exact(cfd, &hdr, sizeof(hdr)) != 0) {
            break;
        }
        if (hdr.magic != BAMBUSCAN_PROTOCOL_MAGIC || hdr.version != BAMBUSCAN_PROTOCOL_VERSION) {
            break;
        }
        if (hdr.payload_size > 16u * 1024u * 1024u) {
            break;
        }
        void *req_buf = NULL;
        if (hdr.payload_size > 0) {
            req_buf = malloc(hdr.payload_size);
            if (!req_buf) break;
            if (bs_ipc_read_exact(cfd, req_buf, hdr.payload_size) != 0) {
                free(req_buf);
                break;
            }
        }

        uint32_t status = BS_ERR_NOT_SUPPORTED;
        void *resp_buf = NULL;
        uint32_t resp_len = 0;

        if (hdr.cmd == BS_CMD_PING || hdr.cmd == BS_CMD_INIT) {
            status = BS_OK;
        } else {
            bs_wlan_handle_request(hdr.cmd, req_buf, hdr.payload_size,
                                   &status, &resp_buf, &resp_len);
        }
        free(req_buf);

        BsMsgHeader rhdr;
        memset(&rhdr, 0, sizeof(rhdr));
        rhdr.magic = BAMBUSCAN_PROTOCOL_MAGIC;
        rhdr.version = BAMBUSCAN_PROTOCOL_VERSION;
        rhdr.cmd = hdr.cmd;
        rhdr.status = status;
        rhdr.request_id = hdr.request_id;
        rhdr.payload_size = resp_len;

        int wrc = bs_ipc_write_full(cfd, &rhdr, sizeof(rhdr));
        if (wrc == 0 && resp_len > 0 && resp_buf != NULL) {
            wrc = bs_ipc_write_full(cfd, resp_buf, resp_len);
        }
        bs_wlan_free(resp_buf);
        if (wrc != 0) break;
    }
    close(cfd);
    return NULL;
}

int main(int argc, char **argv) {
    const char *sock_arg = NULL;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            sock_arg = argv[++i];
        } else if (argv[i][0] != '-') {
            sock_arg = argv[i];
        }
    }
    if (sock_arg && sock_arg[0]) {
        snprintf(g_sock_path, sizeof(g_sock_path), "%s", sock_arg);
    } else {
        bs_ipc_default_sock_path(g_sock_path, sizeof(g_sock_path));
    }

    bs_ipc_ensure_parent_dir(g_sock_path);
    unlink(g_sock_path);

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sig;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return 1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(g_sock_path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "socket path too long: %s\n", g_sock_path);
        close(fd);
        return 1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_sock_path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("bind");
        close(fd);
        return 1;
    }
    chmod(g_sock_path, 0600);
    if (listen(fd, 16) != 0) {
        perror("listen");
        close(fd);
        return 1;
    }
    g_listen_fd = fd;
    fprintf(stderr, "[wlan_daemon] listening on %s\n", g_sock_path);
    fflush(stderr);

    while (g_running) {
        int cfd = accept(fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, client_thread, (void *)(intptr_t)cfd) != 0) {
            close(cfd);
        }
        pthread_attr_destroy(&attr);
    }

    if (g_listen_fd >= 0) close(g_listen_fd);
    unlink(g_sock_path);
    return 0;
}
