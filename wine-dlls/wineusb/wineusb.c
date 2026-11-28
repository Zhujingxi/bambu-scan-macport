/* wineusb.sys: USB bus driver for Wine on macOS, backed by IOKit (wineusb.so).
 *
 * Bambu Scan's statically linked libusb uses its Windows WinUSB backend, which needs:
 *   - a root hub (GUID_DEVINTERFACE_USB_HUB) answering IOCTL_USB_GET_NODE_* for descriptors and
 *     SuperSpeed reporting (the app rejects anything below libusb speed 4),
 *   - device nodes USB\VID_xxxx&PID_xxxx\<serial> with GUID_DEVINTERFACE_USB_DEVICE and Service=WinUSB,
 *   - WinUSB I/O, which our winusb.dll issues as the private IOCTLs in bs_usb_ioctl.h.
 * It takes over Wine's existing root\wine\wineusb device (this Wine build ships no wineusb.sys). */

#include <ddk/ntddk.h>
#include <initguid.h>
#include <usbioctl.h>
#include <usbiodef.h>
#include <wchar.h>

#include "unixlib.h"
#include "bs_usb_ioctl.h"

#define MAX_PORTS 8

NTSYSAPI NTSTATUS NTAPI LdrGetDllHandle(PCWSTR path, PULONG flags, PCUNICODE_STRING name, PVOID *module);
NTSYSAPI NTSTATUS NTAPI LdrGetProcedureAddress(PVOID module, PANSI_STRING name, ULONG ord, PVOID *proc);
NTSYSAPI NTSTATUS NTAPI NtQueryVirtualMemory(HANDLE, PVOID, ULONG, PVOID, SIZE_T, PSIZE_T);
extern char __ImageBase; /* linker-provided start of this module */

enum pdo_kind { PDO_HUB, PDO_DEVICE };

struct pdo {
    LIST_ENTRY entry;
    DEVICE_OBJECT *obj;
    enum pdo_kind kind;
    BOOLEAN removed;      /* gone from IOKit; excluded from BusRelations until IRP_MN_REMOVE_DEVICE */
    UNICODE_STRING link;  /* device interface symbolic link, once started */
    ULONG port;
    struct bs_usb_dev_info info;
};

static DRIVER_OBJECT *driver_obj;
static DEVICE_OBJECT *bus_fdo, *bus_pdo;
static struct pdo *hub;
static LIST_ENTRY pdo_list;
static KMUTEX pdo_lock;
static LONG64 next_xid;

/* ---- unix calls ---- */

static UINT64 unix_handle;
static NTSTATUS (WINAPI *unix_dispatcher)(UINT64, unsigned int, void *);

static NTSTATUS init_unix_call(void)
{
    UNICODE_STRING ntdll_name;
    ANSI_STRING proc_name;
    PVOID ntdll, proc;
    NTSTATUS status;

    RtlInitUnicodeString(&ntdll_name, L"ntdll.dll");
    RtlInitAnsiString(&proc_name, "__wine_unix_call_dispatcher");
    if ((status = LdrGetDllHandle(NULL, NULL, &ntdll_name, &ntdll))) return status;
    if ((status = LdrGetProcedureAddress(ntdll, &proc_name, 0, &proc))) return status;
    unix_dispatcher = *(NTSTATUS (WINAPI **)(UINT64, unsigned int, void *))proc;
    /* 1000 = MemoryWineUnixFuncs: handle of wineusb.so loaded next to this builtin module */
    return NtQueryVirtualMemory((HANDLE)-1, &__ImageBase, 1000, &unix_handle, sizeof(unix_handle), NULL);
}

static NTSTATUS unix_call(enum bs_usb_func func, void *args)
{
    return unix_dispatcher(unix_handle, func, args);
}

static void lock(void) { KeWaitForSingleObject(&pdo_lock, Executive, KernelMode, FALSE, NULL); }
static void unlock(void) { KeReleaseMutex(&pdo_lock, FALSE); }

/* ---- IDs ---- */

static void device_id(const struct pdo *p, WCHAR *buf, size_t len)
{
    if (p->kind == PDO_HUB)
        _snwprintf(buf, len, L"USB\\ROOT_HUB30");
    else
        _snwprintf(buf, len, L"USB\\VID_%04X&PID_%04X",
                   p->info.desc[8] | (p->info.desc[9] << 8), p->info.desc[10] | (p->info.desc[11] << 8));
    buf[len - 1] = 0;
}

static void instance_id(const struct pdo *p, WCHAR *buf, size_t len)
{
    size_t i;

    if (p->kind == PDO_HUB) {
        _snwprintf(buf, len, L"BAMBUSCAN");
    } else if (p->info.serial[0]) {
        /* instance IDs become registry key names: keep them to [A-Za-z0-9_] */
        for (i = 0; i < len - 1 && p->info.serial[i]; i++) {
            char c = p->info.serial[i];
            buf[i] = ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) ? c : '_';
        }
        buf[i] = 0;
    } else {
        _snwprintf(buf, len, L"%08X", p->info.location);
    }
    buf[len - 1] = 0;
}

/* Copies a REG_MULTI_SZ-style buffer (embedded NULs, double-NUL terminated) into pool memory. */
static WCHAR *pool_strdup(const WCHAR *src, size_t chars)
{
    WCHAR *dst = ExAllocatePool(PagedPool, chars * sizeof(WCHAR));
    if (dst) memcpy(dst, src, chars * sizeof(WCHAR));
    return dst;
}

static NTSTATUS query_id(struct pdo *p, IRP *irp, BUS_QUERY_ID_TYPE type)
{
    WCHAR buf[256];
    size_t n = 0;
    int vid = p->info.desc[8] | (p->info.desc[9] << 8), pid = p->info.desc[10] | (p->info.desc[11] << 8);
    int rev = p->info.desc[12] | (p->info.desc[13] << 8);
    WCHAR *out;

    memset(buf, 0, sizeof(buf));
    switch (type) {
    case BusQueryDeviceID:
        device_id(p, buf, 128);
        n = wcslen(buf) + 1;
        break;
    case BusQueryInstanceID:
        instance_id(p, buf, 128);
        n = wcslen(buf) + 1;
        break;
    case BusQueryHardwareIDs:
        if (p->kind == PDO_HUB) {
            n = _snwprintf(buf, 128, L"USB\\ROOT_HUB30") + 1;
        } else {
            n = _snwprintf(buf, 128, L"USB\\VID_%04X&PID_%04X&REV_%04X", vid, pid, rev) + 1;
            n += _snwprintf(buf + n, 128, L"USB\\VID_%04X&PID_%04X", vid, pid) + 1;
        }
        n++;
        break;
    case BusQueryCompatibleIDs:
        if (p->kind == PDO_DEVICE) {
            n = _snwprintf(buf, 128, L"USB\\Class_%02X&SubClass_%02X&Prot_%02X",
                           p->info.desc[4], p->info.desc[5], p->info.desc[6]) + 1;
            n += _snwprintf(buf + n, 128, L"USB\\Class_%02X", p->info.desc[4]) + 1;
        }
        n = n ? n + 1 : 2;
        break;
    default:
        return irp->IoStatus.Status;
    }
    if (!(out = pool_strdup(buf, n))) return STATUS_NO_MEMORY;
    irp->IoStatus.Information = (ULONG_PTR)out;
    return STATUS_SUCCESS;
}

/* libusb takes the API from Service and the hub port from LocationInformation; nothing installs an
 * INF for these raw PDOs, so write both straight into the device's Enum key. */
static void set_device_values(struct pdo *p)
{
    WCHAR path[400], devid[128], instid[128], location[32];
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attr;
    HANDLE key;
    static const WCHAR service[] = L"WinUSB";

    device_id(p, devid, ARRAYSIZE(devid));
    instance_id(p, instid, ARRAYSIZE(instid));
    _snwprintf(path, ARRAYSIZE(path), L"\\Registry\\Machine\\System\\CurrentControlSet\\Enum\\%ls\\%ls", devid, instid);
    path[ARRAYSIZE(path) - 1] = 0;
    _snwprintf(location, ARRAYSIZE(location), L"Port_#%04u.Hub_#0001", (unsigned)p->port);
    location[ARRAYSIZE(location) - 1] = 0;

    RtlInitUnicodeString(&name, path);
    InitializeObjectAttributes(&attr, &name, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (ZwOpenKey(&key, KEY_SET_VALUE, &attr)) return;
    RtlInitUnicodeString(&name, L"Service");
    ZwSetValueKey(key, &name, 0, REG_SZ, (void *)service, sizeof(service));
    RtlInitUnicodeString(&name, L"LocationInformation");
    ZwSetValueKey(key, &name, 0, REG_SZ, location, (ULONG)((wcslen(location) + 1) * sizeof(WCHAR)));
    ZwClose(key);
}

/* ---- PDOs ---- */

static struct pdo *create_pdo(enum pdo_kind kind)
{
    static LONG index;
    WCHAR name_buf[32];
    UNICODE_STRING name;
    DEVICE_OBJECT *obj;
    struct pdo *p;

    _snwprintf(name_buf, ARRAYSIZE(name_buf), L"\\Device\\BambuUSB%ld", InterlockedIncrement(&index));
    name_buf[ARRAYSIZE(name_buf) - 1] = 0;
    RtlInitUnicodeString(&name, name_buf);
    if (IoCreateDevice(driver_obj, sizeof(*p), &name, FILE_DEVICE_USB, 0, FALSE, &obj)) return NULL;
    p = obj->DeviceExtension;
    memset(p, 0, sizeof(*p));
    p->obj = obj;
    p->kind = kind;
    obj->Flags &= ~DO_DEVICE_INITIALIZING;
    return p;
}

static struct pdo *find_port(ULONG port)
{
    LIST_ENTRY *e;
    for (e = pdo_list.Flink; e != &pdo_list; e = e->Flink) {
        struct pdo *p = CONTAINING_RECORD(e, struct pdo, entry);
        if (!p->removed && p->port == port) return p;
    }
    return NULL;
}

static void poll_devices(void)
{
    struct bs_usb_dev_info infos[MAX_PORTS];
    struct bs_usb_enum_params params = { (UINT64)(ULONG_PTR)infos, MAX_PORTS, 0 };
    BOOLEAN changed = FALSE;
    LIST_ENTRY *e;
    ULONG i, port;

    unix_call(BS_USB_ENUMERATE, &params);

    lock();
    for (e = pdo_list.Flink; e != &pdo_list; e = e->Flink) {
        struct pdo *p = CONTAINING_RECORD(e, struct pdo, entry);
        if (p->removed || p->kind == PDO_HUB) continue;
        for (i = 0; i < params.count && infos[i].id != p->info.id; i++) {}
        if (i == params.count) p->removed = changed = TRUE;
    }
    for (i = 0; i < params.count; i++) {
        struct pdo *p = NULL;
        for (e = pdo_list.Flink; e != &pdo_list; e = e->Flink) {
            p = CONTAINING_RECORD(e, struct pdo, entry);
            if (!p->removed && p->info.id == infos[i].id) break;
            p = NULL;
        }
        if (p) continue;
        for (port = 1; port <= MAX_PORTS && find_port(port); port++) {}
        if (port > MAX_PORTS || !(p = create_pdo(PDO_DEVICE))) continue;
        p->info = infos[i];
        p->port = port;
        InsertTailList(&pdo_list, &p->entry);
        changed = TRUE;
    }
    unlock();

    if (changed) IoInvalidateDeviceRelations(bus_pdo, BusRelations);
}

/* ---- IRP completion ---- */

static void complete_irp(IRP *irp, NTSTATUS status, ULONG_PTR info)
{
    KIRQL irql;

    IoAcquireCancelSpinLock(&irql);
    IoSetCancelRoutine(irp, NULL);
    IoReleaseCancelSpinLock(irql);
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
}

static void WINAPI cancel_irp(DEVICE_OBJECT *device, IRP *irp)
{
    struct bs_usb_cancel_params params = { (UINT64)(ULONG_PTR)irp->Tail.Overlay.DriverContext[0] };

    (void)device;
    IoReleaseCancelSpinLock(irp->CancelIrql);
    unix_call(BS_USB_CANCEL, &params); /* the IRP completes through the event thread */
}

static void WINAPI run_loop_thread(void *arg)
{
    (void)arg;
    unix_call(BS_USB_RUN_LOOP, NULL);
}

static void WINAPI event_thread(void *arg)
{
    static struct bs_usb_event events[256];
    struct bs_usb_wait_params params = { (UINT64)(ULONG_PTR)events, ARRAYSIZE(events), 0, 1000, 0 };
    ULONG i;

    (void)arg;
    poll_devices();
    for (;;) {
        unix_call(BS_USB_WAIT, &params);
        for (i = 0; i < params.count; i++)
            complete_irp((IRP *)(ULONG_PTR)events[i].cookie, events[i].status, events[i].bytes);
        if (params.poll_due) poll_devices();
    }
}

static void start_thread(PKSTART_ROUTINE func)
{
    HANDLE thread;
    if (!PsCreateSystemThread(&thread, THREAD_ALL_ACCESS, NULL, NULL, NULL, func, NULL)) ZwClose(thread);
}

/* ---- PnP ---- */

static NTSTATUS fdo_pnp(IRP *irp)
{
    IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
    LIST_ENTRY *e;

    switch (stack->MinorFunction) {
    case IRP_MN_START_DEVICE:
        if (!hub && (hub = create_pdo(PDO_HUB))) {
            lock();
            InsertTailList(&pdo_list, &hub->entry);
            unlock();
        }
        start_thread(run_loop_thread);
        start_thread(event_thread);
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;

    case IRP_MN_QUERY_DEVICE_RELATIONS:
    {
        DEVICE_RELATIONS *rel;
        ULONG n = 0;

        if (stack->Parameters.QueryDeviceRelations.Type != BusRelations) break;
        lock();
        for (e = pdo_list.Flink; e != &pdo_list; e = e->Flink) n++;
        if ((rel = ExAllocatePool(PagedPool, FIELD_OFFSET(DEVICE_RELATIONS, Objects[n ? n : 1])))) {
            rel->Count = 0;
            for (e = pdo_list.Flink; e != &pdo_list; e = e->Flink) {
                struct pdo *p = CONTAINING_RECORD(e, struct pdo, entry);
                if (p->removed) continue;
                ObReferenceObject(p->obj);
                rel->Objects[rel->Count++] = p->obj;
            }
        }
        unlock();
        irp->IoStatus.Information = (ULONG_PTR)rel;
        irp->IoStatus.Status = rel ? STATUS_SUCCESS : STATUS_NO_MEMORY;
        break;
    }

    case IRP_MN_SURPRISE_REMOVAL:
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;

    case IRP_MN_REMOVE_DEVICE:
    {
        NTSTATUS ret;
        /* only at prefix shutdown; winedevice exits right after, so the threads are left running */
        irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(irp);
        ret = IoCallDriver(bus_pdo, irp);
        IoDetachDevice(bus_pdo);
        IoDeleteDevice(bus_fdo);
        return ret;
    }
    }

    IoSkipCurrentIrpStackLocation(irp);
    return IoCallDriver(bus_pdo, irp);
}

static void set_interface(struct pdo *p, BOOLEAN enable)
{
    if (enable && !p->link.Buffer &&
        !IoRegisterDeviceInterface(p->obj, p->kind == PDO_HUB ? &GUID_DEVINTERFACE_USB_HUB : &GUID_DEVINTERFACE_USB_DEVICE,
                                   NULL, &p->link))
        IoSetDeviceInterfaceState(&p->link, TRUE);
    else if (!enable && p->link.Buffer) {
        IoSetDeviceInterfaceState(&p->link, FALSE);
        RtlFreeUnicodeString(&p->link);
        p->link.Buffer = NULL;
    }
}

static NTSTATUS pdo_pnp(struct pdo *p, IRP *irp)
{
    IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS status = irp->IoStatus.Status;

    switch (stack->MinorFunction) {
    case IRP_MN_QUERY_ID:
        status = query_id(p, irp, stack->Parameters.QueryId.IdType);
        break;

    case IRP_MN_QUERY_CAPABILITIES:
        stack->Parameters.DeviceCapabilities.Capabilities->RawDeviceOK = 1;
        stack->Parameters.DeviceCapabilities.Capabilities->Removable = p->kind == PDO_DEVICE;
        status = STATUS_SUCCESS;
        break;

    case IRP_MN_START_DEVICE:
        if (p->kind == PDO_DEVICE) set_device_values(p);
        set_interface(p, TRUE);
        status = STATUS_SUCCESS;
        break;

    case IRP_MN_SURPRISE_REMOVAL:
        set_interface(p, FALSE);
        status = STATUS_SUCCESS;
        break;

    case IRP_MN_REMOVE_DEVICE:
    {
        struct bs_usb_dev_params params = { p->info.id, 0, 0, 0, 0 };

        set_interface(p, FALSE);
        lock();
        RemoveEntryList(&p->entry);
        if (p == hub) hub = NULL;
        unlock();
        if (p->kind == PDO_DEVICE) unix_call(BS_USB_RELEASE, &params);
        irp->IoStatus.Status = STATUS_SUCCESS;
        IoCompleteRequest(irp, IO_NO_INCREMENT);
        IoDeleteDevice(p->obj);
        return STATUS_SUCCESS;
    }
    }

    irp->IoStatus.Status = status;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS WINAPI dispatch_pnp(DEVICE_OBJECT *device, IRP *irp)
{
    if (device == bus_fdo) return fdo_pnp(irp);
    return pdo_pnp(device->DeviceExtension, irp);
}

/* ---- create / close ---- */

static NTSTATUS finish(IRP *irp, NTSTATUS status, ULONG_PTR info)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS WINAPI dispatch_create(DEVICE_OBJECT *device, IRP *irp)
{
    struct pdo *p = device->DeviceExtension;
    struct bs_usb_dev_params params = { 0 };

    if (device == bus_fdo || p->kind == PDO_HUB) return finish(irp, STATUS_SUCCESS, 0);
    if (p->removed) return finish(irp, STATUS_NO_SUCH_DEVICE, 0);
    params.id = p->info.id;
    unix_call(BS_USB_OPEN, &params);
    return finish(irp, params.status, 0);
}

static NTSTATUS WINAPI dispatch_close(DEVICE_OBJECT *device, IRP *irp)
{
    struct pdo *p = device->DeviceExtension;
    struct bs_usb_dev_params params = { 0 };

    if (device != bus_fdo && p->kind == PDO_DEVICE) {
        params.id = p->info.id;
        unix_call(BS_USB_CLOSE, &params);
    }
    return finish(irp, STATUS_SUCCESS, 0);
}

static NTSTATUS WINAPI dispatch_cleanup(DEVICE_OBJECT *device, IRP *irp)
{
    (void)device;
    return finish(irp, STATUS_SUCCESS, 0);
}

/* ---- hub IOCTLs ---- */

static NTSTATUS hub_ioctl(IRP *irp, ULONG code, void *buf, ULONG in_len, ULONG out_len)
{
    struct pdo *p;
    ULONG port;

    switch (code) {
    case IOCTL_USB_GET_NODE_INFORMATION:
    {
        USB_NODE_INFORMATION *info = buf;
        if (out_len < sizeof(*info)) return finish(irp, STATUS_BUFFER_TOO_SMALL, 0);
        memset(info, 0, sizeof(*info));
        info->NodeType = UsbHub;
        info->u.HubInformation.HubDescriptor.bDescriptorLength = 9;
        info->u.HubInformation.HubDescriptor.bDescriptorType = 0x2a; /* SuperSpeed hub */
        info->u.HubInformation.HubDescriptor.bNumberOfPorts = MAX_PORTS;
        return finish(irp, STATUS_SUCCESS, sizeof(*info));
    }

    case IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX:
    {
        USB_NODE_CONNECTION_INFORMATION_EX *conn = buf;
        if (in_len < sizeof(ULONG) || out_len < sizeof(*conn)) return finish(irp, STATUS_BUFFER_TOO_SMALL, 0);
        port = conn->ConnectionIndex;
        memset(conn, 0, sizeof(*conn));
        conn->ConnectionIndex = port;
        lock();
        if ((p = find_port(port)) && p->kind == PDO_DEVICE) {
            memcpy(&conn->DeviceDescriptor, p->info.desc, sizeof(conn->DeviceDescriptor));
            conn->CurrentConfigurationValue = p->info.config_value;
            conn->Speed = p->info.speed >= BS_SPEED_SUPER ? UsbSuperSpeed : p->info.speed;
            conn->DeviceAddress = p->info.address;
            conn->ConnectionStatus = DeviceConnected;
        }
        unlock();
        return finish(irp, STATUS_SUCCESS, sizeof(*conn));
    }

    case IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2:
    {
        USB_NODE_CONNECTION_INFORMATION_EX_V2 *v2 = buf;
        if (in_len < sizeof(*v2) || out_len < sizeof(*v2)) return finish(irp, STATUS_BUFFER_TOO_SMALL, 0);
        port = v2->ConnectionIndex;
        memset(v2, 0, sizeof(*v2));
        v2->ConnectionIndex = port;
        v2->Length = sizeof(*v2);
        v2->SupportedUsbProtocols.ul = 0x7; /* USB 1.1 / 2.0 / 3.0 */
        lock();
        if ((p = find_port(port)) && p->kind == PDO_DEVICE && p->info.speed >= BS_SPEED_SUPER) {
            v2->Flags.DeviceIsOperatingAtSuperSpeedOrHigher = 1;
            v2->Flags.DeviceIsSuperSpeedCapableOrHigher = 1;
            if (p->info.speed >= BS_SPEED_SUPER_PLUS) {
                v2->Flags.DeviceIsOperatingAtSuperSpeedPlusOrHigher = 1;
                v2->Flags.DeviceIsSuperSpeedPlusCapableOrHigher = 1;
            }
        }
        unlock();
        return finish(irp, STATUS_SUCCESS, sizeof(*v2));
    }

    case IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION:
    {
        USB_DESCRIPTOR_REQUEST *req = buf;
        struct bs_usb_desc_params params = { 0 };
        USHORT wlen;

        if (in_len < sizeof(*req) || out_len < sizeof(*req)) return finish(irp, STATUS_BUFFER_TOO_SMALL, 0);
        lock();
        p = find_port(req->ConnectionIndex);
        if (p && p->kind == PDO_DEVICE) params.id = p->info.id;
        unlock();
        if (!params.id) return finish(irp, STATUS_NO_SUCH_DEVICE, 0);
        wlen = req->SetupPacket.wLength;
        memcpy(params.setup, &req->SetupPacket, sizeof(params.setup));
        params.buf = (UINT64)(ULONG_PTR)req->Data;
        params.len = wlen < out_len - sizeof(*req) ? wlen : out_len - sizeof(*req);
        unix_call(BS_USB_GET_DESCRIPTOR, &params);
        if (params.status) return finish(irp, params.status, 0);
        return finish(irp, STATUS_SUCCESS, sizeof(*req) + params.ret_len);
    }
    }
    return finish(irp, STATUS_NOT_SUPPORTED, 0);
}

/* ---- device IOCTLs (from winusb.dll) ---- */

static NTSTATUS submit(struct pdo *p, IRP *irp, const struct bs_usb_ioctl *hdr, BOOLEAN control,
                       void *buf, ULONG len)
{
    struct bs_usb_submit_params params = { 0 };
    LONG64 xid = InterlockedIncrement64(&next_xid);

    params.id = p->info.id;
    params.xid = (UINT64)xid;
    params.cookie = (UINT64)(ULONG_PTR)irp;
    params.buf = (UINT64)(ULONG_PTR)buf;
    params.len = len;
    params.endpoint = hdr->endpoint;
    params.control = control;
    memcpy(params.setup, hdr->setup, sizeof(params.setup));

    irp->Tail.Overlay.DriverContext[0] = (void *)(ULONG_PTR)xid;
    IoMarkIrpPending(irp);
    IoSetCancelRoutine(irp, cancel_irp);
    unix_call(BS_USB_SUBMIT, &params);
    if (params.status != STATUS_PENDING) {
        complete_irp(irp, params.status, 0);
    } else if (irp->Cancel) {
        /* cancelled before the unix side knew this xid */
        struct bs_usb_cancel_params cancel = { (UINT64)xid };
        unix_call(BS_USB_CANCEL, &cancel);
    }
    return STATUS_PENDING;
}

static NTSTATUS device_ioctl(struct pdo *p, IRP *irp, ULONG code, void *buf, ULONG in_len, ULONG out_len)
{
    struct bs_usb_ioctl hdr;
    struct bs_usb_dev_params params = { 0 };
    char *data = (char *)buf + sizeof(hdr);
    ULONG wlen;

    if (in_len < sizeof(hdr)) return finish(irp, STATUS_INVALID_PARAMETER, 0);
    if (p->removed) return finish(irp, STATUS_DEVICE_NOT_CONNECTED, 0);
    memcpy(&hdr, buf, sizeof(hdr)); /* SystemBuffer doubles as the IN data buffer */
    params.id = p->info.id;

    switch (code) {
    case IOCTL_BS_USB_CONTROL:
        wlen = hdr.setup[6] | (hdr.setup[7] << 8);
        if (hdr.setup[0] & 0x80) return submit(p, irp, &hdr, TRUE, buf, wlen < out_len ? wlen : out_len);
        return submit(p, irp, &hdr, TRUE, data, wlen < in_len - sizeof(hdr) ? wlen : in_len - sizeof(hdr));
    case IOCTL_BS_USB_READ_PIPE:
        return submit(p, irp, &hdr, FALSE, buf, out_len);
    case IOCTL_BS_USB_WRITE_PIPE:
        return submit(p, irp, &hdr, FALSE, data, in_len - sizeof(hdr));
    case IOCTL_BS_USB_ABORT_PIPE:
        params.arg0 = hdr.endpoint;
        unix_call(BS_USB_ABORT_PIPE, &params);
        return finish(irp, params.status, 0);
    case IOCTL_BS_USB_RESET_PIPE:
        params.arg0 = hdr.endpoint;
        unix_call(BS_USB_RESET_PIPE, &params);
        return finish(irp, params.status, 0);
    case IOCTL_BS_USB_SET_ALT:
        params.arg0 = hdr.iface;
        params.arg1 = hdr.alt;
        unix_call(BS_USB_SET_ALT, &params);
        return finish(irp, params.status, 0);
    }
    return finish(irp, STATUS_NOT_SUPPORTED, 0);
}

static NTSTATUS WINAPI dispatch_ioctl(DEVICE_OBJECT *device, IRP *irp)
{
    IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation(irp);
    ULONG code = stack->Parameters.DeviceIoControl.IoControlCode;
    ULONG in_len = stack->Parameters.DeviceIoControl.InputBufferLength;
    ULONG out_len = stack->Parameters.DeviceIoControl.OutputBufferLength;
    void *buf = irp->AssociatedIrp.SystemBuffer;
    struct pdo *p = device->DeviceExtension;

    if (device == bus_fdo) return finish(irp, STATUS_NOT_SUPPORTED, 0);
    if (p->kind == PDO_HUB) return hub_ioctl(irp, code, buf, in_len, out_len);
    return device_ioctl(p, irp, code, buf, in_len, out_len);
}

/* ---- driver ---- */

static NTSTATUS WINAPI add_device(DRIVER_OBJECT *driver, DEVICE_OBJECT *pdo)
{
    NTSTATUS status;

    if (bus_fdo) return STATUS_SUCCESS;
    if ((status = IoCreateDevice(driver, 0, NULL, FILE_DEVICE_BUS_EXTENDER, 0, FALSE, &bus_fdo))) return status;
    IoAttachDeviceToDeviceStack(bus_fdo, pdo);
    bus_pdo = pdo;
    bus_fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static void WINAPI driver_unload(DRIVER_OBJECT *driver)
{
    (void)driver;
}

NTSTATUS WINAPI DriverEntry(DRIVER_OBJECT *driver, UNICODE_STRING *path)
{
    NTSTATUS status;

    (void)path;
    if ((status = init_unix_call())) return status;

    driver_obj = driver;
    InitializeListHead(&pdo_list);
    KeInitializeMutex(&pdo_lock, 0);
    driver->DriverExtension->AddDevice = add_device;
    driver->DriverUnload = driver_unload;
    driver->MajorFunction[IRP_MJ_PNP] = dispatch_pnp;
    driver->MajorFunction[IRP_MJ_CREATE] = dispatch_create;
    driver->MajorFunction[IRP_MJ_CLOSE] = dispatch_close;
    driver->MajorFunction[IRP_MJ_CLEANUP] = dispatch_cleanup;
    driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = dispatch_ioctl;
    return STATUS_SUCCESS;
}
