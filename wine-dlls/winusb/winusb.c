/* winusb.dll replacement: WinUSB API on top of wineusb.sys device handles (Wine's own is all stubs).
 * Covers what libusb's WinUSB backend loads; isochronous entry points are deliberately absent so
 * libusb reports "without isoch support". */

#include <windows.h>
#include <winioctl.h>
#include <winusb.h>
#include <stdlib.h>
#include <string.h>

#include "../wineusb/bs_usb_ioctl.h"

struct winusb_handle {
    HANDLE file;
    UCHAR iface;
};

/* Runs an IOCTL on the caller's OVERLAPPED, or synchronously when there is none. The private
 * event has its low bit set so the completion never reaches the IOCP libusb bound to the file. */
static BOOL do_ioctl(HANDLE file, DWORD code, void *in, DWORD in_len, void *out, DWORD out_len,
                     ULONG *transferred, OVERLAPPED *ov)
{
    OVERLAPPED sync = {0};
    DWORD bytes = 0;
    BOOL ret;

    if (ov) return DeviceIoControl(file, code, in, in_len, out, out_len, transferred, ov);

    if (!(sync.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL))) return FALSE;
    sync.hEvent = (HANDLE)((ULONG_PTR)sync.hEvent | 1);
    ret = DeviceIoControl(file, code, in, in_len, out, out_len, NULL, &sync);
    if (ret || GetLastError() == ERROR_IO_PENDING) ret = GetOverlappedResult(file, &sync, &bytes, TRUE);
    CloseHandle((HANDLE)((ULONG_PTR)sync.hEvent & ~(ULONG_PTR)1));
    if (transferred) *transferred = bytes;
    return ret;
}

static struct winusb_handle *get(WINUSB_INTERFACE_HANDLE h)
{
    if (!h || h == INVALID_HANDLE_VALUE) {
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
    }
    return h;
}

static BOOL simple_ioctl(WINUSB_INTERFACE_HANDLE h, DWORD code, UCHAR endpoint, UCHAR alt)
{
    struct winusb_handle *w = get(h);
    struct bs_usb_ioctl req = {0};

    if (!w) return FALSE;
    req.endpoint = endpoint;
    req.iface = w->iface;
    req.alt = alt;
    return do_ioctl(w->file, code, &req, sizeof(req), NULL, 0, NULL, NULL);
}

BOOL WINAPI WinUsb_Initialize(HANDLE file, PWINUSB_INTERFACE_HANDLE out)
{
    struct winusb_handle *w;

    if (!out || file == INVALID_HANDLE_VALUE) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!(w = calloc(1, sizeof(*w)))) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    w->file = file;
    *out = w;
    return TRUE;
}

BOOL WINAPI WinUsb_Free(WINUSB_INTERFACE_HANDLE h)
{
    free(get(h));
    return TRUE;
}

BOOL WINAPI WinUsb_GetAssociatedInterface(WINUSB_INTERFACE_HANDLE h, UCHAR index, PWINUSB_INTERFACE_HANDLE out)
{
    struct winusb_handle *w = get(h);

    if (!w) return FALSE;
    if (!WinUsb_Initialize(w->file, out)) return FALSE;
    ((struct winusb_handle *)*out)->iface = w->iface + 1 + index;
    return TRUE;
}

BOOL WINAPI WinUsb_ControlTransfer(WINUSB_INTERFACE_HANDLE h, WINUSB_SETUP_PACKET setup, PUCHAR buf, ULONG len,
                                   PULONG transferred, LPOVERLAPPED ov)
{
    struct winusb_handle *w = get(h);
    BOOL in = (setup.RequestType & 0x80) != 0, ret;
    struct bs_usb_ioctl *req;
    DWORD req_len;

    if (!w) return FALSE;
    if (len > setup.Length) len = setup.Length;
    req_len = sizeof(*req) + (in ? 0 : len);
    if (!(req = calloc(1, req_len))) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    req->iface = w->iface;
    memcpy(req->setup, &setup, sizeof(req->setup));
    if (!in && len) memcpy(req + 1, buf, len);
    /* the input buffer is copied when the request is queued, so it can go right away */
    ret = do_ioctl(w->file, IOCTL_BS_USB_CONTROL, req, req_len, in ? buf : NULL, in ? len : 0, transferred, ov);
    free(req);
    return ret;
}

BOOL WINAPI WinUsb_ReadPipe(WINUSB_INTERFACE_HANDLE h, UCHAR pipe, PUCHAR buf, ULONG len,
                            PULONG transferred, LPOVERLAPPED ov)
{
    struct winusb_handle *w = get(h);
    struct bs_usb_ioctl req = {0};

    if (!w) return FALSE;
    req.endpoint = pipe;
    return do_ioctl(w->file, IOCTL_BS_USB_READ_PIPE, &req, sizeof(req), buf, len, transferred, ov);
}

BOOL WINAPI WinUsb_WritePipe(WINUSB_INTERFACE_HANDLE h, UCHAR pipe, PUCHAR buf, ULONG len,
                             PULONG transferred, LPOVERLAPPED ov)
{
    struct winusb_handle *w = get(h);
    struct bs_usb_ioctl *req;
    BOOL ret;

    if (!w) return FALSE;
    if (!(req = calloc(1, sizeof(*req) + len))) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    req->endpoint = pipe;
    memcpy(req + 1, buf, len);
    ret = do_ioctl(w->file, IOCTL_BS_USB_WRITE_PIPE, req, sizeof(*req) + len, NULL, 0, transferred, ov);
    free(req);
    return ret;
}

BOOL WINAPI WinUsb_AbortPipe(WINUSB_INTERFACE_HANDLE h, UCHAR pipe)
{
    return simple_ioctl(h, IOCTL_BS_USB_ABORT_PIPE, pipe, 0);
}

BOOL WINAPI WinUsb_ResetPipe(WINUSB_INTERFACE_HANDLE h, UCHAR pipe)
{
    return simple_ioctl(h, IOCTL_BS_USB_RESET_PIPE, pipe, 0);
}

BOOL WINAPI WinUsb_FlushPipe(WINUSB_INTERFACE_HANDLE h, UCHAR pipe)
{
    (void)pipe;
    return get(h) != NULL; /* no host-side read cache to flush */
}

BOOL WINAPI WinUsb_SetCurrentAlternateSetting(WINUSB_INTERFACE_HANDLE h, UCHAR alt)
{
    return simple_ioctl(h, IOCTL_BS_USB_SET_ALT, 0, alt);
}

BOOL WINAPI WinUsb_SetPipePolicy(WINUSB_INTERFACE_HANDLE h, UCHAR pipe, ULONG type, ULONG len, PVOID value)
{
    (void)pipe; (void)type; (void)len; (void)value;
    /* timeouts, short-packet and RAW_IO policies: libusb handles timeouts itself and IOKit
     * already completes reads on short packets, so accepting them is equivalent */
    return get(h) != NULL;
}

BOOL WINAPI WinUsb_GetPipePolicy(WINUSB_INTERFACE_HANDLE h, UCHAR pipe, ULONG type, PULONG len, PVOID value)
{
    (void)pipe;
    if (!get(h)) return FALSE;
    if (type != MAXIMUM_TRANSFER_SIZE || !len || *len < sizeof(ULONG) || !value) {
        SetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    *(ULONG *)value = 4 * 1024 * 1024;
    *len = sizeof(ULONG);
    return TRUE;
}

BOOL WINAPI WinUsb_GetOverlappedResult(WINUSB_INTERFACE_HANDLE h, LPOVERLAPPED ov, LPDWORD transferred, BOOL wait)
{
    struct winusb_handle *w = get(h);
    return w && GetOverlappedResult(w->file, ov, transferred, wait);
}
