//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Dtls (etapa 2.5): DTLS-SRTP (motor da crypto/ + camada dtls/).
//
//  Duas pontas nossas (A e B), cada uma com certificado e contexto proprios, num canal em
//  memoria com relogio virtual: latencia de 20 ms, perda, duplicacao e reordenacao por sorteio
//  deterministico, e descarte dirigido de datagramas. O relogio da BoringSSL segue o virtual
//  (o motor injeta o 'agora' de cada chamada), entao retransmissao e limite sao conferidos ao
//  milissegundo.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "dtls/wrtc_dtls.h"
#include "crypto/wrtc_crypto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEG  1000000ULL
#define MS   1000ULL
#define MAXP 512

typedef struct Dg { uint64_t when, seq; int to; int n; uint8_t d[1600]; } Dg;

typedef struct Peer
{
    WrtcCertificate*  cert;
    WrtcDtlsContext* ctx;
    WrtcDtls*         d;
    int               sent, received_count, largest;
    uint64_t          send_when[64];         /* quando saiu cada datagrama (os 64 primeiros) */
    uint64_t          drop_ate;             /* descarta o que esta ponta mandar antes deste instante */
    int               muted;                     /* descarta tudo que esta ponta mandar */
    int               app_n;
    uint8_t           app[1600];
    size_t            app_tam;
    uint64_t          did_connect;
} Peer;

typedef struct Par
{
    uint64_t now, seq;
    Peer    p[2];
    Dg*      queue;
    int      nf;
    int      loss, dup, reorder_ms;
    uint32_t seed;
    uint64_t latency;
    int      lost_count, duplicates;
} Par;

static uint32_t draws(Par* s) { s->seed = s->seed * 1103515245u + 12345u; return (s->seed >> 8) & 0xFFFFFF; }

static void put(Par* s, int to, const uint8_t* d, int n)
{
    if (s->loss && (int)(draws(s) % 100) < s->loss) { s->lost_count++; return; }
    int copies = (s->dup && (int)(draws(s) % 100) < s->dup) ? 2 : 1;
    if (copies == 2) s->duplicates++;
    for (int c = 0; c < copies && s->nf < MAXP; c++)
    {
        Dg* g = &s->queue[s->nf++];
        g->when = s->now + s->latency + (s->reorder_ms ? (draws(s) % (uint32_t)s->reorder_ms) * MS : 0);
        g->seq = s->seq++;
        g->to = to;
        g->n = n;
        memcpy(g->d, d, (size_t)n);
    }
}

static void drain(Par* s, int i)
{
    uint8_t buf[1600];
    int n;
    Peer* p = &s->p[i];
    while ((n = wrtc_dtls_next_send(p->d, buf, sizeof buf)) > 0)
    {
        if (p->sent < 64) p->send_when[p->sent] = s->now;
        p->sent++;
        if (n > p->largest) p->largest = n;
        if (p->muted) continue;
        if (s->now < p->drop_ate) continue;
        put(s, 1 - i, buf, n);
    }
}

static void deliver(Par* s, const Dg* g)
{
    Peer* p = &s->p[g->to];
    uint8_t app[1600];
    p->received_count++;
    int r = wrtc_dtls_receive(p->d, g->d, (size_t)g->n, s->now, app, sizeof app);
    while (r > 0)
    {
        p->app_n++;
        memcpy(p->app, app, (size_t)r);
        p->app_tam = (size_t)r;
        r = wrtc_dtls_read(p->d, app, sizeof app, s->now);
    }
}

static void mark_connection(Par* s)
{
    for (int i = 0; i < 2; i++)
        if (!s->p[i].did_connect && wrtc_dtls_state(s->p[i].d) == WRTC_DTLS_CONNECTED) s->p[i].did_connect = s->now;
}

static void of_step(Par* s)
{
    static Dg g;
    for (int run_loop = 0; run_loop < 500; run_loop++)
    {
        int touched = 0;
        for (int i = 0; i < 2; i++) { wrtc_dtls_tick(s->p[i].d, s->now); drain(s, i); }
        for (;;)
        {
            int k = -1;
            for (int j = 0; j < s->nf; j++)
                if (s->queue[j].when <= s->now && (k < 0 || s->queue[j].when < s->queue[k].when ||
                    (s->queue[j].when == s->queue[k].when && s->queue[j].seq < s->queue[k].seq))) k = j;
            if (k < 0) break;
            g = s->queue[k];
            s->queue[k] = s->queue[--s->nf];
            deliver(s, &g);
            drain(s, 0);
            drain(s, 1);
            touched = 1;
        }
        mark_connection(s);
        if (!touched) break;
    }
}

typedef int (*Cond)(Par* s);

static int run_ate(Par* s, uint64_t limit, Cond cond)
{
    of_step(s);
    while (s->now < limit)
    {
        if (cond && cond(s)) return 1;
        uint64_t t = limit;
        for (int i = 0; i < 2; i++) { uint64_t q = wrtc_dtls_deadline(s->p[i].d); if (q > s->now && q < t) t = q; }
        for (int j = 0; j < s->nf; j++) if (s->queue[j].when < t) t = s->queue[j].when;
        if (t <= s->now) t = s->now + MS;
        s->now = t;
        of_step(s);
    }
    return cond ? cond(s) : 1;
}

static int connectedCount(Par* s)
{
    return wrtc_dtls_state(s->p[0].d) == WRTC_DTLS_CONNECTED && wrtc_dtls_state(s->p[1].d) == WRTC_DTLS_CONNECTED;
}

static int finished(Par* s)
{
    for (int i = 0; i < 2; i++)
    {
        WrtcDtlsState e = wrtc_dtls_state(s->p[i].d);
        if (e == WRTC_DTLS_CONNECTING || e == WRTC_DTLS_NEW) return 0;
    }
    return 1;
}

typedef struct Opc
{
    int      client_a;                 /* 1: A e o cliente DTLS */
    uint16_t mtu;
    int      fingerprint_wrong[2];       /* a ponta i espera a impressao de um terceiro certificado */
    int      profiles[2][2], n_profiles[2];
    uint32_t limit_ms;
} Opc;

static Opc opc_default(void) { Opc o; memset(&o, 0, sizeof o); o.client_a = 1; return o; }

static void par_destroy(Par* s)
{
    if (!s) return;
    for (int i = 0; i < 2; i++)
    {
        wrtc_dtls_destroy(s->p[i].d);
        wrtc_dtls_context_destroy(s->p[i].ctx);
        wrtc_certificate_destroy(s->p[i].cert);
    }
    free(s->queue);
    free(s);
}

static Par* par_create(const Opc* o)
{
    Par* s = (Par*)calloc(1, sizeof(Par));
    if (!s) return NULL;
    s->queue = (Dg*)calloc(MAXP, sizeof(Dg));
    s->now = 1 * SEG;
    s->latency = 20 * MS;
    s->seed = 1;
    WrtcCertificate* third = NULL;
    if (o->fingerprint_wrong[0] || o->fingerprint_wrong[1]) third = wrtc_certificate_generate();
    for (int i = 0; i < 2; i++)
    {
        s->p[i].cert = wrtc_certificate_generate();
        s->p[i].ctx = s->p[i].cert ? wrtc_dtls_context_create(s->p[i].cert) : NULL;
        if (s->p[i].ctx && o->n_profiles[i]) wrtc_dtls_context_profiles(s->p[i].ctx, o->profiles[i], o->n_profiles[i]);
    }
    if (!s->queue || !s->p[0].ctx || !s->p[1].ctx || ((o->fingerprint_wrong[0] || o->fingerprint_wrong[1]) && !third))
    {
        wrtc_certificate_destroy(third);
        par_destroy(s);
        return NULL;
    }
    for (int i = 0; i < 2; i++)
    {
        WrtcDtlsConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.client = (i == 0) == (o->client_a != 0);
        cfg.alg_remote = "sha-256";
        cfg.fingerprint_remote = wrtc_certificate_fingerprint(o->fingerprint_wrong[i] ? third : s->p[1 - i].cert);
        cfg.mtu = o->mtu;
        cfg.limit_ms = o->limit_ms;
        s->p[i].d = wrtc_dtls_create(s->p[i].ctx, &cfg);
    }
    wrtc_certificate_destroy(third);
    if (!s->p[0].d || !s->p[1].d) { par_destroy(s); return NULL; }
    for (int i = 0; i < 2; i++) wrtc_dtls_init(s->p[i].d, s->now);
    return s;
}

typedef void (*BodyDtls)(TestResult* r, Par* s);

static void with_par(TestResult* r, const Opc* o, BodyDtls body)
{
    t_start(r);
    Par* s = par_create(o);
    T_ASSERT(r, s != NULL, "create both ends");
    body(r, s);
    par_destroy(s);
}

static void check_keys(TestResult* r, Par* s, int profile)
{
    WrtcSrtpKeys a, b;
    static const uint8_t zero[16] = { 0 };
    T_ASSERT(r, wrtc_dtls_srtp_keys(s->p[0].d, &a) == WRTC_OK && wrtc_dtls_srtp_keys(s->p[1].d, &b) == WRTC_OK, "keys of both sides");
    T_ASSERT(r, a.profile == profile && b.profile == profile, "SRTP profile %d (expected %d)", a.profile, profile);
    size_t salt = profile == WRTC_DTLS_PROFILE_AEAD_GCM ? 12 : 14;
    T_ASSERT(r, a.n_key == 16 && a.n_salt == salt, "key size %zu salt %zu", a.n_key, a.n_salt);
    T_ASSERT(r, memcmp(a.local_key, b.remote_key, 16) == 0 && memcmp(a.local_salt, b.remote_salt, salt) == 0, "what A protects, B checks");
    T_ASSERT(r, memcmp(a.remote_key, b.local_key, 16) == 0 && memcmp(a.remote_salt, b.local_salt, salt) == 0, "what B protects, A checks");
    T_ASSERT(r, memcmp(a.local_key, a.remote_key, 16) != 0, "one direction does not use the other's key");
    T_ASSERT(r, memcmp(a.local_key, zero, 16) != 0 && memcmp(a.remote_key, zero, 16) != 0, "non-null keys");
}

static void switch_data(TestResult* r, Par* s, size_t tam)
{
    uint8_t m[1600];
    for (size_t i = 0; i < tam; i++) m[i] = (uint8_t)(i * 7 + tam);
    for (int i = 0; i < 2; i++)
    {
        int before = s->p[1 - i].app_n;
        T_ASSERT(r, wrtc_dtls_send(s->p[i].d, m, tam, s->now) == WRTC_OK, "send %zu bytes", tam);
        run_ate(s, s->now + 200 * MS, NULL);
        T_ASSERT(r, s->p[1 - i].app_n == before + 1 && s->p[1 - i].app_tam == tam && memcmp(s->p[1 - i].app, m, tam) == 0,
                 "%zu bytes arrived identical (%d -> %d)", tam, i, 1 - i);
    }
}

/* ------------------------------------------------------------------ papel, chaves, separacao */

void test_dtls_role_by_setup(TestResult* r)
{
    int c = -1;
    t_start(r);
    T_ASSERT(r, wrtc_dtls_role(WRTC_SDP_ACTPASS, WRTC_SDP_ACTIVE, &c) == WRTC_OK && c == 0, "I offered actpass, the answer is active: I am the server");
    T_ASSERT(r, wrtc_dtls_role(WRTC_SDP_ACTPASS, WRTC_SDP_PASSIVE, &c) == WRTC_OK && c == 1, "I offered actpass, the answer is passive: I am the client");
    T_ASSERT(r, wrtc_dtls_role(WRTC_SDP_ACTIVE, WRTC_SDP_ACTPASS, &c) == WRTC_OK && c == 1, "I answered active: I am the client");
    T_ASSERT(r, wrtc_dtls_role(WRTC_SDP_PASSIVE, WRTC_SDP_ACTPASS, &c) == WRTC_OK && c == 0, "I answered passive: I am the server");
    T_ASSERT(r, wrtc_dtls_role(WRTC_SDP_ACTPASS, WRTC_SDP_SETUP_NONE, &c) == WRTC_OK && c == 0, "an answer without setup means active (RFC 4145)");
    T_ASSERT(r, wrtc_dtls_role(WRTC_SDP_ACTPASS, WRTC_SDP_ACTPASS, &c) == WRTC_ERROR_FORMAT, "an actpass answer is invalid");
    T_ASSERT(r, wrtc_dtls_role(WRTC_SDP_ACTIVE, WRTC_SDP_ACTIVE, &c) == WRTC_ERROR_FORMAT, "both active");
    T_ASSERT(r, wrtc_dtls_role(WRTC_SDP_PASSIVE, WRTC_SDP_PASSIVE, &c) == WRTC_ERROR_FORMAT, "both passive");
    T_ASSERT(r, wrtc_dtls_role(WRTC_SDP_SETUP_NONE, WRTC_SDP_ACTIVE, &c) == WRTC_ERROR_FORMAT, "our setup must exist");
}

void test_dtls_divide_keys_srtp(TestResult* r)
{
    uint8_t mat[60];
    WrtcSrtpKeys k;
    t_start(r);
    for (int i = 0; i < 60; i++) mat[i] = (uint8_t)i;
    T_ASSERT(r, wrtc_srtp_material_size(WRTC_DTLS_PROFILE_AES_CM_80) == 60 && wrtc_srtp_material_size(WRTC_DTLS_PROFILE_AEAD_GCM) == 56, "sizes");
    /* AES-CM: client_key 0..15 | server_key 16..31 | client_salt 32..45 | server_salt 46..59 */
    T_ASSERT(r, wrtc_srtp_divide(WRTC_DTLS_PROFILE_AES_CM_80, 1, mat, 60, &k) == WRTC_OK, "split (client)");
    T_ASSERT(r, k.local_key[0] == 0 && k.local_key[15] == 15 && k.remote_key[0] == 16 && k.local_salt[0] == 32 && k.local_salt[13] == 45 &&
             k.remote_salt[0] == 46 && k.remote_salt[13] == 59, "client: local = client_write, remote = server_write");
    T_ASSERT(r, wrtc_srtp_divide(WRTC_DTLS_PROFILE_AES_CM_80, 0, mat, 60, &k) == WRTC_OK && k.local_key[0] == 16 && k.remote_key[0] == 0 &&
             k.local_salt[0] == 46 && k.remote_salt[0] == 32, "server: the opposite");
    /* GCM: sais de 12 */
    T_ASSERT(r, wrtc_srtp_divide(WRTC_DTLS_PROFILE_AEAD_GCM, 1, mat, 56, &k) == WRTC_OK && k.n_salt == 12 && k.local_salt[0] == 32 &&
             k.local_salt[11] == 43 && k.remote_salt[0] == 44 && k.remote_salt[11] == 55, "GCM: client_salt 32..43, server_salt 44..55");
    T_ASSERT(r, wrtc_srtp_divide(WRTC_DTLS_PROFILE_AEAD_GCM, 1, mat, 60, &k) == WRTC_ERROR_SHORT, "wrong size");
    T_ASSERT(r, wrtc_srtp_divide(2, 1, mat, 60, &k) == WRTC_ERROR_SUPPORT, "unsupported profile");
}

void test_dtls_looks(TestResult* r)
{
    uint8_t d[16] = { 0 };
    t_start(r);
    for (int b = 0; b < 256; b++)
    {
        d[0] = (uint8_t)b;
        if (wrtc_dtls_looks_like(d, 16) != (b >= 20 && b <= 63)) T_ASSERT(r, 0, "first byte %d classified wrong", b);
    }
    d[0] = 22;
    T_ASSERT(r, !wrtc_dtls_looks_like(d, 12), "less than a record header (13) is not DTLS");
}

/* ------------------------------------------------------------------ handshake */

static void body_handshake(TestResult* r, Par* s)
{
    T_ASSERT(r, run_ate(s, 5 * SEG, connectedCount), "connect (A %d, B %d: %s / %s)", (int)wrtc_dtls_state(s->p[0].d), (int)wrtc_dtls_state(s->p[1].d),
             wrtc_dtls_reason(s->p[0].d), wrtc_dtls_reason(s->p[1].d));
    uint64_t t = (s->p[0].did_connect > s->p[1].did_connect ? s->p[0].did_connect : s->p[1].did_connect) - 1 * SEG;
    T_ASSERT(r, t <= 100 * MS, "connected in %llu ms (2 round trips of 40 ms)", (unsigned long long)(t / MS));
    T_ASSERT(r, strcmp(wrtc_dtls_engine_version(wrtc_dtls_get_engine(s->p[0].d)), "DTLSv1.2") == 0, "DTLS 1.2: %s", wrtc_dtls_engine_version(wrtc_dtls_get_engine(s->p[0].d)));
    T_ASSERT(r, wrtc_dtls_engine_retransmissions(wrtc_dtls_get_engine(s->p[0].d)) == 0 && wrtc_dtls_engine_retransmissions(wrtc_dtls_get_engine(s->p[1].d)) == 0,
             "no loss, no retransmission");
    check_keys(r, s, WRTC_DTLS_PROFILE_AEAD_GCM);
    switch_data(r, s, 100);
}

void test_dtls_handshake_in_memory(TestResult* r)
{
    Opc o = opc_default();
    with_par(r, &o, body_handshake);
    if (!r->ok) return;
    TestResult r2;
    o.client_a = 0;                                        /* B e o cliente */
    with_par(&r2, &o, body_handshake);
    if (!r2.ok) *r = r2;
}

static void body_aes_cm(TestResult* r, Par* s)
{
    T_ASSERT(r, run_ate(s, 5 * SEG, connectedCount), "connect: %s / %s", wrtc_dtls_reason(s->p[0].d), wrtc_dtls_reason(s->p[1].d));
    check_keys(r, s, WRTC_DTLS_PROFILE_AES_CM_80);
}

static void body_without_profile(TestResult* r, Par* s)
{
    WrtcSrtpKeys k;
    run_ate(s, 5 * SEG, finished);
    T_ASSERT(r, wrtc_dtls_state(s->p[0].d) == WRTC_DTLS_FAILED, "no common SRTP profile: FAILED (state %d)", (int)wrtc_dtls_state(s->p[0].d));
    T_ASSERT(r, strstr(wrtc_dtls_reason(s->p[0].d), "SRTP") != NULL, "reason: %s", wrtc_dtls_reason(s->p[0].d));
    T_ASSERT(r, wrtc_dtls_srtp_keys(s->p[0].d, &k) == WRTC_ERROR_STATE, "no keys");
}

void test_dtls_profiles_srtp(TestResult* r)
{
    Opc o = opc_default();
    o.profiles[1][0] = WRTC_DTLS_PROFILE_AES_CM_80;            /* B so aceita AES-CM: negocia AES-CM */
    o.n_profiles[1] = 1;
    with_par(r, &o, body_aes_cm);
    if (!r->ok) return;
    TestResult r2;
    o.profiles[0][0] = WRTC_DTLS_PROFILE_AEAD_GCM;              /* A so GCM, B so AES-CM: nada em comum */
    o.n_profiles[0] = 1;
    with_par(&r2, &o, body_without_profile);
    if (!r2.ok) *r = r2;
}

/* ------------------------------------------------------------------ rede ruim */

static void body_network_bad(TestResult* r, Par* s)
{
    T_ASSERT(r, run_ate(s, 30 * SEG, connectedCount), "connect with loss, duplication and reordering (seed %u): %s / %s",
             s->seed, wrtc_dtls_reason(s->p[0].d), wrtc_dtls_reason(s->p[1].d));
    check_keys(r, s, WRTC_DTLS_PROFILE_AEAD_GCM);
}

void test_dtls_loss_reordering_duplication(TestResult* r)
{
    static const uint32_t seeds[6] = { 3, 17, 99, 2026, 31337, 777777 };
    int retrans = 0, lost_count = 0, duplicates = 0;
    for (int k = 0; k < 6; k++)
    {
        Opc o = opc_default();
        t_start(r);
        Par* s = par_create(&o);
        T_ASSERT(r, s != NULL, "create");
        s->loss = 25;
        s->dup = 20;
        s->reorder_ms = 60;
        s->seed = seeds[k];
        body_network_bad(r, s);
        retrans += wrtc_dtls_engine_retransmissions(wrtc_dtls_get_engine(s->p[0].d)) + wrtc_dtls_engine_retransmissions(wrtc_dtls_get_engine(s->p[1].d));
        lost_count += s->lost_count;
        duplicates += s->duplicates;
        par_destroy(s);
        if (!r->ok) return;
    }
    T_ASSERT(r, lost_count > 0 && duplicates > 0, "the bad network happened (lost %d, duplicated %d)", lost_count, duplicates);
    T_ASSERT(r, retrans > 0, "and the loss was covered by retransmission (%d)", retrans);
}

/* ------------------------------------------------------------------ impressao digital */

static void body_fingerprint(TestResult* r, Par* s)
{
    WrtcSrtpKeys k;
    run_ate(s, 5 * SEG, finished);
    T_ASSERT(r, wrtc_dtls_state(s->p[0].d) == WRTC_DTLS_FAILED && wrtc_dtls_state(s->p[1].d) == WRTC_DTLS_FAILED,
             "both FAILED (A %d, B %d)", (int)wrtc_dtls_state(s->p[0].d), (int)wrtc_dtls_state(s->p[1].d));
    T_ASSERT(r, wrtc_dtls_srtp_keys(s->p[0].d, &k) == WRTC_ERROR_STATE && wrtc_dtls_srtp_keys(s->p[1].d, &k) == WRTC_ERROR_STATE, "no SRTP key");
}

static void body_fingerprint_b(TestResult* r, Par* s)
{
    body_fingerprint(r, s);
    if (!r->ok) return;
    T_ASSERT(r, strstr(wrtc_dtls_reason(s->p[1].d), "peer fingerprint") != NULL, "B says the reason: %s", wrtc_dtls_reason(s->p[1].d));
    T_ASSERT(r, strstr(wrtc_dtls_reason(s->p[0].d), "BAD_CERTIFICATE") != NULL, "A received the bad_certificate alert: %s", wrtc_dtls_reason(s->p[0].d));
}

static void body_fingerprint_a(TestResult* r, Par* s)
{
    body_fingerprint(r, s);
    if (!r->ok) return;
    T_ASSERT(r, strstr(wrtc_dtls_reason(s->p[0].d), "peer fingerprint") != NULL, "the client refuses the server: %s", wrtc_dtls_reason(s->p[0].d));
}

void test_dtls_fingerprint_wrong_kill(TestResult* r)
{
    Opc o = opc_default();
    o.fingerprint_wrong[1] = 1;                              /* o servidor (B) espera outra impressao */
    with_par(r, &o, body_fingerprint_b);
    if (!r->ok) return;
    TestResult r2;
    o = opc_default();
    o.fingerprint_wrong[0] = 1;                              /* o cliente (A) espera outra impressao */
    with_par(&r2, &o, body_fingerprint_a);
    if (!r2.ok) *r = r2;
}

/* ------------------------------------------------------------------ temporizador */

static void body_flight_lost(TestResult* r, Par* s)
{
    /* o ClientHello ja saiu na criacao (inicia): o primeiro envio de A e ele */
    T_ASSERT(r, run_ate(s, 5 * SEG, connectedCount), "connect after losing the ClientHello");
    T_ASSERT(r, s->p[0].sent >= 2 && s->p[0].send_when[1] - s->p[0].send_when[0] == 400 * MS,
             "retransmitted exactly 400 ms later (RFC 9147), was %llu ms",
             (unsigned long long)((s->p[0].send_when[1] - s->p[0].send_when[0]) / MS));
    T_ASSERT(r, wrtc_dtls_engine_retransmissions(wrtc_dtls_get_engine(s->p[0].d)) >= 1, "counted the retransmission");
    check_keys(r, s, WRTC_DTLS_PROFILE_AEAD_GCM);
}

static void body_flight_server(TestResult* r, Par* s)
{
    T_ASSERT(r, run_ate(s, 5 * SEG, connectedCount), "connect after losing the server flight");
    T_ASSERT(r, wrtc_dtls_engine_retransmissions(wrtc_dtls_get_engine(s->p[0].d)) + wrtc_dtls_engine_retransmissions(wrtc_dtls_get_engine(s->p[1].d)) >= 1,
             "alguem retransmitiu");
    check_keys(r, s, WRTC_DTLS_PROFILE_AEAD_GCM);
}

void test_dtls_timer_retransmits(TestResult* r)
{
    Opc o = opc_default();
    t_start(r);
    /* perder o ClientHello: a ponta A descarta o que ja esta na fila dela antes de o laco rodar */
    Par* s = par_create(&o);
    T_ASSERT(r, s != NULL, "create");
    s->p[0].drop_ate = s->now + 1;                    /* so o envio do instante inicial: o ClientHello */
    body_flight_lost(r, s);
    par_destroy(s);
    if (!r->ok) return;
    s = par_create(&o);
    T_ASSERT(r, s != NULL, "create");
    s->p[1].drop_ate = s->now + 30 * MS;              /* o primeiro voo do servidor (sai em 20 ms) */
    body_flight_server(r, s);
    par_destroy(s);
}

/* ------------------------------------------------------------------ MTU */

static void body_mtu(TestResult* r, Par* s)
{
    T_ASSERT(r, run_ate(s, 5 * SEG, connectedCount), "connect with MTU 500: %s / %s", wrtc_dtls_reason(s->p[0].d), wrtc_dtls_reason(s->p[1].d));
    T_ASSERT(r, s->p[0].largest <= 500 && s->p[1].largest <= 500, "no datagram above 500 (A %d, B %d)", s->p[0].largest, s->p[1].largest);
    T_ASSERT(r, s->p[1].sent >= 3, "the server flight (with certificate) was fragmented (%d datagrams)", s->p[1].sent);
    switch_data(r, s, 400);
}

void test_dtls_mtu_respected(TestResult* r)
{
    Opc o = opc_default();
    o.mtu = 500;
    with_par(r, &o, body_mtu);
}

/* ------------------------------------------------------------------ dados e fechamento */

static void body_data(TestResult* r, Par* s)
{
    T_ASSERT(r, run_ate(s, 5 * SEG, connectedCount), "connect");
    switch_data(r, s, 1);
    switch_data(r, s, 600);
    switch_data(r, s, 1150);                                /* SCTP de 1150 cabe no MTU de 1200 */
    T_ASSERT(r, s->p[0].largest <= 1200 && s->p[1].largest <= 1200, "datagrams up to 1200 (A %d, B %d)", s->p[0].largest, s->p[1].largest);
    T_ASSERT(r, wrtc_dtls_close(s->p[0].d, s->now) == WRTC_OK && wrtc_dtls_state(s->p[0].d) == WRTC_DTLS_CLOSED, "A closes");
    run_ate(s, s->now + 200 * MS, NULL);
    T_ASSERT(r, wrtc_dtls_state(s->p[1].d) == WRTC_DTLS_CLOSED, "B received the close_notify (state %d)", (int)wrtc_dtls_state(s->p[1].d));
    T_ASSERT(r, strstr(wrtc_dtls_reason(s->p[1].d), "close_notify") != NULL, "reason: %s", wrtc_dtls_reason(s->p[1].d));
    T_ASSERT(r, wrtc_dtls_send(s->p[0].d, "x", 1, s->now) == WRTC_ERROR_STATE && wrtc_dtls_send(s->p[1].d, "x", 1, s->now) == WRTC_ERROR_STATE,
             "closed does not send");
}

void test_dtls_data_e_closing(TestResult* r)
{
    Opc o = opc_default();
    with_par(r, &o, body_data);
}

/* ------------------------------------------------------------------ limite */

static void body_limit(TestResult* r, Par* s)
{
    s->p[1].muted = 1;                                       /* o servidor nunca responde */
    run_ate(s, 60 * SEG, finished);
    T_ASSERT(r, wrtc_dtls_state(s->p[0].d) == WRTC_DTLS_FAILED, "FAILED without response (state %d)", (int)wrtc_dtls_state(s->p[0].d));
    T_ASSERT(r, s->now - 1 * SEG == 10 * SEG, "at the 10 s limit, was at %llu ms", (unsigned long long)((s->now - 1 * SEG) / MS));
    T_ASSERT(r, strstr(wrtc_dtls_reason(s->p[0].d), "not finished") != NULL, "reason: %s", wrtc_dtls_reason(s->p[0].d));
    int n = wrtc_dtls_engine_retransmissions(wrtc_dtls_get_engine(s->p[0].d));
    /* 400 ms dobrando: 0,4 + 0,8 + 1,6 + 3,2 = 6 s; a proxima seria em 12,4 s */
    T_ASSERT(r, n == 4, "ClientHello retransmitted with doubling interval: %d times in 10 s", n);
    T_ASSERT(r, s->p[0].sent == 5 && s->p[0].send_when[4] - s->p[0].send_when[0] == 6 * SEG, "sends at 0; 0.4; 1.2; 2.8; 6.0 s");
}

void test_dtls_limit_of_handshake(TestResult* r)
{
    Opc o = opc_default();
    o.limit_ms = 10000;
    with_par(r, &o, body_limit);
}

/* ------------------------------------------------------------------ robustez */

static uint32_t g_junk = 0xD71Eu;
static uint32_t garbage(void) { g_junk = g_junk * 1103515245u + 12345u; return g_junk >> 8; }

static void body_corrupted(TestResult* r, Par* s)
{
    uint8_t buf[1600], app[1600], sample[1600];
    /* lixo durante o handshake: 200 datagramas com cara de DTLS para cada lado */
    of_step(s);
    for (int i = 0; i < 200; i++)
    {
        size_t n = 13 + garbage() % 200;
        for (size_t k = 0; k < n; k++) buf[k] = (uint8_t)garbage();
        buf[0] = (uint8_t)(20 + garbage() % 44);
        buf[1] = 0xFE;
        buf[2] = (uint8_t)(garbage() & 1 ? 0xFD : 0xFF);
        wrtc_dtls_receive(s->p[i % 2].d, buf, n, s->now, app, sizeof app);
    }
    T_ASSERT(r, run_ate(s, 5 * SEG, connectedCount), "connect despite junk in the handshake: %s / %s", wrtc_dtls_reason(s->p[0].d), wrtc_dtls_reason(s->p[1].d));

    /* uma amostra de dado da aplicacao de A para B, corrompida de todo jeito */
    T_ASSERT(r, wrtc_dtls_send(s->p[0].d, "a sample record", 15, s->now) == WRTC_OK, "send sample");
    int n = wrtc_dtls_next_send(s->p[0].d, sample, sizeof sample);
    T_ASSERT(r, n > 15, "sample");
    for (int k = 0; k < n; k++)
    {
        int rr = wrtc_dtls_receive(s->p[1].d, sample, (size_t)k, s->now, app, sizeof app);
        T_ASSERT(r, rr <= 0, "cut %d delivered data", k);
    }
    for (int i = 0; i < 4000; i++)
    {
        memcpy(buf, sample, (size_t)n);
        int swaps = 1 + (int)(garbage() % 3);
        for (int t = 0; t < swaps; t++) buf[garbage() % (uint32_t)n] ^= (uint8_t)(1 + garbage() % 255);
        int rr = wrtc_dtls_receive(s->p[1].d, buf, (size_t)n, s->now, app, sizeof app);
        T_ASSERT(r, rr <= 0, "tampered record %d was accepted as data (%d bytes)", i, rr);
        T_ASSERT(r, wrtc_dtls_state(s->p[1].d) == WRTC_DTLS_CONNECTED, "tampered %d dropped the connection: %s", i, wrtc_dtls_reason(s->p[1].d));
    }
    /* o original, depois de tudo, ainda vale (a janela anti-repeticao nao foi tocada) */
    int rr = wrtc_dtls_receive(s->p[1].d, sample, (size_t)n, s->now, app, sizeof app);
    T_ASSERT(r, rr == 15 && memcmp(app, "a sample record", 15) == 0, "the original record is accepted (%d)", rr);
    rr = wrtc_dtls_receive(s->p[1].d, sample, (size_t)n, s->now, app, sizeof app);
    T_ASSERT(r, rr == 0, "a repetition of the same record is discarded (%d)", rr);
    switch_data(r, s, 300);
}

void test_dtls_corrupted_not_split(TestResult* r)
{
    Opc o = opc_default();
    with_par(r, &o, body_corrupted);
}

/* ------------------------------------------------------------------ contexto compartilhado */

void test_dtls_context_shared(TestResult* r)
{
    t_start(r);
    WrtcCertificate* cert = wrtc_certificate_generate();
    T_ASSERT(r, cert != NULL, "certificado");
    long long ctx0 = wrtc_counter_live(wrtc_counter_find("BoringSSL SSL_CTX"));
    WrtcDtlsContext* ctx = wrtc_dtls_context_create(cert);
    wrtc_certificate_destroy(cert);                         /* o contexto guarda a referencia dele */
    T_ASSERT(r, ctx != NULL, "contexto");
    WrtcDtls* d[3];
    WrtcDtlsConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.fingerprint_remote = "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF";
    long long ssl0 = wrtc_counter_live(wrtc_counter_find("BoringSSL SSL"));
    for (int i = 0; i < 3; i++) d[i] = wrtc_dtls_create(ctx, &cfg);
    int ok = d[0] && d[1] && d[2];
    long long ssl = wrtc_counter_live(wrtc_counter_find("BoringSSL SSL")) - ssl0;
    long long cx = wrtc_counter_live(wrtc_counter_find("BoringSSL SSL_CTX")) - ctx0;
    WrtcDtlsConfig bad = cfg;
    bad.fingerprint_remote = "00:11";
    WrtcDtls* x = wrtc_dtls_create(ctx, &bad);
    bad = cfg;
    bad.alg_remote = "sha-1";
    WrtcDtls* y = wrtc_dtls_create(ctx, &bad);
    for (int i = 0; i < 3; i++) wrtc_dtls_destroy(d[i]);
    wrtc_dtls_destroy(x);
    wrtc_dtls_destroy(y);
    wrtc_dtls_context_destroy(ctx);
    T_ASSERT(r, ok && ssl == 3 && cx == 1, "3 connections in one context: %lld SSL, %lld SSL_CTX", ssl, cx);
    T_ASSERT(r, !x && !y, "an invalid fingerprint and an algorithm other than sha-256 are refused at creation");
}
