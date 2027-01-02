/* The firewall for System Settings: what its Firewall page shows, and the changes it makes (include/netapi.h,
 * docs/network/firewall.md). Only that app may call; a change of the rules needs an administrator's consent. */
#include "firewall.h"
#include "fw.h"
#include "netapi.h"
#include "proc.h"
#include "sandbox.h"
#include "session.h"

enum { E_IO = 5, E_NOMEM = 12, E_ACCES = 13, E_FAULT = 14, E_INVAL = 22 };

static bool is_settings(const struct proc *p) { return p->is_system && !strcmp(p->app_id, SBX_APP_SETTINGS); }

static void rule_out(const struct fw_rule *r, struct c3_fw_rule *out)
{
    *out = (struct c3_fw_rule){ .allow = r->allow, .proto = r->proto, .from = r->from, .bits = r->bits, .port = r->port,
                                .addr = r->addr };
    strlcpy(out->name, r->name, sizeof(out->name));
}

static long sys_fw_get(struct proc *p, const uint64_t *a)
{
    if (!is_settings(p)) return -E_ACCES;
    struct fw_status *s = kmalloc(sizeof(*s));
    struct c3_fw_view *v = kmalloc(sizeof(*v));
    long r = -E_NOMEM;
    if (s && v) {
        fw_edit_begin();                    /* loads the rule file first if that had failed */
        fw_snapshot(s);
        fw_edit_end();
    }
    if (s && v && !s->unread) {             /* never show the defaults as if they were the stored rules */
        memset(v, 0, sizeof(*v));
        v->config.enabled = s->config.enabled;
        v->config.nrules = s->config.nrules;
        for (int i = 0; i < s->config.nrules; i++) rule_out(&s->config.rules[i], &v->config.rules[i]);
        v->dropped = s->dropped;
        for (int i = 0; i < FW_MAX_OPENINGS; i++) {
            const struct fw_opening *o = &s->open[i];
            if (!o->name[0] || v->nports == C3_FW_PORTS) continue;
            struct c3_fw_port *out = &v->ports[v->nports++];
            strlcpy(out->name, o->name, sizeof(out->name));
            out->port = o->port;
            out->proto = o->proto;
            out->any_source = o->any_source;
            out->app = !fw_is_service(o->name);
        }
        r = copy_to_user(p, a[0], v, sizeof(*v)) ? -E_FAULT : 0;
    }
    kfree(s);
    kfree(v);
    return r;
}

/* A rule is good if it is what its own words mean: the same checks as for the command and the file */
static bool rule_in(const struct c3_fw_rule *in, struct fw_rule *out)
{
    if (in->from > FW_FROM_NET || in->bits > 32 || in->name[sizeof(in->name) - 1]) return false;
    struct fw_rule r = { .allow = in->allow != 0, .proto = in->proto, .from = in->from, .port = in->port };
    if (in->from == FW_FROM_NET) {
        r.bits = in->bits;
        r.addr = in->bits ? in->addr & 0xFFFFFFFFu << (32 - in->bits) : 0;
    }
    strlcpy(r.name, in->name, sizeof(r.name));
    char text[FW_RULE_TEXT_MAX];
    const char *word[8];
    int n = 0;
    fw_rule_format(&r, text, sizeof(text));
    for (char *c = text; *c && n < 8; ) {
        word[n++] = c;
        while (*c && *c != ' ') c++;
        if (*c) *c++ = 0;
    }
    return fw_rule_parse(n, word, out) && !memcmp(out, &r, sizeof(r));
}

static long sys_fw_set(struct proc *p, const uint64_t *a)
{
    if (!is_settings(p)) return -E_ACCES;
    struct c3_fw_config *in = kmalloc(sizeof(*in));
    struct fw_status *s = kmalloc(sizeof(*s));
    long r = -E_NOMEM;
    if (in && s) r = copy_from_user(p, in, a[0], sizeof(*in)) ? -E_FAULT : in->nrules > FW_MAX_RULES ? -E_INVAL : 0;
    if (!r && !session_admin_use("firewall", "rules")) r = -E_ACCES;
    if (!r) {
        fw_edit_begin();
        fw_snapshot(s);                     /* the limit and the stored yeses of apps stay */
        s->config.enabled = in->enabled != 0;
        s->config.nrules = in->nrules;
        for (int i = 0; i < in->nrules && !r; i++)
            if (!rule_in(&in->rules[i], &s->config.rules[i])) r = -E_INVAL;
        if (!r && fw_apply(&s->config)) r = -E_IO;
        fw_edit_end();
    }
    kfree(in);
    kfree(s);
    return r;
}

/* Closing what an app may be reached on only takes rights away: no administrator is asked */
static long sys_fw_revoke(struct proc *p, const uint64_t *a)
{
    char app[FW_NAME_MAX];
    if (!is_settings(p)) return -E_ACCES;
    long n = strncpy_from_user(p, app, a[0], sizeof(app));
    if (n < 0) return n;
    struct fw_status *s = kmalloc(sizeof(*s));
    if (!s) return -E_NOMEM;
    fw_edit_begin();
    fw_app_cut(app, -1);
    fw_snapshot(s);
    int kept = 0;
    for (int i = 0; i < s->config.ngrants; i++)
        if (strcmp(s->config.grants[i].app, app)) s->config.grants[kept++] = s->config.grants[i];
    bool changed = kept != s->config.ngrants;
    s->config.ngrants = (uint8_t)kept;
    long r = changed && fw_apply(&s->config) ? -E_IO : 0;
    fw_edit_end();
    kfree(s);
    return r;
}

SYSCALL(C3_fw_get, PERM_NONE, sys_fw_get);
SYSCALL(C3_fw_set, PERM_NONE, sys_fw_set);
SYSCALL(C3_fw_revoke, PERM_NONE, sys_fw_revoke);
