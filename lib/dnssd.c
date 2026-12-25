/**
 *  Copyright (C) 2011-2012  Juho Vähä-Herttua
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2.1 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 */

/* These defines allow us to compile on iOS */
#ifndef __has_feature
# define __has_feature(x) 0
#endif
#ifndef __has_extension
# define __has_extension __has_feature
#endif

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <assert.h>

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "dnssdint.h"
#include "dnssd.h"
#include "global.h"
#include "compat.h"
#include "utils.h"

#include <ctype.h>
#include <dns_sd.h>

#define MAX_DEVICEID 18
#define MAX_SERVNAME 256

#if defined(HAVE_LIBDL) && !defined(__APPLE__)
# define USE_LIBDL 1
#else
# define USE_LIBDL 0
#endif

#if defined(WIN32) || USE_LIBDL
# ifdef WIN32
#  include <stdint.h>
#  if !defined(EFI32) && !defined(EFI64)
#   define DNSSD_STDCALL __stdcall
#  else
#   define DNSSD_STDCALL
#  endif
# else
#  include <dlfcn.h>
#  define DNSSD_STDCALL
# endif

typedef struct _DNSServiceRef_t *DNSServiceRef;
typedef union _TXTRecordRef_t { char PrivateData[16]; char *ForceNaturalAlignment; } TXTRecordRef;

typedef uint32_t DNSServiceFlags;
typedef int32_t  DNSServiceErrorType;

typedef void (DNSSD_STDCALL *DNSServiceRegisterReply)
    (
    DNSServiceRef                       sdRef,
    DNSServiceFlags                     flags,
    DNSServiceErrorType                 errorCode,
    const char                          *name,
    const char                          *regtype,
    const char                          *domain,
    void                                *context
    );

#else
//# include <dns_sd.h>
# define DNSSD_STDCALL
#endif

typedef DNSServiceErrorType (DNSSD_STDCALL *DNSServiceRegister_t)
        (
                DNSServiceRef                       *sdRef,
                DNSServiceFlags                     flags,
                uint32_t                            interfaceIndex,
                const char                          *name,
                const char                          *regtype,
                const char                          *domain,
                const char                          *host,
                uint16_t                            port,
                uint16_t                            txtLen,
                const void                          *txtRecord,
                DNSServiceRegisterReply             callBack,
                void                                *context
        );
typedef void (DNSSD_STDCALL *DNSServiceRefDeallocate_t)(DNSServiceRef sdRef);
typedef void (DNSSD_STDCALL *TXTRecordCreate_t)
        (
                TXTRecordRef     *txtRecord,
                uint16_t         bufferLen,
                void             *buffer
        );
typedef void (DNSSD_STDCALL *TXTRecordDeallocate_t)(TXTRecordRef *txtRecord);
typedef DNSServiceErrorType (DNSSD_STDCALL *TXTRecordSetValue_t)
        (
                TXTRecordRef     *txtRecord,
                const char       *key,
                uint8_t          valueSize,
                const void       *value
        );
typedef uint16_t (DNSSD_STDCALL *TXTRecordGetLength_t)(const TXTRecordRef *txtRecord);
typedef const void * (DNSSD_STDCALL *TXTRecordGetBytesPtr_t)(const TXTRecordRef *txtRecord);


struct dnssd_s {
#ifdef WIN32
    HMODULE module;
#elif USE_LIBDL
    void *module;
#endif

    DNSServiceRegister_t       DNSServiceRegister;
    DNSServiceRefDeallocate_t  DNSServiceRefDeallocate;
    TXTRecordCreate_t          TXTRecordCreate;
    TXTRecordSetValue_t        TXTRecordSetValue;
    TXTRecordGetLength_t       TXTRecordGetLength;
    TXTRecordGetBytesPtr_t     TXTRecordGetBytesPtr;
    TXTRecordDeallocate_t      TXTRecordDeallocate;

    TXTRecordRef raop_record;
    TXTRecordRef airplay_record;
    TXTRecordRef hap_record;

    DNSServiceRef raop_service;
    DNSServiceRef airplay_service;
    DNSServiceRef hap_service;

    char *name;
    int name_len;
    int access;                 /* see access_flags in dnssdint.h */
    char pk[2 * 32 + 1];        /* the receiver's pairing public key, hex */
    int buffered;
    char features[40];          /* features TXT override, "" for the default */
    int classic;                /* audio record without URL video */
    int ap2;                    /* profile: 0 = AirPlay 1 (AppleTV2,1), 1 = AP2 TV */
    char model[40];
    char flags[16];
    char srcvers[24];

    char *hw_addr;
    int hw_addr_len;
};



dnssd_t *
dnssd_init(const char* name, int name_len, const char* hw_addr, int hw_addr_len, int *error)
{
    dnssd_t *dnssd;

    if (error) *error = DNSSD_ERROR_NOERROR;

    dnssd = calloc(1, sizeof(dnssd_t));
    if (!dnssd) {
        if (error) *error = DNSSD_ERROR_OUTOFMEM;
        return NULL;
    }

#ifdef WIN32
    dnssd->module = LoadLibraryA("dnssd.dll");
	if (!dnssd->module) {
		if (error) *error = DNSSD_ERROR_LIBNOTFOUND;
		free(dnssd);
		return NULL;
	}
	dnssd->DNSServiceRegister = (DNSServiceRegister_t)GetProcAddress(dnssd->module, "DNSServiceRegister");
	dnssd->DNSServiceRefDeallocate = (DNSServiceRefDeallocate_t)GetProcAddress(dnssd->module, "DNSServiceRefDeallocate");
	dnssd->TXTRecordCreate = (TXTRecordCreate_t)GetProcAddress(dnssd->module, "TXTRecordCreate");
	dnssd->TXTRecordSetValue = (TXTRecordSetValue_t)GetProcAddress(dnssd->module, "TXTRecordSetValue");
	dnssd->TXTRecordGetLength = (TXTRecordGetLength_t)GetProcAddress(dnssd->module, "TXTRecordGetLength");
	dnssd->TXTRecordGetBytesPtr = (TXTRecordGetBytesPtr_t)GetProcAddress(dnssd->module, "TXTRecordGetBytesPtr");
	dnssd->TXTRecordDeallocate = (TXTRecordDeallocate_t)GetProcAddress(dnssd->module, "TXTRecordDeallocate");

	if (!dnssd->DNSServiceRegister || !dnssd->DNSServiceRefDeallocate || !dnssd->TXTRecordCreate ||
	    !dnssd->TXTRecordSetValue || !dnssd->TXTRecordGetLength || !dnssd->TXTRecordGetBytesPtr ||
	    !dnssd->TXTRecordDeallocate) {
		if (error) *error = DNSSD_ERROR_PROCNOTFOUND;
		FreeLibrary(dnssd->module);
		free(dnssd);
		return NULL;
	}
#elif USE_LIBDL
    dnssd->module = dlopen("libdns_sd.so", RTLD_LAZY);
	if (!dnssd->module) {
		if (error) *error = DNSSD_ERROR_LIBNOTFOUND;
		free(dnssd);
		return NULL;
	}
	dnssd->DNSServiceRegister = (DNSServiceRegister_t)dlsym(dnssd->module, "DNSServiceRegister");
	dnssd->DNSServiceRefDeallocate = (DNSServiceRefDeallocate_t)dlsym(dnssd->module, "DNSServiceRefDeallocate");
	dnssd->TXTRecordCreate = (TXTRecordCreate_t)dlsym(dnssd->module, "TXTRecordCreate");
	dnssd->TXTRecordSetValue = (TXTRecordSetValue_t)dlsym(dnssd->module, "TXTRecordSetValue");
	dnssd->TXTRecordGetLength = (TXTRecordGetLength_t)dlsym(dnssd->module, "TXTRecordGetLength");
	dnssd->TXTRecordGetBytesPtr = (TXTRecordGetBytesPtr_t)dlsym(dnssd->module, "TXTRecordGetBytesPtr");
	dnssd->TXTRecordDeallocate = (TXTRecordDeallocate_t)dlsym(dnssd->module, "TXTRecordDeallocate");

	if (!dnssd->DNSServiceRegister || !dnssd->DNSServiceRefDeallocate || !dnssd->TXTRecordCreate ||
	    !dnssd->TXTRecordSetValue || !dnssd->TXTRecordGetLength || !dnssd->TXTRecordGetBytesPtr ||
	    !dnssd->TXTRecordDeallocate) {
		if (error) *error = DNSSD_ERROR_PROCNOTFOUND;
		dlclose(dnssd->module);
		free(dnssd);
		return NULL;
	}
#else
    dnssd->DNSServiceRegister = &DNSServiceRegister;
    dnssd->DNSServiceRefDeallocate = &DNSServiceRefDeallocate;
    dnssd->TXTRecordCreate = &TXTRecordCreate;
    dnssd->TXTRecordSetValue = &TXTRecordSetValue;
    dnssd->TXTRecordGetLength = &TXTRecordGetLength;
    dnssd->TXTRecordGetBytesPtr = &TXTRecordGetBytesPtr;
    dnssd->TXTRecordDeallocate = &TXTRecordDeallocate;
#endif

    dnssd->name_len = name_len;
    dnssd->name = calloc(1, name_len + 1);
    if (!dnssd->name) {
        free(dnssd);
        if (error) *error = DNSSD_ERROR_OUTOFMEM;
        return NULL;
    }
    memcpy(dnssd->name, name, name_len);

    dnssd->hw_addr_len = hw_addr_len;
    dnssd->hw_addr = calloc(1, dnssd->hw_addr_len);
    if (!dnssd->hw_addr) {
        free(dnssd->name);
        free(dnssd);
        if (error) *error = DNSSD_ERROR_OUTOFMEM;
        return NULL;
    }

    memcpy(dnssd->hw_addr, hw_addr, hw_addr_len);

    snprintf(dnssd->model, sizeof(dnssd->model), "%s", AIRPLAY_MODEL);
    snprintf(dnssd->flags, sizeof(dnssd->flags), "%s", AIRPLAY_FLAGS);
    snprintf(dnssd->srcvers, sizeof(dnssd->srcvers), "%s", AIRPLAY_SRCVERS);

    return dnssd;
}

void
dnssd_destroy(dnssd_t *dnssd)
{
    if (dnssd) {
#ifdef WIN32
        FreeLibrary(dnssd->module);
#elif USE_LIBDL
        dlclose(dnssd->module);
#endif
        free(dnssd);
    }
}

void
dnssd_set_access(dnssd_t *dnssd, int access)
{
    dnssd->access = access;
}

void
dnssd_set_pk(dnssd_t *dnssd, const char *pk_hex)
{
    if (pk_hex && strlen(pk_hex) == sizeof(dnssd->pk) - 1) {
        memcpy(dnssd->pk, pk_hex, sizeof(dnssd->pk));
    }
}

void
dnssd_set_buffered(dnssd_t *dnssd, int enabled)
{
    dnssd->buffered = enabled;
}

void
dnssd_set_classic(dnssd_t *dnssd, int enabled)
{
    dnssd->classic = !!enabled;
}

void
dnssd_set_features(dnssd_t *dnssd, const char *features)
{
    if (features && *features && strlen(features) < sizeof(dnssd->features)) {
        snprintf(dnssd->features, sizeof(dnssd->features), "%s", features);
    } else {
        dnssd->features[0] = '\0';
    }
}

void
dnssd_set_profile(dnssd_t *dnssd, int ap2, const char *model,
                  const char *flags, const char *srcvers)
{
    dnssd->ap2 = ap2 ? 1 : 0;
    snprintf(dnssd->model, sizeof(dnssd->model), "%s", model && *model ? model : AIRPLAY_MODEL);
    snprintf(dnssd->flags, sizeof(dnssd->flags), "%s", flags && *flags ? flags : AIRPLAY_FLAGS);
    snprintf(dnssd->srcvers, sizeof(dnssd->srcvers), "%s", srcvers && *srcvers ? srcvers : AIRPLAY_SRCVERS);
}

static const char *
dnssd_pk(dnssd_t *dnssd)
{
    return dnssd->pk[0] ? dnssd->pk : RAOP_PK;
}

int
dnssd_register_raop(dnssd_t *dnssd, unsigned short port)
{
    /* As UxPlay advertises them: pw=true and sf 0x8c makes iOS ask the
     * receiver to show a code (/pair-pin-start); sf 0x84 makes it ask the
     * user for a password. Both then pair with /pair-setup-pin. */
    const char *pw = dnssd->access ? "true" : "false";
    const char *sf = access_is_code(dnssd->access) ? "0x8c" : dnssd->access ? "0x84" : RAOP_SF;
    char servname[MAX_SERVNAME];

    assert(dnssd);

    dnssd->TXTRecordCreate(&dnssd->raop_record, 0, NULL);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "ch", strlen(RAOP_CH), RAOP_CH);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "cn", strlen(RAOP_CN), RAOP_CN);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "da", strlen(RAOP_DA), RAOP_DA);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "et", strlen(RAOP_ET), RAOP_ET);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "vv", strlen(RAOP_VV), RAOP_VV);
    const char *ft = !dnssd->classic && (dnssd->buffered || !strcmp(dnssd->features, AP1_VIDEO_FEATURES)) &&
                     dnssd->features[0] ? dnssd->features : RAOP_FT;
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "ft", strlen(ft), ft);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "am", strlen(dnssd->model), dnssd->model);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "md", strlen(RAOP_MD), RAOP_MD);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "rhd", strlen(RAOP_RHD), RAOP_RHD);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "pw", strlen(pw), pw);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "sr", strlen(RAOP_SR), RAOP_SR);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "ss", strlen(RAOP_SS), RAOP_SS);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "sv", strlen(RAOP_SV), RAOP_SV);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "tp", strlen(RAOP_TP), RAOP_TP);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "txtvers", strlen(RAOP_TXTVERS), RAOP_TXTVERS);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "sf", strlen(sf), sf);
    const char *vs = dnssd->buffered ? dnssd->srcvers : RAOP_VS;
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "vs", strlen(vs), vs);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "vn", strlen(RAOP_VN), RAOP_VN);
    dnssd->TXTRecordSetValue(&dnssd->raop_record, "pk", strlen(dnssd_pk(dnssd)), dnssd_pk(dnssd));

    /* Convert hardware address to string */
    if (utils_hwaddr_raop(servname, sizeof(servname), dnssd->hw_addr, dnssd->hw_addr_len) < 0) {
        /* FIXME: handle better */
        return -1;
    }

    /* Check that we have bytes for 'hw@name' format */
    if (sizeof(servname) < strlen(servname) + 1 + dnssd->name_len + 1) {
        /* FIXME: handle better */
        return -2;
    }

    strncat(servname, "@", sizeof(servname)-strlen(servname)-1);
    strncat(servname, dnssd->name, sizeof(servname)-strlen(servname)-1);

    /* Register the service */
    dnssd->DNSServiceRegister(&dnssd->raop_service, 0, 0,
                              servname, "_raop._tcp",
                              NULL, NULL,
                              htons(port),
                              dnssd->TXTRecordGetLength(&dnssd->raop_record),
                              dnssd->TXTRecordGetBytesPtr(&dnssd->raop_record),
                              NULL, NULL);


    return 1;
}

int
dnssd_register_airplay(dnssd_t *dnssd, unsigned short port)
{
    char device_id[3 * MAX_HWADDR_LEN];

    assert(dnssd);

    /* Convert hardware address to string */
    if (utils_hwaddr_airplay(device_id, sizeof(device_id), dnssd->hw_addr, dnssd->hw_addr_len) < 0) {
        /* FIXME: handle better */
        return -1;
    }


    dnssd->TXTRecordCreate(&dnssd->airplay_record, 0, NULL);
    dnssd->TXTRecordSetValue(&dnssd->airplay_record, "deviceid", strlen(device_id), device_id);
    dnssd->TXTRecordSetValue(&dnssd->airplay_record, "features",
                             strlen(dnssd->features[0] ? dnssd->features : AIRPLAY_FEATURES),
                             dnssd->features[0] ? dnssd->features : AIRPLAY_FEATURES);
    char flags[32];
    snprintf(flags, sizeof(flags), "0x%lx", strtoul(dnssd->flags, NULL, 0) | access_flags(dnssd->access));
    dnssd->TXTRecordSetValue(&dnssd->airplay_record, "flags", strlen(flags), flags);
    if (dnssd->access == 2) {
        /* password mode only: a PIN/code pairing must not look like a
         * password-protected receiver (the LG set has no pw key). */
        dnssd->TXTRecordSetValue(&dnssd->airplay_record, "pw", strlen("true"), "true");
    }
    dnssd->TXTRecordSetValue(&dnssd->airplay_record, "model", strlen(dnssd->model), dnssd->model);
    dnssd->TXTRecordSetValue(&dnssd->airplay_record, "pk", strlen(dnssd_pk(dnssd)), dnssd_pk(dnssd));
    dnssd->TXTRecordSetValue(&dnssd->airplay_record, "pi", strlen(AIRPLAY_PI), AIRPLAY_PI);
    dnssd->TXTRecordSetValue(&dnssd->airplay_record, "srcvers", strlen(dnssd->srcvers), dnssd->srcvers);
    dnssd->TXTRecordSetValue(&dnssd->airplay_record, "vv", strlen(AIRPLAY_VV), AIRPLAY_VV);
    dnssd->TXTRecordSetValue(&dnssd->airplay_record, "protovers", strlen("1.1"), "1.1");
    dnssd->TXTRecordSetValue(&dnssd->airplay_record, "manufacturer", strlen(AIRPLAY_MANUFACTURER), AIRPLAY_MANUFACTURER);
    if (dnssd->ap2) {
        char group_id[64], mac[13];
        int j = 0;
        for (const char *p = device_id; *p && j < 12; p++) if (*p != ':') mac[j++] = (char) toupper((unsigned char)*p);
        mac[j] = '\0';
        snprintf(group_id, sizeof(group_id), "00000000-0000-0000-0000-%s", mac);
        dnssd->TXTRecordSetValue(&dnssd->airplay_record, "acl", strlen("0"), "0");
        dnssd->TXTRecordSetValue(&dnssd->airplay_record, "rsf", strlen("0x3"), "0x3");
        dnssd->TXTRecordSetValue(&dnssd->airplay_record, "fv", strlen(AIRPLAY_BUILD), AIRPLAY_BUILD);
        dnssd->TXTRecordSetValue(&dnssd->airplay_record, "osvers", strlen(AIRPLAY_OSVERS), AIRPLAY_OSVERS);
        dnssd->TXTRecordSetValue(&dnssd->airplay_record, "gid", strlen(group_id), group_id);
        dnssd->TXTRecordSetValue(&dnssd->airplay_record, "psi", strlen(group_id), group_id);
        dnssd->TXTRecordSetValue(&dnssd->airplay_record, "gcgl", strlen("0"), "0");
        dnssd->TXTRecordSetValue(&dnssd->airplay_record, "serialNumber", strlen(device_id), device_id);
    }

    /* Register the service */
    dnssd->DNSServiceRegister(&dnssd->airplay_service, 0, 0,
                              dnssd->name, "_airplay._tcp",
                              NULL, NULL,
                              htons(port),
                              dnssd->TXTRecordGetLength(&dnssd->airplay_record),
                              dnssd->TXTRecordGetBytesPtr(&dnssd->airplay_record),
                              NULL, NULL);

    return 1;
}

int
dnssd_register_hap(dnssd_t *dnssd, unsigned short port)
{
    char device_id[3 * MAX_HWADDR_LEN];

    assert(dnssd);

    /* HomeKit accessory record, category 31 (Television). macOS/iOS merge
     * this with the _airplay record by `id`; without it an LG-model
     * AirPlay receiver is classified as an audio-only speaker. */
    if (utils_hwaddr_airplay(device_id, sizeof(device_id), dnssd->hw_addr, dnssd->hw_addr_len) < 0)
        return -1;

    dnssd->TXTRecordCreate(&dnssd->hap_record, 0, NULL);
    dnssd->TXTRecordSetValue(&dnssd->hap_record, "c#", strlen("1"), "1");
    dnssd->TXTRecordSetValue(&dnssd->hap_record, "ci", strlen("31"), "31");
    dnssd->TXTRecordSetValue(&dnssd->hap_record, "ff", strlen("8"), "8");
    dnssd->TXTRecordSetValue(&dnssd->hap_record, "id", strlen(device_id), device_id);
    dnssd->TXTRecordSetValue(&dnssd->hap_record, "md", strlen("WEBOS"), "WEBOS");
    dnssd->TXTRecordSetValue(&dnssd->hap_record, "pv", strlen("1.1"), "1.1");
    dnssd->TXTRecordSetValue(&dnssd->hap_record, "s#", strlen("1"), "1");
    dnssd->TXTRecordSetValue(&dnssd->hap_record, "sf", strlen("0"), "0");

    dnssd->DNSServiceRegister(&dnssd->hap_service, 0, 0,
                              dnssd->name, "_hap._tcp",
                              NULL, NULL,
                              htons(port),
                              dnssd->TXTRecordGetLength(&dnssd->hap_record),
                              dnssd->TXTRecordGetBytesPtr(&dnssd->hap_record),
                              NULL, NULL);
    return 1;
}

const char *
dnssd_get_airplay_txt(dnssd_t *dnssd, int *length)
{
    *length = dnssd->TXTRecordGetLength(&dnssd->airplay_record);
    return dnssd->TXTRecordGetBytesPtr(&dnssd->airplay_record);
}

const char *
dnssd_get_name(dnssd_t *dnssd, int *length)
{
    *length = dnssd->name_len;
    return dnssd->name;
}

const char *
dnssd_get_hw_addr(dnssd_t *dnssd, int *length)
{
    *length = dnssd->hw_addr_len;
    return dnssd->hw_addr;
}

void
dnssd_unregister_raop(dnssd_t *dnssd)
{
    assert(dnssd);

    if (!dnssd->raop_service) {
        return;
    }

    /* Deallocate TXT record */
    dnssd->TXTRecordDeallocate(&dnssd->raop_record);

    dnssd->DNSServiceRefDeallocate(dnssd->raop_service);
    dnssd->raop_service = NULL;

    if (dnssd->airplay_service == NULL && dnssd->hap_service == NULL) {
        free(dnssd->name);
        free(dnssd->hw_addr);
    }
}

void
dnssd_unregister_airplay(dnssd_t *dnssd)
{
    assert(dnssd);

    if (!dnssd->airplay_service) {
        return;
    }

    /* Deallocate TXT record */
    dnssd->TXTRecordDeallocate(&dnssd->airplay_record);

    dnssd->DNSServiceRefDeallocate(dnssd->airplay_service);
    dnssd->airplay_service = NULL;

    if (dnssd->raop_service == NULL && dnssd->hap_service == NULL) {
        free(dnssd->name);
        free(dnssd->hw_addr);
    }
}

void
dnssd_unregister_hap(dnssd_t *dnssd)
{
    assert(dnssd);

    if (!dnssd->hap_service) {
        return;
    }

    dnssd->TXTRecordDeallocate(&dnssd->hap_record);
    dnssd->DNSServiceRefDeallocate(dnssd->hap_service);
    dnssd->hap_service = NULL;

    if (dnssd->raop_service == NULL && dnssd->airplay_service == NULL) {
        free(dnssd->name);
        free(dnssd->hw_addr);
    }
}