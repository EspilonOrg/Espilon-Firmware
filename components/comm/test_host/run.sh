#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Host tests of the comm component. No board, no ESP-IDF needed.
#   t_nvs_wipe  - nvs_config.c wipes every cleartext config value it decrypts,
#                 the rejected config, and the passphrase on request.
#   t_dispatch  - c3po_decode_and_exec wipes its heap buffers and the decoded
#                 command; the largest Command c3po.options allows passes
#                 whole and fits the transport line buffer; a longer line is
#                 refused with an error, without closing the socket itself
#                 (frame_limits.h).
# Each test #includes its source to reach file-static state; point NVS_CFG_SRC
# or DISPATCH_SRC at another copy (e.g. an older commit) to watch it go red.
# Usage: ./run.sh [outdir]. Exit status: 0 when all pass, else the highest.
cd "$(dirname "$0")" || exit 2
OUT="${1:-./out}"; mkdir -p "$OUT" || exit 2
NVS_CFG_SRC="$(realpath "${NVS_CFG_SRC:-../nvs_config.c}")"
DISPATCH_SRC="$(realpath "${DISPATCH_SRC:-../dispatch.c}")"
PB=../../nanopb
INC=(-Istubs -I../include -I../../crypto/include -I$PB/include)
CF=(-std=gnu11 -O2 -g -Wall -Wextra -Werror)

gcc "${CF[@]}" "${INC[@]}" -DNVS_CFG_C="\"$NVS_CFG_SRC\"" \
    -o "$OUT/t_nvs_wipe" test_nvs_wipe.c \
    || { echo "FAIL: t_nvs_wipe does not build"; exit 2; }

# nanopb: upstream code, built without -Werror.
gcc -std=gnu11 -O2 -g -I$PB/include -c $PB/pb_decode.c -o "$OUT/pb_decode.o" &&
gcc -std=gnu11 -O2 -g -I$PB/include -c $PB/pb_encode.c -o "$OUT/pb_encode.o" &&
gcc -std=gnu11 -O2 -g -I$PB/include -c $PB/pb_common.c -o "$OUT/pb_common.o" &&
gcc -std=gnu11 -O2 -g -I$PB/include -c $PB/c3po.pb.c   -o "$OUT/c3po.pb.o" \
    || { echo "FAIL: nanopb does not build on the host"; exit 2; }
# TEST_RX_BUF: transport.c's line buffer, when testing a tree older than
# frame_limits.h (it was the literal 4096 there).
RXDEF=(); [ -n "$TEST_RX_BUF" ] && RXDEF=(-DTEST_RX_BUF="$TEST_RX_BUF")
gcc "${CF[@]}" "${INC[@]}" "${RXDEF[@]}" -DDISPATCH_C="\"$DISPATCH_SRC\"" \
    -o "$OUT/t_dispatch" test_dispatch.c "$OUT"/pb_*.o "$OUT/c3po.pb.o" \
    || { echo "FAIL: t_dispatch does not build"; exit 2; }

rc=0
for t in t_nvs_wipe t_dispatch; do
    echo "== $t"
    "$OUT/$t"; r=$?
    [ "$r" -gt "$rc" ] && rc=$r
done
exit "$rc"
