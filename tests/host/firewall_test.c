/* The firewall's rules and packet checks (net/fw_core.c) on the build machine: make -C tests/host */
#include "fw_ask.h"
#include "fw_core.h"
#include "test.h"
#include <string.h>

#define IP(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (d))

static bool parse(const char *line, struct fw_rule *r)
{
    char buf[128];
    const char *w[8];
    int n = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *p = strtok(buf, " "); p && n < 8; p = strtok(NULL, " ")) w[n++] = p;
    return fw_rule_parse(n, w, r);
}

static void rule_text(void)
{
    static const char *const good[][2] = {
        { "allow 22", "allow from any to 22" },
        { "allow 22/tcp", "allow from any to 22/tcp" },
        { "deny from lan to 53/udp", "deny from lan to 53/udp" },
        { "allow from 10.0.2.3 to any port 80", "allow from 10.0.2.3 to 80" },
        { "allow from 10.0.2.77/24 to sshd", "allow from 10.0.2.0/24 to sshd" },
        { "allow from lan", "allow from lan to any" },
        { "deny from any to any", "deny from any to any" },
        { "deny any/udp", "deny from any to any/udp" },
    };
    static const char *const bad[] = {
        "allow", "permit 22", "allow 0", "allow 65536", "allow 22/icmp", "allow from", "allow from lan to", "allow from here to 22",
        "allow from 1.2.3 to 22", "allow from 1.2.3.4/33", "allow 22 23", "allow to port", "allow Bad_Name",
    };
    SECTION("rules as text");
    for (unsigned i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        struct fw_rule r;
        char out[FW_RULE_TEXT_MAX] = "";
        CHECK(parse(good[i][0], &r));
        fw_rule_format(&r, out, sizeof(out));
        CHECK(!strcmp(out, good[i][1]));
    }
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        struct fw_rule r;
        CHECK(!parse(bad[i], &r));
    }
}

static void service_names(void)
{
    SECTION("names of services");
    CHECK(fw_is_service("sshd") && fw_is_service("httpd") && fw_is_service("sharing"));
    CHECK(!fw_is_service("ssh") && !fw_is_service("2o0") && !fw_is_service(""));
    /* the file takes a name that is no service: its app may be installed, or may have been removed */
    struct fw_rule r;
    CHECK(parse("allow from lan to some-app", &r) && !strcmp(r.name, "some-app"));
}

static bool typed(const char *line, struct fw_rule *r)
{
    char buf[128];
    const char *w[8];
    int n = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *p = strtok(buf, " "); p && n < 8; p = strtok(NULL, " ")) w[n++] = p;
    return fw_rule_typed(n, w, r);
}

static void typed_names(void)
{
    static const char *const good[][2] = {
        { "allow ssh", "allow from any to sshd" },
        { "deny ssh", "deny from any to sshd" },
        { "allow from lan to ssh", "allow from lan to sshd" },
        { "deny from 10.0.2.7 to http", "deny from 10.0.2.7 to httpd" },
        { "allow sshd", "allow from any to sshd" },
        { "allow sshx", "allow from any to sshx" },
        { "allow 22", "allow from any to 22" },
    };
    SECTION("short names of services");
    for (unsigned i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        struct fw_rule r;
        char out[FW_RULE_TEXT_MAX] = "";
        CHECK(typed(good[i][0], &r));
        fw_rule_format(&r, out, sizeof(out));
        CHECK(!strcmp(out, good[i][1]));
    }
    /* the rule matches what the SSH server opens */
    struct fw_config c;
    fw_config_defaults(&c);
    CHECK(typed("deny from lan to ssh", &c.rules[0]));
    c.nrules = 1;
    struct fw_opening open = { "sshd", 22, FW_PROTO_TCP, false };
    struct fw_packet p = { .proto = FW_PROTO_TCP, .lan = true, .dport = 22 };
    CHECK(!fw_allowed(&c, &open, 1, &p));
    c.nrules = 0;
    CHECK(fw_allowed(&c, &open, 1, &p));
    /* the file takes a name as it is */
    struct fw_rule r;
    CHECK(parse("allow from lan to ssh", &r) && !strcmp(r.name, "ssh"));
}

static int parse_file(char *text, struct fw_config *c) { return fw_config_parse(text, strlen(text), c); }

static void config(void)
{
    struct fw_config c, again;
    char text[FW_CONFIG_MAX], copy[FW_CONFIG_MAX];
    SECTION("the rule file");
    fw_config_defaults(&c);
    CHECK(c.enabled && !c.nrules && c.limit == FW_LIMIT_DEFAULT);
    strcpy(text, "# comment\n\nenabled no\r\nlimit 3\nallow from lan to 8000/tcp\n  deny 23  # telnet\n");
    CHECK(parse_file(text, &c) == 0);
    CHECK(!c.enabled && c.limit == 3 && c.nrules == 2);
    CHECK(fw_config_format(&c, copy, sizeof(copy)) > 0);
    CHECK(parse_file(copy, &again) == 0);
    CHECK(!again.enabled && again.limit == 3 && again.nrules == 2 && !memcmp(again.rules, c.rules, sizeof(c.rules)));
    /* damaged: closed, only the deny rules stay */
    strcpy(text, "enabled no\nallow 22\ndeny 23\nallow from any to\n\x01\x02garbage\n");
    CHECK(parse_file(text, &c) == 2);
    CHECK(c.enabled && c.nrules == 1 && !c.rules[0].allow && c.rules[0].port == 23);
    strcpy(text, "allow from any\n");                          /* cut before its "to" */
    CHECK(parse_file(text, &c) == 1 && !c.nrules);
    /* a last line without its end: "to 8000" cut to "to 8" must not open port 8 */
    strcpy(text, "enabled no\ndeny 23\nallow from lan to 8");
    CHECK(parse_file(text, &c) == 1 && c.enabled && c.nrules == 1 && !c.rules[0].allow);
    strcpy(text, "allow from lan to 8\n");                    /* the same line, ended, is what it says */
    CHECK(parse_file(text, &c) == 0 && c.nrules == 1 && c.rules[0].port == 8);
    /* a NUL byte hides nothing */
    static const char nul[] = "enabled no\nallow 22\n\0deny 23\n";
    memcpy(text, nul, sizeof(nul));
    CHECK(fw_config_parse(text, sizeof(nul) - 1, &c) == 2 && c.enabled && !c.nrules);
    static const char zeros[] = "allow 22\n\0\0\0\0";           /* the zeros a crash may leave at the end */
    memcpy(text, zeros, sizeof(zeros));
    CHECK(fw_config_parse(text, sizeof(zeros) - 1, &c) >= 1 && c.enabled && !c.nrules);
    text[0] = 0;                                              /* an empty file says nothing: the defaults */
    CHECK(fw_config_parse(text, 0, &c) == 0 && c.enabled && !c.nrules);
    /* whatever is written ends its last line */
    fw_config_defaults(&c);
    CHECK(parse("allow from lan to 8000", &c.rules[c.nrules++]));
    int n = fw_config_format(&c, copy, sizeof(copy));
    CHECK(n > 0 && copy[n - 1] == '\n');
    /* a full table still fits its file */
    fw_config_defaults(&c);
    for (int i = 0; i < FW_MAX_RULES; i++)
        CHECK(parse("allow from 255.255.255.255/31 to abcdefghijklmnopqrstuvwxyz-0123", &c.rules[c.nrules++]));
    CHECK(fw_config_format(&c, copy, sizeof(copy)) > 0);
    CHECK(fw_config_format(&c, copy, 100) == -1);
}

static void grants(void)
{
    struct fw_config c, again;
    char text[FW_CONFIG_MAX];
    SECTION("ports of apps");
    fw_config_defaults(&c);
    struct fw_grant g = { "game", 1000, 7000, FW_PROTO_UDP, false };
    CHECK(fw_grant_add(&c, &g) && c.ngrants == 1);
    CHECK(fw_grant_find(&c, "game", 1000, 7000, FW_PROTO_UDP, false) == 0);
    CHECK(fw_grant_find(&c, "game", 1000, 7000, FW_PROTO_UDP, true) < 0);     /* a yes for the LAN is not "any" */
    CHECK(fw_grant_find(&c, "game", 1000, 7001, FW_PROTO_UDP, false) < 0);    /* ... nor another port */
    CHECK(fw_grant_find(&c, "game", 1000, 7000, FW_PROTO_TCP, false) < 0);
    CHECK(fw_grant_find(&c, "game", 1001, 7000, FW_PROTO_UDP, false) < 0);    /* ... nor another user */
    g.any_source = true;
    CHECK(fw_grant_add(&c, &g) && c.ngrants == 1 && c.grants[0].any_source);
    CHECK(fw_config_format(&c, text, sizeof(text)) > 0);
    CHECK(parse_file(text, &again) == 0 && again.ngrants == 1 && again.grants[0].port == 7000 &&
          again.grants[0].uid == 1000 && !strcmp(again.grants[0].app, "game"));
    fw_grant_drop(&again, "game", 1001);    CHECK(again.ngrants == 1);
    fw_grant_drop(&again, "game", 1000);    CHECK(again.ngrants == 0);
    strcpy(text, "app game 7000/tcp lan 1000\nbroken\n");
    CHECK(parse_file(text, &c) == 1 && !c.ngrants);                      /* damaged: nothing stays allowed */
}

/* Every id an app can have is stored and read back; what would damage the file is never written */
static void app_ids(void)
{
    static const char *const good[] = { "7zip", "0ad", "123", "a", "dev-x", "abcdefghijklmnopqrstuvwxyz01234" };
    static const char *const bad[] = { "", "-x", "Bad", "a_b", "a b", "path:/home/ann/x", "abcdefghijklmnopqrstuvwxyz012345" };
    static struct fw_config c, again, scratch;
    char text[FW_CONFIG_MAX + 1];
    SECTION("app ids");
    for (unsigned i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        struct fw_grant g = { .uid = 1000, .port = 7000, .proto = FW_PROTO_TCP };
        snprintf(g.app, sizeof(g.app), "%s", good[i]);
        fw_config_defaults(&c);
        CHECK(fw_grant_add(&c, &g));
        CHECK(fw_config_format_checked(&c, text, sizeof(text), &scratch) > 0);
        CHECK(parse_file(text, &again) == 0 && again.ngrants == 1 && !strcmp(again.grants[0].app, good[i]));
    }
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        struct fw_grant g = { .uid = 1000, .port = 7000, .proto = FW_PROTO_TCP };
        snprintf(g.app, sizeof(g.app), "%.31s", bad[i]);
        if (strlen(bad[i]) > 31) continue;              /* does not fit a grant at all */
        fw_config_defaults(&c);
        CHECK(fw_grant_add(&c, &g));
        CHECK(fw_config_format_checked(&c, text, sizeof(text), &scratch) == -1);
    }
    struct fw_rule r;
    CHECK(parse("deny from any to 7zip", &r) && !strcmp(r.name, "7zip") && !r.port);
    CHECK(parse("deny from any to 123", &r) && !r.name[0] && r.port == 123);      /* digits are a port */
    CHECK(!parse("deny from any to 70000", &r));
    /* a rule that means something else when read back */
    fw_config_defaults(&c);
    c.rules[c.nrules] = (struct fw_rule){ .allow = true };
    snprintf(c.rules[c.nrules++].name, FW_NAME_MAX, "%s", "22");
    CHECK(fw_config_format_checked(&c, text, sizeof(text), &scratch) == -1);
}

static void sockets(void)
{
    struct fw_sock s = { 0 }, listener = { 0 };
    struct fw_sock lan = { .proto = FW_PROTO_UDP, .scope = 1, .port = 7000, .app = "game" }, any = lan;
    any.scope = 2;
    SECTION("sockets of processes");
    fw_sock_record(&s, &lan);
    fw_sock_record(&s, &any);       CHECK(s.used && s.scope == 1);          /* never wider */
    fw_sock_closing(&s, 1);         CHECK(s.used && s.scope == 1);          /* the limit holds during the close */
    fw_sock_closed(&s, 1);          CHECK(!s.used);
    /* the number is taken again before the closer runs on */
    fw_sock_record(&s, &any);
    fw_sock_closing(&s, 2);
    fw_sock_record(&s, &lan);
    fw_sock_closed(&s, 2);          CHECK(s.used && s.scope == 1);
    fw_sock_closing(&s, 3);
    fw_sock_record(&s, &any);       CHECK(s.scope == 2);                    /* the old limit is not the new socket's */
    fw_sock_closed(&s, 3);          CHECK(s.used);
    /* an accepted connection */
    fw_sock_closing(&s, 4);
    fw_sock_inherit(&s, &listener); CHECK(!s.used);
    fw_sock_record(&listener, &lan);
    fw_sock_inherit(&s, &listener);
    fw_sock_closed(&s, 4);          CHECK(s.used && s.scope == 1);
}

static bool task_runs[4];
static bool alive(int pid, uint32_t serial) { (void)serial; return task_runs[pid]; }

static void questions(void)
{
    static struct fw_asks a;
    struct fw_grant g = { "game", 1000, 7000, FW_PROTO_TCP, false }, h = g, other = g;
    h.port = 7001;
    other.uid = 1001;
    SECTION("one question at a time");
    task_runs[1] = task_runs[2] = task_runs[3] = true;
    CHECK(fw_ask_begin(&a, &g, 0, 1, 1, alive) == FW_TURN_ASK);
    CHECK(fw_ask_begin(&a, &h, 0, 2, 1, alive) == FW_TURN_WAIT);            /* another port, same app and user */
    CHECK(fw_ask_begin(&a, &other, 0, 3, 1, alive) == FW_TURN_ASK);
    fw_ask_end(&a, &g, FW_ASK_NO, 100);
    CHECK(fw_ask_begin(&a, &h, 101, 2, 1, alive) == FW_TURN_REFUSED);       /* the waiting one is not shown */
    CHECK(fw_ask_begin(&a, &g, 400000, 1, 1, alive) == FW_TURN_REFUSED);    /* that port stays refused */
    CHECK(fw_ask_begin(&a, &h, 400000, 2, 1, alive) == FW_TURN_ASK);
    task_runs[2] = false;                                                   /* killed with its question open */
    CHECK(fw_ask_begin(&a, &h, 400001, 1, 1, alive) == FW_TURN_ASK);
    fw_ask_end(&a, &h, FW_ASK_NONE, 400002);
    CHECK(fw_ask_begin(&a, &h, 400003, 1, 1, alive) == FW_TURN_REFUSED);
    CHECK(fw_ask_begin(&a, &h, 420000, 1, 1, alive) == FW_TURN_ASK);
    fw_ask_end(&a, &h, FW_ASK_YES, 420001);
    fw_ask_forget(&a, "game", 1000);
    CHECK(fw_ask_begin(&a, &g, 420002, 1, 1, alive) == FW_TURN_ASK);
}

/* An IPv4 packet with 'l4' bytes after a 20-byte header */
static size_t packet(uint8_t *b, int proto, int sport, int dport, int flags, int frag, int l4)
{
    memset(b, 0, FW_HEADER_MAX);
    b[0] = 0x45;
    b[2] = (uint8_t)((20 + l4) >> 8);
    b[3] = (uint8_t)(20 + l4);
    b[6] = (uint8_t)(frag >> 8);
    b[7] = (uint8_t)frag;
    b[9] = (uint8_t)proto;
    b[12] = 10; b[13] = 0; b[14] = 2; b[15] = 2;
    b[16] = 10; b[17] = 0; b[18] = 2; b[19] = 15;
    b[20] = (uint8_t)(sport >> 8); b[21] = (uint8_t)sport;
    b[22] = (uint8_t)(dport >> 8); b[23] = (uint8_t)dport;
    b[33] = (uint8_t)flags;
    return (size_t)(20 + l4);
}

static enum fw_class classify(uint8_t *b, size_t n, struct fw_packet *p)
{
    return fw_classify(b, n < FW_HEADER_MAX ? n : FW_HEADER_MAX, n, p);
}

static void headers(void)
{
    uint8_t b[FW_HEADER_MAX];
    struct fw_packet p;
    size_t n;
    SECTION("incoming headers");
    n = packet(b, 6, 40000, 22, 0x02, 0, 20);
    CHECK(classify(b, n, &p) == FW_CHECK && p.sport == 40000 && p.dport == 22 && p.src == IP(10, 0, 2, 2));
    n = packet(b, 6, 40000, 22, 0x12, 0, 20);  CHECK(classify(b, n, &p) == FW_PASS);   /* SYN+ACK: an answer */
    n = packet(b, 6, 40000, 22, 0x10, 0, 20);  CHECK(classify(b, n, &p) == FW_PASS);   /* ACK */
    n = packet(b, 6, 40000, 22, 0x03, 0, 20);  CHECK(classify(b, n, &p) == FW_CHECK);  /* SYN+FIN */
    n = packet(b, 17, 5000, 9999, 0, 0, 12);   CHECK(classify(b, n, &p) == FW_CHECK);
    n = packet(b, 17, 67, 68, 0, 0, 12);       CHECK(classify(b, n, &p) == FW_PASS);   /* DHCP answer */
    n = packet(b, 17, 5000, 68, 0, 0, 12);     CHECK(classify(b, n, &p) == FW_CHECK);
    n = packet(b, 1, 0x800, 0, 0, 0, 8);       CHECK(classify(b, n, &p) == FW_PASS);   /* ping */
    n = packet(b, 99, 1, 2, 0, 0, 8);          CHECK(classify(b, n, &p) == FW_DROP);
    n = packet(b, 6, 1, 22, 0x02, 0x2000, 8);  CHECK(classify(b, n, &p) == FW_DROP);   /* tiny first fragment */
    n = packet(b, 6, 1, 22, 0x02, 0x2000, 20); CHECK(classify(b, n, &p) == FW_CHECK);  /* whole first header */
    n = packet(b, 6, 1, 22, 0x02, 0x0001, 20); CHECK(classify(b, n, &p) == FW_PASS);   /* later fragment */
    n = packet(b, 6, 1, 22, 0x02, 0, 8);       CHECK(classify(b, n, &p) == FW_PASS);   /* cut: the stack refuses */
    n = packet(b, 6, 1, 22, 0x02, 0, 20);      CHECK(fw_classify(b, 19, n, &p) == FW_PASS);
    b[0] = 0x4F;                               CHECK(classify(b, n, &p) == FW_PASS);   /* header longer than all */
    n = packet(b, 6, 1, 22, 0x02, 0, 20);
    b[3] = 200;                                CHECK(classify(b, n, &p) == FW_PASS);   /* says more than it holds */
}

static struct fw_packet from(uint32_t src, bool lan, int proto, int dport)
{
    struct fw_packet p = { .proto = (uint8_t)proto, .lan = lan, .sport = 40000, .dport = (uint16_t)dport, .src = src };
    return p;
}

static void decisions(void)
{
    struct fw_config c;
    struct fw_opening open[2] = { { "sshd", 22, FW_PROTO_TCP, false }, { "game", 7000, FW_PROTO_UDP, true } };
    struct fw_packet lan = from(IP(10, 0, 2, 2), true, 6, 22), far = from(IP(8, 8, 8, 8), false, 6, 22);
    struct fw_packet web = from(IP(10, 0, 2, 2), true, 6, 8000);
    struct fw_packet game = from(IP(8, 8, 8, 8), false, 17, 7000);
    char text[256];
    SECTION("decisions");
    fw_config_defaults(&c);
    CHECK(!fw_allowed(&c, open, 0, &lan));                  /* nothing open: denied */
    CHECK(fw_allowed(&c, open, 2, &lan));                   /* a service, from the local network */
    CHECK(!fw_allowed(&c, open, 2, &far));                  /* ... and only from there */
    CHECK(fw_allowed(&c, open, 2, &game));                  /* an opening for any source */
    CHECK(!fw_allowed(&c, open, 2, &web));
    strcpy(text, "deny from 10.0.2.2 to sshd\nallow from any to sshd\nallow from lan to 8000/udp\n");
    CHECK(parse_file(text, &c) == 0);
    CHECK(!fw_allowed(&c, open, 2, &lan));                  /* first match wins */
    CHECK(fw_allowed(&c, open, 2, &far));
    CHECK(!fw_allowed(&c, open, 0, &far));                  /* a name means its opening */
    CHECK(!fw_allowed(&c, open, 2, &web));                  /* the other protocol */
    strcpy(text, "allow from lan to 8000/tcp\n");
    CHECK(parse_file(text, &c) == 0);
    CHECK(fw_allowed(&c, open, 0, &web));
    web.lan = false;
    CHECK(!fw_allowed(&c, open, 0, &web));
    strcpy(text, "allow from 8.8.0.0/16 to any\n");
    CHECK(parse_file(text, &c) == 0);
    CHECK(fw_allowed(&c, open, 0, &far) && !fw_allowed(&c, open, 0, &lan));
}

static void udp_answers(void)
{
    static struct fw_flow f[FW_FLOWS];
    struct fw_packet p = from(IP(10, 0, 2, 3), true, 17, 50000);
    p.sport = 53;
    SECTION("answers to outgoing UDP");
    CHECK(!fw_flow_reply(f, &p, 1000));
    fw_flow_sent(f, p.src, 53, 50000, 1000);
    CHECK(fw_flow_reply(f, &p, 2000));
    p.sport = 54;                       CHECK(!fw_flow_reply(f, &p, 2000));
    p.sport = 53; p.src++;              CHECK(!fw_flow_reply(f, &p, 2000));
    p.src--; p.dport++;                 CHECK(!fw_flow_reply(f, &p, 2000));
    p.dport--;                          CHECK(!fw_flow_reply(f, &p, 2000 + FW_FLOW_MS));
    /* a broadcast is answered by any host of the local network */
    fw_flow_sent(f, IP(255, 255, 255, 255), 5353, 50001, 0);
    p.dport = 50001;                    CHECK(fw_flow_reply(f, &p, 10));
    p.lan = false;                      CHECK(!fw_flow_reply(f, &p, 10));
    /* a full table forgets the oldest */
    memset(f, 0, sizeof(f));
    for (int i = 0; i <= FW_FLOWS; i++) fw_flow_sent(f, IP(1, 1, 1, 1), 1, (uint16_t)(1000 + i), (uint32_t)i);
    struct fw_packet q = from(IP(1, 1, 1, 1), false, 17, 1000);
    q.sport = 1;                        CHECK(!fw_flow_reply(f, &q, 100));
    q.dport = 1000 + FW_FLOWS;          CHECK(fw_flow_reply(f, &q, 100));
}

int main(void)
{
    rule_text();
    service_names();
    typed_names();
    config();
    grants();
    app_ids();
    sockets();
    questions();
    headers();
    decisions();
    udp_answers();
    return test_end("firewall");
}
