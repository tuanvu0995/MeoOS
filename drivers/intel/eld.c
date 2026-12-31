/* EDID to ELD (eld.h).
 *
 * The layout and the choice of fields follow Linux v6.12 drivers/gpu/drm/drm_edid.c (drm_edid_to_eld(),
 * drm_parse_hdmi_vsdb_audio(), get_monitor_name()) and include/drm/drm_eld.h, both under the MIT licence
 * (NOTICE.md). The audio/video delay (ELD byte 6) is left 0. Their notices:
 *
 * Copyright (c) 2006 Luc Verhaegen (quirks list)
 * Copyright (c) 2007-2008 Intel Corporation
 * Copyright 2010 Red Hat, Inc.
 * Copyright (c) 2023 Intel Corporation (drm_eld.h, SPDX-License-Identifier: MIT)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sub license,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE. */
#include <string.h>
#include "eld.h"

#define ELD_NAME        20              /* the monitor's name starts here, the audio descriptors follow it */
#define NAME_MAX        13
#define SAD_BYTES       3
#define SAD_MAX         15

bool edid_block_ok(const uint8_t *block, bool first)
{
    static const uint8_t header[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
    uint8_t sum = 0;
    for (unsigned i = 0; i < EDID_BLOCK; i++) sum = (uint8_t)(sum + block[i]);
    return !sum && (!first || !memcmp(block, header, sizeof(header)));
}

/* The monitor name descriptor of block 0 */
static unsigned name_of(const uint8_t *edid, uint8_t *out)
{
    for (unsigned at = 54; at <= 108; at += 18) {
        const uint8_t *d = edid + at;
        if (d[0] || d[1] || d[2] || d[3] != 0xfc) continue;
        unsigned n = 0;
        while (n < NAME_MAX && d[5 + n] != 0x0a) { out[n] = d[5 + n]; n++; }
        return n;
    }
    return 0;
}

unsigned eld_from_edid(const uint8_t *edid, unsigned blocks, uint8_t eld[ELD_MAX])
{
    uint8_t sads[SAD_MAX * SAD_BYTES];
    unsigned count = 0, cea_rev = 0, speakers = 0;
    bool ai = false;

    memset(eld, 0, ELD_MAX);
    for (unsigned b = 1; b < blocks; b++) {
        const uint8_t *x = edid + b * EDID_BLOCK;
        if (x[0] != 0x02) continue;                             /* not a CTA-861 extension */
        if (!cea_rev) cea_rev = x[1];
        unsigned end = x[2];                                    /* the data blocks end where the timings begin */
        if (x[1] < 3 || end < 4 || end > EDID_BLOCK - 1) continue;
        for (unsigned at = 4; at < end; at += 1 + (x[at] & 0x1f)) {
            const uint8_t *db = x + at;
            unsigned tag = db[0] >> 5, len = db[0] & 0x1f;
            if (at + 1 + len > end) break;                      /* cut short */
            if (tag == 1) {                                     /* audio: short audio descriptors */
                unsigned n = len / SAD_BYTES;
                if (n > SAD_MAX - count) n = SAD_MAX - count;
                memcpy(sads + count * SAD_BYTES, db + 1, n * SAD_BYTES);
                count += n;
            } else if (tag == 4 && len >= 1) {                  /* speaker allocation */
                speakers = db[1];
            } else if (tag == 3 && len >= 6 && db[1] == 0x03 && db[2] == 0x0c && !db[3]) {
                ai = db[6] & 0x80;                              /* HDMI vendor block: supports ACP and ISRC */
            }
        }
    }
    if (!count) return 0;

    unsigned mnl = name_of(edid, eld + ELD_NAME);
    unsigned baseline = ELD_NAME - 4 + mnl + count * SAD_BYTES;
    eld[0] = 2 << 3;                                            /* ELD version: CEA-861D */
    eld[2] = (uint8_t)((baseline + 3) / 4);
    eld[4] = (uint8_t)(cea_rev << 5 | mnl);
    eld[5] = (uint8_t)(count << 4 | (ai ? 2 : 0));              /* connection type 0: HDMI */
    eld[7] = (uint8_t)speakers;
    memcpy(eld + 16, edid + 8, 4);                              /* manufacturer and product code */
    memcpy(eld + ELD_NAME + mnl, sads, count * SAD_BYTES);
    return 4 + 4u * eld[2];
}
