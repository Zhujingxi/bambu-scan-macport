#include "bs_wlan.h"
#include "bambuscan_protocol.h"
#include "bambuscan_unix_ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define BS_WLAN_MAX_PAYLOAD (16u * 1024u * 1024u)

static pthread_mutex_t g_srv_mu = PTHREAD_MUTEX_INITIALIZER;
static atomic_int      g_srv_running = 0;
static int             g_listen_fd = -1;
static pthread_t       g_accept_thread;
static int             g_has_accept_thread = 0;
static char            g_sock_path[1024];

static void bs_set_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

static void *bs_wlan_client_thread(void *arg) {
    int fd = (int)(intptr_t)arg;

    while (atomic_load(&g_srv_running)) {
        BsMsgHeader hdr;
        if (bs_ipc_read_exact(fd, &hdr, sizeof(hdr)) != 0) {
            break;
        }
        if (hdr.magic != BAMBUSCAN_PROTOCOL_MAGIC ||
            hdr.version != BAMBUSCAN_PROTOCOL_VERSION ||
            hdr.payload_size > BS_WLAN_MAX_PAYLOAD) {
            break;
        }

        uint8_t *payload = NULL;
        if (hdr.payload_size > 0) {
            payload = (uint8_t *)malloc(hdr.payload_size);
            if (!payload || bs_ipc_read_exact(fd, payload, hdr.payload_size) != 0) {
                free(payload);
                break;
            }
        }

        BsMsgHeader out_hdr;
        memset(&out_hdr, 0, sizeof(out_hdr));
        out_hdr.magic = BAMBUSCAN_PROTOCOL_MAGIC;
        out_hdr.version = BAMBUSCAN_PROTOCOL_VERSION;
        out_hdr.cmd = hdr.cmd;
        out_hdr.status = BS_ERR_NOT_SUPPORTED;
        out_hdr.request_id = hdr.request_id;
        out_hdr.payload_size = 0;

        void *out_payload = NULL;
        uint32_t out_len = 0;

        if (hdr.cmd == BS_CMD_PING) {
            out_hdr.status = BS_OK;
        } else if (hdr.cmd >= 80u && hdr.cmd < 90u) {
            uint32_t status = BS_ERR_NOT_SUPPORTED;
            bs_wlan_handle_request(hdr.cmd, payload, hdr.payload_size,
                                   &status, &out_payload, &out_len);
            out_hdr.status = status;
            out_hdr.payload_size = out_payload ? out_len : 0u;
        }

        free(payload);

        int wrc = bs_ipc_write_full(fd, &out_hdr, sizeof(out_hdr));
        if (wrc == 0 && out_payload && out_hdr.payload_size > 0) {
            wrc = bs_ipc_write_full(fd, out_payload, out_hdr.payload_size);
        }
        bs_wlan_free(out_payload);

        if (wrc != 0) {
            break;
        }
    }

    close(fd);
    return NULL;
}

static void *bs_wlan_accept_loop(void *arg) {
    (void)arg;

    while (atomic_load(&g_srv_running)) {
        pthread_mutex_lock(&g_srv_mu);
        int srv = g_listen_fd;
        pthread_mutex_unlock(&g_srv_mu);
        if (srv < 0) {
            break;
        }

        int cfd = accept(srv, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR && atomic_load(&g_srv_running)) {
                continue;
            }
            break;
        }

        if (!atomic_load(&g_srv_running)) {
            close(cfd);
            break;
        }

#ifdef SO_NOSIGPIPE
        int one = 1;
        (void)setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        bs_set_cloexec(cfd);

        pthread_t th;
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) != 0) {
            close(cfd);
            continue;
        }
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, bs_wlan_client_thread, (void *)(intptr_t)cfd) != 0) {
            close(cfd);
        }
        pthread_attr_destroy(&attr);
    }

    return NULL;
}

int bs_wlan_server_start(const char *sock_path) {
    struct sockaddr_un addr;
    if (!sock_path || !sock_path[0]) {
        errno = EINVAL;
        return -1;
    }
    if (strlen(sock_path) >= sizeof(addr.sun_path) ||
        strlen(sock_path) >= sizeof(g_sock_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    pthread_mutex_lock(&g_srv_mu);
    while (g_listen_fd >= 0 || g_has_accept_thread) {
        if (atomic_load(&g_srv_running) && g_listen_fd >= 0 &&
            strcmp(g_sock_path, sock_path) == 0) {
            pthread_mutex_unlock(&g_srv_mu);
            return 0;
        }
        pthread_mutex_unlock(&g_srv_mu);
        bs_wlan_server_stop();
        pthread_mutex_lock(&g_srv_mu);
    }

    bs_ipc_ensure_parent_dir(sock_path);
    unlink(sock_path);

    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) {
        pthread_mutex_unlock(&g_srv_mu);
        return -1;
    }
    bs_set_cloexec(srv);

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int saved_errno = errno;
        close(srv);
        pthread_mutex_unlock(&g_srv_mu);
        errno = saved_errno;
        return -1;
    }
    (void)chmod(sock_path, 0600);

    if (listen(srv, 16) != 0) {
        int saved_errno = errno;
        close(srv);
        unlink(sock_path);
        pthread_mutex_unlock(&g_srv_mu);
        errno = saved_errno;
        return -1;
    }

    g_listen_fd = srv;
    snprintf(g_sock_path, sizeof(g_sock_path), "%s", sock_path);
    atomic_store(&g_srv_running, 1);

    if (pthread_create(&g_accept_thread, NULL, bs_wlan_accept_loop, NULL) != 0) {
        int saved_errno = errno;
        atomic_store(&g_srv_running, 0);
        g_listen_fd = -1;
        g_sock_path[0] = '\0';
        close(srv);
        unlink(sock_path);
        pthread_mutex_unlock(&g_srv_mu);
        errno = saved_errno;
        return -1;
    }
    g_has_accept_thread = 1;

    pthread_mutex_unlock(&g_srv_mu);
    return 0;
}

void bs_wlan_server_stop(void) {
    pthread_mutex_lock(&g_srv_mu);
    atomic_store(&g_srv_running, 0);

    int fd = g_listen_fd;
    g_listen_fd = -1;
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
        close(fd);
    }

    int has_thread = g_has_accept_thread;
    pthread_t th = g_accept_thread;
    g_has_accept_thread = 0;
    pthread_mutex_unlock(&g_srv_mu);

    if (has_thread) {
        pthread_join(th, NULL);
    }

    pthread_mutex_lock(&g_srv_mu);
    if (g_sock_path[0] != '\0' && g_listen_fd < 0) {
        unlink(g_sock_path);
        g_sock_path[0] = '\0';
    }
    pthread_mutex_unlock(&g_srv_mu);
}
