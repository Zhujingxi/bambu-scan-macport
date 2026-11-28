/* vkfmtprobe: which image usage/flag bits the Vulkan driver (MoltenVK via winevulkan) rejects for depth
   formats. zink allocates GL depth/stencil buffers with these; one rejected bit makes every packed
   depth-stencil FBO incomplete. Declares the few Vulkan entry points it needs (no SDK headers here).
   usage: vkfmtprobe.exe */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>

typedef struct { int sType; const void *pNext; const char *app; uint32_t appv; const char *eng; uint32_t engv; uint32_t api; } AppInfo;
typedef struct { int sType; const void *pNext; uint32_t flags; const AppInfo *app; uint32_t nl; const char *const *l; uint32_t ne; const char *const *e; } InstInfo;
typedef struct { uint32_t w, h, d, mips, layers, samples; uint64_t maxsize; } ImgProps;
typedef struct { uint32_t linear, optimal, buffer; } FmtProps;
typedef int (WINAPI *create_inst_t)(const InstInfo *, const void *, void **);
typedef int (WINAPI *enum_pd_t)(void *, uint32_t *, void **);
typedef int (WINAPI *img_props_t)(void *, int, int, int, uint32_t, uint32_t, ImgProps *);
typedef void (WINAPI *fmt_props_t)(void *, int, FmtProps *);
typedef void *(WINAPI *gipa_t)(void *, const char *);
typedef void (WINAPI *feats_t)(void *, uint32_t *);

int main(void)
{
    static const struct { int fmt; const char *name; } fmts[] = {
        { 129, "D24_UNORM_S8_UINT" }, { 130, "D32_SFLOAT_S8_UINT" }, { 126, "D32_SFLOAT" }, { 124, "D16_UNORM" } };
    static const struct { uint32_t bit; const char *name; } bits[] = {
        { 0x1, "TRANSFER_SRC" }, { 0x2, "TRANSFER_DST" }, { 0x4, "SAMPLED" }, { 0x20, "DEPTH_STENCIL_ATTACHMENT" },
        { 0x80, "INPUT_ATTACHMENT" }, { 0x80000, "ATTACHMENT_FEEDBACK_LOOP_EXT" }, { 0x400000, "HOST_TRANSFER_EXT" } };
    HMODULE vk = LoadLibraryA("vulkan-1.dll");
    gipa_t gipa = vk ? (gipa_t)(void *)GetProcAddress(vk, "vkGetInstanceProcAddr") : NULL;
    AppInfo app = { 0, NULL, "vkfmtprobe", 1, NULL, 0, (1u << 22) | (3u << 12) };
    InstInfo ii = { 1, NULL, 0, &app, 0, NULL, 0, NULL };
    void *inst, *pd;
    uint32_t n = 1;
    if (!gipa) { printf("no vulkan-1.dll\n"); return 2; }
    if (((create_inst_t)gipa(NULL, "vkCreateInstance"))(&ii, NULL, &inst)) { printf("vkCreateInstance failed\n"); return 2; }
    ((enum_pd_t)gipa(inst, "vkEnumeratePhysicalDevices"))(inst, &n, &pd);
    img_props_t img = (img_props_t)gipa(inst, "vkGetPhysicalDeviceImageFormatProperties");
    fmt_props_t fp = (fmt_props_t)gipa(inst, "vkGetPhysicalDeviceFormatProperties");
    {   /* VkPhysicalDeviceFeatures is 55 VkBool32s; zink's GL version depends on these */
        static const char *names[] = { "robustBufferAccess", "fullDrawIndexUint32", "imageCubeArray", "independentBlend",
            "geometryShader", "tessellationShader", "sampleRateShading", "dualSrcBlend", "logicOp", "multiDrawIndirect",
            "drawIndirectFirstInstance", "depthClamp", "depthBiasClamp", "fillModeNonSolid", "depthBounds", "wideLines",
            "largePoints", "alphaToOne", "multiViewport", "samplerAnisotropy" };
        uint32_t f[55] = { 0 };
        ((feats_t)gipa(inst, "vkGetPhysicalDeviceFeatures"))(pd, f);
        printf("missing core features:");
        for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) if (!f[i]) printf(" %s", names[i]);
        printf("\n");
    }

    for (unsigned f = 0; f < sizeof(fmts) / sizeof(fmts[0]); f++) {
        FmtProps props;
        ImgProps ip;
        uint32_t all = 0;
        fp(pd, fmts[f].fmt, &props);
        printf("%s: optimal features 0x%x\n", fmts[f].name, props.optimal);
        if (!props.optimal) continue;
        for (unsigned b = 0; b < sizeof(bits) / sizeof(bits[0]); b++) {
            int r = img(pd, fmts[f].fmt, 1, 0, 0x20 | bits[b].bit, 0, &ip);
            printf("   DS_ATTACHMENT|%-28s -> %s\n", bits[b].name, r ? "REJECTED" : "ok");
            if (!r) all |= bits[b].bit;
        }
        printf("   all accepted bits together 0x%x -> %s\n", all | 0x20, img(pd, fmts[f].fmt, 1, 0, all | 0x20, 0, &ip) ? "REJECTED" : "ok");
        printf("   + MUTABLE_FORMAT flag -> %s\n", img(pd, fmts[f].fmt, 1, 0, 0x20, 0x8, &ip) ? "REJECTED" : "ok");
        printf("   + EXTENDED_USAGE flag -> %s\n", img(pd, fmts[f].fmt, 1, 0, 0x20, 0x100, &ip) ? "REJECTED" : "ok");
    }
    return 0;
}
