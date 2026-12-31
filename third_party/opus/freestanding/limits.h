/* The part of <limits.h> that Opus uses, for targets without a C library. */
#pragma once

#define CHAR_BIT 8
#define INT_MAX __INT_MAX__
#define INT_MIN (-__INT_MAX__ - 1)
#define UINT_MAX (2U * __INT_MAX__ + 1)
