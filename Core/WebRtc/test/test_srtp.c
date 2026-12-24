//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Srtp (etapa 2.6): SRTP/SRTCP nos perfis AES_CM_128_HMAC_SHA1_80 e AEAD_AES_128_GCM.
//
//  Vetores oficiais: RFC 3711 B.2 (keystream AES-CM) e B.3 (derivacao de chaves), RFC 7714
//  16.1.1 (SRTP GCM) e 17.1 (SRTCP GCM), copiados do texto dos RFCs. Os RFCs nao trazem pacote
//  AES-CM completo, SRTCP AES-CM nem derivacao com o sal de 12 bytes do GCM: esses vetores vem
//  de uma referencia independente em Python (biblioteca cryptography) que antes conferiu com
//  todos os vetores oficiais acima (test/tools/srtp_reference.py; registro da etapa 2.6).

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_util.h"
#include "srtp/wrtc_srtp.h"
#include "dtls/wrtc_dtls.h"
#include "crypto/wrtc_crypto.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEG 1000000ULL

/* RFC 3711 B.3 */
static const char* MK = "E1F97A0D3E018BE0D64FA32C06DE4139";
static const char* MS = "0EC675AD498AFEEBB6960B3AABE6";
/* RFC 7714 16 */
static const char* GK = "000102030405060708090a0b0c0d0e0f";
static const char* GS = "517569642070726f2071756f";
static const char* RTP = "8040f17b8041f8d35501a0b247616c6c696120657374206f6d6e697320646976" "69736120696e20706172746573207472" "6573";
static const char* RTCP = "81c8000d4d6172734e5450314e545032525450200000042a0000e9304c756e61" "deadbeefdeadbeefdeadbeefdeadbeefdeadbeef";
static const char* RTP_GCM = "8040f17b8041f8d35501a0b2f24de3a3fb34de6cacba861c9d7e4bcabe633bd5"
                             "0d294e6f42a5f47a51c7d19b36de3adf8833899d7f27beb16a9152cf765ee439" "0cce";
static const char* RTCP_GCM = "81c8000d4d61727363e94885dcdab67ca727d7662f6b7e997ff5c0f76c06f32d"
                              "c676a5f1730d6fda4ce09b4686303ded0bb9275bc84aa45896cf4d2fc5abf872" "45d9eade800005d4";
/* gerados pela referencia independente (conferida antes contra os oficiais) */
static const char* CM_RTP = "8040f17b8041f8d35501a0b246be74509aaa5ce4310b26d95e135249979cd7bc38109ee071f7bf3aa8495d6dd41778d02641cbe126523e4fe97e1d91";
static const char* CM_RTP_ROC1 = "8040f17b8041f8d35501a0b2d87adabd80e378b0809ef529bebf2e2ff094eb6c42641a9eb6bfb15950d656b79858bec1d37ab32157e38df550ce6c65";
static const char* CM_RTCP = "81c8000d4d617273fdb8da32345ac6ae7541d2eb3a86d0b67e0c53697a55613d6f43541546f3f279209ef4ff48e6541a2a6fed16800005d49ebe21f0a083308385df";
static const char* GCM_KDF_K = "b1bb5ee1803c7cb022c25343feb23261";
static const char* GCM_KDF_S = "52fa33dcddd7c677e513ce75";
static const char* GCM_RTP_M = "8040f17b8041f8d35501a0b292cb0ecff0a0db188f7bff6b523933aacef8ae9585ed378a627836cb2d6a731d6c3490d925387db18c0661762d59e50ad553d241535a";
static const char* GCM_RTCP_M = "81c8000d4d617273028379c141968f038dcf9136abcccbf9f11a3d788c59f6521873a2236d057ff435dd3c98532b279e26f929fb1d72ba71975dd3814c31345c315aeaae800005d4";
static const char* EXT_HEADER = "9240f17b8041f8d35501a0b2cafebabedeadc0debede000210aa210102000000";
static const char* EXT_CM = "9240f17b8041f8d35501a0b2cafebabedeadc0debede000210aa21010200000071be61509caa18a121106b96500e4959979d9eaf29179aae6bf8f0441a278e351fc8b73a97";
static const char* EXT_GCM = "9240f17b8041f8d35501a0b2cafebabedeadc0debede000210aa210102000000c54df6a3fd349a29bca1cb53936350dabe6272c61c2e4a2158aabb8ba9fa281384fec706a0ee984967b6aa";

static size_t hx(const char* s, uint8_t* b, size_t cap) { return wrtc_test_hex(s, b, cap); }

/* Monta o pacote de extensao: cabecalho com 2 CSRC e extensao + "payload com csrc e extensao". */
static size_t packet_ext(uint8_t* b, size_t cap)
{
    size_t n = hx(EXT_HEADER, b, cap);
    const char* payload = "payload com csrc e extensao";
    memcpy(b + n, payload, strlen(payload));
    return n + strlen(payload);
}

static WrtcSrtp* master(int profile)
{
    uint8_t k[16], s[14];
    if (profile == WRTC_SRTP_PROFILE_AEAD_GCM) { hx(GK, k, 16); hx(GS, s, 12); }
    else { hx(MK, k, 16); hx(MS, s, 14); }
    return wrtc_srtp_create(profile, k, s, k, s);
}

/* ------------------------------------------------------------------ vetores oficiais */

void test_srtp_rfc3711_derivation(TestResult* r)
{
    uint8_t mk[16], ms[14], k[16], s[14], a[94], e[94];
    t_start(r);
    hx(MK, mk, 16);
    hx(MS, ms, 14);
    T_ASSERT(r, wrtc_srtp_derive(mk, ms, 14, 0x00, k, 16) == WRTC_OK, "derivar");
    hx("C61E7A93744F39EE10734AFE3FF7A087", e, 16);
    T_ASSERT(r, memcmp(k, e, 16) == 0, "RFC 3711 B.3 cipher key");
    wrtc_srtp_derive(mk, ms, 14, 0x02, s, 14);
    hx("30CBBC08863D8C85D49DB34A9AE1", e, 14);
    T_ASSERT(r, memcmp(s, e, 14) == 0, "RFC 3711 B.3 cipher salt");
    wrtc_srtp_derive(mk, ms, 14, 0x01, a, 94);
    hx("CEBE321F6FF7716B6FD4AB49AF256A156D38BAA48F0A0ACF3C34E2359E6CDBCE"
       "E049646C43D9327AD175578EF72270986371C10C9A369AC2F94A8C5FBCDDDC25"
       "6D6E919A48B610EF17C2041E474035766B68642C59BBFC2F34DB60DBDFB2", e, 94);
    T_ASSERT(r, memcmp(a, e, 94) == 0, "RFC 3711 B.3 auth key (94 bytes)");
    /* GCM: sal de 12 completado com zeros (convencao do libsrtp, referencia independente) */
    uint8_t gk[16], gs[12];
    hx(GK, gk, 16);
    hx(GS, gs, 12);
    wrtc_srtp_derive(gk, gs, 12, 0x00, k, 16);
    wrtc_srtp_derive(gk, gs, 12, 0x02, s, 12);
    hx(GCM_KDF_K, e, 16);
    T_ASSERT(r, memcmp(k, e, 16) == 0, "GCM session key from the master");
    hx(GCM_KDF_S, e, 12);
    T_ASSERT(r, memcmp(s, e, 12) == 0, "GCM session salt from the master");
    T_ASSERT(r, wrtc_srtp_derive(mk, ms, 13, 0, k, 16) == WRTC_ERROR_ARGUMENT, "13-byte salt refused");
}

void test_srtp_rfc3711_keystream(TestResult* r)
{
    uint8_t ke[16], ks[14], ka[20] = { 0 }, p[80] = { 0x80, 0 }, e[48];
    t_start(r);
    hx("2B7E151628AED2A6ABF7158809CF4F3C", ke, 16);
    hx("F0F1F2F3F4F5F6F7F8F9FAFBFCFD", ks, 14);
    WrtcSrtp* s = wrtc_srtp_create_session(WRTC_SRTP_PROFILE_AES_CM_80, ke, ks, ka, ke, ks, ka);
    T_ASSERT(r, s != NULL, "session");
    /* SSRC 0, SEQ 0, ROC 0: o IV e o proprio sal, e a carga de zeros vira o keystream */
    int n = wrtc_srtp_protect(s, p, 12 + 48, sizeof p);
    wrtc_srtp_destroy(s);
    hx("E03EAD0935C95E80E166B16DD92B4EB4D23513162B02D0F72A43A2FE4A5F97AB41E95B3BB0A2E8DD477901E4FCA894C0", e, 48);
    T_ASSERT(r, n == 12 + 48 + 10, "tamanho %d", n);
    T_ASSERT(r, memcmp(p + 12, e, 48) == 0, "encrypted payload = RFC 3711 B.2 keystream (blocks 0, 1, 2)");
}

void test_srtp_rfc7714_srtp_gcm(TestResult* r)
{
    uint8_t k[16], s[12], p[128], e[128], o[128];
    t_start(r);
    hx(GK, k, 16);
    hx(GS, s, 12);
    WrtcSrtp* x = wrtc_srtp_create_session(WRTC_SRTP_PROFILE_AEAD_GCM, k, s, NULL, k, s, NULL);
    T_ASSERT(r, x != NULL, "session");
    size_t n = hx(RTP, p, sizeof p);
    memcpy(o, p, n);
    size_t ne = hx(RTP_GCM, e, sizeof e);
    int m = wrtc_srtp_protect(x, p, n, sizeof p);
    int ok = m == (int)ne && memcmp(p, e, ne) == 0;
    int d = wrtc_srtp_unprotect(x, p, (size_t)m);
    int run_loop = d == (int)n && memcmp(p, o, n) == 0;
    wrtc_srtp_destroy(x);
    T_ASSERT(r, ok, "SRTP GCM equal to RFC 7714 16.1.1 (%d bytes)", m);
    T_ASSERT(r, run_loop, "and goes back to the original RTP (%d)", d);
}

void test_srtp_rfc7714_srtcp_gcm(TestResult* r)
{
    uint8_t k[16], s[12], p[160], e[160], o[160];
    t_start(r);
    hx(GK, k, 16);
    hx(GS, s, 12);
    WrtcSrtp* x = wrtc_srtp_create_session(WRTC_SRTP_PROFILE_AEAD_GCM, k, s, NULL, k, s, NULL);
    T_ASSERT(r, x != NULL, "session");
    size_t n = hx(RTCP, p, sizeof p);
    memcpy(o, p, n);
    size_t ne = hx(RTCP_GCM, e, sizeof e);
    wrtc_srtcp_define_index(x, 0x4d617273, 0x5d4);
    int m = wrtc_srtcp_protect(x, p, n, sizeof p);
    int ok = m == (int)ne && memcmp(p, e, ne) == 0;
    int d = wrtc_srtcp_unprotect(x, p, (size_t)m);
    int run_loop = d == (int)n && memcmp(p, o, n) == 0;
    wrtc_srtp_destroy(x);
    T_ASSERT(r, ok, "SRTCP GCM equal to RFC 7714 17.1 (%d bytes)", m);
    T_ASSERT(r, run_loop, "and goes back to the original RTCP (%d)", d);
}

/* ------------------------------------------------------------------ referencia independente */

static int check_vector(TestResult* r, WrtcSrtp* x, int rtcp, uint8_t* p, size_t n, const char* expected, const char* name)
{
    uint8_t e[256], o[256];
    memcpy(o, p, n);
    size_t ne = hx(expected, e, sizeof e);
    int m = rtcp ? wrtc_srtcp_protect(x, p, n, 256) : wrtc_srtp_protect(x, p, n, 256);
    if (m != (int)ne || memcmp(p, e, ne) != 0) { t_failf(r, __FILE__, __LINE__, "%s: protected differs from the reference (%d x %zu)", name, m, ne); return 0; }
    int d = rtcp ? wrtc_srtcp_unprotect(x, p, (size_t)m) : wrtc_srtp_unprotect(x, p, (size_t)m);
    if (d != (int)n || memcmp(p, o, n) != 0) { t_failf(r, __FILE__, __LINE__, "%s: did not return to the original (%d)", name, d); return 0; }
    return 1;
}

void test_srtp_aes_cm_reference(TestResult* r)
{
    uint8_t p[256];
    t_start(r);
    WrtcSrtp* x = master(WRTC_SRTP_PROFILE_AES_CM_80);
    T_ASSERT(r, x != NULL, "session by the RFC 3711 B.3 master key");
    int ok = check_vector(r, x, 0, p, hx(RTP, p, sizeof p), CM_RTP, "RTP AES-CM");
    if (ok) { wrtc_srtcp_define_index(x, 0x4d617273, 0x5d4); ok = check_vector(r, x, 1, p, hx(RTCP, p, sizeof p), CM_RTCP, "SRTCP AES-CM"); }
    wrtc_srtp_destroy(x);
    if (!ok) return;
    x = master(WRTC_SRTP_PROFILE_AES_CM_80);
    ok = check_vector(r, x, 0, p, packet_ext(p, sizeof p), EXT_CM, "RTP AES-CM with CSRC and extension");
    wrtc_srtp_destroy(x);
}

void test_srtp_gcm_key_master(TestResult* r)
{
    uint8_t p[256], k[16], s[12];
    t_start(r);
    WrtcSrtp* x = master(WRTC_SRTP_PROFILE_AEAD_GCM);
    T_ASSERT(r, x != NULL, "GCM session by the master key");
    int ok = check_vector(r, x, 0, p, hx(RTP, p, sizeof p), GCM_RTP_M, "RTP GCM (master key)");
    if (ok) { wrtc_srtcp_define_index(x, 0x4d617273, 0x5d4); ok = check_vector(r, x, 1, p, hx(RTCP, p, sizeof p), GCM_RTCP_M, "SRTCP GCM (master key)"); }
    wrtc_srtp_destroy(x);
    if (!ok) return;
    hx(GK, k, 16);
    hx(GS, s, 12);
    x = wrtc_srtp_create_session(WRTC_SRTP_PROFILE_AEAD_GCM, k, s, NULL, k, s, NULL);
    ok = check_vector(r, x, 0, p, packet_ext(p, sizeof p), EXT_GCM, "RTP GCM with CSRC and extension (whole header as AAD)");
    wrtc_srtp_destroy(x);
}

/* ------------------------------------------------------------------ chaves vindas do DTLS */

static int dtls_par(int only_aes_cm, WrtcCertificate* c[2], WrtcDtlsContext* x[2], WrtcDtls* d[2])
{
    for (int i = 0; i < 2; i++)
    {
        c[i] = wrtc_certificate_generate();
        x[i] = c[i] ? wrtc_dtls_context_create(c[i]) : NULL;
        if (!x[i]) return 0;
        if (only_aes_cm) { int p = WRTC_DTLS_PROFILE_AES_CM_80; wrtc_dtls_context_profiles(x[i], &p, 1); }
    }
    for (int i = 0; i < 2; i++)
    {
        WrtcDtlsConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.client = i == 0;
        cfg.fingerprint_remote = wrtc_certificate_fingerprint(c[1 - i]);
        d[i] = wrtc_dtls_create(x[i], &cfg);
        if (!d[i]) return 0;
        wrtc_dtls_init(d[i], 1 * SEG);
    }
    uint8_t buf[1600], app[1600];
    for (int run_loop = 0; run_loop < 50; run_loop++)
    {
        for (int i = 0; i < 2; i++)
        {
            int n;
            while ((n = wrtc_dtls_next_send(d[i], buf, sizeof buf)) > 0) wrtc_dtls_receive(d[1 - i], buf, (size_t)n, 1 * SEG, app, sizeof app);
        }
        if (wrtc_dtls_state(d[0]) == WRTC_DTLS_CONNECTED && wrtc_dtls_state(d[1]) == WRTC_DTLS_CONNECTED) return 1;
    }
    return 0;
}

static void dtls_free(WrtcCertificate* c[2], WrtcDtlsContext* x[2], WrtcDtls* d[2])
{
    for (int i = 0; i < 2; i++) { wrtc_dtls_destroy(d[i]); wrtc_dtls_context_destroy(x[i]); wrtc_certificate_destroy(c[i]); }
}

static void switch_srtp(TestResult* r, WrtcSrtp* a, WrtcSrtp* b, int profile)
{
    uint8_t p[1400], o[1400];
    for (int flow_dir = 0; flow_dir < 2; flow_dir++)
    {
        WrtcSrtp* from = flow_dir ? b : a;
        WrtcSrtp* to = flow_dir ? a : b;
        for (int k = 0; k < 50; k++)
        {
            /* RTP: SSRC por sentido, sequencia crescente, carga de 1100 */
            memset(p, 0, 12);
            p[0] = 0x80; p[1] = 96;
            p[2] = (uint8_t)(k >> 8); p[3] = (uint8_t)k;
            p[8] = (uint8_t)(0x10 + flow_dir);
            for (int i = 12; i < 1112; i++) p[i] = (uint8_t)(i + k);
            memcpy(o, p, 1112);
            int m = wrtc_srtp_protect(from, p, 1112, sizeof p);
            T_ASSERT(r, m == 1112 + (profile == WRTC_SRTP_PROFILE_AEAD_GCM ? 16 : 10), "proteger");
            T_ASSERT(r, memcmp(p + 12, o + 12, 1100) != 0, "the payload came out encrypted");
            uint8_t copy[1400];
            memcpy(copy, p, (size_t)m);
            T_ASSERT(r, wrtc_srtp_unprotect(from, copy, (size_t)m) == WRTC_ERROR_CRYPTO,
                     "who protected does not open their own packet: each direction has its key");
            T_ASSERT(r, wrtc_srtp_unprotect(to, p, (size_t)m) == 1112 && memcmp(p, o, 1112) == 0, "the other side opens (direction %d, packet %d)", flow_dir, k);
        }
        /* RTCP (SR de 28 bytes) */
        uint8_t c[64] = { 0x80, 200, 0, 6 };
        c[7] = (uint8_t)(0x10 + flow_dir);
        for (int i = 8; i < 28; i++) c[i] = (uint8_t)i;
        uint8_t co[64];
        memcpy(co, c, 28);
        int m = wrtc_srtcp_protect(from, c, 28, sizeof c);
        T_ASSERT(r, m > 28 && wrtc_srtcp_unprotect(to, c, (size_t)m) == 28 && memcmp(c, co, 28) == 0, "SRTCP from one side to the other");
    }
}

static void body_keys_dtls(TestResult* r, int only_aes_cm)
{
    WrtcCertificate* c[2] = { 0 };
    WrtcDtlsContext* x[2] = { 0 };
    WrtcDtls* d[2] = { 0 };
    WrtcSrtp* s[2] = { 0 };
    WrtcSrtpKeys k[2];
    int ok = dtls_par(only_aes_cm, c, x, d);
    if (ok)
        for (int i = 0; i < 2 && ok; i++)
        {
            ok = wrtc_dtls_srtp_keys(d[i], &k[i]) == WRTC_OK;
            if (ok) s[i] = wrtc_srtp_create(k[i].profile, k[i].local_key, k[i].local_salt, k[i].remote_key, k[i].remote_salt);
            ok = ok && s[i];
        }
    if (ok) switch_srtp(r, s[0], s[1], k[0].profile);
    else t_failf(r, __FILE__, __LINE__, "DTLS handshake and SRTP sessions");
    if (ok && r->ok && k[0].profile != (only_aes_cm ? WRTC_SRTP_PROFILE_AES_CM_80 : WRTC_SRTP_PROFILE_AEAD_GCM))
        t_failf(r, __FILE__, __LINE__, "unexpected negotiated profile: %d", k[0].profile);
    for (int i = 0; i < 2; i++) wrtc_srtp_destroy(s[i]);
    dtls_free(c, x, d);
}

void test_srtp_keys_of_dtls(TestResult* r)
{
    t_start(r);
    body_keys_dtls(r, 0);
    if (!r->ok) return;
    body_keys_dtls(r, 1);
}

/* ------------------------------------------------------------------ janela, volta, adulteracao */

static size_t rtp_seq(uint8_t* p, uint32_t ssrc, uint16_t seq, size_t payload)
{
    memset(p, 0, 12);
    p[0] = 0x80; p[1] = 111;
    p[2] = (uint8_t)(seq >> 8); p[3] = (uint8_t)seq;
    p[8] = (uint8_t)(ssrc >> 24); p[9] = (uint8_t)(ssrc >> 16); p[10] = (uint8_t)(ssrc >> 8); p[11] = (uint8_t)ssrc;
    for (size_t i = 0; i < payload; i++) p[12 + i] = (uint8_t)(seq * 31 + i);
    return 12 + payload;
}

static void body_window(TestResult* r, int profile)
{
    static uint8_t prot[300][200];
    static int tam[300];
    uint8_t p[200];
    WrtcSrtp* a = master(profile);
    WrtcSrtp* b = master(profile);
    T_ASSERT(r, a && b, "sessions");
    for (int i = 0; i < 300; i++)
    {
        size_t n = rtp_seq(prot[i], 0xABCD, (uint16_t)(1000 + i), 100);
        tam[i] = wrtc_srtp_protect(a, prot[i], n, sizeof prot[i]);
    }
    /* chegam fora de ordem dentro da janela: todos aceitos uma vez */
    for (int i = 199; i >= 100; i--)
    {
        if (i == 171 || i == 172) continue;                 /* estes dois nunca chegam aqui */
        memcpy(p, prot[i], (size_t)tam[i]);
        if (wrtc_srtp_unprotect(b, p, (size_t)tam[i]) != 112) T_ASSERT(r, 0, "out of order %d refused", i);
    }
    memcpy(p, prot[150], (size_t)tam[150]);
    T_ASSERT(r, wrtc_srtp_unprotect(b, p, (size_t)tam[150]) == WRTC_ERROR_REPEATED, "repeated refused");
    for (int i = 200; i < 300; i++) { memcpy(p, prot[i], (size_t)tam[i]); wrtc_srtp_unprotect(b, p, (size_t)tam[i]); }
    /* agora o maior e 1299: 1172 ainda esta na janela (127 atras), 1171 nao (128) */
    memcpy(p, prot[172], (size_t)tam[172]);
    T_ASSERT(r, wrtc_srtp_unprotect(b, p, (size_t)tam[172]) == 112, "127 behind the highest, never seen: accepted");
    memcpy(p, prot[171], (size_t)tam[171]);
    T_ASSERT(r, wrtc_srtp_unprotect(b, p, (size_t)tam[171]) == WRTC_ERROR_REPEATED, "128 behind: too old");
    memcpy(p, prot[10], (size_t)tam[10]);
    T_ASSERT(r, wrtc_srtp_unprotect(b, p, (size_t)tam[10]) == WRTC_ERROR_REPEATED, "too old refused");
    const WrtcSrtpCounters* ct = wrtc_srtp_counters(b);
    T_ASSERT(r, ct->repeated == 1 && ct->old_count == 2 && ct->rtp_unprotected == 199, "counters: repeated %lld, old %lld, accepted %lld",
             ct->repeated, ct->old_count, ct->rtp_unprotected);
    wrtc_srtp_destroy(a);
    wrtc_srtp_destroy(b);
}

void test_srtp_repeated_e_old(TestResult* r)
{
    t_start(r);
    body_window(r, WRTC_SRTP_PROFILE_AES_CM_80);
    if (!r->ok) return;
    body_window(r, WRTC_SRTP_PROFILE_AEAD_GCM);
}

void test_srtp_return_da_sequence(TestResult* r)
{
    uint8_t p[256], q[256], e[256];
    t_start(r);
    WrtcSrtp* a = master(WRTC_SRTP_PROFILE_AES_CM_80);
    WrtcSrtp* b = master(WRTC_SRTP_PROFILE_AES_CM_80);
    T_ASSERT(r, a && b, "sessions");
    /* o pacote do RFC 7714 (SEQ f17b) com ROC 0 e, depois de uma volta inteira, com ROC 1 */
    size_t n = hx(RTP, q, sizeof q);
    int ok_roc0 = 0, ok_roc1 = 0, failures = 0;
    hx(CM_RTP, e, sizeof e);
    for (uint32_t k = 0; k <= 65536; k++)
    {
        uint16_t seq = (uint16_t)(0xf17b + k);
        memcpy(p, q, n);
        p[2] = (uint8_t)(seq >> 8); p[3] = (uint8_t)seq;
        int m = wrtc_srtp_protect(a, p, n, sizeof p);
        if (k == 0) ok_roc0 = m == (int)n + 10 && memcmp(p, e, (size_t)m) == 0;
        if (k == 65536) { hx(CM_RTP_ROC1, e, sizeof e); ok_roc1 = m == (int)n + 10 && memcmp(p, e, (size_t)m) == 0; }
        if (wrtc_srtp_unprotect(b, p, (size_t)m) != (int)n) failures++;
    }
    T_ASSERT(r, ok_roc0, "ROC 0 equal to the reference");
    T_ASSERT(r, ok_roc1, "after the wrap (65535 -> 0), ROC 1 equal to the reference");
    T_ASSERT(r, failures == 0, "%d packets did not open across the wrap", failures);
    T_ASSERT(r, wrtc_srtp_roc(a, 0x5501a0b2, 1) == 1 && wrtc_srtp_roc(b, 0x5501a0b2, 0) == 1, "ROC 1 on both sides");
    wrtc_srtp_destroy(a);
    wrtc_srtp_destroy(b);

    /* fora de ordem atravessando a volta: chegam 65533, 1, 65534, 0, 65535 */
    static const uint16_t order_send[5] = { 65533, 65534, 65535, 0, 1 };
    static const int order_arrival[5] = { 0, 4, 1, 3, 2 };
    uint8_t prot[5][160];
    int tam[5];
    a = master(WRTC_SRTP_PROFILE_AEAD_GCM);
    b = master(WRTC_SRTP_PROFILE_AEAD_GCM);
    for (int i = 0; i < 5; i++) { size_t m = rtp_seq(prot[i], 0x7777, order_send[i], 80); tam[i] = wrtc_srtp_protect(a, prot[i], m, sizeof prot[i]); }
    int opened = 0;
    for (int i = 0; i < 5; i++)
    {
        int k = order_arrival[i];
        uint8_t c[160];
        size_t expected = rtp_seq(c, 0x7777, order_send[k], 80);
        if (wrtc_srtp_unprotect(b, prot[k], (size_t)tam[k]) == (int)expected && memcmp(prot[k], c, expected) == 0) opened++;
    }
    long long roc = wrtc_srtp_roc(b, 0x7777, 0);
    wrtc_srtp_destroy(a);
    wrtc_srtp_destroy(b);
    T_ASSERT(r, opened == 5, "out of order across the wrap: %d of 5 opened right", opened);
    T_ASSERT(r, roc == 1, "the receiver ended with ROC 1 (%lld)", roc);
}

static void body_tampered(TestResult* r, int profile)
{
    uint8_t p[300], o[300], c[300];
    WrtcSrtp* a = master(profile);
    WrtcSrtp* b = master(profile);
    T_ASSERT(r, a && b, "sessions");
    /* um pacote valido antes: o SSRC ja e conhecido e a janela ja existe -- e ai que marcar a
     * janela antes de autenticar deixaria um forjado bloquear o pacote legitimo */
    size_t n = packet_ext(o, sizeof o);
    int m = wrtc_srtp_protect(a, o, n, sizeof o);
    T_ASSERT(r, wrtc_srtp_unprotect(b, o, (size_t)m) == (int)n, "first valid packet");
    n = packet_ext(o, sizeof o);
    o[3] = (uint8_t)(o[3] + 1);                             /* o seguinte (SEQ + 1) */
    m = wrtc_srtp_protect(a, o, n, sizeof o);
    for (int i = 0; i < m; i++)
        for (int bit = 0; bit < 8; bit += 3)
        {
            memcpy(p, o, (size_t)m);
            p[i] ^= (uint8_t)(1 << bit);
            int d = wrtc_srtp_unprotect(b, p, (size_t)m);
            T_ASSERT(r, d < 0, "tampered byte %d bit %d was accepted", i, bit);
        }
    for (int k = 0; k < m; k++) { memcpy(p, o, (size_t)k); T_ASSERT(r, wrtc_srtp_unprotect(b, p, (size_t)k) < 0, "truncated at %d accepted", k); }
    memcpy(p, o, (size_t)m);
    T_ASSERT(r, wrtc_srtp_unprotect(b, p, (size_t)m) == (int)n, "the original still opens (nothing advanced the window)");
    /* RTCP */
    uint8_t rt[64] = { 0x80, 201, 0, 7 };
    rt[7] = 0x42;
    memcpy(c, rt, 32);
    int mc = wrtc_srtcp_protect(a, c, 32, sizeof c);
    for (int i = 0; i < mc; i++)
    {
        memcpy(p, c, (size_t)mc);
        p[i] ^= 0x10;
        T_ASSERT(r, wrtc_srtcp_unprotect(b, p, (size_t)mc) < 0, "tampered RTCP byte %d accepted", i);
    }
    memcpy(p, c, (size_t)mc);
    T_ASSERT(r, wrtc_srtcp_unprotect(b, p, (size_t)mc) == 32, "the original RTCP still opens");
    memcpy(p, c, (size_t)mc);
    T_ASSERT(r, wrtc_srtcp_unprotect(b, p, (size_t)mc) == WRTC_ERROR_REPEATED, "repeated RTCP refused");
    T_ASSERT(r, wrtc_srtp_counters(b)->failures_authentication > 0, "failures counted");
    wrtc_srtp_destroy(a);
    wrtc_srtp_destroy(b);
}

void test_srtp_tampered_refused(TestResult* r)
{
    t_start(r);
    body_tampered(r, WRTC_SRTP_PROFILE_AES_CM_80);
    if (!r->ok) return;
    body_tampered(r, WRTC_SRTP_PROFILE_AEAD_GCM);
}

void test_srtp_multiplos_ssrc(TestResult* r)
{
    uint8_t p[200];
    t_start(r);
    WrtcSrtp* a = master(WRTC_SRTP_PROFILE_AEAD_GCM);
    WrtcSrtp* b = master(WRTC_SRTP_PROFILE_AEAD_GCM);
    T_ASSERT(r, a && b, "sessions");
    int failures = 0;
    /* 3 SSRC intercalados, cada um com a sua sequencia (o 3o perto da volta) */
    for (int k = 0; k < 300; k++)
        for (int s = 0; s < 3; s++)
        {
            uint16_t seq = (uint16_t)(s == 2 ? 65400 + k : s * 5000 + k);
            size_t n = rtp_seq(p, 0x1000 + (uint32_t)s, seq, 60);
            int m = wrtc_srtp_protect(a, p, n, sizeof p);
            if (wrtc_srtp_unprotect(b, p, (size_t)m) != (int)n) failures++;
        }
    T_ASSERT(r, failures == 0, "%d failures with 3 interleaved SSRC", failures);
    T_ASSERT(r, wrtc_srtp_roc(b, 0x1002, 0) == 1 && wrtc_srtp_roc(b, 0x1000, 0) == 0, "each SSRC with its ROC");
    /* limite da tabela: 32 SSRC por sentido */
    int accepted = 0;
    for (uint32_t s = 0; s < 40; s++)
    {
        size_t n = rtp_seq(p, 0x2000 + s, 1, 20);
        int m = wrtc_srtp_protect(a, p, n, sizeof p);
        if (m > 0 && wrtc_srtp_unprotect(b, p, (size_t)m) == (int)n) accepted++;
    }
    T_ASSERT(r, accepted == WRTC_SRTP_MAX_SSRC - 3, "%d new SSRC fit beyond the 3 (fit %d)", accepted, WRTC_SRTP_MAX_SSRC - 3);
    T_ASSERT(r, wrtc_srtp_counters(a)->ssrc_refused > 0, "the extra ones were counted");
    size_t n = rtp_seq(p, 0x1001, 5400, 60);
    int m = wrtc_srtp_protect(a, p, n, sizeof p);
    T_ASSERT(r, wrtc_srtp_unprotect(b, p, (size_t)m) == (int)n, "the old SSRC keep working");
    wrtc_srtp_destroy(a);
    wrtc_srtp_destroy(b);
}

/* ------------------------------------------------------------------ desempenho e robustez */

/* Lotes de 200 pacotes (o relogio tem resolucao de 1 us e cada pacote leva perto disso):
 * prepara o lote fora do tempo, cronometra protege do lote inteiro e depois desprotege. */
static double measure(WrtcSrtp* a, WrtcSrtp* b, size_t payload, int lotes, double* ns_open, int* failures)
{
    static uint8_t batch[200][1500];
    static int tam[200];
    uint64_t t_prot = 0, t_open = 0;
    uint16_t seq = 0;
    size_t n = 0;
    for (int k = 0; k < lotes; k++)
    {
        for (int i = 0; i < 200; i++) n = rtp_seq(batch[i], 0x5150, seq++, payload);
        uint64_t t0 = wrtc_now_us();
        for (int i = 0; i < 200; i++) tam[i] = wrtc_srtp_protect(a, batch[i], n, sizeof batch[i]);
        uint64_t t1 = wrtc_now_us();
        for (int i = 0; i < 200; i++) if (wrtc_srtp_unprotect(b, batch[i], (size_t)tam[i]) != (int)n) (*failures)++;
        uint64_t t2 = wrtc_now_us();
        t_prot += t1 - t0;
        t_open += t2 - t1;
    }
    *ns_open = 1000.0 * (double)t_open / (lotes * 200.0);
    return 1000.0 * (double)t_prot / (lotes * 200.0);
}

void test_srtp_performance(TestResult* r)
{
    static const int profiles[2] = { WRTC_SRTP_PROFILE_AEAD_GCM, WRTC_SRTP_PROFILE_AES_CM_80 };
    static const size_t loads[2] = { 1188, 160 };
    t_start(r);
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++)
        {
            WrtcSrtp* a = master(profiles[i]);
            WrtcSrtp* b = master(profiles[i]);
            T_ASSERT(r, a && b, "sessions");
            int failures = 0;
            double open_message, prot = measure(a, b, loads[j], 100, &open_message, &failures);
            wrtc_srtp_destroy(a);
            wrtc_srtp_destroy(b);
            if (getenv("WRTC_TEST_VERBOSE"))
                printf("  SRTP %s, payload %zu: protects %.0f ns, unprotects %.0f ns per packet\n", profiles[i] == WRTC_SRTP_PROFILE_AEAD_GCM ? "GCM" : "AES-CM", loads[j], prot, open_message);
            T_ASSERT(r, failures == 0, "%d packets did not open in the measurement", failures);
            /* alarme de regressao grosseira, nao meta: nativo e ~1-5 us; o ARM emulado pelo qemu chega a ~140 us */
            T_ASSERT(r, prot < 1000000.0 && open_message < 1000000.0, "more than 1 ms per packet (%.0f / %.0f ns): something is wrong", prot, open_message);
        }
}

static uint32_t g_junk = 0x51A7u;
static uint32_t garbage(void) { g_junk = g_junk * 1103515245u + 12345u; return g_junk >> 8; }

void test_srtp_corrupted_not_split(TestResult* r)
{
    uint8_t p[400];
    t_start(r);
    for (int pf = 0; pf < 2; pf++)
    {
        WrtcSrtp* b = master(pf ? WRTC_SRTP_PROFILE_AEAD_GCM : WRTC_SRTP_PROFILE_AES_CM_80);
        T_ASSERT(r, b != NULL, "session");
        for (int i = 0; i < 20000; i++)
        {
            size_t n = garbage() % 400;
            for (size_t k = 0; k < n; k++) p[k] = (uint8_t)garbage();
            if (n) p[0] = (uint8_t)(0x80 | (p[0] & 0x3F));     /* versao 2: forca o analisador */
            int d = (i & 1) ? wrtc_srtcp_unprotect(b, p, n) : wrtc_srtp_unprotect(b, p, n);
            if (d >= 0) { wrtc_srtp_destroy(b); T_ASSERT(r, 0, "junk %d was accepted (%d)", i, d); }
        }
        const WrtcSrtpCounters* ct = wrtc_srtp_counters(b);
        long long refusals = ct->failures_authentication + ct->malformed;
        wrtc_srtp_destroy(b);
        T_ASSERT(r, refusals > 15000, "refused by authentication or format: %lld", refusals);
    }
    T_ASSERT(r, wrtc_srtp_protect(NULL, p, 12, 100) == WRTC_ERROR_ARGUMENT, "null");
}

void test_srtp_slot_of_ssrc_finished(TestResult* r)
{
    /* A13 (pendencia 4.2): a tabela tinha WRTC_SRTP_MAX_SSRC vagas por sentido e nada as liberava.
     * Encerrar um SSRC (o BYE dele) libera a vaga para um SSRC novo -- so quando a tabela enche, o
     * encerrado mais antigo primeiro --, a janela do encerrado continua recusando repeticao ate a
     * vaga ser dada, e o SSRC que volta (autenticado) deixa de ser encerrado. */
    uint8_t p[200], stale[200];
    size_t nv = 0;
    int mv = 0;
    t_start(r);
    WrtcSrtp* a = master(WRTC_SRTP_PROFILE_AEAD_GCM);
    WrtcSrtp* b = master(WRTC_SRTP_PROFILE_AEAD_GCM);
    WrtcSrtp* a2 = master(WRTC_SRTP_PROFILE_AEAD_GCM);   /* os SSRC novos: a tabela de envio de 'a' tambem enche */
    if (!a || !b || !a2) { wrtc_srtp_destroy(a); wrtc_srtp_destroy(b); wrtc_srtp_destroy(a2); }
    T_ASSERT(r, a && b && a2, "sessions");
    int full = 0;
    for (uint32_t s = 0; s < WRTC_SRTP_MAX_SSRC; s++)
    {
        size_t n = rtp_seq(p, 0x3000 + s, 10, 20);
        int m = wrtc_srtp_protect(a, p, n, sizeof p);
        if (s == 6) { memcpy(stale, p, (size_t)m); nv = n; mv = m; }
        if (m > 0 && wrtc_srtp_unprotect(b, p, (size_t)m) == (int)n) full++;
    }
    /* cheia: o 33o autentica e e recusado */
    size_t n = rtp_seq(p, 0x4000, 1, 20);
    int m = wrtc_srtp_protect(a2, p, n, sizeof p);
    int refused = m > 0 && wrtc_srtp_unprotect(b, p, (size_t)m) < 0;
    /* encerrar o 5 e o 6 (nessa ordem): o 6 encerrado continua recusando a repeticao */
    int enc5 = wrtc_srtp_shutdown(b, 0x3005, 0), enc6 = wrtc_srtp_shutdown(b, 0x3006, 0), unknown = wrtc_srtp_shutdown(b, 0x9999, 0);
    int repetition = wrtc_srtp_unprotect(b, stale, (size_t)mv);
    /* um SSRC novo pega a vaga do encerrado mais antigo (o 5) */
    n = rtp_seq(p, 0x4001, 1, 20);
    m = wrtc_srtp_protect(a2, p, n, sizeof p);
    int fresh = m > 0 && wrtc_srtp_unprotect(b, p, (size_t)m) == (int)n;
    long long roc5 = wrtc_srtp_roc(b, 0x3005, 0), roc6 = wrtc_srtp_roc(b, 0x3006, 0);
    /* o 6 volta, autenticado: a vaga e dele de novo, e o proximo novo e recusado */
    n = rtp_seq(p, 0x3006, 11, 20);
    m = wrtc_srtp_protect(a, p, n, sizeof p);
    int voltou = m > 0 && wrtc_srtp_unprotect(b, p, (size_t)m) == (int)n;
    n = rtp_seq(p, 0x4002, 1, 20);
    m = wrtc_srtp_protect(a2, p, n, sizeof p);
    int after = m > 0 ? wrtc_srtp_unprotect(b, p, (size_t)m) : 0;
    const WrtcSrtpCounters* ct = wrtc_srtp_counters(b);
    long long reused = ct->ssrc_reused, refused_count = ct->ssrc_refused;
    wrtc_srtp_destroy(a);
    wrtc_srtp_destroy(b);
    wrtc_srtp_destroy(a2);
    (void)nv;
    T_ASSERT(r, full == WRTC_SRTP_MAX_SSRC && refused, "%d of %d SSRC; the extra one refused %d", full, WRTC_SRTP_MAX_SSRC, refused);
    T_ASSERT(r, enc5 == 1 && enc6 == 1 && unknown == 0, "encerra: %d %d, desconhecido %d", enc5, enc6, unknown);
    T_ASSERT(r, repetition == WRTC_ERROR_REPEATED, "a repetition of a closed SSRC packet returned %d (should be repeated)", repetition);
    T_ASSERT(r, fresh && roc5 == -1 && roc6 == 0, "the new SSRC should take the slot of 5 (new %d, roc of 5 %lld, of 6 %lld)", fresh, roc5, roc6);
    T_ASSERT(r, voltou && after < 0 && after != WRTC_ERROR_CRYPTO, "6 came back %d; with it active, the next new one should be refused (%d)", voltou, after);
    T_ASSERT(r, reused == 1 && refused_count == 2, "contadores: %lld reaproveitados, %lld recusados", reused, refused_count);
}
