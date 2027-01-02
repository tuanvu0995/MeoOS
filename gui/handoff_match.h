/* What an app declares it takes, and whether a type is one (docs/apps/handoff.md). Pure code: tests/host/test_handoff.c
 * tests it on the host. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* A type a sender may name: "major/minor" of a-z 0-9 . + -, at most 63 bytes. No wildcard, no parameters. */
bool handoff_type_ok(const char *type);
/* Does the list take `verb` (C3_HANDOFF_*) of `type`? list: entries "open text/calendar" or "add image/star",
 * separated by ',' or a new line; "major/" and "*" takes every type of that major. NULL takes nothing. */
bool handoff_accepts(const char *list, uint32_t verb, const char *type);
