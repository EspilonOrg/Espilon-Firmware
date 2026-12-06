#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# verify_release.sh <dir> [chip] - verify a publishable set of files.
#
# The unit checked is the DIRECTORY, not the file. The property that matters is
# not "this file is valid" but "these files together boot a board": an
# application, a bootloader, a partition table, and offsets that agree. A
# per-file check cannot see that coherence: every file can be valid on its own
# while one offset is wrong and the set does not boot.
#
# What is checked:
#   * the manifest exists, and every file it names carries the published name
#     of its role, is present, has the right size and the right digest;
#   * nothing in the directory escapes the manifest - no .bin, no .img, no
#     hidden file: only the manifest and the flash_args are added to it;
#   * the four roles are there, once each, and no other: app, bootloader,
#     partition-table, ota-data;
#   * the flash_args, read line by line: its only options are --flash_mode,
#     --flash_freq and --flash_size, equal to the manifest's; every write
#     names a file of the manifest, at its offset, once;
#   * the published partition table: the magic of each entry, its MD5, and the
#     layout of partitions.csv, held HERE;
#   * no write, rounded to the 4 KB sectors that write_flash erases, touches
#     nvs (0x9000), fctry (0x14000) or nvs_key (0x1A000). This is the property
#     "a release file does not erase a provisioning", computed here instead of
#     taken on the manifest's word;
#   * each part in its slot: the bootloader ends before the table, the
#     ota-data is on otadata and is made of 0xFF only, the application is on
#     ota_0 and is not larger;
#   * the offset declared for the bootloader is the one THIS chip's ROM reads -
#     from a table held by espimg.py, never from the flash_args that placed
#     the parts;
#   * the application and the bootloader: magic 0xE9, esp_chip_id_t matching
#     the name, final checksum byte and SHA-256 - what the second-stage
#     bootloader checks, hence what it silently refuses in a boot loop;
#   * the application carries an esp_app_desc_t, the bootloader does not: a
#     bootloader pasted in place of the application is caught;
#   * the bootloader opens with an esp_bootloader_desc_t;
#   * each image ends where its own header says, with no byte after it;
#   * the version of the descriptor against the one in the name;
#   * the variant is -ble or -noble, nothing else, and agrees with the
#     markers of the BLE controller.
#   * the application has no v1 handshake fallback compiled in: the string
#     "v1 fallback", logged by that path in components/comm/transport.c and
#     present only when CONFIG_ESPILON_PROTO_ALLOW_V1=y, is refused. A plain
#     idf.py build of a tree with a stale sdkconfig can carry it. The check is
#     only as good as the marker: rewording that log line, or a log level that
#     strips warnings, makes it blind.
#
# The manifest is not signed and the flash_args has no digest in it: this
# script protects against accidents, not against substitution. The release's
# SHA256SUMS covers both.
set -euo pipefail

DIR="${1:?usage: verify_release.sh <dir> [chip]}"
CHIP="${2:-}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
[ -d "$DIR" ] || { echo "  [ XX ] $DIR is not a directory"; exit 1; }

# -I: neither the current directory nor PYTHONPATH reaches sys.path, so a
# json.py or espimg.py in the folder the operator runs this from (a downloaded
# release folder, untrusted) is never imported. -B: no __pycache__ written.
# espimg is loaded by its path in this script's directory.
python3 -I -B - "$SCRIPT_DIR" "$DIR" "$CHIP" <<'PY'
import glob, hashlib, importlib.util, json, os, re, sys

_spec = importlib.util.spec_from_file_location(
    "espimg", os.path.join(sys.argv[1], "espimg.py"))
E = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(E)

d, want_chip = sys.argv[2], sys.argv[3]
dir_name = os.path.basename(os.path.normpath(d))
problems = []

# The layout of partitions.csv, held HERE and never read from the published
# table: the published table is what gets checked against it. Changing
# partitions.csv without changing these lines fails every release, on
# purpose: the three protected partitions depend on it.
#   label: (type, subtype, offset, size)
LAYOUT = {
    "nvs":      (0x01, 0x02, 0x9000,   0x8000),
    "otadata":  (0x01, 0x00, 0x11000,  0x2000),
    "phy_init": (0x01, 0x01, 0x13000,  0x1000),
    "fctry":    (0x01, 0x02, 0x14000,  0x6000),
    "nvs_key":  (0x01, 0x04, 0x1A000,  0x1000),
    "ota_0":    (0x00, 0x10, 0x20000,  0x1E0000),
    "ota_1":    (0x00, 0x11, 0x200000, 0x1E0000),
}
# What a release must never write: the encrypted config, the master key, the
# NVS key. Touching them erases the provisioning of a board in service.
PROTECTED = ("nvs", "fctry", "nvs_key")
SECTOR = 0x1000         # write_flash erases in 4 KB sectors
PTABLE_MAX = 0xC00      # ESP-IDF: the table and its MD5 fit in 0xC00 bytes
ROLES = ("app", "bootloader", "partition-table", "ota-data")
VARIANTS = ("ble", "noble")
OPTIONS = {"--flash_mode": "flash_mode", "--flash_freq": "flash_freq",
           "--flash_size": "flash_size"}
HEX = re.compile(r"0x[0-9a-fA-F]+")


def fail(*lines):
    print("  [ XX ] %s" % dir_name)
    for line in lines:
        print("         %s" % line)
    sys.exit(1)


# -- the manifest ----------------------------------------------------------
mans = glob.glob(os.path.join(d, "*-manifest.json"))
if len(mans) != 1:
    fail("%d manifest(s) in this directory, exactly one expected." % len(mans),
         "Without it nothing says where these files go, and checking them",
         "one by one would not prove that they belong together.")
man = json.load(open(mans[0]))
chip, variant, version = man["chip"], man["variant"], man["version"]

if want_chip and want_chip != chip:
    fail("the caller says %r, the manifest says %r." % (want_chip, chip),
         "One of them is wrong, and neither deserves to be guessed.")
if chip not in E.BOOTLOADER_OFFSET:
    fail("unknown chip %r - cannot tell where its ROM reads." % chip)
# Only these two variants have a BLE check below: any other name would skip it.
if variant not in VARIANTS:
    fail("unknown variant %r - expected one of %s." % (variant, ", ".join(VARIANTS)))
# The directory is named <chip>-<variant>: if it contradicts the manifest,
# the disagreement itself is the fault.
if dir_name != "%s-%s" % (chip, variant):
    fail("the directory is named %r, the manifest says %r." % (dir_name, "%s-%s" % (chip, variant)))
prefix = "espilon-firmware-%s-%s-%s" % (version, chip, variant)
if os.path.basename(mans[0]) != prefix + "-manifest.json":
    fail("the manifest is named %r, %s-manifest.json expected."
         % (os.path.basename(mans[0]), prefix))
if man.get("erases_provisioning") is not False:
    problems.append("the manifest does not say \"erases_provisioning\": false.")

# -- the announced files, and only them ------------------------------------
by_role, announced = {}, set()
for img in man["images"]:
    name, role = str(img.get("file", "")), str(img.get("role", ""))
    if role not in ROLES:
        problems.append("unknown role %r (%s): a release writes only %s."
                        % (role, name, ", ".join(ROLES)))
        continue
    # The name is imposed, not merely read: "../x/app.bin", or the file of
    # another target, would otherwise be checked outside the directory and
    # then published.
    if name != "%s-%s.bin" % (prefix, role):
        problems.append("%r is not the published name of role %s: %s-%s.bin expected."
                        % (name, role, prefix, role))
        continue
    if not HEX.fullmatch(str(img.get("flash_offset", ""))):
        problems.append("%s: unreadable offset %r." % (name, img.get("flash_offset")))
        continue
    p = os.path.join(d, name)
    announced.add(name)
    if not os.path.isfile(p):
        problems.append("%s is announced by the manifest and missing from the directory." % name)
        continue
    fsize = os.path.getsize(p)
    if fsize != img["size"]:
        problems.append("%s is %d bytes, the manifest says %d."
                        % (name, fsize, img["size"]))
    with open(p, "rb") as f:
        seen = hashlib.sha256(f.read()).hexdigest()
    if seen != img["sha256"]:
        problems.append("%s: sha256 %s..., the manifest says %s..."
                        % (name, seen[:16], img["sha256"][:16]))
    by_role.setdefault(role, []).append((p, img))

# The whole directory, not only the .bin files: a merged image renamed to
# .img would otherwise leave in the release without having been seen.
fa_name = prefix + "-flash_args.txt"
allowed = announced | {os.path.basename(mans[0]), fa_name}
for extra in sorted(set(os.listdir(d)) - allowed):
    problems.append("%s is in the directory and outside the manifest - it would leave"
                    " in the release without having been checked." % extra)

for role in ROLES:
    n = len(by_role.get(role, []))
    if n != 1:
        problems.append("role %r present %d times, exactly once expected." % (role, n))
if problems:
    fail(*problems)

# -- flash_args: read, and cross-checked with the manifest -----------------
# It is published as the authority for `esptool write_flash @file`: anything
# it said beyond the manifest would be written to the board without having
# been checked here.
fa_p = os.path.join(d, fa_name)
if not os.path.isfile(fa_p):
    fail("%s missing: nothing tells esptool where to write these files." % fa_name)
options, writes = [], []
with open(fa_p, "rb") as f:
    fa_lines = f.read().decode("ascii", "replace").splitlines()
for n, line in enumerate(fa_lines, 1):
    words = line.split()
    if not words:
        continue
    if HEX.fullmatch(words[0]):
        if len(words) != 2:
            problems.append("flash_args line %d: %r, '<offset> <file>' expected." % (n, line))
        else:
            writes.append((n, int(words[0], 16), words[1]))
    else:
        options += words
seen_opts = {}
for i in range(0, len(options), 2):
    opt = options[i]
    val = options[i + 1] if i + 1 < len(options) else None
    if opt not in OPTIONS or val is None or opt in seen_opts:
        problems.append("flash_args carries %r: only --flash_mode, --flash_freq and"
                        " --flash_size, once each, are allowed - an erase option"
                        " would get through there." % opt)
        break
    seen_opts[opt] = val
for opt, key in OPTIONS.items():
    if seen_opts.get(opt) != man.get(key):
        problems.append("flash_args says %s %s, the manifest says %s."
                        % (opt, seen_opts.get(opt), man.get(key)))
by_name = {img["file"]: img for lst in by_role.values() for _, img in lst}
for n, off, name in writes:
    img = by_name.get(name)
    if img is None:
        problems.append("flash_args line %d writes %r at %#x: not a file of the manifest"
                        " (a path of the build tree does not open from the"
                        " release)." % (n, name, off))
    elif off != int(img["flash_offset"], 16):
        problems.append("flash_args writes %s at %#x, the manifest says %s."
                        % (name, off, img["flash_offset"]))
written = [name for _, _, name in writes]
for name in sorted(by_name):
    if written.count(name) != 1:
        problems.append("flash_args writes %s %d times, exactly once expected."
                        % (name, written.count(name)))

# -- the published partition table, against the layout held here ----------
tbl_p, tbl_m = by_role["partition-table"][0]
with open(tbl_p, "rb") as f:
    raw = f.read()
if len(raw) > PTABLE_MAX:
    problems.append("the table is %d bytes, its slot holds %d." % (len(raw), PTABLE_MAX))
table, i, md5 = {}, 0, None
while i + 32 <= len(raw):
    e = raw[i:i + 32]
    if e[:2] == b"\xff\xff":
        break
    if e[:2] == b"\xeb\xeb":
        md5 = e[16:32] == hashlib.md5(raw[:i]).digest()
        i += 32
        break
    if e[:2] != E.PTABLE_MAGIC:
        problems.append("table entry %d: magic %s, not %s - corrupt table."
                        % (i // 32, e[:2].hex(), E.PTABLE_MAGIC.hex()))
        break
    label = e[12:28].split(b"\0")[0].decode("ascii", "replace")
    if label in table:
        problems.append("the table names %r twice." % label)
    table[label] = (e[2], e[3], int.from_bytes(e[4:8], "little"),
                    int.from_bytes(e[8:12], "little"))
    i += 32
if md5 is None:
    problems.append("the table has no MD5 entry (0xEBEB): a corruption would go unseen.")
elif md5 is False:
    problems.append("the table fails its own MD5: it is corrupt.")
elif raw[i:].strip(b"\xff"):
    problems.append("the table carries bytes after its MD5 entry.")


def describe(t):
    return "absent" if t is None else "type %#x/%#x at %#x, %#x bytes" % t


for label in sorted(set(LAYOUT) | set(table)):
    if LAYOUT.get(label) != table.get(label):
        problems.append("published table, %s: %s; partitions.csv (held here): %s."
                        % (label, describe(table.get(label)), describe(LAYOUT.get(label))))

# -- what each write erases ------------------------------------------------
def span(img):
    off = int(img["flash_offset"], 16)
    return off - off % SECTOR, -(-(off + img["size"]) // SECTOR) * SECTOR


spans = []
for role in ROLES:
    _, img = by_role[role][0]
    a, b = span(img)
    spans.append((a, b, img["file"]))
    for part in PROTECTED:
        _, _, poff, psize = LAYOUT[part]
        if a < poff + psize and poff < b:
            problems.append("%s erases %#x-%#x, which covers %s (%#x-%#x): flashing"
                            " this release would erase the board's provisioning."
                            % (img["file"], a, b, part, poff, poff + psize))
spans.sort()
for (a1, b1, f1), (a2, b2, f2) in zip(spans, spans[1:]):
    if a2 < b1:
        problems.append("%s (%#x-%#x) and %s (%#x-%#x) overlap."
                        % (f1, a1, b1, f2, a2, b2))

# -- each part in its slot -------------------------------------------------
boot_p, boot_m = by_role["bootloader"][0]
expected = E.BOOTLOADER_OFFSET[chip]
if int(boot_m["flash_offset"], 16) != expected:
    problems.append("the bootloader is announced at %s, but the ROM of an %s reads at %#x."
                    % (boot_m["flash_offset"], chip, expected))
if span(boot_m)[1] > E.PTABLE_OFFSET:
    problems.append("the bootloader ends at %#x, over the partition table (%#x)."
                    % (span(boot_m)[1], E.PTABLE_OFFSET))
if int(tbl_m["flash_offset"], 16) != E.PTABLE_OFFSET:
    problems.append("the partition table is announced at %s, expected at %#x."
                    % (tbl_m["flash_offset"], E.PTABLE_OFFSET))
ota_p, ota_m = by_role["ota-data"][0]
_, _, ooff, osize = LAYOUT["otadata"]
if int(ota_m["flash_offset"], 16) != ooff:
    problems.append("the ota-data is announced at %s, otadata is at %#x."
                    % (ota_m["flash_offset"], ooff))
with open(ota_p, "rb") as f:
    od = f.read()
if len(od) != osize or od.strip(b"\xff"):
    problems.append("the ota-data is %d bytes, %d of them not 0xFF; the initial"
                    " state of otadata is %#x bytes of 0xFF."
                    % (len(od), sum(1 for x in od if x != 0xFF), osize))
app_p, app_m = by_role["app"][0]
_, _, aoff, asize = LAYOUT["ota_0"]
if int(app_m["flash_offset"], 16) != aoff:
    problems.append("the application is announced at %s, ota_0 is at %#x."
                    % (app_m["flash_offset"], aoff))
if app_m["size"] > asize:
    problems.append("the application is %d bytes, ota_0 holds %d." % (app_m["size"], asize))
if problems:
    fail(*problems)

# -- the two images --------------------------------------------------------
for path, what in ((boot_p, "bootloader"), (app_p, "application")):
    with open(path, "rb") as f:
        f.seek(0)
        if f.read(1)[0] != E.IMAGE_MAGIC:
            problems.append("the %s does not start with %#x." % (what, E.IMAGE_MAGIC))
            continue
        # chip_id_at already returns the chip NAME, not the raw identifier.
        found = E.chip_id_at(f, 0)
        if found != chip:
            problems.append("the %s was built for %s, the manifest says %s."
                            % (what, found or "an unknown chip", chip))
        problems += E.check_image(f, 0, what, chip=chip)

        # app_descriptor returns a pair (magic, version). The MAGIC is what
        # tells an application from a bootloader: both start with 0xE9, name
        # the same chip and have a walkable segment table.
        magic, ver = E.app_descriptor(f, 0)
        is_app = magic == E.APP_DESC_MAGIC
        if what == "application" and not is_app:
            problems.append("the application carries no esp_app_desc_t (magic"
                            " %r) - a bootloader pasted in its place would do that." % magic)
        if what == "bootloader" and is_app:
            problems.append("the bootloader carries an esp_app_desc_t: it is not"
                            " a bootloader.")
        if what == "bootloader" and not E.bootloader_descriptor(f, 0):
            problems.append("the bootloader does not open with an"
                            " esp_bootloader_desc_t (word %#010x expected at offset 32)."
                            % E.BOOTLOADER_DESC_WORD)
        if what == "application" and is_app and ver != version:
            problems.append("the application says it is version %r, the manifest"
                            " says %r." % (ver, version))

# -- the variant -----------------------------------------------------------
with open(app_p, "rb") as f:
    blob = f.read()
found_markers = [m.decode() for m in E.BLE_MARKERS if m in blob]
if variant == "noble" and found_markers:
    problems.append("named -noble, but the BLE controller is inside (%s)."
                    % ", ".join(found_markers))
if variant == "ble" and not found_markers:
    problems.append("named -ble, but no marker of a BLE controller.")

# -- the v1 fallback -------------------------------------------------------
# CONFIG_ESPILON_PROTO_ALLOW_V1 defaults to n: a release refuses protocol v1
# servers. Its only string in the image is the "(v1 fallback)" log of the
# handshake (components/comm/transport.c). An application that carries it
# accepts a v1 ACK that the board's key alone can forge. Images built before
# the option existed (Firmware 662ca99) carry it too, and are refused.
V1_MARKER = b"v1 fallback"
if V1_MARKER in blob:
    problems.append("the application contains %r: it accepts a protocol v1"
                    " server. Either it was built with CONFIG_ESPILON_PROTO_ALLOW_V1=y"
                    " (a stale sdkconfig, not the release defaults), or from a tree"
                    " older than the option, where the fallback was unconditional."
                    " Rebuild with build_release.sh." % V1_MARKER.decode())

if problems:
    fail(*problems)
PY
