/* Device firmware that is not part of MeoOS (docs/drivers/firmware.md): the user downloads a file and installs it under
 * FIRMWARE_DIR, and a driver reads it from there. Every driver asks through firmware_load(), which also remembers
 * what was asked for, so that Software and `pkg firmware` can say which file a device is missing. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FIRMWARE_DIR      "/data/firmware"
#define FIRMWARE_NAME_MAX 96                    /* a name below FIRMWARE_DIR, the final 0 included */
#define FIRMWARE_MAX_FILE (8u * 1024 * 1024)    /* the largest file that is installed */
#define FIRMWARE_PROC_SIZE 2560

struct firmware_request {
    const char *driver;         /* the driver's name, as /proc/hardware has it */
    const char *device;         /* what the device is called: "Wi-Fi card" */
    const char *name;           /* below FIRMWARE_DIR: "brcm/brcmfmac43602-pcie.bin" */
    bool        optional;       /* the device works without it: never asked of the user */
};

/* A name below FIRMWARE_DIR: at most three parts of [A-Za-z0-9._,+-], none starting with '.', not ending ".new".
 * Pure (lib/firmware_name.c). */
bool firmware_name_ok(const char *name);

/* The file of the request: *out (kmalloc_owner(*len, owner)) and *len. VE_NOENT: not installed; VE_ACCES: the file
 * is not root's or others may write it; VE_INVAL: bad name, empty or larger than max; VE_NOMEM; VE_IO. */
int firmware_load(const struct firmware_request *r, size_t max, int owner, uint8_t **out, size_t *len);

/* Keep data as FIRMWARE_DIR/name, all of it or nothing; and take it away again. 0 or VE_*. The caller has checked
 * that it may: these only check the name. */
int firmware_save(const char *name, const void *data, size_t len);
int firmware_delete(const char *name);

/* The word for the device that asked for `name`, loaded or not (a wrong file can be replaced), NULL: nobody did.
 * For the consent dialog. */
const char *firmware_wanted(const char *name);

/* The largest file of that name the drivers that asked for it take, FIRMWARE_MAX_FILE if none did. */
size_t firmware_limit(const char *name);

/* /proc/firmware: "<state> <driver> <name> <device>", state: missing, optional, loaded or added */
int firmware_proc(char *b, int max);
