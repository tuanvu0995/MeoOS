/* The privacy indicator: who uses the camera, the microphone or the screen right now (docs/ui/privacy-indicator.md).
 *
 * Whoever captures reports it here; the display server reads it and draws the signs in the top bar. An app can
 * neither draw nor hide them: there is no system call that writes this state.
 *
 * Every function may be called from any task, also while the caller holds its own lock: none sleeps, none
 * calls into a driver or back into the caller. Do not call them from an interrupt handler. */
#pragma once
#include <stdint.h>

enum { PRIV_CAMERA, PRIV_MICROPHONE, PRIV_SCREEN, PRIV_KINDS };

#define PRIV_ID_MAX      32         /* bytes of a name, the final NUL included; longer names are cut */
#define PRIV_ENTRIES     16         /* apps (per kind and user) that can be listed by name at once */
#define PRIV_HOLD_MS     2000       /* a kind stays active this long after its last end */
#define PRIV_OTHERS      "Other apps"   /* listed for a kind that is active with no name left to show */

/* The app `app_id` of user `uid` starts or stops using `kind`. Calls are counted per (kind, app_id, uid):
 * every privacy_begin() needs exactly one privacy_end() with the same three values, on every path (close,
 * process exit, permission withdrawn, device removed). A program without an app id passes its process name;
 * it is shown as given. A kind outside the enum is ignored. When the table is full the kind still becomes and
 * stays active until its last end; only the name is not kept. */
void privacy_begin(int kind, const char *app_id, int uid);
void privacy_end(int kind, const char *app_id, int uid);

/* The names using `kind` now, each once, those inside the hold time included. Writes the first `max` of them
 * to ids[] (ids may be NULL when max is 0) and returns how many there are; 0 means the kind is not active.
 * An active kind returns at least 1: what has no name is listed as PRIV_OTHERS. */
int privacy_active(int kind, char ids[][PRIV_ID_MAX], int max);

/* Changes whenever an answer of privacy_active() may have changed, the end of a hold time included. The
 * display server asks once per turn of its loop and redraws when the number differs from the last one. */
uint32_t privacy_version(void);
uint32_t privacy_next_ms(void);      /* until the next hold ends and changes it, UINT32_MAX: none does */
