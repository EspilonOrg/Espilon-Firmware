#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# patch_wifi_blob.sh - weaken the WiFi library's raw-frame gate so the firmware
# can override it.
#
# esp_wifi_80211_tx refuses management frames it will not originate (deauth,
# disassoc) via an internal ieee80211_raw_frame_sanity_check(). That symbol
# sits in the same archive member as esp_wifi_80211_tx itself, so the member is
# always linked and the firmware cannot add its own definition without a
# duplicate-symbol error. Weakening the library's copy (T -> W) lets the
# firmware's strong definition in components/comm/wifi_raw_tx.c win the link,
# with no conflict; the library's own call, made through the symbol, then
# resolves to ours.
#
# Idempotent: a symbol already weak is left alone. Operates on $IDF_PATH, which
# for Espilon builds is the patched copy ~/esp-idf-espilon, never the shared
# ~/esp-idf. Refuses to touch a tree that looks like the shared one.
#
# Usage: IDF_PATH=~/esp-idf-espilon ./scripts/patch_wifi_blob.sh [esp32 esp32c6 ...]
set -euo pipefail

SYMBOL="ieee80211_raw_frame_sanity_check"
IDF_PATH="${IDF_PATH:-$HOME/esp-idf-espilon}"

# The one thing we must not do is weaken a symbol in the shared IDF that other
# projects build against. The dedicated copy is the only supported target.
#
# ESPILON_IDF_EPHEMERAL=1 lifts that check, and ONLY for a tree that is thrown
# away when the process ends - a CI container's /opt/esp/idf. It exists because
# the release workflow must build the same firmware the bench does, and that
# firmware needs this patch: without it the link fails outright with
# "multiple definition of ieee80211_raw_frame_sanity_check". Never set it on a
# workstation; there is no way for this script to tell a container apart from a
# laptop, so the honesty is yours to supply.
#
# The path is resolved first (symlinks, "..") and its LAST component must be
# exactly esp-idf-espilon: ~/esp-idf-espilon/../esp-idf or ~/esp-idf-espilon-old
# are refused.
IDF_REAL="$(realpath -e -- "$IDF_PATH" 2>/dev/null)" || {
    echo "ERROR: IDF_PATH '$IDF_PATH' does not exist."
    exit 1
}
case "${ESPILON_IDF_EPHEMERAL:-0}:$(basename -- "$IDF_REAL")" in
    1:*) echo "NOTE: ESPILON_IDF_EPHEMERAL=1 - patching '$IDF_REAL' as a"
         echo "      throwaway tree. This must be a CI container." ;;
    *:esp-idf-espilon) : ;;
    *) echo "ERROR: refusing to patch '$IDF_PATH' (resolves to '$IDF_REAL')."
       echo "       Point IDF_PATH at the dedicated copy, a directory named"
       echo "       esp-idf-espilon; the shared IDF must stay clean for other"
       echo "       projects."
       echo "       In a disposable CI container, set ESPILON_IDF_EPHEMERAL=1."
       exit 1 ;;
esac
IDF_PATH="$IDF_REAL"

# Default to the chips of the release matrix. s3 included so a release
# built for it is not silently left with a deauth that cannot transmit; c3
# included for the same reason, and because without it the c3 blob keeps its
# strong ieee80211_raw_frame_sanity_check and the link fails outright with
# "multiple definition" against components/comm/wifi_raw_tx.c.
TARGETS=("$@")
[ "${#TARGETS[@]}" -eq 0 ] && TARGETS=(esp32 esp32c6 esp32s3 esp32c3)

# objcopy/nm per architecture. Xtensa for the classic and s3, RISC-V for c6/c3.
tool_for() {
    local chip="$1" kind="$2" pat
    case "$chip" in
        esp32|esp32s2|esp32s3) pat="xtensa-esp32-elf-$kind" ;;
        *)                     pat="riscv32-esp-elf-$kind" ;;
    esac
    # Prefer a tool already on PATH (export.sh sets this up); fall back to the
    # espressif tools tree.
    if command -v "$pat" >/dev/null 2>&1; then command -v "$pat"; return; fi
    find "$HOME/.espressif" -name "$pat" 2>/dev/null | head -1
}

# Binding letter of the DEFINITION of $SYMBOL in the archive: the second field
# of a three-field nm line "<value> <type> <name>". Two-field lines are
# undefined references ("U <name>") from other members and are ignored. Prints
# nothing if no member defines it. Fails, with a message, if nm itself fails.
symbol_state() {
    local nm="$1" blob="$2" listing
    listing="$("$nm" "$blob" 2>&1)" || {
        echo "ERROR: $nm failed on $blob:" >&2
        printf '%s\n' "$listing" | head -5 >&2
        return 1
    }
    printf '%s\n' "$listing" | awk -v s="$SYMBOL" 'NF == 3 && $3 == s && !n { print $2; n = 1 }'
}

patched=0 already=0
for chip in "${TARGETS[@]}"; do
    blob="$IDF_PATH/components/esp_wifi/lib/$chip/libnet80211.a"
    if [ ! -f "$blob" ]; then
        echo "  [skip] $chip: no libnet80211.a at $blob"
        continue
    fi
    nm="$(tool_for "$chip" nm)"
    objcopy="$(tool_for "$chip" objcopy)"
    if [ -z "$nm" ] || [ -z "$objcopy" ]; then
        echo "ERROR: $chip: could not find nm/objcopy for this architecture"
        exit 1
    fi

    state="$(symbol_state "$nm" "$blob")" || exit 1
    case "$state" in
        W|w) echo "  [ ok ] $chip: $SYMBOL already weak"
             echo "         sha256 $(sha256sum "$blob" | cut -d' ' -f1)  $blob"
             already=$((already+1)) ;;
        T|t) before="$(sha256sum "$blob" | cut -d' ' -f1)"
             "$objcopy" --weaken-symbol="$SYMBOL" "$blob"
             new="$(symbol_state "$nm" "$blob")" || exit 1
             if [ "$new" != "W" ] && [ "$new" != "w" ]; then
                 echo "ERROR: $chip: weaken did not take (symbol is '$new')"; exit 1
             fi
             echo "  [ ++ ] $chip: $SYMBOL weakened T -> W"
             echo "         sha256 before $before"
             echo "         sha256 after  $(sha256sum "$blob" | cut -d' ' -f1)  $blob"
             patched=$((patched+1)) ;;
        "")  echo "ERROR: $chip: $SYMBOL not found in the blob - wrong IDF or"
             echo "       a library version that no longer has it"; exit 1 ;;
        *)   echo "ERROR: $chip: $SYMBOL in an unexpected state '$state'"; exit 1 ;;
    esac
done

echo "WiFi blob: $patched weakened, $already already done."
