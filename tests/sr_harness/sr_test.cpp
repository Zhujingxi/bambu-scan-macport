#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

struct MsvcStringRaw {
    union {
        char  buf[16];
        char *ptr;
    } u;
    uint64_t size;
    uint64_t res;
};

static_assert(sizeof(MsvcStringRaw) == 32, "MSVC x64 std::string size");
static_assert(offsetof(MsvcStringRaw, u) == 0, "u offset");
static_assert(offsetof(MsvcStringRaw, size) == 16, "_Mysize offset");
static_assert(offsetof(MsvcStringRaw, res) == 24, "_Myres offset");

struct MsvcString {
    MsvcStringRaw raw{};
    char         *owned = nullptr;

    explicit MsvcString(const char *s) {
        size_t len = std::strlen(s);
        raw.size = len;
        if (len <= 15) {
            raw.res = 15;
            std::memcpy(raw.u.buf, s, len + 1);
        } else {
            raw.res = len;
            owned = static_cast<char *>(std::malloc(len + 1));
            assert(owned != nullptr);
            std::memcpy(owned, s, len + 1);
            raw.u.ptr = owned;
        }
    }
    ~MsvcString() {
        std::free(owned);
    }
    const MsvcStringRaw *abi() const { return &raw; }
    MsvcString(const MsvcString &) = delete;
    MsvcString &operator=(const MsvcString &) = delete;
};

struct alignas(8) SrObject16 {
    uint8_t bytes[16];
};

typedef void *(__attribute__((ms_abi)) *PFN_ctor_default)(void *self);
typedef void *(__attribute__((ms_abi)) *PFN_ctor_path)(void *self, const void *msvc_str);
typedef void  (__attribute__((ms_abi)) *PFN_dtor)(void *self);
typedef void *(__attribute__((ms_abi)) *PFN_assign)(void *self, const void *other);
typedef void  (__attribute__((ms_abi)) *PFN_init)(void *self, const void *msvc_str);
typedef void  (__attribute__((ms_abi)) *PFN_process)(void *self, const uint8_t *src, uint8_t *dst, int width, int height);
typedef void *(__cdecl *PFN_createInferRuntime)(void *logger, int32_t version);

static double compute_psnr(const uint8_t *ref, const uint8_t *img, size_t nbytes) {
    double mse = 0.0;
    for (size_t i = 0; i < nbytes; ++i) {
        double d = static_cast<double>(ref[i]) - static_cast<double>(img[i]);
        mse += d * d;
    }
    mse /= static_cast<double>(nbytes);
    if (mse <= 1e-12) return 99.0;
    return 10.0 * std::log10((255.0 * 255.0) / mse);
}

static void check_valid_rgb_stats(const std::vector<uint8_t> &buf, const char *label) {
    uint8_t vmin = 255, vmax = 0;
    double sum = 0.0;
    for (uint8_t v : buf) {
        if (v < vmin) vmin = v;
        if (v > vmax) vmax = v;
        sum += v;
    }
    double mean = sum / static_cast<double>(buf.size());
    if (!(vmin < 40 && vmax > 180 && mean > 40.0 && mean < 215.0)) {
        std::fprintf(stderr, "FAIL %s: saturated/degenerate pixels min=%u max=%u mean=%.2f\n",
                     label, vmin, vmax, mean);
        std::abort();
    }
}

static void make_clean_pattern(std::vector<uint8_t> &img, uint32_t w, uint32_t h) {
    img.resize(static_cast<size_t>(w) * h * 3);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            double fx = static_cast<double>(x) / w;
            double fy = static_cast<double>(y) / h;
            double dx = fx - 0.5, dy = fy - 0.5;
            double r = std::sqrt(dx * dx + dy * dy);
            double diag = std::tanh(8.0 * std::sin((fx * 0.8 + fy * 0.6) * 28.0));
            double ring = 0.5 + 0.5 * std::cos(r * 55.0);
            double wave = 0.5 + 0.5 * std::sin(fx * 22.0) * std::cos(fy * 19.0);
            uint8_t b = static_cast<uint8_t>(std::min(255.0, std::max(0.0, 128.0 + 75.0 * diag + 35.0 * (ring - 0.5))));
            uint8_t g = static_cast<uint8_t>(std::min(255.0, std::max(0.0, 50.0 + 155.0 * wave + 30.0 * ring)));
            uint8_t rch = static_cast<uint8_t>(std::min(255.0, std::max(0.0, 40.0 + 140.0 * fx + 60.0 * (0.5 + 0.5 * diag))));
            size_t idx = (static_cast<size_t>(y) * w + x) * 3;
            img[idx + 0] = b;
            img[idx + 1] = g;
            img[idx + 2] = rch;
        }
    }
}

static void add_pseudo_gaussian_noise(const std::vector<uint8_t> &clean, std::vector<uint8_t> &noisy, double sigma) {
    noisy.resize(clean.size());
    uint32_t seed = 0x12345678u;
    auto next_u = [&]() -> double {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<double>((seed >> 8) & 0xFFFFFFu) / static_cast<double>(0x1000000u);
    };
    for (size_t i = 0; i < clean.size(); ++i) {
        double s = 0.0;
        for (int k = 0; k < 6; ++k) s += next_u();
        double z = (s - 3.0) * std::sqrt(2.0);
        double v = static_cast<double>(clean[i]) + z * sigma;
        noisy[i] = static_cast<uint8_t>(std::min(255.0, std::max(0.0, std::round(v))));
    }
}

static void downsample_2x(const std::vector<uint8_t> &hi, uint32_t hw, uint32_t hh, std::vector<uint8_t> &lo) {
    uint32_t lw = hw / 2, lh = hh / 2;
    lo.resize(static_cast<size_t>(lw) * lh * 3);
    for (uint32_t y = 0; y < lh; ++y) {
        for (uint32_t x = 0; x < lw; ++x) {
            for (uint32_t c = 0; c < 3; ++c) {
                int sum = 0;
                for (int dy = 0; dy < 2; ++dy) {
                    for (int dx = 0; dx < 2; ++dx) {
                        size_t idx = (static_cast<size_t>(y * 2 + dy) * hw + (x * 2 + dx)) * 3 + c;
                        sum += hi[idx];
                    }
                }
                lo[(static_cast<size_t>(y) * lw + x) * 3 + c] = static_cast<uint8_t>((sum + 2) / 4);
            }
        }
    }
}

static void upsample_nearest_2x(const std::vector<uint8_t> &lo, uint32_t lw, uint32_t lh, std::vector<uint8_t> &up) {
    uint32_t hw = lw * 2, hh = lh * 2;
    up.resize(static_cast<size_t>(hw) * hh * 3);
    for (uint32_t y = 0; y < hh; ++y) {
        for (uint32_t x = 0; x < hw; ++x) {
            size_t s = (static_cast<size_t>(y / 2) * lw + (x / 2)) * 3;
            size_t d = (static_cast<size_t>(y) * hw + x) * 3;
            up[d + 0] = lo[s + 0];
            up[d + 1] = lo[s + 1];
            up[d + 2] = lo[s + 2];
        }
    }
}

template <typename Fn>
static Fn must_sym(HMODULE mod, const char *name) {
    FARPROC p = GetProcAddress(mod, name);
    if (!p) {
        std::fprintf(stderr, "Missing export: %s (err=%lu)\n", name, GetLastError());
        std::abort();
    }
    return reinterpret_cast<Fn>(reinterpret_cast<void *>(p));
}

int main() {
    char mode_buf[32] = "metal";
    DWORD env_len = GetEnvironmentVariableA("BAMBUSCAN_SR_MODE", mode_buf, sizeof(mode_buf));
    const char *mode_label = (env_len > 0 && env_len < sizeof(mode_buf)) ? mode_buf : "metal(default)";

    /* 1. Verify nvinfer_10.dll defensive stub */
    HMODULE nv = LoadLibraryA("nvinfer_10.dll");
    if (!nv) {
        std::fprintf(stderr, "Failed to load nvinfer_10.dll (err=%lu)\n", GetLastError());
        return 1;
    }
    auto pCreateInfer = must_sym<PFN_createInferRuntime>(nv, "createInferRuntime_INTERNAL");
    void *rt = pCreateInfer(nullptr, 100800);
    assert(rt == nullptr);
    std::printf("nvinfer_10.dll stub OK: createInferRuntime_INTERNAL returned nullptr\n");

    /* 2. Load rc_super_resolution.dll and resolve ALL 12 MSVC x64 exports */
    HMODULE sr = LoadLibraryA("rc_super_resolution.dll");
    if (!sr) {
        std::fprintf(stderr, "Failed to load rc_super_resolution.dll (err=%lu)\n", GetLastError());
        return 1;
    }

    auto naf_ctor_path = must_sym<PFN_ctor_path>(sr,
        "??0NAFNet@IR@@QEAA@AEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z");
    auto naf_ctor_def  = must_sym<PFN_ctor_default>(sr, "??0NAFNet@IR@@QEAA@XZ");
    auto res_ctor_path = must_sym<PFN_ctor_path>(sr,
        "??0ResrGan@SR@@QEAA@AEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z");
    auto res_ctor_def  = must_sym<PFN_ctor_default>(sr, "??0ResrGan@SR@@QEAA@XZ");
    auto naf_dtor      = must_sym<PFN_dtor>(sr, "??1NAFNet@IR@@QEAA@XZ");
    auto res_dtor      = must_sym<PFN_dtor>(sr, "??1ResrGan@SR@@QEAA@XZ");
    auto naf_assign    = must_sym<PFN_assign>(sr, "??4NAFNet@IR@@QEAAAEAV01@AEBV01@@Z");
    auto res_assign    = must_sym<PFN_assign>(sr, "??4ResrGan@SR@@QEAAAEAV01@AEBV01@@Z");
    auto naf_init      = must_sym<PFN_init>(sr,
        "?init@NAFNet@IR@@QEAAXAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z");
    auto res_init      = must_sym<PFN_init>(sr,
        "?init@ResrGan@SR@@QEAAXAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z");
    auto naf_process   = must_sym<PFN_process>(sr, "?process@NAFNet@IR@@QEAAXPEBEPEAEHH@Z");
    auto res_process   = must_sym<PFN_process>(sr, "?process@ResrGan@SR@@QEAAXPEBEPEAEHH@Z");
    std::printf("Resolved all 12 MSVC x64 exports from rc_super_resolution.dll\n");

    /* 3. Exercise SSO (<=15 chars) and Heap (>15 chars) MSVC std::string + ctors + assign + dtor */
    MsvcString sso_naf("G1/image_HQ");                          /* 11 bytes (SSO) */
    MsvcString heap_naf("C:\\BambuScan\\models\\G2\\image_HQ.model"); /* >15 bytes (Heap) */
    MsvcString sso_res("G1/image_HD");                          /* 11 bytes (SSO) */
    MsvcString heap_res("C:\\BambuScan\\models\\G2\\image_HD.model"); /* >15 bytes (Heap) */

    SrObject16 naf_a{}, naf_b{}, naf_c{};
    assert(naf_ctor_def(&naf_a) == &naf_a);
    assert(naf_a.bytes[8] == 0);
    naf_init(&naf_a, sso_naf.abi());
    assert(naf_a.bytes[8] == 1);

    assert(naf_ctor_path(&naf_b, heap_naf.abi()) == &naf_b);
    assert(naf_b.bytes[8] == 1);
    assert(naf_ctor_def(&naf_c) == &naf_c);
    assert(naf_assign(&naf_c, &naf_b) == &naf_c);
    assert(naf_c.bytes[8] == 1);
    naf_dtor(&naf_b); /* Temporary destroyed; naf_c must remain usable! */

    SrObject16 res_a{}, res_b{}, res_c{};
    assert(res_ctor_def(&res_a) == &res_a);
    assert(res_a.bytes[8] == 0);
    res_init(&res_a, sso_res.abi());
    assert(res_a.bytes[8] == 1);

    assert(res_ctor_path(&res_b, heap_res.abi()) == &res_b);
    assert(res_b.bytes[8] == 1);
    assert(res_ctor_def(&res_c) == &res_c);
    assert(res_assign(&res_c, &res_b) == &res_c);
    assert(res_c.bytes[8] == 1);
    res_dtor(&res_b); /* Temporary destroyed; res_c must remain usable! */

    /* 4. NAFNet 1x test (out-of-place via naf_a AND in-place via naf_c!) */
    const uint32_t NW = 256, NH = 256;
    std::vector<uint8_t> clean, noisy;
    make_clean_pattern(clean, NW, NH);
    add_pseudo_gaussian_noise(clean, noisy, 15.0);
    double noisy_psnr = compute_psnr(clean.data(), noisy.data(), clean.size());

    const size_t pad = 64;
    std::vector<uint8_t> dst_guarded(clean.size() + pad * 2, 0xA5);
    auto t0 = std::chrono::steady_clock::now();
    naf_process(&naf_a, noisy.data(), dst_guarded.data() + pad, static_cast<int>(NW), static_cast<int>(NH));
    auto t1 = std::chrono::steady_clock::now();
    double naf_cold_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    for (size_t i = 0; i < pad; ++i) {
        assert(dst_guarded[i] == 0xA5);
        assert(dst_guarded[pad + clean.size() + i] == 0xA5);
    }
    std::vector<uint8_t> naf_out(dst_guarded.begin() + pad, dst_guarded.begin() + pad + clean.size());
    check_valid_rgb_stats(naf_out, "NAFNet out-of-place");
    double naf_psnr = compute_psnr(clean.data(), naf_out.data(), clean.size());
    assert(naf_psnr > noisy_psnr + 3.0);

    /* In-place NAFNet call (matches btm_texture_map.dll src == dst) */
    std::vector<uint8_t> inplace = noisy;
    auto tw0 = std::chrono::steady_clock::now();
    for (int iter = 0; iter < 3; ++iter) {
        inplace = noisy;
        naf_process(&naf_c, inplace.data(), inplace.data(), static_cast<int>(NW), static_cast<int>(NH));
    }
    auto tw1 = std::chrono::steady_clock::now();
    double naf_warm_ms = std::chrono::duration<double, std::milli>(tw1 - tw0).count() / 3.0;
    double naf_inplace_psnr = compute_psnr(clean.data(), inplace.data(), clean.size());
    assert(std::fabs(naf_inplace_psnr - naf_psnr) < 0.01);

    std::printf("[%s] NAFNet 1x %ux%u: noisy=%.2f dB -> out=%.2f dB (+%.2f dB), cold=%.2f ms, warm=%.2f ms (in-place OK)\n",
                mode_label, NW, NH, noisy_psnr, naf_psnr, naf_psnr - noisy_psnr, naf_cold_ms, naf_warm_ms);

    /* 5. ResrGan 2x test (256x256 -> 512x512, verifying exact 12*W*H output bounds via canaries) */
    const uint32_t HW = 512, HH = 512;
    std::vector<uint8_t> hr, lr, nn;
    make_clean_pattern(hr, HW, HH);
    downsample_2x(hr, HW, HH, lr);
    upsample_nearest_2x(lr, HW / 2, HH / 2, nn);
    double nn_psnr = compute_psnr(hr.data(), nn.data(), hr.size());

    std::vector<uint8_t> sr_guarded(hr.size() + pad * 2, 0x5A);
    auto r0 = std::chrono::steady_clock::now();
    res_process(&res_a, lr.data(), sr_guarded.data() + pad, static_cast<int>(HW / 2), static_cast<int>(HH / 2));
    auto r1 = std::chrono::steady_clock::now();
    double res_cold_ms = std::chrono::duration<double, std::milli>(r1 - r0).count();

    for (size_t i = 0; i < pad; ++i) {
        assert(sr_guarded[i] == 0x5A);
        assert(sr_guarded[pad + hr.size() + i] == 0x5A);
    }
    std::vector<uint8_t> sr_out(sr_guarded.begin() + pad, sr_guarded.begin() + pad + hr.size());
    check_valid_rgb_stats(sr_out, "ResrGan 2x");
    double res_psnr = compute_psnr(hr.data(), sr_out.data(), hr.size());
    assert(res_psnr > nn_psnr + 3.0);

    auto rw0 = std::chrono::steady_clock::now();
    for (int iter = 0; iter < 3; ++iter) {
        res_process(&res_c, lr.data(), sr_guarded.data() + pad, static_cast<int>(HW / 2), static_cast<int>(HH / 2));
    }
    auto rw1 = std::chrono::steady_clock::now();
    double res_warm_ms = std::chrono::duration<double, std::milli>(rw1 - rw0).count() / 3.0;

    std::printf("[%s] ResrGan 2x %ux%u->%ux%u: nearest=%.2f dB -> sr=%.2f dB (+%.2f dB), cold=%.2f ms, warm=%.2f ms\n",
                mode_label, HW / 2, HH / 2, HW, HH, nn_psnr, res_psnr, res_psnr - nn_psnr, res_cold_ms, res_warm_ms);

    naf_dtor(&naf_a);
    naf_dtor(&naf_c);
    res_dtor(&res_a);
    res_dtor(&res_c);

    FreeLibrary(sr);
    FreeLibrary(nv);
    std::printf("[%s] ALL WINDOWS-IN-WINE SR HARNESS TESTS PASSED (12/12 exports)\n", mode_label);
    return 0;
}
