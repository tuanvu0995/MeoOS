/* The port of an app (docs/network/firewall.md, "Ports of apps"): the system calls with which an app asks, the check of
 * what it may be given, and the taking back when the user or the installer withdraws "net-listen".
 * */
#include "firewall.h"
#include "appid.h"
#include "fw.h"
#include "fw_ask.h"
#include "signal.h"
#include "proc.h"
#include "sandbox.h"
#include "sshd_auth.h"
#include "lwip/opt.h"              /* net_rand() (lwipopts.h) */

enum { E_PERM = 1, E_INTR = 4, E_IO = 5, E_ACCES = 13, E_INVAL = 22, E_NOSPC = 28, E_ADDRINUSE = 98 };

/* Who may be reached from beyond the local network: the system and packages signed by the vendor. Third-party
 * apps get the local network only. */
static bool may_open_to_any(int app) { return app == SBX_APP_SYSTEM || sbx_core_origin(app) >= APP_ORIGIN_FIRST_PARTY; }

/* What the user answered, and whose question is open (net/fw_ask.h). Changed inside an edit only. */
static struct fw_asks asks;

/* Inside an edit: is the stored yes there? With 'add', store it. 0, or a negative errno */
static int stored(const struct fw_grant *g, bool add)
{
    struct fw_status *s = kmalloc(sizeof(*s));
    if (!s) return -E_IO;
    int r = 0;
    fw_snapshot(s);
    if (fw_grant_find(&s->config, g->app, g->uid, g->port, g->proto, g->any_source) < 0) {
        if (!add) r = -E_ACCES;
        else if (!fw_grant_add(&s->config, g)) r = -E_NOSPC;
        else if (fw_apply(&s->config)) r = -E_IO;
    }
    kfree(s);
    return r;
}

/* Open the port, asking first unless the user already said yes to exactly this. The check of the permission and
 * the opening happen in one edit, so that a permission switched off meanwhile cannot leave the port open. */
static int allow(struct proc *p, int app, const struct fw_grant *g)
{
    bool asked = false;
    for (;;) {
        fw_edit_begin();
        bool system = app == SBX_APP_SYSTEM;
        bool yes = system || (sbx_check(app, g->uid, SBX_NET_LISTEN) == SBX_ALLOW && !stored(g, false));
        int r = yes ? 0 : -E_ACCES;
        /* what was checked before the question may have changed while it was on the screen */
        if (yes && g->any_source && !may_open_to_any(app)) { yes = false; asked = true; r = -E_PERM; }
        if (yes && fw_port_held(g->app, g->uid, g->proto, g->port)) r = -E_ADDRINUSE;
        else if (yes && !fw_app_open(g->app, g->uid, g->proto, g->port, g->any_source, p->pid, tasks[p->pid].serial)) r = -E_NOSPC;
        /* looked at again each time round: a no to the question that was open counts for this one */
        enum fw_turn turn = FW_TURN_REFUSED;
        if (!yes && !asked) turn = fw_ask_begin(&asks, g, ticks, current_task->id, current_task->serial, task_alive);
        fw_edit_end();
        if (yes || asked) return r;
        if (turn == FW_TURN_REFUSED) return -E_ACCES;
        if (turn == FW_TURN_WAIT) {
            if (task_kill_pending() || signal_pending()) return -E_INTR;
            task_sleep(100);
            continue;
        }
        asked = true;
        /* the prompt names the port and who may connect: values the kernel holds, never the app's words */
        int answer = sbx_ask_port(app, g->uid, SBX_PORT_DETAIL(g->port, g->proto, g->any_source));
        fw_edit_begin();
        r = -E_ACCES;
        if (answer == SBX_ALLOW && sbx_check(app, g->uid, SBX_NET_LISTEN) == SBX_ALLOW) r = stored(g, true);
        /* the turn ends after the yes is stored, so that a waiting thread sees it */
        fw_ask_end(&asks, g, answer == SBX_ALLOW ? FW_ASK_YES : answer == SBX_DENY ? FW_ASK_NO : FW_ASK_NONE, ticks);
        fw_edit_end();
        if (r) return r;
    }
}

/* A port for an app that does not care which: the one the user opened for it before, if it is free, so that
 * nobody is asked again; else any free one. 0: none found. */
static uint16_t free_port(const struct fw_grant *g)
{
    enum { FIRST = 49152, TRIES = 64 };
    uint16_t port = 0;
    struct fw_status *s = kmalloc(sizeof(*s));
    if (!s) return 0;
    fw_snapshot(s);
    for (int i = 0; i < s->config.ngrants && !port; i++) {
        const struct fw_grant *old = &s->config.grants[i];
        if (old->uid == g->uid && old->proto == g->proto && (old->any_source || !g->any_source) &&
            !strcmp(old->app, g->app) && !fw_port_held(g->app, g->uid, g->proto, old->port)) port = old->port;
    }
    kfree(s);
    for (int i = 0; i < TRIES && !port; i++) {
        uint16_t p = (uint16_t)(FIRST + net_rand() % (65536 - FIRST));
        if (!fw_port_held(g->app, g->uid, g->proto, p)) port = p;
    }
    return port;
}

static long sys_fw_allow(struct proc *p, const uint64_t *a)
{
    uint64_t port = a[0], proto = a[1], scope = a[2];
    if (port > 65535 || (proto != FW_PROTO_TCP && proto != FW_PROTO_UDP) || scope > FW_SCOPE_ANY) return -E_INVAL;
    if (proc_no_net(p) || p->restrict_level) return -E_ACCES;          /* no question is ever shown for these */
    int app = sbx_current();
    /* an id the rule file cannot hold (a loose program's, say) is refused before anybody is asked */
    if (app == SBX_APP_NONE || !app_id_ok(p->app_id)) return -E_ACCES;
    struct fw_grant g = { .uid = current_task->uid, .port = (uint16_t)port, .proto = (uint8_t)proto,
                          .any_source = scope == FW_SCOPE_ANY };
    strlcpy(g.app, p->app_id, sizeof(g.app));
    /* a name that rules use for a service must stay that service's */
    if (!strcmp(g.app, "sshd") || !strcmp(g.app, "httpd")) return -E_ACCES;
    if (app != SBX_APP_SYSTEM) {
        if (g.any_source && !may_open_to_any(app)) return -E_PERM;
        /* the ports of the system's services are not for a third party to take */
        if (port && sbx_core_origin(app) < APP_ORIGIN_FIRST_PARTY && (port < 1024 || port == sshd_cfg.port)) return -E_PERM;
    }
    /* said before anybody is asked, and without saying who has it */
    if (!g.port && !(g.port = free_port(&g))) return -E_ADDRINUSE;
    if (fw_port_held(g.app, g.uid, g.proto, g.port)) return -E_ADDRINUSE;
    int r = allow(p, app, &g);
    return r ? r : g.port;
}

static long sys_fw_close(struct proc *p, const uint64_t *a)
{
    if (!a[0] || a[0] > 65535) return -E_INVAL;
    fw_app_close(p->app_id, current_task->uid, (uint8_t)a[1], (uint16_t)a[0]);
    return 0;
}

/* The user switched "Incoming Connections" off, or the app was removed: close its ports and forget the yes */
static void permission_changed(const char *id, int uid, int perm, bool allowed)
{
    (void)allowed;                      /* changes may arrive out of order: ask for the standing */
    if (perm != SBX_NET_LISTEN) return;
    fw_edit_begin();
    fw_ask_forget(&asks, id, (uint16_t)uid);
    if (sbx_query(id, uid, perm) == SBX_ALLOW) { fw_edit_end(); return; }
    fw_app_cut(id, uid);
    struct fw_status *s = kmalloc(sizeof(*s));
    if (s) {
        fw_snapshot(s);
        int before = s->config.ngrants;
        fw_grant_drop(&s->config, id, (uint16_t)uid);
        if (s->config.ngrants != before && fw_apply(&s->config)) kprintf("[firewall] cannot save the rules\n");
        kfree(s);
    }
    fw_edit_end();
}

void fw_apps_init(void)
{
    if (sbx_on_change(permission_changed)) kprintf("[firewall] the sandbox takes no listener: ports stay open\n");
}

/* PERM_NONE: the question this call shows is its own, and it names the port */
SYSCALL(C3_fw_allow, PERM_NONE, sys_fw_allow);
SYSCALL(C3_fw_close, PERM_NONE, sys_fw_close);
