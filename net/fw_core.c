/* The portable half of the firewall (net/fw_core.h, docs/network/firewall.md). No kernel dependencies. */
#include "fw_core.h"
#include "appid.h"
#include "fw_names.h"
#include <string.h>

/* ---- numbers and text ---- */

static bool number(const char **s, uint32_t max, uint32_t *out)
{
    const char *p = *s;
    uint32_t v = 0;
    if (*p < '0' || *p > '9') return false;
    for (; *p >= '0' && *p <= '9'; p++) {
        v = v * 10 + (uint32_t)(*p - '0');
        if (v > max) return false;
    }
    *s = p;
    *out = v;
    return true;
}

static uint32_t mask_of(unsigned bits)
{
    return bits ? 0xFFFFFFFFu << (32 - bits) : 0;
}

/* "a.b.c.d" or "a.b.c.d/bits" */
static bool address(const char *s, struct fw_rule *r)
{
    uint32_t addr = 0, part, bits = 32;
    for (int i = 0; i < 4; i++) {
        if (!number(&s, 255, &part)) return false;
        addr = addr << 8 | part;
        if (i < 3 && *s++ != '.') return false;
    }
    if (*s == '/') {
        s++;
        if (!number(&s, 32, &bits)) return false;
    }
    if (*s) return false;
    r->from = FW_FROM_NET;
    r->bits = (uint8_t)bits;
    r->addr = addr & mask_of(bits);
    return true;
}

bool fw_is_service(const char *name)
{
    return !strcmp(name, "sshd") || !strcmp(name, "httpd") || !strcmp(name, "sharing");
}

/* <port>[/tcp|/udp], any or a name */
static bool target(const char *s, struct fw_rule *r)
{
    if (!strncmp(s, "any", 3) && (!s[3] || s[3] == '/')) {
        if (!s[3]) return true;
        if (!strcmp(s + 3, "/tcp")) r->proto = FW_PROTO_TCP;
        else if (!strcmp(s + 3, "/udp")) r->proto = FW_PROTO_UDP;
        else return false;
        return true;
    }
    /* digits alone, or before a '/', are a port; anything else that is an id is a name ("7zip" too) */
    size_t digits = strspn(s, "0123456789");
    if ((!digits || (s[digits] && s[digits] != '/')) && app_id_ok(s)) {
        memcpy(r->name, s, strlen(s) + 1);
        return true;
    }
    uint32_t port;
    if (!number(&s, 65535, &port) || !port) return false;
    r->port = (uint16_t)port;
    if (!*s) return true;
    if (!strcmp(s, "/tcp")) r->proto = FW_PROTO_TCP;
    else if (!strcmp(s, "/udp")) r->proto = FW_PROTO_UDP;
    else return false;
    return true;
}

bool fw_rule_parse(int argc, const char *const *argv, struct fw_rule *out)
{
    int i = 1;
    bool from = false, to = false;
    memset(out, 0, sizeof(*out));
    if (argc < 2) return false;
    if (!strcmp(argv[0], "allow")) out->allow = true;
    else if (strcmp(argv[0], "deny")) return false;
    if (!strcmp(argv[i], "from")) {
        if (++i >= argc) return false;
        if (!strcmp(argv[i], "lan")) out->from = FW_FROM_LAN;
        else if (strcmp(argv[i], "any") && !address(argv[i], out)) return false;
        i++;
        from = true;
    }
    if (i < argc && !strcmp(argv[i], "to")) { i++; to = true; }
    if (i + 1 < argc && !strcmp(argv[i], "any") && !strcmp(argv[i + 1], "port")) i++;
    if (i < argc && !strcmp(argv[i], "port")) {
        if (++i >= argc) return false;
    }
    /* "allow from lan": every port. Not after "to": a line cut off there must not open them all. */
    if (i == argc) return from && !to;
    return i == argc - 1 && target(argv[i], out);
}

bool fw_rule_typed(int argc, const char *const *argv, struct fw_rule *out)
{
    if (!fw_rule_parse(argc, argv, out)) return false;
    const char *name = fw_service_alias(out->name);
    if (name != out->name) memcpy(out->name, name, strlen(name) + 1);
    return true;
}

struct text { char *s; size_t max, len; bool full; };

static void put(struct text *t, const char *s)
{
    for (; *s; s++) {
        if (t->len + 1 >= t->max) { t->full = true; break; }
        t->s[t->len++] = *s;
    }
    if (t->max) t->s[t->len] = 0;
}

static void put_number(struct text *t, uint32_t v)
{
    char d[11];
    int n = 10;
    d[10] = 0;
    do { d[--n] = (char)('0' + v % 10); v /= 10; } while (v);
    put(t, d + n);
}

static void put_rule(struct text *t, const struct fw_rule *r)
{
    put(t, r->allow ? "allow from " : "deny from ");
    if (r->from == FW_FROM_LAN) put(t, "lan");
    else if (r->from == FW_FROM_ANY) put(t, "any");
    else {
        for (int shift = 24; shift >= 0; shift -= 8) {
            put_number(t, r->addr >> shift & 255);
            if (shift) put(t, ".");
        }
        if (r->bits != 32) { put(t, "/"); put_number(t, r->bits); }
    }
    put(t, " to ");
    if (r->name[0]) put(t, r->name);
    else {
        if (r->port) put_number(t, r->port);
        else put(t, "any");
        if (r->proto) put(t, r->proto == FW_PROTO_TCP ? "/tcp" : "/udp");
    }
}

void fw_rule_format(const struct fw_rule *r, char *out, size_t max)
{
    struct text t = { out, max, 0, false };
    if (max) out[0] = 0;
    put_rule(&t, r);
}

/* ---- the rule file ---- */

void fw_config_defaults(struct fw_config *out)
{
    memset(out, 0, sizeof(*out));
    out->enabled = true;
    out->limit = FW_LIMIT_DEFAULT;
}

#define LINE_WORDS 8

static bool grant_line(int n, const char *const *w, struct fw_config *c)
{
    struct fw_rule r;
    uint32_t uid;
    const char *s = n == 5 ? w[4] : "";
    memset(&r, 0, sizeof(r));
    if (n != 5 || !app_id_ok(w[1]) || !target(w[2], &r) || !r.port || !r.proto) return false;
    if ((strcmp(w[3], "lan") && strcmp(w[3], "any")) || !number(&s, 65535, &uid) || *s) return false;
    struct fw_grant g = { .uid = (uint16_t)uid, .port = r.port, .proto = r.proto, .any_source = w[3][0] == 'a' };
    memcpy(g.app, w[1], strlen(w[1]) + 1);
    return fw_grant_add(c, &g);
}

int fw_grant_find(const struct fw_config *c, const char *app, uint16_t uid, uint16_t port, uint8_t proto, bool any_source)
{
    for (int i = 0; i < c->ngrants; i++) {
        const struct fw_grant *g = &c->grants[i];
        if (g->uid == uid && g->port == port && g->proto == proto && (g->any_source || !any_source) && !strcmp(g->app, app))
            return i;
    }
    return -1;
}

bool fw_grant_add(struct fw_config *c, const struct fw_grant *g)
{
    if (fw_grant_find(c, g->app, g->uid, g->port, g->proto, g->any_source) >= 0) return true;
    int at = fw_grant_find(c, g->app, g->uid, g->port, g->proto, false);
    if (at < 0) {
        if (c->ngrants == FW_MAX_GRANTS) return false;
        at = c->ngrants++;
    }
    c->grants[at] = *g;
    return true;
}

void fw_grant_drop(struct fw_config *c, const char *app, uint16_t uid)
{
    int kept = 0;
    for (int i = 0; i < c->ngrants; i++)
        if (c->grants[i].uid != uid || strcmp(c->grants[i].app, app)) c->grants[kept++] = c->grants[i];
    c->ngrants = (uint8_t)kept;
}

static bool config_line(char *line, struct fw_config *c)
{
    const char *w[LINE_WORDS];
    int n = 0;
    for (char *p = line; *p; ) {
        while (*p == ' ' || *p == '\t' || *p == '\r') *p++ = 0;
        if (!*p || *p == '#') break;
        if (n == LINE_WORDS) return false;
        w[n++] = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r') p++;
    }
    if (!n) return true;
    if (!strcmp(w[0], "enabled")) {
        if (n != 2 || (strcmp(w[1], "yes") && strcmp(w[1], "no"))) return false;
        c->enabled = w[1][0] == 'y';
        return true;
    }
    if (!strcmp(w[0], "limit")) {
        uint32_t v;
        const char *s = n == 2 ? w[1] : "";
        if (!number(&s, FW_LIMIT_MAX, &v) || *s) return false;
        c->limit = (uint16_t)v;
        return true;
    }
    if (!strcmp(w[0], "app")) return grant_line(n, w, c);
    /* "allow from any", the start of a longer line, would open everything: in the file "from" needs its "to" */
    if (n > 1 && !strcmp(w[1], "from") && (n < 4 || strcmp(w[3], "to"))) return false;
    if (c->nrules >= FW_MAX_RULES || !fw_rule_parse(n, w, &c->rules[c->nrules])) return false;
    c->nrules++;
    return true;
}

int fw_config_parse(char *text, size_t len, struct fw_config *out)
{
    int bad = 0;
    fw_config_defaults(out);
    /* Whoever writes the file ends every line: a last line without its end may be a shorter version of what was
     * written ("to 8000" cut to "to 8"). A NUL byte would hide all that follows it. Both are damage. */
    if (len && text[len - 1] != '\n') bad++;
    bool nul = false;
    for (size_t i = 0; i < len; i++)
        if (!text[i]) { text[i] = '?'; nul = true; }
    if (nul) bad++;
    for (char *cur = text, *next; *cur; cur = next) {
        char *nl = strchr(cur, '\n');
        next = nl ? nl + 1 : cur + strlen(cur);
        if (nl) *nl = 0;
        if (!config_line(cur, out)) bad++;
    }
    if (bad) {
        int kept = 0;
        for (int i = 0; i < out->nrules; i++)
            if (!out->rules[i].allow) out->rules[kept++] = out->rules[i];
        out->nrules = (uint8_t)kept;
        out->ngrants = 0;
        out->enabled = true;
    }
    return bad;
}

int fw_config_format(const struct fw_config *c, char *out, size_t max)
{
    struct text t = { out, max, 0, false };
    put(&t, "# MeoOS firewall rules; change them with the 'firewall' command. First match wins.\nenabled ");
    put(&t, c->enabled ? "yes\nlimit " : "no\nlimit ");
    put_number(&t, c->limit);
    put(&t, "\n");
    for (int i = 0; i < c->nrules; i++) {
        put_rule(&t, &c->rules[i]);
        put(&t, "\n");
    }
    for (int i = 0; i < c->ngrants; i++) {
        const struct fw_grant *g = &c->grants[i];
        put(&t, "app ");
        put(&t, g->app);
        put(&t, " ");
        put_number(&t, g->port);
        put(&t, g->proto == FW_PROTO_TCP ? "/tcp " : "/udp ");
        put(&t, g->any_source ? "any " : "lan ");
        put_number(&t, g->uid);
        put(&t, "\n");
    }
    return t.full ? -1 : (int)t.len;
}

static bool same_rule(const struct fw_rule *a, const struct fw_rule *b)
{
    return a->allow == b->allow && a->proto == b->proto && a->from == b->from && a->bits == b->bits &&
           a->port == b->port && a->addr == b->addr && !strcmp(a->name, b->name);
}

static bool same_config(const struct fw_config *a, const struct fw_config *b)
{
    if (a->enabled != b->enabled || a->limit != b->limit || a->nrules != b->nrules || a->ngrants != b->ngrants) return false;
    for (int i = 0; i < a->nrules; i++)
        if (!same_rule(&a->rules[i], &b->rules[i])) return false;
    for (int i = 0; i < a->ngrants; i++) {
        const struct fw_grant *g = &a->grants[i], *h = &b->grants[i];
        if (g->uid != h->uid || g->port != h->port || g->proto != h->proto || g->any_source != h->any_source ||
            strcmp(g->app, h->app)) return false;
    }
    return true;
}

int fw_config_format_checked(const struct fw_config *c, char *out, size_t max, struct fw_config *scratch)
{
    int n = fw_config_format(c, out, max);
    if (n < 0 || fw_config_parse(out, (size_t)n, scratch) || !same_config(c, scratch)) return -1;
    return fw_config_format(c, out, max);       /* the parser cut the text into words */
}

/* ---- sockets ---- */

void fw_sock_record(struct fw_sock *s, const struct fw_sock *seen)
{
    /* never wider than the socket already was; a record that is being closed is an earlier socket's */
    uint8_t scope = s->used && !s->closing && s->scope < seen->scope ? s->scope : seen->scope;
    *s = *seen;
    s->scope = scope;
    s->used = true;
    s->closing = 0;
}

void fw_sock_inherit(struct fw_sock *s, const struct fw_sock *listener)
{
    if (listener->used) *s = *listener;
    else s->used = false;                       /* an earlier socket of this number left it */
    s->closing = 0;
}

void fw_sock_closing(struct fw_sock *s, uint32_t ticket) { s->closing = ticket; }

void fw_sock_closed(struct fw_sock *s, uint32_t ticket)
{
    if (s->closing == ticket) s->used = false;
}

/* ---- packets ---- */

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)be16(p) << 16 | be16(p + 2); }

enum fw_class fw_classify(const uint8_t *head, size_t len, size_t total, struct fw_packet *out)
{
    memset(out, 0, sizeof(*out));
    if (len < 20 || head[0] >> 4 != 4) return FW_PASS;              /* the stack refuses it */
    size_t ihl = (size_t)(head[0] & 15) * 4, said = be16(head + 2);
    if (ihl < 20 || said < ihl || said > total || len < ihl) return FW_PASS;   /* likewise */
    uint16_t frag = be16(head + 6);
    out->proto = head[9];
    out->src = be32(head + 12);
    out->dst = be32(head + 16);
    if (out->proto == 1) return FW_PASS;                            /* ICMP: ping and errors */
    if (out->proto != FW_PROTO_TCP && out->proto != FW_PROTO_UDP) return FW_DROP;
    /* Later fragments carry no ports. Without the first one the datagram is never completed, and the stack
     * refuses fragments that overlap, so nothing can rewrite a header that was already judged. */
    if (frag & 0x1FFF) return FW_PASS;
    const uint8_t *l4 = head + ihl;
    size_t have = (len < said ? len : said) - ihl;
    size_t need = out->proto == FW_PROTO_TCP ? 14 : 8;              /* up to the TCP flags; the UDP header */
    if (have < need) return frag & 0x2000 ? FW_DROP : FW_PASS;      /* whole and short: the stack refuses it */
    out->sport = be16(l4);
    out->dport = be16(l4 + 2);
    if (out->proto == FW_PROTO_TCP) return (l4[13] & 0x12) == 0x02 ? FW_CHECK : FW_PASS;   /* SYN without ACK */
    return out->sport == 67 && out->dport == 68 ? FW_PASS : FW_CHECK;
}

static bool opened(const struct fw_opening *o, const struct fw_packet *p)
{
    return o->name[0] && o->proto == p->proto && o->port == p->dport;
}

static bool matches(const struct fw_rule *r, const struct fw_opening *open, int nopen, const struct fw_packet *p)
{
    if (r->proto && r->proto != p->proto) return false;
    if (r->port && r->port != p->dport) return false;
    if (r->from == FW_FROM_LAN && !p->lan) return false;
    if (r->from == FW_FROM_NET && (p->src & mask_of(r->bits)) != r->addr) return false;
    if (!r->name[0]) return true;
    for (int i = 0; i < nopen; i++)
        if (opened(&open[i], p) && !strcmp(open[i].name, r->name)) return true;
    return false;
}

bool fw_allowed(const struct fw_config *c, const struct fw_opening *open, int nopen, const struct fw_packet *p)
{
    for (int i = 0; i < c->nrules; i++)
        if (matches(&c->rules[i], open, nopen, p)) return c->rules[i].allow;
    for (int i = 0; i < nopen; i++)
        if (opened(&open[i], p) && (p->lan || open[i].any_source)) return true;
    return false;
}

/* ---- UDP answers ---- */

static bool group_address(uint32_t a)
{
    return a >> 28 == 0xE || (a & 255) == 255;          /* multicast, or (most likely) a broadcast */
}

static bool fresh(const struct fw_flow *f, uint32_t now) { return f->used && now - f->seen < FW_FLOW_MS; }

void fw_flow_sent(struct fw_flow *f, uint32_t remote, uint16_t rport, uint16_t lport, uint32_t now_ms)
{
    int slot = 0;
    uint32_t oldest = 0;
    for (int i = 0; i < FW_FLOWS; i++) {
        if (f[i].used && f[i].remote == remote && f[i].rport == rport && f[i].lport == lport) { slot = i; break; }
        uint32_t age = fresh(&f[i], now_ms) ? now_ms - f[i].seen : UINT32_MAX;
        if (age > oldest) { oldest = age; slot = i; }
    }
    f[slot] = (struct fw_flow){ remote, rport, lport, now_ms, true };
}

bool fw_flow_reply(struct fw_flow *f, const struct fw_packet *p, uint32_t now_ms)
{
    if (p->proto != FW_PROTO_UDP) return false;
    for (int i = 0; i < FW_FLOWS; i++) {
        if (!fresh(&f[i], now_ms) || f[i].lport != p->dport) continue;
        if (group_address(f[i].remote) ? p->lan : f[i].remote == p->src && f[i].rport == p->sport) {
            f[i].seen = now_ms;
            return true;
        }
    }
    return false;
}
