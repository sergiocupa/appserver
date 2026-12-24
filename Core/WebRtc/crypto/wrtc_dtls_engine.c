//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 1 (cripto): motor DTLS sobre a BoringSSL (ver wrtc_dtls_engine.h).

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#ifdef _WIN32
/* sem o wincrypt.h: as macros dele (X509_NAME, ...) colidem com os tipos da BoringSSL */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOCRYPT
#define NOCRYPT
#endif
#include <winsock2.h>                  /* struct timeval */
#else
#include <sys/time.h>
#endif

#include "crypto/wrtc_dtls_engine.h"
#include "crypto/wrtc_crypto_internal.h"
#include "base/wrtc_time.h"
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/pool.h>
#include <openssl/ssl.h>
#include <stdio.h>
#include <string.h>

#if defined(_MSC_VER)
#define WRTC_THREAD_LOCAL __declspec(thread)
#else
#define WRTC_THREAD_LOCAL __thread
#endif

static WrtcCounter g_ctx_alive   = WRTC_COUNTER("WrtcDtlsContext");
static WrtcCounter g_engine_alive = WRTC_COUNTER("WrtcDtlsEngine");
static WrtcCounter g_b_ssl_ctx   = WRTC_COUNTER("BoringSSL SSL_CTX");
static WrtcCounter g_b_ssl       = WRTC_COUNTER("BoringSSL SSL");
static WrtcCounter g_b_bio       = WRTC_COUNTER("BoringSSL BIO");
static WrtcCounter g_b_bio_meth  = WRTC_COUNTER("BoringSSL BIO_METHOD");

/* ------------------------------------------------------------------ relogio */

/* 'agora' da chamada em curso nesta thread; 0 = fora de uma chamada do motor. */
static WRTC_THREAD_LOCAL uint64_t g_clock_us;

static void clock_rate(const SSL* ssl, struct timeval* output)
{
    (void)ssl;
    uint64_t t = g_clock_us ? g_clock_us : wrtc_now_us();
    output->tv_sec = (long)(t / 1000000ULL);
    output->tv_usec = (long)(t % 1000000ULL);
}

/* ------------------------------------------------------------------ estruturas */

struct WrtcDtlsContext
{
    SSL_CTX*    ctx;
    BIO_METHOD* metodo;
};

typedef struct Datagrama
{
    struct Datagrama* next;
    size_t            n;
    uint8_t*          d;               /* logo depois da estrutura, no mesmo bloco do pool */
} Datagrama;

struct WrtcDtlsEngine
{
    WrtcDtlsContext*   c;
    SSL*                ssl;
    BIO*                bio;
    int                 bio_do_ssl;    /* depois de SSL_set_bio, o SSL e dono do BIO */
    WrtcDtlsEngineConfig cfg;
    WrtcDtlsEngineState state;
    const uint8_t*      input;       /* datagrama da vez: o BIO entrega uma vez so */
    size_t              n_input;
    Datagrama*          output_ini;
    Datagrama*          output_tail;
    uint64_t            deadline;
    int                 retransmissions;
    char                reason[160];
};

static int g_index_ex = -1;

/* ------------------------------------------------------------------ BIO de datagramas */

static int bio_write(BIO* b, const char* data, int n)
{
    WrtcDtlsEngine* m = (WrtcDtlsEngine*)BIO_get_data(b);
    if (!m || n <= 0) return n <= 0 ? 0 : -1;
    Datagrama* g = (Datagrama*)wrtc_alloc(sizeof(Datagrama) + (size_t)n);
    if (!g) return -1;
    g->next = NULL;
    g->n = (size_t)n;
    g->d = (uint8_t*)(g + 1);
    memcpy(g->d, data, (size_t)n);
    if (m->output_tail) m->output_tail->next = g;
    else m->output_ini = g;
    m->output_tail = g;
    return n;
}

static int bio_le(BIO* b, char* data, int cap)
{
    WrtcDtlsEngine* m = (WrtcDtlsEngine*)BIO_get_data(b);
    BIO_clear_retry_flags(b);
    if (!m || !m->input)
    {
        BIO_set_retry_read(b);
        return -1;
    }
    size_t k = m->n_input < (size_t)cap ? m->n_input : (size_t)cap;   /* maior que o buffer: o resto se perde, como num socket */
    memcpy(data, m->input, k);
    m->input = NULL;
    return (int)k;
}

static long bio_ctrl(BIO* b, int cmd, long num, void* ptr)
{
    (void)num;
    (void)ptr;
    WrtcDtlsEngine* m = (WrtcDtlsEngine*)BIO_get_data(b);
    switch (cmd)
    {
        case BIO_CTRL_FLUSH:           return 1;
        case BIO_CTRL_DGRAM_QUERY_MTU: return m ? (long)m->cfg.mtu : 0;
        default:                       return 0;
    }
}

static int bio_create(BIO* b)
{
    BIO_set_init(b, 1);
    return 1;
}

static int bio_destroy(BIO* b)
{
    BIO_set_data(b, NULL);
    return 1;
}

/* ------------------------------------------------------------------ verificacao do certificado */

static enum ssl_verify_result_t verify(SSL* ssl, uint8_t* alert)
{
    WrtcDtlsEngine* m = (WrtcDtlsEngine*)SSL_get_ex_data(ssl, g_index_ex);
    const STACK_OF(CRYPTO_BUFFER)* cs = SSL_get0_peer_certificates(ssl);
    if (!m || !cs || sk_CRYPTO_BUFFER_num(cs) < 1) { *alert = SSL_AD_BAD_CERTIFICATE; return ssl_verify_invalid; }
    const CRYPTO_BUFFER* leaf = sk_CRYPTO_BUFFER_value(cs, 0);
    if (!m->cfg.verify(m->cfg.ctx, CRYPTO_BUFFER_data(leaf), CRYPTO_BUFFER_len(leaf)))
    {
        *alert = SSL_AD_BAD_CERTIFICATE;
        return ssl_verify_invalid;
    }
    return ssl_verify_ok;
}

/* ------------------------------------------------------------------ contexto */

WrtcDtlsContext* wrtc_dtls_context_create(const WrtcCertificate* cert)
{
    if (!cert || !cert->x509 || !cert->key) return NULL;
    if (g_index_ex < 0) g_index_ex = SSL_get_ex_new_index(0, NULL, NULL, NULL, NULL);
    if (g_index_ex < 0) return NULL;
    WrtcDtlsContext* c = (WrtcDtlsContext*)wrtc_alloc_zero(sizeof(*c));
    if (!c) return NULL;
    wrtc_counter_add(&g_ctx_alive);                  /* antes: as falhas abaixo passam por destroi */
    c->ctx = SSL_CTX_new(DTLS_method());
    if (c->ctx) wrtc_counter_add(&g_b_ssl_ctx);
    c->metodo = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "wrtc-datagrama");
    if (c->metodo) wrtc_counter_add(&g_b_bio_meth);
    if (!c->ctx || !c->metodo ||
        !BIO_meth_set_write(c->metodo, bio_write) || !BIO_meth_set_read(c->metodo, bio_le) ||
        !BIO_meth_set_ctrl(c->metodo, bio_ctrl) || !BIO_meth_set_create(c->metodo, bio_create) ||
        !BIO_meth_set_destroy(c->metodo, bio_destroy) ||
        !SSL_CTX_set_min_proto_version(c->ctx, DTLS1_2_VERSION) || !SSL_CTX_set_max_proto_version(c->ctx, DTLS1_2_VERSION) ||
        !SSL_CTX_use_certificate(c->ctx, cert->x509) || !SSL_CTX_use_PrivateKey(c->ctx, cert->key) ||
        !SSL_CTX_check_private_key(c->ctx) ||
        !SSL_CTX_set_srtp_profiles(c->ctx, "SRTP_AEAD_AES_128_GCM:SRTP_AES128_CM_SHA1_80"))
    {
        ERR_clear_error();
        wrtc_dtls_context_destroy(c);
        return NULL;
    }
    SSL_CTX_set_custom_verify(c->ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, verify);
    SSL_CTX_set_current_time_cb(c->ctx, clock_rate);
    SSL_CTX_set_session_cache_mode(c->ctx, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_options(c->ctx, SSL_OP_NO_TICKET | SSL_OP_NO_QUERY_MTU);
    return c;
}

void wrtc_dtls_context_destroy(WrtcDtlsContext* c)
{
    if (!c) return;
    if (c->ctx) { SSL_CTX_free(c->ctx); wrtc_counter_remove(&g_b_ssl_ctx); }
    if (c->metodo) { BIO_meth_free(c->metodo); wrtc_counter_remove(&g_b_bio_meth); }
    wrtc_free(c);
    wrtc_counter_remove(&g_ctx_alive);
}

int wrtc_dtls_context_profiles(WrtcDtlsContext* c, const int* profiles, int n)
{
    char list[96] = "";
    if (!c || !profiles || n <= 0 || n > 2) return WRTC_ERROR_ARGUMENT;
    for (int i = 0; i < n; i++)
    {
        const char* name = profiles[i] == WRTC_DTLS_PROFILE_AEAD_GCM ? "SRTP_AEAD_AES_128_GCM" :
                           profiles[i] == WRTC_DTLS_PROFILE_AES_CM_80 ? "SRTP_AES128_CM_SHA1_80" : NULL;
        if (!name) return WRTC_ERROR_SUPPORT;
        if (i) strcat(list, ":");
        strcat(list, name);
    }
    if (!SSL_CTX_set_srtp_profiles(c->ctx, list)) { ERR_clear_error(); return WRTC_ERROR_CRYPTO; }
    return WRTC_OK;
}

/* ------------------------------------------------------------------ motor */

static void note_failure(WrtcDtlsEngine* m, const char* where)
{
    unsigned long e = ERR_get_error();
    char text[120];
    if (e) ERR_error_string_n(e, text, sizeof text);
    else strcpy(text, "no detail");
    snprintf(m->reason, sizeof m->reason, "%s: %s", where, text);
    ERR_clear_error();
    m->state = WRTC_DTLS_M_FAILED;
}

static void update_deadline(WrtcDtlsEngine* m, uint64_t now)
{
    struct timeval tv;
    if (m->state != WRTC_DTLS_M_FAILED && DTLSv1_get_timeout(m->ssl, &tv))
        m->deadline = now + (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
    else
        m->deadline = UINT64_MAX;
}

/* Avanca o handshake; devolve 1 se acabou de conectar. */
static int do_step(WrtcDtlsEngine* m)
{
    if (m->state != WRTC_DTLS_M_HANDSHAKE) return 0;
    int r = SSL_do_handshake(m->ssl);
    if (r == 1) { m->state = WRTC_DTLS_M_CONNECTED; return 1; }
    int e = SSL_get_error(m->ssl, r);
    if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) note_failure(m, "handshake");
    return 0;
}

WrtcDtlsEngine* wrtc_dtls_engine_create(WrtcDtlsContext* c, const WrtcDtlsEngineConfig* cfg)
{
    if (!c || !cfg || !cfg->verify) return NULL;
    WrtcDtlsEngine* m = (WrtcDtlsEngine*)wrtc_alloc_zero(sizeof(*m));
    if (!m) return NULL;
    wrtc_counter_add(&g_engine_alive);
    m->c = c;
    m->cfg = *cfg;
    if (!m->cfg.mtu) m->cfg.mtu = 1200;
    if (!m->cfg.timeout_initial_ms) m->cfg.timeout_initial_ms = 400;
    m->deadline = UINT64_MAX;
    m->ssl = SSL_new(c->ctx);
    if (m->ssl) wrtc_counter_add(&g_b_ssl);
    m->bio = m->ssl ? BIO_new(c->metodo) : NULL;
    if (m->bio) wrtc_counter_add(&g_b_bio);
    if (!m->ssl || !m->bio || !SSL_set_ex_data(m->ssl, g_index_ex, m) || !SSL_set_mtu(m->ssl, m->cfg.mtu))
    {
        ERR_clear_error();
        wrtc_dtls_engine_destroy(m);
        return NULL;
    }
    BIO_set_data(m->bio, m);
    SSL_set_bio(m->ssl, m->bio, m->bio);           /* o SSL passa a ser dono do BIO (uma referencia so) */
    m->bio_do_ssl = 1;
    DTLSv1_set_initial_timeout_duration(m->ssl, m->cfg.timeout_initial_ms);
    if (m->cfg.client) SSL_set_connect_state(m->ssl);
    else SSL_set_accept_state(m->ssl);
    return m;
}

void wrtc_dtls_engine_destroy(WrtcDtlsEngine* m)
{
    if (!m) return;
    if (m->ssl)
    {
        SSL_free(m->ssl);                           /* leva o BIO junto, se ja era dele */
        wrtc_counter_remove(&g_b_ssl);
    }
    if (m->bio)
    {
        if (!m->bio_do_ssl) BIO_free(m->bio);
        wrtc_counter_remove(&g_b_bio);
    }
    while (m->output_ini)
    {
        Datagrama* g = m->output_ini;
        m->output_ini = g->next;
        wrtc_free(g);
    }
    wrtc_free(m);
    wrtc_counter_remove(&g_engine_alive);
}

int wrtc_dtls_engine_init(WrtcDtlsEngine* m, uint64_t now)
{
    if (!m) return WRTC_ERROR_ARGUMENT;
    if (m->state != WRTC_DTLS_M_NEW) return WRTC_ERROR_STATE;
    g_clock_us = now ? now : 1;
    m->state = WRTC_DTLS_M_HANDSHAKE;
    if (m->cfg.client) do_step(m);                   /* ClientHello */
    update_deadline(m, now);
    g_clock_us = 0;
    return m->state == WRTC_DTLS_M_FAILED ? WRTC_ERROR_CRYPTO : WRTC_OK;
}

static int le_internal(WrtcDtlsEngine* m, uint8_t* output, size_t cap)
{
    if (m->state != WRTC_DTLS_M_CONNECTED) return 0;
    if (!output || !cap) return WRTC_ERROR_ARGUMENT;
    int k = SSL_read(m->ssl, output, cap > 0x7FFFFFFF ? 0x7FFFFFFF : (int)cap);
    if (k > 0) return k;
    int e = SSL_get_error(m->ssl, k);
    if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) { ERR_clear_error(); return 0; }
    if (e == SSL_ERROR_ZERO_RETURN) { m->state = WRTC_DTLS_M_CLOSED; strcpy(m->reason, "close_notify received"); return 0; }
    note_failure(m, "read");
    return WRTC_ERROR_CRYPTO;
}

int wrtc_dtls_engine_receive(WrtcDtlsEngine* m, const uint8_t* data, size_t n, uint64_t now, uint8_t* output, size_t cap)
{
    if (!m || !data) return WRTC_ERROR_ARGUMENT;
    if (m->state != WRTC_DTLS_M_HANDSHAKE && m->state != WRTC_DTLS_M_CONNECTED) return WRTC_ERROR_STATE;
    if (n == 0) return 0;                               /* datagrama vazio: o BIO devolvendo 0 pareceria fim de conexao */
    g_clock_us = now ? now : 1;
    m->input = data;
    m->n_input = n;
    int r = 0;
    do_step(m);
    if (m->state == WRTC_DTLS_M_CONNECTED) r = le_internal(m, output, cap);
    m->input = NULL;
    update_deadline(m, now);
    g_clock_us = 0;
    if (m->state == WRTC_DTLS_M_FAILED) return WRTC_ERROR_CRYPTO;
    return r;
}

int wrtc_dtls_engine_read(WrtcDtlsEngine* m, uint8_t* output, size_t cap, uint64_t now)
{
    if (!m) return WRTC_ERROR_ARGUMENT;
    g_clock_us = now ? now : 1;
    int r = le_internal(m, output, cap);
    update_deadline(m, now);
    g_clock_us = 0;
    return r;
}

int wrtc_dtls_engine_tick(WrtcDtlsEngine* m, uint64_t now)
{
    if (!m) return WRTC_ERROR_ARGUMENT;
    if (m->state != WRTC_DTLS_M_HANDSHAKE && m->state != WRTC_DTLS_M_CONNECTED) return WRTC_OK;
    if (now < m->deadline) return WRTC_OK;
    g_clock_us = now ? now : 1;
    int r = DTLSv1_handle_timeout(m->ssl);
    if (r > 0) m->retransmissions++;
    else if (r < 0) note_failure(m, "retransmissao");
    update_deadline(m, now);
    g_clock_us = 0;
    return m->state == WRTC_DTLS_M_FAILED ? WRTC_ERROR_CRYPTO : WRTC_OK;
}

uint64_t wrtc_dtls_engine_deadline(const WrtcDtlsEngine* m) { return m ? m->deadline : UINT64_MAX; }

int wrtc_dtls_engine_next_send(WrtcDtlsEngine* m, uint8_t* buf, size_t cap)
{
    if (!m || !buf) return WRTC_ERROR_ARGUMENT;
    Datagrama* g = m->output_ini;
    if (!g) return 0;
    if (g->n > cap) return WRTC_ERROR_SHORT;
    m->output_ini = g->next;
    if (!m->output_ini) m->output_tail = NULL;
    int n = (int)g->n;
    memcpy(buf, g->d, g->n);
    wrtc_free(g);
    return n;
}

int wrtc_dtls_engine_send(WrtcDtlsEngine* m, const void* data, size_t n, uint64_t now)
{
    if (!m || (!data && n)) return WRTC_ERROR_ARGUMENT;
    if (m->state != WRTC_DTLS_M_CONNECTED) return WRTC_ERROR_STATE;
    if (n == 0 || n > 16384) return WRTC_ERROR_ARGUMENT;
    g_clock_us = now ? now : 1;
    int r = SSL_write(m->ssl, data, (int)n);
    if (r <= 0) note_failure(m, "write");
    update_deadline(m, now);
    g_clock_us = 0;
    return r > 0 ? WRTC_OK : WRTC_ERROR_CRYPTO;
}

int wrtc_dtls_engine_close(WrtcDtlsEngine* m, uint64_t now)
{
    if (!m) return WRTC_ERROR_ARGUMENT;
    if (m->state == WRTC_DTLS_M_CLOSED || m->state == WRTC_DTLS_M_FAILED) return WRTC_OK;
    g_clock_us = now ? now : 1;
    if (m->state == WRTC_DTLS_M_CONNECTED) SSL_shutdown(m->ssl);   /* close_notify */
    ERR_clear_error();
    m->state = WRTC_DTLS_M_CLOSED;
    strcpy(m->reason, "closed by this side");
    m->deadline = UINT64_MAX;
    g_clock_us = 0;
    return WRTC_OK;
}

WrtcDtlsEngineState wrtc_dtls_engine_state(const WrtcDtlsEngine* m) { return m ? m->state : WRTC_DTLS_M_FAILED; }
const char* wrtc_dtls_engine_reason(const WrtcDtlsEngine* m) { return m ? m->reason : ""; }
const char* wrtc_dtls_engine_version(const WrtcDtlsEngine* m) { return m && m->ssl ? SSL_get_version(m->ssl) : ""; }
int wrtc_dtls_engine_retransmissions(const WrtcDtlsEngine* m) { return m ? m->retransmissions : 0; }

int wrtc_dtls_engine_srtp_profile(const WrtcDtlsEngine* m)
{
    if (!m || m->state != WRTC_DTLS_M_CONNECTED) return 0;
    const SRTP_PROTECTION_PROFILE* p = SSL_get_selected_srtp_profile(m->ssl);
    return p ? (int)p->id : 0;
}

int wrtc_dtls_engine_export_srtp(const WrtcDtlsEngine* m, uint8_t* output, size_t n)
{
    static const char label[] = "EXTRACTOR-dtls_srtp";
    if (!m || !output || !n) return WRTC_ERROR_ARGUMENT;
    if (m->state != WRTC_DTLS_M_CONNECTED) return WRTC_ERROR_STATE;
    if (!SSL_export_keying_material(m->ssl, output, n, label, sizeof label - 1, NULL, 0, 0)) { ERR_clear_error(); return WRTC_ERROR_CRYPTO; }
    return WRTC_OK;
}
