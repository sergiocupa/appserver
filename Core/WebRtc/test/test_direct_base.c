//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Direto (etapa 6.6), parte de base: mensagens do canal de controle e TLS 1.3 do canal.

#include "cases.h"
#include "direct/wrtc_direct_msg.h"
#include "crypto/wrtc_tls.h"
#include "crypto/wrtc_crypto.h"
#include "srtp/wrtc_protection.h"
#include "media/wrtc_format.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static void hello_example(WrtcDirectHello* o)
{
    memset(o, 0, sizeof *o);
    o->version = WRTC_DIRECT_VERSION;
    o->modes = WRTC_PROTECTION_CIPHERED | WRTC_PROTECTION_VERIFIED;
    o->fec = WRTC_DIRECT_FEC_ROWS | WRTC_DIRECT_FEC_2D;
    o->port_udp = 40123;
    o->receive = (1u << WRTC_FMT_H264) | (1u << WRTC_FMT_OPUS) | (1u << WRTC_FMT_OBJECT);
    o->n_send = 3;
    o->do_send[0].type = WRTC_DIRECT_VIDEO;  o->do_send[0].format = WRTC_FMT_H264;
    o->do_send[1].type = WRTC_DIRECT_AUDIO;  o->do_send[1].format = WRTC_FMT_OPUS; o->do_send[1].channels = 2;
    o->do_send[2].type = WRTC_DIRECT_OBJECT; o->do_send[2].format = WRTC_FMT_OBJECT;
}

static void session_example(WrtcDirectSessionMsg* s)
{
    memset(s, 0, sizeof *s);
    s->id = 0xA1B2C3D4u;
    for (int i = 0; i < 16; i++) { s->secret[i] = (uint8_t)(i * 3); s->server_key[i] = (uint8_t)(i + 1); s->client_key[i] = (uint8_t)(i + 100); }
    for (int i = 0; i < 14; i++) { s->server_salt[i] = (uint8_t)(i + 50); s->client_salt[i] = (uint8_t)(i + 200); }
    s->mode = WRTC_PROTECTION_CIPHERED;
    s->port_udp = 51000;
    snprintf(s->cname, sizeof s->cname, "0123456789abcdef0123456789abcdef");   /* 32: o maximo */
    s->ext_twcc = 1;
    s->ext_crc = 2;
    s->n_flows = WRTC_DIRECT_MAX_FLOWS;
    for (int i = 0; i < s->n_flows; i++)
    {
        WrtcDirectFlow* f = &s->flows[i];
        f->idx = (uint8_t)i;
        f->flow_dir = (uint8_t)(i & 1);
        f->type = (uint8_t)(1 + i % 3);
        f->format = (uint8_t)(f->type == 1 ? WRTC_FMT_H264 : f->type == 2 ? WRTC_FMT_OPUS : WRTC_FMT_OBJECT);
        f->pt = (uint8_t)(96 + i);
        f->channels = (uint8_t)(f->type == 2 ? 2 : 0);
        f->ssrc = 0x10000000u + (uint32_t)i;
        f->clock_rate = f->type == 2 ? 48000 : 90000;
        f->pt_rtx = f->type == 2 ? 0 : (uint8_t)(112 + (i % 8));
        f->ssrc_rtx = f->pt_rtx ? 0x20000000u + (uint32_t)i : 0;
        f->reference = f->type == 3 ? 0 : 255;
        f->pt_fec = f->type == 2 ? 0 : 120;
        f->ssrc_fec = f->pt_fec ? 0x30000000u + (uint32_t)i : 0;
    }
}

void test_direct_messages_there_e_return(TestResult* r)
{
    /* as sete mensagens, uma atras da outra num fluxo; lidas inteiras e iguais; entregues de byte
     * em byte, cada uma so aparece quando chega o ultimo byte dela */
    static uint8_t buf[200000];
    uint8_t* large = (uint8_t*)malloc(WRTC_DIRECT_BODY_MAX);
    t_start(r);
    T_ASSERT(r, large != NULL, "memory");
    for (int i = 0; i < WRTC_DIRECT_BODY_MAX; i++) large[i] = (uint8_t)(i * 7);
    WrtcDirectHello o, o2;
    WrtcDirectSessionMsg s, s2;
    hello_example(&o);
    session_example(&s);
    size_t n = 0;
    int k;
    int tam[9];
    k = wrtc_dmsg_hello(&o, buf + n, sizeof buf - n);                       tam[0] = k; n += (size_t)k;
    k = wrtc_dmsg_session(&s, buf + n, sizeof buf - n);                    tam[1] = k; n += (size_t)k;
    k = wrtc_dmsg_ready(buf + n, sizeof buf - n);                        tam[2] = k; n += (size_t)k;
    k = wrtc_dmsg_message("", 0, buf + n, sizeof buf - n);               tam[3] = k; n += (size_t)k;
    k = wrtc_dmsg_message(large, WRTC_DIRECT_BODY_MAX, buf + n, sizeof buf - n); tam[4] = k; n += (size_t)k;
    k = wrtc_dmsg_resume(s.id, s.secret, 0x01020304u, buf + n, sizeof buf - n); tam[5] = k; n += (size_t)k;
    k = wrtc_dmsg_end(7, buf + n, sizeof buf - n);                        tam[6] = k; n += (size_t)k;
    k = wrtc_dmsg_confirm(0xA0B0C0D0u, buf + n, sizeof buf - n);         tam[7] = k; n += (size_t)k;
    for (int i = 0; i < 8; i++) T_ASSERT(r, tam[i] >= WRTC_DIRECT_HEADER, "write message %d: %d", i, tam[i]);
    T_ASSERT(r, tam[2] == 4 && tam[3] == 4 && tam[4] == 4 + WRTC_DIRECT_BODY_MAX && tam[5] == 28 && tam[6] == 5 && tam[7] == 8, "fixed sizes");
    T_ASSERT(r, wrtc_dmsg_message(large, WRTC_DIRECT_BODY_MAX + 1, buf, sizeof buf) == WRTC_ERROR_SUPPORT, "a body above 65535 refused");
    size_t pos = 0;
    int vistas = 0, equal = 0;
    uint8_t expected[8] = { WRTC_DMSG_HELLO, WRTC_DMSG_SESSION, WRTC_DMSG_READY, WRTC_DMSG_MESSAGE, WRTC_DMSG_MESSAGE, WRTC_DMSG_RESUME, WRTC_DMSG_END,
                            WRTC_DMSG_CONFIRM };
    while (pos < n)
    {
        uint8_t type;
        const uint8_t* body;
        size_t nc;
        int u = wrtc_dmsg_next(buf + pos, n - pos, &type, &body, &nc);
        T_ASSERT(r, u > 0, "message %d not read (%d)", vistas, u);
        /* cortada um byte antes: ainda nao */
        T_ASSERT(r, wrtc_dmsg_next(buf + pos, (size_t)u - 1, &type, &body, &nc) == 0, "truncated message %d should give 0", vistas);
        wrtc_dmsg_next(buf + pos, n - pos, &type, &body, &nc);
        int ok = type == expected[vistas];
        if (type == WRTC_DMSG_HELLO) ok &= wrtc_dmsg_read_hello(body, nc, &o2) == WRTC_OK && !memcmp(&o, &o2, sizeof o);
        if (type == WRTC_DMSG_SESSION) ok &= wrtc_dmsg_read_session(body, nc, &s2) == WRTC_OK && !memcmp(&s, &s2, sizeof s);
        if (type == WRTC_DMSG_READY) ok &= nc == 0;
        if (type == WRTC_DMSG_MESSAGE) ok &= vistas == 3 ? nc == 0 : nc == WRTC_DIRECT_BODY_MAX && !memcmp(body, large, nc);
        if (type == WRTC_DMSG_RESUME)
        {
            uint32_t id, rec;
            uint8_t seg[16];
            ok &= wrtc_dmsg_read_resume(body, nc, &id, seg, &rec) == WRTC_OK && id == s.id && !memcmp(seg, s.secret, 16) && rec == 0x01020304u;
        }
        if (type == WRTC_DMSG_END) { uint8_t mo; ok &= wrtc_dmsg_read_end(body, nc, &mo) == WRTC_OK && mo == 7; }
        if (type == WRTC_DMSG_CONFIRM) { uint32_t rec; ok &= wrtc_dmsg_read_confirm(body, nc, &rec) == WRTC_OK && rec == 0xA0B0C0D0u; }
        equal += ok;
        vistas++;
        pos += (size_t)u;
    }
    free(large);
    T_ASSERT(r, vistas == 8 && equal == 8, "messages read %d, identical %d (expected 8)", vistas, equal);
}

void test_direct_messages_malformed(TestResult* r)
{
    /* tipo desconhecido, reservado diferente de zero, versao nova, mais fluxos que o limite,
     * indice fora de ordem, sobra no fim e corpo curto sao recusados; 20 000 corpos sorteados
     * nao quebram a leitura */
    uint8_t b[4096], c[4096];
    t_start(r);
    WrtcDirectHello o, o2;
    WrtcDirectSessionMsg s, s2;
    hello_example(&o);
    session_example(&s);
    int n = wrtc_dmsg_ready(b, sizeof b);
    b[0] = 0;
    T_ASSERT(r, wrtc_dmsg_next(b, (size_t)n, NULL, NULL, NULL) == WRTC_ERROR_FORMAT, "type 0");
    b[0] = 8;
    T_ASSERT(r, wrtc_dmsg_next(b, (size_t)n, NULL, NULL, NULL) == WRTC_ERROR_FORMAT, "type 8");
    b[0] = WRTC_DMSG_READY; b[1] = 1;
    T_ASSERT(r, wrtc_dmsg_next(b, (size_t)n, NULL, NULL, NULL) == WRTC_ERROR_FORMAT, "reserved 1");
    n = wrtc_dmsg_hello(&o, b, sizeof b);
    b[4] = 2;
    T_ASSERT(r, wrtc_dmsg_read_hello(b + 4, (size_t)n - 4, &o2) == WRTC_ERROR_SUPPORT, "version 2");
    b[4] = 1; b[13] = 17;
    T_ASSERT(r, wrtc_dmsg_read_hello(b + 4, (size_t)n - 4, &o2) == WRTC_ERROR_SUPPORT, "17 flows requested");
    b[13] = 3;
    T_ASSERT(r, wrtc_dmsg_read_hello(b + 4, (size_t)n - 5, &o2) < 0, "HELLO cut");
    memcpy(c, b + 4, (size_t)n - 4); c[n - 4] = 0;
    T_ASSERT(r, wrtc_dmsg_read_hello(c, (size_t)n - 3, &o2) == WRTC_ERROR_FORMAT, "HELLO with leftover at the end");
    s.flows[3].idx = 9;
    n = wrtc_dmsg_session(&s, b, sizeof b);
    T_ASSERT(r, wrtc_dmsg_read_session(b + 4, (size_t)n - 4, &s2) == WRTC_ERROR_FORMAT, "flow with index out of order");
    session_example(&s);
    s.flows[2].ssrc = 0;
    n = wrtc_dmsg_session(&s, b, sizeof b);
    T_ASSERT(r, wrtc_dmsg_read_session(b + 4, (size_t)n - 4, &s2) == WRTC_ERROR_FORMAT, "flow with SSRC 0");
    session_example(&s);
    n = wrtc_dmsg_session(&s, b, sizeof b);
    uint32_t luck = 3;
    for (int i = 0; i < 20000; i++)
    {
        memcpy(c, b + 4, (size_t)n - 4);
        size_t nc = (size_t)n - 4;
        luck = luck * 1103515245u + 12345u;
        if (luck & 1) nc = (luck >> 8) % nc;
        for (int k = 0; k < 3; k++) { luck = luck * 1103515245u + 12345u; c[(luck >> 8) % ((size_t)n - 4)] ^= (uint8_t)(luck >> 20); }
        wrtc_dmsg_read_session(c, nc, &s2);
        wrtc_dmsg_read_hello(c, nc, &o2);
        uint8_t type; const uint8_t* body; size_t ncc;
        wrtc_dmsg_next(c, nc, &type, &body, &ncc);
    }
}

/* Passa bytes de um TLS para o outro ate nao haver mais o que passar. 'pedaco' = bytes por vez. */
static int pump(WrtcTls* a, WrtcTls* b, size_t chunk_at)
{
    uint8_t buf[16384];
    int moved = 1, failed = 0;
    while (moved)
    {
        moved = 0;
        for (int side = 0; side < 2; side++)
        {
            WrtcTls* from = side ? b : a;
            WrtcTls* to = side ? a : b;
            int n;
            while ((n = wrtc_tls_drain(from, buf, sizeof buf)) > 0)
            {
                moved = 1;
                for (size_t k = 0; k < (size_t)n; k += chunk_at)
                    if (wrtc_tls_feed(to, buf + k, (size_t)n - k < chunk_at ? (size_t)n - k : chunk_at) != WRTC_OK) failed = 1;
            }
        }
    }
    return failed;
}

void test_direct_tls_fingerprint(TestResult* r)
{
    /* TLS 1.3 com a impressao certa: handshake (inclusive com os bytes chegando de 1 em 1),
     * texto nos dois sentidos, close_notify visto do outro lado. Com a impressao errada o cliente
     * recusa o servidor e diz por que; impressao malformada nem cria. */
    uint8_t txt[256];
    t_start(r);
    WrtcCertificate* cert = wrtc_certificate_generate();
    T_ASSERT(r, cert != NULL, "certificado");
    for (int mode = 0; mode < 2; mode++)
    {
        WrtcTls* sv = wrtc_tls_server(cert);
        WrtcTls* cl = wrtc_tls_client(wrtc_certificate_fingerprint(cert));
        T_ASSERT(r, sv && cl, "create");
        int failed = pump(cl, sv, mode ? 1 : 16384);
        T_ASSERT(r, !failed && wrtc_tls_state(cl) == WRTC_TLS_READY && wrtc_tls_state(sv) == WRTC_TLS_READY,
                 "handshake (chunks of %d): client %d server %d (%s)", mode ? 1 : 16384, wrtc_tls_state(cl), wrtc_tls_state(sv), wrtc_tls_reason(cl));
        T_ASSERT(r, strcmp(wrtc_tls_version(cl), "TLSv1.3") == 0, "version %s", wrtc_tls_version(cl));
        T_ASSERT(r, wrtc_tls_write(cl, "client says hi", 14) == WRTC_OK && wrtc_tls_write(sv, "server says hi!", 15) == WRTC_OK, "escrever");
        pump(cl, sv, mode ? 7 : 16384);
        int a = wrtc_tls_read(sv, txt, sizeof txt);
        T_ASSERT(r, a == 14 && !memcmp(txt, "client says hi", 14), "the server read %d", a);
        int b = wrtc_tls_read(cl, txt, sizeof txt);
        T_ASSERT(r, b == 15 && !memcmp(txt, "server says hi!", 15), "the client read %d", b);
        T_ASSERT(r, wrtc_tls_read(cl, txt, sizeof txt) == 0, "nothing more: 0");
        wrtc_tls_close(cl);
        pump(cl, sv, 16384);
        T_ASSERT(r, wrtc_tls_read(sv, txt, sizeof txt) == WRTC_ERROR_CLOSED, "the server should see the close_notify");
        wrtc_tls_destroy(cl);
        wrtc_tls_destroy(sv);
    }
    WrtcCertificate* other = wrtc_certificate_generate();
    WrtcTls* sv = wrtc_tls_server(cert);
    WrtcTls* cl = wrtc_tls_client(wrtc_certificate_fingerprint(other));
    T_ASSERT(r, sv && cl && other, "create");
    pump(cl, sv, 16384);
    int recusou = wrtc_tls_state(cl) == WRTC_TLS_FAILED && strstr(wrtc_tls_reason(cl), "fingerprint") != NULL;
    int server_not_ready = wrtc_tls_state(sv) != WRTC_TLS_READY || wrtc_tls_read(sv, txt, sizeof txt) < 0;
    char reason[160];
    snprintf(reason, sizeof reason, "%s", wrtc_tls_reason(cl));
    T_ASSERT(r, wrtc_tls_write(cl, "x", 1) == WRTC_ERROR_STATE, "writing without a handshake is a state error");
    wrtc_tls_destroy(cl);
    wrtc_tls_destroy(sv);
    T_ASSERT(r, wrtc_tls_client("AB:CD") == NULL && wrtc_tls_client(NULL) == NULL, "a malformed fingerprint does not create");
    wrtc_certificate_destroy(other);
    wrtc_certificate_destroy(cert);
    T_ASSERT(r, recusou, "wrong fingerprint: the client should refuse and say why (%s)", reason);
    T_ASSERT(r, server_not_ready, "wrong fingerprint: the server should not end up with a useful channel");
}
