/* EDID to ELD: what a monitor says about its sound, in the layout the HD Audio side reads (struct igd_audio_info,
 * include/igd_audio.h). No hardware. */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define EDID_BLOCK      128
#define ELD_MAX         128

/* Is this one 128-byte block intact? 'first': block 0, which has a fixed header. */
bool edid_block_ok(const uint8_t *block, bool first);

/* Build the ELD from 'blocks' intact EDID blocks. Returns its length in bytes (a multiple of 4), or 0 when the
 * monitor lists no audio format. */
unsigned eld_from_edid(const uint8_t *edid, unsigned blocks, uint8_t eld[ELD_MAX]);
