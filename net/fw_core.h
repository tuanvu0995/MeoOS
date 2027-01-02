/* The firewall without its kernel: the rules and their text form, the look at an incoming IPv4 header, the
 * decision, and the memory of outgoing UDP. net/firewall.c feeds it, tests/host/firewall_test.c tests it on
 * the build machine. Nothing here allocates or locks: locking is the caller's job.
 * Addresses and ports are in host byte order. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FW_MAX_RULES     32
#define FW_MAX_OPENINGS  16
#define FW_MAX_GRANTS    16          /* ports the user let apps open */
#define FW_NAME_MAX      32          /* a service or app name, with its end */
#define FW_RULE_TEXT_MAX 96          /* one rule written out */
#define FW_CONFIG_MAX    4096        /* bytes of /etc/firewall.conf; FW_MAX_RULES rules always fit */
#define FW_LIMIT_DEFAULT 8           /* simultaneous connections per source address and port */
#define FW_LIMIT_MAX     1000
#define FW_FLOWS         64          /* outgoing UDP exchanges remembered */
#define FW_FLOW_MS       180000u     /* ... for this long after their last packet */
#define FW_HEADER_MAX    80          /* bytes of a packet fw_classify() may look at: IPv4 and TCP up to its flags */

enum { FW_PROTO_ANY = 0, FW_PROTO_TCP = 6, FW_PROTO_UDP = 17 };
enum fw_from { FW_FROM_ANY, FW_FROM_LAN, FW_FROM_NET };

struct fw_rule {
    bool     allow;
    uint8_t  proto;                  /* FW_PROTO_* */
    uint8_t  from;                   /* enum fw_from */
    uint8_t  bits;                   /* FW_FROM_NET: prefix length */
    uint16_t port;                   /* 0: any port, or the port(s) of 'name' */
    uint32_t addr;                   /* FW_FROM_NET: network address */
    char     name[FW_NAME_MAX];      /* empty, or the service or app whose openings the rule is about */
};

/* The user's yes to an app that asked for a port (docs/network/firewall.md, "Ports of apps"). It opens nothing by
 * itself: the app asks again each time it runs, and is then not asked a second time. */
struct fw_grant {
    char     app[FW_NAME_MAX];
    uint16_t uid, port;
    uint8_t  proto;
    bool     any_source;
};

struct fw_config {
    uint8_t  ngrants;
    struct fw_grant grants[FW_MAX_GRANTS];
    bool     enabled;
    uint16_t limit;                  /* 0: no limit */
    uint8_t  nrules;
    struct fw_rule rules[FW_MAX_RULES];
};

/* A port that a service or an app listens on and has opened: allowed for the local network (or for any
 * source) unless a rule says otherwise. It is not stored in the rule file. */
struct fw_opening {
    char     name[FW_NAME_MAX];      /* empty: free slot */
    uint16_t port;
    uint8_t  proto;                  /* FW_PROTO_TCP or FW_PROTO_UDP */
    bool     any_source;             /* false: the local network only */
};

struct fw_packet {
    uint8_t  proto;
    bool     lan;                    /* the source is on the subnet of the interface it arrived on (caller) */
    uint16_t sport, dport;           /* TCP and UDP */
    uint32_t src, dst;
};

enum fw_class {
    FW_PASS,                         /* not filtered: ping, replies, later fragments, DHCP answers, unreadable */
    FW_CHECK,                        /* a new inbound connection or datagram: the rules decide */
    FW_DROP,                         /* never acceptable: an unknown protocol, a first fragment too short to judge */
};

struct fw_flow { uint32_t remote; uint16_t rport, lport; uint32_t seen; bool used; };

/* A socket of a process that receives on a port, kept by its number in the stack */
struct fw_sock {
    bool     used;
    uint8_t  proto, scope;           /* scope: PERM_LISTEN_*, a smaller value hears less */
    uint16_t port, uid;
    uint32_t closing;                /* 0, or the ticket of the close that is under way */
    char     app[FW_NAME_MAX];
};

/* The stack gives a number to a new socket as soon as the old one is gone, possibly on another core before the
 * closer has run on. So the record stays while the socket is closed, and is dropped afterwards only if no new
 * socket has taken it: fw_sock_closing() with a ticket that is not 0, the close, fw_sock_closed() with it. */
void fw_sock_record(struct fw_sock *s, const struct fw_sock *seen);          /* 'used' and 'closing' of seen are ignored */
void fw_sock_inherit(struct fw_sock *s, const struct fw_sock *listener);     /* an accepted connection */
void fw_sock_closing(struct fw_sock *s, uint32_t ticket);
void fw_sock_closed(struct fw_sock *s, uint32_t ticket);

/* ---- rules as text ---- */
/* Is this a service of MeoOS that opens its own port (sshd, httpd, folder sharing)? */
bool fw_is_service(const char *name);
/* One rule from its words: allow|deny [from any|lan|<address>[/bits]] [to] [any] [port] <target>, where the
 * target is <port>[/tcp|/udp], any[/tcp|/udp] or a name and may be left out after "from". False: not a rule. */
bool fw_rule_parse(int argc, const char *const *argv, struct fw_rule *out);
/* A rule as typed into the command: as fw_rule_parse(), and "ssh" and "http" name their services
 * (include/fw_names.h). The file and the system calls take names as they are. */
bool fw_rule_typed(int argc, const char *const *argv, struct fw_rule *out);
/* The canonical words of a rule ("allow from lan to 22/tcp") */
void fw_rule_format(const struct fw_rule *r, char *out, size_t max);
/* Read a rule file of 'len' bytes, with a NUL after them (the text is cut into words). Returns 0, or how many
 * things are wrong: lines that could not be read, a last line without its newline, NUL bytes inside. A damaged
 * file never opens the machine: then the result is enabled and holds only the deny rules. */
int  fw_config_parse(char *text, size_t len, struct fw_config *out);
void fw_config_defaults(struct fw_config *out);          /* enabled, no rules */
/* The file for this configuration: its length, or -1 if it does not fit */
int  fw_config_format(const struct fw_config *c, char *out, size_t max);

/* As fw_config_format(), but -1 also when the parser would not read the text back as this configuration, so that
 * nothing is ever written that is damaged at the next start. 'scratch' is overwritten. */
int  fw_config_format_checked(const struct fw_config *c, char *out, size_t max, struct fw_config *scratch);

/* The grant of this user that covers the request (a grant for any source covers the local network too), or -1 */
int  fw_grant_find(const struct fw_config *c, const char *app, uint16_t uid, uint16_t port, uint8_t proto, bool any_source);
/* Add a grant: a wider one for the same port replaces the narrower. False: the table is full. */
bool fw_grant_add(struct fw_config *c, const struct fw_grant *g);
void fw_grant_drop(struct fw_config *c, const char *app, uint16_t uid);    /* every port of that app for that user */

/* ---- packets ---- */
/* Look at the first 'len' bytes of an IPv4 packet of 'total' bytes */
enum fw_class fw_classify(const uint8_t *head, size_t len, size_t total, struct fw_packet *out);
/* May this new connection or datagram come in? Rules in order, first match wins; then the openings; else no. */
bool fw_allowed(const struct fw_config *c, const struct fw_opening *open, int nopen, const struct fw_packet *p);

/* ---- answers to what this machine sent over UDP ---- */
void fw_flow_sent(struct fw_flow *f, uint32_t remote, uint16_t rport, uint16_t lport, uint32_t now_ms);
/* Is this datagram an answer? A request to a broadcast or multicast address is answered by any host. */
bool fw_flow_reply(struct fw_flow *f, const struct fw_packet *p, uint32_t now_ms);
