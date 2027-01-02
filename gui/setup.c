/* The Setup Assistant: the first start of an installed system (docs/ui/login-lock.md, "First start").
 *
 * It takes the place of the login screen while user_setup_needed() holds, that is while no ordinary account
 * can sign in and none is an administrator, and there is no other way to it: no call, command or setting
 * brings it up, and setup_job() checks the same condition again before it creates anything. It is part of
 * the display server's shield, so only real input devices reach it (compositor.c, inject_blocked()).
 * gui/session.c owns the screen and calls in here; everything but setup_job() runs with the display
 * server's lock held.
 *
 * One card, one step at a time, as a Mac's Setup Assistant: Hello, country or region, keyboard, network,
 * time zone, the first account (an administrator), the computer's name, light or dark, done. Back and
 * Continue on every step; Continue stays off until the step is complete. Enter continues, Esc goes back.
 * Nothing is written before the last step: "Get started" creates the account, stores the choices and signs
 * the account in. Only light or dark shows at once, as a preview. */
#include "gui_session.h"
#include "users.h"
#include "win.h"
#include "settings.h"
#include "uitheme.h"
#include "icons.h"
#include "clock.h"
#include "tz.h"
#include "netinfo.h"
#include "monocypher.h"     /* crypto_wipe() */
#include "splash_logo.h"
#include "vfs.h"
#include <string.h>

#define PW_MAX      (USER_PASSWORD_MAX + 1)

enum { P_HELLO, P_REGION, P_KEYBOARD, P_NETWORK, P_ZONE, P_ACCOUNT, P_COMPUTER, P_LOOK, P_DONE, P_COUNT };
/* The text fields of every step, in their order on the screen */
enum { F_FULL, F_USER, F_ROOT, F_PASSWORD, F_REPEAT, F_HINT, F_COMPUTER, F_FILTER, F_COUNT };

#define HINT_MAX        30      /* bytes of a password hint: it fits the error line of the login screen */
#define COMPUTER_MAX    40      /* of the computer's name */
#define FILTER_MAX      24
#define MAX_COUNTRIES   200

static struct {
    char text[F_COUNT][PW_MAX];     /* what was typed; only the password fields use all of it */
    int len[F_COUNT];
    int page, field;                /* the step, and the field with the keyboard (-1: none) */
    int bad;                        /* the field that is wrong, or -1 */
    const char *message;            /* why, under the fields */
    bool user_typed;                /* the account name was typed: it no longer follows the full name */
    bool computer_typed;            /* the same for the computer's name */
    int country;                    /* index in countries[], -1 = none yet */
    int city;                       /* index in the city list of the time zone table, -1 = none yet */
    bool city_picked;               /* chosen by hand: a new region does not change it */
    int scroll;                     /* first row of the list shown */
    bool busy;
} st = { .bad = -1, .field = -1, .country = -1, .city = -1 };

/* A disk on which root already has a password belongs to somebody: an administrator is then made only by
 * whoever knows it. On a fresh disk root has none and the field is not there. */
static bool ask_root;

/* Call without the lock: reads the password file */
void setup_look(void) { ask_root = user_password_state("root") == PW_OK; }

void setup_reset(void)
{
    crypto_wipe(&st, sizeof(st));
    st.bad = st.field = st.country = st.city = -1;
}

/* ---- the time zone table: the cities and their countries ---- */
static struct tz_table tzt;
static bool tz_ok;
static const char *countries[MAX_COUNTRIES];
static int ncountries;

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int cmp_nocase(const char *a, const char *b)
{
    while (*a && lower(*a) == lower(*b)) a++, b++;
    return lower((unsigned char)*a) - lower((unsigned char)*b);
}
static bool contains(const char *hay, const char *needle)
{
    if (!*needle) return true;
    for (; *hay; hay++) {
        int i = 0;
        while (needle[i] && lower((unsigned char)hay[i]) == lower((unsigned char)needle[i])) i++;
        if (!needle[i]) return true;
    }
    return false;
}

static bool tz_load(void)
{
    if (tz_ok) return true;
    size_t len;
    const void *data = tz_builtin(&len);
    if (!data || tz_open(&tzt, data, len)) return false;
    ncountries = 0;
    for (int i = 0; i < tz_city_count(&tzt); i++) {
        struct tz_city c;
        if (tz_city(&tzt, i, &c)) continue;
        int at = 0;
        while (at < ncountries && cmp_nocase(countries[at], c.country) < 0) at++;
        if (at < ncountries && !cmp_nocase(countries[at], c.country)) continue;
        if (ncountries == MAX_COUNTRIES) continue;
        memmove(&countries[at + 1], &countries[at], (size_t)(ncountries - at) * sizeof(countries[0]));
        countries[at] = c.country;
        ncountries++;
    }
    tz_ok = true;
    return true;
}

static bool city_of(int i, struct tz_city *c) { return tz_ok && i >= 0 && !tz_city(&tzt, i, c); }

/* The time zone most cities of the country have, and its first city: "United States" gives New York's
 * time, not Anchorage's */
static int guess_city(const char *country)
{
    int n = tz_city_count(&tzt), best = -1, most = 0;
    for (int i = 0; i < n; i++) {
        struct tz_city c, d;
        if (!city_of(i, &c) || cmp_nocase(c.country, country)) continue;
        int same = 0;
        for (int j = 0; j < n; j++) if (city_of(j, &d) && d.zone == c.zone && !cmp_nocase(d.country, country)) same++;
        if (same > most) { most = same; best = i; }
    }
    /* of that zone, the city it is named after: "Asia/Ho_Chi_Minh" is Ho Chi Minh City, not Da Nang */
    struct tz_city b;
    if (!city_of(best, &b)) return best;
    const char *z = tz_zone_name(&tzt, b.zone), *slash = strrchr(z, '/');
    char place[48];
    strlcpy(place, slash ? slash + 1 : z, sizeof(place));
    for (char *q = place; *q; q++) if (*q == '_') *q = ' ';
    for (int i = 0; i < n; i++) {
        struct tz_city c;
        if (city_of(i, &c) && c.zone == b.zone && !strncmp(c.name, place, strlen(place))) return i;
    }
    return best;
}

/* "UTC+07:00", now, daylight saving included */
static void zone_offset(int zone, char *out, size_t n)
{
    struct tz_time t;
    uint32_t now = time_now();
    if (!now) now = 1798761600u;                    /* the clock is not known yet: 2027 */
    if (tz_utc_to_local(&tzt, zone, now, &t)) { strlcpy(out, "", n); return; }
    int off = t.utoff < 0 ? -t.utoff : t.utoff;
    ksnprintf(out, n, "UTC%c%02d:%02d", t.utoff < 0 ? '-' : '+', off / 3600, off / 60 % 60);
}

/* The countries where the clock shows 12 hours (the setting menubar.clock24) */
static bool twelve_hours(const char *country)
{
    static const char *const twelve[] = { "United States", "Canada", "Australia", "New Zealand", "India", "Philippines",
                                          "Pakistan", "Egypt", "Bangladesh", "Saudi Arabia", "Colombia", "Mexico" };
    for (unsigned i = 0; i < sizeof(twelve) / sizeof(twelve[0]); i++) if (!strcmp(country, twelve[i])) return true;
    return false;
}

/* ---- lists: countries, keyboard layouts, cities ---- */
#define LIST_ROWS 6
#define MAX_ROWS  256

static const char *const layouts[] = { "U.S." };

/* The rows of the step's list after the search field: indexes into countries[], layouts[] or the cities */
static int rows(int *out)
{
    int n = 0;
    const char *f = st.text[F_FILTER];
    if (st.page == P_REGION) {
        for (int i = 0; i < ncountries && n < MAX_ROWS; i++) if (contains(countries[i], f)) out[n++] = i;
    } else if (st.page == P_KEYBOARD) {
        out[n++] = 0;
    } else if (st.page == P_ZONE) {
        struct tz_city c;
        for (int i = 0; i < tz_city_count(&tzt) && n < MAX_ROWS; i++)
            if (city_of(i, &c) && (contains(c.name, f) || contains(c.country, f) || contains(tz_zone_name(&tzt, c.zone), f))) out[n++] = i;
    }
    return n;
}

static int chosen_item(void) { return st.page == P_REGION ? st.country : st.page == P_ZONE ? st.city : 0; }

static void choose_item(int item, bool by_hand)
{
    if (st.page == P_REGION) {
        st.country = item;
        if (!st.city_picked) st.city = guess_city(countries[item]);
    } else if (st.page == P_ZONE) {
        st.city = item;
        st.city_picked |= by_hand;
    }
}

static void keep_visible(void)
{
    int r[MAX_ROWS], n = rows(r), at = -1;
    for (int i = 0; i < n; i++) if (r[i] == chosen_item()) at = i;
    if (at >= 0 && at < st.scroll) st.scroll = at;
    if (at >= st.scroll + LIST_ROWS) st.scroll = at - LIST_ROWS + 1;
    if (st.scroll > n - LIST_ROWS) st.scroll = n - LIST_ROWS;
    if (st.scroll < 0) st.scroll = 0;
}

static void move_choice(int step)
{
    int r[MAX_ROWS], n = rows(r), at = -1;
    if (!n) return;
    for (int i = 0; i < n; i++) if (r[i] == chosen_item()) at = i;
    at = at < 0 ? 0 : at + step;
    if (at < 0) at = 0;
    if (at >= n) at = n - 1;
    choose_item(r[at], true);
    keep_visible();
}

/* ---- the fields ---- */
static bool has_list(int page) { return page == P_REGION || page == P_KEYBOARD || page == P_ZONE; }
static bool has_filter(int page) { return page == P_REGION || page == P_ZONE; }

/* The fields of a step in their order; their number */
static int fields(int page, int *out)
{
    int n = 0;
    if (page == P_ACCOUNT) {
        out[n++] = F_FULL;
        out[n++] = F_USER;
        if (ask_root) out[n++] = F_ROOT;
        out[n++] = F_PASSWORD;
        out[n++] = F_REPEAT;
        out[n++] = F_HINT;
    } else if (page == P_COMPUTER) out[n++] = F_COMPUTER;
    else if (has_filter(page)) out[n++] = F_FILTER;
    return n;
}

static bool secret(int f) { return f == F_ROOT || f == F_PASSWORD || f == F_REPEAT; }
static int field_max(int f)
{
    switch (f) {
    case F_FULL: return USER_FULL_NAME_MAX;
    case F_USER: return USER_NAME_MAX - 1;
    case F_HINT: return HINT_MAX;
    case F_COMPUTER: return COMPUTER_MAX;
    case F_FILTER: return FILTER_MAX;
    default: return PW_MAX - 1;
    }
}

static void set_text(int f, const char *s)
{
    strlcpy(st.text[f], s, (size_t)field_max(f) + 1);
    st.len[f] = (int)strlen(st.text[f]);
}

/* "Anna Berg" -> "annaberg": what the account name is until one is typed */
static void derive_user(void)
{
    char out[USER_NAME_MAX];
    int n = 0;
    for (const char *p = st.text[F_FULL]; *p && n < USER_NAME_MAX - 1; p++) {
        int c = lower((unsigned char)*p);
        if ((c >= 'a' && c <= 'z') || (n && c >= '0' && c <= '9')) out[n++] = (char)c;
    }
    out[n] = 0;
    set_text(F_USER, out);
}

/* The first word of the full name, or the account name */
static void first_name(char *out, size_t max)
{
    const char *p = st.text[F_FULL];
    while (*p == ' ') p++;
    size_t n = 0;
    while (p[n] && p[n] != ' ' && n + 1 < max) { out[n] = p[n]; n++; }
    out[n] = 0;
    if (!n) strlcpy(out, st.text[F_USER], max);
}

/* The name in /etc/hostname, replaced in one step as System Settings does (prefs general.rs): a power cut leaves
 * the old name or the new one */
static void set_hostname(const char *name)
{
    char text[72];
    int n = ksnprintf(text, sizeof(text), "%s\n", name), fd = vfs_create("/etc/hostname.new", VO_WRITE | VO_CREAT | VO_TRUNC, 0644);
    if (fd < 0) return;
    int w = vfs_write(fd, text, (uint32_t)n), c = vfs_close(fd);
    if (w != n || c < 0 || vfs_sync() || vfs_rename("/etc/hostname.new", "/etc/hostname")) vfs_remove("/etc/hostname.new");
    else vfs_sync();
}

/* "Anna's MeoOS" -> "Annas-MeoOS": one label of DNS, what the network calls the computer */
static void host_of(const char *name, char *out, size_t max)
{
    size_t n = 0;
    bool dash = false;
    for (const char *p = name; *p && n + 1 < max && n < 63; p++) {
        char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            if (dash && n) out[n++] = '-';
            dash = false;
            if (n + 1 < max) out[n++] = c;
        } else if (c == ' ' || c == '-' || c == '_' || c == '.') dash = true;
    }
    out[n] = 0;
    if (!n) strlcpy(out, "MeoOS", max);
}

static void edit(int f, uint32_t key, uint32_t ch, unsigned mods)
{
    char *buf = st.text[f];
    int *len = &st.len[f];
    bool changed = false;
    if (key == WK_BACKSPACE) {
        while (*len > 0 && (buf[--*len] & 0xC0) == 0x80) buf[*len] = 0;
        buf[*len] = 0;
        changed = true;
    } else if (key < 0x100 && ch >= 0x20 && ch != 0x7F && !(mods & (WIN_MOD_CTRL | WIN_MOD_ALT))) {
        char u[5] = { 0 };
        int n = utf8_put(u, ch);
        if (*len + n <= field_max(f)) {
            memcpy(buf + *len, u, (size_t)n);
            *len += n;
            buf[*len] = 0;
            changed = true;
        }
        crypto_wipe(u, sizeof(u));
    }
    if (!changed) return;
    if (st.bad == f) st.bad = -1;
    if (f == F_USER) st.user_typed = st.len[F_USER] > 0;
    if (f == F_FULL && !st.user_typed) derive_user();
    if (f == F_COMPUTER) st.computer_typed = true;
    if (f == F_FILTER) {                            /* the first match is chosen: Enter takes it */
        int r[MAX_ROWS];
        if (rows(r)) choose_item(r[0], true);
        st.scroll = 0;
        keep_visible();
    }
}

/* ---- the steps ---- */
static bool name_ok(const char *s)
{
    for (; *s; s++) if ((unsigned char)*s < 0x20 || *s == 0x7F || *s == ':') return false;
    return true;
}

/* Everything needed is there: Continue is on */
static bool complete(int page)
{
    switch (page) {
    case P_REGION: return st.country >= 0;
    case P_ZONE: return st.city >= 0;
    case P_ACCOUNT:
        return st.len[F_FULL] && st.len[F_USER] && st.len[F_PASSWORD] && st.len[F_REPEAT] && (!ask_root || st.len[F_ROOT]);
    case P_COMPUTER: return st.len[F_COMPUTER] > 0;
    case P_DONE: return !st.busy;
    default: return true;
    }
}

static void complain(int field, const char *message)
{
    st.bad = field;
    st.message = message;
    st.field = field;
}

/* The account step, one message at a time for the first field that is wrong */
static bool account_ok(void)
{
    st.bad = -1;
    if (!name_ok(st.text[F_FULL])) complain(F_FULL, "The name can't contain \":\"");
    else if (!user_name_valid(st.text[F_USER]))
        complain(F_USER, "Use lowercase letters, digits, - and _, starting with a letter");
    else if (ask_root && user_verify_wait("root", USER_VERIFY_SCREEN)) complain(F_ROOT, "Wait a moment, then try again");
    else if (st.len[F_PASSWORD] < USER_PASSWORD_MIN) complain(F_PASSWORD, "Use at least 6 characters");
    else if (strcmp(st.text[F_PASSWORD], st.text[F_REPEAT])) complain(F_REPEAT, "The passwords don't match");
    else if (!name_ok(st.text[F_HINT])) complain(F_HINT, "The hint can't contain \":\"");
    else if (st.len[F_HINT] && contains(st.text[F_HINT], st.text[F_PASSWORD]))
        complain(F_HINT, "The hint can't contain the password");
    return st.bad < 0;
}

static void enter_page(int page)
{
    st.page = page;
    st.bad = -1;
    st.scroll = 0;
    st.text[F_FILTER][0] = 0;
    st.len[F_FILTER] = 0;
    int f[F_COUNT];
    st.field = fields(page, f) ? f[0] : -1;
    if (has_list(page)) tz_load();
    if (page == P_KEYBOARD) st.field = -1;
    if (page == P_ZONE && st.city < 0 && st.country >= 0) st.city = guess_city(countries[st.country]);
    if (page == P_COMPUTER && !st.computer_typed) {
        char first[USER_FULL_NAME_MAX + 1], name[COMPUTER_MAX + 1];
        first_name(first, sizeof(first));
        ksnprintf(name, sizeof(name), "%s's MeoOS", first);
        set_text(F_COMPUTER, name);
    }
    if (has_list(page)) keep_visible();
}

static void go_on(void)
{
    if (st.busy || !complete(st.page)) return;
    if (st.page == P_ACCOUNT && !account_ok()) return;
    if (st.page == P_DONE) {
        st.busy = true;
        session_post_setup();
        return;
    }
    enter_page(st.page + 1);
}

static void go_back(void)
{
    if (st.busy || st.page == P_HELLO) return;
    enter_page(st.page - 1);
}

/* While the network step shows, its lines follow the cable */
bool setup_tick(void) { return st.page == P_NETWORK; }

/* In the "session" task, without the lock: create the account that was typed and keep the choices of the
 * other steps. True: out and password are filled, the caller signs it in and wipes the password. */
bool setup_job(struct user *out, char password[PW_MAX])
{
    char name[USER_NAME_MAX], root[PW_MAX], full[USER_FULL_NAME_MAX + 1], hint[HINT_MAX + 1];
    char computer[COMPUTER_MAX + 1], zone[48] = "", city[48] = "", country[48] = "";
    gui_lock();
    bool go = st.busy;
    strlcpy(name, st.text[F_USER], sizeof(name));
    strlcpy(full, st.text[F_FULL], sizeof(full));
    strlcpy(hint, st.text[F_HINT], sizeof(hint));
    strlcpy(computer, st.text[F_COMPUTER], sizeof(computer));
    struct tz_city c;
    if (city_of(st.city, &c)) {
        strlcpy(zone, tz_zone_name(&tzt, c.zone), sizeof(zone));
        strlcpy(city, c.name, sizeof(city));
    }
    if (st.country >= 0) strlcpy(country, countries[st.country], sizeof(country));
    memcpy(password, st.text[F_PASSWORD], PW_MAX);
    memcpy(root, st.text[F_ROOT], PW_MAX);
    gui_unlock();
    if (!go) return false;
    /* counted like any attempt at the screen; asked of the file, not of what the screen showed */
    bool denied = user_password_state("root") == PW_OK &&
                  user_verify_password("root", root, USER_VERIFY_SCREEN, NULL) != USER_VERIFY_OK;
    crypto_wipe(root, sizeof(root));
    int r = -1;
    if (denied) {
        setup_look();
    } else if (user_setup_needed() && user_name_valid(name)) {
        r = user_add(name, out);
        /* left over from a first start that was cut off: the account exists but has no password yet */
        if (r == VE_EXIST && !user_by_name(name, out) && out->uid >= 1000 && user_password_state(name) == PW_LOCKED) r = 0;
        if (!r) r = user_set_password(name, password);
        if (!r) r = user_set_admin(name, true);
        if (r) kprintf("[setup] the account could not be created (%d)\n", r);
    }
    if (!r) {                                       /* the rest is not worth failing for */
        if (full[0]) user_set_full_name(name, full);
        char key[SETTINGS_KEY_MAX];
        ksnprintf(key, sizeof(key), "user.hint.%s", name);
        if (hint[0]) setting_set_str(key, hint);
        if (zone[0]) { setting_set_str("time.zone", zone); setting_set_str("time.city", city); }
        if (country[0]) { setting_set_str("system.region", country); setting_set_int("menubar.clock24", !twelve_hours(country)); }
        setting_set_str("system.language", "en");
        setting_set_str("keyboard.layout", "us");
        char host[64];
        host_of(computer, host, sizeof(host));
        setting_set_str("system.computer_name", computer);
        set_hostname(host);
    }
    gui_lock();
    if (r) {
        crypto_wipe(password, PW_MAX);
        st.busy = false;
        enter_page(P_ACCOUNT);
        if (denied) {
            crypto_wipe(st.text[F_ROOT], PW_MAX);
            st.len[F_ROOT] = 0;
            complain(F_ROOT, "Wrong password");
        } else complain(F_USER, "This account name can't be used");
    } else {
        setup_reset();
    }
    gui_redraw();
    gui_unlock();
    return !r;
}

/* ---- on screen ---- */
#define CARD_W      560
#define CARD_H      420
#define EDGE        40          /* left and right inside the card */
#define TILE        48
#define TOP         28          /* from the card's top to the tile */
#define CONTENT_Y   150         /* from the card's top to a step's content */
#define FOOT        24          /* from the card's bottom to the buttons' bottom */
#define BTN_W       96
#define LABEL_W     136         /* the labels in front of the fields */
#define FIELD_GAP   8
#define TEXT_PAD    (1 + 8)     /* from the field's outer edge: the border and the padding */
#define LOOK_W      150
#define LOOK_H      100

struct rect { int x, y, w, h; };
struct layout {
    struct rect card, tile, back, go, list, field[F_COUNT], look[2];
    int x, w;                   /* the content column */
};

static void layout(struct layout *l)
{
    int sw, sh;
    win_screen_size(&sw, &sh);
    l->card = (struct rect){ (sw - CARD_W) / 2, (sh - CARD_H) / 2, CARD_W, CARD_H };
    l->x = l->card.x + EDGE;
    l->w = CARD_W - 2 * EDGE;
    int top = l->card.y + TOP;
    l->tile = (struct rect){ l->card.x + (CARD_W - TILE) / 2, top, TILE, TILE };
    int by = l->card.y + CARD_H - FOOT - UI_BTN_H;
    l->go = (struct rect){ l->x + l->w - BTN_W, by, BTN_W, UI_BTN_H };
    l->back = (struct rect){ l->x, by, BTN_W, UI_BTN_H };
    memset(l->field, 0, sizeof(l->field));
    int y = l->card.y + CONTENT_Y;
    if (has_filter(st.page)) {
        l->field[F_FILTER] = (struct rect){ l->x, y, l->w, UI_BTN_H };
        y += UI_BTN_H + FIELD_GAP;
    }
    l->list = (struct rect){ l->x, y, l->w, LIST_ROWS * UI_DS_ROW_H + 2 * UI_DS_BORDER };
    if (st.page == P_ACCOUNT || st.page == P_COMPUTER) {
        int f[F_COUNT], n = fields(st.page, f);
        y = l->card.y + CONTENT_Y + (st.page == P_ACCOUNT ? 4 : 24);
        for (int i = 0; i < n; i++, y += UI_BTN_H + FIELD_GAP)
            l->field[f[i]] = (struct rect){ l->x + LABEL_W, y, l->w - LABEL_W, UI_BTN_H };
    }
    int lx = l->card.x + (CARD_W - 2 * LOOK_W - 32) / 2;
    for (int i = 0; i < 2; i++) l->look[i] = (struct rect){ lx + i * (LOOK_W + 32), l->card.y + CONTENT_Y + 16, LOOK_W, LOOK_H };
}

static bool in_rect(const struct rect *r, int x, int y) { return r->w && x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h; }

void setup_key(uint32_t key, uint32_t ch, unsigned mods)
{
    if (st.busy) return;
    int f[F_COUNT], n = fields(st.page, f), at = -1;
    for (int i = 0; i < n; i++) if (f[i] == st.field) at = i;
    if (key == WK_ENTER) {
        /* a field of a step that is not complete yet: on to the next field */
        if (!complete(st.page) && at >= 0 && at < n - 1 && st.page == P_ACCOUNT) st.field = f[at + 1];
        else go_on();
    } else if (key == WK_ESC) go_back();
    else if (key == WK_TAB && n && !has_list(st.page)) {
        int step = (mods & WIN_MOD_SHIFT) ? n - 1 : 1;
        st.field = f[((at < 0 ? 0 : at) + step) % n];
    } else if ((key == WK_UP || key == WK_DOWN) && has_list(st.page)) move_choice(key == WK_UP ? -1 : 1);
    else if ((key == WK_UP || key == WK_DOWN) && n > 1) st.field = f[((at < 0 ? 0 : at) + (key == WK_UP ? n - 1 : 1)) % n];
    else if ((key == WK_LEFT || key == WK_RIGHT) && st.page == P_LOOK) setting_set_int("ui.dark", key == WK_RIGHT);
    else if (st.field >= 0) edit(st.field, key, ch, mods);
}

void setup_wheel(int lines)
{
    if (st.busy || !has_list(st.page)) return;
    int r[MAX_ROWS], n = rows(r);
    st.scroll += lines;
    if (st.scroll > n - LIST_ROWS) st.scroll = n - LIST_ROWS;
    if (st.scroll < 0) st.scroll = 0;
}

void setup_click(int x, int y)
{
    struct layout l;
    if (st.busy) return;
    layout(&l);
    if (in_rect(&l.go, x, y)) { go_on(); return; }
    if (st.page != P_HELLO && in_rect(&l.back, x, y)) { go_back(); return; }
    for (int f = 0; f < F_COUNT; f++) if (in_rect(&l.field[f], x, y)) st.field = f;
    if (has_list(st.page) && in_rect(&l.list, x, y)) {
        int r[MAX_ROWS], n = rows(r), i = st.scroll + (y - l.list.y - UI_DS_BORDER) / UI_DS_ROW_H;
        if (i >= 0 && i < n && i - st.scroll < LIST_ROWS) choose_item(r[i], true);
    }
    if (st.page == P_LOOK)
        for (int i = 0; i < 2; i++) if (in_rect(&l.look[i], x, y)) setting_set_int("ui.dark", i);
}

#define DS(n) (dk ? UI_DS_DARK_##n : UI_DS_LIGHT_##n)

/* The boot logo (96 px) shrunk by step: 96 px on the first step, 32 px in the tile of the last */
static void mark(struct gfx_surface *s, int x0, int y0, int step, uint32_t color)
{
    int n = SPLASH_LOGO_SIZE / step;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            uint32_t a = 0;
            for (int j = 0; j < step; j++)
                for (int i = 0; i < step; i++) a += splash_logo[(y * step + j) * SPLASH_LOGO_SIZE + x * step + i];
            a /= (uint32_t)(step * step);
            if (a) gfx_cells(s, x0 + x, y0 + y, 1, 1, (a * (color >> 24) / 255) << 24 | (color & 0xFFFFFF));
        }
}

/* A 12 px icon twice as large, for the tile of a step */
static void icon24(struct gfx_surface *s, const char *name, int x0, int y0, uint32_t color)
{
    const uint8_t *m = icon_mask(ICON12, name);
    if (!m) return;
    for (int y = 0; y < 2 * ICON12; y++)
        for (int x = 0; x < 2 * ICON12; x++) {
            /* between the four pixels around: smoother than doubling them */
            int sx = x - 1 < 0 ? 0 : (x - 1) / 2, sy = y - 1 < 0 ? 0 : (y - 1) / 2;
            int nx = sx + 1 < ICON12 ? sx + 1 : sx, ny = sy + 1 < ICON12 ? sy + 1 : sy;
            int fx = x == 0 ? 0 : (x - 1) % 2 ? 3 : 1, fy = y == 0 ? 0 : (y - 1) % 2 ? 3 : 1;
            uint32_t a = (m[sy * ICON12 + sx] * (4 - fx) * (4 - fy) + m[sy * ICON12 + nx] * fx * (4 - fy) +
                          m[ny * ICON12 + sx] * (4 - fx) * fy + m[ny * ICON12 + nx] * fx * fy) / 16;
            if (a) gfx_cells(s, x0 + x, y0 + y, 1, 1, (a * (color >> 24) / 255) << 24 | (color & 0xFFFFFF));
        }
}

static int mid_y(int y, int h, int font) { return y + (h - gfx_font_height(font)) / 2; }

static void centred(struct gfx_surface *s, const struct layout *l, int font, int y, const char *text, uint32_t color)
{
    gfx_text(s, font, l->card.x + (CARD_W - gfx_text_width(font, text)) / 2, y, text, color);
}

static void button(struct gfx_surface *s, const struct rect *r, const char *label, bool primary, bool on, bool dk)
{
    uint32_t accent = 0xFF000000u | setting_accent_rgb();
    uint32_t bg = primary ? (on ? accent : DS(DEFAULT_DISABLED)) : on ? DS(SURFACE) : DS(BUTTON_DISABLED);
    uint32_t line = primary ? bg : on ? DS(LINE) : DS(BUTTON_DISABLED_LINE);
    uint32_t fg = primary ? (on ? DS(ON_ACCENT) : DS(ON_DEFAULT_DISABLED)) : on ? DS(TEXT) : DS(ON_BUTTON_DISABLED);
    gfx_rrect(s, r->x, r->y, r->w, r->h, UI_DS_RADIUS, bg);
    gfx_rrect_border(s, r->x, r->y, r->w, r->h, UI_DS_RADIUS, UI_DS_BORDER, line);
    gfx_text(s, GFX_SMALL, r->x + (r->w - gfx_text_width(GFX_SMALL, label)) / 2, mid_y(r->y, r->h, GFX_SMALL), label, fg);
}

static void field(struct gfx_surface *s, const struct rect *r, int f, const char *hint, bool dk)
{
    bool focus = f == st.field && !st.busy, bad = f == st.bad;
    gfx_rrect(s, r->x, r->y, r->w, r->h, UI_DS_RADIUS, DS(BG));
    gfx_rrect_border(s, r->x, r->y, r->w, r->h, UI_DS_RADIUS, focus && !bad ? 2 : UI_DS_BORDER,
                     bad ? UI_DS_RED : focus ? DS(TEXT_PINK) : DS(LINE));
    char shown[PW_MAX];
    int n = 0, room = (r->w - 2 * TEXT_PAD) / 7;
    if (!secret(f)) {
        const char *p = st.text[f];
        int skip = st.len[f] > room ? st.len[f] - room : 0;            /* the end of a long text shows */
        while (skip && (p[skip] & 0xC0) == 0x80) skip++;
        strlcpy(shown, p + skip, sizeof(shown));
    } else {
        const char *p = st.text[f];
        for (int i = 0; i < st.len[f] && n < room && n < PW_MAX - 1; i++) if ((p[i] & 0xC0) != 0x80) shown[n++] = '*';
        shown[n] = 0;
    }
    int ty = mid_y(r->y, r->h, GFX_SMALL), end = r->x + TEXT_PAD;
    if (shown[0]) end += gfx_text(s, GFX_SMALL, end, ty, shown, DS(TEXT));
    else if (hint) gfx_text(s, GFX_SMALL, r->x + TEXT_PAD, ty, hint, DS(DIM));
    if (focus) gfx_fill(s, shown[0] ? end + 1 : r->x + TEXT_PAD - 2, r->y + 3, 1, r->h - 6, DS(TEXT));
}

static void draw_list(struct gfx_surface *s, const struct layout *l, bool dk)
{
    const struct rect *b = &l->list;
    uint32_t accent = 0xFF000000u | setting_accent_rgb();
    gfx_rrect(s, b->x, b->y, b->w, b->h, UI_DS_RADIUS, DS(BG));
    gfx_rrect_border(s, b->x, b->y, b->w, b->h, UI_DS_RADIUS, UI_DS_BORDER, DS(LINE));
    int r[MAX_ROWS], n = rows(r);
    if (!n) {
        gfx_text(s, GFX_BODY, b->x + UI_DS_ROW_PAD, mid_y(b->y + UI_DS_BORDER, UI_DS_ROW_H, GFX_BODY), "No match", DS(DIM));
        return;
    }
    for (int i = st.scroll; i < n && i < st.scroll + LIST_ROWS; i++) {
        int y = b->y + UI_DS_BORDER + (i - st.scroll) * UI_DS_ROW_H;
        bool on = r[i] == chosen_item();
        uint32_t fg = on ? DS(ON_ACCENT) : DS(TEXT), dim = on ? DS(ON_ACCENT) : DS(DIM);
        if (on) gfx_fill(s, b->x + UI_DS_BORDER, y, b->w - 2 * UI_DS_BORDER - (n > LIST_ROWS ? 6 : 0), UI_DS_ROW_H, accent);
        int ty = mid_y(y, UI_DS_ROW_H, GFX_BODY), right = b->x + b->w - UI_DS_ROW_PAD - (n > LIST_ROWS ? 6 : 0);
        if (st.page == P_REGION) gfx_text(s, GFX_BODY, b->x + UI_DS_ROW_PAD, ty, countries[r[i]], fg);
        else if (st.page == P_KEYBOARD) gfx_text(s, GFX_BODY, b->x + UI_DS_ROW_PAD, ty, layouts[r[i]], fg);
        else {
            struct tz_city c;
            char off[16], line[96];
            if (!city_of(r[i], &c)) continue;
            ksnprintf(line, sizeof(line), "%s, %s", c.name, c.country);
            gfx_text(s, GFX_BODY, b->x + UI_DS_ROW_PAD, ty, line, fg);
            zone_offset(c.zone, off, sizeof(off));
            gfx_text(s, GFX_SMALL, right - gfx_text_width(GFX_SMALL, off), mid_y(y, UI_DS_ROW_H, GFX_SMALL), off, dim);
        }
    }
    if (n > LIST_ROWS) {                            /* where the rows shown are in the list */
        int track = b->h - 2 * UI_DS_BORDER - 4, h = track * LIST_ROWS / n, y = track * st.scroll / n;
        if (h < 12) h = 12;
        gfx_rrect(s, b->x + b->w - UI_DS_BORDER - 5, b->y + UI_DS_BORDER + 2 + y, 3, h, 1, DS(LINE));
    }
}

/* What a light or a dark desktop looks like, small */
static void look_sample(struct gfx_surface *s, const struct rect *r, bool dark, bool on, bool dk)
{
    uint32_t desk = dark ? UI_DS_DARK_DESKTOP : UI_DS_LIGHT_DESKTOP, bar = dark ? UI_DS_DARK_BAR_BG : UI_DS_LIGHT_BAR_BG;
    uint32_t win = dark ? UI_DS_DARK_BG : UI_DS_LIGHT_BG, line = dark ? UI_DS_DARK_LINE : UI_DS_LIGHT_LINE;
    uint32_t text = dark ? UI_DS_DARK_DIM : UI_DS_LIGHT_DIM;
    gfx_rrect(s, r->x, r->y, r->w, r->h, UI_DS_RADIUS, desk);
    gfx_fill(s, r->x + 2, r->y + 2, r->w - 4, 10, bar);
    gfx_rrect(s, r->x + 20, r->y + 24, r->w - 40, r->h - 36, UI_DS_RADIUS, win);
    gfx_rrect_border(s, r->x + 20, r->y + 24, r->w - 40, r->h - 36, UI_DS_RADIUS, UI_DS_BORDER, line);
    gfx_fill(s, r->x + 20, r->y + 36, r->w - 40, 1, line);
    for (int i = 0; i < 3; i++) gfx_rrect(s, r->x + 26 + i * 8, r->y + 28, 5, 5, 2, i ? UI_DS_TEAL : UI_DS_PINK);
    for (int i = 0; i < 3; i++) gfx_fill(s, r->x + 30, r->y + 46 + i * 10, (r->w - 60) * (3 - i) / 3, 4, text);
    gfx_rrect_border(s, r->x - 3, r->y - 3, r->w + 6, r->h + 6, UI_DS_RADIUS + 2, on ? 2 : UI_DS_BORDER,
                     on ? UI_DS_PINK : DS(LINE));
}

/* The network step: one line a connection */
static void draw_network(struct gfx_surface *s, const struct layout *l, bool dk)
{
    int y = l->card.y + CONTENT_Y + 4, shown = 0;
    for (int i = 0; i < 8; i++) {
        struct net_info ni;
        if (net_info(i, &ni)) break;
        if (!strcmp(ni.name, "lo")) continue;
        bool wifi = ni.type == NET_TYPE_WIFI;
        char what[48], how[64];
        ksnprintf(what, sizeof(what), "%s (%s)", wifi ? "Wi-Fi" : "Ethernet", ni.name);
        bool up = (ni.flags & NET_LINK) && ni.ip;
        if (up) {
            uint8_t *a = (uint8_t *)&ni.ip;
            ksnprintf(how, sizeof(how), "Connected, %u.%u.%u.%u", a[0], a[1], a[2], a[3]);
        } else strlcpy(how, ni.flags & NET_LINK ? "Connecting..." : wifi ? "Not connected" : "No cable", sizeof(how));
        gfx_rrect(s, l->x, y, l->w, 40, UI_DS_RADIUS, DS(SURFACE));
        gfx_rrect(s, l->x + 12, y + 14, UI_DS_STATUS_DOT, UI_DS_STATUS_DOT, UI_DS_STATUS_DOT / 2,
                  up ? UI_DS_TEAL : ni.flags & NET_LINK ? UI_DS_YELLOW : DS(LINE));
        icon12(s, "net", l->x + 30, y + 14, DS(TEXT));
        gfx_text(s, GFX_BODY, l->x + 52, mid_y(y, 40, GFX_BODY), what, DS(TEXT));
        gfx_text(s, GFX_BODY, l->x + l->w - 12 - gfx_text_width(GFX_BODY, how), mid_y(y, 40, GFX_BODY), how, DS(DIM));
        y += 48;
        shown++;
    }
    if (!shown) {
        gfx_text(s, GFX_BODY, l->x, y, "This computer has no network connection this system can use.", DS(DIM));
        y += UI_DS_LINE_H + 8;
    }
    gfx_text(s, GFX_BODY, l->x, y + 4, "A network cable connects by itself.", DS(DIM));
    gfx_text(s, GFX_BODY, l->x, y + 4 + UI_DS_LINE_H, "You can also continue without one and connect later.", DS(DIM));
}

static const char *const titles[P_COUNT] = {
    "Hello", "Select Your Country or Region", "Select Your Keyboard", "Connect to the Internet", "Select Your Time Zone",
    "Create Your Account", "Name Your Computer", "Choose Your Look", "You're All Set" };
static const char *const subtitles[P_COUNT] = {
    "Welcome to MeoOS. Let's set up your computer.",
    "MeoOS speaks English. Your region sets the clock's format.",
    "The layout of the keys you type with.",
    "MeoOS uses the network for the time and for updates.",
    "Your clock follows the time zone, daylight saving included.",
    "This account administers the computer.",
    "Other computers on the network see this name.",
    "Light or dark. You can change it later in Settings.",
    "Your computer is ready to use." };

void setup_draw(struct gfx_surface *s)
{
    struct layout l;
    layout(&l);
    bool dk = setting_get_int("ui.dark", 0) != 0;
    uint32_t accent = 0xFF000000u | setting_accent_rgb();
    const struct rect *c = &l.card;
    int p = st.page;

    gfx_shadow(s, c->x, c->y, c->w, c->h, UI_DS_RADIUS, 16, 4, 0x40000000u);
    gfx_rrect(s, c->x, c->y, c->w, c->h, UI_DS_RADIUS, DS(BG));
    gfx_rrect_border(s, c->x, c->y, c->w, c->h, UI_DS_RADIUS, UI_DS_BORDER, DS(LINE));

    if (p == P_HELLO) {
        int t = 128;
        const struct rect tile = { c->x + (CARD_W - t) / 2, c->y + 50, t, t };
        gfx_rrect(s, tile.x, tile.y, t, t, t / 5, accent);
        mark(s, tile.x + (t - SPLASH_LOGO_SIZE) / 2, tile.y + (t - SPLASH_LOGO_SIZE) / 2, 1, DS(ON_ACCENT));
        centred(s, &l, GFX_LARGE, c->y + 200, titles[p], DS(TEXT));
        centred(s, &l, GFX_BODY, c->y + 250, subtitles[p], DS(DIM));
    } else {
        const char *icon = p == P_REGION ? "globe" : p == P_KEYBOARD ? "key" : p == P_NETWORK ? "net" : p == P_ZONE ? "clock" :
                           p == P_ACCOUNT ? "person" : p == P_COMPUTER ? "screen" : p == P_LOOK ? "sun" : "logo";
        gfx_rrect(s, l.tile.x, l.tile.y, TILE, TILE, TILE / 5, accent);
        if (p == P_DONE) mark(s, l.tile.x + (TILE - 32) / 2, l.tile.y + (TILE - 32) / 2, 3, DS(ON_ACCENT));
        else icon24(s, icon, l.tile.x + (TILE - 2 * ICON12) / 2, l.tile.y + (TILE - 2 * ICON12) / 2, DS(ON_ACCENT));
        centred(s, &l, GFX_BOLD, c->y + TOP + TILE + 14, titles[p], DS(TEXT));
        centred(s, &l, GFX_BODY, c->y + TOP + TILE + 14 + UI_DS_LINE_H + 4, subtitles[p], DS(DIM));
    }

    if (has_filter(p)) field(s, &l.field[F_FILTER], F_FILTER, p == P_REGION ? "Search countries" : "Search cities", dk);
    if (has_list(p)) draw_list(s, &l, dk);
    if (p == P_KEYBOARD)
        gfx_text(s, GFX_SMALL, l.x, l.list.y + l.list.h + 8, "More layouts will come in a later version.", DS(DIM));
    if (p == P_ZONE) {
        struct tz_city cc;
        char off[16], line[96];
        if (city_of(st.city, &cc)) {
            zone_offset(cc.zone, off, sizeof(off));
            ksnprintf(line, sizeof(line), "Time zone: %s (%s)", tz_zone_name(&tzt, cc.zone), off);
            gfx_text(s, GFX_SMALL, l.x, l.list.y + l.list.h + 8, line, DS(DIM));
        }
    }
    if (p == P_REGION && st.country >= 0) {
        char line[96];
        ksnprintf(line, sizeof(line), "Language: English. Clock: %s.", twelve_hours(countries[st.country]) ? "12 hours" : "24 hours");
        gfx_text(s, GFX_SMALL, l.x, l.list.y + l.list.h + 8, line, DS(DIM));
    }
    if (p == P_NETWORK) draw_network(s, &l, dk);
    if (p == P_ACCOUNT || p == P_COMPUTER) {
        static const char *const labels[F_COUNT] = { "Full name", "Account name", "Current root password", "Password",
                                                     "Verify", "Hint (optional)", "Computer name", "" };
        static const char *const hints[F_COUNT] = { "Your name", "", "", "At least 6 characters", "Type it again",
                                                    "Helps you remember the password", "", "" };
        int f[F_COUNT], n = fields(p, f), bottom = 0;
        for (int i = 0; i < n; i++) {
            const struct rect *r = &l.field[f[i]];
            gfx_text(s, GFX_BODY, l.x, mid_y(r->y, r->h, GFX_BODY), labels[f[i]], DS(TEXT));
            field(s, r, f[i], hints[f[i]], dk);
            bottom = r->y + r->h;
        }
        if (p == P_COMPUTER) {
            char host[64], line[96];
            host_of(st.text[F_COMPUTER], host, sizeof(host));
            ksnprintf(line, sizeof(line), "On the network: %s", host);
            gfx_text(s, GFX_SMALL, l.x + LABEL_W, bottom + 8, line, DS(DIM));
        }
        if (st.bad >= 0 && st.message)
            gfx_text(s, GFX_SMALL, l.x + LABEL_W, bottom + 8, st.message, DS(TEXT_RED));
    }
    if (p == P_LOOK) {
        static const char *const names[2] = { "Light", "Dark" };
        for (int i = 0; i < 2; i++) {
            look_sample(s, &l.look[i], i, dk == (i == 1), dk);
            const struct rect *r = &l.look[i];
            gfx_text(s, GFX_BODY, r->x + (r->w - gfx_text_width(GFX_BODY, names[i])) / 2, r->y + r->h + 12, names[i],
                     dk == (i == 1) ? DS(TEXT) : DS(DIM));
        }
    }
    if (p == P_DONE && st.busy) centred(s, &l, GFX_BODY, c->y + CONTENT_Y + 20, "Setting up your account...", DS(DIM));
    else if (p == P_DONE) {
        char line[96], first[USER_FULL_NAME_MAX + 1];
        first_name(first, sizeof(first));
        ksnprintf(line, sizeof(line), "Welcome, %s.", first);
        centred(s, &l, GFX_BOLD, c->y + CONTENT_Y + 4, line, DS(TEXT));
        /* what was chosen, as a short list: what Get Started keeps */
        struct tz_city cc;
        char zone[96] = "Not set";
        if (city_of(st.city, &cc)) ksnprintf(zone, sizeof(zone), "%s, %s", cc.name, cc.country);
        char account[64];
        ksnprintf(account, sizeof(account), "%s (administrator)", st.text[F_USER]);
        const char *rows[][2] = { { "Account", account }, { "Computer name", st.text[F_COMPUTER] },
                                  { "Region", st.country >= 0 ? countries[st.country] : "Not set" },
                                  { "Time zone", zone }, { "Keyboard", layouts[0] }, { "Look", dk ? "Dark" : "Light" } };
        int ry = c->y + CONTENT_Y + 40;
        for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++, ry += UI_DS_LINE_H + 2) {
            gfx_text(s, GFX_BODY, l.x + 60, ry, rows[i][0], DS(DIM));
            gfx_text(s, GFX_BODY, l.x + 60 + LABEL_W, ry, rows[i][1], DS(TEXT));
        }
        centred(s, &l, GFX_BODY, ry + 10, "Click Get Started to sign in.", DS(DIM));
    }

    /* the steps, as dots between the buttons */
    int dots = P_COUNT, gap = 12, dx = c->x + (CARD_W - (dots - 1) * gap - 6) / 2, dy = l.go.y + (l.go.h - 6) / 2;
    for (int i = 0; i < dots; i++) gfx_rrect(s, dx + i * gap, dy, 6, 6, 3, i == p ? accent : DS(LINE));
    if (p != P_HELLO) button(s, &l.back, "Back", false, !st.busy, dk);
    button(s, &l.go, p == P_DONE ? "Get Started" : "Continue", true, complete(p), dk);
}
