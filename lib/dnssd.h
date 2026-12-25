#ifndef DNSSD_H
#define DNSSD_H

#if defined(WIN32) && defined(DLL_EXPORT)
# define DNSSD_API __declspec(dllexport)
#else
# define DNSSD_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define DNSSD_ERROR_NOERROR       0
#define DNSSD_ERROR_HWADDRLEN     1
#define DNSSD_ERROR_OUTOFMEM      2
#define DNSSD_ERROR_LIBNOTFOUND   3
#define DNSSD_ERROR_PROCNOTFOUND  4

typedef struct dnssd_s dnssd_t;

DNSSD_API dnssd_t *dnssd_init(const char *name, int name_len, const char *hw_addr, int hw_addr_len, int *error);

/* Call before registering. access: 0 open, 1 a code shown on screen,
 * 2 a password (see raop_set_access). */
DNSSD_API void dnssd_set_access(dnssd_t *dnssd, int access);
/* The `features` TXT value, e.g. "0x5A7FFEE6" (AirPlay 1) or
 * "0x7F8AD0,0x38BCB46" (AirPlay 2). Omit to keep the built-in default. */
DNSSD_API void dnssd_set_buffered(dnssd_t *dnssd, int enabled);
/* Classic music: leave URL video out of the audio service's features only.
 * Mac Music picks the classic route from that record. Call before register. */
DNSSD_API void dnssd_set_classic(dnssd_t *dnssd, int enabled);
DNSSD_API void dnssd_set_features(dnssd_t *dnssd, const char *features);
/* Identity profile: ap2=0 keeps AppleTV2,1/0x4/220.68 (AirPlay 1 LAN
 * mirroring); ap2=1 uses the LG TV values and adds the HomeKit TXT keys. */
DNSSD_API void dnssd_set_profile(dnssd_t *dnssd, int ap2, const char *model,
                                 const char *flags, const char *srcvers);
/* The receiver's pairing public key (64 hex digits); raop_set_dnssd sets it */
DNSSD_API void dnssd_set_pk(dnssd_t *dnssd, const char *pk_hex);

DNSSD_API int dnssd_register_raop(dnssd_t *dnssd, unsigned short port);
DNSSD_API int dnssd_register_airplay(dnssd_t *dnssd, unsigned short port);
DNSSD_API int dnssd_register_hap(dnssd_t *dnssd, unsigned short port);

DNSSD_API void dnssd_unregister_raop(dnssd_t *dnssd);
DNSSD_API void dnssd_unregister_airplay(dnssd_t *dnssd);
DNSSD_API void dnssd_unregister_hap(dnssd_t *dnssd);

DNSSD_API const char *dnssd_get_airplay_txt(dnssd_t *dnssd, int *length);
DNSSD_API const char *dnssd_get_name(dnssd_t *dnssd, int *length);
DNSSD_API const char *dnssd_get_hw_addr(dnssd_t *dnssd, int *length);

DNSSD_API void dnssd_destroy(dnssd_t *dnssd);

#ifdef __cplusplus
}
#endif
#endif