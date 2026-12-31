/* The driver module calls (include/c3os_syscall.h) for system programs, and where drivers are offered.
 * `why` gets the kernel's reason for a refusal. */
#include "c3os.h"
#include "c3sys.h"
#include "c3os_syscall.h"

int c3_driver_install(const char *path, const char *repo, char *why, int max)
{
    return (int)SC4(C3_driver_install, path, why, max, repo);
}
int c3_driver_remove(const char *name, char *why, int max) { return (int)SC3(C3_driver_remove, name, why, max); }

#include "driver_repo.inc"      /* made by tools/c3pkg/c3pkg.mk */
