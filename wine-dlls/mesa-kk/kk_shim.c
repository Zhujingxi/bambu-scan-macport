/* libMoltenVK.dylib stand-in that points Wine's Vulkan at Mesa's KosmicKrisp ICD (libvulkan_kosmickrisp.dylib).
 * Wine 11 dlopens libMoltenVK.dylib and dlsyms vkGetInstanceProcAddr, vkGetDeviceProcAddr and (to pick
 * VK_EXT_metal_surface) vkCreateMetalSurfaceEXT. It also resolves instance functions with a NULL instance
 * or before their extension is enabled: MoltenVK returns them anyway, a Mesa ICD returns NULL. */
#include <stddef.h>
#include <stdint.h>

#define EXPORT __attribute__((visibility("default")))

typedef void (*PFN_vkVoidFunction)(void);
typedef PFN_vkVoidFunction (*PFN_gdpa)(void *device, const char *name);
typedef int (*PFN_create_instance)(const void *info, const void *allocator, void **instance);
typedef int (*PFN_enum_exts)(const char *layer, uint32_t *count, void *props);
typedef int (*PFN_create_surface)(void *instance, const void *info, const void *allocator, void *surface);
struct ext_props { char name[256]; uint32_t version; };

PFN_vkVoidFunction vk_icdGetInstanceProcAddr(void *instance, const char *name);

/* Mesa's instance-level entry points are the same for every instance, so a private instance with every
 * extension enabled can resolve them all */
static void *helper_instance(void)
{
    static void *instance;
    if (!instance) {
        static struct ext_props props[64];
        static const char *names[64];
        uint32_t count = 64;
        struct { uint32_t sType; const void *pNext; uint32_t flags; const void *app; uint32_t layers;
                 const char *const *layer_names; uint32_t exts; const char *const *ext_names; }
            info = { 1 /* VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO */ };
        PFN_enum_exts enum_exts = (PFN_enum_exts)vk_icdGetInstanceProcAddr(NULL, "vkEnumerateInstanceExtensionProperties");
        PFN_create_instance create = (PFN_create_instance)vk_icdGetInstanceProcAddr(NULL, "vkCreateInstance");
        if (enum_exts(NULL, &count, props) < 0) count = 0;
        for (uint32_t i = 0; i < count; i++) names[i] = props[i].name;
        info.exts = count;
        info.ext_names = names;
        if (create(&info, NULL, &instance)) instance = NULL;
    }
    return instance;
}

EXPORT PFN_vkVoidFunction vkGetInstanceProcAddr(void *instance, const char *name)
{
    PFN_vkVoidFunction f = vk_icdGetInstanceProcAddr(instance, name);
    if (!f && helper_instance()) f = vk_icdGetInstanceProcAddr(helper_instance(), name);
    return f;
}

/* the ICD has one vkGetDeviceProcAddr for all devices */
EXPORT PFN_vkVoidFunction vkGetDeviceProcAddr(void *device, const char *name)
{
    static PFN_gdpa gdpa;
    if (!gdpa && helper_instance()) gdpa = (PFN_gdpa)vk_icdGetInstanceProcAddr(helper_instance(), "vkGetDeviceProcAddr");
    return gdpa ? gdpa(device, name) : NULL;
}

EXPORT int vkCreateMetalSurfaceEXT(void *instance, const void *info, const void *allocator, void *surface)
{
    return ((PFN_create_surface)vkGetInstanceProcAddr(instance, "vkCreateMetalSurfaceEXT"))(instance, info, allocator, surface);
}
