#import <CommonCrypto/CommonDigest.h>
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
#include <array>
#include <atomic>
#include <memory>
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

using FileStamp = std::array<uint64_t, 7>;

static FileStamp file_stamp(const struct stat &st) {
    return {(uint64_t)st.st_dev, st.st_ino, (uint64_t)st.st_size,
            (uint64_t)st.st_ctimespec.tv_sec, (uint64_t)st.st_ctimespec.tv_nsec,
            (uint64_t)st.st_mtimespec.tv_sec, (uint64_t)st.st_mtimespec.tv_nsec};
}

static bool read_file_bytes(const std::string &path, std::vector<uint8_t> &buf,
                            const FileStamp *expected = nullptr) {
    std::unique_ptr<FILE, decltype(&fclose)> f(fopen(path.c_str(), "rb"), fclose);
    struct stat st;
    if (!f || fstat(fileno(f.get()), &st) || !S_ISREG(st.st_mode) ||
        (expected && file_stamp(st) != *expected)) return false;
    buf.resize(st.st_size);
    if (buf.empty()) return true;
    size_t count = fread(buf.data(), 1, buf.size(), f.get());
    if (count != buf.size()) {
        buf.resize(count);
        return false;
    }
    return !expected || (fstat(fileno(f.get()), &st) == 0 && file_stamp(st) == *expected);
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
            std::vector<uint8_t> raw;
            read_file_bytes(dpath + "/" + fn, raw);
            std::string txt((const char *)raw.data(), raw.size());
            while (!txt.empty() && txt.back() == '\0') txt.pop_back();
            out.push_back({dll, fn, std::move(txt)});
        }
    }
}

struct Dll {
    std::string name;
    FileStamp stamp;
};

static bool list_dlls(const std::string &app_dir, std::vector<Dll> &dlls) {
    DIR *d = opendir(app_dir.c_str());
    if (!d) return false;
    bool complete = true;
    for (;;) {
        errno = 0;
        struct dirent *ent = readdir(d);
        if (!ent) {
            if (errno) complete = false;
            break;
        }
        std::string fn = ent->d_name;
        if (fn.size() > 4 &&
            strcasecmp(fn.substr(fn.size() - 4).c_str(), ".dll") == 0 &&
            strncasecmp(fn.c_str(), "nvinfer", 7) != 0) {
            struct stat st;
            if (fstatat(dirfd(d), fn.c_str(), &st, 0) != 0) {
                complete = false;
            } else if (S_ISREG(st.st_mode)) {
                dlls.push_back({fn, file_stamp(st)});
            }
        }
    }
    closedir(d);
    std::sort(dlls.begin(), dlls.end(), [](const Dll &a, const Dll &b) { return a.name < b.name; });
    return complete;
}

static bool extract_ptx(const std::string &app_dir, const std::vector<Dll> &dlls, std::vector<PtxItem> &out) {
    bool complete = true;
    const uint8_t magic[4] = { 0x50, 0xed, 0x55, 0xba }; // LE 0xba55ed50
    for (const auto &dll : dlls) {
        const auto &fn = dll.name;
        std::vector<uint8_t> bin;
        if (!read_file_bytes(app_dir + "/" + fn, bin, &dll.stamp)) {
            complete = false;
            continue;
        }
        if (bin.size() < 64) continue;
        std::string dll_stem = fn.substr(0, fn.size() - 4);
        uint32_t mod_idx = 0;

        size_t pos = 0;
        while (pos + 16 <= bin.size()) {
            const uint8_t *hit = (const uint8_t *)memmem(bin.data() + pos, bin.size() - pos, magic, 4);
            if (!hit) break;
            size_t foff = (size_t)(hit - bin.data());
            if (bin.size() - foff < 16) break;
            uint16_t ver = 0, hsz = 0;
            uint64_t fat_sz = 0;
            memcpy(&ver, hit + 4, 2);
            memcpy(&hsz, hit + 6, 2);
            memcpy(&fat_sz, hit + 8, 8);
            if (ver != 1 || hsz < 16 || hsz > bin.size() - foff ||
                fat_sz == 0 || fat_sz > bin.size() - foff - hsz) {
                pos = foff + 4;
                continue;
            }

            const uint8_t *cur = hit + hsz;
            const uint8_t *end = hit + hsz + fat_sz;
            uint32_t best_arch = 0;
            std::string best_ptx;
            while (end - cur >= 64) {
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
                size_t remaining = end - cur;
                if (ehsz < 64 || ehsz > remaining || padded_sz > remaining - ehsz) break;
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
    return complete;
}

// Bump this prefix whenever the extraction rules or the on-disk layout change.
// Names are NUL-terminated, followed by fixed-width, native-endian stat fields.
static std::string discovery_manifest(const std::vector<Dll> &dlls) {
    std::string manifest = "BambuScan PTX v1\n";
    for (const auto &dll : dlls) {
        manifest.append(dll.name.c_str(), dll.name.size() + 1);
        manifest.append((const char *)dll.stamp.data(), sizeof(dll.stamp));
    }
    manifest.push_back('\0');
    return manifest;
}

// These bounds only limit caching. Larger installations still use fresh extraction.
static constexpr size_t kMaxCacheBytes = 512 * 1024 * 1024;
static constexpr size_t kMaxModuleBytes = 128 * 1024 * 1024;
static constexpr size_t kMaxModules = 65536;

static bool load_discovery_cache(const std::string &path, const std::string &manifest,
                                 std::vector<PtxItem> &out) {
    struct stat st;
    if (lstat(path.c_str(), &st) || !S_ISREG(st.st_mode) || (size_t)st.st_size > kMaxCacheBytes ||
        (size_t)st.st_size <= manifest.size() + CC_SHA256_DIGEST_LENGTH) return false;
    const auto expected = file_stamp(st);
    std::unique_ptr<FILE, decltype(&fclose)> f(fopen(path.c_str(), "rb"), fclose);
    if (!f || fstat(fileno(f.get()), &st) || file_stamp(st) != expected) return false;

    // Hash the whole snapshot, including record boundaries, names and inventory.
    // Stream PTX directly into its final allocation.
    size_t remaining = st.st_size - CC_SHA256_DIGEST_LENGTH;
    CC_SHA256_CTX hash;
    CC_SHA256_Init(&hash);
    auto read = [&](void *data, size_t size) {
        if (size > remaining || fread(data, 1, size, f.get()) != size) return false;
        CC_SHA256_Update(&hash, data, (CC_LONG)size);
        remaining -= size;
        return true;
    };
    std::string stored(manifest.size(), '\0');
    if (!read(stored.data(), stored.size()) || stored != manifest) return false;
    auto read_field = [&](std::string &field, size_t limit) {
        uint32_t size;
        if (!read(&size, sizeof(size)) || !size || size > limit || size > remaining) return false;
        field.resize(size);
        return read(field.data(), size);
    };
    std::vector<PtxItem> items;
    while (remaining) {
        if (items.size() >= kMaxModules) return false;
        auto &item = items.emplace_back();
        if (!read_field(item.dll_name, NAME_MAX) || !read_field(item.mod_name, 64) ||
            !read_field(item.ptx_text, kMaxModuleBytes)) return false;
    }
    uint8_t actual[CC_SHA256_DIGEST_LENGTH], digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(actual, &hash);
    if (fread(digest, 1, sizeof(digest), f.get()) != sizeof(digest) ||
        memcmp(actual, digest, sizeof(digest)) ||
        fstat(fileno(f.get()), &st) || file_stamp(st) != expected) return false;
    out.swap(items);
    return true;
}

static void store_discovery_cache(const std::string &path, const std::string &manifest,
                                  const std::vector<PtxItem> &items) {
    if (items.empty() || items.size() > kMaxModules) return;
    size_t size = manifest.size() + CC_SHA256_DIGEST_LENGTH;
    for (const auto &item : items) {
        size += 3 * sizeof(uint32_t) + item.dll_name.size() + item.mod_name.size() + item.ptx_text.size();
        if (size > kMaxCacheBytes || item.ptx_text.size() > kMaxModuleBytes) return;
    }
    @autoreleasepool {
        NSString *file = [NSString stringWithUTF8String:path.c_str()];
        if (!file) return;
        if (![NSFileManager.defaultManager createDirectoryAtPath:file.stringByDeletingLastPathComponent
                                    withIntermediateDirectories:YES attributes:nil error:nil]) return;
        NSMutableData *snapshot = [NSMutableData dataWithCapacity:size];
        [snapshot appendBytes:manifest.data() length:manifest.size()];
        for (const auto &item : items) {
            for (const auto *field : {&item.dll_name, &item.mod_name, &item.ptx_text}) {
                uint32_t length = (uint32_t)field->size();
                [snapshot appendBytes:&length length:sizeof(length)];
                [snapshot appendBytes:field->data() length:length];
            }
        }
        uint8_t digest[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(snapshot.bytes, (CC_LONG)snapshot.length, digest);
        [snapshot appendBytes:digest length:sizeof(digest)];
        [snapshot writeToFile:file options:NSDataWritingAtomic error:nil];
    }
}

static void collect_ptx_from_app_dir(const std::string &app_dir, std::vector<PtxItem> &out) {
    const char *cache_dir = getenv("BAMBUSCAN_METAL_CACHE");
    std::string path;
    if (cache_dir && *cache_dir) path = std::string(cache_dir) + "/ptx-discovery.bin";

    // Recheck the entire directory after reading, including DLLs without PTX.
    // If the installation changed, discard the snapshot and retry from source.
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::vector<Dll> dlls;
        bool complete = list_dlls(app_dir, dlls);
        auto manifest = discovery_manifest(dlls);
        bool hit = complete && !path.empty() && attempt == 0 && load_discovery_cache(path, manifest, out);
        bool read_all = hit || extract_ptx(app_dir, dlls, out);
        std::vector<Dll> after;
        bool verified = list_dlls(app_dir, after);
        if (discovery_manifest(after) == manifest && (!hit || verified)) {
            // Return fresh results for a stable, partially readable installation.
            // Only publish snapshots of a fully verified inventory.
            if (!hit && complete && read_all && verified && !path.empty())
                store_discovery_cache(path, manifest, out);
            return;
        }
        out.clear();
    }
    fprintf(stderr, "Could not read a stable DLL inventory from %s\n", app_dir.c_str());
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
        BsIpcClient client = {PTHREAD_MUTEX_INITIALIZER, -1, 0, 0};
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

    BsIpcClient client = {PTHREAD_MUTEX_INITIALIZER, -1, 0, 0};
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
