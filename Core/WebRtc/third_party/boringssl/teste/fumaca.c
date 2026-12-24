//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Fumaca da BoringSSL embutida: prova minima de que a biblioteca de cada plataforma
//  (Windows x64, Linux x64, Linux ARM64) faz o que o WebRTC precisa dela.
//    1. HMAC-SHA1 com o vetor 1 do RFC 2202
//    2. chave ECDSA P-256 + certificado autoassinado, nas duas pontas
//    3. handshake DTLS 1.2 em memoria, com perfil SRTP negociado (GCM preferido)
//    4. chaves SRTP exportadas (RFC 5764) iguais nas duas pontas
//    5. SRTP AEAD_AES_128_GCM: cifrar e decifrar 1200 B; pacote adulterado recusado
//  Mede tambem, so como referencia, o tempo de cifrar 1200 B e de um handshake.
//  Saida 0 e "FUMACA OK" quando tudo confere.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <openssl/aead.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#if !defined(OPENSSL_IS_BORINGSSL)
#error "esta fumaca e da BoringSSL"
#endif

#if defined(_WIN32)
#define PLATAFORMA "Windows x64"
#elif defined(__aarch64__)
#define PLATAFORMA "Linux ARM64"
#elif defined(__x86_64__)
#define PLATAFORMA "Linux x64"
#else
#define PLATAFORMA "desconhecida"
#endif

static int falhas = 0;
#define CONFERE(cond, msg) do { if (cond) printf("  ok    %s\n", msg); else { printf("  FALHA %s\n", msg); falhas++; ERR_print_errors_fp(stdout); } } while (0)

static double agora(void)
{
    struct timespec t;
    timespec_get(&t, TIME_UTC);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

/* ------------------------------------------------------------------ certificado */
static EVP_PKEY* gera_chave(void)
{
    EVP_PKEY* k = NULL;
    EVP_PKEY_CTX* pc = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
    if (pc && EVP_PKEY_keygen_init(pc) > 0 && EVP_PKEY_CTX_set_ec_paramgen_curve_nid(pc, NID_X9_62_prime256v1) > 0)
        EVP_PKEY_keygen(pc, &k);
    EVP_PKEY_CTX_free(pc);
    return k;
}

static X509* gera_cert(EVP_PKEY* k)
{
    X509* x = X509_new();
    X509_set_version(x, X509_VERSION_3);
    ASN1_INTEGER_set(X509_get_serialNumber(x), 1);
    X509_gmtime_adj(X509_getm_notBefore(x), -3600);
    X509_gmtime_adj(X509_getm_notAfter(x), 30L * 86400);
    X509_set_pubkey(x, k);
    X509_NAME* nm = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(nm, "CN", MBSTRING_ASC, (const unsigned char*)"webrtc", -1, -1, 0);
    X509_set_issuer_name(x, nm);
    if (!X509_sign(x, k, EVP_sha256())) { X509_free(x); return NULL; }
    return x;
}

/* ------------------------------------------------------------------ DTLS em memoria */
static int aceita(int ok, X509_STORE_CTX* x) { (void)ok; (void)x; return 1; }   /* no WebRTC vale a impressao digital do SDP */

static SSL_CTX* contexto(EVP_PKEY* k, X509* x)
{
    SSL_CTX* c = SSL_CTX_new(DTLS_method());
    if (!c) return NULL;
    SSL_CTX_set_min_proto_version(c, DTLS1_2_VERSION);
    SSL_CTX_set_max_proto_version(c, DTLS1_2_VERSION);
    SSL_CTX_use_certificate(c, x);
    SSL_CTX_use_PrivateKey(c, k);
    SSL_CTX_set_verify(c, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, aceita);
    SSL_CTX_set_cipher_list(c, "ECDHE-ECDSA-AES128-GCM-SHA256");
    SSL_CTX_set1_curves_list(c, "P-256");
    SSL_CTX_set_tlsext_use_srtp(c, "SRTP_AEAD_AES_128_GCM:SRTP_AES128_CM_SHA1_80");
    return c;
}

typedef struct { SSL* s; BIO* rb; BIO* wb; } Ponta;

static void ponta(Ponta* p, SSL_CTX* c, int servidor)
{
    p->s = SSL_new(c);
    p->rb = BIO_new(BIO_s_mem()); p->wb = BIO_new(BIO_s_mem());
    BIO_set_mem_eof_return(p->rb, -1); BIO_set_mem_eof_return(p->wb, -1);
    SSL_set_bio(p->s, p->rb, p->wb);
    SSL_set_mtu(p->s, 1200);
    if (servidor) SSL_set_accept_state(p->s); else SSL_set_connect_state(p->s);
}

static void passa(Ponta* de, Ponta* para)
{
    static char buf[65536]; int n;
    while ((n = BIO_read(de->wb, buf, sizeof buf)) > 0) BIO_write(para->rb, buf, n);
}

/* 0 = terminou, 1 = quer mais dados, -1 = erro. Consulta o erro LOGO depois da chamada:
 * mexer nos BIOs antes muda as marcas de "tentar de novo" e o erro sai trocado. */
static int estado(SSL* s, int r)
{
    if (r == 1) return 0;
    int e = SSL_get_error(s, r);
    return (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) ? 1 : -1;
}

static int aperto(SSL_CTX* cc, SSL_CTX* cs, Ponta* c, Ponta* s)
{
    ponta(c, cc, 0); ponta(s, cs, 1);
    for (int i = 0; i < 40; i++)
    {
        int ec = estado(c->s, SSL_do_handshake(c->s)); passa(c, s);
        int es = estado(s->s, SSL_do_handshake(s->s)); passa(s, c);
        if (ec < 0 || es < 0) return 0;
        if (ec == 0 && es == 0) return 1;
    }
    return 0;
}

int main(void)
{
    printf("Fumaca BoringSSL - %s\n", PLATAFORMA);

    /* 1. HMAC-SHA1, RFC 2202 caso 1 */
    {
        unsigned char chave[20], mac[20]; unsigned ml = 0;
        static const unsigned char esperado[20] = { 0xb6,0x17,0x31,0x86,0x55,0x05,0x72,0x64,0xe2,0x8b,0xc0,0xb6,0xfb,0x37,0x8c,0x8e,0xf1,0x46,0xbe,0x00 };
        memset(chave, 0x0b, sizeof chave);
        HMAC(EVP_sha1(), chave, sizeof chave, (const unsigned char*)"Hi There", 8, mac, &ml);
        CONFERE(ml == 20 && memcmp(mac, esperado, 20) == 0, "HMAC-SHA1 = vetor 1 do RFC 2202");
    }

    /* 2. chaves e certificados */
    EVP_PKEY* kc = gera_chave(); X509* xc = kc ? gera_cert(kc) : NULL;
    EVP_PKEY* ks = gera_chave(); X509* xs = ks ? gera_cert(ks) : NULL;
    CONFERE(xc && xs, "chave ECDSA P-256 + certificado autoassinado nas duas pontas");
    if (!xc || !xs) return 1;

    /* 3. handshake e 4. chaves SRTP */
    SSL_CTX* cc = contexto(kc, xc); SSL_CTX* cs = contexto(ks, xs);
    Ponta c, s;
    int ok = cc && cs && aperto(cc, cs, &c, &s);
    CONFERE(ok, "handshake DTLS em memoria");
    if (!ok) return 1;
    const SRTP_PROTECTION_PROFILE* pf = SSL_get_selected_srtp_profile(c.s);
    printf("        versao %s, cifra %s, perfil SRTP %s\n", SSL_get_version(c.s),
           SSL_CIPHER_get_name(SSL_get_current_cipher(c.s)), pf ? pf->name : "(nenhum)");
    CONFERE(pf && pf->id == SRTP_AEAD_AES_128_GCM, "perfil SRTP negociado = AEAD_AES_128_GCM");
    unsigned char kmc[56], kms[56];
    int ex = SSL_export_keying_material(c.s, kmc, sizeof kmc, "EXTRACTOR-dtls_srtp", 19, NULL, 0, 0) &&
             SSL_export_keying_material(s.s, kms, sizeof kms, "EXTRACTOR-dtls_srtp", 19, NULL, 0, 0);
    CONFERE(ex && memcmp(kmc, kms, sizeof kmc) == 0, "chaves SRTP exportadas iguais nas duas pontas (RFC 5764)");
    SSL_free(c.s); SSL_free(s.s);

    /* 5. SRTP GCM com a chave exportada (16 B de chave + 12 B de sal do cliente) */
    {
        EVP_AEAD_CTX ctx;
        unsigned char pkt[1200], sel[1300], dec[1300], iv[12] = { 0 };
        size_t ns = 0, nd = 0;
        RAND_bytes(pkt, sizeof pkt);
        int ini = EVP_AEAD_CTX_init(&ctx, EVP_aead_aes_128_gcm(), kmc, 16, 16, NULL);
        memcpy(iv, kmc + 32, 12);
        int s1 = ini && EVP_AEAD_CTX_seal(&ctx, sel, &ns, sizeof sel, iv, 12, pkt + 12, sizeof pkt - 12, pkt, 12);
        int o1 = s1 && EVP_AEAD_CTX_open(&ctx, dec, &nd, sizeof dec, iv, 12, sel, ns, pkt, 12);
        CONFERE(o1 && nd == sizeof pkt - 12 && memcmp(dec, pkt + 12, nd) == 0, "SRTP GCM: cifrar e decifrar 1200 B devolve o original");
        sel[10] ^= 1;
        ERR_clear_error();
        int o2 = EVP_AEAD_CTX_open(&ctx, dec, &nd, sizeof dec, iv, 12, sel, ns, pkt, 12);
        ERR_clear_error();
        CONFERE(!o2, "SRTP GCM: pacote adulterado e recusado");
        sel[10] ^= 1;

        /* referencia de tempo (em ARM emulado pelo qemu o numero nao vale como desempenho) */
        long n = 0; double t0 = agora(), t;
        do { for (int i = 0; i < 256; i++) { iv[11] = (unsigned char)i; EVP_AEAD_CTX_seal(&ctx, sel, &ns, sizeof sel, iv, 12, pkt + 12, sizeof pkt - 12, pkt, 12); } n += 256; t = agora() - t0; } while (t < 0.5);
        printf("        referencia: SRTP GCM 1200 B = %.0f ns por pacote\n", t / n * 1e9);
        EVP_AEAD_CTX_cleanup(&ctx);
    }
    {
        long n = 0; double t0 = agora(), t = 0;
        do { if (!aperto(cc, cs, &c, &s)) { falhas++; break; } SSL_free(c.s); SSL_free(s.s); n++; t = agora() - t0; } while (t < 0.5);
        printf("        referencia: handshake DTLS = %.2f ms (cliente + servidor)\n", t / (n ? n : 1) * 1e3);
    }

    SSL_CTX_free(cc); SSL_CTX_free(cs);
    X509_free(xc); X509_free(xs); EVP_PKEY_free(kc); EVP_PKEY_free(ks);
    printf(falhas ? "FUMACA FALHOU (%d)\n" : "FUMACA OK\n", falhas);
    return falhas ? 1 : 0;
}
