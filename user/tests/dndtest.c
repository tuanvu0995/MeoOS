/* TEST PROGRAM (user/tests): built into the image only with `make TESTS=1`. Not an app; apps are Rust.
 *
 * dndtest: one window that takes part in a drag and drop (include/win.h, "Drag and drop") and prints every event
 * and every answer of a call, for tools/dnd-test.py.
 *   dndtest NAME X Y RRGGBB [option...]
 *     files=/a,/b     a press in the window starts a files drag of these paths
 *     private=TEXT    a press in the window starts a private drag of TEXT
 *     ops=move|copy   the operations of the drag (default both)
 *     accept=move|copy|none   what it answers to WIN_EV_DRAG (default: nothing, a silent app)
 *     peek            look at the data on the first WIN_EV_DRAG of a drag
 *     open            after a drop, ask for a descriptor of every item (up to 8) before taking, and try what a
 *                     read-only one must refuse; map= is the name the program's own list of mappings gives it
 *     wait=MS         after a drop, wait this long first
 *     ask=MS          after this long, open a file of the Documents folder: an installed copy without the
 *                     permission makes the system ask its question
 *     exit=drop       end on WIN_EV_DROP, without taking
 *     bad             on a press, try descriptions that must be refused before the good one
 * The window also answers "p" (typed) with what peek says about the last drag it saw. Its manifest asks for the
 * Documents folder, so that a test can grant it to an installed copy. */
#include "c3os.h"
#include "c3sys.h"
#include "win.h"
#include "sandbox.h"

__attribute__((used, section(".note.c3os"), aligned(4))) static const struct {
    uint32_t namesz, descsz, type;
    char owner[8];
    struct sbx_manifest manifest;
} note = { 5, sizeof(struct sbx_manifest), SBX_NOTE_TYPE, SBX_NOTE_OWNER,
           { SBX_MANIFEST_VERSION, sizeof(struct sbx_manifest), SBX_BIT(SBX_FILES_DOCUMENTS), 0, 0 } };

static const char *name;
static uint32_t last_serial;

static void say_items(const char *what, const char *buf, int n)
{
    printf("dnd %s %s n=%d [", name, what, n);
    for (int i = 0; i < n; i++) printf("%c", buf[i] ? buf[i] : ';');
    printf("]\n");
}

static void peek(uint32_t serial)
{
    static char buf[512];
    int n = win_drag_peek(serial, buf, (int)sizeof(buf));
    if (n < 0 || n > (int)sizeof(buf)) printf("dnd %s peek r=%d\n", name, n);
    else say_items("peek", buf, n);
}

static int begin(int id, const char *files, const char *private, int ops, bool bad)
{
    static char data[1024];
    static uint32_t icon[WIN_DRAG_ICON_SIDE * WIN_DRAG_ICON_SIDE];
    for (int i = 0; i < WIN_DRAG_ICON_SIDE * WIN_DRAG_ICON_SIDE; i++) icon[i] = 0xFF3377CCu;
    struct win_drag_desc d = { .size = sizeof(d), .kind = files ? WIN_DRAG_FILES : WIN_DRAG_PRIVATE,
                               .ops = (uint32_t)ops, .count = 1, .data = data, .label = "test item", .icon = icon };
    const char *src = files ? files : private;
    int len = (int)strlen(src);
    if (len >= (int)sizeof(data)) return -1;
    memcpy(data, src, (size_t)len + 1);
    for (int i = 0; files && i < len; i++)
        if (data[i] == ',') { data[i] = 0; d.count++; }
    d.bytes = (uint32_t)len + 1;
    if (bad) {
        struct win_drag_desc b = d;
        int r[6];
        b.ops = 0;                            r[0] = win_drag_begin(id, &b);
        b = d; b.kind = WIN_DRAG_TEXT;        r[1] = win_drag_begin(id, &b);
        b = d; b.bytes = 0;                   r[2] = win_drag_begin(id, &b);
        b = d; b.data = (const void *)0x1000; r[3] = win_drag_begin(id, &b);
        b = d; b.kind = WIN_DRAG_FILES; b.data = "relative"; b.bytes = 9; b.count = 1; r[4] = win_drag_begin(id, &b);
        b = d; b.kind = WIN_DRAG_FILES; b.data = "/a\0/b"; b.bytes = 6; b.count = 1;   r[5] = win_drag_begin(id, &b);
        printf("dnd %s bad r=%d %d %d %d %d %d\n", name, r[0], r[1], r[2], r[3], r[4], r[5]);
    }
    return win_drag_begin(id, &d);
}

/* The name /proc/self/maps gives the mapping at `addr` */
static void mapped_name(unsigned long addr, char *out, int cap)
{
    static char text[8192];
    int fd = vfs_open("/proc/self/maps", VO_READ), len = 0, n;
    while (fd >= 0 && (n = vfs_read(fd, text + len, (uint32_t)(sizeof(text) - 1) - (uint32_t)len)) > 0) len += n;
    if (fd >= 0) vfs_close(fd);
    text[len] = 0;
    char at[24];
    int digits = snprintf(at, sizeof(at), "%08lx-", addr);
    out[0] = 0;
    for (char *line = text, *end; (end = strchr(line, '\n')) != NULL; line = end + 1) {
        if (strncmp(line, at, (size_t)digits)) continue;
        *end = 0;
        const char *last = strrchr(line, ' ');
        snprintf(out, (size_t)cap, "%s", last ? last + 1 : "");
        return;
    }
}

static void open_item(uint32_t token, int i)
{
    int fd = win_drag_open(token, i);
    if (fd < 0) { printf("dnd %s open i=%d r=-1\n", name, i); return; }
    char text[16] = "", map[64];
    struct vstat st;
    int n = vfs_read(fd, text, sizeof(text) - 1), sized = vfs_fstat(fd, &st) ? -1 : (int)st.size;
    for (int k = 0; k < n; k++)
        if (text[k] == '\n') text[k] = 0;
    int wrote = vfs_write(fd, "x", 1), mode = vfs_fchmod(fd, 0777), again = win_drag_open(token, i);
    long at = SC6(222 /* mmap */, 0, 4096, 1 /* read */, 2 /* private */, fd, 0);
    mapped_name((unsigned long)at, map, sizeof(map));
    printf("dnd %s open i=%d ok data=[%s] size=%d write=%d chmod=%d again=%d map=[%s]\n", name, i, text, sized,
           wrote < 0 ? -1 : wrote, mode < 0 ? -1 : mode, again, map);
    vfs_close(fd);
}

static void dropped(const struct win_event *ev, bool open, int wait)
{
    static char buf[1024];
    if (wait) sleep_ms((uint32_t)wait);
    if (open)
        for (int i = 0; i < (int)ev->key && i < 8; i++) open_item(ev->ch, i);
    int size = win_drag_take(ev->ch, buf, 1);                  /* too small: nothing written, the token stays */
    int n = win_drag_take(ev->ch, buf, (int)sizeof(buf));
    printf("dnd %s size=%d\n", name, size);
    if (n >= 0) say_items("take", buf, n);
    else printf("dnd %s take r=%d\n", name, n);
    printf("dnd %s again r=%d\n", name, win_drag_take(ev->ch, buf, (int)sizeof(buf)));
}

int main(int argc, char **argv)
{
    if (argc < 5) { printf("usage: dndtest NAME X Y RRGGBB [option...]\n"); return 2; }
    name = argv[1];
    const char *files = NULL, *private = NULL;
    int ops = WIN_DRAG_OP_MOVE | WIN_DRAG_OP_COPY, accept = -1, wait = 0, ask = 0;
    bool want_peek = false, want_open = false, exit_on_drop = false, bad = false;
    for (int i = 5; i < argc; i++) {
        const char *o = argv[i];
        if (!strncmp(o, "files=", 6)) files = o + 6;
        else if (!strncmp(o, "private=", 8)) private = o + 8;
        else if (!strcmp(o, "ops=move")) ops = WIN_DRAG_OP_MOVE;
        else if (!strcmp(o, "ops=copy")) ops = WIN_DRAG_OP_COPY;
        else if (!strcmp(o, "accept=move")) accept = WIN_DRAG_OP_MOVE;
        else if (!strcmp(o, "accept=copy")) accept = WIN_DRAG_OP_COPY;
        else if (!strcmp(o, "accept=none")) accept = WIN_DRAG_OP_NONE;
        else if (!strcmp(o, "peek")) want_peek = true;
        else if (!strcmp(o, "open")) want_open = true;
        else if (!strncmp(o, "wait=", 5)) wait = atoi(o + 5);
        else if (!strncmp(o, "ask=", 4)) ask = atoi(o + 4);
        else if (!strcmp(o, "exit=drop")) exit_on_drop = true;
        else if (!strcmp(o, "bad")) bad = true;
    }
    uint32_t color = 0;
    for (const char *c = argv[4]; *c; c++) color = color * 16 + (uint32_t)(*c <= '9' ? *c - '0' : (*c | 32) - 'a' + 10);
    struct win_opts o = { .size = sizeof(o), .title = name, .x = atoi(argv[2]), .y = atoi(argv[3]), .w = 160, .h = 100 };
    int id = win_create_ex(&o);
    if (id < 0) { printf("dnd %s no window\n", name); return 1; }
    struct gfx_surface s;
    win_surface(id, &s);
    gfx_clear(&s, 0xFF000000u | color);
    win_present(id);
    char buf[64];
    printf("dnd %s idle answer=%d take=%d open=%d peek=%d begin=%d\n", name,          /* no drag, no press */
           win_drag_answer(id, WIN_DRAG_OP_COPY, WIN_DRAG_WORD_COPY), win_drag_take(1, buf, 64), win_drag_open(1, 0),
           win_drag_peek(1, buf, 64),
           win_drag_begin(id, &(struct win_drag_desc){ .size = sizeof(struct win_drag_desc), .kind = WIN_DRAG_PRIVATE,
                          .ops = WIN_DRAG_OP_MOVE, .count = 1, .data = "x", .bytes = 1 }));
    printf("dnd %s ready id=%d\n", name, id);
    if (ask) {
        sleep_ms((uint32_t)ask);
        printf("dnd %s asked r=%d\n", name, vfs_open("/home/tester/Documents/doc.txt", VO_READ));
    }
    struct win_event ev;
    while (win_wait(id, &ev, WIN_WAIT_FOREVER) > 0) {
        switch (ev.type) {
        case WIN_EV_MOUSE_DOWN:
            printf("dnd %s down\n", name);
            if (files || private) printf("dnd %s begin r=%d\n", name, begin(id, files, private, ops, bad));
            break;
        case WIN_EV_MOUSE_UP:
            printf("dnd %s up\n", name);
            break;
        case WIN_EV_DRAG: {
            bool fresh = ev.ch != last_serial;
            last_serial = ev.ch;
            printf("dnd %s DRAG x=%d y=%d m=%02x kind=%d ops=%d n=%u\n", name, (int)ev.x, (int)ev.y, ev.mods, ev.button,
                   ev.down, (unsigned)ev.key);
            if (fresh && want_peek) peek(ev.ch);
            if (accept >= 0)
                printf("dnd %s answer r=%d\n", name, win_drag_answer(id, accept, accept == WIN_DRAG_OP_MOVE
                       ? WIN_DRAG_WORD_MOVE : accept == WIN_DRAG_OP_COPY ? WIN_DRAG_WORD_COPY : WIN_DRAG_WORD_NONE));
            break;
        }
        case WIN_EV_DRAG_LEAVE:
            printf("dnd %s LEAVE\n", name);
            break;
        case WIN_EV_DROP:
            printf("dnd %s DROP x=%d y=%d m=%02x kind=%d op=%d n=%u\n", name, (int)ev.x, (int)ev.y, ev.mods, ev.button,
                   ev.down, (unsigned)ev.key);
            if (exit_on_drop) return 0;
            dropped(&ev, want_open, wait);
            break;
        case WIN_EV_DRAG_END:
            printf("dnd %s END op=%d m=%02x\n", name, ev.down, ev.mods);
            break;
        case WIN_EV_CHAR:
            if (ev.ch == 'p') peek(last_serial);
            break;
        case WIN_EV_CLOSE:
            win_close(id);
            break;
        }
    }
    printf("dnd %s gone\n", name);
    return 0;
}
