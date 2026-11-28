#ifndef BAMBUSCAN_WINEUSB_UNIXLIB_H
#define BAMBUSCAN_WINEUSB_UNIXLIB_H

#include <stdint.h>

/* Fixed-width ABI shared by wineusb.sys (PE64, LLP64) and wineusb.so (macOS x86_64, LP64).
 * Status fields carry NTSTATUS values. Pointers travel as uint64_t. */

enum bs_usb_func {
    BS_USB_RUN_LOOP = 0,    /* never returns: hosts the CFRunLoop for IOKit async callbacks */
    BS_USB_WAIT,            /* bs_usb_wait_params: completed transfers, or timeout */
    BS_USB_ENUMERATE,       /* bs_usb_enum_params: currently attached supported devices */
    BS_USB_GET_DESCRIPTOR,  /* bs_usb_desc_params: synchronous IN control request (no open needed) */
    BS_USB_OPEN,            /* bs_usb_dev_params */
    BS_USB_CLOSE,           /* bs_usb_dev_params */
    BS_USB_RELEASE,         /* bs_usb_dev_params: device unplugged, drop cached IOKit objects */
    BS_USB_SUBMIT,          /* bs_usb_submit_params: async control/bulk/interrupt transfer */
    BS_USB_CANCEL,          /* bs_usb_cancel_params */
    BS_USB_ABORT_PIPE,      /* bs_usb_dev_params: arg0 = endpoint */
    BS_USB_RESET_PIPE,      /* bs_usb_dev_params: arg0 = endpoint */
    BS_USB_SET_ALT,         /* bs_usb_dev_params: arg0 = interface, arg1 = alternate setting */
    BS_USB_FUNC_COUNT
};

/* IOKit kUSBDeviceSpeed* values */
enum bs_usb_speed { BS_SPEED_LOW = 0, BS_SPEED_FULL, BS_SPEED_HIGH, BS_SPEED_SUPER, BS_SPEED_SUPER_PLUS };

struct bs_usb_dev_info {
    uint64_t id;            /* IORegistry entry ID, unique per plug-in */
    uint32_t location;      /* IOKit locationID */
    uint8_t  speed;         /* enum bs_usb_speed */
    uint8_t  address;
    uint8_t  config_value;  /* bConfigurationValue of configuration 0 */
    uint8_t  pad;
    uint8_t  desc[18];      /* USB device descriptor */
    uint8_t  pad2[6];
    char     serial[64];    /* NUL-terminated, may be empty */
};

struct bs_usb_enum_params {
    uint64_t devs;          /* in: struct bs_usb_dev_info[cap] */
    uint32_t cap;
    uint32_t count;         /* out */
};

struct bs_usb_desc_params {
    uint64_t id;
    uint64_t buf;
    uint32_t len;           /* in: buffer size (== wLength) */
    uint32_t ret_len;       /* out */
    uint8_t  setup[8];
    int32_t  status;        /* out */
    uint32_t pad;
};

struct bs_usb_dev_params {
    uint64_t id;
    uint32_t arg0;
    uint32_t arg1;
    int32_t  status;        /* out */
    uint32_t pad;
};

struct bs_usb_submit_params {
    uint64_t id;
    uint64_t xid;           /* caller-chosen transfer id, used by BS_USB_CANCEL */
    uint64_t cookie;        /* returned in bs_usb_event (the IRP) */
    uint64_t buf;
    uint32_t len;
    uint8_t  endpoint;      /* ignored for control */
    uint8_t  control;       /* 1: control transfer on endpoint 0 using setup[] */
    uint8_t  pad[2];
    uint8_t  setup[8];
    int32_t  status;        /* out: STATUS_PENDING, or an error (nothing queued) */
    uint32_t pad2;
};

struct bs_usb_cancel_params {
    uint64_t xid;
};

struct bs_usb_event {
    uint64_t cookie;
    int32_t  status;
    uint32_t bytes;
};

struct bs_usb_wait_params {
    uint64_t events;        /* in: struct bs_usb_event[cap] */
    uint32_t cap;
    uint32_t count;         /* out */
    uint32_t timeout_ms;
    uint32_t poll_due;      /* out: 1 at most once per second, so hotplug polling survives busy streams */
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct bs_usb_dev_info) == 104, "bs_usb_dev_info ABI");
_Static_assert(sizeof(struct bs_usb_desc_params) == 40, "bs_usb_desc_params ABI");
_Static_assert(sizeof(struct bs_usb_submit_params) == 56, "bs_usb_submit_params ABI");
_Static_assert(sizeof(struct bs_usb_wait_params) == 24, "bs_usb_wait_params ABI");
#endif

#endif
