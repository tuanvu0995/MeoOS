/* The command line of "show in Files" (C3_show_in_files): Files is started like any app, from a line that the
 * shell's interpreter reads, so the path must stay one plain word. Pure code: tools/test_showfile.c tests it on
 * the host. */
#pragma once
#include <stdbool.h>
#include <stddef.h>

/* Writes "explorer '<path>'" to line. The path must be absolute; between single quotes the interpreter takes
 * every byte as it is, and a single quote is written '\'' . False when the path is not absolute or the line
 * does not fit: nothing is ever cut short. */
bool show_files_line(const char *path, char *line, size_t max);
