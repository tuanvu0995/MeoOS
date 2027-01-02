# Firewall

The system filters what comes **in** from the network. It is on from the first start: a new connection is
refused unless a rule allows it or a MeoOS service that is enabled listens there. Everything going out, and
the answers to it, is allowed. Code: `net/fw_core.c` (rules and decisions, no kernel dependencies),
`net/fw_ask.c` (when an app may ask, none either),
`net/firewall.c` (the packet path and the rule file), `net/fw_cmd.c` (the command).

## What gets in

| Incoming | Result |
|---|---|
| New TCP connection (SYN without ACK) | the [rules](#order-of-the-decision) decide |
| Other TCP segments | passed to the stack, which knows its connections (there is no connection tracking) |
| UDP datagram answering one this machine sent | allowed |
| UDP from port 67 to port 68 (DHCP answers) | allowed |
| Any other UDP datagram, broadcast and multicast included | the rules decide |
| ICMP (ping and error messages) | allowed |
| Any other IP protocol | dropped |
| Later IP fragments | passed: without the first fragment a datagram is never completed |
| A first fragment too short to hold the TCP flags or the UDP header | dropped |

A refused packet is dropped silently: the other side sees a timeout.

**Loopback.** 127.0.0.1 is on an interface of its own (`lo`, lwIP's loopif; not a network device, so not in
`ifconfig`). What arrives there was sent by this machine and passes the firewall unchecked. Nothing from a
network reaches it: lwIP takes a packet for a 127.x address only on `lo`, and a packet from a network that
claims a 127.x source is dropped before any rule. A packet to the machine's own address on a network also takes
the short way, but it arrives on that network's interface and the rules apply to it.

```mermaid
flowchart TD
    p["IPv4 packet<br/>fw_ip4_input()"] --> c{"fw_classify()"}
    c -- "FW_PASS" --> stack["lwIP"]
    c -- "FW_DROP" --> drop["drop, count"]
    c -- "FW_CHECK" --> f{"answer to outgoing UDP?<br/>fw_flow_reply()"}
    f -- yes --> stack
    f -- no --> l{"within the socket's limit?"}
    l -- no --> drop
    l -- yes --> on{enabled?}
    on -- no --> stack
    on -- yes --> r{"fw_allowed()"}
    r -- yes --> stack
    r -- no --> drop
```

`fw_ip4_input()` is lwIP's `LWIP_HOOK_IP4_INPUT` (`net/lwipopts.h`), called before the stack checks or
reassembles anything, so `fw_classify()` checks every length itself.

## Order of the decision

1. The rules, in the order of `firewall status`; the first that matches decides.
2. The **openings**: the port of a listening MeoOS service is allowed from the local network.
3. Otherwise the packet is refused.

**Local network** (`lan`) means: the source address is on the subnet of the interface the packet came in on. A
router that replaces the source address with its own when it forwards a port (source NAT) makes outside
connections look local; for SSH, key-only login is the protection then ([ssh.md](ssh.md)).

## Openings of services

`sshd` and `httpd` open their own port for the local network while they are enabled and close it when they
are disabled or stopped, so that enabling a service is enough to reach it. init does it for a service that
starts on demand (it holds the listening socket); a server that listens itself does it in its own task, and
the opening ends with that task. A rule comes first: `firewall deny from lan to sshd` closes SSH.

Folder sharing ([sharing.md](sharing.md)) opens the port of its server the same way, as `sharing`, for as long
as the server listens.

Any other program that listens, a service defined in `/etc/services.d` included, needs a rule.

## Ports of apps

An app cannot read or change the rules. It can ask for one port for itself (`C3_fw_allow`,
`allow_inbound()` in [sdk-api.md](../sdk/sdk-api.md#incoming-connections)); `net/fw_apps.c` decides:

| Caller | Local network | Anywhere |
|---|---|---|
| system app | opened | opened |
| installed app signed by the vendor | the user is asked | the user is asked |
| third-party app | the user is asked | refused |
| restricted process, or one started without the network | refused | refused |

The app must declare `net-listen`. The question is permd's trusted prompt and names the port; a yes is stored
in the rule file (`app <id> <port>/<tcp|udp> <lan|any> <uid>`), so the next run is not asked again for the
same port. It is not stored for another port, another user or a wider source.

```mermaid
sequenceDiagram
    participant A as app
    participant F as net/fw_apps.c
    participant S as sandbox
    participant P as permd
    A->>F: C3_fw_allow(port, proto, scope)
    F->>S: sbx_ask_port(app, uid, detail)
    S->>P: prompt: port, protocol, source
    P-->>S: yes or no
    S-->>F: SBX_ALLOW
    F->>F: save the grant, open the port
    A->>A: bind, listen
```

The port is open while the process lives, and closes with `C3_fw_close` or when the last socket listening on
it is closed. An opening belongs to the app of that user: while it is open no other app, and the same app of another user,
can bind the port. A rule still comes first: `firewall deny from any to
<app id>` blocks an app whatever it was allowed.

Only one question about a port is open per app and user: a second call, for the same or another port, waits for
the answer and is then looked at again, so after a no it is refused without a question. A call that waits ends
with `-EINTR` on a signal.

The call is refused:

* for an app whose id the rule file cannot hold (ids are 1 to 31 of `a-z 0-9 -`, not starting with `-`,
  `sdk/include/appid.h`: a loose program's identity is not one), before anything is asked;
* when the user already said no to that port (until a restart), and for any port during five minutes after a
  no, or ten seconds after a question closed without an answer (five minutes from the third such in a row), so that
  an app cannot ask until it gets a yes.
  A no stores nothing else: **Incoming Connections** stays undecided. Changing that switch clears both;
* for a port that a socket of somebody else or a service holds (`-EADDRINUSE`, before any question and without
  naming the holder; port 0 asks for a free one, the app's earlier one first);
* for a third-party app, for ports below 1024 and the SSH server's port.

Switching **Incoming Connections** off in Privacy, removing the app, or `firewall revoke <app>` closes the
ports, ends the connections that came in through them and drops the stored yes.

A third-party app listens **only** on a port opened for it this way: `listen`, or a datagram `bind` to a
chosen port, on any other is refused (`-EACCES`) without a question, whatever address it binds, except
127.0.0.1: there only programs of this machine reach it, so holding `net-listen` is enough and no port is
opened (a program's helper process, a test server, a language server). The general
"Incoming Connections" question is never shown to it.

### The limit of a socket

What may reach an app is also decided by the app's permission, independently of the rules and of whether the
firewall is on. When a process's socket starts to receive on a port (`listen`, a datagram `bind` or `connect`, the first
datagram it sends), `net/sock_inet.c` records it with `perm_listen_scope()`; an accepted connection takes the
record of its listener:

| Process | Its sockets hear |
|---|---|
| system app, and an installed app signed by the vendor that holds `net-listen` | anybody (the rules apply) |
| third-party app that holds `net-listen` | the local network |
| an app without `net-listen` | nobody, except answers to what it sent |

A new TCP connection or a datagram from outside that limit is dropped. A socket
keeps its limit until it is closed, also while the close is under way. Answers to the app's own UDP always
arrive. A limit is never widened on an existing socket, so an app asks before it binds. A third-party app
cannot open a raw socket.

## The command

Root only. The words follow `ufw`.

    firewall                                   # state, rules, open services, counters
    firewall enable | disable
    firewall allow 8000/tcp                    # from anywhere
    firewall allow from lan to 8000            # tcp and udp, local network only
    firewall deny from 192.0.2.7 to sshd
    firewall allow from 198.51.100.0/24        # every port
    firewall delete 2                          # by the number that status shows
    firewall limit 4                           # connections per source and port, 0 = no limit
    firewall revoke mygame                     # forget the ports the user let that app open
    firewall reload                            # read the file again after editing it

A rule is `allow|deny [from any|lan|<address>[/bits]] [to] <target>`. The target is `<port>`, `<port>/tcp`,
`<port>/udp`, `any`, `any/tcp`, `any/udp` or the name of a service; a name stands for the port that service has opened, so the rule
matches only while the service listens. A word of digits only is always a port, so an app whose id is all
digits cannot be named in a rule.

`ssh` and `http` are short for `sshd` and `httpd`, as with `ufw`: the command and System Settings store the
service's name, so `firewall allow ssh` shows as `allow from any to sshd` (`sdk/include/fw_names.h`). The rule file
takes names as they are: write `sshd` and `httpd` there.

A new rule may name only a service of the system (`sshd`, `httpd`, `sharing`) or an installed app; any other
name is refused as an **Unknown service**, so that a mistyped port does not become a rule that never matches.
This is checked where a rule is added (the command and System Settings), not where the file is read: a rule
that is stored stays valid, also after its app is removed.

A change is saved first and applies to new connections; established ones are not closed.

## System Settings

**Firewall**, after Network (`rust/c3apps/src/apps/prefs/firewall.rs`): the switch, the number of blocked
packets, the rules in the order they are tried (add, remove, move up and down) and the open ports of services
and apps. **Add...** opens the **Add rule** dialog, a window of its own over System Settings; **Port or
service** takes a port, the name of a service (with the same short names as the command) or the id of an
installed app. The switch and the rules are a draft: **Apply** asks an administrator once (action `firewall`) and
saves them, **Revert** drops them. **Revoke** takes an app's port back at once, without a password, as it only
takes rights away. The page reads and writes through `c3_fw_get`, `c3_fw_set` and `c3_fw_revoke`
(`net/fw_ui.c`), which answer System Settings only.

## The rule file

`/etc/firewall.conf`, read before the first network interface exists and written by the command (to
`firewall.conf.new`, then renamed over the old file). One entry per line, `#` starts a comment:

    enabled yes
    limit 8
    allow from lan to 8000/tcp
    deny from any to sshd

In the file a rule with `from` also needs its `to` (the command may leave it out), so that a line cut short
cannot open more than it meant. Every line ends with a newline, the last one too, and the file holds no NUL
byte; a file that breaks either rule is damaged, so "to 8000" cut to "to 8" opens nothing. Keep that in mind
when you edit the file by hand. Before a file is written, its text is read back with
the same parser and must give the same rules and stored yeses; otherwise nothing is saved.

A missing file means: enabled, no rules, limit 8. **A damaged file never opens
the machine**: if any line cannot be read, or the file breaks one of those two rules, the firewall is enabled
and only the `deny` rules of the file are used; if the whole file cannot be read (or is larger than 4096 bytes), it is enabled without rules. The kernel log says so. The rules in use then
lack what the file says, so before the next change is saved over it, the damaged file is copied to
`/etc/firewall.conf.damaged` (a later one replaces the copy) and the log names it. If it cannot be copied,
the change is not saved: move the file away, then `firewall reload`.

**Out of memory** while the file is read (at start or on `firewall reload`) is not damage: the rules already in
use stay (at start: the defaults), and nothing is saved until the file has been read. The next change reads it
first; while that fails the change is refused, and System Settings says that the firewall cannot be read.

The earlier `/etc/firewall` is no longer read; the kernel log points to the new file if only the old one is
there.

## The connection limit

Apart from the rules, `sshd` and `httpd` close a connection when one source address already holds `limit`
connections to that port (`net_allowed()`, right after `accept`). It applies whether the firewall is enabled
or not.

## Limits

| What | Value |
|---|---|
| Rules | 32 |
| Open ports of services and apps at once | 16 |
| Stored yeses for apps | 16 |
| Outgoing UDP exchanges remembered | 64; each for 3 minutes after its last packet, the oldest is forgotten first |
| Refused traffic in the log | one line in 10 s |

The `Dropped` counter counts what was addressed to this machine; refused broadcast and multicast traffic is
not counted.

## Not there (Planned or left out)

Rules for outgoing traffic, forwarding and NAT, rate limits and IPv6 (the stack has none) are not
implemented. 

## Tests

`make -C tests/host` runs `tests/host/firewall_test.c` against `net/fw_core.c` and `net/fw_ask.c` (rule text, the file,
app ids, the names of the services, packet headers, decisions, UDP answers, the limits of sockets, the one open question). `tests/cases/21_http_firewall.py` checks allow and deny from outside the
guest, the damaged file and its copy, and a reboot. `tests/cases/35_firewall_page.py` drives the Settings page and its dialog window. `tests/cases/34_app_ports.py` installs a third-party app and takes it
through the prompt: the port opens to the local network only (also with the firewall off), nobody else gets it,
it closes with the app, switching the permission off resets the connection, and a no is remembered. It also
stores a yes for an app whose id starts with a digit and reads the file again.
