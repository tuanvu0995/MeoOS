/* lzunpack.h - the unpacker of the data tools/atlaspack.py packs (the atlases of the interface sizes). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Unpack the n bytes at in into exactly size bytes at out. false: the input is cut short or damaged, or does not
 * give exactly size bytes; out then holds part of the data. Nothing outside the two buffers is touched. */
bool lz_unpack(const uint8_t *in, size_t n, uint8_t *out, size_t size);
