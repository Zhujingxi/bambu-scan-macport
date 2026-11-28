#include "bambuscan_protocol.h"
#include "bs_sr.h"

#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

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

static void make_clean_pattern(std::vector<uint8_t> &img, uint32_t w, uint32_t h) {
    img.resize(static_cast<size_t>(w) * h * 3);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            double fx = static_cast<double>(x) / w;
            double fy = static_cast<double>(y) / h;
            double dx = fx - 0.5, dy = fy - 0.5;
            double r = std::sqrt(dx * dx + dy * dy);
            /* Diagonal stripes + radial chirp + smooth gradients (representative 3D UV texture) */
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

static void run_sr_call(uint64_t inst, uint32_t kind, uint32_t w, uint32_t h, uint32_t scale,
                        uint32_t mode, const std::vector<uint8_t> &src,
                        BsSrProcessResp &out_hdr, std::vector<uint8_t> &out_px, double &ms) {
    std::vector<uint8_t> req(sizeof(BsSrProcessReq) + src.size());
    BsSrProcessReq pr{};
    pr.instance_id  = inst;
    pr.model_kind   = kind;
    pr.width        = w;
    pr.height       = h;
    pr.channels     = 3;
    pr.scale_factor = scale;
    pr.src_bytes    = static_cast<uint32_t>(src.size());
    pr.dst_bytes    = static_cast<uint32_t>(w * scale * h * scale * 3);
    pr.mode         = mode;
    std::memcpy(req.data(), &pr, sizeof(pr));
    std::memcpy(req.data() + sizeof(pr), src.data(), src.size());

    uint32_t status = 999;
    void *resp = nullptr;
    uint32_t resp_len = 0;

    auto t0 = std::chrono::steady_clock::now();
    int rc = bs_sr_handle_request(BS_CMD_SR_PROCESS, req.data(), static_cast<uint32_t>(req.size()),
                                  &status, &resp, &resp_len);
    auto t1 = std::chrono::steady_clock::now();
    ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    assert(rc == 0);
    assert(status == BS_OK);
    assert(resp != nullptr && resp_len >= sizeof(BsSrProcessResp));
    std::memcpy(&out_hdr, resp, sizeof(BsSrProcessResp));
    assert(resp_len == sizeof(BsSrProcessResp) + out_hdr.dst_bytes);
    out_px.assign(static_cast<uint8_t *>(resp) + sizeof(BsSrProcessResp),
                  static_cast<uint8_t *>(resp) + resp_len);
    std::free(resp);
}

int main() {
    for (uint32_t kind : {BS_SR_MODEL_NAFNET, BS_SR_MODEL_RESRGAN}) {
        const char *path = (kind == BS_SR_MODEL_NAFNET) ? "models/image_HQ.model" : "models/image_HD.model";
        uint32_t plen = static_cast<uint32_t>(std::strlen(path));
        std::vector<uint8_t> buf(sizeof(BsSrInitReq) + plen);
        BsSrInitReq ir{kind, kind, plen};
        std::memcpy(buf.data(), &ir, sizeof(ir));
        std::memcpy(buf.data() + sizeof(ir), path, plen);
        uint32_t status = 999;
        void *resp = nullptr;
        uint32_t rlen = 0;
        assert(bs_sr_handle_request(BS_CMD_SR_INIT, buf.data(), static_cast<uint32_t>(buf.size()),
                                    &status, &resp, &rlen) == 0);
        assert(status == BS_OK);
        assert(resp == nullptr);
    }

    const uint32_t W = 256, H = 256;
    std::vector<uint8_t> clean, noisy;
    make_clean_pattern(clean, W, H);
    add_pseudo_gaussian_noise(clean, noisy, 15.0);
    double noisy_psnr = compute_psnr(clean.data(), noisy.data(), clean.size());

    for (uint32_t mode : {2u, 1u}) {
        BsSrProcessResp rh{};
        std::vector<uint8_t> out;
        double ms = 0.0;
        run_sr_call(1, BS_SR_MODEL_NAFNET, W, H, 1, mode, noisy, rh, out, ms);
        assert(rh.out_width == W && rh.out_height == H);
        assert(rh.used_metal == (mode == 1u ? 1u : 0u));
        double psnr = compute_psnr(clean.data(), out.data(), clean.size());
        std::printf("NAFNet 1x (%s) %ux%u: noisy_psnr=%.2f dB -> denoised_psnr=%.2f dB (+%.2f dB), latency=%.2f ms\n",
                    mode == 1u ? "metal" : "fallback", W, H, noisy_psnr, psnr, psnr - noisy_psnr, ms);
        assert(psnr > noisy_psnr + 2.0);
    }

    const uint32_t HW = 512, HH = 512;
    std::vector<uint8_t> hr, lr, nn;
    make_clean_pattern(hr, HW, HH);
    downsample_2x(hr, HW, HH, lr);
    upsample_nearest_2x(lr, HW / 2, HH / 2, nn);
    double nn_psnr = compute_psnr(hr.data(), nn.data(), hr.size());

    for (uint32_t mode : {2u, 1u}) {
        BsSrProcessResp rh{};
        std::vector<uint8_t> out;
        double ms = 0.0;
        run_sr_call(2, BS_SR_MODEL_RESRGAN, HW / 2, HH / 2, 2, mode, lr, rh, out, ms);
        assert(rh.out_width == HW && rh.out_height == HH);
        assert(rh.used_metal == (mode == 1u ? 1u : 0u));
        double psnr = compute_psnr(hr.data(), out.data(), hr.size());
        std::printf("ResrGan 2x (%s) %ux%u->%ux%u: nearest_psnr=%.2f dB -> sr_psnr=%.2f dB (+%.2f dB), latency=%.2f ms\n",
                    mode == 1u ? "metal" : "fallback", HW / 2, HH / 2, HW, HH, nn_psnr, psnr, psnr - nn_psnr, ms);
        assert(psnr > nn_psnr + 2.0);
    }

    for (uint64_t id : {1ull, 2ull}) {
        uint32_t status = 999;
        assert(bs_sr_handle_request(BS_CMD_SR_DESTROY, &id, sizeof(id), &status, nullptr, nullptr) == 0);
        assert(status == BS_OK);
    }

    std::printf("ALL NATIVE SR RUNTIME TESTS PASSED\n");
    return 0;
}
