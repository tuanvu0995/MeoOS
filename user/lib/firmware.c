/* The firmware calls (include/c3os_syscall.h) for system programs. `why` gets the kernel's reason for a refusal. */
#include "c3os.h"
#include "c3sys.h"
#include "c3os_syscall.h"

int c3_firmware_install(const char *path, const char *name, char *why, int max)
{
    return (int)SC4(C3_firmware_install, path, name, why, max);
}
int c3_firmware_remove(const char *name, char *why, int max) { return (int)SC3(C3_firmware_remove, name, why, max); }
