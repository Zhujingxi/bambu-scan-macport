#ifndef BAMBUSCAN_UNIX_IPC_H
#define BAMBUSCAN_UNIX_IPC_H

#include "bambuscan_protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

extern char **environ;

typedef struct BsIpcClient {
    pthread_mutex_t lock;
    int             fd;
    uint64_t        next_req_id;
    uint64_t        generation; /* Incremented on every connection, even a transparent retry. */
} BsIpcClient;

static inline void bs_ipc_default_sock_path(char *buf, size_t cap) {
    const char *env = getenv("BAMBUSCAN_ENGINE_SOCK");
    if (env && env[0]) {
        snprintf(buf, cap, "%s", env);
        return;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0]) home = "/tmp";
    snprintf(buf, cap, "%s/Library/Application Support/BambuScan/Run/engine.sock", home);
}

static inline void bs_ipc_ensure_parent_dir(const char *sock_path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", sock_path);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
}

static inline int bs_ipc_write_full(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static inline int bs_ipc_read_full_with_fd(int fd, void *buf, size_t len, int *out_fd) {
    uint8_t *p = (uint8_t *)buf;
    size_t off = 0;
    if (out_fd) *out_fd = -1;
    while (off < len) {
        struct iovec iov;
        iov.iov_base = p + off;
        iov.iov_len = len - off;
        char cmsg_buf[CMSG_SPACE(sizeof(int))];
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cmsg_buf;
        msg.msg_controllen = sizeof(cmsg_buf);

        ssize_t n = recvmsg(fd, &msg, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (out_fd && *out_fd >= 0) { close(*out_fd); *out_fd = -1; }
            return -1;
        }
        if (n == 0) {
            if (out_fd && *out_fd >= 0) { close(*out_fd); *out_fd = -1; }
            return -1;
        }
        for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS &&
                cm->cmsg_len >= CMSG_LEN(sizeof(int))) {
                int recvd_fd = -1;
                memcpy(&recvd_fd, CMSG_DATA(cm), sizeof(int));
                if (out_fd && *out_fd < 0) {
                    *out_fd = recvd_fd;
                } else if (recvd_fd >= 0) {
                    close(recvd_fd);
                }
            }
        }
        off += (size_t)n;
    }
    return 0;
}

static inline int bs_ipc_read_exact(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static inline int bs_ipc_connect_socket(const char *sock_path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        close(fd);
        errno = ENAMETOOLONG;
        return -1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    return fd;
}

static inline void bs_ipc_try_spawn_engine(const char *sock_path) {
    const char *req_pre = getenv("BAMBUSCAN_REQUIRE_PRECOMPILED");
    if (req_pre && req_pre[0] && strcmp(req_pre, "0") != 0) return;
    const char *bin = getenv("BAMBUSCAN_ENGINE_BIN");
    char candidate[1024];
    if (!bin || !bin[0]) {
        const char *home = getenv("HOME");
        if (!home || !home[0]) home = "/tmp";
        snprintf(candidate, sizeof(candidate),
                 "%s/Library/Application Support/BambuScan/Bin/bambuscan-engine", home);
        if (access(candidate, X_OK) == 0) {
            bin = candidate;
        }
    }
    if (!bin || !bin[0] || access(bin, X_OK) != 0) return;

    bs_ipc_ensure_parent_dir(sock_path);
    pid_t pid = 0;
    const char *argv[] = {bin, "--socket", sock_path, NULL};
    if (posix_spawn(&pid, bin, NULL, NULL, (char *const *)argv, environ) == 0) {
        /* Poll briefly for socket to come up */
        for (int i = 0; i < 100; ++i) {
            int test_fd = bs_ipc_connect_socket(sock_path);
            if (test_fd >= 0) {
                close(test_fd);
                break;
            }
            usleep(20000);
        }
    }
}

static inline int bs_ipc_ensure_connected_env(BsIpcClient *c, const char *preferred_env) {
    if (c->fd >= 0) return 0;
    if (preferred_env && preferred_env[0]) {
        const char *pref = getenv(preferred_env);
        if (pref && pref[0]) {
            int fd = bs_ipc_connect_socket(pref);
            if (fd >= 0) {
                c->fd = fd;
                ++c->generation;
                return 0;
            }
        }
    }
    char sock_path[1024];
    bs_ipc_default_sock_path(sock_path, sizeof(sock_path));
    int fd = bs_ipc_connect_socket(sock_path);
    if (fd < 0) {
        bs_ipc_try_spawn_engine(sock_path);
        fd = bs_ipc_connect_socket(sock_path);
    }
    if (fd < 0) return -1;
    c->fd = fd;
    ++c->generation;
    return 0;
}

static inline int bs_ipc_ensure_connected(BsIpcClient *c) {
    return bs_ipc_ensure_connected_env(c, NULL);
}

/* Sends request and receives response header + payload (caller frees *out_resp if non-NULL). */
static inline int bs_ipc_call_with_preferred_env(
    BsIpcClient *c,
    const char  *preferred_env,
    uint32_t     cmd,
    const void  *req_payload,
    uint32_t     req_len,
    uint32_t    *out_status,
    void       **out_resp,
    uint32_t    *out_resp_len,
    int         *out_fd
) {
    if (out_resp) *out_resp = NULL;
    if (out_resp_len) *out_resp_len = 0;
    if (out_fd) *out_fd = -1;
    if (out_status) *out_status = BS_ERR_IO;

    pthread_mutex_lock(&c->lock);
    if (bs_ipc_ensure_connected_env(c, preferred_env) != 0) {
        pthread_mutex_unlock(&c->lock);
        return -1;
    }

    BsMsgHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = BAMBUSCAN_PROTOCOL_MAGIC;
    hdr.version = BAMBUSCAN_PROTOCOL_VERSION;
    hdr.cmd = cmd;
    hdr.request_id = ++c->next_req_id;
    hdr.payload_size = req_len;

    if (bs_ipc_write_full(c->fd, &hdr, sizeof(hdr)) != 0 ||
        (req_len > 0 && bs_ipc_write_full(c->fd, req_payload, req_len) != 0)) {
        close(c->fd);
        c->fd = -1;
        /* Retry once on broken pipe */
        if (bs_ipc_ensure_connected_env(c, preferred_env) != 0 ||
            bs_ipc_write_full(c->fd, &hdr, sizeof(hdr)) != 0 ||
            (req_len > 0 && bs_ipc_write_full(c->fd, req_payload, req_len) != 0)) {
            if (c->fd >= 0) { close(c->fd); c->fd = -1; }
            pthread_mutex_unlock(&c->lock);
            return -1;
        }
    }

    BsMsgHeader resp_hdr;
    memset(&resp_hdr, 0, sizeof(resp_hdr));
    if (bs_ipc_read_full_with_fd(c->fd, &resp_hdr, sizeof(resp_hdr), out_fd) != 0 ||
        resp_hdr.magic != BAMBUSCAN_PROTOCOL_MAGIC) {
        if (out_fd && *out_fd >= 0) { close(*out_fd); *out_fd = -1; }
        close(c->fd);
        c->fd = -1;
        pthread_mutex_unlock(&c->lock);
        return -1;
    }

    if (resp_hdr.payload_size > 0) {
        void *rbuf = malloc(resp_hdr.payload_size);
        if (!rbuf) {
            if (out_fd && *out_fd >= 0) { close(*out_fd); *out_fd = -1; }
            close(c->fd);
            c->fd = -1;
            pthread_mutex_unlock(&c->lock);
            return -1;
        }
        if (bs_ipc_read_exact(c->fd, rbuf, resp_hdr.payload_size) != 0) {
            free(rbuf);
            if (out_fd && *out_fd >= 0) { close(*out_fd); *out_fd = -1; }
            close(c->fd);
            c->fd = -1;
            pthread_mutex_unlock(&c->lock);
            return -1;
        }
        if (out_resp) {
            *out_resp = rbuf;
        } else {
            free(rbuf);
        }
    }

    if (out_resp_len) *out_resp_len = resp_hdr.payload_size;
    if (out_status) *out_status = resp_hdr.status;
    pthread_mutex_unlock(&c->lock);
    return 0;
}

static inline int bs_ipc_call(
    BsIpcClient *c,
    uint32_t     cmd,
    const void  *req_payload,
    uint32_t     req_len,
    uint32_t    *out_status,
    void       **out_resp,
    uint32_t    *out_resp_len,
    int         *out_fd
) {
    return bs_ipc_call_with_preferred_env(
        c, NULL, cmd, req_payload, req_len,
        out_status, out_resp, out_resp_len, out_fd
    );
}

#endif /* BAMBUSCAN_UNIX_IPC_H */
