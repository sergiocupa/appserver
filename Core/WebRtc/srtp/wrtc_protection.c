//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (srtp): protecao do pacote por sessao. Ver o .h.

#include "srtp/wrtc_protection.h"
#include "srtp/wrtc_srtp.h"
#include "rtp/wrtc_rtp_crc.h"
#include <string.h>

static WrtcCounter g_alive = WRTC_COUNTER("WrtcProtection");

struct WrtcProtection
{
    int                    mode;
    uint8_t                ext_crc;
    WrtcSrtp*              srtp;          /* CIFRADO e AUTENTICADO */
    WrtcProtectionCounters ct;
};

size_t wrtc_protection_salt(int mode)
{
    return mode == WRTC_PROTECTION_CIPHERED ? 12 : mode == WRTC_PROTECTION_AUTHENTICATED ? 14 : 0;
}

const char* wrtc_protection_text(int mode)
{
    switch (mode)
    {
        case WRTC_PROTECTION_CIPHERED:     return "encrypted (SRTP AES-GCM)";
        case WRTC_PROTECTION_AUTHENTICATED: return "authenticated (null SRTP + HMAC-SHA1-80)";
        case WRTC_PROTECTION_VERIFIED:  return "verified (CRC32c)";
        case WRTC_PROTECTION_OPEN:      return "open";
        default:                        return "?";
    }
}

WrtcProtection* wrtc_protection_create(const WrtcProtectionConfig* c)
{
    if (!c) return NULL;
    int key = c->mode == WRTC_PROTECTION_CIPHERED || c->mode == WRTC_PROTECTION_AUTHENTICATED;
    if (!key && c->mode != WRTC_PROTECTION_VERIFIED && c->mode != WRTC_PROTECTION_OPEN) return NULL;
    if (key && (!c->local_key || !c->local_salt || !c->remote_key || !c->remote_salt)) return NULL;
    if (c->mode == WRTC_PROTECTION_VERIFIED && (c->ext_crc < 1 || c->ext_crc > 14)) return NULL;
    WrtcProtection* p = (WrtcProtection*)wrtc_alloc_zero(sizeof *p);
    if (!p) return NULL;
    wrtc_counter_add(&g_alive);
    p->mode = c->mode;
    p->ext_crc = c->ext_crc;
    if (key)
    {
        int profile = c->mode == WRTC_PROTECTION_CIPHERED ? WRTC_SRTP_PROFILE_AEAD_GCM : WRTC_SRTP_PROFILE_NULL_80;
        p->srtp = wrtc_srtp_create(profile, c->local_key, c->local_salt, c->remote_key, c->remote_salt);
        if (!p->srtp) { wrtc_protection_destroy(p); return NULL; }
    }
    return p;
}

void wrtc_protection_destroy(WrtcProtection* p)
{
    if (!p) return;
    wrtc_srtp_destroy(p->srtp);
    wrtc_free(p);
    wrtc_counter_remove(&g_alive);
}

int wrtc_protection_mode(const WrtcProtection* p) { return p ? p->mode : 0; }
const WrtcProtectionCounters* wrtc_protection_counters(const WrtcProtection* p) { return p ? &p->ct : NULL; }

static int count_input(WrtcProtection* p, int r)
{
    if (r >= 0) return r;
    if (r == WRTC_ERROR_CRYPTO) p->ct.refused_count++;
    else if (r == WRTC_ERROR_REPEATED) p->ct.repeated++;
    else p->ct.malformed++;
    return r;
}

int wrtc_protection_rtp(WrtcProtection* p, uint8_t* packet, size_t n, size_t cap)
{
    if (!p || !packet) return WRTC_ERROR_ARGUMENT;
    int r;
    switch (p->mode)
    {
        case WRTC_PROTECTION_CIPHERED:
        case WRTC_PROTECTION_AUTHENTICATED: r = wrtc_srtp_protect(p->srtp, packet, n, cap); break;
        case WRTC_PROTECTION_VERIFIED:  r = wrtc_rtp_crc_put(packet, n, cap, p->ext_crc); break;
        default:                        r = n >= 12 && (packet[0] >> 6) == 2 ? (int)n : WRTC_ERROR_FORMAT; break;
    }
    if (r >= 0) p->ct.rtp_outputs++;
    return r;
}

int wrtc_protection_rtp_open(WrtcProtection* p, uint8_t* packet, size_t n)
{
    if (!p || !packet) return WRTC_ERROR_ARGUMENT;
    int r;
    switch (p->mode)
    {
        case WRTC_PROTECTION_CIPHERED:
        case WRTC_PROTECTION_AUTHENTICATED: r = wrtc_srtp_unprotect(p->srtp, packet, n); break;
        case WRTC_PROTECTION_VERIFIED:  r = wrtc_rtp_crc_check(packet, n, p->ext_crc); if (r == WRTC_OK) r = (int)n; break;
        default:                        r = n >= 12 && (packet[0] >> 6) == 2 ? (int)n : WRTC_ERROR_FORMAT; break;
    }
    if (r >= 0) p->ct.rtp_inputs++;
    return count_input(p, r);
}

int wrtc_protection_rtcp(WrtcProtection* p, uint8_t* packet, size_t n, size_t cap)
{
    if (!p || !packet) return WRTC_ERROR_ARGUMENT;
    int r;
    switch (p->mode)
    {
        case WRTC_PROTECTION_CIPHERED:
        case WRTC_PROTECTION_AUTHENTICATED: r = wrtc_srtcp_protect(p->srtp, packet, n, cap); break;
        case WRTC_PROTECTION_VERIFIED:  r = wrtc_rtcp_crc_put(packet, n, cap); break;
        default:                        r = n >= 8 && (packet[0] >> 6) == 2 ? (int)n : WRTC_ERROR_FORMAT; break;
    }
    if (r >= 0) p->ct.rtcp_outputs++;
    return r;
}

int wrtc_protection_rtcp_open(WrtcProtection* p, uint8_t* packet, size_t n)
{
    if (!p || !packet) return WRTC_ERROR_ARGUMENT;
    int r;
    switch (p->mode)
    {
        case WRTC_PROTECTION_CIPHERED:
        case WRTC_PROTECTION_AUTHENTICATED: r = wrtc_srtcp_unprotect(p->srtp, packet, n); break;
        case WRTC_PROTECTION_VERIFIED:  r = wrtc_rtcp_crc_check(packet, n); break;
        default:                        r = n >= 8 && (packet[0] >> 6) == 2 ? (int)n : WRTC_ERROR_FORMAT; break;
    }
    if (r >= 0) p->ct.rtcp_inputs++;
    return count_input(p, r);
}
