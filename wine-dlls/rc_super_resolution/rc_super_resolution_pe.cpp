#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unordered_map>
#include <string>
#include <vector>

#include "../../include/bambuscan_protocol.h"
#include "rc_super_resolution_unix.h"

namespace {

typedef LONG (NTAPI *PFN_NtQueryVirtualMemory)(
    HANDLE ProcessHandle,
    PVOID BaseAddress,
    UINT MemoryInformationClass,
    PVOID MemoryInformation,
    SIZE_T MemoryInformationLength,
    PSIZE_T ReturnLength);

typedef LONG (WINAPI *PFN_wine_unix_call_dispatcher)(
    UINT64 handle,
    UINT32 code,
    PVOID args);

struct MsvcString {
    union {
        char  buf[16];
        char *ptr;
    } u;
    uint64_t size;
    uint64_t res;
};

struct VendorLayout16 {
    void    *impl;
    uint8_t  initialized;
    uint8_t  pad[7];
};
static_assert(sizeof(VendorLayout16) == 16, "Vendor layout size must match 16 bytes");
static_assert(sizeof(MsvcString) == 32, "MSVC x64 std::string size must match 32 bytes");

struct SharedInstance {
    uint64_t id;
    uint32_t kind;
    uint32_t refcount;
    bool     initialized;
    std::string model_path;
};

struct InstanceBinding {
    uint32_t        kind;
    SharedInstance *shared;
};

static CRITICAL_SECTION g_lock;
static bool             g_lock_init = false;
static HMODULE          g_self_module = nullptr;
static UINT64           g_unix_handle = 0;
static PFN_wine_unix_call_dispatcher g_unix_dispatcher = nullptr;
static uint64_t         g_next_instance_id = 1;
static std::unordered_map<void *, InstanceBinding> g_instances;

static void init_lock_once() {
    if (!g_lock_init) {
        InitializeCriticalSection(&g_lock);
        g_lock_init = true;
    }
}

static bool ensure_unixlib() {
    if (g_unix_handle != 0 && g_unix_dispatcher != nullptr) {
        return true;
    }
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return false;

    if (g_unix_handle == 0 && g_self_module != nullptr) {
        auto pNtQvm = reinterpret_cast<PFN_NtQueryVirtualMemory>(
            reinterpret_cast<void *>(GetProcAddress(ntdll, "NtQueryVirtualMemory")));
        if (pNtQvm) {
            UINT64 h = 0;
            LONG st = pNtQvm(reinterpret_cast<HANDLE>(static_cast<LONG_PTR>(-1)),
                             static_cast<PVOID>(g_self_module),
                             1000u /* MemoryWineUnixFuncs */,
                             &h,
                             sizeof(h),
                             nullptr);
            if (st == 0 && h != 0) {
                g_unix_handle = h;
            }
        }
    }

    if (g_unix_dispatcher == nullptr) {
        void * volatile *pdisp = reinterpret_cast<void * volatile *>(
            GetProcAddress(ntdll, "__wine_unix_call_dispatcher"));
        if (pdisp && *pdisp) {
            g_unix_dispatcher = reinterpret_cast<PFN_wine_unix_call_dispatcher>(*pdisp);
        }
    }

    return g_unix_handle != 0 && g_unix_dispatcher != nullptr;
}

static bool extract_msvc_string(const MsvcString *s, std::string &out) {
    if (!s) return false;
    uint64_t sz  = s->size;
    uint64_t res = s->res;
    if (sz > 65536u || sz > res) return false;
    const char *src = (res <= 15u) ? s->u.buf : s->u.ptr;
    if (sz > 0 && !src) return false;
    if (sz == 0) {
        out.clear();
        return true;
    }
    out.assign(src, static_cast<size_t>(sz));
    return true;
}

static uint32_t read_env_sr_mode() {
    char buf[32] = {0};
    DWORD n = GetEnvironmentVariableA("BAMBUSCAN_SR_MODE", buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return 0;
    if (_stricmp(buf, "metal") == 0) return 1;
    if (_stricmp(buf, "fallback") == 0) return 2;
    return 0;
}

static void sync_vendor_layout(void *self, SharedInstance *sh) {
    if (!self) return;
    VendorLayout16 *v = static_cast<VendorLayout16 *>(self);
    v->impl        = sh;
    v->initialized = (sh && sh->initialized) ? 1u : 0u;
}

static void release_shared_locked(SharedInstance *sh, uint64_t *destroy_id_out) {
    if (!sh) return;
    if (sh->refcount > 0) {
        --sh->refcount;
    }
    if (sh->refcount == 0) {
        if (sh->initialized && destroy_id_out) {
            *destroy_id_out = sh->id;
        }
        delete sh;
    }
}

static void send_unix_destroy(uint64_t id) {
    if (id == 0 || !ensure_unixlib()) return;
    SrUnixDestroyArgs dargs{};
    dargs.instance_id = id;
    g_unix_dispatcher(g_unix_handle, SR_UNIX_DESTROY, &dargs);
}

static void sr_construct_default(void *self, uint32_t kind) {
    if (!self) return;
    init_lock_once();
    uint64_t old_destroy = 0;

    EnterCriticalSection(&g_lock);
    auto it = g_instances.find(self);
    if (it != g_instances.end()) {
        release_shared_locked(it->second.shared, &old_destroy);
        g_instances.erase(it);
    }
    SharedInstance *sh = new SharedInstance();
    sh->id          = g_next_instance_id++;
    sh->kind        = kind;
    sh->refcount    = 1;
    sh->initialized = false;
    g_instances[self] = InstanceBinding{ kind, sh };
    sync_vendor_layout(self, sh);
    LeaveCriticalSection(&g_lock);

    if (old_destroy != 0) {
        send_unix_destroy(old_destroy);
    }
}

static void sr_init_impl(void *self, uint32_t kind, const MsvcString *path_str) {
    if (!self) return;
    init_lock_once();

    std::string path;
    if (!extract_msvc_string(path_str, path)) {
        return;
    }

    uint64_t old_destroy = 0;
    uint64_t target_id   = 0;

    EnterCriticalSection(&g_lock);
    auto it = g_instances.find(self);
    SharedInstance *sh = nullptr;
    if (it == g_instances.end() || !it->second.shared) {
        sh = new SharedInstance();
        sh->id       = g_next_instance_id++;
        sh->kind     = kind;
        sh->refcount = 1;
        g_instances[self] = InstanceBinding{ kind, sh };
    } else if (it->second.shared->refcount > 1) {
        /* Copy-on-init so aliases keep their prior initialized state cleanly */
        release_shared_locked(it->second.shared, &old_destroy);
        sh = new SharedInstance();
        sh->id       = g_next_instance_id++;
        sh->kind     = kind;
        sh->refcount = 1;
        it->second.shared = sh;
    } else {
        sh = it->second.shared;
        sh->kind = kind;
    }
    sh->model_path  = path;
    sh->initialized = false;
    target_id       = sh->id;
    sync_vendor_layout(self, sh);
    LeaveCriticalSection(&g_lock);

    if (old_destroy != 0) {
        send_unix_destroy(old_destroy);
    }

    if (!ensure_unixlib()) {
        return;
    }

    SrUnixInitArgs iargs{};
    iargs.instance_id = target_id;
    iargs.model_kind  = kind;
    iargs.path_len    = static_cast<uint32_t>(path.size());
    iargs.path_ptr    = reinterpret_cast<uint64_t>(path.data());
    LONG st = g_unix_dispatcher(g_unix_handle, SR_UNIX_INIT, &iargs);

    bool destroyed_during_init = false;
    EnterCriticalSection(&g_lock);
    auto it2 = g_instances.find(self);
    if (it2 != g_instances.end() && it2->second.shared && it2->second.shared->id == target_id) {
        it2->second.shared->initialized = (st == 0 && iargs.out_status == BS_OK);
        sync_vendor_layout(self, it2->second.shared);
    } else if (st == 0 && iargs.out_status == BS_OK) {
        destroyed_during_init = true;
    }
    LeaveCriticalSection(&g_lock);
    if (destroyed_during_init) {
        send_unix_destroy(target_id);
    }
}

static void sr_destroy_impl(void *self) {
    if (!self) return;
    init_lock_once();
    uint64_t destroy_id = 0;

    EnterCriticalSection(&g_lock);
    auto it = g_instances.find(self);
    if (it != g_instances.end()) {
        release_shared_locked(it->second.shared, &destroy_id);
        g_instances.erase(it);
    }
    sync_vendor_layout(self, nullptr);
    LeaveCriticalSection(&g_lock);

    if (destroy_id != 0) {
        send_unix_destroy(destroy_id);
    }
}

static void *sr_assign_impl(void *self, const void *other, uint32_t kind) {
    if (!self) return self;
    if (self == other) return self;
    init_lock_once();
    uint64_t destroy_id = 0;

    EnterCriticalSection(&g_lock);
    SharedInstance *src_sh = nullptr;
    auto oit = g_instances.find(const_cast<void *>(other));
    if (oit != g_instances.end()) {
        src_sh = oit->second.shared;
    }

    auto sit = g_instances.find(self);
    if (sit != g_instances.end()) {
        release_shared_locked(sit->second.shared, &destroy_id);
        g_instances.erase(sit);
    }

    if (src_sh) {
        ++src_sh->refcount;
        g_instances[self] = InstanceBinding{ kind, src_sh };
        sync_vendor_layout(self, src_sh);
    } else {
        SharedInstance *sh = new SharedInstance();
        sh->id          = g_next_instance_id++;
        sh->kind        = kind;
        sh->refcount    = 1;
        sh->initialized = false;
        g_instances[self] = InstanceBinding{ kind, sh };
        sync_vendor_layout(self, sh);
    }
    LeaveCriticalSection(&g_lock);

    if (destroy_id != 0) {
        send_unix_destroy(destroy_id);
    }
    return self;
}

static void sr_process_impl(void *self, uint32_t kind, uint32_t scale,
                            const uint8_t *src, uint8_t *dst, int width, int height) {
    if (!self || !src || !dst || width <= 0 || height <= 0) {
        return;
    }
    if (!ensure_unixlib()) {
        return;
    }
    init_lock_once();

    uint64_t inst_id = 0;
    bool     is_init = false;
    EnterCriticalSection(&g_lock);
    auto it = g_instances.find(self);
    if (it != g_instances.end() && it->second.shared) {
        inst_id = it->second.shared->id;
        is_init = it->second.shared->initialized;
    }
    LeaveCriticalSection(&g_lock);

    if (inst_id == 0 || !is_init) {
        return;
    }

    uint64_t src_bytes64 = static_cast<uint64_t>(width) * static_cast<uint64_t>(height) * 3ull;
    uint64_t dst_bytes64 = static_cast<uint64_t>(width) * scale *
                           static_cast<uint64_t>(height) * scale * 3ull;
    if (src_bytes64 > 0x7FFFFFFFull || dst_bytes64 > 0x7FFFFFFFull) {
        return;
    }

    SrUnixProcessArgs pargs{};
    pargs.instance_id  = inst_id;
    pargs.model_kind   = kind;
    pargs.width        = static_cast<uint32_t>(width);
    pargs.height       = static_cast<uint32_t>(height);
    pargs.channels     = 3u;
    pargs.scale_factor = scale;
    pargs.mode         = read_env_sr_mode();
    pargs.src_ptr      = reinterpret_cast<uint64_t>(src);
    pargs.src_bytes    = static_cast<uint32_t>(src_bytes64);
    pargs.dst_bytes    = static_cast<uint32_t>(dst_bytes64);
    pargs.dst_ptr      = reinterpret_cast<uint64_t>(dst);

    g_unix_dispatcher(g_unix_handle, SR_UNIX_PROCESS, &pargs);
}

} /* namespace */

extern "C" {

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    (void)lpvReserved;
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
        g_self_module = hinstDLL;
        init_lock_once();
        if (ensure_unixlib()) {
            g_unix_dispatcher(g_unix_handle, SR_UNIX_ATTACH, nullptr);
        }
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        if (g_lock_init) {
            std::vector<uint64_t> destroy_ids;
            EnterCriticalSection(&g_lock);
            for (auto &kv : g_instances) {
                uint64_t did = 0;
                release_shared_locked(kv.second.shared, &did);
                if (did != 0) destroy_ids.push_back(did);
            }
            g_instances.clear();
            LeaveCriticalSection(&g_lock);
            if (!lpvReserved) {
                for (uint64_t did : destroy_ids) {
                    send_unix_destroy(did);
                }
                DeleteCriticalSection(&g_lock);
                g_lock_init = false;
            }
        }
    }
    return TRUE;
}

__attribute__((ms_abi)) void *wrap_nafnet_ctor_path(void *self, const void *model_path) {
    sr_construct_default(self, BS_SR_MODEL_NAFNET);
    sr_init_impl(self, BS_SR_MODEL_NAFNET, static_cast<const MsvcString *>(model_path));
    return self;
}

__attribute__((ms_abi)) void *wrap_nafnet_ctor_default(void *self) {
    sr_construct_default(self, BS_SR_MODEL_NAFNET);
    return self;
}

__attribute__((ms_abi)) void *wrap_resrgan_ctor_path(void *self, const void *model_path) {
    sr_construct_default(self, BS_SR_MODEL_RESRGAN);
    sr_init_impl(self, BS_SR_MODEL_RESRGAN, static_cast<const MsvcString *>(model_path));
    return self;
}

__attribute__((ms_abi)) void *wrap_resrgan_ctor_default(void *self) {
    sr_construct_default(self, BS_SR_MODEL_RESRGAN);
    return self;
}

__attribute__((ms_abi)) void wrap_nafnet_dtor(void *self) {
    sr_destroy_impl(self);
}

__attribute__((ms_abi)) void wrap_resrgan_dtor(void *self) {
    sr_destroy_impl(self);
}

__attribute__((ms_abi)) void *wrap_nafnet_assign(void *self, const void *other) {
    return sr_assign_impl(self, other, BS_SR_MODEL_NAFNET);
}

__attribute__((ms_abi)) void *wrap_resrgan_assign(void *self, const void *other) {
    return sr_assign_impl(self, other, BS_SR_MODEL_RESRGAN);
}

__attribute__((ms_abi)) void wrap_nafnet_init(void *self, const void *model_path) {
    sr_init_impl(self, BS_SR_MODEL_NAFNET, static_cast<const MsvcString *>(model_path));
}

__attribute__((ms_abi)) void wrap_resrgan_init(void *self, const void *model_path) {
    sr_init_impl(self, BS_SR_MODEL_RESRGAN, static_cast<const MsvcString *>(model_path));
}

__attribute__((ms_abi)) void wrap_nafnet_process(
    void *self, const uint8_t *src, uint8_t *dst, int width, int height) {
    sr_process_impl(self, BS_SR_MODEL_NAFNET, 1u, src, dst, width, height);
}

__attribute__((ms_abi)) void wrap_resrgan_process(
    void *self, const uint8_t *src, uint8_t *dst, int width, int height) {
    sr_process_impl(self, BS_SR_MODEL_RESRGAN, 2u, src, dst, width, height);
}

} /* extern "C" */
