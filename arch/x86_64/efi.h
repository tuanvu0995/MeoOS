/* The declarations of the UEFI interface that the stage uses (efi.c, efi_log.c); names follow the UEFI
 * specification. */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define EFIAPI __attribute__((ms_abi))
typedef uint64_t efi_status;
typedef void *efi_handle;
#define EFI_ERROR(s)        ((int64_t)(s) < 0)
#define EFI_BUFFER_TOO_SMALL (0x8000000000000000ull | 5)

struct efi_guid { uint32_t a; uint16_t b, c; uint8_t d[8]; };
struct efi_table_header { uint64_t signature; uint32_t revision, size, crc, reserved; };

struct efi_text_out {
    void *reset;
    efi_status (EFIAPI *output_string)(struct efi_text_out *, const uint16_t *);
    void *test_string, *query_mode, *set_mode, *set_attribute;
    efi_status (EFIAPI *clear_screen)(struct efi_text_out *);
};

struct efi_key { uint16_t scan, unicode; };
struct efi_text_in {
    efi_status (EFIAPI *reset)(struct efi_text_in *, bool extended);
    efi_status (EFIAPI *read_key_stroke)(struct efi_text_in *, struct efi_key *);
};

struct efi_mem_desc { uint32_t type, pad; uint64_t phys, virt, pages, attr; };
enum { EFI_LOADER_CODE = 1, EFI_LOADER_DATA, EFI_BS_CODE, EFI_BS_DATA, EFI_CONVENTIONAL = 7, EFI_ACPI_RECLAIM = 9,
       EFI_ACPI_NVS = 10, EFI_MMIO = 11, EFI_MMIO_PORTS = 12 };
enum { ALLOCATE_ANY, ALLOCATE_MAX_ADDRESS };
enum { BY_PROTOCOL = 2 };

struct efi_boot_services {
    struct efi_table_header hdr;
    void *raise_tpl, *restore_tpl;
    efi_status (EFIAPI *allocate_pages)(int type, int mem_type, uint64_t pages, uint64_t *addr);
    void *free_pages;
    efi_status (EFIAPI *get_memory_map)(uint64_t *size, void *map, uint64_t *key, uint64_t *desc_size, uint32_t *desc_ver);
    void *allocate_pool;
    efi_status (EFIAPI *free_pool)(void *);
    void *event[6], *install_protocol, *reinstall_protocol, *uninstall_protocol;
    efi_status (EFIAPI *handle_protocol)(efi_handle, const struct efi_guid *, void **);
    void *reserved, *register_notify, *locate_handle;
    efi_status (EFIAPI *locate_device_path)(const struct efi_guid *, void **path, efi_handle *);
    void *install_config_table, *load_image, *start_image, *exit, *unload_image;
    efi_status (EFIAPI *exit_boot_services)(efi_handle, uint64_t key);
    void *next_count;
    efi_status (EFIAPI *stall)(uint64_t microseconds);
    efi_status (EFIAPI *set_watchdog_timer)(uint64_t timeout, uint64_t code, uint64_t size, const uint16_t *data);
    void *connect, *disconnect, *open_protocol, *close_protocol, *open_info, *protocols_per_handle;
    efi_status (EFIAPI *locate_handle_buffer)(int type, const struct efi_guid *, void *key, uint64_t *n, efi_handle **);
    efi_status (EFIAPI *locate_protocol)(const struct efi_guid *, void *reg, void **);
};

struct efi_config_table { struct efi_guid guid; void *table; };

struct efi_system_table {
    struct efi_table_header hdr;
    uint16_t *vendor; uint32_t revision;
    efi_handle con_in_handle; struct efi_text_in *con_in;
    efi_handle con_out_handle; struct efi_text_out *con_out;
    efi_handle stderr_handle; void *std_err;
    void *runtime;
    struct efi_boot_services *boot;
    uint64_t nconfig;
    struct efi_config_table *config;
};

/* ---- the log files of the stage (efi_log.c) ---- */
struct efi_file;
struct efi_log {
    void *area;                         /* this boot's log in RAM (include/bootlog.h), or NULL */
    struct efi_file *root;              /* the partition the image was read from, or NULL */
};
void efi_log_start(struct efi_boot_services *bs, efi_handle device, struct efi_log *log);
void efi_log_line(struct efi_log *log, const char *text, const char *hex_label, uint64_t value);
