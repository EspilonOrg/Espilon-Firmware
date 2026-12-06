#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# build_release.sh - Build Espilon firmware release binaries.
#
# Usage:
#   ./scripts/build_release.sh <version> [target ...]
#   ./scripts/build_release.sh v0.2.4                # the release matrix
#   ./scripts/build_release.sh v0.2.4 esp32c6-noble
#
# Targets:
#   default    : esp32 esp32c3 esp32c3-noble esp32c6 esp32c6-noble esp32s3
#                esp32s3-noble - the release matrix, what stage_dist.sh publishes
#   by name    : esp32s3-v0.2, esp32s3-cam, esp32-tcall-sim800l, esp32-sim7070g
#
# Output: dist/build/<version>/<target>/espilon-firmware-<target>.bin, the
# bootloader, partition table, ota data, flash_args, and build_info.txt (the
# version, commits and dirty state stage_dist.sh checks). Logs of a failed
# step: dist/logs/<version>/.
#
# Build output lives under dist/build/. What goes out to GitHub lives under
# dist/release/<version>/<target>/, written by stage_dist.sh: the first path
# segment says which family a directory belongs to.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
CONFIGS_DIR="$PROJECT_DIR/configs"
DIST_DIR="$PROJECT_DIR/dist"

# Release builds compose their defaults into a file with a name ESP-IDF will not
# extend. IDF silently appends "<defaults-file>.<target>" to whatever defaults it
# is given, so writing to the conventional "sdkconfig.defaults" let a stray
# sdkconfig.defaults.esp32c6 override the overlay: a no-BLE build came out with
# the whole Bluetooth stack linked in, same size as the BLE one, and nothing said
# so. This name has no per-target sibling, so the overlay is the last word.
RELEASE_DEFAULTS="$PROJECT_DIR/sdkconfig.release-build"

# Version is the first argument (required): v<major>.<minor>.<patch>, as the
# release workflow's tag, with an optional "-<label>" for local builds. It
# becomes a path segment under dist/, so it may hold no "/" and no "..".
VERSION_RE='^v[0-9]+\.[0-9]+\.[0-9]+(-[A-Za-z0-9]+([.-][A-Za-z0-9]+)*)?$'
if [[ $# -lt 1 || ! "$1" =~ $VERSION_RE ]]; then
    echo "Usage: $0 <version> [target ...]"
    echo "  <version> is v<major>.<minor>.<patch>[-<label>]"
    echo "  e.g. $0 v0.2.4"
    echo "  e.g. $0 v0.2.4 esp32c6-noble"
    exit 1
fi
VERSION="$1"
shift

# Default targets: the release matrix, the seven names stage_dist.sh publishes
# (esp32 ships as esp32-noble). The GPRS boards and esp32s3-v0.2 are outside
# the 1.0 release: still built when named, never by default. t-call was a
# default until 2026-11-01; it no longer compiled, so a bare
# `build_release.sh <version>` failed. Its config stays in configs/boards/.
DEFAULT_TARGETS=(esp32 esp32c3 esp32c3-noble esp32c6 esp32c6-noble esp32s3 esp32s3-noble)

TARGETS=("${@:-${DEFAULT_TARGETS[@]}}")

# Build and set-target logs, kept when a step fails. Under dist/, never /tmp.
LOG_DIR="$DIST_DIR/logs/$VERSION"

# target name -> chip, board overlay, chip overlay. Sets CHIP, BOARD_CONFIG and
# CHIP_CONFIG; returns 1, with the reason in RESOLVE_ERR, if a file is missing.
resolve_target() {
    local target="$1"
    CHIP="$target"; BOARD_CONFIG=""; RESOLVE_ERR=""
    case "$target" in
        esp32-tcall-sim800l)       CHIP="esp32";   BOARD_CONFIG="$CONFIGS_DIR/boards/t-call" ;;
        esp32-sim7070g)            CHIP="esp32";   BOARD_CONFIG="$CONFIGS_DIR/boards/t-sim7070g" ;;
        esp32s3-v0.2|esp32s3-cam)  CHIP="esp32s3" ;;
        esp32c3-noble)             CHIP="esp32c3" ;;
        esp32c6-noble)             CHIP="esp32c6" ;;
        esp32s3-noble)             CHIP="esp32s3" ;;
    esac
    # Config overlay: TARGET name first, fall back to CHIP
    if [ -f "$CONFIGS_DIR/$target" ]; then
        CHIP_CONFIG="$CONFIGS_DIR/$target"
    else
        CHIP_CONFIG="$CONFIGS_DIR/$CHIP"
    fi
    if [ ! -f "$CHIP_CONFIG" ]; then
        RESOLVE_ERR="no config at configs/$target or configs/$CHIP"; return 1
    fi
    if [ -n "$BOARD_CONFIG" ] && [ ! -f "$BOARD_CONFIG" ]; then
        RESOLVE_ERR="board config not found: $BOARD_CONFIG"; return 1
    fi
}

# Every target named, or every target of the default matrix, must resolve
# before anything is built: a missing config stops the run instead of
# shrinking the set.
RESOLVE_FAIL=0
for TARGET in "${TARGETS[@]}"; do
    if ! resolve_target "$TARGET"; then
        echo "ERROR: target $TARGET - $RESOLVE_ERR"
        RESOLVE_FAIL=1
    fi
done
[ "$RESOLVE_FAIL" -eq 0 ] || exit 1

# ── ABI header guard ────────────────────────────────────────────────────────
#
# c3po/espm/include compiles the modules that components/espm executes. It is a
# vendored copy, not a submodule, so nothing keeps the two in step: a module
# builds cleanly against one table and calls into another at runtime, with no
# error message worth the name.
#
# Refusing to build is the only thing that catches it, because a mismatch has no
# symptom until a module misbehaves on hardware.
#
# The guard FAILS CLOSED: a missing vendored directory, or a header present on
# one side only, is a mismatch, never "in step". Every header of the canonical
# directory is compared, not just the three a module includes directly.
# ESPM_VENDORED_DIR overrides the default location. The default is a C3PO
# checkout next to this one (../c3po), the layout of the two public repositories.
#
# A release runner holds this repository and nothing else: no c3po sits next
# to it, so the default refuses there, as it must. The release CI asks, by
# name, for the other half of the guard instead:
#
#   ESPILON_ABI_GUARD=publish-reference
#
# skips the comparison, says so in the log, and writes the canonical headers
# as a deterministic archive, dist/build/<version>/espm-<ESPM_VERSION>-include.tar.gz,
# that the release publishes. The comparison then belongs to C3PO's CI: its
# vendored copy against the archive of the ESPM version it declares, by
# design. Unset means compare. Any other value is refused, so a typo falls
# back to neither behaviour. ESPM_VENDORED_DIR is refused alongside it: asking
# for a comparison and for no comparison at once is a mistake, not a choice.
ABI_GUARD="${ESPILON_ABI_GUARD:-compare}"
case "$ABI_GUARD" in
    compare|publish-reference) ;;
    *)
        echo "ERROR: ESPILON_ABI_GUARD='$ABI_GUARD' is not a mode."
        echo "  Leave it unset to compare with the module compiler's copy, or set"
        echo "  it to publish-reference in the release CI."
        exit 1
        ;;
esac
CANON="$PROJECT_DIR/components/espm/include"
if [ ! -d "$CANON" ]; then
    echo "ERROR: canonical ESPM headers not found: $CANON"
    echo "  Is the components/espm submodule populated?"
    exit 1
fi
shopt -s nullglob
CANON_HEADERS=("$CANON"/*.h)
shopt -u nullglob
if [ "${#CANON_HEADERS[@]}" -eq 0 ]; then
    echo "ERROR: no header found in $CANON"
    exit 1
fi

if [ "$ABI_GUARD" = "publish-reference" ]; then
    if [ -n "${ESPM_VENDORED_DIR:-}" ]; then
        echo "ERROR: ESPILON_ABI_GUARD=publish-reference and ESPM_VENDORED_DIR are both set."
        echo "  One asks for no comparison, the other for one: choose."
        exit 1
    fi
    ESPM_VER=$(grep -oP '#define ESPM_VERSION\s+"\K[0-9]+\.[0-9]+\.[0-9]+(?=")' \
               "$CANON/espm_module.h" || true)
    if [ -z "$ESPM_VER" ]; then
        echo "ERROR: no ESPM_VERSION \"x.y.z\" in $CANON/espm_module.h"
        exit 1
    fi
    REF="$DIST_DIR/build/$VERSION/espm-$ESPM_VER-include.tar.gz"
    mkdir -p "$(dirname "$REF")"
    # Same bytes for the same headers on any runner: sorted names, no owner,
    # no timestamp, gzip without name or time. The release job checks that
    # every one of its builds produced this identical archive.
    REF_NAMES=()
    for canon_h in "${CANON_HEADERS[@]}"; do REF_NAMES+=("$(basename "$canon_h")"); done
    tar --sort=name --mtime='@0' --owner=0 --group=0 --numeric-owner --mode=0644 \
        --transform='s,^,include/,' -C "$CANON" -cf - "${REF_NAMES[@]}" \
        | gzip -n -9 > "$REF"
    echo "::warning title=ABI guard::not compared with the module compiler's headers, on request (ESPILON_ABI_GUARD=publish-reference)"
    echo "  ABI guard: comparison SKIPPED on request. Reference written instead:"
    echo "    $(basename "$REF")  sha256 $(sha256sum "$REF" | cut -d' ' -f1)"
    echo "    ${#REF_NAMES[@]} headers of components/espm/include, ESPM $ESPM_VER"
    echo "  C3PO's CI must compare its vendored espm/include with this archive."
else  # compare, the default: unchanged, fails closed
VENDORED="${ESPM_VENDORED_DIR:-$PROJECT_DIR/../c3po/espm/include}"
if [ ! -d "$VENDORED" ]; then
    echo "ERROR: vendored ESPM headers not found: $VENDORED"
    echo "  The ABI guard cannot run, and a build without it proves nothing."
    echo "  Point ESPM_VENDORED_DIR at the c3po espm/include directory."
    exit 1
fi
ABI_GUARD_FAIL=0
for canon_h in "${CANON_HEADERS[@]}"; do
    h="$(basename "$canon_h")"
    if [ ! -f "$VENDORED/$h" ]; then
        echo "ERROR: $h exists in the firmware but is MISSING from the module compiler."
        echo "  firmware: $CANON/$h"
        echo "  modules:  $VENDORED/$h (absent)"
        ABI_GUARD_FAIL=1
    elif ! cmp -s "$CANON/$h" "$VENDORED/$h"; then
        echo "ERROR: $h differs between the firmware and the module compiler."
        echo "  firmware: $CANON/$h"
        echo "  modules:  $VENDORED/$h"
        # diff returns 1 on a difference: under pipefail that would end the
        # script here, before the other headers are reported.
        { diff -u "$CANON/$h" "$VENDORED/$h" || true; } | head -20
        ABI_GUARD_FAIL=1
    fi
done
for vendored_h in "$VENDORED"/*.h; do
    [ -e "$vendored_h" ] || continue
    h="$(basename "$vendored_h")"
    if [ ! -f "$CANON/$h" ]; then
        echo "ERROR: $h exists in the module compiler but is MISSING from the firmware."
        echo "  modules:  $VENDORED/$h"
        echo "  firmware: $CANON/$h (absent)"
        ABI_GUARD_FAIL=1
    fi
done
if [ "$ABI_GUARD_FAIL" -ne 0 ]; then
    echo "  Sync them before building."
    exit 1
fi
fi

# Source ESP-IDF. The default is the dedicated copy: patch_wifi_blob.sh below
# refuses any other tree, so a default of ~/esp-idf could only fail.
IDF_PATH="${IDF_PATH:-$HOME/esp-idf-espilon}"
if [ ! -f "$IDF_PATH/export.sh" ]; then
    echo "ERROR: ESP-IDF not found at $IDF_PATH (set IDF_PATH env var)"
    exit 1
fi
mkdir -p "$LOG_DIR"
EXPORT_LOG="$LOG_DIR/export.log"
# shellcheck disable=SC1091
if ! source "$IDF_PATH/export.sh" > "$EXPORT_LOG" 2>&1; then
    echo "ERROR: $IDF_PATH/export.sh failed. See full log: $EXPORT_LOG"
    exit 1
fi
rm -f "$EXPORT_LOG"

# Weaken the WiFi library's raw-frame gate so the firmware's own
# ieee80211_raw_frame_sanity_check (components/comm/wifi_raw_tx.c) wins the
# link and a red-team module can actually transmit a deauth. Idempotent, and
# it refuses to touch anything but the dedicated IDF copy. Runs before the
# build so a fresh checkout of ~/esp-idf-espilon is patched automatically
# rather than failing the link with a duplicate symbol.
# NOT redirected to /dev/null. patch_wifi_blob.sh writes its errors on stdout,
# and swallowing them replaced the actionable cause - "refusing to patch
# <path>: point IDF_PATH at the dedicated copy", or "could not find nm" - with
# a generic line naming the symptom instead. The most likely failure here is a
# correctly-set IDF_PATH whose directory is simply not named esp-idf-espilon,
# and the operator could not see that from the message.
"$SCRIPT_DIR/patch_wifi_blob.sh" || {
    echo "ERROR: could not weaken the WiFi blob (scripts/patch_wifi_blob.sh)."
    echo "       The build would fail on a duplicate ieee80211_raw_frame_sanity_check."
    exit 1
}

# Apply the RISC-V panic-isolation patch for the same reason: CMakeLists.txt
# refuses to configure a C3/C6/H2 target without it, because a module crash
# would otherwise reboot the whole device instead of being isolated. Applying
# it here means one build path prepares the IDF, whether that IDF is the
# dedicated copy on the bench or a throwaway container in CI - the alternative
# is a release built from a tree the bench never used.
#
# The grep is what makes this idempotent, not --forward: a second application
# prints "Reversed (or previously applied) patch detected", leaves a .rej file
# and exits 1, which under `set -e` would abort the build. Measured, not
# assumed. --forward is kept so that a partially-applied tree fails loudly
# rather than being reversed.
PANIC_PATCH="$PROJECT_DIR/patches/riscv-vectors-espm-panic.patch"
if [ -f "$PANIC_PATCH" ] && [ -f "$IDF_PATH/components/riscv/vectors.S" ]; then
    if ! grep -q "panic_from_exception, espm_riscv_exception_entry" \
           "$IDF_PATH/components/riscv/vectors.S"; then
        ( cd "$IDF_PATH" && patch -p1 --forward --silent < "$PANIC_PATCH" ) || {
            echo "ERROR: could not apply $PANIC_PATCH to $IDF_PATH."
            echo "       CMakeLists.txt will refuse to configure any RISC-V target."
            exit 1
        }
        echo "  [ ok ] RISC-V panic-isolation patch applied to $IDF_PATH"
    fi
fi

echo ""
echo "╔══════════════════════════════════════╗"
echo "  Espilon Firmware - Release Builder"
echo "  Version : $VERSION"
echo "  Targets : ${TARGETS[*]}"
echo "╚══════════════════════════════════════╝"
echo ""

for TARGET in "${TARGETS[@]}"; do

    # Checked for every target before the loop; a file removed since then
    # still stops the run.
    resolve_target "$TARGET" || { echo "  [ XX ] $TARGET - $RESOLVE_ERR"; exit 1; }

    echo "  ── Building $TARGET ──────────────────────"

    # Merge configs: base + chip + optional board overlay
    if [ -n "$BOARD_CONFIG" ]; then
        cat "$CONFIGS_DIR/base" "$CHIP_CONFIG" "$BOARD_CONFIG" > "$RELEASE_DEFAULTS"
    else
        cat "$CONFIGS_DIR/base" "$CHIP_CONFIG" > "$RELEASE_DEFAULTS"
    fi

    # Clean previous build
    rm -f "$PROJECT_DIR/sdkconfig"
    rm -rf "$PROJECT_DIR/build"

    # Set target, delete sdkconfig so idf.py regenerates it fully from
    # sdkconfig.release-build (prevents IDF defaults shadowing our overlays).
    # A failing set-target stops the script and names its log.
    SET_LOG="$LOG_DIR/$TARGET-set-target.log"
    if ! idf.py -C "$PROJECT_DIR" -D SDKCONFIG_DEFAULTS="$RELEASE_DEFAULTS" \
           set-target "$CHIP" > "$SET_LOG" 2>&1; then
        echo "  [ XX ] $TARGET set-target $CHIP FAILED"
        echo "         See full log: $SET_LOG"
        exit 1
    fi
    rm -f "$SET_LOG"
    rm -f "$PROJECT_DIR/sdkconfig"

    # BUILD_EXIT is the exit code of idf.py itself, read from PIPESTATUS
    # before anything else runs. grep finding nothing to show is not a failure, hence set +e around it.
    BUILD_LOG="$LOG_DIR/$TARGET-build.log"
    set +e
    idf.py -C "$PROJECT_DIR" -D SDKCONFIG_DEFAULTS="$RELEASE_DEFAULTS" \
           build 2>&1 | tee "$BUILD_LOG" | grep -E "^\[|error:|warning:|Project build"
    BUILD_STATUS=("${PIPESTATUS[@]}")
    set -e
    BUILD_EXIT=${BUILD_STATUS[0]}
    if [ "$BUILD_EXIT" -ne 0 ]; then
        echo "  [ XX ] $TARGET build FAILED (exit $BUILD_EXIT)"
        echo "         See full log: $BUILD_LOG"
        exit 1
    fi
    rm -f "$BUILD_LOG"

    # Copy artifacts to dist/<version>/<target>/
    # Emptied, not just created. Copying into a directory that already holds a
    # previous run leaves whatever this build did not produce, and stage_dist
    # then picks the parts up by name without knowing one of them is older.
    OUT="$DIST_DIR/build/$VERSION/$TARGET"
    rm -rf "$OUT"
    mkdir -p "$OUT"
    cp "$PROJECT_DIR/build/espilon-firmware.bin"                "$OUT/espilon-firmware-${TARGET}.bin"
    cp "$PROJECT_DIR/build/bootloader/bootloader.bin"           "$OUT/bootloader.bin"
    cp "$PROJECT_DIR/build/partition_table/partition-table.bin" "$OUT/partition-table.bin"
    cp "$PROJECT_DIR/build/ota_data_initial.bin"                "$OUT/ota_data_initial.bin"
    cp "$PROJECT_DIR/build/flash_args"                          "$OUT/flash_args" 2>/dev/null || true
    # What this build was made from. stage_dist.sh refuses to put targets from
    # different trees into one release.
    {
        echo "version=$VERSION"
        echo "commit=$(git -C "$PROJECT_DIR" rev-parse HEAD 2>/dev/null || echo unknown)"
        echo "espm_commit=$(git -C "$CANON/.." rev-parse HEAD 2>/dev/null || echo unknown)"
        if [ -n "$(git -C "$PROJECT_DIR" status --porcelain --untracked-files=no 2>/dev/null)" ]; then
            echo "dirty=1"
        else
            echo "dirty=0"
        fi
    } > "$OUT/build_info.txt"

    SIZE=$(wc -c < "$OUT/espilon-firmware-${TARGET}.bin")
    echo "  [ OK ] $TARGET → dist/build/$VERSION/$TARGET/espilon-firmware-${TARGET}.bin  ($(( SIZE / 1024 )) KB)"
    echo ""
done

echo "  Build complete. Artifacts in: $DIST_DIR/build/$VERSION/"
echo ""
echo "  Prepare what a release publishes, then check the whole set:"
echo "    ./scripts/stage_dist.sh $VERSION"
echo "    ./scripts/verify_release.sh dist/release/$VERSION/<chip>-<variant>/"
echo ""
echo "  Then flash a device - point copland at the DIRECTORY, it reads the"
echo "  manifest and verifies every checksum before esptool writes anything:"
echo "    copland -p /dev/ttyACM0 --chip <chip> \\"
echo "        --bin dist/release/$VERSION/<chip>-<variant>/ \\"
echo "        --device-id mydevice --wifi SSID PASS --srv 1.2.3.4 --keystore keys.json"
