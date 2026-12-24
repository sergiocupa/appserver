//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Cripto (etapa 1.2): a camada crypto/ sobre a BoringSSL, contra vetores publicados.
//  Os vetores foram conferidos, antes de entrar aqui, com implementacoes independentes
//  (hashlib/hmac do Python e a biblioteca cryptography).

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "crypto/wrtc_crypto.h"
#include <string.h>
#include <ctype.h>

static size_t hex(const char* s, uint8_t* output, size_t cap)
{
    size_t n = 0;
    while (s[0] && s[1] && n < cap)
    {
        unsigned v = 0;
        for (int i = 0; i < 2; i++)
        {
            char c = s[i];
            v = v * 16 + (unsigned)(c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0');
        }
        output[n++] = (uint8_t)v;
        s += 2;
    }
    return n;
}

void test_crypto_hmac_sha1_rfc2202(TestResult* r)
{
    static const char* expected[7] = {
        "b617318655057264e28bc0b6fb378c8ef146be00", "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79",
        "125d7342b9ac11cd91a39af48aa17b4f63f175d3", "4c9007f4026250c6bc8414f9bf50c86c2d7235da",
        "4c1a03424b55e07fe7f27be1d58bb9324a9a5a04", "aa4ae5e15272d00e95705637ce8a3b55ed402112",
        "e8e99d0f45237d786d6bbaa7965c7808bbff1a91" };
    uint8_t key[80], data[80], mac[20], exp[20];
    size_t nk, nd;
    t_start(r);
    for (int c = 0; c < 7; c++)
    {
        switch (c)
        {
            case 0: memset(key, 0x0b, 20); nk = 20; memcpy(data, "Hi There", 8); nd = 8; break;
            case 1: memcpy(key, "Jefe", 4); nk = 4; nd = strlen("what do ya want for nothing?"); memcpy(data, "what do ya want for nothing?", nd); break;
            case 2: memset(key, 0xaa, 20); nk = 20; memset(data, 0xdd, 50); nd = 50; break;
            case 3: for (int i = 0; i < 25; i++) key[i] = (uint8_t)(i + 1); nk = 25; memset(data, 0xcd, 50); nd = 50; break;
            case 4: memset(key, 0x0c, 20); nk = 20; memcpy(data, "Test With Truncation", 20); nd = 20; break;
            case 5: memset(key, 0xaa, 80); nk = 80; nd = strlen("Test Using Larger Than Block-Size Key - Hash Key First"); memcpy(data, "Test Using Larger Than Block-Size Key - Hash Key First", nd); break;
            default: memset(key, 0xaa, 80); nk = 80; nd = 73; memcpy(data, "Test Using Larger Than Block-Size Key and Larger Than One Block-Size Data", nd); break;
        }
        hex(expected[c], exp, sizeof exp);
        T_ASSERT(r, wrtc_hmac_sha1(key, nk, data, nd, mac) == WRTC_OK, "case %d: failed", c + 1);
        T_ASSERT(r, memcmp(mac, exp, 20) == 0, "RFC 2202 case %d: different HMAC", c + 1);
    }

    /* contexto reaproveitado: 3 mensagens com a mesma chave (como o SRTP faz por pacote) */
    WrtcHmac* h = wrtc_hmac_sha1_create("Jefe", 4);
    T_ASSERT(r, h != NULL, "create HMAC context");
    hex(expected[1], exp, sizeof exp);
    for (int i = 0; i < 3; i++)
    {
        const char* m = "what do ya want for nothing?";
        T_ASSERT(r, wrtc_hmac_begin(h) == WRTC_OK && wrtc_hmac_update(h, m, 10) == WRTC_OK &&
                    wrtc_hmac_update(h, m + 10, strlen(m) - 10) == WRTC_OK && wrtc_hmac_close(h, mac) == WRTC_OK, "context: round %d", i);
        T_ASSERT(r, memcmp(mac, exp, 20) == 0, "reused context gave a different HMAC in round %d", i);
    }
    wrtc_hmac_destroy(h);
}

void test_crypto_sha_vectors(TestResult* r)
{
    uint8_t s1[20], s2[32], e1[20], e2[32];
    t_start(r);
    wrtc_sha1("abc", 3, s1);
    hex("a9993e364706816aba3e25717850c26c9cd0d89d", e1, 20);
    T_ASSERT(r, memcmp(s1, e1, 20) == 0, "SHA-1(\"abc\")");
    wrtc_sha256("abc", 3, s2);
    hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", e2, 32);
    T_ASSERT(r, memcmp(s2, e2, 32) == 0, "SHA-256(\"abc\")");
    wrtc_sha256("", 0, s2);
    hex("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", e2, 32);
    T_ASSERT(r, memcmp(s2, e2, 32) == 0, "SHA-256 of empty");
}

void test_crypto_aes_ctr_nist(TestResult* r)
{
    uint8_t k[16], iv[16], p[64], c[64], e[64], b[64];
    t_start(r);
    hex("2b7e151628aed2a6abf7158809cf4f3c", k, 16);
    hex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff", iv, 16);
    hex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e5130c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710", p, 64);
    hex("874d6191b620e3261bef6864990db6ce9806f66b7970fdff8617187bb9fffdff5ae4df3edbd5d35e5b4f09020db03eab1e031dda2fbe03d1792170a0f3009cee", e, 64);
    WrtcAesCtr* a = wrtc_aes_ctr_create(k, 16);
    T_ASSERT(r, a != NULL, "create AES-CTR");
    T_ASSERT(r, wrtc_aes_ctr(a, iv, p, c, 64) == WRTC_OK && memcmp(c, e, 64) == 0, "NIST SP 800-38A F.5.1 (CTR-AES128): different ciphertext");
    T_ASSERT(r, iv[15] == 0xff, "the caller's iv cannot be changed");
    memcpy(b, c, 64);
    T_ASSERT(r, wrtc_aes_ctr(a, iv, b, b, 64) == WRTC_OK && memcmp(b, p, 64) == 0, "decrypting in place returns the original");
    /* em pedacos de tamanhos impares, recomecando o iv: cada chamada e independente */
    T_ASSERT(r, wrtc_aes_ctr(a, iv, p, c, 7) == WRTC_OK && memcmp(c, e, 7) == 0, "7 bytes");
    wrtc_aes_ctr_destroy(a);
    T_ASSERT(r, wrtc_aes_ctr_create(k, 15) == NULL, "a 15-byte key must be refused");
}

void test_crypto_aes_gcm_vectors(TestResult* r)
{
    uint8_t k[16], iv[12], p[64], a4[20], e[64], t[16], output[96], run_loop[96];
    t_start(r);

    /* caso 2 de McGrew/Viega: tudo zero */
    memset(k, 0, 16); memset(iv, 0, 12); memset(p, 0, 16);
    WrtcAead* g = wrtc_aead_gcm_create(k, 16);
    T_ASSERT(r, g != NULL, "create GCM");
    T_ASSERT(r, wrtc_aead_cipher(g, iv, NULL, 0, p, 16, output, sizeof output) == 32, "case 2: size");
    hex("0388dace60b6a392f328c2b971b2fe78", e, 16); hex("ab6e47d42cec13bdf53a67b21257bddf", t, 16);
    T_ASSERT(r, memcmp(output, e, 16) == 0 && memcmp(output + 16, t, 16) == 0, "case 2: different ciphertext or tag");
    wrtc_aead_destroy(g);

    /* caso 4: com AAD e texto de 60 bytes */
    hex("feffe9928665731c6d6a8f9467308308", k, 16);
    hex("cafebabefacedbaddecaf888", iv, 12);
    hex("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39", p, 60);
    hex("feedfacedeadbeeffeedfacedeadbeefabaddad2", a4, 20);
    hex("42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091", e, 60);
    hex("5bc94fbc3221a5db94fae95ae7121a47", t, 16);
    g = wrtc_aead_gcm_create(k, 16);
    T_ASSERT(r, wrtc_aead_cipher(g, iv, a4, 20, p, 60, output, sizeof output) == 76, "case 4: size");
    T_ASSERT(r, memcmp(output, e, 60) == 0 && memcmp(output + 60, t, 16) == 0, "case 4: different ciphertext or tag");
    T_ASSERT(r, wrtc_aead_decipher(g, iv, a4, 20, output, 76, run_loop, sizeof run_loop) == 60 && memcmp(run_loop, p, 60) == 0, "case 4: decrypt");

    /* adulteracoes: texto, tag, AAD e nonce */
    output[5] ^= 1;
    T_ASSERT(r, wrtc_aead_decipher(g, iv, a4, 20, output, 76, run_loop, sizeof run_loop) == WRTC_ERROR_CRYPTO, "tampered text accepted");
    output[5] ^= 1; output[70] ^= 0x80;
    T_ASSERT(r, wrtc_aead_decipher(g, iv, a4, 20, output, 76, run_loop, sizeof run_loop) == WRTC_ERROR_CRYPTO, "tag adulterada aceita");
    output[70] ^= 0x80; a4[0] ^= 1;
    T_ASSERT(r, wrtc_aead_decipher(g, iv, a4, 20, output, 76, run_loop, sizeof run_loop) == WRTC_ERROR_CRYPTO, "tampered AAD accepted");
    a4[0] ^= 1; iv[11] ^= 1;
    T_ASSERT(r, wrtc_aead_decipher(g, iv, a4, 20, output, 76, run_loop, sizeof run_loop) == WRTC_ERROR_CRYPTO, "wrong nonce accepted");
    iv[11] ^= 1;
    T_ASSERT(r, wrtc_aead_decipher(g, iv, a4, 20, output, 10, run_loop, sizeof run_loop) == WRTC_ERROR_SHORT, "a packet shorter than the tag must be refused as short");
    T_ASSERT(r, wrtc_aead_cipher(g, iv, a4, 20, p, 60, output, 70) == WRTC_ERROR_SHORT, "a small output must give WRTC_ERROR_SHORT");

    /* no lugar (o SRTP cifra o proprio pacote) */
    memcpy(run_loop, p, 60);
    T_ASSERT(r, wrtc_aead_cipher(g, iv, a4, 20, run_loop, 60, run_loop, sizeof run_loop) == 76 && memcmp(run_loop, e, 60) == 0, "encrypt in place");
    T_ASSERT(r, wrtc_aead_decipher(g, iv, a4, 20, run_loop, 76, run_loop, sizeof run_loop) == 60 && memcmp(run_loop, p, 60) == 0, "decrypt in place");
    wrtc_aead_destroy(g);
    T_ASSERT(r, wrtc_aead_gcm_create(k, 24) == NULL, "GCM with a 24-byte key is not used in WebRTC: refused");
}

void test_crypto_random(TestResult* r)
{
    uint8_t a[32], b[32], zero[32];
    t_start(r);
    memset(zero, 0, sizeof zero);
    T_ASSERT(r, wrtc_random(a, sizeof a) == WRTC_OK && wrtc_random(b, sizeof b) == WRTC_OK, "gerar");
    T_ASSERT(r, memcmp(a, b, 32) != 0 && memcmp(a, zero, 32) != 0, "two outputs identical or zeroed");
    uint32_t v0 = wrtc_random_u32();
    int different = 0;
    for (int i = 0; i < 100; i++) if (wrtc_random_u32() != v0) different++;
    T_ASSERT(r, different >= 99, "u32 repeated too much (%d of 100 different)", different);
}

static int format_fingerprint(const char* s)
{
    if (strlen(s) != 95) return 0;
    for (int i = 0; i < 95; i++)
    {
        if (i % 3 == 2) { if (s[i] != ':') return 0; }
        else if (!(isdigit((unsigned char)s[i]) || (s[i] >= 'A' && s[i] <= 'F'))) return 0;
    }
    return 1;
}

void test_crypto_certificate_e_fingerprint(TestResult* r)
{
    char checked[WRTC_FINGERPRINT_TEXT];
    size_t n = 0;
    t_start(r);
    WrtcCertificate* a = wrtc_certificate_generate();
    WrtcCertificate* b = wrtc_certificate_generate();
    T_ASSERT(r, a && b, "gerar dois certificados");
    const uint8_t* der = wrtc_certificate_der(a, &n);
    T_ASSERT(r, der && n > 100 && der[0] == 0x30, "DER should start with SEQUENCE (0x30) and be longer than 100 bytes (n=%zu)", n);
    const char* imp = wrtc_certificate_fingerprint(a);
    T_ASSERT(r, format_fingerprint(imp), "fingerprint outside the SDP format (32 uppercase hex pairs with ':'): %s", imp);
    T_ASSERT(r, wrtc_fingerprint_sha256(der, n, checked) == WRTC_OK && strcmp(checked, imp) == 0, "fingerprint is not the SHA-256 of the DER");
    T_ASSERT(r, strcmp(imp, wrtc_certificate_fingerprint(b)) != 0, "two certificates with the same fingerprint");
    wrtc_certificate_destroy(a);
    wrtc_certificate_destroy(b);
}

void test_crypto_equal_time_constant(TestResult* r)
{
    t_start(r);
    T_ASSERT(r, wrtc_equal_constant_time("abcd", "abcd", 4) == 1, "equal");
    T_ASSERT(r, wrtc_equal_constant_time("abcd", "abce", 4) == 0, "different in the last byte");
    T_ASSERT(r, wrtc_equal_constant_time("abcd", "xbcd", 0) == 1, "size zero is equal");
}
