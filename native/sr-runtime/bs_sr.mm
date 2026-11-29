#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>

#include "bs_sr.h"
#include "bambuscan_protocol.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

struct SrInstance {
    uint64_t    instance_id = 0;
    uint32_t    model_kind  = BS_SR_MODEL_NAFNET;
    std::string model_path;
};

struct BsSrKernelParams {
    uint32_t width;
    uint32_t height;
    uint32_t out_width;
    uint32_t out_height;
    uint32_t channels;
    uint32_t scale;
    float    sigma_s;
    float    sigma_r;
    float    detail_gain;
    float    sharpen_gain;
};

struct MetalContext {
    id<MTLDevice>               device = nil;
    id<MTLCommandQueue>         queue  = nil;
    id<MTLLibrary>              lib    = nil;
    id<MTLComputePipelineState> pso_u8_to_rgba16f     = nil;
    id<MTLComputePipelineState> pso_nafnet_denoise    = nil;
    id<MTLComputePipelineState> pso_nafnet_detail     = nil;
    id<MTLComputePipelineState> pso_resrgan_refine    = nil;
    bool                        initialized = false;
    bool                        available   = false;
};

struct SrInstanceKey {
    uint64_t client_id;
    uint64_t instance_id;
    bool operator==(const SrInstanceKey &o) const {
        return client_id == o.client_id && instance_id == o.instance_id;
    }
};

struct SrInstanceKeyHash {
    size_t operator()(const SrInstanceKey &k) const {
        return std::hash<uint64_t>{}(k.client_id) ^ (std::hash<uint64_t>{}(k.instance_id) * 0x9e3779b97f4a7c15ull);
    }
};

static std::mutex g_state_mutex;
static std::unordered_map<SrInstanceKey, SrInstance, SrInstanceKeyHash> g_instances;
static std::mutex g_metal_mutex;
static MetalContext g_metal;

static const char *kSrMetalSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct BsSrKernelParams {
    uint  width;
    uint  height;
    uint  out_width;
    uint  out_height;
    uint  channels;
    uint  scale;
    float sigma_s;
    float sigma_r;
    float detail_gain;
    float sharpen_gain;
};

inline float3 load_u8_rgb(device const uchar *src, uint x, uint y, uint w, uint c) {
    uint idx = (y * w + x) * c;
    return float3(float(src[idx + 0]), float(src[idx + 1]), float(src[idx + 2])) * (1.0f / 255.0f);
}

inline float load_u8_a(device const uchar *src, uint x, uint y, uint w, uint c) {
    if (c < 4) return 1.0f;
    uint idx = (y * w + x) * c;
    return float(src[idx + 3]) * (1.0f / 255.0f);
}

kernel void u8_to_rgba16f(
    device const uchar *src [[buffer(0)]],
    constant BsSrKernelParams &p [[buffer(1)]],
    texture2d<float, access::write> dstTex [[texture(0)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.width || gid.y >= p.height) return;
    float3 rgb = load_u8_rgb(src, gid.x, gid.y, p.width, p.channels);
    float a = load_u8_a(src, gid.x, gid.y, p.width, p.channels);
    dstTex.write(float4(rgb, a), gid);
}

kernel void nafnet_denoise_pass(
    device const uchar *src [[buffer(0)]],
    device float4 *tmp [[buffer(1)]],
    constant BsSrKernelParams &p [[buffer(2)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.width || gid.y >= p.height) return;

    int ix = int(gid.x);
    int iy = int(gid.y);
    int w  = int(p.width);
    int h  = int(p.height);

    float3 center = load_u8_rgb(src, gid.x, gid.y, p.width, p.channels);
    float alpha   = load_u8_a(src, gid.x, gid.y, p.width, p.channels);

    float inv_2ss2 = 1.0f / (2.0f * p.sigma_s * p.sigma_s);
    float inv_2sr2 = 1.0f / (2.0f * p.sigma_r * p.sigma_r * 3.0f);

    float3 acc_nb = float3(0.0f);
    float  w_nb   = 0.0f;

    float3 best_nb = center;
    float  best_d2 = 1e9f;

    for (int dy = -2; dy <= 2; ++dy) {
        int ny = clamp(iy + dy, 0, h - 1);
        for (int dx = -2; dx <= 2; ++dx) {
            if (dx == 0 && dy == 0) continue;
            int nx = clamp(ix + dx, 0, w - 1);
            float3 nb = load_u8_rgb(src, uint(nx), uint(ny), p.width, p.channels);
            float3 diff = nb - center;
            float d2 = dot(diff, diff);
            float ds2 = float(dx * dx + dy * dy);
            float wt = exp(-ds2 * inv_2ss2 - d2 * inv_2sr2);
            acc_nb += wt * nb;
            w_nb += wt;
            if (abs(dx) <= 1 && abs(dy) <= 1 && d2 < best_d2) {
                best_d2 = d2;
                best_nb = nb;
            }
        }
    }

    float3 denoised;
    if (w_nb < 0.08f) {
        /* Isolated impulse outlier: blend gently toward closest 3x3 neighbor */
        denoised = mix(center, best_nb, 0.75f);
    } else {
        denoised = (center + acc_nb) / (1.0f + w_nb);
    }

    tmp[gid.y * p.width + gid.x] = float4(denoised, alpha);
}

kernel void nafnet_detail_pass(
    device const float4 *tmp [[buffer(0)]],
    device uchar *dst [[buffer(1)]],
    constant BsSrKernelParams &p [[buffer(2)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.width || gid.y >= p.height) return;

    int ix = int(gid.x);
    int iy = int(gid.y);
    int w  = int(p.width);
    int h  = int(p.height);

    float4 c4 = tmp[gid.y * p.width + gid.x];
    float3 c  = c4.rgb;

    float3 blur3 = float3(0.0f);
    float3 cmin  = c;
    float3 cmax  = c;

    for (int dy = -1; dy <= 1; ++dy) {
        int ny = clamp(iy + dy, 0, h - 1);
        for (int dx = -1; dx <= 1; ++dx) {
            int nx = clamp(ix + dx, 0, w - 1);
            float3 v = tmp[uint(ny) * p.width + uint(nx)].rgb;
            blur3 += v;
            cmin = min(cmin, v);
            cmax = max(cmax, v);
        }
    }
    blur3 *= (1.0f / 9.0f);

    float span = length(cmax - cmin);
    float gate = smoothstep(0.06f, 0.24f, span);
    float3 hi  = c - blur3;
    float3 out = clamp(c + p.detail_gain * gate * hi, 0.0f, 1.0f);

    uint idx = (gid.y * p.width + gid.x) * p.channels;
    dst[idx + 0] = uchar(clamp(rint(out.x * 255.0f), 0.0f, 255.0f));
    dst[idx + 1] = uchar(clamp(rint(out.y * 255.0f), 0.0f, 255.0f));
    dst[idx + 2] = uchar(clamp(rint(out.z * 255.0f), 0.0f, 255.0f));
    if (p.channels == 4) {
        dst[idx + 3] = uchar(clamp(rint(c4.a * 255.0f), 0.0f, 255.0f));
    }
}

kernel void resrgan_sr_refine(
    texture2d<float, access::read> lanczosTex [[texture(0)]],
    texture2d<float, access::read> srcTex [[texture(1)]],
    device uchar *dst [[buffer(0)]],
    constant BsSrKernelParams &p [[buffer(1)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.out_width || gid.y >= p.out_height) return;

    int ox = int(gid.x);
    int oy = int(gid.y);
    int ow = int(p.out_width);
    int oh = int(p.out_height);

    float4 lc4 = lanczosTex.read(gid);
    float3 lc  = lc4.rgb;

    float3 l_l  = lanczosTex.read(uint2(uint(max(ox - 1, 0)),      uint(oy))).rgb;
    float3 l_r  = lanczosTex.read(uint2(uint(min(ox + 1, ow - 1)), uint(oy))).rgb;
    float3 l_u  = lanczosTex.read(uint2(uint(ox), uint(max(oy - 1, 0)))).rgb;
    float3 l_d  = lanczosTex.read(uint2(uint(ox), uint(min(oy + 1, oh - 1)))).rgb;
    float3 l_ul = lanczosTex.read(uint2(uint(max(ox - 1, 0)),      uint(max(oy - 1, 0)))).rgb;
    float3 l_ur = lanczosTex.read(uint2(uint(min(ox + 1, ow - 1)), uint(max(oy - 1, 0)))).rgb;
    float3 l_dl = lanczosTex.read(uint2(uint(max(ox - 1, 0)),      uint(min(oy + 1, oh - 1)))).rgb;
    float3 l_dr = lanczosTex.read(uint2(uint(min(ox + 1, ow - 1)), uint(min(oy + 1, oh - 1)))).rgb;

    /* Local 3x3 source neighborhood min/max for anti-ringing clamp */
    int sx = clamp(int(floor((float(ox) + 0.5f) / float(p.scale))), 0, int(p.width) - 1);
    int sy = clamp(int(floor((float(oy) + 0.5f) / float(p.scale))), 0, int(p.height) - 1);
    float3 smin = float3(1.0f);
    float3 smax = float3(0.0f);
    for (int dy = -1; dy <= 1; ++dy) {
        int nsy = clamp(sy + dy, 0, int(p.height) - 1);
        for (int dx = -1; dx <= 1; ++dx) {
            int nsx = clamp(sx + dx, 0, int(p.width) - 1);
            float3 sv = srcTex.read(uint2(uint(nsx), uint(nsy))).rgb;
            smin = min(smin, sv);
            smax = max(smax, sv);
        }
    }

    float3 clamped = clamp(lc, smin - 0.015f, smax + 0.015f);

    /* Multi-scale gradient-aware edge-directed residual */
    float gx  = length(l_r - l_l);
    float gy  = length(l_d - l_u);
    float gd1 = length(l_ur - l_dl);
    float gd2 = length(l_ul - l_dr);
    float grad = max(max(gx, gy), max(gd1, gd2));
    float edge_gate = smoothstep(0.03f, 0.20f, grad);

    float3 avg8 = 0.20f * (l_l + l_r + l_u + l_d) + 0.05f * (l_ul + l_ur + l_dl + l_dr);
    float3 lap  = clamped - avg8;

    /* Subtle flat-area deblocking + edge-directed sharpening */
    float3 deblocked = mix(clamped, avg8, 0.06f * (1.0f - edge_gate));
    float3 refined   = deblocked + p.sharpen_gain * edge_gate * lap;
    float3 out       = clamp(refined, max(smin - 0.03f, 0.0f), min(smax + 0.03f, 1.0f));

    uint idx = (gid.y * p.out_width + gid.x) * p.channels;
    dst[idx + 0] = uchar(clamp(rint(out.x * 255.0f), 0.0f, 255.0f));
    dst[idx + 1] = uchar(clamp(rint(out.y * 255.0f), 0.0f, 255.0f));
    dst[idx + 2] = uchar(clamp(rint(out.z * 255.0f), 0.0f, 255.0f));
    if (p.channels == 4) {
        dst[idx + 3] = uchar(clamp(rint(lc4.a * 255.0f), 0.0f, 255.0f));
    }
}
)MSL";

static bool ensure_metal_ready(void) {
    std::lock_guard<std::mutex> lock(g_metal_mutex);
    if (g_metal.initialized) return g_metal.available;
    g_metal.initialized = true;

    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return false;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) return false;

        NSError *err = nil;
        NSString *src = [NSString stringWithUTF8String:kSrMetalSource];
        MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:&err];
        if (!lib) return false;

        auto make_pso = [&](NSString *name) -> id<MTLComputePipelineState> {
            id<MTLFunction> fn = [lib newFunctionWithName:name];
            if (!fn) return nil;
            NSError *perr = nil;
            return [dev newComputePipelineStateWithFunction:fn error:&perr];
        };

        g_metal.pso_u8_to_rgba16f  = make_pso(@"u8_to_rgba16f");
        g_metal.pso_nafnet_denoise = make_pso(@"nafnet_denoise_pass");
        g_metal.pso_nafnet_detail  = make_pso(@"nafnet_detail_pass");
        g_metal.pso_resrgan_refine = make_pso(@"resrgan_sr_refine");

        if (!g_metal.pso_u8_to_rgba16f || !g_metal.pso_nafnet_denoise ||
            !g_metal.pso_nafnet_detail || !g_metal.pso_resrgan_refine) {
            g_metal.pso_u8_to_rgba16f  = nil;
            g_metal.pso_nafnet_denoise = nil;
            g_metal.pso_nafnet_detail  = nil;
            g_metal.pso_resrgan_refine = nil;
            return false;
        }

        g_metal.device    = dev;
        g_metal.queue     = q;
        g_metal.lib       = lib;
        g_metal.available = true;
        return true;
    }
}

static bool should_use_metal(uint32_t req_mode) {
    if (req_mode == 2u) return false; /* explicit fallback */
    if (req_mode == 1u) return ensure_metal_ready(); /* explicit metal */
    const char *env = std::getenv("BAMBUSCAN_SR_MODE");
    if (env && (std::strcmp(env, "fallback") == 0 || std::strcmp(env, "cpu") == 0 || std::strcmp(env, "0") == 0)) {
        return false;
    }
    return ensure_metal_ready();
}

static inline int clamp_int(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float smoothstep_f(float e0, float e1, float x) {
    float t = (x - e0) / (e1 - e0);
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    return t * t * (3.0f - 2.0f * t);
}

/* -------------------- CPU Fallback Implementations -------------------- */

static void nafnet_cpu_fallback(
    const uint8_t *src,
    uint8_t       *dst,
    uint32_t       width,
    uint32_t       height,
    uint32_t       channels
) {
    const int w = static_cast<int>(width);
    const int h = static_cast<int>(height);
    const size_t npix = static_cast<size_t>(width) * height;
    std::vector<float> tmp(npix * 4, 0.0f);

    const float sigma_s = 1.5f;
    const float sigma_r = 0.11f;
    const float inv_2ss2 = 1.0f / (2.0f * sigma_s * sigma_s);
    const float inv_2sr2 = 1.0f / (2.0f * sigma_r * sigma_r * 3.0f);

    /* Pass 1: 5x5 bilateral denoiser */
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t cidx = (static_cast<size_t>(y) * w + x) * channels;
            const float c0 = src[cidx + 0] * (1.0f / 255.0f);
            const float c1 = src[cidx + 1] * (1.0f / 255.0f);
            const float c2 = src[cidx + 2] * (1.0f / 255.0f);
            const float ca = (channels == 4) ? (src[cidx + 3] * (1.0f / 255.0f)) : 1.0f;

            float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, w_nb = 0.0f;
            float b0 = c0, b1 = c1, b2 = c2, best_d2 = 1e9f;

            for (int dy = -2; dy <= 2; ++dy) {
                const int ny = clamp_int(y + dy, 0, h - 1);
                for (int dx = -2; dx <= 2; ++dx) {
                    if (dx == 0 && dy == 0) continue;
                    const int nx = clamp_int(x + dx, 0, w - 1);
                    const size_t nidx = (static_cast<size_t>(ny) * w + nx) * channels;
                    const float n0 = src[nidx + 0] * (1.0f / 255.0f);
                    const float n1 = src[nidx + 1] * (1.0f / 255.0f);
                    const float n2 = src[nidx + 2] * (1.0f / 255.0f);
                    const float d0 = n0 - c0, d1 = n1 - c1, d2 = n2 - c2;
                    const float dist2 = d0 * d0 + d1 * d1 + d2 * d2;
                    const float ds2 = static_cast<float>(dx * dx + dy * dy);
                    const float wt = std::exp(-ds2 * inv_2ss2 - dist2 * inv_2sr2);
                    a0 += wt * n0;
                    a1 += wt * n1;
                    a2 += wt * n2;
                    w_nb += wt;
                    if (std::abs(dx) <= 1 && std::abs(dy) <= 1 && dist2 < best_d2) {
                        best_d2 = dist2;
                        b0 = n0; b1 = n1; b2 = n2;
                    }
                }
            }

            float o0, o1, o2;
            if (w_nb < 0.08f) {
                o0 = c0 + 0.75f * (b0 - c0);
                o1 = c1 + 0.75f * (b1 - c1);
                o2 = c2 + 0.75f * (b2 - c2);
            } else {
                const float inv_w = 1.0f / (1.0f + w_nb);
                o0 = (c0 + a0) * inv_w;
                o1 = (c1 + a1) * inv_w;
                o2 = (c2 + a2) * inv_w;
            }
            const size_t tidx = (static_cast<size_t>(y) * w + x) * 4;
            tmp[tidx + 0] = o0;
            tmp[tidx + 1] = o1;
            tmp[tidx + 2] = o2;
            tmp[tidx + 3] = ca;
        }
    }

    /* Pass 2: Edge-gated micro-detail enhancement */
    const float detail_gain = 0.16f;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t tidx = (static_cast<size_t>(y) * w + x) * 4;
            const float c0 = tmp[tidx + 0];
            const float c1 = tmp[tidx + 1];
            const float c2 = tmp[tidx + 2];

            float b0 = 0.0f, b1 = 0.0f, b2 = 0.0f;
            float mn0 = c0, mn1 = c1, mn2 = c2;
            float mx0 = c0, mx1 = c1, mx2 = c2;

            for (int dy = -1; dy <= 1; ++dy) {
                const int ny = clamp_int(y + dy, 0, h - 1);
                for (int dx = -1; dx <= 1; ++dx) {
                    const int nx = clamp_int(x + dx, 0, w - 1);
                    const size_t nidx = (static_cast<size_t>(ny) * w + nx) * 4;
                    const float v0 = tmp[nidx + 0];
                    const float v1 = tmp[nidx + 1];
                    const float v2 = tmp[nidx + 2];
                    b0 += v0; b1 += v1; b2 += v2;
                    mn0 = std::min(mn0, v0); mn1 = std::min(mn1, v1); mn2 = std::min(mn2, v2);
                    mx0 = std::max(mx0, v0); mx1 = std::max(mx1, v1); mx2 = std::max(mx2, v2);
                }
            }
            b0 *= (1.0f / 9.0f); b1 *= (1.0f / 9.0f); b2 *= (1.0f / 9.0f);
            const float s0 = mx0 - mn0, s1 = mx1 - mn1, s2 = mx2 - mn2;
            const float span = std::sqrt(s0 * s0 + s1 * s1 + s2 * s2);
            const float gate = smoothstep_f(0.06f, 0.24f, span);

            auto quant = [](float v) -> uint8_t {
                if (v <= 0.0f) return 0;
                if (v >= 1.0f) return 255;
                return static_cast<uint8_t>(std::lrintf(v * 255.0f));
            };

            const size_t didx = (static_cast<size_t>(y) * w + x) * channels;
            dst[didx + 0] = quant(c0 + detail_gain * gate * (c0 - b0));
            dst[didx + 1] = quant(c1 + detail_gain * gate * (c1 - b1));
            dst[didx + 2] = quant(c2 + detail_gain * gate * (c2 - b2));
            if (channels == 4) {
                dst[didx + 3] = quant(tmp[tidx + 3]);
            }
        }
    }
}

static inline float lanczos3_weight(float x) {
    const float ax = std::fabs(x);
    if (ax < 1e-6f) return 1.0f;
    if (ax >= 3.0f) return 0.0f;
    constexpr float kPi = 3.14159265358979323846f;
    const float px = kPi * ax;
    const float px3 = px * (1.0f / 3.0f);
    return (std::sin(px) / px) * (std::sin(px3) / px3);
}

static void resrgan_cpu_fallback(
    const uint8_t *src,
    uint8_t       *dst,
    uint32_t       width,
    uint32_t       height,
    uint32_t       channels,
    uint32_t       scale
) {
    const int w = static_cast<int>(width);
    const int h = static_cast<int>(height);
    const int ow = static_cast<int>(width * scale);
    const int oh = static_cast<int>(height * scale);

    /* Separable Lanczos-3 horizontal pass -> hbuf (oh = h, ow = ow) */
    std::vector<float> hbuf(static_cast<size_t>(h) * ow * 4, 0.0f);
    std::vector<float> lbuf(static_cast<size_t>(oh) * ow * 4, 0.0f);

    const float inv_scale = 1.0f / static_cast<float>(scale);

    for (int ox = 0; ox < ow; ++ox) {
        const float cx = (static_cast<float>(ox) + 0.5f) * inv_scale - 0.5f;
        const int ix0 = static_cast<int>(std::floor(cx));
        float kw[6];
        float wsum = 0.0f;
        for (int k = 0; k < 6; ++k) {
            const float wval = lanczos3_weight(cx - static_cast<float>(ix0 - 2 + k));
            kw[k] = wval;
            wsum += wval;
        }
        const float inv_w = (wsum != 0.0f) ? (1.0f / wsum) : 1.0f;
        for (int k = 0; k < 6; ++k) kw[k] *= inv_w;

        for (int y = 0; y < h; ++y) {
            float c0 = 0.0f, c1 = 0.0f, c2 = 0.0f, c3 = 0.0f;
            for (int k = 0; k < 6; ++k) {
                const int sx = clamp_int(ix0 - 2 + k, 0, w - 1);
                const size_t sidx = (static_cast<size_t>(y) * w + sx) * channels;
                const float wt = kw[k];
                c0 += wt * (src[sidx + 0] * (1.0f / 255.0f));
                c1 += wt * (src[sidx + 1] * (1.0f / 255.0f));
                c2 += wt * (src[sidx + 2] * (1.0f / 255.0f));
                if (channels == 4) c3 += wt * (src[sidx + 3] * (1.0f / 255.0f));
            }
            const size_t hidx = (static_cast<size_t>(y) * ow + ox) * 4;
            hbuf[hidx + 0] = c0;
            hbuf[hidx + 1] = c1;
            hbuf[hidx + 2] = c2;
            hbuf[hidx + 3] = (channels == 4) ? c3 : 1.0f;
        }
    }

    /* Separable Lanczos-3 vertical pass -> lbuf (ow x oh) */
    for (int oy = 0; oy < oh; ++oy) {
        const float cy = (static_cast<float>(oy) + 0.5f) * inv_scale - 0.5f;
        const int iy0 = static_cast<int>(std::floor(cy));
        float kw[6];
        float wsum = 0.0f;
        for (int k = 0; k < 6; ++k) {
            const float wval = lanczos3_weight(cy - static_cast<float>(iy0 - 2 + k));
            kw[k] = wval;
            wsum += wval;
        }
        const float inv_w = (wsum != 0.0f) ? (1.0f / wsum) : 1.0f;
        for (int k = 0; k < 6; ++k) kw[k] *= inv_w;

        for (int ox = 0; ox < ow; ++ox) {
            float c0 = 0.0f, c1 = 0.0f, c2 = 0.0f, c3 = 0.0f;
            for (int k = 0; k < 6; ++k) {
                const int sy = clamp_int(iy0 - 2 + k, 0, h - 1);
                const size_t hidx = (static_cast<size_t>(sy) * ow + ox) * 4;
                const float wt = kw[k];
                c0 += wt * hbuf[hidx + 0];
                c1 += wt * hbuf[hidx + 1];
                c2 += wt * hbuf[hidx + 2];
                if (channels == 4) c3 += wt * hbuf[hidx + 3];
            }
            const size_t lidx = (static_cast<size_t>(oy) * ow + ox) * 4;
            lbuf[lidx + 0] = c0;
            lbuf[lidx + 1] = c1;
            lbuf[lidx + 2] = c2;
            lbuf[lidx + 3] = (channels == 4) ? c3 : 1.0f;
        }
    }

    /* Anti-ringing clamp + edge-directed residual sharpen */
    const float sharpen_gain = 0.22f;
    for (int oy = 0; oy < oh; ++oy) {
        const int sy = clamp_int(static_cast<int>(std::floor((oy + 0.5f) * inv_scale)), 0, h - 1);
        for (int ox = 0; ox < ow; ++ox) {
            const int sx = clamp_int(static_cast<int>(std::floor((ox + 0.5f) * inv_scale)), 0, w - 1);

            float mn0 = 1.0f, mn1 = 1.0f, mn2 = 1.0f;
            float mx0 = 0.0f, mx1 = 0.0f, mx2 = 0.0f;
            for (int dy = -1; dy <= 1; ++dy) {
                const int nsy = clamp_int(sy + dy, 0, h - 1);
                for (int dx = -1; dx <= 1; ++dx) {
                    const int nsx = clamp_int(sx + dx, 0, w - 1);
                    const size_t sidx = (static_cast<size_t>(nsy) * w + nsx) * channels;
                    const float v0 = src[sidx + 0] * (1.0f / 255.0f);
                    const float v1 = src[sidx + 1] * (1.0f / 255.0f);
                    const float v2 = src[sidx + 2] * (1.0f / 255.0f);
                    mn0 = std::min(mn0, v0); mn1 = std::min(mn1, v1); mn2 = std::min(mn2, v2);
                    mx0 = std::max(mx0, v0); mx1 = std::max(mx1, v1); mx2 = std::max(mx2, v2);
                }
            }

            auto at = [&](int x, int y, int ch) -> float {
                x = clamp_int(x, 0, ow - 1);
                y = clamp_int(y, 0, oh - 1);
                return lbuf[(static_cast<size_t>(y) * ow + x) * 4 + ch];
            };

            const size_t lidx = (static_cast<size_t>(oy) * ow + ox) * 4;
            const size_t didx = (static_cast<size_t>(oy) * ow + ox) * channels;

            float c[3] = {
                std::max(mn0 - 0.015f, std::min(mx0 + 0.015f, lbuf[lidx + 0])),
                std::max(mn1 - 0.015f, std::min(mx1 + 0.015f, lbuf[lidx + 1])),
                std::max(mn2 - 0.015f, std::min(mx2 + 0.015f, lbuf[lidx + 2]))
            };

            float gx2 = 0.0f, gy2 = 0.0f;
            float avg[3];
            for (int ch = 0; ch < 3; ++ch) {
                const float ll = at(ox - 1, oy, ch);
                const float lr = at(ox + 1, oy, ch);
                const float lu = at(ox, oy - 1, ch);
                const float ld = at(ox, oy + 1, ch);
                const float lul = at(ox - 1, oy - 1, ch);
                const float lur = at(ox + 1, oy - 1, ch);
                const float ldl = at(ox - 1, oy + 1, ch);
                const float ldr = at(ox + 1, oy + 1, ch);
                gx2 += (lr - ll) * (lr - ll);
                gy2 += (ld - lu) * (ld - lu);
                avg[ch] = 0.20f * (ll + lr + lu + ld) + 0.05f * (lul + lur + ldl + ldr);
            }
            const float grad = std::sqrt(std::max(gx2, gy2));
            const float edge_gate = smoothstep_f(0.03f, 0.20f, grad);

            const float lo[3] = { std::max(0.0f, mn0 - 0.03f), std::max(0.0f, mn1 - 0.03f), std::max(0.0f, mn2 - 0.03f) };
            const float hi[3] = { std::min(1.0f, mx0 + 0.03f), std::min(1.0f, mx1 + 0.03f), std::min(1.0f, mx2 + 0.03f) };

            for (int ch = 0; ch < 3; ++ch) {
                const float deb = c[ch] + 0.06f * (1.0f - edge_gate) * (avg[ch] - c[ch]);
                const float val = deb + sharpen_gain * edge_gate * (c[ch] - avg[ch]);
                const float cl  = std::max(lo[ch], std::min(hi[ch], val));
                dst[didx + ch] = static_cast<uint8_t>(std::lrintf(cl * 255.0f));
            }
            if (channels == 4) {
                const float a = std::max(0.0f, std::min(1.0f, lbuf[lidx + 3]));
                dst[didx + 3] = static_cast<uint8_t>(std::lrintf(a * 255.0f));
            }
        }
    }
}

/* -------------------- Metal/MPS GPU Implementations -------------------- */

static bool run_metal_nafnet(
    const uint8_t *src,
    uint8_t       *dst,
    uint32_t       width,
    uint32_t       height,
    uint32_t       channels
) {
    @autoreleasepool {
        const size_t byte_len = static_cast<size_t>(width) * height * channels;
        const size_t tmp_len  = static_cast<size_t>(width) * height * sizeof(float) * 4;

        id<MTLBuffer> srcBuf = [g_metal.device newBufferWithBytes:src
                                                            length:byte_len
                                                           options:MTLResourceStorageModeShared];
        id<MTLBuffer> tmpBuf = [g_metal.device newBufferWithLength:tmp_len
                                                            options:MTLResourceStorageModePrivate];
        id<MTLBuffer> dstBuf = [g_metal.device newBufferWithLength:byte_len
                                                            options:MTLResourceStorageModeShared];
        if (!srcBuf || !tmpBuf || !dstBuf) return false;

        BsSrKernelParams kp{};
        kp.width        = width;
        kp.height       = height;
        kp.out_width    = width;
        kp.out_height   = height;
        kp.channels     = channels;
        kp.scale        = 1;
        kp.sigma_s      = 1.5f;
        kp.sigma_r      = 0.11f;
        kp.detail_gain  = 0.16f;
        kp.sharpen_gain = 0.0f;

        id<MTLCommandBuffer> cmdBuf = [g_metal.queue commandBuffer];
        if (!cmdBuf) return false;

        const MTLSize tg = MTLSizeMake(16, 16, 1);
        const MTLSize grid = MTLSizeMake((width + 15) / 16, (height + 15) / 16, 1);

        id<MTLComputeCommandEncoder> enc1 = [cmdBuf computeCommandEncoder];
        [enc1 setComputePipelineState:g_metal.pso_nafnet_denoise];
        [enc1 setBuffer:srcBuf offset:0 atIndex:0];
        [enc1 setBuffer:tmpBuf offset:0 atIndex:1];
        [enc1 setBytes:&kp length:sizeof(kp) atIndex:2];
        [enc1 dispatchThreadgroups:grid threadsPerThreadgroup:tg];
        [enc1 endEncoding];

        id<MTLComputeCommandEncoder> enc2 = [cmdBuf computeCommandEncoder];
        [enc2 setComputePipelineState:g_metal.pso_nafnet_detail];
        [enc2 setBuffer:tmpBuf offset:0 atIndex:0];
        [enc2 setBuffer:dstBuf offset:0 atIndex:1];
        [enc2 setBytes:&kp length:sizeof(kp) atIndex:2];
        [enc2 dispatchThreadgroups:grid threadsPerThreadgroup:tg];
        [enc2 endEncoding];

        [cmdBuf commit];
        [cmdBuf waitUntilCompleted];
        if (cmdBuf.status != MTLCommandBufferStatusCompleted) return false;

        std::memcpy(dst, [dstBuf contents], byte_len);
        return true;
    }
}

static bool run_metal_resrgan(
    const uint8_t *src,
    uint8_t       *dst,
    uint32_t       width,
    uint32_t       height,
    uint32_t       channels,
    uint32_t       scale
) {
    const uint32_t out_w = width * scale;
    const uint32_t out_h = height * scale;
    if (width > 16384u || height > 16384u || out_w > 16384u || out_h > 16384u) {
        return false;
    }

    @autoreleasepool {
        const size_t src_len = static_cast<size_t>(width) * height * channels;
        const size_t dst_len = static_cast<size_t>(out_w) * out_h * channels;

        id<MTLBuffer> srcBuf = [g_metal.device newBufferWithBytes:src
                                                            length:src_len
                                                           options:MTLResourceStorageModeShared];
        id<MTLBuffer> dstBuf = [g_metal.device newBufferWithLength:dst_len
                                                            options:MTLResourceStorageModeShared];
        if (!srcBuf || !dstBuf) return false;

        MTLTextureDescriptor *srcDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                           width:width
                                                                                          height:height
                                                                                       mipmapped:NO];
        srcDesc.storageMode = MTLStorageModePrivate;
        srcDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;

        MTLTextureDescriptor *upDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                          width:out_w
                                                                                         height:out_h
                                                                                      mipmapped:NO];
        upDesc.storageMode = MTLStorageModePrivate;
        upDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;

        id<MTLTexture> srcTex     = [g_metal.device newTextureWithDescriptor:srcDesc];
        id<MTLTexture> lanczosTex = [g_metal.device newTextureWithDescriptor:upDesc];
        if (!srcTex || !lanczosTex) return false;

        BsSrKernelParams kp{};
        kp.width        = width;
        kp.height       = height;
        kp.out_width    = out_w;
        kp.out_height   = out_h;
        kp.channels     = channels;
        kp.scale        = scale;
        kp.sigma_s      = 0.0f;
        kp.sigma_r      = 0.0f;
        kp.detail_gain  = 0.0f;
        kp.sharpen_gain = 0.22f;

        id<MTLCommandBuffer> cmdBuf = [g_metal.queue commandBuffer];
        if (!cmdBuf) return false;

        const MTLSize tg = MTLSizeMake(16, 16, 1);
        const MTLSize srcGrid = MTLSizeMake((width + 15) / 16, (height + 15) / 16, 1);
        const MTLSize dstGrid = MTLSizeMake((out_w + 15) / 16, (out_h + 15) / 16, 1);

        id<MTLComputeCommandEncoder> enc1 = [cmdBuf computeCommandEncoder];
        [enc1 setComputePipelineState:g_metal.pso_u8_to_rgba16f];
        [enc1 setBuffer:srcBuf offset:0 atIndex:0];
        [enc1 setBytes:&kp length:sizeof(kp) atIndex:1];
        [enc1 setTexture:srcTex atIndex:0];
        [enc1 dispatchThreadgroups:srcGrid threadsPerThreadgroup:tg];
        [enc1 endEncoding];

        MPSImageLanczosScale *lanczos = [[MPSImageLanczosScale alloc] initWithDevice:g_metal.device];
        lanczos.edgeMode = MPSImageEdgeModeClamp;
        [lanczos encodeToCommandBuffer:cmdBuf sourceTexture:srcTex destinationTexture:lanczosTex];

        id<MTLComputeCommandEncoder> enc2 = [cmdBuf computeCommandEncoder];
        [enc2 setComputePipelineState:g_metal.pso_resrgan_refine];
        [enc2 setTexture:lanczosTex atIndex:0];
        [enc2 setTexture:srcTex atIndex:1];
        [enc2 setBuffer:dstBuf offset:0 atIndex:0];
        [enc2 setBytes:&kp length:sizeof(kp) atIndex:1];
        [enc2 dispatchThreadgroups:dstGrid threadsPerThreadgroup:tg];
        [enc2 endEncoding];

        [cmdBuf commit];
        [cmdBuf waitUntilCompleted];
        if (cmdBuf.status != MTLCommandBufferStatusCompleted) return false;

        std::memcpy(dst, [dstBuf contents], dst_len);
        return true;
    }
}

} /* namespace */

extern "C" int bs_sr_handle_request_for_client(
    uint64_t    client_id,
    uint32_t    cmd,
    const void *req,
    uint32_t    req_len,
    uint32_t   *out_status,
    void      **out_resp,
    uint32_t   *out_resp_len
) {
    if (out_resp) *out_resp = nullptr;
    if (out_resp_len) *out_resp_len = 0;
    if (!out_status) return -1;
    *out_status = BS_ERR_INVALID_ARGUMENT;

    switch (cmd) {
        case BS_CMD_SR_INIT: {
            if (!req || req_len < sizeof(BsSrInitReq)) {
                *out_status = BS_ERR_INVALID_ARGUMENT;
                return 0;
            }
            BsSrInitReq init_req{};
            std::memcpy(&init_req, req, sizeof(init_req));
            if (req_len < sizeof(BsSrInitReq) + init_req.path_len) {
                *out_status = BS_ERR_INVALID_ARGUMENT;
                return 0;
            }
            if (init_req.model_kind != BS_SR_MODEL_NAFNET &&
                init_req.model_kind != BS_SR_MODEL_RESRGAN) {
                *out_status = BS_ERR_INVALID_ARGUMENT;
                return 0;
            }
            SrInstance inst;
            inst.instance_id = init_req.instance_id;
            inst.model_kind  = init_req.model_kind;
            if (init_req.path_len > 0) {
                const char *p = static_cast<const char *>(req) + sizeof(BsSrInitReq);
                size_t len = strnlen(p, init_req.path_len);
                inst.model_path.assign(p, len);
            }

            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                g_instances[SrInstanceKey{client_id, inst.instance_id}] = std::move(inst);
            }
            /* Warm up Metal device if enabled (ignores failure so CPU fallback still works) */
            (void)should_use_metal(0u);
            *out_status = BS_OK;
            return 0;
        }

        case BS_CMD_SR_PROCESS: {
            if (!req || req_len < sizeof(BsSrProcessReq)) {
                *out_status = BS_ERR_INVALID_ARGUMENT;
                return 0;
            }
            BsSrProcessReq proc{};
            std::memcpy(&proc, req, sizeof(proc));

            uint32_t model_kind = proc.model_kind;
            if (model_kind == 0) {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                auto it = g_instances.find(SrInstanceKey{client_id, proc.instance_id});
                if (it != g_instances.end()) model_kind = it->second.model_kind;
            }
            if (model_kind != BS_SR_MODEL_NAFNET && model_kind != BS_SR_MODEL_RESRGAN) {
                *out_status = BS_ERR_INVALID_ARGUMENT;
                return 0;
            }
            if (proc.width == 0 || proc.height == 0 ||
                (proc.channels != 3u && proc.channels != 4u)) {
                *out_status = BS_ERR_INVALID_ARGUMENT;
                return 0;
            }
            uint64_t expected_src = static_cast<uint64_t>(proc.width) * proc.height * proc.channels;
            if (expected_src > UINT32_MAX || proc.src_bytes < expected_src ||
                req_len < sizeof(BsSrProcessReq) + proc.src_bytes) {
                *out_status = BS_ERR_INVALID_ARGUMENT;
                return 0;
            }

            uint32_t scale = proc.scale_factor;
            if (model_kind == BS_SR_MODEL_NAFNET) {
                scale = (scale == 0u) ? 1u : scale;
            } else {
                scale = (scale == 0u) ? 2u : scale;
            }
            if (scale != 1u && scale != 2u && scale != 4u) {
                *out_status = BS_ERR_INVALID_ARGUMENT;
                return 0;
            }

            uint64_t out_w64 = static_cast<uint64_t>(proc.width) * scale;
            uint64_t out_h64 = static_cast<uint64_t>(proc.height) * scale;
            uint64_t dst_bytes64 = out_w64 * out_h64 * proc.channels;
            if (out_w64 > UINT32_MAX || out_h64 > UINT32_MAX ||
                dst_bytes64 + sizeof(BsSrProcessResp) > UINT32_MAX) {
                *out_status = BS_ERR_INVALID_ARGUMENT;
                return 0;
            }

            uint32_t out_w = static_cast<uint32_t>(out_w64);
            uint32_t out_h = static_cast<uint32_t>(out_h64);
            uint32_t dst_bytes = static_cast<uint32_t>(dst_bytes64);

            uint8_t *resp_buf = static_cast<uint8_t *>(std::malloc(sizeof(BsSrProcessResp) + dst_bytes));
            if (!resp_buf) {
                *out_status = BS_ERR_OUT_OF_MEMORY;
                return 0;
            }

            const uint8_t *src_pixels = static_cast<const uint8_t *>(req) + sizeof(BsSrProcessReq);
            uint8_t       *dst_pixels = resp_buf + sizeof(BsSrProcessResp);

            bool used_metal = false;
            if (should_use_metal(proc.mode)) {
                if (model_kind == BS_SR_MODEL_NAFNET && scale == 1u) {
                    used_metal = run_metal_nafnet(src_pixels, dst_pixels,
                                                  proc.width, proc.height, proc.channels);
                } else {
                    used_metal = run_metal_resrgan(src_pixels, dst_pixels,
                                                   proc.width, proc.height, proc.channels, scale);
                }
            }

            if (!used_metal) {
                if (proc.mode == 1u) {
                    std::free(resp_buf);
                    *out_status = BS_ERR_METAL_ERROR;
                    return 0;
                }
                if (model_kind == BS_SR_MODEL_NAFNET && scale == 1u) {
                    nafnet_cpu_fallback(src_pixels, dst_pixels,
                                        proc.width, proc.height, proc.channels);
                } else {
                    resrgan_cpu_fallback(src_pixels, dst_pixels,
                                         proc.width, proc.height, proc.channels, scale);
                }
            }

            BsSrProcessResp resp_hdr{};
            resp_hdr.out_width  = out_w;
            resp_hdr.out_height = out_h;
            resp_hdr.dst_bytes  = dst_bytes;
            resp_hdr.used_metal = used_metal ? 1u : 0u;
            std::memcpy(resp_buf, &resp_hdr, sizeof(resp_hdr));

            if (out_resp) {
                *out_resp = resp_buf;
            } else {
                std::free(resp_buf);
            }
            if (out_resp_len) {
                *out_resp_len = static_cast<uint32_t>(sizeof(BsSrProcessResp) + dst_bytes);
            }
            *out_status = BS_OK;
            return 0;
        }

        case BS_CMD_SR_DESTROY: {
            if (!req || req_len < sizeof(uint64_t)) {
                *out_status = BS_ERR_INVALID_ARGUMENT;
                return 0;
            }
            uint64_t instance_id = 0;
            std::memcpy(&instance_id, req, sizeof(instance_id));
            {
                std::lock_guard<std::mutex> lock(g_state_mutex);
                g_instances.erase(SrInstanceKey{client_id, instance_id});
            }
            *out_status = BS_OK;
            return 0;
        }

        default:
            *out_status = BS_ERR_NOT_SUPPORTED;
            return 0;
    }
}

extern "C" int bs_sr_handle_request(
    uint32_t    cmd,
    const void *req,
    uint32_t    req_len,
    uint32_t   *out_status,
    void      **out_resp,
    uint32_t   *out_resp_len
) {
    return bs_sr_handle_request_for_client(0, cmd, req, req_len, out_status, out_resp, out_resp_len);
}

extern "C" void bs_sr_client_disconnect(uint64_t client_id) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    for (auto it = g_instances.begin(); it != g_instances.end(); ) {
        if (it->first.client_id == client_id) {
            it = g_instances.erase(it);
        } else {
            ++it;
        }
    }
}
