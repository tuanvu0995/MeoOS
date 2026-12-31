/* Test build only (tools/install-test.py): a command that says whether a disk can be installed onto and what would be lost.
 * It installs nothing and passes by no consent.
 *
 *   make ... EXTRA_SRCS=tools/install-test-hooks.c */
#include "kernel.h"
#include "c3os.h"
#include "disks.h"
#include "disk_service.h"
#include "disk_abi.h"

APP_DEFINE(installtest, "<disk number>", "test build: what installing onto this disk would erase", CMD_ROOT, 0)
{
    struct disk_info d;
    if (argc != 2 || disk_info_at((unsigned)(argv[1][0] - '0'), &d)) return USAGE;
    struct c3_install check;
    struct c3_disk_report *report = kmalloc(sizeof(*report));
    if (!report || disk_install_check(d.id, &check) || disk_install_report(d.id, report)) return 1;
    printf("install-check: refused %u found %u\n", (unsigned)check.refused, (unsigned)report->flags);
    printf("  first: %s\n  second: %s\n", report->warn[0], report->warn[1]);
    for (unsigned i = 0; i < report->nrows; i++) printf("  row: %s, %s\n", report->row[i].label, report->row[i].size);
    printf("install-check: end\n");
    return 0;
}
