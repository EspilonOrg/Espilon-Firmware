#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# stage_dist.sh <version> - prepare what a release publishes, from
# dist/build/<version>/<target>/ :
#
#   dist/release/<version>/<chip>-<variant>/
#     espilon-firmware-<num>-<chip>-<variant>-app.bin              -> 0x20000
#     espilon-firmware-<num>-<chip>-<variant>-bootloader.bin       -> 0x1000 (esp32), 0x0 (c3, c6, s3)
#     espilon-firmware-<num>-<chip>-<variant>-partition-table.bin  -> 0x8000
#     espilon-firmware-<num>-<chip>-<variant>-ota-data.bin         -> 0x11000
#     espilon-firmware-<num>-<chip>-<variant>-flash_args.txt
#     espilon-firmware-<num>-<chip>-<variant>-manifest.json
#
# Separate files, NO merged image. That is the point: a merged image written
# at 0x0 covers ~1.6 MB of flash, so it runs over nvs (0x9000), fctry
# (0x14000) and nvs_key (0x1a000) - it ERASES the master key of a board in
# service and leaves it in a boot loop.
#
# Written at their own offsets, these four files touch none of those three
# partitions. No file of a release can erase a provisioning: the problem is
# removed, not flagged.
#
# The full prefix is repeated on every file because a GitHub release presents
# its assets FLAT: no directory survives the download, and two targets fetched
# into the same folder must not give two "bootloader.bin".
#
# Every offset, plus the flash mode, frequency and size, is read from the
# target's flash_args: this script asserts nothing about where the parts go.
# The published flash_args repeats those offsets with the PUBLISHED names, so
# that `esptool write_flash @<prefix>-flash_args.txt` works from the release
# folder. verify_release.sh deliberately keeps its OWN tables and checks this
# file against them - reading the same offsets that placed the parts would
# only prove that esptool agrees with itself.
#
# Every set is assembled in dist/release/<version>/.staging/<chip>-<variant>/,
# checked there by verify_release.sh, and only then moved to its published
# name, replacing what was there. A set that fails the check is never left
# under dist/release/ with a publishable name.
#
# All the targets staged in one run must come from the same tree: the
# build_info.txt that build_release.sh writes next to each build names its
# version, firmware commit, ESPM commit and dirty state, and the four must
# agree across the targets.
set -euo pipefail

V="${1:?usage: stage_dist.sh <version, e.g. v0.2.2>}"
# Same rule as build_release.sh: the version is a path segment under dist/.
VERSION_RE='^v[0-9]+\.[0-9]+\.[0-9]+(-[A-Za-z0-9]+([.-][A-Za-z0-9]+)*)?$'
[[ "$V" =~ $VERSION_RE ]] || { echo "  [ XX ] '$V' is not v<major>.<minor>.<patch>[-<label>]"; exit 1; }
NUM="${V#v}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
FW="$(cd "$SCRIPT_DIR/.." && pwd)"
SRC="$FW/dist/build/$V"
DST="$FW/dist/release/$V"
STAGING="$DST/.staging"

# build target -> published name <chip>-<variant>
declare -A NAME=(
  [esp32]="esp32-noble"
  [esp32c3]="esp32c3-ble"
  [esp32c3-noble]="esp32c3-noble"
  [esp32c6]="esp32c6-ble"
  [esp32c6-noble]="esp32c6-noble"
  [esp32s3]="esp32s3-ble"
  [esp32s3-noble]="esp32s3-noble"
)
declare -A CHIP=(
  [esp32]="esp32"
  [esp32c3]="esp32c3" [esp32c3-noble]="esp32c3"
  [esp32c6]="esp32c6" [esp32c6-noble]="esp32c6"
  [esp32s3]="esp32s3" [esp32s3-noble]="esp32s3"
)

# file name in flash_args -> published suffix
declare -A ROLE=(
  [bootloader.bin]="bootloader"
  [partition-table.bin]="partition-table"
  [ota_data_initial.bin]="ota-data"
  [espilon-firmware.bin]="app"
)

sha() { sha256sum "$1" | cut -d' ' -f1; }

# One tree for the whole release: compare the build_info.txt of every target
# present before staging any of them.
ref_info="" ref_tgt=""
for tgt in "${!NAME[@]}"; do
  [ -d "$SRC/$tgt" ] || continue
  bi="$SRC/$tgt/build_info.txt"
  [ -s "$bi" ] || { echo "  [ XX ] $tgt - no build_info.txt: not built by build_release.sh, rebuild it"; exit 1; }
  info="$(grep -E '^(version|commit|espm_commit|dirty)=' "$bi" | sort)"
  grep -qx "version=$V" <<< "$info" || { echo "  [ XX ] $tgt - build_info.txt does not say version=$V"; exit 1; }
  if [ -z "$ref_tgt" ]; then
    ref_info="$info"; ref_tgt="$tgt"
  elif [ "$info" != "$ref_info" ]; then
    echo "  [ XX ] $tgt and $ref_tgt were not built from the same tree:"
    diff <(printf '%s\n' "$ref_info") <(printf '%s\n' "$info") | sed 's/^/         /' || true
    echo "         Rebuild every target from one tree before staging."
    exit 1
  fi
done
if grep -qx "dirty=1" <<< "$ref_info"; then
  echo "  [warn] built from a tree with uncommitted changes to tracked files"
fi

rm -rf -- "$STAGING"
trap 'rm -rf -- "$STAGING" 2>/dev/null' EXIT

stage=0
for tgt in "${!NAME[@]}"; do
  d="$SRC/$tgt"
  [ -d "$d" ] || { echo "  [skip] $tgt - not built"; continue; }
  fa="$d/flash_args"
  [ -s "$fa" ] || { echo "  [ XX ] $tgt - flash_args missing"; exit 1; }

  base="espilon-firmware-$NUM-${NAME[$tgt]}"
  pub="$DST/${NAME[$tgt]}"
  # A work directory with the set's own name, so that verify_release.sh can
  # check it in place, removed by the trap: a Ctrl-C or a failed check must
  # not leave a half-written set under the published name.
  work="$STAGING/${NAME[$tgt]}"
  mkdir -p "$work"

  entries=""
  seen_app=0; seen_boot=0; seen_table=0
  # The published flash_args names the PUBLISHED files, so that
  # `esptool write_flash @<base>-flash_args.txt` works from the folder the
  # release was downloaded to; the build tree's names (bootloader/bootloader.bin
  # and the like) do not open from there. Option lines are kept as they are;
  # each offset line keeps its offset and gets the published name.
  fa_pub="$work/$base-flash_args.txt"
  : > "$fa_pub"
  # `read` returns non-zero on a last line without a final newline, so the body
  # would not run for it and the file would be lost silently. Hence the
  # `|| [ -n "$line" ]`.
  while IFS= read -r line || [ -n "${line:-}" ]; do
    line="${line%$'\r'}"                     # a CRLF flash_args must not leak a \r
    read -r off rel <<< "$line"
    [ -n "${off:-}" ] || continue
    case "$off" in
      0x*) ;;
      *) printf '%s\n' "$line" >> "$fa_pub"; continue ;;
    esac
    src_name="$(basename "$rel")"
    role="${ROLE[$src_name]:-}"
    [ -n "$role" ] || { echo "  [ XX ] $tgt - flash_args names $src_name, unknown role"; exit 1; }

    # build_release.sh renames the application per target; the others keep their name.
    disk="$d/$src_name"
    [ "$src_name" = "espilon-firmware.bin" ] && disk="$d/espilon-firmware-$tgt.bin"
    [ -f "$disk" ] || { echo "  [ XX ] $tgt - flash_args names $src_name, missing from the build"; exit 1; }

    out="$base-$role.bin"
    cp "$disk" "$work/$out"
    printf '%s %s\n' "$off" "$out" >> "$fa_pub"
    [ "$role" = "app" ]             && seen_app=1
    [ "$role" = "bootloader" ]      && seen_boot=1
    [ "$role" = "partition-table" ] && seen_table=1

    entries="$entries
    {
      \"file\": \"$out\",
      \"role\": \"$role\",
      \"flash_offset\": \"$off\",
      \"sha256\": \"$(sha "$disk")\",
      \"size\": $(stat -c%s "$disk")
    },"
  done < "$fa"

  # A release without one of the three does not boot a board. Say it here, not
  # when someone flashes.
  [ "$seen_app" = 1 ]   || { echo "  [ XX ] $tgt - no application in flash_args"; exit 1; }
  [ "$seen_boot" = 1 ]  || { echo "  [ XX ] $tgt - no bootloader in flash_args"; exit 1; }
  [ "$seen_table" = 1 ] || { echo "  [ XX ] $tgt - no partition table"; exit 1; }

  ABI=$(grep -oP '#define ESPM_API_VERSION\s+\K[0-9]+' \
        "$FW/components/espm/include/espm_module.h")
  cat > "$work/$base-manifest.json" <<JSON
{
  "version": "$NUM",
  "chip": "${CHIP[$tgt]}",
  "variant": "${NAME[$tgt]#${CHIP[$tgt]}-}",
  "espm_abi": $ABI,
  "flash_mode": "$(grep -oE -- '--flash_mode [a-z]+' "$fa" | awk '{print $2}')",
  "flash_freq": "$(grep -oE -- '--flash_freq [0-9a-z]+' "$fa" | awk '{print $2}')",
  "flash_size": "$(grep -oE -- '--flash_size [0-9A-Za-z]+' "$fa" | awk '{print $2}')",
  "erases_provisioning": false,
  "images": [${entries%,}
  ]
}
JSON

  # "erases_provisioning": false above is a claim; verify_release.sh computes
  # it from the offsets and sizes, with every other check, before the set is
  # published.
  "$SCRIPT_DIR/verify_release.sh" "$work" "${CHIP[$tgt]}" || {
    echo "  [ XX ] $tgt - the staged set fails verify_release.sh, not published"; exit 1; }
  rm -rf -- "$pub"
  mv -- "$work" "$pub"
  printf "  [ OK ] %-14s -> release/%s/%s/  (%d files)\n" \
    "$tgt" "$V" "${NAME[$tgt]}" "$(ls -1 "$pub" | wc -l)"
  stage=$((stage + 1))
done

rmdir -- "$STAGING" 2>/dev/null || true
[ "$stage" -gt 0 ] || { echo "  [ XX ] nothing to stage under $SRC"; exit 1; }
