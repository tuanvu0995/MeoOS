/* The environment of a program that carries the developer mark (docs/packages/developer-tools.md, "Environment"): the tools
 * of /usr/bin are found by name, and what they make for themselves stays inside ~/Developer, the one folder they
 * may write. */
#include "proc.h"

static bool given_has(char *const *given, const char *name)
{
    size_t n = strlen(name);
    for (char *const *e = given; e && *e; e++)
        if (!strncmp(*e, name, n) && (*e)[n] == '=') return true;
    return false;
}

int devenv_vars(const char *home, char *const *given, struct devenv *out)
{
    static const struct { const char *name, *below; } folder[] = {
        { "TMPDIR", "tmp" }, { "CARGO_HOME", ".cargo" }, { "RUSTUP_HOME", ".rustup" }, { "XDG_CACHE_HOME", ".cache" },
    };
    int n = 0;
    if (!given_has(given, "PATH")) {
        strlcpy(out->text[0], "PATH=/usr/bin:/bin", sizeof(out->text[0]));
        out->var[n++] = out->text[0];
    }
    if (!given_has(given, "SSL_CERT_FILE")) {
        /* cargo looks for the certificates by way of /etc/ssl, which is closed to it; this file is not */
        strlcpy(out->text[n], "SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt", sizeof(out->text[n]));
        out->var[n] = out->text[n];
        n++;
    }
    for (unsigned i = 0; i < sizeof(folder) / sizeof(folder[0]); i++) {
        if (given_has(given, folder[i].name)) continue;     /* the user's own choice, from the parent */
        ksnprintf(out->text[n], sizeof(out->text[n]), "%s=%s/Developer/%s", folder[i].name, home, folder[i].below);
        out->var[n] = out->text[n];
        n++;
    }
    return n;
}
