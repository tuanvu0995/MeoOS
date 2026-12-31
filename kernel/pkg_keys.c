/* The public keys whose signature makes a package installable. They are part of the read-only system image,
 * so nothing on the data partition can add one. The list is generated at build time (tools/c3pkg/c3pkg.mk):
 * TEST keys made on the build machine by default, or the release key given as PKG_PUBKEY=<64 hex digits>.
 * Each entry says whether the key is the OS vendor's or a third party's (struct pkg_key). */
#include "pkg.h"

const struct pkg_key pkg_keys[] = {
#include "pkg_keys.inc"
};
const int pkg_key_count = (int)(sizeof(pkg_keys) / sizeof(pkg_keys[0]));
