/* SSH server: login policy. Configuration (/etc/ssh/sshd_config), authorized_keys lookup,
 * password check and the per-address lockout table. The wire protocol stays in sshd.c. */
#pragma once
#include "kernel.h"
#include "users.h"

#define SSHD_CONFIG_PATH    "/etc/ssh/sshd_config"

enum { ROOT_LOGIN_NO = 0, ROOT_LOGIN_KEY_ONLY, ROOT_LOGIN_YES };

struct sshd_config {
    bool     password_auth;     /* PasswordAuthentication */
    uint8_t  permit_root;       /* PermitRootLogin: ROOT_LOGIN_* */
    uint16_t max_auth_tries;    /* MaxAuthTries: failed requests per connection */
    uint16_t login_grace;       /* LoginGraceTime: seconds from accept to a finished login */
    uint16_t max_startups;      /* MaxStartups: connections that have not logged in yet */
    uint16_t port;              /* Port */
};
extern struct sshd_config sshd_cfg;

void sshd_config_load(void);    /* read the file (writing a commented default if there is none) */

/* Both return true and fill *out when the login is allowed. They take about the same time for
 * existing and unknown users; the caller still pads failures to a fixed delay. */
bool sshd_auth_password(const char *name, const char *password, struct user *out);
bool sshd_auth_pubkey(const char *name, const uint8_t key[32], struct user *out);

/* Failed logins per source address (IPv4, network order). */
uint32_t sshd_lockout_remaining(uint32_t addr, bool *first);  /* seconds still locked; *first: not yet reported */
uint32_t sshd_lockout_fail(uint32_t addr);     /* count a failure; seconds locked from now (0 = not locked) */
void     sshd_lockout_clear(uint32_t addr);    /* after a successful login */

