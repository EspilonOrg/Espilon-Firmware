/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * tun_hooks.c - firmware definitions of the ESPM tunnel seal hooks.
 *
 * espm_syscall.c declares these weak and installs them over the -ENOSYS
 * defaults when they resolve. The comm component is linked WHOLE_ARCHIVE
 * (CMakeLists.txt), so these strong definitions always win. Keys and counters
 * live in the crypto component; a module never sees a tunnel key.
 */
#include <stddef.h>
#include <stdint.h>

#include "crypto.h"

int espm_fw_tun_begin(const uint8_t *dev_nonce, const uint8_t *srv_nonce)
{
    return crypto_tun_begin(dev_nonce, srv_nonce);
}

int espm_fw_tun_seal(const void *plain, size_t plain_len, void *out, size_t out_cap)
{
    return crypto_tun_seal(plain, plain_len, out, out_cap);
}

int espm_fw_tun_open(const void *in, size_t in_len, void *out, size_t out_cap)
{
    return crypto_tun_open(in, in_len, out, out_cap);
}
