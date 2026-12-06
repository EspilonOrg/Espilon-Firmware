#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-only
# Host tests of the crypto component: send counters (t_seal_race), the
# length bound of crypto_encrypt and crypto_hs_seal (t_len_wrap) and the key
# wipe of the two session installers (t_session_wipe). No board; the ESP-IDF
# tree is only read for its mbedtls sources. Usage: ./run.sh [outdir]
# Exit status: 0 when all pass, otherwise the highest status of the three.
#
# What is real: crypto.c (or CRYPTO_SRC, to run the test against another copy,
# e.g. an older commit, and watch it go red) and the mbedtls sources of
# $IDF_PATH (chacha20, poly1305, chachapoly, hkdf, md, sha256, base64,
# platform_util, constant_time), built with stubs/mbedtls_host_config.h.
# What is stubbed (stubs/): esp_log (compiled out), esp_fill_random
# (getrandom), portMUX critical sections (a pthread mutex), the factory NVS
# (fixed test master key, no device_id), espm_verify_init (accepts).
# Wrapped by t_seal_race (--wrap): mbedtls_chachapoly_encrypt_and_tag (AEAD
# failure injection) and mbedtls_hkdf_extract (a session change landing while
# crypto_tun_begin derives). t_len_wrap wraps nothing. t_session_wipe
# #includes the crypto source instead of linking it, to read its file-static
# keys and counters, and wraps mbedtls_hkdf_extract and mbedtls_hkdf (HKDF
# failure injection).
cd "$(dirname "$0")" || exit 2
OUT="${1:-./out}"; mkdir -p "$OUT" || exit 2
IDF_PATH="${IDF_PATH:-$HOME/esp-idf-espilon}"
MB="$IDF_PATH/components/mbedtls/mbedtls"
SRC="${CRYPTO_SRC:-../crypto.c}"
[ -f "$MB/library/chachapoly.c" ] || { echo "FAIL: no mbedtls sources under $MB"; exit 2; }
[ -f "$SRC" ] || { echo "FAIL: no crypto source $SRC"; exit 2; }

INC=(-Istubs -I../include -I../../espm/include -I"$MB/include")
DEFS=(-DMBEDTLS_CONFIG_FILE='"mbedtls_host_config.h"'
      -DCONFIG_DEVICE_ID='"host-test"'
      -DCONFIG_CRYPTO_FCTRY_NS='"crypto"'
      -DCONFIG_CRYPTO_FCTRY_KEY='"master_key"')

# mbedtls: upstream code, its own warnings are not ours to gate.
OBJS=()
for m in chacha20 chachapoly poly1305 hkdf md sha256 base64 platform_util constant_time; do
    gcc -std=gnu11 -O2 -g "${INC[@]}" "${DEFS[@]}" -c "$MB/library/$m.c" -o "$OUT/mbedtls_$m.o" \
        || { echo "FAIL: mbedtls $m.c does not build on the host"; exit 2; }
    OBJS+=("$OUT/mbedtls_$m.o")
done

gcc -std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread "${INC[@]}" "${DEFS[@]}" \
    -Wl,--wrap=mbedtls_chachapoly_encrypt_and_tag -Wl,--wrap=mbedtls_hkdf_extract \
    -o "$OUT/t_seal_race" test_seal_race.c "$SRC" stubs/stubs.c "${OBJS[@]}" \
    || { echo "FAIL: t_seal_race does not build"; exit 2; }

gcc -std=gnu11 -O2 -g -Wall -Wextra -Werror "${INC[@]}" "${DEFS[@]}" \
    -o "$OUT/t_len_wrap" test_len_wrap.c "$SRC" stubs/stubs.c "${OBJS[@]}" \
    || { echo "FAIL: t_len_wrap does not build"; exit 2; }

gcc -std=gnu11 -O2 -g -Wall -Wextra -Werror "${INC[@]}" "${DEFS[@]}" -DCRYPTO_C="\"$SRC\"" \
    -Wl,--wrap=mbedtls_hkdf_extract -Wl,--wrap=mbedtls_hkdf \
    -o "$OUT/t_session_wipe" test_session_wipe.c stubs/stubs.c "${OBJS[@]}" \
    || { echo "FAIL: t_session_wipe does not build"; exit 2; }

rc=0
for t in t_seal_race t_len_wrap t_session_wipe; do
    echo "== $t (crypto source: $SRC)"
    "$OUT/$t"; r=$?
    [ "$r" -gt "$rc" ] && rc=$r
done
exit "$rc"
