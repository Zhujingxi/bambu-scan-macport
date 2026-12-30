#!/usr/bin/env bash
# Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
# See packaging/S1_HELPER_NOTICE.txt.
set -euo pipefail

if [[ $# -gt 1 || ( $# -eq 1 && $1 != --timing && $1 != --ipc-only ) ]]; then
    echo "Usage: $0 [--timing | --ipc-only]" >&2
    exit 2
fi

here="$(cd "$(dirname "$0")" && pwd)"
cuda="$here/../../wine-dlls/cudart64_12"
work="$(mktemp -d "${TMPDIR:-/tmp}/cudart-offline.XXXXXXXX")"
trap 'rm -rf "$work"' EXIT
flags=(-std=gnu11 -O2 -Wall -Wextra -pthread -I"$here/../../include" -I"$cuda")

# Short relative socket names also work under long macOS temporary paths.
(
    cd "$work"
    "${CC:-cc}" "${flags[@]}" -Werror "$here/ipc.c" -o ipc
    ./ipc
    if [[ ${1:-} == --ipc-only ]]; then
        exit 0
    fi
    if [[ $(uname -s) != Darwin ]]; then
        echo "The CUDA Unix library requires macOS. Use --ipc-only for portable tests." >&2
        exit 2
    fi

    # Match the Wine Unix library's architecture, including on Apple silicon.
    flags+=(-arch x86_64)
    if [[ $(uname -m) != x86_64 ]]; then
        clang "${flags[@]}" -Werror "$here/ipc.c" -o ipc-x86_64
        ./ipc-x86_64
    fi
    clang "${flags[@]}" -dynamiclib "$cuda/cudart64_12_unix.c" \
        -Wl,-install_name,@rpath/cudart64_12.so -o cudart64_12.so
    clang "${flags[@]}" -Werror "$here/regression.c" -o regression
    ./regression "$@"
    clang "${flags[@]}" -Werror "$here/fast_paths.c" -o fast_paths
    ./fast_paths
)
