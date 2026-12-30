#!/usr/bin/env bash
# Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
# See packaging/S1_HELPER_NOTICE.txt.
set -euo pipefail

if [[ $# -gt 1 || ( $# -eq 1 && $1 != --bench && $1 != --sanitize ) ]]; then
    echo "Usage: $0 [--bench | --sanitize]" >&2
    exit 2
fi

here="$(cd "$(dirname "$0")" && pwd)"
cuda="$here/../../wine-dlls/cudart64_12"
work="$(mktemp -d "${TMPDIR:-/tmp}/cudart-copy.XXXXXXXX")"
trap 'rm -rf "$work"' EXIT
cc="${CC:-cc}"
flags=(-std=gnu11 -O2 -Wall -Wextra -pthread -I"$here/../../include" -I"$cuda")

if [[ $(uname -s) == Linux ]]; then
    # Only the slab allocator needs Mach. Fail if a test ever tries to use it.
    mkdir -p "$work/shims/mach"
    touch "$work/shims/mach/mach_vm.h"
    cat > "$work/shims/mach/mach.h" <<'EOF'
typedef int kern_return_t;
typedef uint64_t mach_vm_address_t, mach_vm_size_t;
#define KERN_SUCCESS 0
#define mach_vm_allocate(...) (abort(), -1)
#define mach_vm_deallocate(...) abort()
EOF
    flags+=(-I"$work/shims")
elif [[ $(uname -s) == Darwin && ${1:-} == --bench ]]; then
    # Measure the architecture used by Wine, including Rosetta on Apple silicon.
    flags+=(-arch x86_64)
fi

if [[ ${1:-} == --sanitize ]]; then
    flags+=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
fi
"$cc" "${flags[@]}" "$here/copy_test.c" -o "$work/check"
"$work/check"

if [[ ${1:-} == --bench ]]; then
    # Force the bridge's own fallback for all nonempty rows in one object.
    source_file="$cuda/cudart64_12_unix.c"
    baseline="$work/cudart64_12_unix.c"
    sed 's/if (width > 512) return 0;/if (width > 0) return 0;/' "$source_file" > "$baseline"
    if cmp -s "$source_file" "$baseline"; then
        echo "Could not disable row coalescing in the benchmark baseline" >&2
        exit 1
    fi
    "$cc" -I"$work" "${flags[@]}" -DBASELINE -D__wine_unix_call_funcs=baseline_funcs \
        -c "$here/benchmark.c" -o "$work/baseline.o"
    "$cc" "${flags[@]}" "$here/benchmark.c" "$work/baseline.o" -o "$work/benchmark"
    "$work/benchmark"
fi
