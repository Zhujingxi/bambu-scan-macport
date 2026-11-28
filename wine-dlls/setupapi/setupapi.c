/* setupapi.dll proxy: forwards every export to Wine's original (shipped as setupapw.dll, see rename_original.py) and
 * fills the two gaps that stop libusb's WinUSB backend from seeing wineusb.sys devices:
 *   - SPDRP_ENUMERATOR_NAME is unimplemented, and libusb aborts enumeration when a hub lacks it;
 *   - CM_Get_Parent is a stub, so libusb cannot find the hub a device hangs off. */

#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <string.h>

typedef BOOL (WINAPI *get_property_a_fn)(HDEVINFO, PSP_DEVINFO_DATA, DWORD, PDWORD, PBYTE, DWORD, PDWORD);
typedef BOOL (WINAPI *get_instance_id_a_fn)(HDEVINFO, PSP_DEVINFO_DATA, PSTR, DWORD, PDWORD);
typedef CONFIGRET (WINAPI *get_device_id_a_fn)(DEVINST, PSTR, ULONG, ULONG);
typedef CONFIGRET (WINAPI *locate_devnode_a_fn)(PDEVINST, DEVINSTID_A, ULONG);
typedef CONFIGRET (WINAPI *iface_list_size_a_fn)(PULONG, LPGUID, DEVINSTID_A, ULONG);

/* must match wineusb.sys */
static const char hub_id[] = "USB\\ROOT_HUB30\\BAMBUSCAN";
static GUID usb_device_iface = { 0xa5dcbf10, 0x6530, 0x11d2, { 0x90, 0x1f, 0x00, 0xc0, 0x4f, 0xb9, 0x51, 0xed } };

static void *real(const char *name)
{
    static HMODULE module;
    if (!module) module = LoadLibraryW(L"setupapw.dll");
    return module ? (void *)GetProcAddress(module, name) : NULL;
}

BOOL WINAPI bs_SetupDiGetDeviceRegistryPropertyA(HDEVINFO set, PSP_DEVINFO_DATA data, DWORD prop, PDWORD type,
                                                 PBYTE buf, DWORD size, PDWORD required)
{
    char id[MAX_DEVICE_ID_LEN], *sep;
    DWORD len;

    if (prop != SPDRP_ENUMERATOR_NAME)
        return ((get_property_a_fn)real("SetupDiGetDeviceRegistryPropertyA"))(set, data, prop, type, buf, size, required);

    /* as on Windows: the enumerator is the instance ID up to the first backslash */
    if (!((get_instance_id_a_fn)real("SetupDiGetDeviceInstanceIdA"))(set, data, id, sizeof(id), NULL)) return FALSE;
    if ((sep = strchr(id, '\\'))) *sep = 0;
    len = (DWORD)strlen(id) + 1;
    if (type) *type = REG_SZ;
    if (required) *required = len;
    if (!buf || size < len) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    memcpy(buf, id, len);
    return TRUE;
}

CONFIGRET WINAPI bs_CM_Get_Parent(PDEVINST parent, DEVINST child, ULONG flags)
{
    char id[MAX_DEVICE_ID_LEN];
    ULONG size = 0;

    (void)flags;
    if (!parent) return CR_INVALID_POINTER;
    *parent = 0;
    if (((get_device_id_a_fn)real("CM_Get_Device_IDA"))(child, id, sizeof(id), 0)) return CR_NO_SUCH_DEVNODE;

    /* wineusb.sys is the only USB enumerator in the prefix: its devices all sit on its one root hub */
    if (_strnicmp(id, "USB\\", 4) || !_strnicmp(id, hub_id, sizeof(hub_id) - 1)) return CR_NO_SUCH_DEVNODE;
    /* stale Enum keys of unplugged devices stay listed; give them no parent so they can't claim
     * the hub port of a live device */
    if (((iface_list_size_a_fn)real("CM_Get_Device_Interface_List_SizeA"))(&size, &usb_device_iface, id,
                                                                           CM_GET_DEVICE_INTERFACE_LIST_PRESENT)
        || size <= 1)
        return CR_NO_SUCH_DEVNODE;
    return ((locate_devnode_a_fn)real("CM_Locate_DevNodeA"))(parent, (DEVINSTID_A)hub_id, CM_LOCATE_DEVNODE_NORMAL);
}
