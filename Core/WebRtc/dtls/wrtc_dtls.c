//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (dtls): DTLS-SRTP do WebRTC (ver wrtc_dtls.h).

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "dtls/wrtc_dtls.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define MS 1000ULL

static WrtcCounter g_alive = WRTC_COUNTER("WrtcDtls");

struct WrtcDtls
{
    WrtcDtlsEngine* m;
    WrtcDtlsConfig cfg;
    char           expected_fp[WRTC_FINGERPRINT_TEXT];   /* impressao do outro lado, normalizada */
    WrtcDtlsState state;
    uint64_t       limit;
    int            fingerprint_failed;
    char           reason[200];
    WrtcSrtpKeys keys;
    int            has_keys;
};

/* ------------------------------------------------------------------ papel e chaves */

int wrtc_dtls_role(WrtcSdpSetup local, WrtcSdpSetup remote, int* client)
{
    if (!client) return WRTC_ERROR_ARGUMENT;
    if (remote == WRTC_SDP_SETUP_NONE) remote = WRTC_SDP_ACTIVE;
    switch (local)
    {
        case WRTC_SDP_ACTIVE:
            if (remote == WRTC_SDP_ACTIVE) return WRTC_ERROR_FORMAT;
            *client = 1;
            return WRTC_OK;
        case WRTC_SDP_PASSIVE:
            if (remote == WRTC_SDP_PASSIVE) return WRTC_ERROR_FORMAT;
            *client = 0;
            return WRTC_OK;
        case WRTC_SDP_ACTPASS:
            if (remote == WRTC_SDP_ACTIVE) { *client = 0; return WRTC_OK; }
            if (remote == WRTC_SDP_PASSIVE) { *client = 1; return WRTC_OK; }
            return WRTC_ERROR_FORMAT;                          /* a resposta nao pode ser actpass */
        default:
            return WRTC_ERROR_FORMAT;
    }
}

size_t wrtc_srtp_material_size(int profile)
{
    switch (profile)
    {
        case WRTC_DTLS_PROFILE_AES_CM_80: return 2 * (16 + 14);
        case WRTC_DTLS_PROFILE_AEAD_GCM:  return 2 * (16 + 12);
        default:                         return 0;
    }
}

int wrtc_srtp_divide(int profile, int client, const uint8_t* material, size_t n, WrtcSrtpKeys* s)
{
    size_t k = 16, salt = profile == WRTC_DTLS_PROFILE_AEAD_GCM ? 12 : 14;
    if (!material || !s) return WRTC_ERROR_ARGUMENT;
    if (!wrtc_srtp_material_size(profile)) return WRTC_ERROR_SUPPORT;
    if (n != wrtc_srtp_material_size(profile)) return WRTC_ERROR_SHORT;
    memset(s, 0, sizeof *s);
    s->profile = profile;
    s->n_key = k;
    s->n_salt = salt;
    const uint8_t* ck = material;                       /* client_write_SRTP_master_key */
    const uint8_t* sk = material + k;                   /* server_write_SRTP_master_key */
    const uint8_t* cs = material + 2 * k;               /* client_write_SRTP_master_salt */
    const uint8_t* ss = material + 2 * k + salt;         /* server_write_SRTP_master_salt */
    memcpy(s->local_key, client ? ck : sk, k);
    memcpy(s->local_salt, client ? cs : ss, salt);
    memcpy(s->remote_key, client ? sk : ck, k);
    memcpy(s->remote_salt, client ? ss : cs, salt);
    return WRTC_OK;
}

int wrtc_dtls_looks_like(const uint8_t* d, size_t n) { return d && n >= 13 && d[0] >= 20 && d[0] <= 63; }

/* ------------------------------------------------------------------ impressao digital */

/* "ab:cd:..." ou "ABCD..." para "AB:CD:..." (32 bytes). 0 se nao for uma impressao sha-256. */
static int normalize(const char* input, char output[WRTC_FINGERPRINT_TEXT])
{
    int bytes = 0, middle = 0;
    size_t o = 0;
    for (const char* p = input; *p; p++)
    {
        if (*p == ':' && !middle) continue;
        if (!isxdigit((unsigned char)*p)) return 0;
        if (bytes == 32) return 0;
        output[o++] = (char)toupper((unsigned char)*p);
        if (middle) { bytes++; if (bytes < 32) output[o++] = ':'; }
        middle = !middle;
    }
    output[o] = '\0';
    return bytes == 32 && !middle;
}

static int check_certificate(void* ctx, const uint8_t* der, size_t n)
{
    WrtcDtls* d = (WrtcDtls*)ctx;
    char seen_fp[WRTC_FINGERPRINT_TEXT];
    if (wrtc_fingerprint_sha256(der, n, seen_fp) != WRTC_OK) return 0;
    if (wrtc_equal_constant_time(seen_fp, d->expected_fp, sizeof seen_fp)) return 1;
    d->fingerprint_failed = 1;
    return 0;
}

/* ------------------------------------------------------------------ sessao */

WrtcDtls* wrtc_dtls_create(WrtcDtlsContext* context, const WrtcDtlsConfig* cfg)
{
    if (!context || !cfg || !cfg->fingerprint_remote) return NULL;
    if (cfg->alg_remote && cfg->alg_remote[0] && strcmp(cfg->alg_remote, "sha-256") != 0 && strcmp(cfg->alg_remote, "SHA-256") != 0)
        return NULL;                                    /* so sha-256 (o que o Chrome e o Firefox usam) */
    WrtcDtls* d = (WrtcDtls*)wrtc_alloc_zero(sizeof(*d));
    if (!d) return NULL;
    wrtc_counter_add(&g_alive);
    d->cfg = *cfg;
    d->cfg.alg_remote = NULL;                           /* nao guardar ponteiros de quem chamou */
    d->cfg.fingerprint_remote = NULL;
    if (!d->cfg.limit_ms) d->cfg.limit_ms = 30000;
    if (!normalize(cfg->fingerprint_remote, d->expected_fp)) { wrtc_dtls_destroy(d); return NULL; }
    WrtcDtlsEngineConfig mc;
    memset(&mc, 0, sizeof mc);
    mc.client = cfg->client;
    mc.mtu = cfg->mtu;
    mc.timeout_initial_ms = cfg->timeout_initial_ms;
    mc.verify = check_certificate;
    mc.ctx = d;
    d->m = wrtc_dtls_engine_create(context, &mc);
    if (!d->m) { wrtc_dtls_destroy(d); return NULL; }
    return d;
}

void wrtc_dtls_destroy(WrtcDtls* d)
{
    if (!d) return;
    wrtc_dtls_engine_destroy(d->m);
    memset(&d->keys, 0, sizeof d->keys);
    wrtc_free(d);
    wrtc_counter_remove(&g_alive);
}

/* Depois de cada chamada ao motor: estado, chaves e o motivo de uma falha. */
static void follow(WrtcDtls* d)
{
    WrtcDtlsEngineState em = wrtc_dtls_engine_state(d->m);
    if (d->state == WRTC_DTLS_FAILED || d->state == WRTC_DTLS_CLOSED) return;
    if (em == WRTC_DTLS_M_FAILED)
    {
        d->state = WRTC_DTLS_FAILED;
        if (d->fingerprint_failed) snprintf(d->reason, sizeof d->reason, "peer fingerprint does not match the one in the SDP");
        else snprintf(d->reason, sizeof d->reason, "%s", wrtc_dtls_engine_reason(d->m));
        return;
    }
    if (em == WRTC_DTLS_M_CLOSED)
    {
        d->state = WRTC_DTLS_CLOSED;
        snprintf(d->reason, sizeof d->reason, "%s", wrtc_dtls_engine_reason(d->m));
        return;
    }
    if (em == WRTC_DTLS_M_CONNECTED && d->state != WRTC_DTLS_CONNECTED)
    {
        uint8_t material[60];
        int profile = wrtc_dtls_engine_srtp_profile(d->m);
        size_t n = wrtc_srtp_material_size(profile);
        if (!n || wrtc_dtls_engine_export_srtp(d->m, material, n) != WRTC_OK ||
            wrtc_srtp_divide(profile, d->cfg.client, material, n, &d->keys) != WRTC_OK)
        {
            d->state = WRTC_DTLS_FAILED;
            snprintf(d->reason, sizeof d->reason, "no SRTP profile negotiated (use_srtp)");
            wrtc_dtls_engine_close(d->m, 0);
        }
        else
        {
            d->has_keys = 1;
            d->state = WRTC_DTLS_CONNECTED;
        }
        memset(material, 0, sizeof material);
    }
}

int wrtc_dtls_init(WrtcDtls* d, uint64_t now)
{
    if (!d) return WRTC_ERROR_ARGUMENT;
    if (d->state != WRTC_DTLS_NEW) return WRTC_ERROR_STATE;
    d->state = WRTC_DTLS_CONNECTING;
    d->limit = now + (uint64_t)d->cfg.limit_ms * MS;
    int r = wrtc_dtls_engine_init(d->m, now);
    follow(d);
    return r;
}

int wrtc_dtls_receive(WrtcDtls* d, const uint8_t* data, size_t n, uint64_t now, uint8_t* output, size_t cap)
{
    if (!d || !data) return WRTC_ERROR_ARGUMENT;
    if (d->state != WRTC_DTLS_CONNECTING && d->state != WRTC_DTLS_CONNECTED) return WRTC_ERROR_STATE;
    int r = wrtc_dtls_engine_receive(d->m, data, n, now, output, cap);
    follow(d);
    return r;
}

int wrtc_dtls_read(WrtcDtls* d, uint8_t* output, size_t cap, uint64_t now)
{
    if (!d) return WRTC_ERROR_ARGUMENT;
    if (d->state != WRTC_DTLS_CONNECTED) return 0;
    int r = wrtc_dtls_engine_read(d->m, output, cap, now);
    follow(d);
    return r;
}

int wrtc_dtls_tick(WrtcDtls* d, uint64_t now)
{
    if (!d) return WRTC_ERROR_ARGUMENT;
    if (d->state == WRTC_DTLS_CONNECTING && now >= d->limit)
    {
        d->state = WRTC_DTLS_FAILED;
        snprintf(d->reason, sizeof d->reason, "handshake not finished within %u ms", d->cfg.limit_ms);
        return WRTC_OK;
    }
    if (d->state != WRTC_DTLS_CONNECTING && d->state != WRTC_DTLS_CONNECTED) return WRTC_OK;
    int r = wrtc_dtls_engine_tick(d->m, now);
    follow(d);
    return r;
}

uint64_t wrtc_dtls_deadline(const WrtcDtls* d)
{
    if (!d || (d->state != WRTC_DTLS_CONNECTING && d->state != WRTC_DTLS_CONNECTED)) return UINT64_MAX;
    uint64_t p = wrtc_dtls_engine_deadline(d->m);
    if (d->state == WRTC_DTLS_CONNECTING && d->limit < p) p = d->limit;
    return p;
}

int wrtc_dtls_next_send(WrtcDtls* d, uint8_t* buf, size_t cap)
{
    return d ? wrtc_dtls_engine_next_send(d->m, buf, cap) : WRTC_ERROR_ARGUMENT;
}

int wrtc_dtls_send(WrtcDtls* d, const void* data, size_t n, uint64_t now)
{
    if (!d) return WRTC_ERROR_ARGUMENT;
    if (d->state != WRTC_DTLS_CONNECTED) return WRTC_ERROR_STATE;
    int r = wrtc_dtls_engine_send(d->m, data, n, now);
    follow(d);
    return r;
}

int wrtc_dtls_close(WrtcDtls* d, uint64_t now)
{
    if (!d) return WRTC_ERROR_ARGUMENT;
    if (d->state == WRTC_DTLS_CLOSED || d->state == WRTC_DTLS_FAILED) return WRTC_OK;
    wrtc_dtls_engine_close(d->m, now);
    d->state = WRTC_DTLS_CLOSED;
    snprintf(d->reason, sizeof d->reason, "closed by this side");
    return WRTC_OK;
}

WrtcDtlsState wrtc_dtls_state(const WrtcDtls* d) { return d ? d->state : WRTC_DTLS_FAILED; }
const char* wrtc_dtls_reason(const WrtcDtls* d) { return d ? d->reason : ""; }
const WrtcDtlsEngine* wrtc_dtls_get_engine(const WrtcDtls* d) { return d ? d->m : NULL; }

int wrtc_dtls_srtp_keys(const WrtcDtls* d, WrtcSrtpKeys* output)
{
    if (!d || !output) return WRTC_ERROR_ARGUMENT;
    if (!d->has_keys || d->state != WRTC_DTLS_CONNECTED) return WRTC_ERROR_STATE;
    *output = d->keys;
    return WRTC_OK;
}
