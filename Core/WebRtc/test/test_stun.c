//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Stun (etapa 2.2): mensagens STUN contra os vetores do RFC 5769 (conferidos antes com
//  HMAC/CRC calculados no Python), escrita com integridade e impressao, recusa de malformado,
//  cronograma de retransmissao do RFC 8489 e robustez com corte e corrupcao.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_util.h"
#include "stun/wrtc_stun.h"
#include <stdlib.h>
#include <string.h>

/* Vetores do RFC 5769, em hexadecimal atributo por atributo. O preenchimento dos vetores e
 * 0x20 (espaco) ou 0x00, como no RFC: o valor do preenchimento nao importa, mas entra no HMAC. */
static uint8_t g21[108], g22[80], g23[92], g24[116];

static void build_vectors(void)
{
    static int done = 0;
    char t[600];
    if (done) return;

    /* 2.1: pedido com SOFTWARE, PRIORITY, ICE-CONTROLLED, USERNAME, MI e FINGERPRINT */
    strcpy(t, "000100582112a442b7e7a701bc34d686fa87dfae");
    strcat(t, "80220010" "5354554e207465737420636c69656e74");                     /* SOFTWARE "STUN test client" */
    strcat(t, "002400046e0001ff");                                                 /* PRIORITY */
    strcat(t, "80290008932ff9b151263b36");                                         /* ICE-CONTROLLED */
    strcat(t, "00060009" "6576746a3a68367659" "202020");                           /* USERNAME "evtj:h6vY" + 3 de preenchimento */
    strcat(t, "000800149aeaa70cbfd8cb56781ef2b5b2d3f249c1b571a2");                 /* MESSAGE-INTEGRITY */
    strcat(t, "80280004e57a3bcf");                                                 /* FINGERPRINT */
    wrtc_test_hex(t, g21, sizeof g21);

    strcpy(t, "0101003c2112a442b7e7a701bc34d686fa87dfae");
    strcat(t, "8022000b" "7465737420766563746f7220");                             /* "test vector" + 1 */
    strcat(t, "002000080001a147e112a643");                                         /* XOR-MAPPED-ADDRESS */
    strcat(t, "000800142b91f599fd9e90c38c7489f92af9ba53f06be7d7");
    strcat(t, "80280004c07d4c96");
    wrtc_test_hex(t, g22, sizeof g22);

    strcpy(t, "010100482112a442b7e7a701bc34d686fa87dfae");
    strcat(t, "8022000b" "7465737420766563746f7220");
    strcat(t, "002000140002a1470113a9faa5d3f179bc25f4b5bed2b9d9");
    strcat(t, "00080014a382954e4be67bf11784c97c8292c275bfe3ed41");
    strcat(t, "80280004c8fb0b4c");
    wrtc_test_hex(t, g23, sizeof g23);

    strcpy(t, "000100602112a44278ad3433c6ad72c029da412e");
    strcat(t, "00060012" "e3839ee38388e383aae38383e382afe382b9" "0000");            /* USERNAME "マトリックス" */
    strcat(t, "0015001c" "662f2f3439396b39353464364f4c33346f4c39465354767936347341");  /* NONCE de 28 bytes, sem preenchimento */
    strcat(t, "0014000b" "6578616d706c652e6f726700");                              /* REALM "example.org" + 1 */
    strcat(t, "00080014f67024656dd64a3e02b8e0712e85c9a28ca89666");
    wrtc_test_hex(t, g24, sizeof g24);
    done = 1;
}

static const char* PASSWORD_SHORT = "VOkJxbRl1RmTxUk/WvJxBt";

void test_stun_type_method_e_classe(TestResult* r)
{
    t_start(r);
    T_ASSERT(r, wrtc_stun_type(WRTC_STUN_BINDING, WRTC_STUN_REQUEST) == 0x0001, "Binding request");
    T_ASSERT(r, wrtc_stun_type(WRTC_STUN_BINDING, WRTC_STUN_INDICATION) == 0x0011, "Binding indicacao");
    T_ASSERT(r, wrtc_stun_type(WRTC_STUN_BINDING, WRTC_STUN_SUCCESS) == 0x0101, "Binding sucesso");
    T_ASSERT(r, wrtc_stun_type(WRTC_STUN_BINDING, WRTC_STUN_ERROR) == 0x0111, "Binding error");
    T_ASSERT(r, wrtc_stun_type(WRTC_STUN_ALLOCATE, WRTC_STUN_ERROR) == 0x0113, "Allocate error");
    T_ASSERT(r, wrtc_stun_type(WRTC_STUN_SEND, WRTC_STUN_INDICATION) == 0x0016 && wrtc_stun_type(WRTC_STUN_DATA, WRTC_STUN_INDICATION) == 0x0017, "Send/Data indicacao");
    T_ASSERT(r, wrtc_stun_type(WRTC_STUN_CHANNEL_BIND, WRTC_STUN_SUCCESS) == 0x0109, "ChannelBind sucesso");
    for (uint16_t m = 0; m < 0x1000; m++)
        for (uint8_t c = 0; c < 4; c++)
        {
            uint16_t m2; uint8_t c2;
            uint16_t t = wrtc_stun_type(m, c);
            wrtc_stun_type_of(t, &m2, &c2);
            if (m2 != m || c2 != c || (t & 0xC000)) T_ASSERT(r, 0, "type round trip failed on method %03x class %u", m, c);
        }
}

void test_stun_rfc5769_request(TestResult* r)
{
    WrtcStunMsg m;
    char s[64];
    uint32_t pri = 0;
    uint64_t ctl = 0;
    t_start(r);
    build_vectors();
    T_ASSERT(r, wrtc_stun_looks_like(g21, sizeof g21), "vector 2.1 must look like STUN");
    T_ASSERT(r, wrtc_stun_read(&m, g21, sizeof g21) == WRTC_OK, "reading vector 2.1");
    T_ASSERT(r, m.metodo == WRTC_STUN_BINDING && m.cls == WRTC_STUN_REQUEST && m.tid[0] == 0xb7 && m.tid[11] == 0xae, "type and transaction");
    T_ASSERT(r, wrtc_stun_text(&m, WRTC_STUN_A_SOFTWARE, s, sizeof s) == WRTC_OK && strcmp(s, "STUN test client") == 0, "SOFTWARE");
    T_ASSERT(r, wrtc_stun_u32(&m, WRTC_STUN_A_PRIORITY, &pri) == WRTC_OK && pri == 0x6e0001ffu, "PRIORITY");
    T_ASSERT(r, wrtc_stun_u64(&m, WRTC_STUN_A_ICE_CONTROLLED, &ctl) == WRTC_OK && ctl == 0x932ff9b151263b36ULL, "ICE-CONTROLLED");
    T_ASSERT(r, wrtc_stun_text(&m, WRTC_STUN_A_USERNAME, s, sizeof s) == WRTC_OK && strcmp(s, "evtj:h6vY") == 0, "USERNAME");
    T_ASSERT(r, m.has_fingerprint, "FINGERPRINT checked");
    T_ASSERT(r, wrtc_stun_check_integrity(&m, PASSWORD_SHORT, strlen(PASSWORD_SHORT)) == WRTC_OK, "MESSAGE-INTEGRITY with the RFC password");
    T_ASSERT(r, wrtc_stun_check_integrity(&m, "wrong password", 14) == WRTC_ERROR_CRYPTO, "a wrong password must fail");
}

void test_stun_rfc5769_response_ipv4(TestResult* r)
{
    WrtcStunMsg m;
    WrtcAddress e;
    char s[64];
    t_start(r);
    build_vectors();
    T_ASSERT(r, wrtc_stun_read(&m, g22, sizeof g22) == WRTC_OK && m.cls == WRTC_STUN_SUCCESS, "reading vector 2.2");
    T_ASSERT(r, wrtc_stun_address(&m, WRTC_STUN_A_XOR_MAPPED_ADDRESS, &e) == WRTC_OK, "XOR-MAPPED-ADDRESS");
    T_ASSERT(r, wrtc_address_text(&e, s, sizeof s) == WRTC_OK && strcmp(s, "192.0.2.1:32853") == 0, "RFC address: %s", s);
    T_ASSERT(r, wrtc_stun_check_integrity(&m, PASSWORD_SHORT, strlen(PASSWORD_SHORT)) == WRTC_OK && m.has_fingerprint, "integrity and fingerprint");
}

void test_stun_rfc5769_response_ipv6(TestResult* r)
{
    WrtcStunMsg m;
    WrtcAddress e;
    char s[64];
    t_start(r);
    build_vectors();
    T_ASSERT(r, wrtc_stun_read(&m, g23, sizeof g23) == WRTC_OK, "reading vector 2.3");
    T_ASSERT(r, wrtc_stun_address(&m, WRTC_STUN_A_XOR_MAPPED_ADDRESS, &e) == WRTC_OK && e.family == 6, "XOR-MAPPED-ADDRESS IPv6");
    T_ASSERT(r, wrtc_address_text(&e, s, sizeof s) == WRTC_OK && strcmp(s, "[2001:db8:1234:5678:11:2233:4455:6677]:32853") == 0, "RFC address: %s", s);
    T_ASSERT(r, wrtc_stun_check_integrity(&m, PASSWORD_SHORT, strlen(PASSWORD_SHORT)) == WRTC_OK && m.has_fingerprint, "integrity and fingerprint");
}

void test_stun_rfc5769_long_deadline(TestResult* r)
{
    WrtcStunMsg m;
    uint8_t key[16], expected_fp[16];
    char user[64], nonce[64], realm[64];
    t_start(r);
    build_vectors();
    T_ASSERT(r, wrtc_stun_read(&m, g24, sizeof g24) == WRTC_OK && !m.has_fingerprint, "reading vector 2.4 (without FINGERPRINT)");
    T_ASSERT(r, wrtc_stun_text(&m, WRTC_STUN_A_USERNAME, user, sizeof user) == WRTC_OK && strlen(user) == 18, "18-byte UTF-8 USERNAME");
    T_ASSERT(r, wrtc_stun_text(&m, WRTC_STUN_A_NONCE, nonce, sizeof nonce) == WRTC_OK && strcmp(nonce, "f//499k954d6OL34oL9FSTvy64sA") == 0, "NONCE");
    T_ASSERT(r, wrtc_stun_text(&m, WRTC_STUN_A_REALM, realm, sizeof realm) == WRTC_OK && strcmp(realm, "example.org") == 0, "REALM");
    T_ASSERT(r, wrtc_stun_long_term_key(user, realm, "TheMatrIX", key) == WRTC_OK, "key");
    wrtc_test_hex("e8ca7ad59d5eb0518e312911d2dab2a9", expected_fp, 16);
    T_ASSERT(r, memcmp(key, expected_fp, 16) == 0, "long-term key = MD5(user:realm:password)");
    T_ASSERT(r, wrtc_stun_check_integrity(&m, key, 16) == WRTC_OK, "MESSAGE-INTEGRITY with the long-term key");
}

void test_stun_write_e_read(TestResult* r)
{
    uint8_t buf[512], tid[12];
    WrtcStunWriter w;
    WrtcStunMsg m;
    WrtcAddress e4, e6, l;
    char s[64];
    int cod = 0;
    uint64_t v64 = 0;
    t_start(r);
    wrtc_stun_new_tid(tid);
    wrtc_address_from_text(&e4, "203.0.113.9", 61234);
    wrtc_address_from_text(&e6, "2001:db8::42", 5000);
    wrtc_stun_begin(&w, buf, sizeof buf, WRTC_STUN_BINDING, WRTC_STUN_ERROR, tid);
    wrtc_stun_put_text(&w, WRTC_STUN_A_USERNAME, "abcd:efgh");           /* 9 bytes: 3 de preenchimento */
    wrtc_stun_put_u32(&w, WRTC_STUN_A_PRIORITY, 1853824767u);
    wrtc_stun_put_u64(&w, WRTC_STUN_A_ICE_CONTROLLING, 0x0102030405060708ULL);
    wrtc_stun_put_empty(&w, WRTC_STUN_A_USE_CANDIDATE);
    wrtc_stun_put_address(&w, WRTC_STUN_A_XOR_MAPPED_ADDRESS, &e4);
    wrtc_stun_put_address(&w, WRTC_STUN_A_XOR_PEER_ADDRESS, &e6);
    wrtc_stun_put_address(&w, WRTC_STUN_A_MAPPED_ADDRESS, &e4);
    wrtc_stun_put_error(&w, 487, "Role Conflict");
    int n = wrtc_stun_close(&w, "pword", 5, 1);
    T_ASSERT(r, n > 0 && n % 4 == 0, "fechar (n=%d)", n);
    T_ASSERT(r, wrtc_stun_read(&m, buf, (size_t)n) == WRTC_OK && m.has_fingerprint, "reread what was written");
    T_ASSERT(r, m.metodo == WRTC_STUN_BINDING && m.cls == WRTC_STUN_ERROR && memcmp(m.tid, tid, 12) == 0, "type and transaction");
    T_ASSERT(r, wrtc_stun_check_integrity(&m, "pword", 5) == WRTC_OK, "integrity of what was written");
    T_ASSERT(r, wrtc_stun_text(&m, WRTC_STUN_A_USERNAME, s, sizeof s) == WRTC_OK && strcmp(s, "abcd:efgh") == 0, "USERNAME");
    T_ASSERT(r, wrtc_stun_u64(&m, WRTC_STUN_A_ICE_CONTROLLING, &v64) == WRTC_OK && v64 == 0x0102030405060708ULL, "ICE-CONTROLLING");
    T_ASSERT(r, wrtc_stun_has(&m, WRTC_STUN_A_USE_CANDIDATE) && !wrtc_stun_has(&m, WRTC_STUN_A_ICE_CONTROLLED), "USE-CANDIDATE present, CONTROLLED missing");
    T_ASSERT(r, wrtc_stun_address(&m, WRTC_STUN_A_XOR_MAPPED_ADDRESS, &l) == WRTC_OK && wrtc_address_equal(&l, &e4), "XOR-MAPPED IPv4 round trip");
    T_ASSERT(r, wrtc_stun_address(&m, WRTC_STUN_A_XOR_PEER_ADDRESS, &l) == WRTC_OK && wrtc_address_equal(&l, &e6), "XOR-PEER IPv6 round trip");
    T_ASSERT(r, wrtc_stun_address(&m, WRTC_STUN_A_MAPPED_ADDRESS, &l) == WRTC_OK && wrtc_address_equal(&l, &e4), "MAPPED-ADDRESS without XOR");
    T_ASSERT(r, wrtc_stun_error(&m, &cod, s, sizeof s) == WRTC_OK && cod == 487 && strcmp(s, "Role Conflict") == 0, "ERROR-CODE 487");

    /* um byte trocado no meio: a FINGERPRINT acusa */
    buf[30] ^= 0x01;
    T_ASSERT(r, wrtc_stun_read(&m, buf, (size_t)n) == WRTC_ERROR_FORMAT, "an altered byte had to fail at the FINGERPRINT");
    buf[30] ^= 0x01;
    /* sem FINGERPRINT, a alteracao e pega pela integridade */
    wrtc_stun_begin(&w, buf, sizeof buf, WRTC_STUN_BINDING, WRTC_STUN_REQUEST, tid);
    wrtc_stun_put_text(&w, WRTC_STUN_A_USERNAME, "abcd:efgh");
    n = wrtc_stun_close(&w, "pword", 5, 0);
    buf[24] ^= 0x20;
    T_ASSERT(r, wrtc_stun_read(&m, buf, (size_t)n) == WRTC_OK && wrtc_stun_check_integrity(&m, "pword", 5) == WRTC_ERROR_CRYPTO, "change caught by the integrity");
    /* buffer pequeno */
    wrtc_stun_begin(&w, buf, 30, WRTC_STUN_BINDING, WRTC_STUN_REQUEST, tid);
    wrtc_stun_put_text(&w, WRTC_STUN_A_USERNAME, "abcd:efgh");
    T_ASSERT(r, wrtc_stun_close(&w, "pword", 5, 1) == WRTC_ERROR_SHORT, "a small buffer must give WRTC_ERROR_SHORT");
}

static int build(uint8_t* b, const char* hex) { return (int)wrtc_test_hex(hex, b, 256); }

void test_stun_refuses_malformed(TestResult* r)
{
    uint8_t b[256];
    WrtcStunMsg m;
    int n;
    t_start(r);
    n = build(b, "000100002112a442b7e7a701bc34d686fa87df");               /* 19 bytes */
    T_ASSERT(r, wrtc_stun_read(&m, b, (size_t)n) == WRTC_ERROR_FORMAT, "too short");
    n = build(b, "800100002112a442b7e7a701bc34d686fa87dfae");             /* bits altos do tipo */
    T_ASSERT(r, wrtc_stun_read(&m, b, (size_t)n) == WRTC_ERROR_FORMAT, "first bits different from 00");
    n = build(b, "000100002112a443b7e7a701bc34d686fa87dfae");             /* cookie errado */
    T_ASSERT(r, wrtc_stun_read(&m, b, (size_t)n) == WRTC_ERROR_FORMAT, "wrong cookie");
    n = build(b, "000100082112a442b7e7a701bc34d686fa87dfae00250000");     /* tamanho declarado 8, tem 4 */
    T_ASSERT(r, wrtc_stun_read(&m, b, (size_t)n) == WRTC_ERROR_FORMAT, "header size differs from the packet");
    n = build(b, "000100022112a442b7e7a701bc34d686fa87dfae0025");         /* tamanho nao multiplo de 4 */
    T_ASSERT(r, wrtc_stun_read(&m, b, (size_t)n) == WRTC_ERROR_FORMAT, "size not a multiple of 4");
    n = build(b, "000100082112a442b7e7a701bc34d686fa87dfae0006001061626364");   /* atributo de 16 em 4 */
    T_ASSERT(r, wrtc_stun_read(&m, b, (size_t)n) == WRTC_ERROR_FORMAT, "attribute larger than the packet");
    n = build(b, "000100182112a442b7e7a701bc34d686fa87dfae00080013000000000000000000000000000000000000000000");
    T_ASSERT(r, wrtc_stun_read(&m, b, (size_t)n) == WRTC_ERROR_FORMAT, "19-byte MESSAGE-INTEGRITY");
    n = build(b, "000100102112a442b7e7a701bc34d686fa87dfae802800040000000000250000");    /* FINGERPRINT no meio */
    T_ASSERT(r, wrtc_stun_read(&m, b, (size_t)n) == WRTC_ERROR_FORMAT, "a FINGERPRINT that is not the last");
    n = build(b, "000100082112a442b7e7a701bc34d686fa87dfae8028000400000000");             /* CRC errado */
    T_ASSERT(r, wrtc_stun_read(&m, b, (size_t)n) == WRTC_ERROR_FORMAT, "FINGERPRINT with wrong CRC");
    /* 41 atributos vazios (limite 40) */
    {
        uint8_t g[20 + 41 * 4];
        WrtcStunWriter w;
        uint8_t tid[12] = { 0 };
        wrtc_stun_begin(&w, g, sizeof g, WRTC_STUN_BINDING, WRTC_STUN_REQUEST, tid);
        for (int i = 0; i < 41; i++) wrtc_stun_put_empty(&w, 0x8100);
        int k = wrtc_stun_close(&w, NULL, 0, 0);
        T_ASSERT(r, k == (int)sizeof g && wrtc_stun_read(&m, g, (size_t)k) == WRTC_ERROR_SUPPORT, "more than 40 attributes: WRTC_ERROR_SUPPORT (k=%d)", k);
    }
}

void test_stun_ignore_after_da_integrity(TestResult* r)
{
    uint8_t buf[256], tid[12] = { 1, 2, 3 };
    WrtcStunWriter w;
    WrtcStunMsg m;
    t_start(r);
    wrtc_stun_begin(&w, buf, sizeof buf, WRTC_STUN_BINDING, WRTC_STUN_REQUEST, tid);
    wrtc_stun_put_text(&w, WRTC_STUN_A_USERNAME, "a:b");
    int n = wrtc_stun_close(&w, "k", 1, 0);
    /* acrescenta um PRIORITY depois da MI e corrige o tamanho */
    wrtc_put_be16(buf + n, WRTC_STUN_A_PRIORITY); wrtc_put_be16(buf + n + 2, 4); wrtc_put_be32(buf + n + 4, 99);
    n += 8;
    wrtc_put_be16(buf + 2, (uint16_t)(n - 20));
    T_ASSERT(r, wrtc_stun_read(&m, buf, (size_t)n) == WRTC_OK, "leitura");
    T_ASSERT(r, !wrtc_stun_has(&m, WRTC_STUN_A_PRIORITY), "an attribute after MESSAGE-INTEGRITY had to be ignored");
    T_ASSERT(r, wrtc_stun_check_integrity(&m, "k", 1) == WRTC_OK, "the integrity remains valid");
}

void test_stun_unknown_required(TestResult* r)
{
    uint8_t buf[256], tid[12] = { 0 };
    WrtcStunWriter w;
    WrtcStunMsg m;
    uint16_t list[4];
    static const uint16_t known[] = { WRTC_STUN_A_USERNAME, WRTC_STUN_A_PRIORITY, WRTC_STUN_A_USE_CANDIDATE, WRTC_STUN_A_MESSAGE_INTEGRITY };
    t_start(r);
    wrtc_stun_begin(&w, buf, sizeof buf, WRTC_STUN_BINDING, WRTC_STUN_REQUEST, tid);
    wrtc_stun_put_text(&w, WRTC_STUN_A_USERNAME, "a:b");
    wrtc_stun_put_u32(&w, 0x0099, 1);           /* obrigatorio desconhecido */
    wrtc_stun_put_u32(&w, 0xC057, 1);           /* opcional (GOOG-NETWORK-INFO do Chrome) */
    int n = wrtc_stun_close(&w, NULL, 0, 1);
    T_ASSERT(r, wrtc_stun_read(&m, buf, (size_t)n) == WRTC_OK, "leitura");
    int k = wrtc_stun_unknown(&m, known, 4, list, 4);
    T_ASSERT(r, k == 1 && list[0] == 0x0099, "expected only 0x0099 as unknown required (k=%d)", k);
}

void test_stun_retransmission_rfc8489(TestResult* r)
{
    WrtcStunTransaction t;
    static const uint64_t sends_ms[7] = { 0, 500, 1500, 3500, 7500, 15500, 31500 };
    int e = 0;
    t_start(r);
    wrtc_stun_transaction_init(&t, 0, 500, 7);
    /* anda de 1 em 1 ms e anota quando manda enviar */
    for (uint64_t ms = 0; ms <= 40000; ms++)
    {
        int a = wrtc_stun_transaction_step(&t, ms * 1000);
        if (a == WRTC_STUN_DO_SEND)
        {
            T_ASSERT(r, e < 7 && sends_ms[e] == ms, "send %d at %llu ms (expected %llu)", e + 1, (unsigned long long)ms, (unsigned long long)(e < 7 ? sends_ms[e] : 0));
            e++;
        }
        else if (a == WRTC_STUN_EXHAUSTED)
        {
            T_ASSERT(r, ms == 39500 && e == 7, "ran out at %llu ms with %d sends (expected 39500 ms and 7)", (unsigned long long)ms, e);
            break;
        }
    }
    T_ASSERT(r, t.finished == -1, "the transaction had to run out");
    wrtc_stun_transaction_init(&t, 1000000, 100, 3);
    T_ASSERT(r, wrtc_stun_transaction_step(&t, 1000000) == WRTC_STUN_DO_SEND && wrtc_stun_transaction_deadline(&t) == 1100000, "first send and next deadline");
    wrtc_stun_transaction_end(&t);
    T_ASSERT(r, wrtc_stun_transaction_step(&t, 9000000) == WRTC_STUN_DO_WAIT && wrtc_stun_transaction_deadline(&t) == UINT64_MAX, "an answered one neither resends nor runs out");
}

void test_stun_looks_only_with_stun(TestResult* r)
{
    uint8_t dtls[32] = { 22, 0xfe, 0xfd }, rtp[32] = { 0x80, 96 };
    t_start(r);
    build_vectors();
    T_ASSERT(r, wrtc_stun_looks_like(g21, sizeof g21) && wrtc_stun_looks_like(g22, sizeof g22) && wrtc_stun_looks_like(g24, sizeof g24), "vetores parecem STUN");
    T_ASSERT(r, !wrtc_stun_looks_like(dtls, sizeof dtls) && !wrtc_stun_looks_like(rtp, sizeof rtp), "DTLS and RTP do not look like STUN");
    T_ASSERT(r, !wrtc_stun_looks_like(g21, sizeof g21 - 4), "a truncated packet does not look like STUN");
}

void test_stun_cut_e_corrupted_not_split(TestResult* r)
{
    uint8_t c[116];
    WrtcStunMsg m;
    const uint8_t* vec[4];
    size_t tam[4];
    int ok = 0, bad = 0;
    t_start(r);
    build_vectors();
    vec[0] = g21; tam[0] = sizeof g21; vec[1] = g22; tam[1] = sizeof g22; vec[2] = g23; tam[2] = sizeof g23; vec[3] = g24; tam[3] = sizeof g24;
    for (int v = 0; v < 4; v++)
        for (size_t k = 0; k <= tam[v]; k++)
        {
            memcpy(c, vec[v], k);
            if (wrtc_stun_read(&m, c, k) == WRTC_OK) { ok++; wrtc_stun_check_integrity(&m, "x", 1); } else bad++;
        }
    srand(5769);
    for (int i = 0; i < 20000; i++)
    {
        int v = rand() % 4;
        memcpy(c, vec[v], tam[v]);
        int q = 1 + rand() % 6;
        for (int j = 0; j < q; j++) c[(size_t)rand() % tam[v]] = (uint8_t)rand();
        if (wrtc_stun_read(&m, c, tam[v]) == WRTC_OK)
        {
            WrtcAddress e; char s[64]; int cod;
            ok++;
            wrtc_stun_address(&m, WRTC_STUN_A_XOR_MAPPED_ADDRESS, &e);
            wrtc_stun_text(&m, WRTC_STUN_A_USERNAME, s, sizeof s);
            wrtc_stun_error(&m, &cod, s, sizeof s);
            wrtc_stun_check_integrity(&m, PASSWORD_SHORT, strlen(PASSWORD_SHORT));
        }
        else bad++;
    }
    T_ASSERT(r, ok > 0 && bad > 0, "expected accepted and refused ones (ok=%d bad=%d)", ok, bad);
}
