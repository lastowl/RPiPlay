#ifndef RAOP_AUTH_H
#define RAOP_AUTH_H

/* 1 when authorization is a valid RFC 2617 Digest answer for method,
 * password and the nonce this receiver issued. */
int raop_auth_digest_ok(const char *method, const char *authorization,
                        const char *password, const char *nonce);

/* 32 hex characters of fresh randomness. Returns 0 on failure. */
int raop_auth_make_nonce(char out[33]);

/* A random 4-digit code, "0000".."9999". Returns 0 on failure. */
int raop_auth_random_pin(char out[5]);

#endif
