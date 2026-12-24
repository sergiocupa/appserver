//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 1 (cripto): ligacao com a BoringSSL (ver wrtc_crypto.h).

#include "crypto/wrtc_crypto_internal.h"
#include <openssl/aead.h>
#include <openssl/aes.h>
#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/digest.h>
#include <openssl/ec.h>
#include <openssl/ec_key.h>
#include <openssl/err.h>
#include <openssl/hmac.h>
#include <openssl/md5.h>
#include <openssl/mem.h>
#include <openssl/obj.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <string.h>

#if !defined(OPENSSL_IS_BORINGSSL)
#error "crypto/ expects BoringSSL from Core/WebRtc/third_party/boringssl"
#endif

#if defined(_MSC_VER)
/* A BoringSSL usa sockets (BIO), o gerador do sistema e o registro: quem liga o WebRtc.lib
 * recebe estas bibliotecas do Windows automaticamente. */
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "bcrypt.lib")
#endif

const char* wrtc_crypto_library(void)
{
    /* O commit fixo esta em third_party/boringssl/VERSION.txt; a biblioteca nao o expoe. */
    return "BoringSSL d3bf4795ad5b";
}

/* ------------------------------------------------------------------ aleatorio e resumos */

int wrtc_random(void* buf, size_t n)
{
    if (!buf && n) return WRTC_ERROR_ARGUMENT;
    return RAND_bytes((uint8_t*)buf, n) == 1 ? WRTC_OK : WRTC_ERROR_CRYPTO;
}

uint32_t wrtc_random_u32(void)
{
    uint32_t v = 0;
    RAND_bytes((uint8_t*)&v, sizeof v);
    return v;
}

void wrtc_md5(const void* data, size_t n, uint8_t output[WRTC_MD5_SIZE])
{
    MD5((const uint8_t*)data, n, output);
}

void wrtc_sha1(const void* data, size_t n, uint8_t output[WRTC_SHA1_SIZE])
{
    SHA1((const uint8_t*)data, n, output);
}

void wrtc_sha256(const void* data, size_t n, uint8_t output[WRTC_SHA256_SIZE])
{
    SHA256((const uint8_t*)data, n, output);
}

int wrtc_equal_constant_time(const void* a, const void* b, size_t n)
{
    return CRYPTO_memcmp(a, b, n) == 0;
}

/* ------------------------------------------------------------------ contadores */

/* Nossos objetos (no pool) e cada objeto da BoringSSL que criamos (no malloc dela, fora do
 * pool: so estes contadores enxergam um esquecido). O HMAC_CTX de pilha de
 * wrtc_hmac_sha1_parts nao conta: roda por mensagem e se fecha na mesma funcao. */
static WrtcCounter g_hmac      = WRTC_COUNTER("WrtcHmac");
static WrtcCounter g_aes_ctr   = WRTC_COUNTER("WrtcAesCtr");
static WrtcCounter g_aead      = WRTC_COUNTER("WrtcAead");
static WrtcCounter g_cert      = WRTC_COUNTER("WrtcCertificate");
static WrtcCounter g_b_hmac    = WRTC_COUNTER("BoringSSL HMAC_CTX");
static WrtcCounter g_b_aead    = WRTC_COUNTER("BoringSSL EVP_AEAD_CTX");
static WrtcCounter g_b_x509    = WRTC_COUNTER("BoringSSL X509");
static WrtcCounter g_b_pkey    = WRTC_COUNTER("BoringSSL EVP_PKEY");
static WrtcCounter g_b_pkeyctx = WRTC_COUNTER("BoringSSL EVP_PKEY_CTX");
static WrtcCounter g_b_bn      = WRTC_COUNTER("BoringSSL BIGNUM");
static WrtcCounter g_b_der     = WRTC_COUNTER("BoringSSL buffer DER");

/* ------------------------------------------------------------------ HMAC-SHA1 */

int wrtc_hmac_sha1(const void* key, size_t n_key, const void* data, size_t n, uint8_t output[WRTC_SHA1_SIZE])
{
    unsigned int len = 0;
    if (!HMAC(EVP_sha1(), key, n_key, (const uint8_t*)data, n, output, &len) || len != WRTC_SHA1_SIZE)
        return WRTC_ERROR_CRYPTO;
    return WRTC_OK;
}

int wrtc_hmac_sha1_parts(const void* key, size_t n_key, const void* p1, size_t n1,
                          const void* p2, size_t n2, uint8_t output[WRTC_SHA1_SIZE])
{
    HMAC_CTX ctx;
    unsigned int len = 0;
    int ok;
    HMAC_CTX_init(&ctx);
    ok = HMAC_Init_ex(&ctx, key, n_key, EVP_sha1(), NULL) &&
         HMAC_Update(&ctx, (const uint8_t*)p1, n1) &&
         (n2 == 0 || HMAC_Update(&ctx, (const uint8_t*)p2, n2)) &&
         HMAC_Final(&ctx, output, &len) && len == WRTC_SHA1_SIZE;
    HMAC_CTX_cleanup(&ctx);
    return ok ? WRTC_OK : WRTC_ERROR_CRYPTO;
}

struct WrtcHmac { HMAC_CTX* ctx; };

WrtcHmac* wrtc_hmac_sha1_create(const void* key, size_t n_key)
{
    WrtcHmac* h = (WrtcHmac*)wrtc_alloc_zero(sizeof(*h));
    if (!h) return NULL;
    wrtc_counter_add(&g_hmac);                       /* antes: a falha abaixo passa por destroi */
    h->ctx = HMAC_CTX_new();
    if (h->ctx) wrtc_counter_add(&g_b_hmac);
    if (!h->ctx || !HMAC_Init_ex(h->ctx, key, n_key, EVP_sha1(), NULL))
    {
        wrtc_hmac_destroy(h);
        return NULL;
    }
    return h;
}

int wrtc_hmac_begin(WrtcHmac* h)
{
    return (h && HMAC_Init_ex(h->ctx, NULL, 0, NULL, NULL)) ? WRTC_OK : WRTC_ERROR_CRYPTO;
}

int wrtc_hmac_update(WrtcHmac* h, const void* data, size_t n)
{
    return (h && HMAC_Update(h->ctx, (const uint8_t*)data, n)) ? WRTC_OK : WRTC_ERROR_CRYPTO;
}

int wrtc_hmac_close(WrtcHmac* h, uint8_t output[WRTC_SHA1_SIZE])
{
    unsigned int len = 0;
    return (h && HMAC_Final(h->ctx, output, &len) && len == WRTC_SHA1_SIZE) ? WRTC_OK : WRTC_ERROR_CRYPTO;
}

void wrtc_hmac_destroy(WrtcHmac* h)
{
    if (!h) return;
    if (h->ctx) { HMAC_CTX_free(h->ctx); wrtc_counter_remove(&g_b_hmac); }
    wrtc_free(h);
    wrtc_counter_remove(&g_hmac);
}

/* ------------------------------------------------------------------ AES-CTR */

struct WrtcAesCtr { AES_KEY key; };

WrtcAesCtr* wrtc_aes_ctr_create(const uint8_t* key, size_t n_key)
{
    if (!key || (n_key != 16 && n_key != 24 && n_key != 32)) return NULL;
    WrtcAesCtr* c = (WrtcAesCtr*)wrtc_alloc_zero(sizeof(*c));
    if (!c) return NULL;
    if (AES_set_encrypt_key(key, (unsigned)(n_key * 8), &c->key) != 0)
    {
        wrtc_free(c);
        return NULL;
    }
    wrtc_counter_add(&g_aes_ctr);
    return c;
}

int wrtc_aes_ctr(WrtcAesCtr* c, const uint8_t iv[16], const void* input, void* output, size_t n)
{
    uint8_t counter[16], flow[16];
    unsigned int used = 0;
    if (!c || !iv || (n && (!input || !output))) return WRTC_ERROR_ARGUMENT;
    memcpy(counter, iv, 16);
    AES_ctr128_encrypt((const uint8_t*)input, (uint8_t*)output, n, &c->key, counter, flow, &used);
    return WRTC_OK;
}

void wrtc_aes_ctr_destroy(WrtcAesCtr* c)
{
    if (!c) return;
    OPENSSL_cleanse(c, sizeof(*c));
    wrtc_free(c);
    wrtc_counter_remove(&g_aes_ctr);
}

/* ------------------------------------------------------------------ AES-GCM */

struct WrtcAead { EVP_AEAD_CTX ctx; };

WrtcAead* wrtc_aead_gcm_create(const uint8_t* key, size_t n_key)
{
    const EVP_AEAD* alg = n_key == 16 ? EVP_aead_aes_128_gcm() : n_key == 32 ? EVP_aead_aes_256_gcm() : NULL;
    if (!key || !alg) return NULL;
    WrtcAead* a = (WrtcAead*)wrtc_alloc_zero(sizeof(*a));
    if (!a) return NULL;
    if (!EVP_AEAD_CTX_init(&a->ctx, alg, key, n_key, WRTC_GCM_TAG, NULL))
    {
        wrtc_free(a);
        return NULL;
    }
    wrtc_counter_add(&g_aead);
    wrtc_counter_add(&g_b_aead);
    return a;
}

int wrtc_aead_cipher(WrtcAead* a, const uint8_t nonce[WRTC_GCM_NONCE], const void* aad, size_t n_aad,
                    const void* clear, size_t n, uint8_t* output, size_t cap_output)
{
    size_t len = 0;
    if (!a || !nonce || !output || (n && !clear)) return WRTC_ERROR_ARGUMENT;
    if (cap_output < n + WRTC_GCM_TAG) return WRTC_ERROR_SHORT;
    if (!EVP_AEAD_CTX_seal(&a->ctx, output, &len, cap_output, nonce, WRTC_GCM_NONCE,
                           (const uint8_t*)clear, n, (const uint8_t*)aad, n_aad))
        return WRTC_ERROR_CRYPTO;
    return (int)len;
}

int wrtc_aead_decipher(WrtcAead* a, const uint8_t nonce[WRTC_GCM_NONCE], const void* aad, size_t n_aad,
                      const void* ciphered, size_t n_with_tag, uint8_t* output, size_t cap_output)
{
    size_t len = 0;
    if (!a || !nonce || !output || !ciphered) return WRTC_ERROR_ARGUMENT;
    if (n_with_tag < WRTC_GCM_TAG) return WRTC_ERROR_SHORT;
    if (cap_output < n_with_tag - WRTC_GCM_TAG) return WRTC_ERROR_SHORT;
    if (!EVP_AEAD_CTX_open(&a->ctx, output, &len, cap_output, nonce, WRTC_GCM_NONCE,
                           (const uint8_t*)ciphered, n_with_tag, (const uint8_t*)aad, n_aad))
    {
        ERR_clear_error();          /* falha de autenticacao e esperada (pacote adulterado): nao deixa lixo na fila de erros */
        return WRTC_ERROR_CRYPTO;
    }
    return (int)len;
}

void wrtc_aead_destroy(WrtcAead* a)
{
    if (!a) return;
    EVP_AEAD_CTX_cleanup(&a->ctx);
    wrtc_counter_remove(&g_b_aead);
    wrtc_free(a);
    wrtc_counter_remove(&g_aead);
}

/* ------------------------------------------------------------------ certificado */

int wrtc_fingerprint_sha256(const uint8_t* der, size_t n, char output[WRTC_FINGERPRINT_TEXT])
{
    static const char hex[] = "0123456789ABCDEF";
    uint8_t h[WRTC_SHA256_SIZE];
    if (!der || !n || !output) return WRTC_ERROR_ARGUMENT;
    SHA256(der, n, h);
    for (int i = 0; i < WRTC_SHA256_SIZE; i++)
    {
        output[i * 3]     = hex[h[i] >> 4];
        output[i * 3 + 1] = hex[h[i] & 0xF];
        output[i * 3 + 2] = (i == WRTC_SHA256_SIZE - 1) ? '\0' : ':';
    }
    return WRTC_OK;
}

static EVP_PKEY* generate_key_p256(void)
{
    EVP_PKEY* k = NULL;
    EVP_PKEY_CTX* pc = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
    if (pc) wrtc_counter_add(&g_b_pkeyctx);
    if (pc && EVP_PKEY_keygen_init(pc) > 0 && EVP_PKEY_CTX_set_ec_paramgen_curve_nid(pc, NID_X9_62_prime256v1) > 0)
        EVP_PKEY_keygen(pc, &k);
    if (pc) { EVP_PKEY_CTX_free(pc); wrtc_counter_remove(&g_b_pkeyctx); }
    if (k) wrtc_counter_add(&g_b_pkey);
    return k;
}

WrtcCertificate* wrtc_certificate_generate(void)
{
    uint8_t serie[8];
    uint8_t* der = NULL;
    WrtcCertificate* c = (WrtcCertificate*)wrtc_alloc_zero(sizeof(*c));
    if (!c) return NULL;
    wrtc_counter_add(&g_cert);                       /* antes: as falhas abaixo passam por destroi */

    c->key = generate_key_p256();
    c->x509 = X509_new();
    if (c->x509) wrtc_counter_add(&g_b_x509);
    if (!c->key || !c->x509) goto failure;

    /* numero de serie aleatorio e positivo, nome "WebRTC" como o do Chrome, validade de 1 ano
     * (no WebRTC a confianca vem da impressao digital do SDP, nao das datas nem de CA) */
    RAND_bytes(serie, sizeof serie);
    serie[0] &= 0x7F;
    BIGNUM* bn = BN_bin2bn(serie, sizeof serie, NULL);
    if (bn) wrtc_counter_add(&g_b_bn);
    int ok = bn && BN_to_ASN1_INTEGER(bn, X509_get_serialNumber(c->x509)) != NULL;
    if (bn) { BN_free(bn); wrtc_counter_remove(&g_b_bn); }
    if (!ok) goto failure;
    if (!X509_set_version(c->x509, X509_VERSION_3)) goto failure;
    if (!X509_gmtime_adj(X509_getm_notBefore(c->x509), -86400L)) goto failure;
    if (!X509_gmtime_adj(X509_getm_notAfter(c->x509), 365L * 86400L)) goto failure;
    if (!X509_set_pubkey(c->x509, c->key)) goto failure;
    X509_NAME* name = X509_get_subject_name(c->x509);
    if (!X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const uint8_t*)"WebRTC", -1, -1, 0)) goto failure;
    if (!X509_set_issuer_name(c->x509, name)) goto failure;
    if (!X509_sign(c->x509, c->key, EVP_sha256())) goto failure;

    int n = i2d_X509(c->x509, &der);
    if (der) wrtc_counter_add(&g_b_der);
    if (n <= 0 || !der) { if (der) { OPENSSL_free(der); wrtc_counter_remove(&g_b_der); } goto failure; }
    c->der = (uint8_t*)wrtc_alloc((size_t)n);
    if (!c->der) { OPENSSL_free(der); wrtc_counter_remove(&g_b_der); goto failure; }
    memcpy(c->der, der, (size_t)n);
    c->n_der = (size_t)n;
    OPENSSL_free(der);
    wrtc_counter_remove(&g_b_der);
    wrtc_fingerprint_sha256(c->der, c->n_der, c->fingerprint);
    return c;

failure:
    ERR_clear_error();
    wrtc_certificate_destroy(c);
    return NULL;
}

void wrtc_certificate_destroy(WrtcCertificate* c)
{
    if (!c) return;
    if (c->x509) { X509_free(c->x509); wrtc_counter_remove(&g_b_x509); }
    if (c->key) { EVP_PKEY_free(c->key); wrtc_counter_remove(&g_b_pkey); }
    if (c->der) wrtc_free(c->der);
    wrtc_free(c);
    wrtc_counter_remove(&g_cert);
}

const char* wrtc_certificate_fingerprint(const WrtcCertificate* c)
{
    return c ? c->fingerprint : "";
}

const uint8_t* wrtc_certificate_der(const WrtcCertificate* c, size_t* n)
{
    if (n) *n = c ? c->n_der : 0;
    return c ? c->der : NULL;
}
