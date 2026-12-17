/*
 * Minimal libuuid-compatible declarations for the upstream libgamestream API.
 * The implementation is project-owned and uses the existing OpenSSL backend.
 */
#ifndef MLT_COMPAT_UUID_H
#define MLT_COMPAT_UUID_H

typedef unsigned char uuid_t[16];

void uuid_generate_random(uuid_t out);
void uuid_unparse(const uuid_t uu, char *out);

#endif
