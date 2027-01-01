/* Reading the Apple SMC (smc.h). The port protocol, the key names and the value formats follow FreeBSD's
 * sys/dev/asmc/asmc.c, used under its licence:
 *
 * Copyright (c) 2007, 2008 Rui Paulo <rpaulo@FreeBSD.org>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without modification, are permitted provided that the
 * following conditions are met:
 * 1. Redistributions of source code must retain the above copyright notice, this list of conditions and the
 *    following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright notice, this list of conditions and the
 *    following disclaimer in the documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO
 * EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN
 * IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. */
#include "smc.h"

#define CMD_PORT      4         /* from the data port */
#define CMD_READ      0x10
#define STATUS_MASK   0x0f
#define STATUS_TAKEN  0x0c      /* the command was taken */
#define STATUS_MORE   0x04      /* a byte of the request was taken */
#define STATUS_DATA   0x05      /* a byte of the answer waits */
#define STEP_US       10
#define COMMAND_WAIT_US 1000
#define BYTE_WAIT_US  10000
#define TRIES         3         /* an absent key fails every time, so this stays small */

static bool wait_status(const struct smc_io *smc, uint8_t want, unsigned limit_us)
{
    for (unsigned t = 0; t < limit_us; t += STEP_US) {
        if ((smc->in(smc->ctx, (uint16_t)(smc->base + CMD_PORT)) & STATUS_MASK) == want) return true;
        smc->wait_us(smc->ctx, STEP_US);
    }
    return false;
}

static bool read_once(const struct smc_io *smc, const char *key, uint8_t *v, unsigned n)
{
    smc->out(smc->ctx, (uint16_t)(smc->base + CMD_PORT), CMD_READ);
    if (!wait_status(smc, STATUS_TAKEN, COMMAND_WAIT_US)) return false;
    for (unsigned i = 0; i < 4; i++) {
        smc->out(smc->ctx, smc->base, (uint8_t)key[i]);
        if (!wait_status(smc, STATUS_MORE, BYTE_WAIT_US)) return false;
    }
    smc->out(smc->ctx, smc->base, (uint8_t)n);
    for (unsigned i = 0; i < n; i++) {
        if (!wait_status(smc, STATUS_DATA, BYTE_WAIT_US)) return false;
        v[i] = smc->in(smc->ctx, smc->base);
    }
    return true;
}

bool smc_read(const struct smc_io *smc, const char *key, uint8_t *v, unsigned n)
{
    if (!n || n > SMC_VALUE_MAX) return false;
    for (unsigned t = 0; t < TRIES; t++)
        if (read_once(smc, key, v, n)) return true;
    return false;
}

bool smc_temperature(const struct smc_io *smc, const char *key, int *celsius)
{
    uint8_t v[2];
    if (!smc_read(smc, key, v, 2) || !v[0] || v[0] > 127) return false;
    *celsius = v[0];
    return true;
}

unsigned smc_fan_count(const struct smc_io *smc)
{
    uint8_t n;
    return smc_read(smc, "FNum", &n, 1) ? n : 0;
}

bool smc_fan_rpm(const struct smc_io *smc, unsigned fan, const char *what, unsigned *rpm)
{
    if (fan > 9) return false;
    char key[5] = { 'F', (char)('0' + fan), what[0], what[1], 0 };
    uint8_t v[2];
    if (!smc_read(smc, key, v, 2)) return false;
    *rpm = (unsigned)v[0] << 6 | v[1] >> 2;
    return true;
}
