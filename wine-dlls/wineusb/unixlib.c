/* wineusb.so: IOKit backend for wineusb.sys (macOS x86_64 under Rosetta).
 *
 * All transfers are asynchronous (Read/WritePipeAsync, DeviceRequestAsyncTO) and complete on the
 * CFRunLoop hosted by BS_USB_RUN_LOOP; completions are queued for the driver's BS_USB_WAIT thread.
 * IOKit can only abort a whole pipe, so cancelling one transfer aborts its pipe and transparently
 * resubmits the sibling transfers that were not cancelled (same behaviour as libusb's darwin backend). */

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "unixlib.h"

#define ST_SUCCESS              0x00000000
#define ST_PENDING              0x00000103
#define ST_UNSUCCESSFUL         0xC0000001 /* -> ERROR_GEN_FAILURE: libusb reports a stall */
#define ST_INVALID_PARAMETER    0xC000000D
#define ST_NO_SUCH_DEVICE       0xC000000E
#define ST_NO_MEMORY            0xC0000017
#define ST_DATA_OVERRUN         0xC000003C
#define ST_ACCESS_DENIED        0xC0000022
#define ST_CANCELLED            0xC0000120
#define ST_IO_TIMEOUT           0xC00000B5
#define ST_DEVICE_BUSY          0x80000011
#define ST_IO_DEVICE_ERROR      0xC0000185
#define ST_DEVICE_NOT_CONNECTED 0xC000009D

/* Devices exposed to Wine: Bambu Lab S1 and the SCANTECH unit the same DLLs look for. */
static const uint16_t supported_ids[][2] = { {0x39ed, 0x0004}, {0x807c, 0x706d} };

typedef IOUSBDeviceInterface650 **usb_dev_t;
typedef IOUSBInterfaceInterface800 **usb_intf_t;

#define MAX_IFACES 16
#define MAX_PIPES  32

struct bs_iface {
    usb_intf_t intf;
    CFRunLoopSourceRef src;
    uint8_t number;
    uint8_t npipes;
    uint8_t ep_addr[MAX_PIPES]; /* indexed by pipeRef */
};

struct bs_dev {
    struct bs_dev *next;
    uint64_t id;
    usb_dev_t dev;
    CFRunLoopSourceRef src;
    int open_count;
    int pending;
    int niface;
    struct bs_iface ifaces[MAX_IFACES];
};

struct bs_xfer {
    struct bs_xfer *next;
    struct bs_dev *dev;
    uint64_t xid, cookie;
    struct bs_iface *iface;
    uint8_t pipe, endpoint;
    int control, cancelled;
    void *buf;
    uint32_t len;
    IOUSBDevRequestTO req;
};

static pthread_mutex_t lock;
static pthread_cond_t event_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t state_cond = PTHREAD_COND_INITIALIZER;
static CFRunLoopRef run_loop;
static struct bs_dev *devices;
static struct bs_xfer *xfers;

#define EVENT_RING 4096
static struct bs_usb_event events[EVENT_RING];
static unsigned int ev_head, ev_count;

static __attribute__((constructor)) void init_lock(void)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&lock, &attr);
    pthread_mutexattr_destroy(&attr);
}

static int32_t map_ior(IOReturn kr)
{
    switch (kr) {
    case kIOReturnSuccess:
    case kIOReturnUnderrun:         return ST_SUCCESS; /* short packet */
    case kIOReturnAborted:          return ST_CANCELLED;
    case kIOUSBPipeStalled:         return ST_UNSUCCESSFUL;
    case kIOReturnOverrun:          return ST_DATA_OVERRUN;
    case kIOUSBTransactionTimeout:
    case kIOReturnTimeout:          return ST_IO_TIMEOUT;
    case kIOReturnExclusiveAccess:  return ST_DEVICE_BUSY;
    case kIOReturnNotPrivileged:    return ST_ACCESS_DENIED;
    case kIOReturnNoMemory:         return ST_NO_MEMORY;
    case kIOReturnBadArgument:      return ST_INVALID_PARAMETER;
    case kIOReturnNoDevice:
    case kIOReturnNotResponding:
    case kIOReturnNotOpen:
    case kIOReturnOffline:          return ST_DEVICE_NOT_CONNECTED;
    default:                        return ST_IO_DEVICE_ERROR;
    }
}

static int number_prop(io_service_t s, CFStringRef key, long long *out)
{
    CFTypeRef v = IORegistryEntryCreateCFProperty(s, key, kCFAllocatorDefault, 0);
    int ok = v && CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue(v, kCFNumberLongLongType, out);
    if (v) CFRelease(v);
    return ok;
}

static long long prop_or(io_service_t s, CFStringRef key, long long def)
{
    long long v;
    return number_prop(s, key, &v) ? v : def;
}

static void *query_plugin(io_service_t s, CFUUIDRef type, CFUUIDRef iid)
{
    IOCFPlugInInterface **plugin = NULL;
    SInt32 score;
    void *obj = NULL;

    if (IOCreatePlugInInterfaceForService(s, type, kIOCFPlugInInterfaceID, &plugin, &score) || !plugin)
        return NULL;
    (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(iid), &obj);
    IODestroyPlugInInterface(plugin);
    return obj;
}

static void wait_run_loop(void)
{
    while (!run_loop) pthread_cond_wait(&state_cond, &lock);
}

static struct bs_dev *find_dev(uint64_t id)
{
    struct bs_dev *d;
    for (d = devices; d; d = d->next) if (d->id == id) return d;
    return NULL;
}

/* Returns the cached device for id, creating its IOKit device interface on first use. */
static struct bs_dev *get_dev(uint64_t id)
{
    struct bs_dev *d = find_dev(id);
    io_service_t s;

    if (d) return d;
    if (!(s = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(id)))) return NULL;
    d = calloc(1, sizeof(*d));
    if (d && (d->dev = query_plugin(s, kIOUSBDeviceUserClientTypeID, kIOUSBDeviceInterfaceID650))) {
        d->id = id;
        d->next = devices;
        devices = d;
    } else {
        free(d);
        d = NULL;
    }
    IOObjectRelease(s);
    return d;
}

static uint8_t first_config_value(usb_dev_t dev)
{
    IOUSBConfigurationDescriptorPtr c;
    return (*dev)->GetConfigurationDescriptorPtr(dev, 0, &c) == kIOReturnSuccess ? c->bConfigurationValue : 1;
}

static void map_pipes(struct bs_iface *f)
{
    UInt8 n = 0, p, dir, num, type, interval;
    UInt16 mps;

    (*f->intf)->GetNumEndpoints(f->intf, &n);
    f->npipes = n < MAX_PIPES - 1 ? n : MAX_PIPES - 1;
    memset(f->ep_addr, 0, sizeof(f->ep_addr));
    for (p = 1; p <= f->npipes; p++)
        if ((*f->intf)->GetPipeProperties(f->intf, p, &dir, &num, &type, &mps, &interval) == kIOReturnSuccess)
            f->ep_addr[p] = num | (dir == kUSBIn ? 0x80 : 0);
}

static int find_pipe(struct bs_dev *d, uint8_t ep, struct bs_iface **iface, uint8_t *pipe)
{
    int i, p;
    for (i = 0; i < d->niface; i++)
        for (p = 1; p <= d->ifaces[i].npipes; p++)
            if (d->ifaces[i].ep_addr[p] == ep) {
                *iface = &d->ifaces[i];
                *pipe = (uint8_t)p;
                return 1;
            }
    return 0;
}

static void open_interfaces(struct bs_dev *d)
{
    IOUSBFindInterfaceRequest req = { kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare,
                                      kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare };
    io_iterator_t it;
    io_service_t s;

    if ((*d->dev)->CreateInterfaceIterator(d->dev, &req, &it)) return;
    while (d->niface < MAX_IFACES && (s = IOIteratorNext(it))) {
        struct bs_iface *f = &d->ifaces[d->niface];
        usb_intf_t intf = query_plugin(s, kIOUSBInterfaceUserClientTypeID, kIOUSBInterfaceInterfaceID800);
        IOObjectRelease(s);
        if (!intf) continue;
        if ((*intf)->USBInterfaceOpen(intf) != kIOReturnSuccess) {
            (*intf)->Release(intf);
            continue;
        }
        f->intf = intf;
        (*intf)->GetInterfaceNumber(intf, &f->number);
        if ((*intf)->CreateInterfaceAsyncEventSource(intf, &f->src) == kIOReturnSuccess)
            CFRunLoopAddSource(run_loop, f->src, kCFRunLoopDefaultMode);
        map_pipes(f);
        d->niface++;
    }
    IOObjectRelease(it);
}

static void close_interfaces(struct bs_dev *d)
{
    int i;
    for (i = 0; i < d->niface; i++) {
        struct bs_iface *f = &d->ifaces[i];
        if (f->src) {
            CFRunLoopRemoveSource(run_loop, f->src, kCFRunLoopDefaultMode);
            CFRelease(f->src);
        }
        (*f->intf)->USBInterfaceClose(f->intf);
        (*f->intf)->Release(f->intf);
    }
    memset(d->ifaces, 0, sizeof(d->ifaces));
    d->niface = 0;
}

static void push_event(uint64_t cookie, int32_t status, uint32_t bytes)
{
    /* The driver drains far faster than transfers complete; a full ring means it is wedged. */
    while (ev_count == EVENT_RING) pthread_cond_wait(&state_cond, &lock);
    events[(ev_head + ev_count) % EVENT_RING] = (struct bs_usb_event){ cookie, status, bytes };
    ev_count++;
    pthread_cond_signal(&event_cond);
}

static void unlink_xfer(struct bs_xfer *x)
{
    struct bs_xfer **pp;
    for (pp = &xfers; *pp; pp = &(*pp)->next)
        if (*pp == x) { *pp = x->next; break; }
    if (!--x->dev->pending) pthread_cond_broadcast(&state_cond);
}

static void xfer_callback(void *refcon, IOReturn kr, void *arg0);

static IOReturn start_xfer(struct bs_xfer *x)
{
    struct bs_dev *d = x->dev;

    if (x->control) {
        memset(&x->req.wLenDone, 0, sizeof(x->req.wLenDone));
        return (*d->dev)->DeviceRequestAsyncTO(d->dev, &x->req, xfer_callback, x);
    }
    if (x->endpoint & 0x80)
        return (*x->iface->intf)->ReadPipeAsync(x->iface->intf, x->pipe, x->buf, x->len, xfer_callback, x);
    return (*x->iface->intf)->WritePipeAsync(x->iface->intf, x->pipe, x->buf, x->len, xfer_callback, x);
}

static void xfer_callback(void *refcon, IOReturn kr, void *arg0)
{
    struct bs_xfer *x = refcon;
    uint32_t bytes = (uint32_t)(uintptr_t)arg0;
    int32_t status;

    pthread_mutex_lock(&lock);
    /* aborted only because a sibling on this pipe was cancelled: queue it again */
    if (kr == kIOReturnAborted && !x->cancelled && !x->control && !bytes && x->dev->open_count) {
        if ((kr = start_xfer(x)) == kIOReturnSuccess) {
            pthread_mutex_unlock(&lock);
            return;
        }
    }
    status = map_ior(kr);
    if (kr == kIOReturnAborted && !x->cancelled && bytes) status = ST_SUCCESS;
    unlink_xfer(x);
    push_event(x->cookie, status, bytes);
    pthread_mutex_unlock(&lock);
    free(x);
}

static void abort_xfers(struct bs_dev *d, int all, uint8_t endpoint)
{
    struct bs_xfer *x;
    struct bs_iface *f;
    uint8_t pipe;
    int ep0 = 0;

    for (x = xfers; x; x = x->next)
        if (x->dev == d && (all || (!x->control && x->endpoint == endpoint))) {
            x->cancelled = 1;
            if (x->control) ep0 = 1;
        }
    if (all) {
        int i, p;
        for (i = 0; i < d->niface; i++)
            for (p = 1; p <= d->ifaces[i].npipes; p++)
                (*d->ifaces[i].intf)->AbortPipe(d->ifaces[i].intf, (UInt8)p);
        if (ep0) (*d->dev)->USBDeviceAbortPipeZero(d->dev);
    } else if (find_pipe(d, endpoint, &f, &pipe)) {
        (*f->intf)->AbortPipe(f->intf, pipe);
    }
}

static void close_device(struct bs_dev *d)
{
    struct timespec deadline;

    abort_xfers(d, 1, 0);
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 2;
    while (d->pending && pthread_cond_timedwait(&state_cond, &lock, &deadline) != ETIMEDOUT) {}
    close_interfaces(d);
    if (d->src) {
        CFRunLoopRemoveSource(run_loop, d->src, kCFRunLoopDefaultMode);
        CFRelease(d->src);
        d->src = NULL;
    }
    (*d->dev)->USBDeviceClose(d->dev);
}

/* ---- unix calls ---- */

static void keepalive(CFRunLoopTimerRef t, void *info) { (void)t; (void)info; }

static uint32_t bs_run_loop(void *args)
{
    CFRunLoopTimerRef timer;
    (void)args;

    pthread_mutex_lock(&lock);
    run_loop = CFRunLoopGetCurrent();
    CFRetain(run_loop);
    pthread_cond_broadcast(&state_cond);
    pthread_mutex_unlock(&lock);

    /* CFRunLoopRun returns immediately without sources; keep one distant timer installed. */
    timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 1e9, 1e9, 0, 0, keepalive, NULL);
    CFRunLoopAddTimer(run_loop, timer, kCFRunLoopDefaultMode);
    for (;;) CFRunLoopRun();
    return ST_SUCCESS;
}

static uint32_t bs_wait(void *args)
{
    struct bs_usb_wait_params *p = args;
    struct bs_usb_event *out = (struct bs_usb_event *)(uintptr_t)p->events;
    struct timespec deadline, now;
    static struct timespec last_poll;

    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += p->timeout_ms / 1000;
    deadline.tv_nsec += (long)(p->timeout_ms % 1000) * 1000000;
    if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000; }

    pthread_mutex_lock(&lock);
    while (!ev_count && pthread_cond_timedwait(&event_cond, &lock, &deadline) != ETIMEDOUT) {}
    for (p->count = 0; ev_count && p->count < p->cap; p->count++, ev_count--) {
        out[p->count] = events[ev_head];
        ev_head = (ev_head + 1) % EVENT_RING;
    }
    pthread_cond_broadcast(&state_cond);
    pthread_mutex_unlock(&lock);

    clock_gettime(CLOCK_MONOTONIC, &now);
    p->poll_due = now.tv_sec != last_poll.tv_sec; /* only the driver's single event thread calls this */
    if (p->poll_due) last_poll = now;
    return ST_SUCCESS;
}

static uint32_t bs_enumerate(void *args)
{
    struct bs_usb_enum_params *p = args;
    struct bs_usb_dev_info *out = (struct bs_usb_dev_info *)(uintptr_t)p->devs;
    io_iterator_t it;
    io_service_t s;
    uint64_t seen_ids[64];
    size_t seen_count = 0;

    p->count = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &it))
        return ST_SUCCESS;
    while ((s = IOIteratorNext(it))) {
        long long vid = prop_or(s, CFSTR("idVendor"), -1), pid = prop_or(s, CFSTR("idProduct"), -1);
        size_t i;

        for (i = 0; i < sizeof(supported_ids) / sizeof(supported_ids[0]); i++)
            if (supported_ids[i][0] == vid && supported_ids[i][1] == pid) break;
        if (i < sizeof(supported_ids) / sizeof(supported_ids[0])) {
            uint64_t id = 0;
            IORegistryEntryGetRegistryEntryID(s, &id);
            if (seen_count < sizeof(seen_ids) / sizeof(seen_ids[0])) seen_ids[seen_count++] = id;
            if (p->count < p->cap) {
            struct bs_usb_dev_info *info = &out[p->count];
            uint16_t bcd_usb = (uint16_t)prop_or(s, CFSTR("bcdUSB"), 0x0200);
            uint16_t bcd_dev = (uint16_t)prop_or(s, CFSTR("bcdDevice"), 0);
            CFTypeRef serial = IORegistryEntryCreateCFProperty(s, CFSTR("kUSBSerialNumberString"), kCFAllocatorDefault, 0);
            uint8_t *dd = info->desc;

            memset(info, 0, sizeof(*info));
            info->id = id;
            info->location = (uint32_t)prop_or(s, CFSTR("locationID"), 0);
            info->speed = (uint8_t)prop_or(s, CFSTR("Device Speed"), BS_SPEED_HIGH);
            info->address = (uint8_t)prop_or(s, CFSTR("USB Address"), 0);
            dd[0] = 18; dd[1] = 1;
            dd[2] = bcd_usb & 0xff; dd[3] = bcd_usb >> 8;
            dd[4] = (uint8_t)prop_or(s, CFSTR("bDeviceClass"), 0);
            dd[5] = (uint8_t)prop_or(s, CFSTR("bDeviceSubClass"), 0);
            dd[6] = (uint8_t)prop_or(s, CFSTR("bDeviceProtocol"), 0);
            dd[7] = (uint8_t)prop_or(s, CFSTR("bMaxPacketSize0"), 64);
            dd[8] = vid & 0xff; dd[9] = (uint8_t)(vid >> 8);
            dd[10] = pid & 0xff; dd[11] = (uint8_t)(pid >> 8);
            dd[12] = bcd_dev & 0xff; dd[13] = bcd_dev >> 8;
            dd[14] = (uint8_t)prop_or(s, CFSTR("iManufacturer"), 0);
            dd[15] = (uint8_t)prop_or(s, CFSTR("iProduct"), 0);
            dd[16] = (uint8_t)prop_or(s, CFSTR("iSerialNumber"), 0);
            dd[17] = (uint8_t)prop_or(s, CFSTR("bNumConfigurations"), 1);
            if (serial && CFGetTypeID(serial) == CFStringGetTypeID())
                CFStringGetCString(serial, info->serial, sizeof(info->serial), kCFStringEncodingASCII);
            if (serial) CFRelease(serial);

            pthread_mutex_lock(&lock);
            {
                struct bs_dev *d = find_dev(id);
                if (d) {
                    info->config_value = first_config_value(d->dev);
                } else {
                    usb_dev_t tmp = query_plugin(s, kIOUSBDeviceUserClientTypeID, kIOUSBDeviceInterfaceID650);
                    info->config_value = tmp ? first_config_value(tmp) : 1;
                    if (tmp) (*tmp)->Release(tmp);
                }
            }
            pthread_mutex_unlock(&lock);
            p->count++;
            }
        }
        IOObjectRelease(s);
    }
    IOObjectRelease(it);

    /* Reclaim idle cached device interfaces that are no longer present in IOKit. */
    pthread_mutex_lock(&lock);
    {
        struct bs_dev **pp = &devices;
        while (*pp) {
            struct bs_dev *d = *pp;
            size_t k = 0;
            for (; k < seen_count; k++) if (seen_ids[k] == d->id) break;
            if (k == seen_count && !d->open_count && !d->pending) {
                *pp = d->next;
                (*d->dev)->Release(d->dev);
                free(d);
            } else {
                pp = &d->next;
            }
        }
    }
    pthread_mutex_unlock(&lock);
    return ST_SUCCESS;
}

static uint32_t bs_get_descriptor(void *args)
{
    struct bs_usb_desc_params *p = args;
    void *buf = (void *)(uintptr_t)p->buf;
    uint16_t value = p->setup[2] | (p->setup[3] << 8), index = p->setup[4] | (p->setup[5] << 8);
    struct bs_dev *d;

    p->ret_len = 0;
    if (!(p->setup[0] & 0x80)) { p->status = ST_INVALID_PARAMETER; return ST_SUCCESS; }

    pthread_mutex_lock(&lock);
    if (!(d = get_dev(p->id))) {
        p->status = ST_NO_SUCH_DEVICE;
    } else if (p->setup[1] == kUSBRqGetDescriptor && (value >> 8) == kUSBConfDesc) {
        IOUSBConfigurationDescriptorPtr c;
        IOReturn kr = (*d->dev)->GetConfigurationDescriptorPtr(d->dev, value & 0xff, &c);
        if (!(p->status = map_ior(kr))) {
            uint32_t total = USBToHostWord(c->wTotalLength);
            p->ret_len = total < p->len ? total : p->len;
            memcpy(buf, c, p->ret_len);
        }
    } else {
        IOUSBDevRequestTO req = { p->setup[0], p->setup[1], value, index, (UInt16)p->len, buf, 0, 1000, 1000 };
        if (!(p->status = map_ior((*d->dev)->DeviceRequestTO(d->dev, &req)))) p->ret_len = req.wLenDone;
    }
    pthread_mutex_unlock(&lock);
    return ST_SUCCESS;
}

static uint32_t bs_open(void *args)
{
    struct bs_usb_dev_params *p = args;
    struct bs_dev *d;
    IOReturn kr;
    UInt8 cur = 0, want_ifaces = 0;
    IOUSBConfigurationDescriptorPtr c;
    int tries;

    pthread_mutex_lock(&lock);
    wait_run_loop();
    if (!(d = get_dev(p->id))) { p->status = ST_NO_SUCH_DEVICE; goto done; }
    if (d->open_count) { d->open_count++; p->status = ST_SUCCESS; goto done; }

    if ((kr = (*d->dev)->USBDeviceOpenSeize(d->dev)) != kIOReturnSuccess) { p->status = map_ior(kr); goto done; }
    /* macOS leaves vendor-class devices unconfigured; Windows would have selected configuration 1. */
    (*d->dev)->GetConfiguration(d->dev, &cur);
    if (!cur) (*d->dev)->SetConfiguration(d->dev, first_config_value(d->dev));
    if ((*d->dev)->GetConfigurationDescriptorPtr(d->dev, 0, &c) == kIOReturnSuccess) want_ifaces = c->bNumInterfaces;

    if ((*d->dev)->CreateDeviceAsyncEventSource(d->dev, &d->src) == kIOReturnSuccess)
        CFRunLoopAddSource(run_loop, d->src, kCFRunLoopDefaultMode);
    /* interface nubs are published asynchronously after SetConfiguration */
    for (tries = 0; ; tries++) {
        open_interfaces(d);
        if (d->niface >= want_ifaces || tries == 40) break;
        close_interfaces(d);
        pthread_mutex_unlock(&lock);
        usleep(50000);
        pthread_mutex_lock(&lock);
    }
    d->open_count = 1;
    p->status = ST_SUCCESS;
done:
    pthread_mutex_unlock(&lock);
    return ST_SUCCESS;
}

static uint32_t bs_close(void *args)
{
    struct bs_usb_dev_params *p = args;
    struct bs_dev *d;

    pthread_mutex_lock(&lock);
    if ((d = find_dev(p->id)) && d->open_count && !--d->open_count) close_device(d);
    p->status = ST_SUCCESS;
    pthread_mutex_unlock(&lock);
    return ST_SUCCESS;
}

static uint32_t bs_release(void *args)
{
    struct bs_usb_dev_params *p = args;
    struct bs_dev *d, **pp;

    pthread_mutex_lock(&lock);
    if ((d = find_dev(p->id))) {
        if (d->open_count) {
            d->open_count = 0;
            close_device(d);
        }
        for (pp = &devices; *pp; pp = &(*pp)->next)
            if (*pp == d) { *pp = d->next; break; }
        if (!d->pending) {
            (*d->dev)->Release(d->dev);
            free(d);
        } /* else: leak rather than free under in-flight callbacks (only after a 2 s abort timeout) */
    }
    p->status = ST_SUCCESS;
    pthread_mutex_unlock(&lock);
    return ST_SUCCESS;
}

static uint32_t bs_submit(void *args)
{
    struct bs_usb_submit_params *p = args;
    struct bs_dev *d;
    struct bs_xfer *x;
    IOReturn kr;

    pthread_mutex_lock(&lock);
    if (!(d = find_dev(p->id)) || !d->open_count) { p->status = ST_DEVICE_NOT_CONNECTED; goto done; }
    if (!(x = calloc(1, sizeof(*x)))) { p->status = ST_NO_MEMORY; goto done; }
    x->dev = d;
    x->xid = p->xid;
    x->cookie = p->cookie;
    x->buf = (void *)(uintptr_t)p->buf;
    x->len = p->len;
    x->control = p->control;
    x->endpoint = p->endpoint;
    if (x->control) {
        x->req.bmRequestType = p->setup[0];
        x->req.bRequest = p->setup[1];
        x->req.wValue = p->setup[2] | (p->setup[3] << 8);
        x->req.wIndex = p->setup[4] | (p->setup[5] << 8);
        x->req.wLength = (UInt16)p->len;
        x->req.pData = x->buf;
        /* libusb cancels on its own timeout; this only bounds a device that never answers */
        x->req.noDataTimeout = x->req.completionTimeout = 60000;
    } else if (!find_pipe(d, x->endpoint, &x->iface, &x->pipe)) {
        free(x);
        p->status = ST_INVALID_PARAMETER;
        goto done;
    }
    if ((kr = start_xfer(x)) != kIOReturnSuccess) {
        free(x);
        p->status = map_ior(kr);
        goto done;
    }
    x->next = xfers;
    xfers = x;
    d->pending++;
    p->status = ST_PENDING;
done:
    pthread_mutex_unlock(&lock);
    return ST_SUCCESS;
}

static uint32_t bs_cancel(void *args)
{
    struct bs_usb_cancel_params *p = args;
    struct bs_xfer *x;

    pthread_mutex_lock(&lock);
    for (x = xfers; x; x = x->next)
        if (x->xid == p->xid) {
            if (!x->cancelled) {
                x->cancelled = 1;
                if (x->control) (*x->dev->dev)->USBDeviceAbortPipeZero(x->dev->dev);
                else (*x->iface->intf)->AbortPipe(x->iface->intf, x->pipe);
            }
            break;
        }
    pthread_mutex_unlock(&lock);
    return ST_SUCCESS;
}

static uint32_t bs_abort_pipe(void *args)
{
    struct bs_usb_dev_params *p = args;
    struct bs_dev *d;

    pthread_mutex_lock(&lock);
    if ((d = find_dev(p->id)) && d->open_count) {
        abort_xfers(d, 0, (uint8_t)p->arg0);
        p->status = ST_SUCCESS;
    } else {
        p->status = ST_DEVICE_NOT_CONNECTED;
    }
    pthread_mutex_unlock(&lock);
    return ST_SUCCESS;
}

static uint32_t bs_reset_pipe(void *args)
{
    struct bs_usb_dev_params *p = args;
    struct bs_dev *d;
    struct bs_iface *f;
    uint8_t pipe;

    pthread_mutex_lock(&lock);
    if (!(d = find_dev(p->id)) || !d->open_count) p->status = ST_DEVICE_NOT_CONNECTED;
    else if (!find_pipe(d, (uint8_t)p->arg0, &f, &pipe)) p->status = ST_INVALID_PARAMETER;
    else p->status = map_ior((*f->intf)->ClearPipeStallBothEnds(f->intf, pipe));
    pthread_mutex_unlock(&lock);
    return ST_SUCCESS;
}

static uint32_t bs_set_alt(void *args)
{
    struct bs_usb_dev_params *p = args;
    struct bs_dev *d;
    int i;

    pthread_mutex_lock(&lock);
    p->status = ST_INVALID_PARAMETER;
    if (!(d = find_dev(p->id)) || !d->open_count) p->status = ST_DEVICE_NOT_CONNECTED;
    else for (i = 0; i < d->niface; i++)
        if (d->ifaces[i].number == p->arg0) {
            struct bs_iface *f = &d->ifaces[i];
            if (!(p->status = map_ior((*f->intf)->SetAlternateInterface(f->intf, (UInt8)p->arg1)))) map_pipes(f);
            break;
        }
    pthread_mutex_unlock(&lock);
    return ST_SUCCESS;
}

typedef uint32_t (*unixlib_entry_t)(void *args);

__attribute__((visibility("default")))
const unixlib_entry_t __wine_unix_call_funcs[BS_USB_FUNC_COUNT] = {
    bs_run_loop,
    bs_wait,
    bs_enumerate,
    bs_get_descriptor,
    bs_open,
    bs_close,
    bs_release,
    bs_submit,
    bs_cancel,
    bs_abort_pipe,
    bs_reset_pipe,
    bs_set_alt,
};
