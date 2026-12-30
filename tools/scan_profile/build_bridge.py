# Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
# See packaging/S1_HELPER_NOTICE.txt.
"""Build the profiling Unix module from this checkout, before app signing."""

import argparse
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BRIDGE = ROOT / "wine-dlls/cudart64_12"
SOURCE = BRIDGE / "cudart64_12_unix.c"


def replace_once(source, anchor, replacement):
    if source.count(anchor) != 1:
        raise ValueError(f"Expected one bridge instrumentation site for {anchor!r}")
    return source.replace(anchor, replacement)


def instrument_rows(source, function, pointers_ready, result, arguments):
    # Time the entire copy between address translation and the result, whether
    # the bridge uses a row loop or delegates the operation to a copy helper.
    start = source.index(f"static int {function}(void *args) {{")
    end = source.index("\n}", start)
    body = source[start:end]
    indent = " " * (len(pointers_ready) - len(pointers_ready.lstrip()))
    timed = replace_once(body, pointers_ready, pointers_ready + f"\n{indent}uint64_t before = s1_now();")
    timed = replace_once(timed, result, f"{indent}s1_rows(before, {arguments});\n" + result)
    return source[:start] + timed + source[end:]


def instrument(source):
    # Install the mutex and IPC wrappers after the headers and g_lock declaration.
    anchor = "static size_t g_host_reg_count = 0, g_host_reg_cap = 0;"
    source = replace_once(source, anchor, anchor + '\n\n#include "profile.h"')
    gpu_copy = "        op.kind = BS_BATCH_OP_MEMCPY;"
    source = replace_once(source, gpu_copy, gpu_copy + "\n        s1_log(S1_GPU_COPY, 0, a->count_bytes, 0);")
    launch = "    sb->len += paligned;\n    sb->op_count++;"
    source = replace_once(source, launch, launch + "\n    s1_log(S1_LAUNCH, 0, 1, 0);")

    for call, size in (
        ("        memmove(d_cpu, s_cpu, (size_t)a->count_bytes);", "a->count_bytes"),
        ("        memmove((uint8_t *)(uintptr_t)ar->cpu_ptr + off, scpu, (size_t)sz);", "sz"),
        ("        memcpy((void *)(uintptr_t)cpu_ptr, (const void *)(uintptr_t)a->host_ptr, "
         "(size_t)a->size_bytes);", "a->size_bytes"),
        ("            memcpy((void *)(uintptr_t)g_host_regs[i].host_ptr, (const void *)(uintptr_t)dev_cpu, "
         "(size_t)g_host_regs[i].size_bytes);", "g_host_regs[i].size_bytes"),
    ):
        indent = " " * (len(call) - len(call.lstrip()))
        timed = (f"{indent}uint64_t before = s1_now();\n{call}\n"
                 f"{indent}s1_log(S1_CPU_COPY, before, {size}, 0);")
        source = replace_once(source, call, timed)

    source = instrument_rows(
        source, "unix_memcpy_2d",
        "        const uint8_t *s = (const uint8_t *)(uintptr_t)ptr_to_cpu_ptr(a->src, NULL);",
        "    }\n    a->cuda_err = err;",
        "d, s, a->width_bytes, a->height, a->dpitch, a->spitch",
    )
    return instrument_rows(
        source, "unix_memcpy_2d_array",
        "    uint8_t *dcpu = (uint8_t *)(uintptr_t)ar->cpu_ptr + base_off;",
        "    a->cuda_err = BS_CUDA_SUCCESS;\n    pthread_mutex_unlock(&g_lock);",
        "dcpu, scpu, row_sz, rows, ar->pitch, a->spitch",
    )


def build(output):
    if output.name != "cudart64_12.so":
        raise ValueError("Expected a destination named cudart64_12.so")
    # Mirror the relative paths used by the regular Makefile in a private
    # directory. Publish only after a successful compile on the same volume.
    with tempfile.TemporaryDirectory(dir=output.parent) as temp:
        root = Path(temp).resolve()
        work = root / "wine-dlls/cudart64_12"
        work.mkdir(parents=True)
        (root / "include").symlink_to(ROOT / "include")
        for header in BRIDGE.glob("*.h"):
            (work / header.name).symlink_to(header)
        (work / "profile.h").symlink_to(HERE / "profile.h")
        (work / SOURCE.name).write_text(instrument(SOURCE.read_text()))
        target = Path("../../build/wine-dlls/x86_64-unix") / output.name
        subprocess.run(["make", "-f", BRIDGE / "Makefile", target], cwd=work, check=True)
        (work / target).replace(output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="Path to the staged cudart64_12.so")
    build(parser.parse_args().output)
