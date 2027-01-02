/* The build number of this system (docs/system/updates.md, "Build numbers"). It has a file of its own so that a new
 * number recompiles nothing else. */
#include "kernel.h"
#include "c3build.h"

const char os_build[] = MEOOS_BUILD;
