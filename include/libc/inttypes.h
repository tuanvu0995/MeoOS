/* aarch64-elf-gcc ships no C library headers: the few <inttypes.h> macros lwIP uses */
#pragma once
#include <stdint.h>
#define PRId16 "d"
#define PRIu16 "u"
#define PRIx16 "x"
#define PRIX16 "X"
#define PRId32 "d"
#define PRIu32 "u"
#define PRIx32 "x"
#define PRIX32 "X"
#define PRId64 "ld"
#define PRIu64 "lu"
#define PRIx64 "lx"
#define PRIx8  "x"
#define PRIuPTR "lu"
