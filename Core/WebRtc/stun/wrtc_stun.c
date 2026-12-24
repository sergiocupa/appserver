//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 2 (stun): mensagens STUN (ver wrtc_stun.h).

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "stun/wrtc_stun.h"
#include "base/wrtc_crc.h"
#include "crypto/wrtc_crypto.h"
#include <string.h>

#define FINGERPRINT_XOR 0x5354554Eu     /* "STUN" */

/* ------------------------------------------------------------------ tipo */

uint16_t wrtc_stun_type(uint16_t metodo, uint8_t cls)
{
    /* bits do metodo M11..M0 e da classe C1 C0 intercalados: M11-M7 C1 M6-M4 C0 M3-M0 */
    return (uint16_t)((metodo & 0x000F) | ((metodo & 0x0070) << 1) | ((metodo & 0x0F80) << 2) |
                      ((cls & 1) << 4) | ((cls & 2) << 7));
}

void wrtc_stun_type_of(uint16_t type, uint16_t* metodo, uint8_t* cls)
{
    if (metodo) *metodo = (uint16_t)((type & 0x000F) | ((type & 0x00E0) >> 1) | ((type & 0x3E00) >> 2));
    if (cls) *cls = (uint8_t)(((type >> 4) & 1) | ((type >> 7) & 2));
}

/* ------------------------------------------------------------------ leitura */

int wrtc_stun_looks_like(const void* data, size_t n)
{
    const uint8_t* p = (const uint8_t*)data;
    if (!p || n < WRTC_STUN_HEADER || (p[0] & 0xC0) != 0) return 0;
    if (wrtc_be32(p + 4) != WRTC_STUN_COOKIE) return 0;
    uint16_t len = wrtc_be16(p + 2);
    return (len & 3) == 0 && (size_t)len + WRTC_STUN_HEADER == n;
}

int wrtc_stun_read(WrtcStunMsg* m, const void* data, size_t n)
{
    const uint8_t* p = (const uint8_t*)data;
    if (!m) return WRTC_ERROR_ARGUMENT;
    memset(m, 0, sizeof(*m));
    m->pos_integrity = -1;
    if (!wrtc_stun_looks_like(data, n)) return WRTC_ERROR_FORMAT;
    m->bytes = p;
    m->n = n;
    wrtc_stun_type_of(wrtc_be16(p), &m->metodo, &m->cls);
    memcpy(m->tid, p + 8, 12);

    size_t pos = WRTC_STUN_HEADER;
    while (pos < n)
    {
        if (n - pos < 4) return WRTC_ERROR_FORMAT;
        uint16_t type = wrtc_be16(p + pos);
        uint16_t len = wrtc_be16(p + pos + 2);
        size_t busy = ((size_t)len + 3) & ~(size_t)3;
        if (busy > n - pos - 4) return WRTC_ERROR_FORMAT;
        size_t value = pos + 4;

        if (type == WRTC_STUN_A_FINGERPRINT)
        {
            /* tem de ser o ultimo, com 4 bytes, e o CRC tem de conferir */
            if (len != 4 || value + 4 != n) return WRTC_ERROR_FORMAT;
            uint8_t cab[4];
            memcpy(cab, p, 4);
            wrtc_put_be16(cab + 2, (uint16_t)(value + 4 - WRTC_STUN_HEADER));   /* o proprio campo de tamanho ja inclui a FINGERPRINT */
            uint32_t crc = wrtc_crc32(wrtc_crc32(0, cab, 4), p + 4, pos - 4) ^ FINGERPRINT_XOR;
            if (crc != wrtc_be32(p + value)) return WRTC_ERROR_FORMAT;
            m->has_fingerprint = 1;
        }
        else if (m->pos_integrity < 0)
        {
            /* depois da MESSAGE-INTEGRITY so vale a FINGERPRINT: o resto e ignorado (RFC 8489 14.5) */
            if (type == WRTC_STUN_A_MESSAGE_INTEGRITY)
            {
                if (len != 20) return WRTC_ERROR_FORMAT;
                m->pos_integrity = (int)pos;
            }
            if (m->n_atrib >= WRTC_STUN_MAX_ATRIB) return WRTC_ERROR_SUPPORT;
            m->atrib[m->n_atrib].type = type;
            m->atrib[m->n_atrib].n = len;
            m->atrib[m->n_atrib].pos = (uint32_t)value;
            m->n_atrib++;
        }
        pos = value + busy;
    }
    return WRTC_OK;
}

const uint8_t* wrtc_stun_value(const WrtcStunMsg* m, uint16_t type, uint16_t* n)
{
    if (!m) return NULL;
    for (int i = 0; i < m->n_atrib; i++)
        if (m->atrib[i].type == type)
        {
            if (n) *n = m->atrib[i].n;
            return m->bytes + m->atrib[i].pos;
        }
    return NULL;
}

int wrtc_stun_has(const WrtcStunMsg* m, uint16_t type)
{
    return wrtc_stun_value(m, type, NULL) != NULL;
}

int wrtc_stun_u32(const WrtcStunMsg* m, uint16_t type, uint32_t* v)
{
    uint16_t n = 0;
    const uint8_t* p = wrtc_stun_value(m, type, &n);
    if (!p) return WRTC_ERROR;
    if (n != 4) return WRTC_ERROR_FORMAT;
    *v = wrtc_be32(p);
    return WRTC_OK;
}

int wrtc_stun_u64(const WrtcStunMsg* m, uint16_t type, uint64_t* v)
{
    uint16_t n = 0;
    const uint8_t* p = wrtc_stun_value(m, type, &n);
    if (!p) return WRTC_ERROR;
    if (n != 8) return WRTC_ERROR_FORMAT;
    *v = ((uint64_t)wrtc_be32(p) << 32) | wrtc_be32(p + 4);
    return WRTC_OK;
}

int wrtc_stun_text(const WrtcStunMsg* m, uint16_t type, char* buf, size_t cap)
{
    uint16_t n = 0;
    const uint8_t* p = wrtc_stun_value(m, type, &n);
    if (!buf || !cap) return WRTC_ERROR_ARGUMENT;
    buf[0] = '\0';
    if (!p) return WRTC_ERROR;
    if ((size_t)n >= cap) return WRTC_ERROR_SHORT;
    memcpy(buf, p, n);
    buf[n] = '\0';
    return WRTC_OK;
}

static int eh_xor(uint16_t type)
{
    return type == WRTC_STUN_A_XOR_MAPPED_ADDRESS || type == WRTC_STUN_A_XOR_PEER_ADDRESS || type == WRTC_STUN_A_XOR_RELAYED_ADDRESS;
}

int wrtc_stun_address(const WrtcStunMsg* m, uint16_t type, WrtcAddress* e)
{
    uint16_t n = 0;
    const uint8_t* p = wrtc_stun_value(m, type, &n);
    if (!e) return WRTC_ERROR_ARGUMENT;
    memset(e, 0, sizeof(*e));
    if (!p) return WRTC_ERROR;
    if (n < 4) return WRTC_ERROR_FORMAT;
    uint8_t family = p[1];
    size_t tam_ip = family == 0x01 ? 4 : family == 0x02 ? 16 : 0;
    if (!tam_ip || n != 4 + tam_ip) return WRTC_ERROR_FORMAT;
    e->family = family == 0x01 ? 4 : 6;
    e->port = wrtc_be16(p + 2);
    memcpy(e->ip, p + 4, tam_ip);
    if (eh_xor(type))
    {
        uint8_t mask[16];
        wrtc_put_be32(mask, WRTC_STUN_COOKIE);
        memcpy(mask + 4, m->tid, 12);
        e->port ^= (uint16_t)(WRTC_STUN_COOKIE >> 16);
        for (size_t i = 0; i < tam_ip; i++) e->ip[i] ^= mask[i];
    }
    return WRTC_OK;
}

int wrtc_stun_error(const WrtcStunMsg* m, int* code, char* reason, size_t cap)
{
    uint16_t n = 0;
    const uint8_t* p = wrtc_stun_value(m, WRTC_STUN_A_ERROR_CODE, &n);
    if (!p) return WRTC_ERROR;
    if (n < 4) return WRTC_ERROR_FORMAT;
    int cls = p[2] & 0x07, number = p[3];
    if (cls < 3 || cls > 6 || number > 99) return WRTC_ERROR_FORMAT;
    if (code) *code = cls * 100 + number;
    if (reason && cap)
    {
        size_t body = (size_t)n - 4;                       /* n >= 4 conferido acima */
        size_t k = body < cap - 1 ? body : cap - 1;
        memcpy(reason, p + 4, k);
        reason[k] = '\0';
    }
    return WRTC_OK;
}

int wrtc_stun_check_integrity(const WrtcStunMsg* m, const void* key, size_t n_key)
{
    uint8_t cab[WRTC_STUN_HEADER], mac[WRTC_SHA1_SIZE];
    if (!m || !m->bytes) return WRTC_ERROR_ARGUMENT;
    if (m->pos_integrity < 0) return WRTC_ERROR;
    size_t pos = (size_t)m->pos_integrity;
    /* o HMAC cobre tudo antes do atributo, com o tamanho do cabecalho indo ate o fim dele */
    memcpy(cab, m->bytes, WRTC_STUN_HEADER);
    wrtc_put_be16(cab + 2, (uint16_t)(pos + 24 - WRTC_STUN_HEADER));
    if (wrtc_hmac_sha1_parts(key, n_key, cab, WRTC_STUN_HEADER, m->bytes + WRTC_STUN_HEADER, pos - WRTC_STUN_HEADER, mac) != WRTC_OK)
        return WRTC_ERROR_CRYPTO;
    return wrtc_equal_constant_time(mac, m->bytes + pos + 4, WRTC_SHA1_SIZE) ? WRTC_OK : WRTC_ERROR_CRYPTO;
}

int wrtc_stun_unknown(const WrtcStunMsg* m, const uint16_t* known, int n_known, uint16_t* output, int max)
{
    int k = 0;
    if (!m) return 0;
    for (int i = 0; i < m->n_atrib; i++)
    {
        uint16_t t = m->atrib[i].type;
        if (!WRTC_STUN_REQUIRED(t)) continue;
        int knows = 0;
        for (int j = 0; j < n_known && !knows; j++) if (known[j] == t) knows = 1;
        if (knows) continue;
        if (output && k < max) output[k] = t;
        k++;
    }
    return k;
}

/* ------------------------------------------------------------------ escrita */

void wrtc_stun_new_tid(uint8_t tid[12])
{
    wrtc_random(tid, 12);
}

void wrtc_stun_begin(WrtcStunWriter* w, void* buf, size_t cap, uint16_t metodo, uint8_t cls, const uint8_t tid[12])
{
    wrtc_writer_init(&w->e, buf, cap);
    memcpy(w->tid, tid, 12);
    wrtc_write_u16(&w->e, wrtc_stun_type(metodo, cls));
    wrtc_write_u16(&w->e, 0);                     /* tamanho: preenchido no fim */
    wrtc_write_u32(&w->e, WRTC_STUN_COOKIE);
    wrtc_write_bytes(&w->e, tid, 12);
}

void wrtc_stun_put(WrtcStunWriter* w, uint16_t type, const void* value, size_t n)
{
    if (n > 0xFFFF) { w->e.error = WRTC_ERROR_ARGUMENT; return; }
    wrtc_write_u16(&w->e, type);
    wrtc_write_u16(&w->e, (uint16_t)n);
    wrtc_write_bytes(&w->e, value, n);
    wrtc_write_zeros(&w->e, ((n + 3) & ~(size_t)3) - n);
}

void wrtc_stun_put_empty(WrtcStunWriter* w, uint16_t type)
{
    wrtc_stun_put(w, type, NULL, 0);
}

void wrtc_stun_put_u32(WrtcStunWriter* w, uint16_t type, uint32_t v)
{
    uint8_t b[4];
    wrtc_put_be32(b, v);
    wrtc_stun_put(w, type, b, 4);
}

void wrtc_stun_put_u64(WrtcStunWriter* w, uint16_t type, uint64_t v)
{
    uint8_t b[8];
    wrtc_put_be32(b, (uint32_t)(v >> 32));
    wrtc_put_be32(b + 4, (uint32_t)v);
    wrtc_stun_put(w, type, b, 8);
}

void wrtc_stun_put_text(WrtcStunWriter* w, uint16_t type, const char* s)
{
    wrtc_stun_put(w, type, s, s ? strlen(s) : 0);
}

void wrtc_stun_put_address(WrtcStunWriter* w, uint16_t type, const WrtcAddress* e)
{
    uint8_t v[20];
    size_t tam_ip;
    if (!e || (e->family != 4 && e->family != 6)) { w->e.error = WRTC_ERROR_ARGUMENT; return; }
    tam_ip = e->family == 4 ? 4 : 16;
    v[0] = 0;
    v[1] = e->family == 4 ? 0x01 : 0x02;
    wrtc_put_be16(v + 2, e->port);
    memcpy(v + 4, e->ip, tam_ip);
    if (eh_xor(type))
    {
        uint8_t mask[16];
        wrtc_put_be32(mask, WRTC_STUN_COOKIE);
        memcpy(mask + 4, w->tid, 12);
        wrtc_put_be16(v + 2, (uint16_t)(e->port ^ (uint16_t)(WRTC_STUN_COOKIE >> 16)));
        for (size_t i = 0; i < tam_ip; i++) v[4 + i] ^= mask[i];
    }
    wrtc_stun_put(w, type, v, 4 + tam_ip);
}

void wrtc_stun_put_error(WrtcStunWriter* w, int code, const char* reason)
{
    uint8_t v[4 + 128];
    size_t n = reason ? strlen(reason) : 0;
    if (code < 300 || code > 699 || n > 128) { w->e.error = WRTC_ERROR_ARGUMENT; return; }
    v[0] = 0; v[1] = 0;
    v[2] = (uint8_t)(code / 100);
    v[3] = (uint8_t)(code % 100);
    if (n) memcpy(v + 4, reason, n);
    wrtc_stun_put(w, WRTC_STUN_A_ERROR_CODE, v, 4 + n);
}

int wrtc_stun_close(WrtcStunWriter* w, const void* key, size_t n_key, int fingerprint)
{
    WrtcWriter* e = &w->e;
    if (e->error) return e->error;
    if (key)
    {
        uint8_t mac[WRTC_SHA1_SIZE];
        size_t pos = e->pos;
        wrtc_write_u16_at(e, 2, (uint16_t)(pos + 24 - WRTC_STUN_HEADER));
        if (e->error) return e->error;
        if (wrtc_hmac_sha1(key, n_key, e->p, pos, mac) != WRTC_OK) return WRTC_ERROR_CRYPTO;
        wrtc_stun_put(w, WRTC_STUN_A_MESSAGE_INTEGRITY, mac, sizeof mac);
    }
    if (fingerprint)
    {
        size_t pos = e->pos;
        wrtc_write_u16_at(e, 2, (uint16_t)(pos + 8 - WRTC_STUN_HEADER));
        if (e->error) return e->error;
        wrtc_stun_put_u32(w, WRTC_STUN_A_FINGERPRINT, wrtc_crc32(0, e->p, pos) ^ FINGERPRINT_XOR);
    }
    wrtc_write_u16_at(e, 2, (uint16_t)(e->pos - WRTC_STUN_HEADER));
    return e->error ? e->error : (int)e->pos;
}

int wrtc_stun_long_term_key(const char* user, const char* realm, const char* password, uint8_t key[16])
{
    char buf[1536];
    size_t a, b, c;
    if (!user || !realm || !password || !key) return WRTC_ERROR_ARGUMENT;
    a = strlen(user); b = strlen(realm); c = strlen(password);
    if (a + b + c + 2 > sizeof buf) return WRTC_ERROR_SUPPORT;
    memcpy(buf, user, a); buf[a] = ':';
    memcpy(buf + a + 1, realm, b); buf[a + 1 + b] = ':';
    memcpy(buf + a + b + 2, password, c);
    wrtc_md5(buf, a + b + c + 2, key);
    return WRTC_OK;
}

/* ------------------------------------------------------------------ transacao */

void wrtc_stun_transaction_init(WrtcStunTransaction* t, uint64_t now_us, uint32_t rto_ms, int max_sends)
{
    wrtc_stun_new_tid(t->tid);
    t->sent = 0;
    t->max_sends = max_sends > 0 ? max_sends : 7;
    t->rto_ms = rto_ms ? rto_ms : 500;
    t->interval_ms = t->rto_ms;
    t->next_us = now_us;           /* o primeiro envio e imediato */
    t->finished = 0;
}

int wrtc_stun_transaction_step(WrtcStunTransaction* t, uint64_t now_us)
{
    if (t->finished) return t->finished < 0 ? WRTC_STUN_EXHAUSTED : WRTC_STUN_DO_WAIT;
    if (now_us < t->next_us) return WRTC_STUN_DO_WAIT;
    if (t->sent >= t->max_sends)
    {
        t->finished = -1;               /* passou a espera final sem resposta */
        return WRTC_STUN_EXHAUSTED;
    }
    t->sent++;
    if (t->sent < t->max_sends)
    {
        t->next_us = t->next_us + (uint64_t)t->interval_ms * 1000ULL;
        t->interval_ms *= 2;
    }
    else
        t->next_us = t->next_us + 16ULL * t->rto_ms * 1000ULL;     /* Rm = 16 */
    return WRTC_STUN_DO_SEND;
}

uint64_t wrtc_stun_transaction_deadline(const WrtcStunTransaction* t)
{
    return t->finished ? UINT64_MAX : t->next_us;
}

void wrtc_stun_transaction_end(WrtcStunTransaction* t)
{
    t->finished = 1;
}
