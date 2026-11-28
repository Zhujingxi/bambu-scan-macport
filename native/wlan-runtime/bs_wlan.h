#ifndef BAMBUSCAN_BS_WLAN_H
#define BAMBUSCAN_BS_WLAN_H

#include <stdint.h>
#include "bambuscan_protocol.h"
#include "bs_wlan_wire.h"

#ifdef __cplusplus
extern "C" {
#endif

int bs_wlan_handle_request(
    uint32_t    cmd,
    const void *req,
    uint32_t    req_len,
    uint32_t   *out_status,
    void      **out_resp,
    uint32_t   *out_resp_len
);

void bs_wlan_free(void *ptr);

int bs_wlan_server_start(const char *sock_path);
void bs_wlan_server_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* BAMBUSCAN_BS_WLAN_H */
