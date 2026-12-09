#!/usr/bin/env bash
# Binary hygiene gate for wrapper-bionic Android Vulkan HAL.
set -euo pipefail

SO="${1:?usage: check-so.sh path/to/libvulkan_wrapper.so}"
test -f "$SO" || { echo "error: not found: $SO" >&2; exit 1; }

READELF="${READELF:-$(command -v llvm-readelf || command -v readelf || true)}"
if [ -z "$READELF" ] || [ ! -x "$READELF" ]; then
    echo "error: llvm-readelf or readelf required" >&2
    exit 1
fi

fail=0

echo "==> Checking ELF metadata: $SO (using $READELF)"
DYN="$("$READELF" -W -d "$SO")"
echo "$DYN" | grep -E 'NEEDED|SONAME|RUNPATH|RPATH' || true

# 1. Must export HMI and vk_icdGetInstanceProcAddr
SYMS="$("$READELF" -W --dyn-syms "$SO")"
for sym in HMI vk_icdGetInstanceProcAddr; do
    if ! echo "$SYMS" | awk -v s="$sym" '$7 != "UND" { n=$NF; sub(/@.*/, "", n); if (n == s) found=1 } END { exit !found }'; then
        echo "FAIL: missing exported symbol: $sym" >&2
        fail=1
    else
        echo "PASS: exported $sym"
    fi
done

# 2. Must NOT have RUNPATH/RPATH
if echo "$DYN" | grep -qE '\((RUNPATH|RPATH)\)'; then
    echo "FAIL: leaked RUNPATH/RPATH" >&2
    fail=1
else
    echo "PASS: no RUNPATH/RPATH"
fi

# 3. Must NOT link forbidden libs (X11/xcb/adrenotools/libandroid/libc++_shared/libdrm/libcutils)
FORBIDDEN='libxcb|libX11|libadrenotools|libandroid\.so|libandroid-shmem|libc\+\+_shared|libdrm\.so|libcutils\.so'
if echo "$DYN" | grep '(NEEDED)' | grep -qE "$FORBIDDEN"; then
    echo "FAIL: forbidden DT_NEEDED detected!" >&2
    echo "$DYN" | grep '(NEEDED)' | grep -E "$FORBIDDEN" >&2
    fail=1
else
    echo "PASS: zero forbidden DT_NEEDED"
fi

# 4. 16 KB LOAD segment alignment (Android 15/16) — POSIX/mawk compatible (no GNU strtonum)
BAD_ALIGN=""
while IFS= read -r line; do
    align="${line%% *}"
    if [ -n "$align" ] && (( align < 16384 )); then
        BAD_ALIGN+="${line#* }"$'\n'
    fi
done < <("$READELF" -W -l "$SO" | awk '$1 == "LOAD" {print $NF, $0}')
if [ -n "$BAD_ALIGN" ]; then
    echo "FAIL: LOAD segment alignment < 16384:" >&2
    printf '%s' "$BAD_ALIGN" >&2
    fail=1
else
    echo "PASS: all LOAD segments >= 16 KB aligned"
fi

# 5. Strictly limit dynamic exports to Android HAL / Vulkan ICD entrypoints
LEAKED_SYMS="$(echo "$SYMS" | awk '$1 ~ /^[0-9]+:$/ && $7 != "UND" && $NF != "" { n=$NF; sub(/@.*/, "", n); if (n != "HMI" && n != "vk_icdGetInstanceProcAddr" && n != "vk_icdNegotiateLoaderICDInterfaceVersion" && n != "_edata" && n != "__bss_start" && n != "_end") print n }')"
if [ -n "$LEAKED_SYMS" ]; then
    echo "FAIL: unexpected exported symbols (risk of symbol collision with Turnip/system):" >&2
    echo "$LEAKED_SYMS" | head -n 20 >&2
    fail=1
else
    echo "PASS: strict symbol isolation (only HAL/ICD symbols exported)"
fi

exit "$fail"
