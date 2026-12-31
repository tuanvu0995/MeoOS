/* SSH library: ed25519 keys and their text formats (public key lines, OpenSSH private key files,
 * known_hosts, fingerprints). Everything here works on memory: reading the file, and checking who owns
 * it and who may write it, is the caller's part. See include/ssh.h. */
#include "kernel.h"
#include "ssh.h"
#include "monocypher.h"
#include "monocypher-ed25519.h"

#define KEY_TYPE "ssh-ed25519"

/* ---- base64 ---- */
static const char b64_chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64_value(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* Accepts exactly one spelling of every byte string: full groups of four, '=' only as padding at
 * the very end, and zero in the bits that padding leaves unused. */
int ssh_b64_decode(const char *in, int len, uint8_t *out, int max)
{
    int n = 0;
    if (len <= 0 || len % 4) return -1;
    for (int i = 0; i < len; i += 4) {
        int pad = 0, v[4];
        for (int j = 0; j < 4; j++) {
            char c = in[i + j];
            if (c == '=' && i + 4 == len && j >= 2) { pad++; v[j] = 0; continue; }
            if (pad || (v[j] = b64_value(c)) < 0) return -1;      /* nothing may follow a '=' */
        }
        uint32_t w = (uint32_t)v[0] << 18 | (uint32_t)v[1] << 12 | (uint32_t)v[2] << 6 | (uint32_t)v[3];
        if ((pad == 1 && (w & 0xFF)) || (pad == 2 && (w & 0xFFFF))) return -1;
        if (n + 3 - pad > max) return -1;
        out[n++] = (uint8_t)(w >> 16);
        if (pad < 2) out[n++] = (uint8_t)(w >> 8);
        if (pad < 1) out[n++] = (uint8_t)w;
    }
    return n;
}

int ssh_b64_encode(const uint8_t *in, int len, char *out, int max)
{
    int n = 0;
    if (len < 0 || (len + 2) / 3 * 4 + 1 > max) return -1;
    for (int i = 0; i < len; i += 3) {
        int left = len - i;
        uint32_t w = (uint32_t)in[i] << 16 | (left > 1 ? (uint32_t)in[i + 1] << 8 : 0) | (left > 2 ? in[i + 2] : 0);
        out[n++] = b64_chars[w >> 18];
        out[n++] = b64_chars[(w >> 12) & 63];
        out[n++] = left > 1 ? b64_chars[(w >> 6) & 63] : '=';
        out[n++] = left > 2 ? b64_chars[w & 63] : '=';
    }
    out[n] = 0;
    return n;
}

/* ---- public keys ---- */
static const uint8_t blob_head[19] = { 0, 0, 0, 11, 's', 's', 'h', '-', 'e', 'd', '2', '5', '5', '1', '9', 0, 0, 0, 32 };

void ssh_key_blob(const uint8_t pk[32], uint8_t blob[SSH_KEY_BLOB_LEN])
{
    memcpy(blob, blob_head, sizeof(blob_head));
    memcpy(blob + sizeof(blob_head), pk, 32);
}

const uint8_t *ssh_key_from_blob(const uint8_t *blob, int len, int want)
{
    int n;
    struct ssh_reader r = { blob, len, false };
    const uint8_t *alg = ssh_get_string(&r, &n);
    bool alg_ok = ssh_string_is(alg, n, KEY_TYPE);
    const uint8_t *data = ssh_get_string(&r, &n);
    return !r.bad && alg_ok && n == want && r.left == 0 ? data : NULL;
}

void ssh_key_fingerprint(const uint8_t pk[32], char out[SSH_FP_MAX])
{
    uint8_t blob[SSH_KEY_BLOB_LEN], digest[32];
    struct sha256 h;
    ssh_key_blob(pk, blob);
    sha256_init(&h);
    sha256_update(&h, blob, sizeof(blob));
    sha256_final(&h, digest);
    memcpy(out, "SHA256:", 7);
    ssh_b64_encode(digest, 32, out + 7, SSH_FP_MAX - 7);     /* 44 characters, the last one padding */
    out[7 + 43] = 0;
}

static bool blank(char c) { return c == ' ' || c == '\t'; }

/* Lines with options, other key types or damaged base64 never parse */
bool ssh_key_parse_line(const char *line, uint8_t pk[32])
{
    uint8_t blob[SSH_KEY_BLOB_LEN];
    int len = 0;
    while (blank(*line)) line++;
    if (strncmp(line, KEY_TYPE, 11) || !blank(line[11])) return false;
    line += 11;
    while (blank(*line)) line++;
    while (line[len] && !blank(line[len]) && line[len] != '\r' && line[len] != '\n') len++;
    if (ssh_b64_decode(line, len, blob, sizeof(blob)) != SSH_KEY_BLOB_LEN) return false;
    if (memcmp(blob, blob_head, sizeof(blob_head))) return false;
    memcpy(pk, blob + sizeof(blob_head), 32);
    return true;
}

int ssh_key_format_line(const uint8_t pk[32], char *out, int max)
{
    uint8_t blob[SSH_KEY_BLOB_LEN];
    if (max < 12 + 68 + 1) return -1;
    ssh_key_blob(pk, blob);
    memcpy(out, KEY_TYPE " ", 12);
    return 12 + ssh_b64_encode(blob, sizeof(blob), out + 12, max - 12);
}

/* Calls fn for every line of a text (without its line end, 0-terminated, at most SSH_KEY_LINE_MAX - 1
 * characters: longer lines are skipped). */
static void each_line(const char *text, int len, void (*fn)(void *ctx, const char *line), void *ctx)
{
    char line[SSH_KEY_LINE_MAX];
    int n = 0;
    bool too_long = false;
    for (int i = 0; i <= len; i++) {
        if (i < len && text[i] != '\n') {
            if (n < SSH_KEY_LINE_MAX - 1) line[n++] = text[i]; else too_long = true;
            continue;
        }
        line[n] = 0;
        if (!too_long && n) fn(ctx, line);
        n = 0; too_long = false;
    }
}

struct key_search { const uint8_t *key; bool found; };

static void key_line(void *ctx, const char *line)
{
    struct key_search *s = ctx;
    uint8_t pk[32];
    if (ssh_key_parse_line(line, pk) && crypto_verify32(pk, s->key) == 0) s->found = true;
}

/* Reads to the end even after a match, so that the time does not tell the key's position */
bool ssh_key_in_text(const char *text, int len, const uint8_t key[32])
{
    struct key_search s = { key, false };
    each_line(text, len, key_line, &s);
    return s.found;
}

/* ---- OpenSSH private key files (PROTOCOL.key), ed25519, not encrypted ---- */
#define PRIV_BEGIN  "-----BEGIN OPENSSH PRIVATE KEY-----"
#define PRIV_END    "-----END OPENSSH PRIVATE KEY-----"
#define PRIV_MAGIC  "openssh-key-v1"            /* followed by a 0 byte */
#define PRIV_BIN    512

int ssh_privkey_parse(const char *text, int len, uint8_t sk[64], uint8_t pk[32])
{
    uint8_t bin[PRIV_BIN], seed[32];
    char quad[4];
    int n = 0, q = 0, rc = SSH_KEY_BAD, i = 0, slen;
    bool ended = false;

    while (i < len && (text[i] == ' ' || text[i] == '\n' || text[i] == '\r')) i++;
    if (len - i < (int)sizeof(PRIV_BEGIN) - 1 || memcmp(text + i, PRIV_BEGIN, sizeof(PRIV_BEGIN) - 1)) return SSH_KEY_BAD;
    for (i += sizeof(PRIV_BEGIN) - 1; i < len && !ended; i++) {
        char c = text[i];
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
        if (c == '-') { ended = true; break; }
        quad[q++] = c;
        if (q == 4) {
            int got = ssh_b64_decode(quad, 4, bin + n, PRIV_BIN - n);
            if (got < 0) goto out;
            n += got;
            q = 0;
        }
    }
    if (!ended || q) goto out;

    struct ssh_reader r = { bin, n, false };
    if (n < 15 || memcmp(bin, PRIV_MAGIC, 15)) goto out;
    r.p += 15; r.left -= 15;
    const uint8_t *cipher = ssh_get_string(&r, &slen);
    bool plain = ssh_string_is(cipher, slen, "none");
    const uint8_t *kdf = ssh_get_string(&r, &slen);
    plain = plain && ssh_string_is(kdf, slen, "none");
    ssh_get_string(&r, &slen);                  /* KDF options */
    uint32_t nkeys = ssh_get_u32(&r);
    const uint8_t *pub = ssh_get_string(&r, &slen);
    if (r.bad || nkeys != 1) goto out;
    if (!plain) { rc = SSH_KEY_ENCRYPTED; goto out; }
    const uint8_t *pub_key = ssh_key_from_blob(pub, slen, 32);
    if (!pub_key) { rc = SSH_KEY_TYPE; goto out; }

    const uint8_t *priv = ssh_get_string(&r, &slen);
    if (r.bad) goto out;
    r = (struct ssh_reader){ priv, slen, false };
    uint32_t check1 = ssh_get_u32(&r), check2 = ssh_get_u32(&r);
    const uint8_t *type = ssh_get_string(&r, &slen);
    bool type_ok = ssh_string_is(type, slen, KEY_TYPE);
    int pklen, sklen;
    const uint8_t *pk2 = ssh_get_string(&r, &pklen);
    const uint8_t *sk2 = ssh_get_string(&r, &sklen);
    if (r.bad || check1 != check2 || !type_ok || pklen != 32 || sklen != 64) goto out;
    /* the secret key is seed || public key; derive it again instead of trusting three copies to agree */
    memcpy(seed, sk2, 32);
    crypto_ed25519_key_pair(sk, pk, seed);      /* wipes the seed */
    if (crypto_verify32(pk, pub_key) || crypto_verify32(pk, pk2) || crypto_verify32(pk, sk2 + 32)) {
        crypto_wipe(sk, 64);
        goto out;
    }
    rc = SSH_KEY_OK;
out:
    crypto_wipe(bin, sizeof(bin));
    crypto_wipe(quad, sizeof(quad));
    return rc;
}

int ssh_privkey_format(const uint8_t seed[32], const uint8_t check[4], const char *comment, char *out, int max)
{
    uint8_t bin[PRIV_BIN], inner[200], sk[64], pk[32], blob[SSH_KEY_BLOB_LEN], s[32];
    char b64[(PRIV_BIN + 2) / 3 * 4 + 1];
    int n = -1;

    memcpy(s, seed, 32);
    crypto_ed25519_key_pair(sk, pk, s);
    ssh_key_blob(pk, blob);

    struct ssh_buf in = { inner, 0, sizeof(inner), false };
    ssh_put(&in, check, 4);
    ssh_put(&in, check, 4);
    ssh_put_cstring(&in, KEY_TYPE);
    ssh_put_string(&in, pk, 32);
    ssh_put_string(&in, sk, 64);
    ssh_put_cstring(&in, comment);
    for (uint8_t pad = 1; in.len % 8; pad++) ssh_put_u8(&in, pad);

    struct ssh_buf b = { bin, 0, sizeof(bin), false };
    ssh_put(&b, PRIV_MAGIC, 15);
    ssh_put_cstring(&b, "none");
    ssh_put_cstring(&b, "none");
    ssh_put_cstring(&b, "");
    ssh_put_u32(&b, 1);
    ssh_put_string(&b, blob, sizeof(blob));
    ssh_put_string(&b, inner, in.len);
    if (in.overflow || b.overflow) goto out;

    int blen = ssh_b64_encode(bin, b.len, b64, sizeof(b64));
    int need = (int)sizeof(PRIV_BEGIN) + blen + (blen + 69) / 70 + (int)sizeof(PRIV_END) + 1;
    if (blen < 0 || need > max) goto out;
    n = 0;
    memcpy(out, PRIV_BEGIN "\n", sizeof(PRIV_BEGIN)); n += sizeof(PRIV_BEGIN);
    for (int i = 0; i < blen; i += 70) {
        int k = blen - i < 70 ? blen - i : 70;
        memcpy(out + n, b64 + i, (size_t)k); n += k;
        out[n++] = '\n';
    }
    memcpy(out + n, PRIV_END "\n", sizeof(PRIV_END)); n += sizeof(PRIV_END);
    out[n] = 0;
out:
    crypto_wipe(bin, sizeof(bin));
    crypto_wipe(inner, sizeof(inner));
    crypto_wipe(sk, sizeof(sk));
    crypto_wipe(b64, sizeof(b64));
    return n;
}

/* ---- known_hosts ---- */
/* "host" for port 22, "[host]:port" otherwise, as OpenSSH writes it. Length, or -1. */
static int host_name(const char *host, uint16_t port, char *out, int max)
{
    int hl = (int)strlen(host), n = 0;
    if (hl + 10 > max) return -1;
    if (port == 22) { memcpy(out, host, (size_t)hl + 1); return hl; }
    out[n++] = '[';
    memcpy(out + n, host, (size_t)hl); n += hl;
    out[n++] = ']';
    out[n++] = ':';
    char digits[5];
    int d = 0;
    do { digits[d++] = (char)('0' + port % 10); port /= 10; } while (port);
    while (d) out[n++] = digits[--d];
    out[n] = 0;
    return n;
}

struct host_search { const char *name; int name_len; const uint8_t *key; bool match, other; };

static void host_line(void *ctx, const char *line)
{
    struct host_search *s = ctx;
    uint8_t pk[32];
    bool named = false;
    while (blank(*line)) line++;
    if (*line == '#' || *line == '@' || *line == '|') return;
    int hosts = 0;
    while (line[hosts] && !blank(line[hosts])) hosts++;
    for (int i = 0; i < hosts; ) {                  /* the first field is a comma-separated list of names */
        int j = i;
        while (j < hosts && line[j] != ',') j++;
        if (j - i == s->name_len && !memcmp(line + i, s->name, (size_t)s->name_len)) named = true;
        i = j + 1;
    }
    if (!named || !ssh_key_parse_line(line + hosts, pk)) return;
    if (crypto_verify32(pk, s->key) == 0) s->match = true; else s->other = true;
}

int ssh_known_hosts_check(const char *text, int len, const char *host, uint16_t port, const uint8_t pk[32])
{
    char name[80];
    struct host_search s = { name, host_name(host, port, name, sizeof(name)), pk, false, false };
    if (s.name_len < 0) return SSH_HOST_NEW;
    each_line(text, len, host_line, &s);
    return s.match ? SSH_HOST_MATCH : s.other ? SSH_HOST_CHANGED : SSH_HOST_NEW;
}

int ssh_known_hosts_line(const char *host, uint16_t port, const uint8_t pk[32], char *out, int max)
{
    int n = host_name(host, port, out, max);
    if (n < 0 || n + 1 + 12 + 68 + 2 > max) return -1;
    out[n++] = ' ';
    n += ssh_key_format_line(pk, out + n, max - n);
    out[n++] = '\n';
    out[n] = 0;
    return n;
}
