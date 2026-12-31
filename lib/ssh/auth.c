/* SSH library: user authentication (RFC 4252), both sides. Methods: "none", "password", "publickey"
 * with ssh-ed25519 keys. Who may log in is decided by the application's callbacks. See include/ssh.h. */
#include "kernel.h"
#include "ssh.h"
#include "monocypher.h"
#include "monocypher-ed25519.h"

#define KEY_TYPE    "ssh-ed25519"
#define SERVICE     "ssh-connection"
#define SIGNED_MAX  256             /* a publickey request up to its signature, for any name we would accept */

static void sleep_until(uint32_t when)
{
    int32_t left = (int32_t)(when - ssh_port_ms());
    if (left > 0) ssh_port_sleep((uint32_t)left);
}

/* ---- client ---- */
bool ssh_auth_start(struct ssh_transport *t)
{
    uint8_t m[32];
    int n;
    struct ssh_buf b = { m, 0, sizeof(m), false };
    ssh_put_u8(&b, SSH_MSG_SERVICE_REQUEST);
    ssh_put_cstring(&b, "ssh-userauth");
    if (!ssh_send(t, m, b.len)) return false;
    for (;;) {
        if (ssh_recv(t, true) <= 0) return false;
        uint8_t type = t->payload[0];
        if (type == SSH_MSG_IGNORE || type == SSH_MSG_DEBUG || type == SSH_MSG_EXT_INFO) continue;
        if (type != SSH_MSG_SERVICE_ACCEPT) break;
        struct ssh_reader r = { t->payload + 1, t->payload_len - 1, false };
        const uint8_t *svc = ssh_get_string(&r, &n);
        if (!r.bad && ssh_string_is(svc, n, "ssh-userauth")) return true;
        break;
    }
    ssh_disconnect(t, 2, "unexpected answer to the service request");
    return false;
}

/* The server's verdict on the request just sent: 1 success, 0 failure, 2 "this key would do", -1 lost */
static int auth_reply(struct ssh_transport *t, char *methods, int max)
{
    for (;;) {
        if (ssh_recv(t, true) <= 0) return -1;
        switch (t->payload[0]) {
        case SSH_MSG_IGNORE: case SSH_MSG_DEBUG: case SSH_MSG_EXT_INFO: case SSH_MSG_USERAUTH_BANNER:
            continue;               /* a banner is the server's text for the screen: not shown */
        case SSH_MSG_USERAUTH_SUCCESS:
            return 1;
        case SSH_MSG_USERAUTH_PK_OK:
            return 2;
        case SSH_MSG_USERAUTH_FAILURE: {
            int n;
            struct ssh_reader r = { t->payload + 1, t->payload_len - 1, false };
            const uint8_t *list = ssh_get_string(&r, &n);
            if (r.bad) { ssh_disconnect(t, 2, "damaged packet"); return -1; }
            if (methods && max > 0) {
                if (n > max - 1) n = max - 1;
                memcpy(methods, list, (size_t)n);
                methods[n] = 0;
            }
            return 0;
        }
        default:
            ssh_disconnect(t, 2, "unexpected packet during login");
            return -1;
        }
    }
}

static void request_head(struct ssh_buf *b, const char *user, const char *method)
{
    ssh_put_u8(b, SSH_MSG_USERAUTH_REQUEST);
    ssh_put_cstring(b, user);
    ssh_put_cstring(b, SERVICE);
    ssh_put_cstring(b, method);
}

int ssh_auth_none(struct ssh_transport *t, const char *user, char *methods, int max)
{
    uint8_t m[128];
    struct ssh_buf b = { m, 0, sizeof(m), false };
    request_head(&b, user, "none");
    if (b.overflow || !ssh_send(t, m, b.len)) return -1;
    return auth_reply(t, methods, max);
}

int ssh_auth_password(struct ssh_transport *t, const char *user, const char *password)
{
    uint8_t m[256];
    struct ssh_buf b = { m, 0, sizeof(m), false };
    request_head(&b, user, "password");
    ssh_put_u8(&b, 0);
    ssh_put_cstring(&b, password);
    bool sent = !b.overflow && ssh_send(t, m, b.len);
    crypto_wipe(m, sizeof(m));
    if (!sent) return -1;
    int r = auth_reply(t, NULL, 0);
    return r == 2 ? 0 : r;          /* 60 here is "change your password": not supported, counts as refused */
}

int ssh_auth_pubkey(struct ssh_transport *t, const char *user, const uint8_t sk[64], const uint8_t pk[32])
{
    uint8_t m[SIGNED_MAX + 4 + SSH_SIG_BLOB_LEN], msg[4 + 32 + SIGNED_MAX], blob[SSH_KEY_BLOB_LEN], sig[64];
    ssh_key_blob(pk, blob);
    for (int sign = 0; sign < 2; sign++) {
        struct ssh_buf b = { m, 0, SIGNED_MAX, false };
        request_head(&b, user, "publickey");
        ssh_put_u8(&b, (uint8_t)sign);
        ssh_put_cstring(&b, KEY_TYPE);
        ssh_put_string(&b, blob, sizeof(blob));
        if (b.overflow) return -1;
        if (sign) {
            /* the signature covers string session_id followed by the request up to here (RFC 4252 section 7) */
            struct ssh_buf s = { msg, 0, sizeof(msg), false };
            ssh_put_string(&s, t->session_id, 32);
            ssh_put(&s, m, b.len);
            crypto_ed25519_sign(sig, sk, msg, (size_t)s.len);
            b.cap = sizeof(m);
            ssh_put_u32(&b, SSH_SIG_BLOB_LEN);
            ssh_put_cstring(&b, KEY_TYPE);
            ssh_put_string(&b, sig, 64);
        }
        if (b.overflow || !ssh_send(t, m, b.len)) return -1;
        int r = auth_reply(t, NULL, 0);
        if (sign) return r == 2 ? 0 : r;
        if (r != 2) return r == 1 ? -1 : r;     /* a query cannot log anybody in */
    }
    return -1;
}

/* ---- server ---- */

/* User names come from the network: keep only what an account name can contain, so that the
 * name is safe to look up and to print. Anything else becomes "*", which is never an account. */
static void clean_user_name(char *out, const uint8_t *user, int len)
{
    bool ok = len > 0 && len < SSH_USER_MAX;
    for (int i = 0; ok && i < len; i++) {
        uint8_t c = user[i];
        ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    }
    if (ok) { memcpy(out, user, (size_t)len); out[len] = 0; }
    else strcpy(out, "*");
}

static bool has_zero(const uint8_t *p, int n)
{
    for (int i = 0; i < n; i++)
        if (!p[i]) return true;
    return false;
}

static bool signature_ok(struct ssh_transport *t, int signed_len, const uint8_t key[32], const uint8_t sig[64])
{
    uint8_t msg[4 + 32 + SIGNED_MAX];
    struct ssh_buf b = { msg, 0, sizeof(msg), false };
    ssh_put_string(&b, t->session_id, 32);
    ssh_put(&b, t->payload, signed_len);
    return !b.overflow && crypto_ed25519_check(sig, key, msg, (size_t)b.len) == 0;
}

bool ssh_auth_serve(struct ssh_transport *t, const struct ssh_auth_ops *ops, void *ctx,
                    const struct ssh_auth_cfg *cfg, char name[SSH_USER_MAX])
{
    uint8_t m[96];
    struct ssh_buf b;
    int n, failures = 0;

    for (;;) {
        if (ssh_recv(t, true) <= 0) return false;
        if (t->payload[0] == SSH_MSG_IGNORE || t->payload[0] == SSH_MSG_DEBUG) continue;
        break;
    }
    if (t->payload[0] != SSH_MSG_SERVICE_REQUEST) return false;
    struct ssh_reader r = { t->payload + 1, t->payload_len - 1, false };
    const uint8_t *svc = ssh_get_string(&r, &n);
    if (r.bad || !ssh_string_is(svc, n, "ssh-userauth")) return false;
    b = (struct ssh_buf){ m, 0, sizeof(m), false };
    ssh_put_u8(&b, SSH_MSG_SERVICE_ACCEPT);
    ssh_put_cstring(&b, "ssh-userauth");
    if (!ssh_send(t, m, b.len)) return false;

    for (int requests = 0; ; ) {
        char pw[64];
        if (t->timed && (int32_t)(ssh_port_ms() - t->deadline) > 0) return false;
        if (ssh_recv(t, true) <= 0) return false;
        if (t->payload[0] == SSH_MSG_IGNORE || t->payload[0] == SSH_MSG_DEBUG) continue;
        if (t->payload[0] != SSH_MSG_USERAUTH_REQUEST) return false;
        if (++requests > cfg->max_requests) { ssh_disconnect(t, 2, "Too many authentication requests"); return false; }
        uint32_t arrived = ssh_port_ms(), delay = 0;
        r = (struct ssh_reader){ t->payload + 1, t->payload_len - 1, false };
        int ulen, slen, mlen, plen = 0;
        const uint8_t *user = ssh_get_string(&r, &ulen);
        const uint8_t *service = ssh_get_string(&r, &slen);
        const uint8_t *method = ssh_get_string(&r, &mlen);
        if (r.bad) return false;
        if (!ssh_string_is(service, slen, SERVICE)) { ssh_disconnect(t, 7, "only ssh-connection is available"); return false; }
        clean_user_name(name, user, ulen);

        /* Every path below takes the same steps for an unknown user as for a known one, and a
         * failure is answered a fixed time after the request arrived, never sooner. */
        const char *how = NULL;         /* method of a request that counts as an attempt */
        bool ok = false;
        if (ssh_string_is(method, mlen, "password")) {
            bool change = ssh_get_u8(&r);
            const uint8_t *p = ssh_get_string(&r, &plen);
            if (r.bad) return false;
            how = "password";
            delay = cfg->delay_password_ms;
            /* with password logins switched off nobody is checked, so everybody gets the same answer */
            if (ops->password && !change && plen < (int)sizeof(pw) && !has_zero(p, plen)) {
                memcpy(pw, p, (size_t)plen); pw[plen] = 0;
                ok = ops->password(ctx, name, pw);
                crypto_wipe(pw, sizeof(pw));
            }
        } else if (ssh_string_is(method, mlen, "publickey")) {
            int alen, blen, siglen;
            bool has_sig = ssh_get_u8(&r);
            const uint8_t *alg = ssh_get_string(&r, &alen);
            const uint8_t *blob = ssh_get_string(&r, &blen);
            int signed_len = (int)(r.p - t->payload);
            if (r.bad) return false;
            const uint8_t *key = ssh_key_from_blob(blob, blen, 32);
            bool usable = key && blen == SSH_KEY_BLOB_LEN && ssh_string_is(alg, alen, KEY_TYPE) &&
                          signed_len <= SIGNED_MAX && ops->pubkey && ops->pubkey(ctx, name, key);
            delay = cfg->delay_pubkey_ms;
            if (usable && !has_sig) {
                /* the client asks whether signing with this key would be worth it: it would */
                b = (struct ssh_buf){ m, 0, sizeof(m), false };
                ssh_put_u8(&b, SSH_MSG_USERAUTH_PK_OK);
                ssh_put_string(&b, alg, alen);
                ssh_put_string(&b, blob, blen);
                if (b.overflow || !ssh_send(t, m, b.len)) return false;
                continue;
            }
            /* A refused query is not an attempt (a client with several keys must not lock itself out;
             * max_requests bounds the probing) but it is answered as slowly as a failure. */
            if (!has_sig) sleep_until(arrived + delay);
            else how = "publickey";
            if (has_sig) {
                const uint8_t *sigblob = ssh_get_string(&r, &siglen);
                if (r.bad) return false;
                const uint8_t *sig = siglen == SSH_SIG_BLOB_LEN ? ssh_key_from_blob(sigblob, siglen, 64) : NULL;
                ok = usable && sig && signature_ok(t, signed_len, key, sig);
            }
        }
        /* "none" (every client starts with it) and unknown methods get the list and are not counted */

        if (ok) {
            uint8_t success = SSH_MSG_USERAUTH_SUCCESS;
            if (ops->result) ops->result(ctx, name, how, true);
            return ssh_send(t, &success, 1);
        }
        if (how) {
            failures++;
            bool drop = ops->result && ops->result(ctx, name, how, false);
            sleep_until(arrived + delay);
            if (drop || failures >= cfg->max_tries) { ssh_disconnect(t, 2, "Too many authentication failures"); return false; }
        }
        b = (struct ssh_buf){ m, 0, sizeof(m), false };
        ssh_put_u8(&b, SSH_MSG_USERAUTH_FAILURE);
        ssh_put_cstring(&b, ops->password ? "publickey,password" : "publickey");
        ssh_put_u8(&b, 0);
        if (!ssh_send(t, m, b.len)) return false;
    }
}
