//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 1 (cripto): o UNICO ponto do projeto que conversa com a BoringSSL.
//  Nenhum tipo da BoringSSL aparece nos cabecalhos desta camada: quem esta acima ve so
//  ponteiros opacos e funcoes nossas. Trocar de biblioteca mexe so em crypto/*.c.
//
//  Contextos (HMAC, AES-CTR, AES-GCM) guardam a chave ja expandida: criados uma vez por
//  sessao SRTP e reaproveitados a cada pacote (no benchmark, criar por pacote custaria mais
//  que a propria cifra).

#ifndef WRTC_CRYPTO_H
#define WRTC_CRYPTO_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Nome e versao da biblioteca de criptografia em uso (ex.: "BoringSSL d3bf4795ad5b"). */
const char* wrtc_crypto_library(void);

/* Bytes aleatorios de qualidade criptografica. */
int  wrtc_random(void* buf, size_t n);
uint32_t wrtc_random_u32(void);

/* Resumos. MD5 so existe por causa da chave de longo prazo do STUN/TURN (RFC 8489 15.4):
 * MD5(usuario:realm:senha). Nao usar para mais nada. */
#define WRTC_MD5_SIZE    16
#define WRTC_SHA1_SIZE   20
#define WRTC_SHA256_SIZE 32
void wrtc_md5(const void* data, size_t n, uint8_t output[WRTC_MD5_SIZE]);
void wrtc_sha1(const void* data, size_t n, uint8_t output[WRTC_SHA1_SIZE]);
void wrtc_sha256(const void* data, size_t n, uint8_t output[WRTC_SHA256_SIZE]);

/* HMAC-SHA1 de uma vez (STUN MESSAGE-INTEGRITY). */
int  wrtc_hmac_sha1(const void* key, size_t n_key, const void* data, size_t n, uint8_t output[WRTC_SHA1_SIZE]);
/* O mesmo sobre duas partes seguidas (cabecalho STUN ajustado + resto), sem copiar nem alocar. */
int  wrtc_hmac_sha1_parts(const void* key, size_t n_key, const void* p1, size_t n1,
                           const void* p2, size_t n2, uint8_t output[WRTC_SHA1_SIZE]);

/* HMAC-SHA1 com contexto (SRTP AES-CM: mesma chave em todo pacote). */
typedef struct WrtcHmac WrtcHmac;
WrtcHmac* wrtc_hmac_sha1_create(const void* key, size_t n_key);
int  wrtc_hmac_begin(WrtcHmac* h);                       /* recomeca com a mesma chave */
int  wrtc_hmac_update(WrtcHmac* h, const void* data, size_t n);
int  wrtc_hmac_close(WrtcHmac* h, uint8_t output[WRTC_SHA1_SIZE]);
void wrtc_hmac_destroy(WrtcHmac* h);

/* AES em modo contador (SRTP AES-CM e derivacao de chaves). iv de 16 bytes, contador de 128
 * bits big-endian. Cifrar e decifrar sao a mesma operacao; entrada e saida podem coincidir. */
typedef struct WrtcAesCtr WrtcAesCtr;
WrtcAesCtr* wrtc_aes_ctr_create(const uint8_t* key, size_t n_key);   /* 16, 24 ou 32 bytes */
int  wrtc_aes_ctr(WrtcAesCtr* c, const uint8_t iv[16], const void* input, void* output, size_t n);
void wrtc_aes_ctr_destroy(WrtcAesCtr* c);

/* AES-GCM com tag de 16 bytes e nonce de 12 bytes (SRTP AEAD_AES_128_GCM, RFC 7714).
 * cifra: saida recebe n + 16 bytes (texto cifrado + tag); devolve o tamanho.
 * decifra: entrada tem n_com_tag bytes; devolve n_com_tag - 16 ou WRTC_ERROR_CRYPTO se a
 * autenticacao falhar. Entrada e saida podem coincidir. */
#define WRTC_GCM_TAG   16
#define WRTC_GCM_NONCE 12
typedef struct WrtcAead WrtcAead;
WrtcAead* wrtc_aead_gcm_create(const uint8_t* key, size_t n_key);    /* 16 ou 32 bytes */
int  wrtc_aead_cipher(WrtcAead* a, const uint8_t nonce[WRTC_GCM_NONCE], const void* aad, size_t n_aad,
                     const void* clear, size_t n, uint8_t* output, size_t cap_output);
int  wrtc_aead_decipher(WrtcAead* a, const uint8_t nonce[WRTC_GCM_NONCE], const void* aad, size_t n_aad,
                       const void* ciphered, size_t n_with_tag, uint8_t* output, size_t cap_output);
void wrtc_aead_destroy(WrtcAead* a);

/* Certificado autoassinado ECDSA P-256 (identidade DTLS). A impressao digital SHA-256 vai no
 * SDP no formato "AB:CD:...:EF" (32 pares, maiusculas); o navegador confere por ela. */
#define WRTC_FINGERPRINT_TEXT 96
typedef struct WrtcCertificate WrtcCertificate;
WrtcCertificate* wrtc_certificate_generate(void);
void        wrtc_certificate_destroy(WrtcCertificate* c);
const char* wrtc_certificate_fingerprint(const WrtcCertificate* c);        /* "sha-256" implicito */
const uint8_t* wrtc_certificate_der(const WrtcCertificate* c, size_t* n);

/* Impressao digital SHA-256 de um certificado em DER, no formato do SDP. */
int  wrtc_fingerprint_sha256(const uint8_t* der, size_t n, char output[WRTC_FINGERPRINT_TEXT]);

/* Comparacao em tempo constante (MAC, tag). 1 se iguais. */
int  wrtc_equal_constant_time(const void* a, const void* b, size_t n);

#ifdef __cplusplus
}
#endif

#endif
