/* hwp.h */
#include "hwp.h"

#define EPP_BALANCED    0x80u           /* 0: speed, 0xff: energy */

uint64_t hwp_request(uint64_t capabilities, bool has_energy_preference)
{
    unsigned highest = capabilities & 0xff, lowest = capabilities >> 24 & 0xff;
    if (!highest || !lowest || lowest > highest) return 0;
    /* bits 7:0 minimum, 15:8 maximum, 23:16 desired (0), 31:24 energy preference; the rest stays 0 */
    return lowest | highest << 8 | (uint64_t)(has_energy_preference ? EPP_BALANCED : 0) << 24;
}
