/* The "firewall" command, with the words of ufw (docs/network/firewall.md). Root only. */
#include "fw.h"
#include "pkg.h"
#include "shell.h"

static void show(struct tty *t, const struct fw_status *s)
{
    const struct fw_config *c = &s->config;
    if (s->unread) tputs(t, "No memory to read the rule file: these are the rules in use\n");
    tprintf(t, "Status: %s\n", c->enabled ? "active" : "inactive");
    tputs(t, c->enabled ? "Default: deny incoming, allow outgoing\n" : "Everything is allowed\n");
    if (c->limit) tprintf(t, "Limit: %u connections per source and port\n", (unsigned)c->limit);
    else tputs(t, "Limit: none\n");
    tprintf(t, "Dropped: %u  Over limit: %u\n", (unsigned)s->dropped, (unsigned)s->over_limit);
    for (int i = 0; i < c->nrules; i++) {
        char text[FW_RULE_TEXT_MAX];
        fw_rule_format(&c->rules[i], text, sizeof(text));
        tprintf(t, "[%2d] %s\n", i + 1, text);
    }
    for (int i = 0; i < c->ngrants; i++) {
        const struct fw_grant *g = &c->grants[i];
        tprintf(t, "app: %s may open %u/%s to %s (user %u)\n", g->app, (unsigned)g->port,
                g->proto == FW_PROTO_TCP ? "tcp" : "udp", g->any_source ? "any" : "lan", (unsigned)g->uid);
    }
    for (int i = 0; i < FW_MAX_OPENINGS; i++) {
        const struct fw_opening *o = &s->open[i];
        if (o->name[0])
            tprintf(t, "open: %s %u/%s from %s\n", o->name, (unsigned)o->port, o->proto == FW_PROTO_TCP ? "tcp" : "udp",
                    o->any_source ? "any" : "lan");
    }
}

/* May a new rule name this? Only what can open a port here: a service or an installed app. Rules that are
 * stored already stay as they are (fw_rule_parse() takes any name), also when their app was removed. */
static bool known_name(const char *name)
{
    struct pkg_info info;
    return fw_is_service(name) || (pkg_info(name, &info) == PKG_OK && info.name[0]);
}

/* Change the copy as the words say: 0, a usage error (-2), or 1 with a message printed */
static int change(struct tty *t, struct fw_config *c, int argc, char **argv)
{
    const char *verb = argv[1];
    uint32_t v;
    if (argc == 2 && !strcmp(verb, "enable")) c->enabled = true;
    else if (argc == 2 && !strcmp(verb, "disable")) c->enabled = false;
    else if (argc == 3 && !strcmp(verb, "limit")) {
        if (!parse_u32(argv[2], &v) || v > FW_LIMIT_MAX) return -2;
        c->limit = (uint16_t)v;
    } else if (argc == 3 && !strcmp(verb, "revoke")) {
        int before = c->ngrants, kept = 0;
        for (int i = 0; i < c->ngrants; i++)
            if (strcmp(c->grants[i].app, argv[2])) c->grants[kept++] = c->grants[i];
        c->ngrants = (uint8_t)kept;
        fw_app_cut(argv[2], -1);
        if (kept == before) {
            tprintf(t, "firewall: no port of %s\n", argv[2]);
            return 1;
        }
    } else if (argc == 3 && !strcmp(verb, "delete")) {
        if (!parse_u32(argv[2], &v) || !v || v > c->nrules) {
            tprintf(t, "firewall: no rule %s\n", argv[2]);
            return 1;
        }
        memmove(&c->rules[v - 1], &c->rules[v], (c->nrules - v) * sizeof(c->rules[0]));
        c->nrules--;
    } else {
        struct fw_rule r;
        if (!fw_rule_typed(argc - 1, (const char *const *)argv + 1, &r)) return -2;
        if (r.name[0] && !known_name(r.name)) {
            tprintf(t, "firewall: Unknown service %s\n", r.name);
            return 1;
        }
        for (int i = 0; i < c->nrules; i++)
            if (!memcmp(&c->rules[i], &r, sizeof(r))) {
                tputs(t, "Rule already there\n");
                return 1;
            }
        if (c->nrules == FW_MAX_RULES) {
            tprintf(t, "firewall: no room for more than %d rules\n", FW_MAX_RULES);
            return 1;
        }
        c->rules[c->nrules++] = r;
    }
    return 0;
}

static int cmd_firewall(struct tty *t, int argc, char **argv)
{
    struct fw_status *s = kmalloc(sizeof(*s));
    if (!s) { tputs(t, "firewall: out of memory\n"); return 1; }
    int rc = 0;
    fw_edit_begin();
    if (argc == 2 && !strcmp(argv[1], "reload") && fw_reload()) {
        tputs(t, "firewall: out of memory, the rules were not read\n");
        rc = 1;
    }
    fw_snapshot(s);
    if (argc < 2 || (argc == 2 && (!strcmp(argv[1], "status") || !strcmp(argv[1], "reload")))) {
        show(t, s);
    } else {
        rc = change(t, &s->config, argc, argv);
        if (!rc && fw_apply(&s->config)) {
            tputs(t, "firewall: cannot save the rules\n");
            rc = 1;
        }
    }
    fw_edit_end();
    kfree(s);
    return rc;
}

const struct cmd firewall_cmds[] = {
    { "firewall", "[status|enable|disable|reload|allow|deny ...|delete <n>|revoke <app>|limit <n>]",
      "inbound firewall: e.g. firewall allow from lan to 8000/tcp", cmd_firewall, CMD_ROOT },
    { NULL, NULL, NULL, NULL, 0 }
};
