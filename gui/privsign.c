/* The privacy signs of the top bar and the lock screen (privsign.h): which are on, in which order, and how one
 * looks. The order is the only state kept here; who uses what is the kernel's (kernel/privacy.c). */
#include "privsign.h"
#include "icons.h"
#include "uitheme.h"
#include <string.h>

static const struct { const char *icon, *label; } kinds[PRIV_KINDS] = {
    [PRIV_CAMERA]     = { "cam",    "Camera in use" },
    [PRIV_MICROPHONE] = { "mic",    "Microphone in use" },
    [PRIV_SCREEN]     = { "screen", "Screen being captured" },
};

static int order[PRIV_KINDS], norder;       /* the kinds that are on, the one that came first at [0] */
static uint32_t seen;

const char *privsign_icon(int kind)  { return kinds[kind].icon; }
const char *privsign_label(int kind) { return kinds[kind].label; }

bool privsign_update(void)
{
    uint32_t v = privacy_version();
    if (v == seen) return false;
    seen = v;
    bool on[PRIV_KINDS];
    for (int k = 0; k < PRIV_KINDS; k++) on[k] = privacy_active(k, NULL, 0) > 0;
    int n = 0;
    for (int i = 0; i < norder; i++)
        if (on[order[i]]) { on[order[i]] = false; order[n++] = order[i]; }
    for (int k = 0; k < PRIV_KINDS; k++)
        if (on[k]) order[n++] = k;
    norder = n;
    return true;
}

/* The signs of `from_right`, the first ending at `right` */
static int place(const int *from_right, int n, int right, struct privsign out[PRIV_KINDS])
{
    for (int i = 0; i < n; i++) {
        out[i] = (struct privsign){ .x = right - UI_DS_BAR_CELL, .w = UI_DS_BAR_CELL, .kind = from_right[i] };
        right = out[i].x - UI_DS_BLOCK_GAP;
    }
    return n;
}

int privsign_layout(int right, struct privsign out[PRIV_KINDS]) { return place(order, norder, right, out); }

int privsign_layout_fixed(int right, struct privsign out[PRIV_KINDS])
{
    static const int from_right[PRIV_KINDS] = { PRIV_MICROPHONE, PRIV_CAMERA, PRIV_SCREEN };
    int on[PRIV_KINDS], n = 0;
    for (int k = 0; k < PRIV_KINDS; k++)
        for (int i = 0; i < norder; i++)
            if (order[i] == from_right[k]) on[n++] = order[i];
    return place(on, n, right, out);
}

/* Filled red with the dark on-colour in both themes: it must be seen */
void privsign_draw(struct gfx_surface *s, const struct privsign *sign, int y)
{
    gfx_fill(s, sign->x, y, sign->w, UI_DS_BAR_H, UI_DS_RED);
    icon12(s, kinds[sign->kind].icon, sign->x + (sign->w - ICON12) / 2, y + (UI_DS_BAR_H - ICON12) / 2,
           UI_DS_DARK_ON_ACCENT);
}

int privsign_apps(struct privsign_app out[PRIVSIGN_APPS_MAX])
{
    static char names[PRIVSIGN_APPS_MAX][PRIV_ID_MAX];
    int n = 0;
    for (int i = 0; i < norder; i++) {
        int kind = order[i], count = privacy_active(kind, names, PRIVSIGN_APPS_MAX);
        for (int a = 0; a < count && a < PRIVSIGN_APPS_MAX; a++) {
            int row = 0;
            while (row < n && strcmp(out[row].name, names[a])) row++;
            if (row == n) {
                if (n == PRIVSIGN_APPS_MAX) continue;
                memcpy(out[n].name, names[a], PRIV_ID_MAX);
                out[n++].kinds = 0;
            }
            out[row].kinds |= 1u << kind;
        }
    }
    return n;
}
