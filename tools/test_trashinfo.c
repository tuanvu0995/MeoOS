/* Host test for the put side of the Trash (lib/trashinfo.c). Run by tools/test-trash.sh. */
#include <stdio.h>
#include <string.h>
#include "trashinfo.h"

static int fails, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

/* The limits of the VFS today (VNAME_MAX - 1, VPATH_MAX - 1); the functions take them as arguments. */
enum { NAME_MAX_ = 255, PATH_MAX_ = 1023 };
#define STORED_MAX (NAME_MAX_ - (sizeof(TRASH_INFO_SUFFIX) - 1))

static const char *stored(const char *name, int attempt, size_t name_max)
{
    static char buf[300];
    return trash_stored_name(name, attempt, name_max, buf, sizeof(buf)) < 0 ? NULL : buf;
}

int main(void)
{
    char buf[512], small[8];

    /* percent-encoding */
    CHECK(trash_encode_path("/home/u/a-b_c.d~e/F9", buf, sizeof(buf)) == 20 && !strcmp(buf, "/home/u/a-b_c.d~e/F9"));
    CHECK(trash_encode_path("/a b/100%#?&=+", buf, sizeof(buf)) > 0 && !strcmp(buf, "/a%20b/100%25%23%3F%26%3D%2B"));
    /* test data in Vietnamese: "/tài liệu" must become UTF-8 bytes in %XX form */
    CHECK(trash_encode_path("/t\xc3\xa0i li\xe1\xbb\x87u", buf, sizeof(buf)) > 0);
    CHECK(!strcmp(buf, "/t%C3%A0i%20li%E1%BB%87u"));
    /* a newline cannot break the file */
    CHECK(trash_encode_path("/a\nb", buf, sizeof(buf)) > 0 && !strcmp(buf, "/a%0Ab"));
    CHECK(trash_encode_path("/abcdefgh", small, sizeof(small)) == -1);                     /* needs 10 bytes */
    CHECK(trash_encode_path("/abcdef", small, sizeof(small)) == 7);                        /* exactly fits */
    CHECK(trash_encode_path("/ab c", small, sizeof(small)) == 7 && !strcmp(small, "/ab%20c"));
    CHECK(trash_encode_path("/abc d", small, sizeof(small)) == -1);                        /* never half an escape */
    CHECK(trash_encode_path("/a", buf, 0) == -1);

    /* info file text */
    struct datetime d = { 2026, 12, 24, 9, 4, 58, 0 };
    CHECK(trash_info_text("/home/u/my file.txt", &d, buf, sizeof(buf)) == 73);
    CHECK(!strcmp(buf, "[Trash Info]\nPath=/home/u/my%20file.txt\nDeletionDate=2026-12-24T09:04:58\n"));
    struct datetime unset = { 1970, 1, 1, 0, 0, 0, 4 };
    CHECK(trash_info_text("docs/a", &unset, buf, sizeof(buf)) > 0);
    CHECK(!strcmp(buf, "[Trash Info]\nPath=docs/a\nDeletionDate=1970-01-01T00:00:00\n"));
    CHECK(trash_info_text("", &d, buf, sizeof(buf)) == -1);
    CHECK(trash_info_text("/home/u/my file.txt", &d, buf, 73) == -1);                      /* one byte short */

    /* stored names */
    CHECK(!strcmp(stored("report.txt", 1, STORED_MAX), "report.txt"));
    CHECK(!strcmp(stored("report.txt", 2, STORED_MAX), "report.txt.2"));
    CHECK(!strcmp(stored("report.txt", 999, STORED_MAX), "report.txt.999"));
    CHECK(!stored("report.txt", 0, STORED_MAX) && !stored("report.txt", 1000, STORED_MAX));
    CHECK(!stored("", 1, STORED_MAX) && !stored("a/b", 1, STORED_MAX));
    char longname[NAME_MAX_ + 1];
    memset(longname, 'x', NAME_MAX_);
    longname[NAME_MAX_] = 0;
    const char *s = stored(longname, 1, STORED_MAX);
    /* cut to leave room for .trashinfo */
    CHECK(s && strlen(s) == STORED_MAX);
    s = stored(longname, 12, STORED_MAX);
    CHECK(s && strlen(s) == STORED_MAX && !strcmp(s + STORED_MAX - 3, ".12") && s[STORED_MAX - 4] == 'x');
    /* never cut inside a character: 3-byte characters, limit in the middle of the third one */
    CHECK(!strcmp(stored("\xe1\xbb\x87\xe1\xbb\x87\xe1\xbb\x87", 1, 8), "\xe1\xbb\x87\xe1\xbb\x87"));
    CHECK(!strcmp(stored("\xe1\xbb\x87\xe1\xbb\x87\xe1\xbb\x87", 2, 8), "\xe1\xbb\x87\xe1\xbb\x87.2"));
    CHECK(!strcmp(stored("ab\xe1\xbb\x87", 3, 6), "ab.3"));
    /* not even one character fits */
    CHECK(!stored("\xe1\xbb\x87", 1, 2));
    /* no room beside the suffix */
    CHECK(!stored("abc", 2, 2));
    CHECK(trash_stored_name("abcdefgh", 1, STORED_MAX, small, sizeof(small)) == -1);

    /* which directory */
    CHECK(trash_dir("/", "/home/u", true, 1000, buf, sizeof(buf)) == 14 && !strcmp(buf, "/home/u/.trash"));
    CHECK(trash_dir("/", "/root", true, 0, buf, sizeof(buf)) > 0 && !strcmp(buf, "/root/.trash"));
    CHECK(trash_dir("/mnt/usb", "/home/u", false, 1000, buf, sizeof(buf)) > 0 && !strcmp(buf, "/mnt/usb/.Trash-1000"));
    /* home on another volume */
    CHECK(trash_dir("/", "/home/u", false, 0, buf, sizeof(buf)) > 0 && !strcmp(buf, "/.Trash-0"));
    CHECK(trash_dir("/mnt/usb", "/home/u", false, 1000, small, sizeof(small)) == -1);
    CHECK(trash_dir("mnt", "home", false, 1, buf, sizeof(buf)) == -1);

    /* what is recorded */
    CHECK(!strcmp(trash_recorded_path("/home/u/a/b", "/", true), "/home/u/a/b"));
    CHECK(!strcmp(trash_recorded_path("/mnt/usb/a/b", "/mnt/usb", false), "a/b"));
    CHECK(!strcmp(trash_recorded_path("/etc/x", "/", false), "etc/x"));
    /* not on that volume: unchanged */
    CHECK(!strcmp(trash_recorded_path("/mnt/usbx/a", "/mnt/usb", false), "/mnt/usbx/a"));

    /* refusals */
    CHECK(trash_refused("/", "/", "/home/u"));
    CHECK(trash_refused("/mnt/usb", "/mnt/usb", "/home/u"));                               /* a mount point */
    CHECK(trash_refused("/home/u", "/", "/home/u") && trash_refused("/home", "/", "/home/u"));
    CHECK(trash_refused("/home/u/.trash", "/", "/home/u"));
    CHECK(trash_refused("/home/u/.trash/files/a", "/", "/home/u"));
    CHECK(trash_refused("/mnt/usb/.Trash-1000", "/mnt/usb", "/home/u"));
    CHECK(trash_refused("/mnt/usb/.Trash-7/files/a", "/mnt/usb", "/home/u"));              /* another user's, too */
    CHECK(trash_refused("/mnt/usb/.Trash/1000/files/a", "/mnt/usb", "/home/u"));
    CHECK(trash_refused("relative", "/", "/home/u"));
    CHECK(!trash_refused("/home/u/a.txt", "/", "/home/u"));
    CHECK(!trash_refused("/home/u/.trashcan", "/", "/home/u"));                            /* only the exact name */
    /* the names of trash folders anywhere: another user's trash, and a folder of one's own with such a name */
    CHECK(trash_refused("/home/bob/.trash/files/x", "/", "/home/u"));
    CHECK(trash_refused("/home/bob/.trash", "/", "/home/u"));
    CHECK(trash_refused("/home/u/work/.trash/a", "/", "/home/u"));
    CHECK(trash_refused("/home/u/docs/.trash", "/", "/home/u"));
    CHECK(trash_refused("/mnt/usb/.Trash-1000/files/x", "/", "/home/u"));                  /* whatever the volume is */
    CHECK(trash_refused("/mnt/usb/a/.Trash-1000", "/mnt/usb", "/home/u"));
    CHECK(trash_refused("/mnt/usb/a/.Trash-7/files/x", "/mnt/usb", "/home/u"));
    CHECK(!trash_refused("/mnt/usb/a/.Trash", "/mnt/usb", "/home/u"));                     /* the shared one: only at the top */
    CHECK(!trash_refused("/home/u/work/.trash.bak", "/", "/home/u"));
    CHECK(!trash_refused("/home/u/work/x.trash", "/", "/home/u"));
    /* a prefix is not a parent */
    CHECK(!trash_refused("/home/user2", "/", "/home/u"));
    CHECK(!trash_refused("/mnt/usb/.Trashcan.txt", "/mnt/usb", "/home/u"));
    CHECK(!trash_refused("/mnt/usb/photo.jpg", "/mnt/usb", "/home/u"));
    CHECK(!trash_refused("/root/x", "/", "/root"));

    /* the longest info path the kernel builds stays inside the path limit for a home of the usual shape */
    CHECK(trash_dir("/", "/home/abcdefghijklmnopqrstuvw", true, 1, buf, sizeof(buf)) == 36);
    CHECK(36 + 1 + sizeof(TRASH_INFO_DIR) - 1 + 1 + NAME_MAX_ <= PATH_MAX_);

    printf("trashinfo: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
