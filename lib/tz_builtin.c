/* The time zone table that is part of the system image (lib/tz_data.S). Kept apart from lib/tz.c so the
 * reader itself has no dependency on the image and can be built and tested on the host. */
#include "tz.h"

extern const uint8_t tz_data[], tz_data_end[];

const void *tz_builtin(size_t *len)
{
    *len = (size_t)(tz_data_end - tz_data);
    return tz_data;
}
