//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Protecao (etapa 6.3): os quatro modos de protecao da sessao direta -- cifrado (SRTP
//  GCM), autenticado (SRTP nulo + HMAC-SHA1-80), verificado (CRC32c) e aberto.

#include "cases.h"
#include "srtp/wrtc_protection.h"
#include "srtp/wrtc_srtp.h"
#include "rtp/wrtc_rtp.h"
#include "rtp/wrtc_rtcp.h"
#include "rtp/wrtc_rtp_crc.h"
#include "crypto/wrtc_crypto.h"
#include "base/wrtc_crc.h"
#include "base/wrtc_bytes.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CAP 1600

static uint32_t g_draw = 12345;
static uint32_t draws(void) { g_draw = g_draw * 1103515245u + 12345u; return g_draw >> 8; }

/* RTP de teste: carga de 'n_carga' bytes, extensao transport-cc (id 3) se pedida. */
static int build_rtp(uint8_t* buf, uint16_t seq, uint32_t ts, size_t n_payload, int with_ext, uint8_t seed)
{
    WrtcRtp r;
    uint8_t payload[1400], tcc[2];
    memset(&r, 0, sizeof r);
    for (size_t i = 0; i < n_payload; i++) payload[i] = (uint8_t)(i * 7 + seed + seq);
    r.pt = 96;
    r.seq = seq;
    r.ts = ts;
    r.ssrc = 0x11223344u;
    r.marker = (uint8_t)(seq & 1);
    r.payload = payload;
    r.n_payload = n_payload;
    if (with_ext)
    {
        wrtc_put_be16(tcc, (uint16_t)(seq ^ 0x5A5A));
        wrtc_rtp_put_ext(&r, 3, tcc, 2);
    }
    return wrtc_rtp_write(&r, buf, CAP);
}

/* Compara o que importa de dois RTP: campos, carga e o transport-cc. */
static int same_rtp(const uint8_t* a, size_t na, const uint8_t* b, size_t nb)
{
    WrtcRtp x, y;
    if (wrtc_rtp_read(&x, a, na) != WRTC_OK || wrtc_rtp_read(&y, b, nb) != WRTC_OK) return 0;
    if (x.pt != y.pt || x.seq != y.seq || x.ts != y.ts || x.ssrc != y.ssrc || x.marker != y.marker) return 0;
    if (x.n_payload != y.n_payload || (x.n_payload && memcmp(x.payload, y.payload, x.n_payload) != 0)) return 0;
    uint32_t v1 = 0, v2 = 0;
    int t1 = wrtc_rtp_ext_value(&x, 3, &v1) == WRTC_OK, t2 = wrtc_rtp_ext_value(&y, 3, &v2) == WRTC_OK;
    return t1 == t2 && v1 == v2;
}

static int build_rtcp(uint8_t* buf, uint32_t i)
{
    WrtcRtcpWriter w;
    WrtcRtcpBlock b;
    memset(&b, 0, sizeof b);
    b.ssrc = 0x55667788u;
    wrtc_rtcp_writer(&w, buf, CAP);
    wrtc_rtcp_put_sr(&w, 0x11223344u, 0x0123456789ABCDEFull + i, 1000 + i, i, i * 100, &b, 1);
    wrtc_rtcp_put_cname(&w, 0x11223344u, "test-cname");
    return w.error ? -1 : (int)w.n;
}

typedef struct Par { WrtcProtection* a; WrtcProtection* b; } Par;

static int create_par(Par* p, int mode)
{
    uint8_t k1[16], s1[14], k2[16], s2[14];
    WrtcProtectionConfig ca, cb;
    wrtc_random(k1, sizeof k1); wrtc_random(s1, sizeof s1);
    wrtc_random(k2, sizeof k2); wrtc_random(s2, sizeof s2);
    memset(&ca, 0, sizeof ca);
    ca.mode = mode; ca.local_key = k1; ca.local_salt = s1; ca.remote_key = k2; ca.remote_salt = s2; ca.ext_crc = 5;
    cb = ca;
    cb.local_key = k2; cb.local_salt = s2; cb.remote_key = k1; cb.remote_salt = s1;
    p->a = wrtc_protection_create(&ca);
    p->b = wrtc_protection_create(&cb);
    return p->a && p->b;
}

static void release_par(Par* p) { wrtc_protection_destroy(p->a); wrtc_protection_destroy(p->b); }

static const int MODES[4] = { WRTC_PROTECTION_CIPHERED, WRTC_PROTECTION_AUTHENTICATED, WRTC_PROTECTION_VERIFIED, WRTC_PROTECTION_OPEN };

/* ------------------------------------------------------------------ autenticado */

void test_protection_authenticated_null_with_hmac(TestResult* r)
{
    /* cifra nula: o pacote protegido tem a carga em claro (bytes iguais ao original) e 10 bytes
     * de tag = HMAC-SHA1(chave de autenticacao derivada pelo rotulo 1, pacote || ROC), conferido
     * aqui por conta propria; byte trocado em qualquer posicao e recusado; repetido tambem.
     * SRTCP: palavra E|indice com E = 0, tag pelo rotulo 4; E = 1 forjado e recusado sem cifrar. */
    uint8_t mk[16], ms[14], mk2[16], ms2[14], ka[20], mac[20], pkt[CAP], orig[CAP], cp[CAP];
    t_start(r);
    wrtc_random(mk, 16); wrtc_random(ms, 14); wrtc_random(mk2, 16); wrtc_random(ms2, 14);
    WrtcSrtp* a = wrtc_srtp_create(WRTC_SRTP_PROFILE_NULL_80, mk, ms, mk2, ms2);
    WrtcSrtp* b = wrtc_srtp_create(WRTC_SRTP_PROFILE_NULL_80, mk2, ms2, mk, ms);
    T_ASSERT(r, a && b, "create the null sessions");
    int n = build_rtp(orig, 1000, 90000, 200, 1, 1);
    memcpy(pkt, orig, (size_t)n);
    int np = wrtc_srtp_protect(a, pkt, (size_t)n, CAP);
    T_ASSERT(r, np == n + 10, "protected %d bytes, expected %d + 10", np, n);
    T_ASSERT(r, memcmp(pkt, orig, (size_t)n) == 0, "the null cipher cannot change the packet");
    uint8_t roc[4] = { 0, 0, 0, 0 };
    T_ASSERT(r, wrtc_srtp_derive(mk, ms, 14, 1, ka, 20) == WRTC_OK, "derive the authentication key");
    uint8_t together[CAP + 4];
    memcpy(together, pkt, (size_t)n);
    memcpy(together + n, roc, 4);
    wrtc_hmac_sha1(ka, 20, together, (size_t)n + 4, mac);
    T_ASSERT(r, memcmp(mac, pkt + n, 10) == 0, "the tag is not the RFC 3711 80-bit HMAC-SHA1");
    memcpy(cp, pkt, (size_t)np);
    T_ASSERT(r, wrtc_srtp_unprotect(b, cp, (size_t)np) == n && memcmp(cp, orig, (size_t)n) == 0, "unprotecting returns the original");
    memcpy(cp, pkt, (size_t)np);
    T_ASSERT(r, wrtc_srtp_unprotect(b, cp, (size_t)np) == WRTC_ERROR_REPEATED, "the same packet again is repeated");
    /* adulteracao: um pacote novo (seq 1001), cada byte trocado numa copia */
    n = build_rtp(orig, 1001, 90100, 300, 1, 2);
    memcpy(pkt, orig, (size_t)n);
    np = wrtc_srtp_protect(a, pkt, (size_t)n, CAP);
    int didPass = 0;
    for (int i = 0; i < np; i++)
    {
        memcpy(cp, pkt, (size_t)np);
        cp[i] ^= (uint8_t)(1u << (i & 7));
        if (wrtc_srtp_unprotect(b, cp, (size_t)np) >= 0) didPass++;
    }
    T_ASSERT(r, didPass == 0, "%d tampered packet(s) passed", didPass);
    memcpy(cp, pkt, (size_t)np);
    T_ASSERT(r, wrtc_srtp_unprotect(b, cp, (size_t)np) == n, "the right packet still passes after the tampering");
    /* SRTCP */
    uint8_t rt[CAP], rto[CAP], ka4[20];
    int nr = build_rtcp(rto, 1);
    memcpy(rt, rto, (size_t)nr);
    int nrp = wrtc_srtcp_protect(a, rt, (size_t)nr, CAP);
    T_ASSERT(r, nrp == nr + 14, "protected SRTCP %d, expected %d + 14", nrp, nr);
    T_ASSERT(r, memcmp(rt, rto, (size_t)nr) == 0 && (rt[nr] & 0x80) == 0, "null SRTCP: payload in clear and E = 0");
    wrtc_srtp_derive(mk, ms, 14, 4, ka4, 20);
    wrtc_hmac_sha1(ka4, 20, rt, (size_t)nr + 4, mac);
    T_ASSERT(r, memcmp(mac, rt + nr + 4, 10) == 0, "the SRTCP tag is not the RFC 3711 one");
    memcpy(cp, rt, (size_t)nrp);
    T_ASSERT(r, wrtc_srtcp_unprotect(b, cp, (size_t)nrp) == nr && memcmp(cp, rto, (size_t)nr) == 0, "unprotected SRTCP equal to the original");
    nr = build_rtcp(rto, 2);
    memcpy(rt, rto, (size_t)nr);
    nrp = wrtc_srtcp_protect(a, rt, (size_t)nr, CAP);
    rt[nr] |= 0x80;                                           /* E = 1 forjado: tentaria decifrar */
    T_ASSERT(r, wrtc_srtcp_unprotect(b, rt, (size_t)nrp) < 0, "null SRTCP with E = 1 should be refused");
    wrtc_srtp_destroy(a);
    wrtc_srtp_destroy(b);
}

/* ------------------------------------------------------------------ verificado */

static int check_crc_na_mao(const uint8_t* p, int n, uint8_t id)
{
    WrtcRtp x;
    uint8_t c[CAP];
    if (wrtc_rtp_read(&x, p, (size_t)n) != WRTC_OK) return 0;
    const WrtcRtpExt* e = wrtc_rtp_ext(&x, id);
    if (!e || e->n != 4) return 0;
    size_t pos = (size_t)(e->data - p);
    memcpy(c, p, (size_t)n);
    memset(c + pos, 0, 4);
    return wrtc_crc32c(0, c, (size_t)n) == wrtc_be32(p + pos);
}

void test_protection_checked_crc32c(TestResult* r)
{
    /* sem extensao: entra um bloco de 1 byte (+12); com bloco de 1 byte: o elemento entra nele
     * (no preenchimento que sobra, sem crescer, ou crescendo em palavras); com bloco de 2 bytes:
     * idem; preenchimento RTP (P) preservado; elemento ja reservado: so preenche. Em todos, o
     * resto do pacote fica legivel, o CRC32c confere (e confere tambem calculado aqui), e um bit
     * trocado em qualquer byte e pego. RTCP: APP "WCRC" no fim (+16), legivel pelo leitor de RTCP. */
    uint8_t p[CAP], o[CAP], cp[CAP];
    t_start(r);
    /* 1. sem extensao */
    int n = build_rtp(o, 7, 3000, 100, 0, 3);
    memcpy(p, o, (size_t)n);
    int nc = wrtc_rtp_crc_put(p, (size_t)n, CAP, 5);
    T_ASSERT(r, nc == n + 12 && (p[0] & 0x10) && check_crc_na_mao(p, nc, 5) && same_rtp(o, (size_t)n, p, (size_t)nc), "without extension: %d -> %d", n, nc);
    T_ASSERT(r, wrtc_rtp_crc_check(p, (size_t)nc, 5) == WRTC_OK, "checks (without extension)");
    int caught = 0;
    for (int i = 0; i < nc; i++) { memcpy(cp, p, (size_t)nc); cp[i] ^= (uint8_t)(1u << (i % 8)); if (wrtc_rtp_crc_check(cp, (size_t)nc, 5) != WRTC_OK) caught++; }
    T_ASSERT(r, caught == nc, "flipped bit: caught %d of %d", caught, nc);
    /* 2. bloco de 1 byte com o transport-cc (3 bytes usados, 1 de preenchimento): cresce 4 */
    n = build_rtp(o, 8, 3100, 100, 1, 4);
    memcpy(p, o, (size_t)n);
    nc = wrtc_rtp_crc_put(p, (size_t)n, CAP, 5);
    T_ASSERT(r, nc == n + 4 && check_crc_na_mao(p, nc, 5) && same_rtp(o, (size_t)n, p, (size_t)nc), "1-byte block: %d -> %d", n, nc);
    /* 3. bloco de 1 byte com sobra: 8 bytes com um elemento de 1 byte (2 usados): nao cresce */
    {
        uint8_t m[64] = { 0x90, 96, 0, 9, 0, 0, 0x0C, 0x80, 0x11, 0x22, 0x33, 0x44,   /* X=1 */
                          0xBE, 0xDE, 0, 2, 0x20, 0xAA, 0, 0, 0, 0, 0, 0,             /* id 2, 1 byte */
                          1, 2, 3, 4, 5, 6, 7, 8 };
        int nm = 32;
        memcpy(cp, m, (size_t)nm);
        int nmc = wrtc_rtp_crc_put(cp, (size_t)nm, CAP, 5);
        WrtcRtp x;
        int nread = wrtc_rtp_read(&x, cp, (size_t)nmc) == WRTC_OK;
        const WrtcRtpExt* e2 = nread ? wrtc_rtp_ext(&x, 2) : NULL;
        T_ASSERT(r, nmc == nm && nread && e2 && e2->n == 1 && e2->data[0] == 0xAA && x.n_payload == 8 && check_crc_na_mao(cp, nmc, 5),
                 "block with leftover: should use the padding without growing (%d -> %d)", nm, nmc);
    }
    /* 4. bloco de 2 bytes (0x1000): id 20 com 3 bytes (5 usados de 8): cresce 4 */
    {
        uint8_t m[64] = { 0x90, 96, 0, 10, 0, 0, 0x0C, 0x80, 0x11, 0x22, 0x33, 0x44,
                          0x10, 0x00, 0, 2, 20, 3, 0xA1, 0xA2, 0xA3, 0, 0, 0,
                          9, 8, 7, 6 };
        int nm = 28;
        memcpy(cp, m, (size_t)nm);
        int nmc = wrtc_rtp_crc_put(cp, (size_t)nm, CAP, 5);
        WrtcRtp x;
        int nread = wrtc_rtp_read(&x, cp, (size_t)nmc) == WRTC_OK;
        const WrtcRtpExt* e20 = nread ? wrtc_rtp_ext(&x, 20) : NULL;
        T_ASSERT(r, nmc == nm + 4 && nread && e20 && e20->n == 3 && e20->data[2] == 0xA3 && x.n_payload == 4 && check_crc_na_mao(cp, nmc, 5),
                 "2-byte block: %d -> %d", nm, nmc);
    }
    /* 5. preenchimento RTP (P=1, 4 bytes) */
    {
        WrtcRtp x;
        uint8_t payload[50];
        memset(&x, 0, sizeof x);
        memset(payload, 0x33, sizeof payload);
        x.pt = 96; x.seq = 11; x.ts = 1; x.ssrc = 7; x.payload = payload; x.n_payload = sizeof payload; x.n_padding = 4;
        int nm = wrtc_rtp_write(&x, cp, CAP);
        int nmc = wrtc_rtp_crc_put(cp, (size_t)nm, CAP, 5);
        WrtcRtp y;
        int nread = wrtc_rtp_read(&y, cp, (size_t)nmc) == WRTC_OK;
        T_ASSERT(r, nmc == nm + 12 && nread && y.n_padding == 4 && y.n_payload == 50 && y.payload[49] == 0x33 && check_crc_na_mao(cp, nmc, 5),
                 "preenchimento RTP: %d -> %d", nm, nmc);
    }
    /* 6. elemento ja reservado (4 zeros): so preenche */
    {
        WrtcRtp x;
        uint8_t payload[20], zero[4] = { 0, 0, 0, 0 };
        memset(&x, 0, sizeof x);
        memset(payload, 1, sizeof payload);
        x.pt = 96; x.seq = 12; x.ts = 2; x.ssrc = 7; x.payload = payload; x.n_payload = sizeof payload;
        wrtc_rtp_put_ext(&x, 5, zero, 4);
        int nm = wrtc_rtp_write(&x, cp, CAP);
        int nmc = wrtc_rtp_crc_put(cp, (size_t)nm, CAP, 5);
        T_ASSERT(r, nmc == nm && check_crc_na_mao(cp, nmc, 5), "reserved: should only pad (%d -> %d)", nm, nmc);
    }
    /* 7. limites */
    n = build_rtp(o, 13, 1, 100, 0, 5);
    memcpy(p, o, (size_t)n);
    T_ASSERT(r, wrtc_rtp_crc_put(p, (size_t)n, (size_t)n + 11, 5) == WRTC_ERROR_SHORT, "no space: SHORT");
    T_ASSERT(r, wrtc_rtp_crc_put(p, (size_t)n, CAP, 15) == WRTC_ERROR_ARGUMENT, "id 15 does not exist in the 1-byte block");
    T_ASSERT(r, wrtc_rtp_crc_check(o, (size_t)n, 5) == WRTC_ERROR_FORMAT, "without the element: FORMAT");
    /* 8. RTCP */
    uint8_t rt[CAP], rto[CAP];
    int nr = build_rtcp(rto, 3);
    memcpy(rt, rto, (size_t)nr);
    int nrc = wrtc_rtcp_crc_put(rt, (size_t)nr, CAP);
    T_ASSERT(r, nrc == nr + 16 && memcmp(rt, rto, (size_t)nr) == 0, "RTCP: %d -> %d", nr, nrc);
    WrtcRtcpReader l;
    WrtcRtcpPacket pk;
    int types = 0, app = 0, k;
    wrtc_rtcp_reader(&l, rt, (size_t)nrc);
    while ((k = wrtc_rtcp_next(&l, &pk)) == 1) { types++; if (pk.type == 204) app = 1; }
    T_ASSERT(r, k == 0 && types == 3 && app, "the compound with APP should be read whole (%d packets, APP %d, end %d)", types, app, k);
    T_ASSERT(r, wrtc_rtcp_crc_check(rt, (size_t)nrc) == nr, "RTCP checks and returns the size without the APP");
    caught = 0;
    for (int i = 0; i < nrc; i++) { memcpy(cp, rt, (size_t)nrc); cp[i] ^= 0x10; if (wrtc_rtcp_crc_check(cp, (size_t)nrc) < 0) caught++; }
    T_ASSERT(r, caught == nrc, "RTCP with flipped bit: caught %d of %d", caught, nrc);
    T_ASSERT(r, wrtc_rtcp_crc_check(rto, (size_t)nr) == WRTC_ERROR_FORMAT, "RTCP without the APP: FORMAT");
}

/* ------------------------------------------------------------------ os quatro modos */

void test_protection_four_modes_there_e_return(TestResult* r)
{
    /* em cada modo, 2000 RTP (tamanhos e extensoes variados, SEQ passando da volta) e 200 RTCP
     * de A para B: o que B abre e o que A mandou (byte a byte, menos o elemento do CRC no modo
     * verificado); o que proteger acrescenta cabe em WRTC_PROTECTION_OVERHEAD_MAX. No fio: o cifrado
     * muda a carga e acrescenta 16; o autenticado deixa o pacote igual e acrescenta 10; o
     * verificado deixa a carga legivel; o aberto nao muda nada */
    t_start(r);
    for (int m = 0; m < 4; m++)
    {
        Par par;
        T_ASSERT(r, create_par(&par, MODES[m]), "create the pair in mode %s", wrtc_protection_text(MODES[m]));
        int equal = 0, surplus_max = 0, in_fio = 0;
        for (int i = 0; i < 2000; i++)
        {
            uint8_t o[CAP], p[CAP];
            int n = build_rtp(o, (uint16_t)(65000 + i), (uint32_t)(i * 3000), 20 + draws() % 1180, (int)(draws() & 1), (uint8_t)m);
            T_ASSERT(r, n > 12, "build the RTP");
            memcpy(p, o, (size_t)n);
            int np = wrtc_protection_rtp(par.a, p, (size_t)n, CAP);
            if (np - n > surplus_max) surplus_max = np - n;
            if (np > 0)
            {
                WrtcRtp x;
                wrtc_rtp_read(&x, o, (size_t)n);
                size_t h = (size_t)(x.payload - o);
                switch (MODES[m])
                {
                    case WRTC_PROTECTION_CIPHERED:     in_fio += np == n + 16 && memcmp(o + h, p + h, (size_t)n - h) != 0; break;
                    case WRTC_PROTECTION_AUTHENTICATED: in_fio += np == n + 10 && memcmp(o, p, (size_t)n) == 0; break;
                    case WRTC_PROTECTION_VERIFIED:  in_fio += same_rtp(o, (size_t)n, p, (size_t)np); break;
                    default:                        in_fio += np == n && memcmp(o, p, (size_t)n) == 0; break;
                }
            }
            int nb = np > 0 ? wrtc_protection_rtp_open(par.b, p, (size_t)np) : -1;
            int ok = nb > 0 && (MODES[m] == WRTC_PROTECTION_VERIFIED ? same_rtp(o, (size_t)n, p, (size_t)nb) : (nb == n && memcmp(o, p, (size_t)n) == 0));
            equal += ok;
        }
        int rtcp_equal = 0;
        for (int i = 0; i < 200; i++)
        {
            uint8_t o[CAP], p[CAP];
            int n = build_rtcp(o, (uint32_t)i);
            T_ASSERT(r, n > 8, "build the RTCP");
            memcpy(p, o, (size_t)n);
            int np = wrtc_protection_rtcp(par.a, p, (size_t)n, CAP);
            if (np - n > surplus_max) surplus_max = np - n;
            int nb = np > 0 ? wrtc_protection_rtcp_open(par.b, p, (size_t)np) : -1;
            rtcp_equal += nb == n && memcmp(o, p, (size_t)n) == 0;
        }
        const WrtcProtectionCounters* ca = wrtc_protection_counters(par.a);
        const WrtcProtectionCounters* cb = wrtc_protection_counters(par.b);
        long long outputs = ca->rtp_outputs, inputs = cb->rtp_inputs, refused_count = cb->refused_count;
        release_par(&par);
        T_ASSERT(r, equal == 2000 && rtcp_equal == 200, "%s: identical RTP %d of 2000, RTCP %d of 200", wrtc_protection_text(MODES[m]), equal, rtcp_equal);
        T_ASSERT(r, surplus_max <= WRTC_PROTECTION_OVERHEAD_MAX, "%s: added %d bytes (maximum %d)", wrtc_protection_text(MODES[m]), surplus_max, WRTC_PROTECTION_OVERHEAD_MAX);
        T_ASSERT(r, in_fio == 2000, "%s: the packet on the wire is not what the mode promises (%d of 2000)", wrtc_protection_text(MODES[m]), in_fio);
        T_ASSERT(r, outputs == 2000 && inputs == 2000 && refused_count == 0, "%s: contadores %lld/%lld, recusados %lld", wrtc_protection_text(MODES[m]), outputs, inputs, refused_count);
    }
    WrtcProtectionConfig c;
    memset(&c, 0, sizeof c);
    c.mode = WRTC_PROTECTION_CIPHERED;
    T_ASSERT(r, wrtc_protection_create(&c) == NULL, "a keyed mode without a key should fail");
    c.mode = WRTC_PROTECTION_VERIFIED;
    T_ASSERT(r, wrtc_protection_create(&c) == NULL, "verified without extension id should fail");
    c.mode = 3;
    T_ASSERT(r, wrtc_protection_create(&c) == NULL, "an unknown mode should fail");
}

void test_protection_corrupted_not_passes(TestResult* r)
{
    /* 2000 pacotes por modo, cada um com 1 a 3 bytes corrompidos ou cortado num ponto qualquer:
     * nos tres modos com protecao nenhum passa (e nada quebra); depois o pacote certo passa. No
     * aberto, a corrupcao passa (e o que o modo e) -- confere so que nao quebra. */
    t_start(r);
    for (int m = 0; m < 4; m++)
    {
        Par par;
        T_ASSERT(r, create_par(&par, MODES[m]), "create the pair");
        int passedCount = 0, certos = 0;
        for (int i = 0; i < 2000; i++)
        {
            uint8_t o[CAP], p[CAP], c[CAP];
            int n = build_rtp(o, (uint16_t)(100 + i), (uint32_t)i, 20 + draws() % 1000, (int)(draws() & 1), (uint8_t)i);
            T_ASSERT(r, n > 12, "build the RTP");
            memcpy(p, o, (size_t)n);
            int np = wrtc_protection_rtp(par.a, p, (size_t)n, CAP);
            memcpy(c, p, (size_t)np);
            int nc = np;
            if (draws() % 4 == 0) nc = (int)(draws() % (unsigned)np);   /* cortado */
            else
            {
                int k = 1 + (int)(draws() % 3);
                for (int j = 0; j < k; j++) c[draws() % (unsigned)np] ^= (uint8_t)(1 + draws() % 255);
                if (!memcmp(c, p, (size_t)np)) c[0] ^= 1;     /* duas trocas no mesmo byte se desfizeram */
            }
            if (wrtc_protection_rtp_open(par.b, c, (size_t)nc) >= 0) passedCount++;
            memcpy(c, p, (size_t)np);
            if (wrtc_protection_rtp_open(par.b, c, (size_t)np) >= 0) certos++;
        }
        int rtcp_passed = 0;
        for (int i = 0; i < 500; i++)
        {
            uint8_t o[CAP], p[CAP], c[CAP];
            int n = build_rtcp(o, (uint32_t)i);
            T_ASSERT(r, n > 8, "build the RTCP");
            memcpy(p, o, (size_t)n);
            int np = wrtc_protection_rtcp(par.a, p, (size_t)n, CAP);
            T_ASSERT(r, np > 0, "protect the RTCP");
            memcpy(c, p, (size_t)np);
            c[draws() % (unsigned)np] ^= (uint8_t)(1 + draws() % 255);
            if (wrtc_protection_rtcp_open(par.b, c, (size_t)np) >= 0) rtcp_passed++;
            memcpy(c, p, (size_t)np);
            wrtc_protection_rtcp_open(par.b, c, (size_t)np);
        }
        /* cada recusa cai num contador, e o que nao autenticou (ou o CRC que nao conferiu) e
         * 'recusados', nao 'malformados' (cortado ou cabecalho estragado pode ser malformado) */
        const WrtcProtectionCounters* ct = wrtc_protection_counters(par.b);
        long long refused_count = ct ? ct->refused_count : -1, counted = ct ? ct->refused_count + ct->repeated + ct->malformed : -1;
        release_par(&par);
        if (MODES[m] == WRTC_PROTECTION_OPEN) continue;
        int rejected = (2000 - passedCount) + (500 - rtcp_passed);
        T_ASSERT(r, refused_count >= rejected / 2 && counted >= rejected,
                 "%s: %d refusals, counters refused %lld and total %lld", wrtc_protection_text(MODES[m]), rejected, refused_count, counted);
        T_ASSERT(r, passedCount == 0, "%s: %d corrupted packet(s) passed", wrtc_protection_text(MODES[m]), passedCount);
        T_ASSERT(r, rtcp_passed == 0, "%s: %d corrupted RTCP passed", wrtc_protection_text(MODES[m]), rtcp_passed);
        T_ASSERT(r, certos == 2000, "%s: only %d of 2000 good packets passed after the corrupted ones", wrtc_protection_text(MODES[m]), certos);
    }
}

void test_protection_cost_per_mode(TestResult* r)
{
    /* bytes acrescentados e tempo de proteger + abrir por pacote, 1200 B e 160 B (referencia;
     * alarme de regressao grosseira, nao meta: nativo e de 0,2 a 5 us; o ARM emulado pelo qemu
     * passa de 100 us; so falha acima de 1 ms). Os numeros saem com WRTC_TEST_VERBOSE. */
    t_start(r);
    char line[512];
    size_t pos = 0;
    double pior = 0;
    for (int m = 0; m < 4; m++)
    {
        for (int t = 0; t < 2; t++)
        {
            size_t payload = t ? 160 : 1200;
            Par par;
            T_ASSERT(r, create_par(&par, MODES[m]), "create the pair");
            uint8_t o[CAP], p[CAP];
            int surplus = 0;
            const int N = 20000;
            uint64_t t0 = wrtc_now_us();
            for (int i = 0; i < N; i++)
            {
                int n = build_rtp(o, (uint16_t)i, (uint32_t)i, payload, 1, 0);
                if (n <= 12) break;
                memcpy(p, o, (size_t)n);
                int np = wrtc_protection_rtp(par.a, p, (size_t)n, CAP);
                surplus = np - n;
                wrtc_protection_rtp_open(par.b, p, (size_t)np);
            }
            double us = (double)(wrtc_now_us() - t0) / N;
            if (us > pior) pior = us;
            release_par(&par);
            pos += (size_t)snprintf(line + pos, sizeof line - pos, "%s%s %zuB: +%d B, %.2f us",
                                    pos ? "; " : "", m == 0 ? "ciphered" : m == 1 ? "authenticated" : m == 2 ? "verified" : "open", payload, surplus, us);
        }
    }
    if (getenv("WRTC_TEST_VERBOSE")) printf("cost per packet (build + protect + open): %s\n", line);
    T_ASSERT(r, pior < 1000.0, "a mode took %.1f us per packet (more than 1 ms: something is wrong): %s", pior, line);
}
