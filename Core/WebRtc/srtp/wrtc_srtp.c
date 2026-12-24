//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (srtp): SRTP e SRTCP (ver wrtc_srtp.h).

#include "srtp/wrtc_srtp.h"
#include "crypto/wrtc_crypto.h"
#include "base/wrtc_bytes.h"
#include <string.h>

#define TAG_CM   10
#define TAG_GCM  16

static WrtcCounter g_alive = WRTC_COUNTER("WrtcSrtp");

/* Chaves de sessao de um sentido e de um protocolo (RTP ou RTCP). */
typedef struct Keys
{
    WrtcAesCtr* aes;      /* AES-CM */
    WrtcHmac*   hmac;     /* AES-CM */
    WrtcAead*   gcm;      /* GCM */
    uint8_t     salt[14];
} Keys;

typedef struct Window
{
    uint64_t largest;       /* maior indice autenticado */
    uint64_t bits[2];     /* bit k: chegou o indice maior - k (k < 128) */
    int      is_started;
} Window;

typedef struct Flow
{
    int      used;
    int      finished;           /* trilha acabou: a vaga pode ir para um SSRC novo (4.2) */
    uint64_t finished_em;        /* ordem do encerramento: a mais antiga vai primeiro */
    uint32_t ssrc;
    /* RTP */
    int      started;
    uint32_t roc;
    uint16_t ult_seq;
    Window   jrtp;
    /* RTCP */
    uint32_t srtcp_index;        /* proximo a mandar */
    Window   jrtcp;
} Flow;

struct WrtcSrtp
{
    int                profile;
    Keys             env_rtp, env_rtcp, rec_rtp, rec_rtcp;
    Flow              env[WRTC_SRTP_MAX_SSRC], rec[WRTC_SRTP_MAX_SSRC];
    WrtcSrtpCounters ct;
    uint64_t           shutdowns;   /* contador que ordena os encerrados */
};

/* ------------------------------------------------------------------ chaves */

int wrtc_srtp_derive(const uint8_t master_key[16], const uint8_t* master_salt, size_t n_salt, uint8_t label, uint8_t* output, size_t n)
{
    uint8_t iv[16] = { 0 };
    if (!master_key || !master_salt || !output || (n_salt != 12 && n_salt != 14) || !n || n > 256) return WRTC_ERROR_ARGUMENT;
    memcpy(iv, master_salt, n_salt);                     /* x = sal XOR (rotulo || r), r = 0 (kdr = 0); x * 2^16 */
    iv[7] ^= label;
    WrtcAesCtr* a = wrtc_aes_ctr_create(master_key, 16);
    if (!a) return WRTC_ERROR_CRYPTO;
    memset(output, 0, n);
    int r = wrtc_aes_ctr(a, iv, output, output, n);
    wrtc_aes_ctr_destroy(a);
    return r;
}

static void keys_free(Keys* c)
{
    wrtc_aes_ctr_destroy(c->aes);
    wrtc_hmac_destroy(c->hmac);
    wrtc_aead_destroy(c->gcm);
    memset(c, 0, sizeof *c);
}

static int keys_build(Keys* c, int profile, const uint8_t* ke, const uint8_t* ks, const uint8_t* ka)
{
    memset(c, 0, sizeof *c);
    if (profile == WRTC_SRTP_PROFILE_AEAD_GCM)
    {
        memcpy(c->salt, ks, 12);
        c->gcm = wrtc_aead_gcm_create(ke, 16);
        return c->gcm ? WRTC_OK : WRTC_ERROR_CRYPTO;
    }
    memcpy(c->salt, ks, 14);
    c->aes = wrtc_aes_ctr_create(ke, 16);
    c->hmac = ka ? wrtc_hmac_sha1_create(ka, 20) : NULL;
    return c->aes && c->hmac ? WRTC_OK : WRTC_ERROR_CRYPTO;
}

/* Chaves de sessao de um sentido a partir da mestra: rotulos 0,1,2 (RTP) e 3,4,5 (RTCP). */
static int flow_dir(int profile, const uint8_t* mk, const uint8_t* ms, Keys* rtp, Keys* rtcp)
{
    uint8_t ke[16], ka[20], ks[14];
    size_t nsal = profile == WRTC_SRTP_PROFILE_AEAD_GCM ? 12 : 14;
    int r = WRTC_OK;
    for (int p = 0; p < 2 && r == WRTC_OK; p++)
    {
        uint8_t base = (uint8_t)(p * 3);
        if (wrtc_srtp_derive(mk, ms, nsal, base, ke, 16) != WRTC_OK ||
            wrtc_srtp_derive(mk, ms, nsal, (uint8_t)(base + 2), ks, nsal) != WRTC_OK ||
            (profile != WRTC_SRTP_PROFILE_AEAD_GCM && wrtc_srtp_derive(mk, ms, nsal, (uint8_t)(base + 1), ka, 20) != WRTC_OK))
            r = WRTC_ERROR_CRYPTO;
        else
            r = keys_build(p ? rtcp : rtp, profile, ke, ks, profile != WRTC_SRTP_PROFILE_AEAD_GCM ? ka : NULL);
    }
    memset(ke, 0, sizeof ke);
    memset(ka, 0, sizeof ka);
    memset(ks, 0, sizeof ks);
    return r;
}

static WrtcSrtp* fresh(int profile)
{
    if (profile != WRTC_SRTP_PROFILE_AES_CM_80 && profile != WRTC_SRTP_PROFILE_AEAD_GCM && profile != WRTC_SRTP_PROFILE_NULL_80) return NULL;
    WrtcSrtp* s = (WrtcSrtp*)wrtc_alloc_zero(sizeof(*s));
    if (!s) return NULL;
    wrtc_counter_add(&g_alive);
    s->profile = profile;
    return s;
}

WrtcSrtp* wrtc_srtp_create(int profile, const uint8_t* local_key, const uint8_t* local_salt,
                         const uint8_t* remote_key, const uint8_t* remote_salt)
{
    if (!local_key || !local_salt || !remote_key || !remote_salt) return NULL;
    WrtcSrtp* s = fresh(profile);
    if (!s) return NULL;
    if (flow_dir(profile, local_key, local_salt, &s->env_rtp, &s->env_rtcp) != WRTC_OK ||
        flow_dir(profile, remote_key, remote_salt, &s->rec_rtp, &s->rec_rtcp) != WRTC_OK)
    {
        wrtc_srtp_destroy(s);
        return NULL;
    }
    return s;
}

WrtcSrtp* wrtc_srtp_create_session(int profile, const uint8_t* ke, const uint8_t* ks, const uint8_t* ka,
                                const uint8_t* rtcp_ke, const uint8_t* rtcp_ks, const uint8_t* rtcp_ka)
{
    if (!ke || !ks || !rtcp_ke || !rtcp_ks || (profile != WRTC_SRTP_PROFILE_AEAD_GCM && (!ka || !rtcp_ka))) return NULL;
    WrtcSrtp* s = fresh(profile);
    if (!s) return NULL;
    if (keys_build(&s->env_rtp, profile, ke, ks, ka) != WRTC_OK || keys_build(&s->rec_rtp, profile, ke, ks, ka) != WRTC_OK ||
        keys_build(&s->env_rtcp, profile, rtcp_ke, rtcp_ks, rtcp_ka) != WRTC_OK ||
        keys_build(&s->rec_rtcp, profile, rtcp_ke, rtcp_ks, rtcp_ka) != WRTC_OK)
    {
        wrtc_srtp_destroy(s);
        return NULL;
    }
    return s;
}

void wrtc_srtp_destroy(WrtcSrtp* s)
{
    if (!s) return;
    keys_free(&s->env_rtp);
    keys_free(&s->env_rtcp);
    keys_free(&s->rec_rtp);
    keys_free(&s->rec_rtcp);
    wrtc_free(s);
    wrtc_counter_remove(&g_alive);
}

const WrtcSrtpCounters* wrtc_srtp_counters(const WrtcSrtp* s) { return s ? &s->ct : NULL; }

/* ------------------------------------------------------------------ fluxos e janela */

static Flow* flow(WrtcSrtp* s, Flow* t, uint32_t ssrc, int create)
{
    Flow* avail = NULL, *finished = NULL;
    for (int i = 0; i < WRTC_SRTP_MAX_SSRC; i++)
    {
        if (t[i].used && t[i].ssrc == ssrc) return &t[i];   /* encerrado ou nao: a janela dele vale */
        if (!t[i].used && !avail) avail = &t[i];
        if (t[i].used && t[i].finished && (!finished || t[i].finished_em < finished->finished_em)) finished = &t[i];
    }
    if (!create) return NULL;
    if (!avail && finished) { avail = finished; s->ct.ssrc_reused++; }
    if (!avail) { s->ct.ssrc_refused++; return NULL; }
    memset(avail, 0, sizeof *avail);
    avail->used = 1;
    avail->ssrc = ssrc;
    return avail;
}

int wrtc_srtp_shutdown(WrtcSrtp* s, uint32_t ssrc, int sender)
{
    if (!s) return 0;
    Flow* t = sender ? s->env : s->rec;
    for (int i = 0; i < WRTC_SRTP_MAX_SSRC; i++)
        if (t[i].used && t[i].ssrc == ssrc)
        {
            if (!t[i].finished) { t[i].finished = 1; t[i].finished_em = ++s->shutdowns; }
            return 1;
        }
    return 0;
}

long long wrtc_srtp_roc(const WrtcSrtp* s, uint32_t ssrc, int sender)
{
    if (!s) return -1;
    const Flow* t = sender ? s->env : s->rec;
    for (int i = 0; i < WRTC_SRTP_MAX_SSRC; i++)
        if (t[i].used && t[i].ssrc == ssrc && t[i].started) return t[i].roc;
    return -1;
}

/* Indice de 48 bits estimado (RFC 3711 apendice A) a partir do maior SEQ e do ROC conhecidos. */
static uint64_t estimate(const Flow* f, uint16_t seq)
{
    if (!f->started) return seq;
    uint32_t roc = f->roc, v = roc;
    int sl = f->ult_seq, sq = seq;
    if (sl < 32768) { if (sq - sl > 32768 && roc > 0) v = roc - 1; }
    else if (sl - 32768 > sq) v = roc + 1;
    return ((uint64_t)v << 16) | seq;
}

static void advance(Flow* f, uint64_t idx)
{
    if (!f->started || idx > (((uint64_t)f->roc << 16) | f->ult_seq))
    {
        f->roc = (uint32_t)(idx >> 16);
        f->ult_seq = (uint16_t)idx;
        f->started = 1;
    }
}

static int window_check(const Window* j, uint64_t i)
{
    if (!j->is_started || i > j->largest) return WRTC_OK;
    uint64_t d = j->largest - i;
    if (d >= WRTC_SRTP_WINDOW) return 1;                         /* antigo demais */
    return (j->bits[d >> 6] >> (d & 63)) & 1 ? 2 : WRTC_OK;     /* 2: repetido */
}

static void window_mark(Window* j, uint64_t i)
{
    if (!j->is_started) { j->is_started = 1; j->largest = i; j->bits[0] = 1; j->bits[1] = 0; return; }
    if (i > j->largest)
    {
        uint64_t d = i - j->largest;
        if (d >= WRTC_SRTP_WINDOW) { j->bits[0] = 0; j->bits[1] = 0; }
        else if (d >= 64) { j->bits[1] = j->bits[0] << (d - 64); j->bits[0] = 0; }
        else { j->bits[1] = (j->bits[1] << d) | (j->bits[0] >> (64 - d)); j->bits[0] <<= d; }
        j->bits[0] |= 1;
        j->largest = i;
        return;
    }
    uint64_t d = j->largest - i;
    j->bits[d >> 6] |= 1ULL << (d & 63);
}

static int refuse_window(WrtcSrtp* s, int r)
{
    if (r == 1) s->ct.old_count++;
    else s->ct.repeated++;
    return WRTC_ERROR_REPEATED;
}

/* ------------------------------------------------------------------ RTP */

/* Tamanho do cabecalho RTP (12 + CSRC + extensao) ou erro. */
static int header(const uint8_t* p, size_t n)
{
    if (n < 12 || (p[0] >> 6) != 2) return WRTC_ERROR_FORMAT;
    size_t h = 12 + 4 * (size_t)(p[0] & 0x0F);
    if (p[0] & 0x10)
    {
        if (n < h + 4) return WRTC_ERROR_SHORT;
        h += 4 + 4 * (size_t)wrtc_be16(p + h + 2);
    }
    return h <= n ? (int)h : WRTC_ERROR_SHORT;
}

static void iv_cm(uint8_t iv[16], const uint8_t salt[14], uint32_t ssrc, uint64_t idx)
{
    memcpy(iv, salt, 14);                                    /* k_s * 2^16 */
    iv[14] = iv[15] = 0;
    for (int i = 0; i < 4; i++) iv[4 + i] ^= (uint8_t)(ssrc >> (24 - 8 * i));        /* SSRC * 2^64 */
    for (int i = 0; i < 6; i++) iv[8 + i] ^= (uint8_t)(idx >> (40 - 8 * i));      /* i * 2^16 */
}

static void iv_gcm_rtp(uint8_t iv[12], const uint8_t salt[14], uint32_t ssrc, uint32_t roc, uint16_t seq)
{
    uint8_t b[12] = { 0, 0 };
    wrtc_put_be32(b + 2, ssrc);
    wrtc_put_be32(b + 6, roc);
    wrtc_put_be16(b + 10, seq);
    for (int i = 0; i < 12; i++) iv[i] = b[i] ^ salt[i];
}

static int tag_cm(Keys* c, const uint8_t* data, size_t n, const uint8_t* extra, size_t n_extra, uint8_t output[20])
{
    if (wrtc_hmac_begin(c->hmac) != WRTC_OK || wrtc_hmac_update(c->hmac, data, n) != WRTC_OK ||
        (n_extra && wrtc_hmac_update(c->hmac, extra, n_extra) != WRTC_OK) || wrtc_hmac_close(c->hmac, output) != WRTC_OK)
        return WRTC_ERROR_CRYPTO;
    return WRTC_OK;
}

int wrtc_srtp_protect(WrtcSrtp* s, uint8_t* p, size_t n, size_t cap)
{
    if (!s || !p) return WRTC_ERROR_ARGUMENT;
    int h = header(p, n);
    if (h < 0) { s->ct.malformed++; return h; }
    size_t tag = s->profile == WRTC_SRTP_PROFILE_AEAD_GCM ? TAG_GCM : TAG_CM;
    if (cap < n + tag) return WRTC_ERROR_SHORT;
    uint16_t seq = wrtc_be16(p + 2);
    uint32_t ssrc = wrtc_be32(p + 8);
    Flow* f = flow(s, s->env, ssrc, 1);
    if (!f) return WRTC_ERROR_SUPPORT;
    uint64_t idx = estimate(f, seq);
    uint32_t roc = (uint32_t)(idx >> 16);
    if (s->profile == WRTC_SRTP_PROFILE_AEAD_GCM)
    {
        uint8_t iv[12];
        iv_gcm_rtp(iv, s->env_rtp.salt, ssrc, roc, seq);
        int m = wrtc_aead_cipher(s->env_rtp.gcm, iv, p, (size_t)h, p + h, n - (size_t)h, p + h, cap - (size_t)h);
        if (m < 0) return m;
    }
    else
    {
        uint8_t iv[16], mac[20], r[4];
        iv_cm(iv, s->env_rtp.salt, ssrc, idx);
        if (s->profile == WRTC_SRTP_PROFILE_AES_CM_80 && wrtc_aes_ctr(s->env_rtp.aes, iv, p + h, p + h, n - (size_t)h) != WRTC_OK) return WRTC_ERROR_CRYPTO;
        wrtc_put_be32(r, roc);
        if (tag_cm(&s->env_rtp, p, n, r, 4, mac) != WRTC_OK) return WRTC_ERROR_CRYPTO;
        memcpy(p + n, mac, TAG_CM);
    }
    advance(f, idx);
    s->ct.rtp_protected++;
    return (int)(n + tag);
}

int wrtc_srtp_unprotect(WrtcSrtp* s, uint8_t* p, size_t n)
{
    if (!s || !p) return WRTC_ERROR_ARGUMENT;
    size_t tag = s->profile == WRTC_SRTP_PROFILE_AEAD_GCM ? TAG_GCM : TAG_CM;
    int h = header(p, n);
    if (h < 0 || n < (size_t)h + tag) { s->ct.malformed++; return h < 0 ? h : WRTC_ERROR_SHORT; }
    uint16_t seq = wrtc_be16(p + 2);
    uint32_t ssrc = wrtc_be32(p + 8);
    Flow* f = flow(s, s->rec, ssrc, 0);
    Flow provisional;
    if (!f) { memset(&provisional, 0, sizeof provisional); provisional.ssrc = ssrc; }   /* SSRC novo: so entra na tabela se autenticar */
    Flow* e = f ? f : &provisional;
    uint64_t idx = estimate(e, seq);
    uint32_t roc = (uint32_t)(idx >> 16);
    int j = window_check(&e->jrtp, idx);
    if (j) return refuse_window(s, j);
    size_t body = n - tag;
    if (s->profile == WRTC_SRTP_PROFILE_AEAD_GCM)
    {
        uint8_t iv[12];
        iv_gcm_rtp(iv, s->rec_rtp.salt, ssrc, roc, seq);
        int m = wrtc_aead_decipher(s->rec_rtp.gcm, iv, p, (size_t)h, p + h, n - (size_t)h, p + h, n - (size_t)h);
        if (m < 0) { s->ct.failures_authentication++; return WRTC_ERROR_CRYPTO; }
    }
    else
    {
        uint8_t iv[16], mac[20], r[4];
        wrtc_put_be32(r, roc);
        if (tag_cm(&s->rec_rtp, p, body, r, 4, mac) != WRTC_OK) return WRTC_ERROR_CRYPTO;
        if (!wrtc_equal_constant_time(mac, p + body, TAG_CM)) { s->ct.failures_authentication++; return WRTC_ERROR_CRYPTO; }
        iv_cm(iv, s->rec_rtp.salt, ssrc, idx);
        if (s->profile == WRTC_SRTP_PROFILE_AES_CM_80 && wrtc_aes_ctr(s->rec_rtp.aes, iv, p + h, p + h, body - (size_t)h) != WRTC_OK) return WRTC_ERROR_CRYPTO;
    }
    if (!f)
    {
        f = flow(s, s->rec, ssrc, 1);
        if (!f) return WRTC_ERROR_SUPPORT;                   /* tabela cheia: autenticou, mas nao ha onde guardar a janela */
    }
    window_mark(&f->jrtp, idx);
    advance(f, idx);
    f->finished = 0;                    /* o SSRC voltou, autenticado: a vaga e dele de novo */
    s->ct.rtp_unprotected++;
    return (int)body;
}

/* ------------------------------------------------------------------ RTCP */

static int rtcp_valid(const uint8_t* p, size_t n) { return n >= 8 && (p[0] >> 6) == 2; }

int wrtc_srtcp_define_index(WrtcSrtp* s, uint32_t ssrc, uint32_t idx)
{
    if (!s || idx > 0x7FFFFFFF) return WRTC_ERROR_ARGUMENT;
    Flow* f = flow(s, s->env, ssrc, 1);
    if (!f) return WRTC_ERROR_SUPPORT;
    f->srtcp_index = idx;
    return WRTC_OK;
}

int wrtc_srtcp_protect(WrtcSrtp* s, uint8_t* p, size_t n, size_t cap)
{
    if (!s || !p) return WRTC_ERROR_ARGUMENT;
    if (!rtcp_valid(p, n)) { s->ct.malformed++; return WRTC_ERROR_FORMAT; }
    size_t surplus = s->profile == WRTC_SRTP_PROFILE_AEAD_GCM ? 4 + TAG_GCM : 4 + TAG_CM;
    if (cap < n + surplus) return WRTC_ERROR_SHORT;
    uint32_t ssrc = wrtc_be32(p + 4);
    Flow* f = flow(s, s->env, ssrc, 1);
    if (!f) return WRTC_ERROR_SUPPORT;
    uint32_t idx = f->srtcp_index & 0x7FFFFFFF;
    uint8_t e[4];
    wrtc_put_be32(e, (s->profile == WRTC_SRTP_PROFILE_NULL_80 ? 0u : 0x80000000u) | idx);   /* E = 1: cifrado */
    if (s->profile == WRTC_SRTP_PROFILE_AEAD_GCM)
    {
        uint8_t iv[12], b[12] = { 0, 0 }, aad[12];
        wrtc_put_be32(b + 2, ssrc);
        wrtc_put_be32(b + 8, idx);
        for (int i = 0; i < 12; i++) iv[i] = b[i] ^ s->env_rtcp.salt[i];
        memcpy(aad, p, 8);
        memcpy(aad + 8, e, 4);
        int m = wrtc_aead_cipher(s->env_rtcp.gcm, iv, aad, 12, p + 8, n - 8, p + 8, cap - 8);
        if (m < 0) return m;
        memcpy(p + 8 + (size_t)m, e, 4);
    }
    else
    {
        uint8_t iv[16], mac[20];
        iv_cm(iv, s->env_rtcp.salt, ssrc, idx);
        if (s->profile == WRTC_SRTP_PROFILE_AES_CM_80 && wrtc_aes_ctr(s->env_rtcp.aes, iv, p + 8, p + 8, n - 8) != WRTC_OK) return WRTC_ERROR_CRYPTO;
        memcpy(p + n, e, 4);
        if (tag_cm(&s->env_rtcp, p, n + 4, NULL, 0, mac) != WRTC_OK) return WRTC_ERROR_CRYPTO;
        memcpy(p + n + 4, mac, TAG_CM);
    }
    f->srtcp_index = (idx + 1) & 0x7FFFFFFF;
    s->ct.rtcp_protected++;
    return (int)(n + surplus);
}

int wrtc_srtcp_unprotect(WrtcSrtp* s, uint8_t* p, size_t n)
{
    if (!s || !p) return WRTC_ERROR_ARGUMENT;
    int gcm = s->profile == WRTC_SRTP_PROFILE_AEAD_GCM;
    size_t surplus = gcm ? 4 + TAG_GCM : 4 + TAG_CM;
    if (!rtcp_valid(p, n) || n < 8 + surplus) { s->ct.malformed++; return WRTC_ERROR_FORMAT; }
    uint32_t ssrc = wrtc_be32(p + 4);
    size_t pos_e = gcm ? n - 4 : n - TAG_CM - 4;
    uint32_t ew = wrtc_be32(p + pos_e);
    uint32_t idx = ew & 0x7FFFFFFF;
    int ciphered = (ew >> 31) != 0;
    Flow* f = flow(s, s->rec, ssrc, 0);
    Window empty;
    memset(&empty, 0, sizeof empty);
    int j = window_check(f ? &f->jrtcp : &empty, idx);
    if (j) return refuse_window(s, j);
    size_t clear;
    if (gcm)
    {
        if (!ciphered) { s->ct.malformed++; return WRTC_ERROR_SUPPORT; }   /* SRTCP GCM so autenticado: o WebRTC nao usa */
        uint8_t iv[12], b[12] = { 0, 0 }, aad[12];
        wrtc_put_be32(b + 2, ssrc);
        wrtc_put_be32(b + 8, idx);
        for (int i = 0; i < 12; i++) iv[i] = b[i] ^ s->rec_rtcp.salt[i];
        memcpy(aad, p, 8);
        memcpy(aad + 8, p + pos_e, 4);
        int m = wrtc_aead_decipher(s->rec_rtcp.gcm, iv, aad, 12, p + 8, pos_e - 8, p + 8, pos_e - 8);
        if (m < 0) { s->ct.failures_authentication++; return WRTC_ERROR_CRYPTO; }
        clear = 8 + (size_t)m;
    }
    else
    {
        uint8_t iv[16], mac[20];
        size_t authenticated = n - TAG_CM;
        if (ciphered && s->profile == WRTC_SRTP_PROFILE_NULL_80) { s->ct.malformed++; return WRTC_ERROR_SUPPORT; }
        if (tag_cm(&s->rec_rtcp, p, authenticated, NULL, 0, mac) != WRTC_OK) return WRTC_ERROR_CRYPTO;
        if (!wrtc_equal_constant_time(mac, p + authenticated, TAG_CM)) { s->ct.failures_authentication++; return WRTC_ERROR_CRYPTO; }
        if (ciphered)
        {
            iv_cm(iv, s->rec_rtcp.salt, ssrc, idx);
            if (wrtc_aes_ctr(s->rec_rtcp.aes, iv, p + 8, p + 8, pos_e - 8) != WRTC_OK) return WRTC_ERROR_CRYPTO;
        }
        clear = pos_e;
    }
    if (!f)
    {
        f = flow(s, s->rec, ssrc, 1);
        if (!f) return WRTC_ERROR_SUPPORT;
    }
    window_mark(&f->jrtcp, idx);
    s->ct.rtcp_unprotected++;
    return (int)clear;
}
