#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "bs_metal_server.h"
#include "../../include/bambuscan_unix_ipc.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

extern "C" int bs_metal_compile_ptx_benchmark_ex(
    BsMetalContext *ctx,
    const char     *ptx_src,
    size_t          ptx_len,
    bool            bypass_cache,
    uint32_t       *out_kernel_count,
    uint32_t       *out_kernel_ok_count,
    uint32_t       *out_spilled_count,
    double         *out_ptx2msl_ms,
    double         *out_mtl_ms,
    int            *out_cache_hit,
    char           *err_buf,
    size_t          err_cap
);

struct PtxItem {
    std::string dll_name;
    std::string mod_name;
    std::string ptx_text;
};

struct ModResult {
    std::string dll_name;
    std::string mod_name;
    size_t      ptx_bytes;
    uint32_t    kernels_total;
    uint32_t    kernels_ok;
    uint32_t    spilled_kernels;
    double      ptx2msl_ms;
    double      cold_mtl_ms;
    double      warm_mtl_ms;
    int         warm_cache_hit;
    bool        passed;
    std::string error;
};

static std::vector<uint8_t> read_file_bytes(const std::string &path) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return {};
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> buf((size_t)(sz > 0 ? sz : 0));
    if (sz > 0) {
        size_t r = fread(buf.data(), 1, (size_t)sz, f);
        buf.resize(r);
    }
    fclose(f);
    return buf;
}

static int lz4_decompress_block(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap, size_t *out_len) {
    size_t ip = 0, op = 0;
    while (ip < src_len) {
        uint8_t tok = src[ip++];
        size_t lit = tok >> 4;
        if (lit == 15) {
            while (ip < src_len) {
                uint8_t b = src[ip++];
                lit += b;
                if (b != 255) break;
            }
        }
        if (ip + lit > src_len || op + lit > dst_cap) return -1;
        memcpy(dst + op, src + ip, lit);
        ip += lit;
        op += lit;
        if (ip >= src_len || op >= dst_cap) break;

        if (ip + 2 > src_len) return -1;
        size_t off = (size_t)src[ip] | ((size_t)src[ip + 1] << 8);
        ip += 2;
        if (off == 0 || off > op) return -1;

        size_t mlen = (size_t)(tok & 0xF) + 4;
        if ((tok & 0xF) == 15) {
            while (ip < src_len) {
                uint8_t b = src[ip++];
                mlen += b;
                if (b != 255) break;
            }
        }
        if (op + mlen > dst_cap) return -1;
        for (size_t k = 0; k < mlen; ++k) {
            dst[op] = dst[op - off];
            op++;
        }
    }
    *out_len = op;
    return 0;
}

static void collect_ptx_from_ptx_dir(const std::string &root, std::vector<PtxItem> &out) {
    DIR *d = opendir(root.c_str());
    if (!d) return;
    std::vector<std::string> subdirs;
    struct dirent *ent;
    while ((ent = readdir(d)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        std::string full = root + "/" + ent->d_name;
        struct stat st;
        if (stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            subdirs.push_back(ent->d_name);
        }
    }
    closedir(d);
    std::sort(subdirs.begin(), subdirs.end());

    for (const auto &dll : subdirs) {
        std::string dpath = root + "/" + dll;
        DIR *sd = opendir(dpath.c_str());
        if (!sd) continue;
        std::vector<std::string> files;
        while ((ent = readdir(sd)) != nullptr) {
            std::string fn = ent->d_name;
            if (fn.size() > 4 && fn.substr(fn.size() - 4) == ".ptx") {
                files.push_back(fn);
            }
        }
        closedir(sd);
        std::sort(files.begin(), files.end());
        for (const auto &fn : files) {
            std::vector<uint8_t> raw = read_file_bytes(dpath + "/" + fn);
            std::string txt((const char *)raw.data(), raw.size());
            while (!txt.empty() && txt.back() == '\0') txt.pop_back();
            out.push_back({dll, fn, std::move(txt)});
        }
    }
}

static void collect_ptx_from_app_dir(const std::string &app_dir, std::vector<PtxItem> &out) {
    DIR *d = opendir(app_dir.c_str());
    if (!d) return;
    std::vector<std::string> dlls;
    struct dirent *ent;
    while ((ent = readdir(d)) != nullptr) {
        std::string fn = ent->d_name;
        if (fn.size() > 4 &&
            strcasecmp(fn.substr(fn.size() - 4).c_str(), ".dll") == 0 &&
            strcasecmp(fn.c_str(), "nvinfer_10.dll") != 0 &&
            strncasecmp(fn.c_str(), "nvinfer", 7) != 0) {
            dlls.push_back(fn);
        }
    }
    closedir(d);
    std::sort(dlls.begin(), dlls.end());

    const uint8_t magic[4] = { 0x50, 0xed, 0x55, 0xba }; // LE 0xba55ed50
    for (const auto &fn : dlls) {
        std::string full = app_dir + "/" + fn;
        std::vector<uint8_t> bin = read_file_bytes(full);
        if (bin.size() < 64) continue;
        std::string dll_stem = fn.substr(0, fn.size() - 4);
        uint32_t mod_idx = 0;

        size_t pos = 0;
        while (pos + 16 <= bin.size()) {
            const uint8_t *hit = (const uint8_t *)memmem(bin.data() + pos, bin.size() - pos, magic, 4);
            if (!hit) break;
            size_t foff = (size_t)(hit - bin.data());
            uint16_t ver = 0, hsz = 0;
            uint64_t fat_sz = 0;
            memcpy(&ver, hit + 4, 2);
            memcpy(&hsz, hit + 6, 2);
            memcpy(&fat_sz, hit + 8, 8);
            if (ver != 1 || hsz < 16 || fat_sz == 0 || foff + hsz + fat_sz > bin.size()) {
                pos = foff + 4;
                continue;
            }

            const uint8_t *cur = hit + hsz;
            const uint8_t *end = hit + hsz + fat_sz;
            uint32_t best_arch = 0;
            std::string best_ptx;
            while (cur + 64 <= end) {
                uint16_t kind = 0;
                uint32_t ehsz = 0, comp_sz = 0, sm_arch = 0;
                uint64_t padded_sz = 0, flags = 0, uncomp_sz = 0;
                memcpy(&kind, cur + 0, 2);
                memcpy(&ehsz, cur + 4, 4);
                memcpy(&padded_sz, cur + 8, 8);
                memcpy(&comp_sz, cur + 16, 4);
                memcpy(&sm_arch, cur + 28, 4);
                memcpy(&flags, cur + 40, 8);
                memcpy(&uncomp_sz, cur + 56, 8);
                if (ehsz < 64 || cur + ehsz + padded_sz > end) break;
                if (kind == 1 && (best_ptx.empty() || sm_arch >= best_arch)) {
                    const uint8_t *payload = cur + ehsz;
                    std::string decoded;
                    if (flags & 0x2000ull) {
                        if (uncomp_sz > 0 && uncomp_sz < 128ull * 1024ull * 1024ull) {
                            std::vector<uint8_t> dbuf((size_t)uncomp_sz + 1);
                            size_t out_l = 0;
                            size_t in_l = comp_sz ? (size_t)comp_sz : (size_t)padded_sz;
                            if (in_l <= padded_sz &&
                                lz4_decompress_block(payload, in_l, dbuf.data(), (size_t)uncomp_sz, &out_l) == 0) {
                                decoded.assign((const char *)dbuf.data(), out_l);
                            }
                        }
                    } else if ((flags & 0x1000ull) == 0) {
                        decoded.assign((const char *)payload, strnlen((const char *)payload, (size_t)padded_sz));
                    }
                    while (!decoded.empty() && decoded.back() == '\0') decoded.pop_back();
                    if (!decoded.empty() && decoded.find(".version ") != std::string::npos) {
                        best_ptx = std::move(decoded);
                        best_arch = sm_arch;
                    }
                }
                cur += ehsz + padded_sz;
            }

            if (!best_ptx.empty()) {
                char mname[64];
                snprintf(mname, sizeof(mname), "mod_%04u_sm%u.ptx", mod_idx++, best_arch ? best_arch : 89u);
                out.push_back({dll_stem, mname, std::move(best_ptx)});
                pos = foff + hsz + (size_t)fat_sz;
            } else {
                pos = foff + 4;
            }
        }
    }
}

static int precompile_for_engine(const std::string &socket, std::vector<PtxItem> &items) {
    setenv("BAMBUSCAN_ENGINE_SOCK", socket.c_str(), 1);
    setenv("BAMBUSCAN_REQUIRE_PRECOMPILED", "1", 1);
    std::stable_sort(items.begin(), items.end(), [](const PtxItem &lhs, const PtxItem &rhs) {
        return lhs.ptx_text.size() > rhs.ptx_text.size();
    });

    uint64_t memory_slots = NSProcessInfo.processInfo.physicalMemory / (8ull * 1024 * 1024 * 1024);
    size_t workers = std::min({items.size(), size_t(8), size_t(std::max<uint64_t>(1, memory_slots))});
    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    auto prepare = [&] {
        BsIpcClient client = {PTHREAD_MUTEX_INITIALIZER, -1, 0};
        while (!failed.load()) {
            size_t index = next.fetch_add(1);
            if (index >= items.size()) break;
            const auto &item = items[index];
            printf("Preparing %s/%s\n", item.dll_name.c_str(), item.mod_name.c_str());
            fflush(stdout);
            uint32_t status = BS_ERR_IO;
            int rc = bs_ipc_call(&client, BS_CMD_PRECOMPILE_MODULE, item.ptx_text.data(),
                                 (uint32_t)item.ptx_text.size(), &status, nullptr, nullptr, nullptr);
            if (rc != 0 || status != BS_OK) {
                fprintf(stderr, "CUDA precompile failed for %s/%s (status %u). See engine.log.\n",
                        item.dll_name.c_str(), item.mod_name.c_str(), status);
                failed.store(true);
            }
        }
        if (client.fd >= 0) close(client.fd);
        pthread_mutex_destroy(&client.lock);
    };
    dispatch_apply(workers, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t) {
        prepare();
    });
    if (failed.load()) return 2;

    BsIpcClient client = {PTHREAD_MUTEX_INITIALIZER, -1, 0};
    uint32_t status = BS_ERR_IO;
    int rc = bs_ipc_call(&client, BS_CMD_FINISH_PRECOMPILE, nullptr, 0,
                         &status, nullptr, nullptr, nullptr);
    if (client.fd >= 0) close(client.fd);
    pthread_mutex_destroy(&client.lock);
    if (rc != 0 || status != BS_OK) {
        fprintf(stderr, "Could not enable precompiled-only CUDA mode (status %u).\n", status);
        return 2;
    }
    printf("Prepared %zu CUDA modules; engine is ready.\n", items.size());
    return 0;
}

int main(int argc, char **argv) {
    const char *home = getenv("HOME");
    if (!home) home = "/tmp";
    std::string ptx_dir = std::string(home) + "/Library/Application Support/BambuScan/ExtractedPTX";
    std::string app_dir = "";
    std::string cache_dir = "";
    std::string report_path = "";
    std::string filter_sub = "";
    std::string engine_socket;
    bool skip_warm = false;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--ptx-dir") == 0 && i + 1 < argc) {
            ptx_dir = argv[++i];
        } else if (strcmp(argv[i], "--app-dir") == 0 && i + 1 < argc) {
            app_dir = argv[++i];
        } else if (strcmp(argv[i], "--cache-dir") == 0 && i + 1 < argc) {
            cache_dir = argv[++i];
        } else if (strcmp(argv[i], "--report") == 0 && i + 1 < argc) {
            report_path = argv[++i];
        } else if (strcmp(argv[i], "--filter") == 0 && i + 1 < argc) {
            filter_sub = argv[++i];
        } else if (strcmp(argv[i], "--engine-socket") == 0 && i + 1 < argc) {
            engine_socket = argv[++i];
        } else if (strcmp(argv[i], "--no-warm") == 0) {
            skip_warm = true;
        }
    }

    if (!cache_dir.empty()) {
        setenv("BAMBUSCAN_METAL_CACHE", cache_dir.c_str(), 1);
    }

    std::vector<PtxItem> items;
    if (!app_dir.empty()) {
        collect_ptx_from_app_dir(app_dir, items);
    } else {
        collect_ptx_from_ptx_dir(ptx_dir, items);
    }

    if (!filter_sub.empty()) {
        std::vector<PtxItem> filtered;
        for (auto &it : items) {
            std::string key = it.dll_name + "/" + it.mod_name;
            if (key.find(filter_sub) != std::string::npos) {
                filtered.push_back(std::move(it));
            }
        }
        items = std::move(filtered);
    }

    if (items.empty()) {
        fprintf(stderr, "No canonical PTX modules found in %s\n",
                !app_dir.empty() ? app_dir.c_str() : ptx_dir.c_str());
        return 1;
    }

    if (!engine_socket.empty()) return precompile_for_engine(engine_socket, items);

    BsMetalContext *ctx = bs_metal_context_create();
    if (!ctx) {
        fprintf(stderr, "Failed to create Metal context\n");
        return 1;
    }

    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    printf("BambuScan PTX->MSL->Metal Compiler (%s)\n", dev.name.UTF8String);
    printf("Compiling %zu canonical PTX modules from %s...\n",
           items.size(), !app_dir.empty() ? app_dir.c_str() : ptx_dir.c_str());

    std::vector<ModResult> results;
    uint32_t total_mods_ok = 0;
    uint32_t total_kernels = 0;
    uint32_t total_kernels_ok = 0;
    uint32_t total_spilled = 0;
    double sum_ptx2msl = 0, sum_cold = 0, sum_warm = 0;

    for (const auto &item : items) {
        ModResult mr;
        mr.dll_name = item.dll_name;
        mr.mod_name = item.mod_name;
        mr.ptx_bytes = item.ptx_text.size();
        mr.kernels_total = 0;
        mr.kernels_ok = 0;
        mr.spilled_kernels = 0;
        mr.ptx2msl_ms = 0;
        mr.cold_mtl_ms = 0;
        mr.warm_mtl_ms = 0;
        mr.warm_cache_hit = 0;

        char err_buf[2048] = {0};
        int hit1 = 0;
        int rc = bs_metal_compile_ptx_benchmark_ex(
            ctx, item.ptx_text.c_str(), item.ptx_text.size(), true,
            &mr.kernels_total, &mr.kernels_ok, &mr.spilled_kernels,
            &mr.ptx2msl_ms, &mr.cold_mtl_ms, &hit1,
            err_buf, sizeof(err_buf));
        mr.passed = (rc == BS_OK && mr.kernels_ok == mr.kernels_total);
        mr.error = err_buf;

        if (!skip_warm && mr.kernels_ok > 0) {
            double p2 = 0;
            uint32_t k2 = 0, ko2 = 0, sp2 = 0;
            char err2[256] = {0};
            bs_metal_compile_ptx_benchmark_ex(
                ctx, item.ptx_text.c_str(), item.ptx_text.size(), false,
                &k2, &ko2, &sp2, &p2, &mr.warm_mtl_ms, &mr.warm_cache_hit,
                err2, sizeof(err2));
        }

        if (mr.passed) total_mods_ok++;
        total_kernels += mr.kernels_total;
        total_kernels_ok += mr.kernels_ok;
        total_spilled += mr.spilled_kernels;
        sum_ptx2msl += mr.ptx2msl_ms;
        sum_cold += mr.cold_mtl_ms;
        sum_warm += mr.warm_mtl_ms;

        printf("  [%s] %-22s %-18s kernels=%u/%u spilled=%u ptx2msl=%.2fms cold=%.2fms warm=%.2fms (hit=%d) %s\n",
               mr.passed ? "PASS" : "FAIL",
               mr.dll_name.c_str(), mr.mod_name.c_str(),
               mr.kernels_ok, mr.kernels_total, mr.spilled_kernels,
               mr.ptx2msl_ms, mr.cold_mtl_ms, mr.warm_mtl_ms, mr.warm_cache_hit,
               mr.passed ? "" : mr.error.c_str());
        fflush(stdout);
        results.push_back(std::move(mr));
    }

    printf("\nSUMMARY: modules=%u/%zu passed, kernels=%u/%u passed (spilled>32KB=%u), total ptx2msl=%.2fms, cold_mtl=%.2fms, warm_mtl=%.2fms\n",
           total_mods_ok, results.size(), total_kernels_ok, total_kernels, total_spilled,
           sum_ptx2msl, sum_cold, sum_warm);

    if (!report_path.empty()) {
        FILE *rf = fopen(report_path.c_str(), "w");
        if (rf) {
            fprintf(rf, "# BambuScan PTX -> MSL -> Metal Compilation Report\n\n");
            fprintf(rf, "- **GPU Device**: `%s` (`maxThreadgroupMemoryLength = 32768` B)\n", dev.name.UTF8String);
            fprintf(rf, "- **Canonical PTX Modules**: %zu (`%u` passed)\n", results.size(), total_mods_ok);
            fprintf(rf, "- **Entry Kernels**: %u / %u compiled to live `MTLComputePipelineState`\n", total_kernels_ok, total_kernels);
            fprintf(rf, "- **Spilled Static `.shared` (`> 32,768` B -> Unified Memory `[[buffer(4)]]`)**: %u kernels\n", total_spilled);
            fprintf(rf, "- **Total `ptx2msl` Translation Time**: %.2f ms\n", sum_ptx2msl);
            fprintf(rf, "- **Total Cold Metal Compile Time**: %.2f ms\n", sum_cold);
            fprintf(rf, "- **Total Warm `MTLBinaryArchive` Reload Time**: %.2f ms\n\n", sum_warm);
            fprintf(rf, "| DLL | Module | PTX Size | Kernels | Spilled (>32KB) | `ptx2msl` (ms) | Cold Metal (ms) | Warm Cache (ms) | Cache Hit | Status |\n");
            fprintf(rf, "|---|---|---:|---:|---:|---:|---:|---:|:---:|:---:|\n");
            for (const auto &r : results) {
                fprintf(rf, "| `%s` | `%s` | %zu B | %u/%u | %u | %.2f | %.2f | %.2f | %s | %s |\n",
                        r.dll_name.c_str(), r.mod_name.c_str(), r.ptx_bytes,
                        r.kernels_ok, r.kernels_total, r.spilled_kernels,
                        r.ptx2msl_ms, r.cold_mtl_ms, r.warm_mtl_ms,
                        r.warm_cache_hit ? "YES" : (r.kernels_total == 0 ? "N/A" : "NO"),
                        r.passed ? "PASS" : "FAIL");
            }
            if (total_mods_ok < results.size()) {
                fprintf(rf, "\n## Diagnostics\n\n");
                for (const auto &r : results) {
                    if (!r.passed) {
                        fprintf(rf, "- `%s/%s`: %s\n", r.dll_name.c_str(), r.mod_name.c_str(), r.error.c_str());
                    }
                }
            }
            fclose(rf);
            printf("Wrote report to %s\n", report_path.c_str());
        }
    }

    bs_metal_context_destroy(ctx);
    return (total_mods_ok == results.size()) ? 0 : 2;
}
