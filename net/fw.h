/* Private to net/: the live firewall (net/firewall.c) as the command (net/fw_cmd.c) sees it. */
#pragma once
#include "fw_core.h"

struct fw_status {
    struct fw_config config;
    struct fw_opening open[FW_MAX_OPENINGS];
    uint32_t dropped;                /* new connections and datagrams addressed to this machine that were refused */
    uint32_t over_limit;             /* connections closed by the per-source limit */
    bool unread;                     /* no memory to read the rule file: the rules in use may lack its own */
};

/* A change is: fw_edit_begin, fw_snapshot, change the copy, fw_apply, fw_edit_end. When the rule file could not
 * be read for lack of memory, fw_edit_begin reads it first; while that fails, fw_apply saves nothing. */
void fw_edit_begin(void);
void fw_edit_end(void);
void fw_snapshot(struct fw_status *out);
int  fw_apply(const struct fw_config *c);    /* save, then make it live: 0, or -1 and nothing changed */
int  fw_reload(void);                        /* read the file again (inside an edit): 0, or -1, no memory */

/* The port of an app (net/fw_apps.c): open while the task (pid, serial) lives and, once it has listened, while
 * something listens. False: too many open ports. */
bool fw_app_open(const char *app, uint16_t uid, uint8_t proto, uint16_t port, bool any_source, int pid, uint32_t serial);
void fw_app_close(const char *app, uint16_t uid, uint8_t proto, uint16_t port);
/* The yes was taken back: close every port of the app, let nothing more reach its sockets and end its
 * connections */
void fw_app_cut(const char *app, int uid);                              /* uid -1: of every user */
/* Does a socket that is not this app's receive on the port already, or a service? */
bool fw_port_held(const char *app, uint16_t uid, uint8_t proto, uint16_t port);
void fw_apps_init(void) __attribute__((weak));                        /* only where apps are processes */
