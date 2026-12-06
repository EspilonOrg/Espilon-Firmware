/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * frame_limits.h - the largest management frame, derived from the protocol.
 *
 * The largest Command the device can decode is c3po_Command_size, generated
 * by nanopb from components/nanopb/c3po.options (3266 bytes today: 8 x 255
 * argv, 1024 bytes of binary_data, the ids). On the wire it is sealed (at
 * most 28 bytes of overhead, the v1 layout; v2 adds 24), base64-encoded and
 * ended by an optional CR and a LF. Every receive buffer below is derived
 * from that chain, so raising a limit in c3po.options raises the line cap
 * with it, instead of leaving a legal Command that the transport drops.
 */
#pragma once
#include "c3po.pb.h"

/* Largest seal overhead: v1 random-nonce layout nonce[12] || ct || tag[16]. */
#define C3PO_SEAL_MAX_OVERHEAD  28

/* Largest sealed frame, and its base64 length (no line ending). */
#define C3PO_FRAME_SEALED_MAX   (c3po_Command_size + C3PO_SEAL_MAX_OVERHEAD)
#define C3PO_FRAME_B64_MAX      (4 * ((C3PO_FRAME_SEALED_MAX + 2) / 3))

/* Longest legal line on the wire: base64, CR, LF. */
#define C3PO_LINE_MAX           (C3PO_FRAME_B64_MAX + 2)

/* transport.c's line buffer. tcp_rx_loop keeps one byte back for the
 * terminator it writes in place of the line ending, so a full legal line
 * needs C3PO_LINE_MAX + 1. A line longer than C3PO_RX_BUF_SIZE - 1 is dropped
 * and reported with msg_error. */
#define C3PO_RX_BUF_SIZE        (C3PO_LINE_MAX + 1)
