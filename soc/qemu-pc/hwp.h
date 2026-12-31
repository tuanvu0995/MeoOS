/* The request for hardware-managed performance states (hwp.c). Pure, so it is tested on the development computer
 * (tests/host/hwp_test.c). */
#pragma once
#include <stdint.h>
#include <stdbool.h>

/* The value for IA32_HWP_REQUEST from IA32_HWP_CAPABILITIES: the whole range the processor reports, no desired
 * level (the processor picks), a balanced energy preference where it has one. 0: the capabilities are not
 * sound, request nothing. */
uint64_t hwp_request(uint64_t capabilities, bool has_energy_preference);
