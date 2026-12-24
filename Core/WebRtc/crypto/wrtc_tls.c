//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 1 (cripto): TLS 1.3 sem I/O proprio (ver wrtc_tls.h).

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOCRYPT
#define NOCRYPT
#endif
#endif

#include "crypto/wrtc_tls.h"
#include "crypto/wrtc_crypto_internal.h"
#include "atomics.h"
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/pool.h>
#include <openssl/ssl.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>

static WrtcCounter g_alive      = WRTC_COUNTER("WrtcTls");
static WrtcCounter g_b_ssl_ctx  = WRTC_COUNTER("BoringSSL SSL_CTX (TLS)");
static WrtcCounter g_b_ssl      = WRTC_COUNTER("BoringSSL SSL (TLS)");

/* indice dos dados do WrtcTls no SSL: um so para o processo, criado no primeiro uso (indice_ex) */
static xatomic_int g_index_ex = -1;

/* O servidor (sessao provisoria) e o cliente podem criar o TLS ao mesmo tempo, em threads do pool:
 * quem cria um indice so o publica se ainda nao ha nenhum; se outra thread publicou antes, usa o
 * dela (o criado fica sem uso). Sem isso, cada TLS podia ficar com um indice, e a conferencia da
 * impressao nao acharia os dados (achado do TSan em 05/11). */
static int index_ex(void)
{
    int i = atomic_get_inline(&g_index_ex);
    if (i >= 0) return i;
    int fresh = SSL_get_ex_new_index(0, NULL, NULL, NULL, NULL);
    if (fresh < 0) return -1;
    int expected = -1;
    return atomic_cas_inline(&g_index_ex, &expected, fresh) ? fresh : expected;
}

struct WrtcTls
{
    SSL_CTX*      ctx;
    SSL*          ssl;
    BIO*          entra;                  /* o que chegou pelo TCP (o SSL le daqui) */
    BIO*          leave;                    /* o que vai pelo TCP (o SSL escreve aqui) */
    int           client;
    WrtcTlsState state;
    char          expected_fp[WRTC_FINGERPRINT_TEXT];
    char          reason[160];
};

static void note_failure(WrtcTls* t, const char* where)
{
    unsigned long e = ERR_get_error();
    char text[120];
    if (e) ERR_error_string_n(e, text, sizeof text);
    else strcpy(text, "no detail");
    snprintf(t->reason, sizeof t->reason, "%s: %s", where, text);
    ERR_clear_error();
    t->state = WRTC_TLS_FAILED;
}

/* "ab:cd:..." -> "AB:CD:..." (95 caracteres); 0 se nao for uma impressao SHA-256. */
static int normalize(const char* s, char* output)
{
    size_t n = s ? strlen(s) : 0;
    if (n != 95) return 0;
    for (size_t i = 0; i < n; i++)
    {
        char c = s[i];
        if (i % 3 == 2) { if (c != ':') return 0; output[i] = ':'; continue; }
        if (!isxdigit((unsigned char)c)) return 0;
        output[i] = (char)toupper((unsigned char)c);
    }
    output[n] = 0;
    return 1;
}

static enum ssl_verify_result_t verify(SSL* ssl, uint8_t* alert)
{
    WrtcTls* t = (WrtcTls*)SSL_get_ex_data(ssl, atomic_get_inline(&g_index_ex));
    const STACK_OF(CRYPTO_BUFFER)* cs = SSL_get0_peer_certificates(ssl);
    char seen_fp[WRTC_FINGERPRINT_TEXT];
    if (!t || !cs || sk_CRYPTO_BUFFER_num(cs) < 1) { *alert = SSL_AD_BAD_CERTIFICATE; return ssl_verify_invalid; }
    const CRYPTO_BUFFER* leaf = sk_CRYPTO_BUFFER_value(cs, 0);
    if (wrtc_fingerprint_sha256(CRYPTO_BUFFER_data(leaf), CRYPTO_BUFFER_len(leaf), seen_fp) != WRTC_OK ||
        strcmp(seen_fp, t->expected_fp) != 0)
    {
        snprintf(t->reason, sizeof t->reason, "server fingerprint does not match");
        *alert = SSL_AD_BAD_CERTIFICATE;
        return ssl_verify_invalid;
    }
    return ssl_verify_ok;
}

static WrtcTls* create(int client, const WrtcCertificate* cert, const char* fingerprint)
{
    int idx = index_ex();
    if (idx < 0) return NULL;
    WrtcTls* t = (WrtcTls*)wrtc_alloc_zero(sizeof *t);
    if (!t) return NULL;
    wrtc_counter_add(&g_alive);
    t->client = client;
    if (client && !normalize(fingerprint, t->expected_fp)) { wrtc_tls_destroy(t); return NULL; }
    t->ctx = SSL_CTX_new(TLS_method());
    if (t->ctx) wrtc_counter_add(&g_b_ssl_ctx);
    if (!t->ctx || !SSL_CTX_set_min_proto_version(t->ctx, TLS1_3_VERSION) || !SSL_CTX_set_max_proto_version(t->ctx, TLS1_3_VERSION))
    {
        ERR_clear_error();
        wrtc_tls_destroy(t);
        return NULL;
    }
    if (!client && (!cert || !SSL_CTX_use_certificate(t->ctx, cert->x509) || !SSL_CTX_use_PrivateKey(t->ctx, cert->key) ||
                     !SSL_CTX_check_private_key(t->ctx)))
    {
        ERR_clear_error();
        wrtc_tls_destroy(t);
        return NULL;
    }
    if (client) SSL_CTX_set_custom_verify(t->ctx, SSL_VERIFY_PEER, verify);
    SSL_CTX_set_session_cache_mode(t->ctx, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_options(t->ctx, SSL_OP_NO_TICKET);
    t->ssl = SSL_new(t->ctx);
    if (t->ssl) wrtc_counter_add(&g_b_ssl);
    t->entra = BIO_new(BIO_s_mem());
    t->leave = BIO_new(BIO_s_mem());
    if (!t->ssl || !t->entra || !t->leave || !SSL_set_ex_data(t->ssl, idx, t))
    {
        if (t->entra) { BIO_free(t->entra); t->entra = NULL; }   /* ainda nao sao do SSL */
        if (t->leave) { BIO_free(t->leave); t->leave = NULL; }
        ERR_clear_error();
        wrtc_tls_destroy(t);
        return NULL;
    }
    BIO_set_mem_eof_return(t->entra, -1);                     /* vazio = "tente de novo", nao fim */
    SSL_set_bio(t->ssl, t->entra, t->leave);                    /* o SSL passa a ser dono dos dois */
    if (client) SSL_set_connect_state(t->ssl);
    else SSL_set_accept_state(t->ssl);
    t->state = WRTC_TLS_HANDSHAKE;
    if (client)
    {
        int r = SSL_do_handshake(t->ssl);                     /* o ClientHello vai para 'sai' */
        if (r != 1 && SSL_get_error(t->ssl, r) != SSL_ERROR_WANT_READ) note_failure(t, "ClientHello");
    }
    return t;
}

WrtcTls* wrtc_tls_server(const WrtcCertificate* cert) { return create(0, cert, NULL); }
WrtcTls* wrtc_tls_client(const char* fingerprint) { return create(1, NULL, fingerprint); }

void wrtc_tls_destroy(WrtcTls* t)
{
    if (!t) return;
    if (t->ssl) { SSL_free(t->ssl); wrtc_counter_remove(&g_b_ssl); }   /* libera os BIOs junto */
    if (t->ctx) { SSL_CTX_free(t->ctx); wrtc_counter_remove(&g_b_ssl_ctx); }
    wrtc_free(t);
    wrtc_counter_remove(&g_alive);
}

int wrtc_tls_feed(WrtcTls* t, const uint8_t* data, size_t n)
{
    if (!t || (!data && n)) return WRTC_ERROR_ARGUMENT;
    if (t->state == WRTC_TLS_FAILED) return WRTC_ERROR_CRYPTO;
    if (n && BIO_write(t->entra, data, (int)n) != (int)n) { note_failure(t, "BIO"); return WRTC_ERROR_CRYPTO; }
    if (t->state == WRTC_TLS_HANDSHAKE)
    {
        int r = SSL_do_handshake(t->ssl);
        if (r == 1) t->state = WRTC_TLS_READY;
        else if (SSL_get_error(t->ssl, r) != SSL_ERROR_WANT_READ)
        {
            char store[160];
            snprintf(store, sizeof store, "%s", t->reason);
            note_failure(t, "handshake");
            if (store[0]) snprintf(t->reason, sizeof t->reason, "%s", store);   /* o motivo da verificacao vale mais */
            return WRTC_ERROR_CRYPTO;
        }
    }
    return WRTC_OK;
}

int wrtc_tls_read(WrtcTls* t, uint8_t* buf, size_t cap)
{
    if (!t || !buf || !cap) return WRTC_ERROR_ARGUMENT;
    if (t->state == WRTC_TLS_CLOSED) return WRTC_ERROR_CLOSED;
    if (t->state != WRTC_TLS_READY) return t->state == WRTC_TLS_FAILED ? WRTC_ERROR_CRYPTO : 0;
    int r = SSL_read(t->ssl, buf, cap > 0x7FFFFFFF ? 0x7FFFFFFF : (int)cap);
    if (r > 0) return r;
    int e = SSL_get_error(t->ssl, r);
    if (e == SSL_ERROR_WANT_READ) return 0;
    if (e == SSL_ERROR_ZERO_RETURN) { t->state = WRTC_TLS_CLOSED; return WRTC_ERROR_CLOSED; }
    note_failure(t, "read");
    return WRTC_ERROR_CRYPTO;
}

int wrtc_tls_write(WrtcTls* t, const void* data, size_t n)
{
    if (!t || (!data && n)) return WRTC_ERROR_ARGUMENT;
    if (t->state != WRTC_TLS_READY) return WRTC_ERROR_STATE;
    if (!n) return WRTC_OK;
    int r = SSL_write(t->ssl, data, n > 0x7FFFFFFF ? 0x7FFFFFFF : (int)n);  /* BIO de memoria: aceita tudo */
    if (r != (int)n) { note_failure(t, "write"); return WRTC_ERROR_CRYPTO; }
    return WRTC_OK;
}

int wrtc_tls_drain(WrtcTls* t, uint8_t* buf, size_t cap)
{
    if (!t || !buf || !cap) return WRTC_ERROR_ARGUMENT;
    int r = BIO_read(t->leave, buf, cap > 0x7FFFFFFF ? 0x7FFFFFFF : (int)cap);
    return r > 0 ? r : 0;
}

int wrtc_tls_close(WrtcTls* t)
{
    if (!t) return WRTC_ERROR_ARGUMENT;
    if (t->state == WRTC_TLS_READY) SSL_shutdown(t->ssl);
    ERR_clear_error();
    return WRTC_OK;
}

WrtcTlsState wrtc_tls_state(const WrtcTls* t) { return t ? t->state : WRTC_TLS_FAILED; }
const char* wrtc_tls_reason(const WrtcTls* t) { return t ? t->reason : ""; }
const char* wrtc_tls_version(const WrtcTls* t) { return t && t->ssl ? SSL_get_version(t->ssl) : ""; }
