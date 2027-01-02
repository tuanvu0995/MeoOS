/* The apps found in app folders, for the display server. The table is generated at build time
 * (tools/genapps.py, docs/development/app-layout.md); it may be empty. */
#pragma once

struct discovered_app {
    const char *label, *cmd;
    const char *glyph;                  /* a 12 px glyph name of include/icons.h, or 0 */
    const void *icon;                   /* APPICON_BYTES bytes (include/appicon.h), or 0 */
    const char *accepts;                /* what it takes from other apps (gui/handoff_match.h), or 0 */
};
extern const struct discovered_app discovered_apps[];
extern const int discovered_app_count;
/* The entry with this app id, or 0: the app is not in a folder. */
const struct discovered_app *discovered_find(const char *id);
