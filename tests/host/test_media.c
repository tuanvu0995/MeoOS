/* Host-side tests of the table of what plays (gui/media_core.c): what a hostile app can send, and the rules of
 * docs/ui/media-controls.md. Run with tools/media-test.sh (needs only the build machine's C compiler). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "media_core.h"

static int failed, checks;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static bool dead[64];
static bool alive(int pid, uint32_t serial) { (void)serial; return !dead[pid]; }

static struct media_table table;
static struct media_info info;

static struct media_info *song(const char *title, int state)
{
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    info.state = (uint8_t)state;
    info.buttons = MEDIA_ALL_BUTTONS;
    strncpy(info.title, title, MEDIA_TITLE_MAX - 1);
    strcpy(info.artist, "Artist");
    return &info;
}

static void reset(void)
{
    memset(&table, 0, sizeof(table));
    memset(dead, 0, sizeof(dead));
}

/* Publishes for task `pid` of user 1000, a second after the call before: never too often */
static int publish(int pid, const char *title, int state)
{
    static uint64_t now;
    now += 1000;
    return media_core_publish(&table, pid, 100u + (uint32_t)pid, 1000, song(title, state), now, alive);
}

static const char *shown(int uid)
{
    int i = media_core_current(&table, uid, alive);
    return i < 0 ? "" : table.entry[i].info.title;
}

/* Is every field ended, and valid UTF-8 without control characters? */
static bool clean(const char *field, int size)
{
    const unsigned char *p = (const unsigned char *)field;
    int i = 0;
    while (i < size && p[i]) {
        int n = p[i] < 0x80 ? 1 : (p[i] & 0xE0) == 0xC0 ? 2 : (p[i] & 0xF0) == 0xE0 ? 3 : (p[i] & 0xF8) == 0xF0 ? 4 : 0;
        if (!n || i + n > size) return false;
        for (int k = 1; k < n; k++) if ((p[i + k] & 0xC0) != 0x80) return false;
        if (p[i] < 0x20 || p[i] == 0x7F) return false;
        i += n;
    }
    return i < size;
}

static void test_texts(void)
{
    struct media_info m;
    memset(&m, 0, sizeof(m));
    memset(m.title, 'a', sizeof(m.title));                  /* no end at all */
    memset(m.artist, 0xC3, sizeof(m.artist));               /* only first bytes of characters */
    media_core_sanitize(&m);
    CHECK(clean(m.title, MEDIA_TITLE_MAX) && strlen(m.title) == MEDIA_TITLE_MAX - 1);
    CHECK(clean(m.artist, MEDIA_ARTIST_MAX));

    /* a character that straddles the end of the field goes whole */
    memset(&m, 0, sizeof(m));
    memset(m.title, 'a', MEDIA_TITLE_MAX - 2);
    m.title[MEDIA_TITLE_MAX - 2] = (char)0xE2;
    m.title[MEDIA_TITLE_MAX - 1] = (char)0x80;
    media_core_sanitize(&m);
    CHECK(clean(m.title, MEDIA_TITLE_MAX) && strlen(m.title) == MEDIA_TITLE_MAX - 2);

    memset(&m, 0, sizeof(m));
    strcpy(m.title, "a\tb\nc\x1b[31m\x7f" "d\xc2\x9b" "e");     /* control characters, C1 as well */
    strcpy(m.artist, "x\xff\xc0\xaf\xed\xa0\x80\xf4\x90\x80\x80y \xc4\x90\xc3\xaam");
    media_core_sanitize(&m);
    CHECK(!strcmp(m.title, "a b c [31m d e"));
    CHECK(clean(m.artist, MEDIA_ARTIST_MAX) && m.artist[0] == 'x' && strstr(m.artist, "y \xc4\x90\xc3\xaam"));

    /* every byte value in every place: nothing is read or written outside the fields (run with sanitizers) */
    srand(1);
    for (int round = 0; round < 20000; round++) {
        for (int i = 0; i < MEDIA_TITLE_MAX; i++) m.title[i] = (char)(rand() & 0xFF);
        for (int i = 0; i < MEDIA_ARTIST_MAX; i++) m.artist[i] = (char)(rand() % 3 ? 0xE0 | (rand() & 0x1F) : rand());
        media_core_sanitize(&m);
        if (!clean(m.title, MEDIA_TITLE_MAX) || !clean(m.artist, MEDIA_ARTIST_MAX)) {
            CHECK(!"a random text came out unclean");
            break;
        }
    }
}

static void test_publish(void)
{
    reset();
    struct media_info *m = song("x", MEDIA_PLAYING);
    m->size = sizeof(*m) - 4;                               /* a cover of the wrong size */
    CHECK(media_core_publish(&table, 1, 101, 1000, m, 0, alive) == MEDIA_BAD);
    m->size = sizeof(*m) + 4;
    CHECK(media_core_publish(&table, 1, 101, 1000, m, 0, alive) == MEDIA_BAD);
    m = song("x", 3);
    CHECK(media_core_publish(&table, 1, 101, 1000, m, 0, alive) == MEDIA_BAD);
    m = song("x", MEDIA_PLAYING);
    m->buttons = 8;
    CHECK(media_core_publish(&table, 1, 101, 1000, m, 0, alive) == MEDIA_BAD);
    CHECK(media_core_current(&table, 1000, alive) == -1);

    /* the cover: pixels only, the top byte cleared; nothing without has_cover */
    m = song("x", MEDIA_PLAYING);
    m->cover[0] = 0xAABBCCDD;
    CHECK(media_core_publish(&table, 1, 101, 1000, m, 0, alive) >= 0);
    CHECK(table.entry[0].info.cover[0] == 0);
    m = song("x", MEDIA_PLAYING);
    m->has_cover = 7;
    m->cover[0] = 0xAABBCCDD;
    CHECK(media_core_publish(&table, 1, 101, 1000, m, 0, alive) >= 0);
    CHECK(table.entry[0].info.cover[0] == 0x00BBCCDD && table.entry[0].info.has_cover == 1);

    /* no more than 20 a second */
    reset();
    int taken = 0;
    for (int i = 0; i < 100; i++) taken += media_core_publish(&table, 1, 101, 1000, song("x", MEDIA_PLAYING), 5000, alive) >= 0;
    CHECK(taken == MEDIA_RATE);
    CHECK(media_core_publish(&table, 1, 101, 1000, song("x", MEDIA_PLAYING), 6000, alive) >= 0);
    /* a removal is never too often */
    for (int i = 0; i < 30; i++) media_core_publish(&table, 1, 101, 1000, song("x", MEDIA_PLAYING), 9000, alive);
    CHECK(media_core_publish(&table, 1, 101, 1000, song("", MEDIA_NONE), 9000, alive) == MEDIA_ENTRIES);
    CHECK(media_core_current(&table, 1000, alive) == -1);
}

static void test_two_apps(void)
{
    reset();
    publish(1, "one", MEDIA_PLAYING);
    publish(2, "two", MEDIA_PLAYING);
    CHECK(!strcmp(shown(1000), "two"));
    publish(1, "one again", MEDIA_PLAYING);                 /* a change of song is not a new start */
    CHECK(!strcmp(shown(1000), "two"));
    publish(2, "two", MEDIA_PAUSED);                        /* pausing keeps the place */
    CHECK(!strcmp(shown(1000), "two"));
    publish(1, "one", MEDIA_PAUSED);
    publish(1, "one", MEDIA_PLAYING);                       /* this one began to play last */
    CHECK(!strcmp(shown(1000), "one"));
    publish(1, "", MEDIA_NONE);
    CHECK(!strcmp(shown(1000), "two"));
    publish(3, "never played", MEDIA_PAUSED);
    CHECK(!strcmp(shown(1000), "two"));

    /* full: the paused one that began longest ago goes first, a playing one only when all play */
    reset();
    publish(1, "a", MEDIA_PLAYING);
    publish(2, "b", MEDIA_PLAYING);
    publish(2, "b", MEDIA_PAUSED);
    publish(3, "c", MEDIA_PLAYING);
    publish(4, "d", MEDIA_PLAYING);
    publish(5, "e", MEDIA_PLAYING);
    CHECK(media_core_take(&table, 2, 102) == -1 && media_core_take(&table, 1, 101) == 0);
    publish(6, "f", MEDIA_PLAYING);
    CHECK(media_core_take(&table, 1, 101) == -1);
}

static void test_commands(void)
{
    reset();
    publish(1, "one", MEDIA_PLAYING);
    int i = media_core_current(&table, 1000, alive);
    CHECK(media_core_take(&table, 1, 101) == 0);
    CHECK(media_core_command(&table, i, MEDIA_NEXT));
    CHECK(media_core_command(&table, i, MEDIA_PLAY_PAUSE));
    CHECK(!media_core_command(&table, i, 0) && !media_core_command(&table, i, 3) && !media_core_command(&table, i, 8));
    CHECK(!media_core_command(&table, -1, MEDIA_NEXT) && !media_core_command(&table, MEDIA_ENTRIES, MEDIA_NEXT));
    CHECK(media_core_take(&table, 1, 101) == MEDIA_NEXT);
    CHECK(media_core_take(&table, 1, 101) == MEDIA_PLAY_PAUSE);
    CHECK(media_core_take(&table, 1, 101) == 0);
    CHECK(media_core_take(&table, 1, 999) == -1);           /* the same task number, another task */

    int queued = 0;
    for (int k = 0; k < 100; k++) queued += media_core_command(&table, i, MEDIA_NEXT);
    CHECK(queued == MEDIA_QUEUE);                           /* an app that does not look holds nothing up */

    /* a button the app does not take */
    struct media_info *m = song("one", MEDIA_PLAYING);
    m->buttons = MEDIA_PLAY_PAUSE;
    media_core_publish(&table, 2, 102, 1000, m, 0, alive);
    i = media_core_current(&table, 1000, alive);
    CHECK(!media_core_command(&table, i, MEDIA_NEXT) && media_core_command(&table, i, MEDIA_PLAY_PAUSE));
}

static void test_leaving(void)
{
    /* an app that dies while its command waits: the entry and the command go, the next one is shown */
    reset();
    publish(1, "one", MEDIA_PLAYING);
    publish(2, "two", MEDIA_PLAYING);
    int i = media_core_current(&table, 1000, alive);
    CHECK(media_core_command(&table, i, MEDIA_NEXT));
    dead[2] = true;
    CHECK(!strcmp(shown(1000), "one"));                     /* at once, before anything cleans up */
    CHECK(media_core_reap(&table, 1000, alive));
    CHECK(!media_core_reap(&table, 1000, alive));
    CHECK(media_core_take(&table, 2, 102) == -1);
    /* a new task in the same place gets none of its commands */
    dead[2] = false;
    publish(2, "other", MEDIA_PLAYING);
    CHECK(media_core_take(&table, 2, 102) == 0);

    /* another user's entry is neither shown nor commanded */
    CHECK(media_core_current(&table, 1001, alive) == -1);
    CHECK(media_core_current(&table, 0, alive) == -1);

    /* log out: nothing is left */
    CHECK(media_core_reap(&table, -1, alive));
    CHECK(media_core_current(&table, 1000, alive) == -1 && media_core_take(&table, 1, 101) == -1);
}

int main(void)
{
    test_texts();
    test_publish();
    test_two_apps();
    test_commands();
    test_leaving();
    printf("media: %d checks, %d failed\n", checks, failed);
    return failed != 0;
}
