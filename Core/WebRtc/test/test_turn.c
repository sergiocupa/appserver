//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Turn (etapa 2.3): cliente TURN (RFC 8656) contra o servidor minimo dos testes
//  (test_turn_server.c), em memoria com relogio virtual e tambem sobre UDP real em loopback.
//
//  Em memoria: a "rede" e o laco bombeia(), que leva os datagramas do cliente ao servidor e do
//  servidor ao cliente ou ao par, e pode perder datagramas de proposito. O relogio e virtual,
//  entao uma hora de renovacoes roda em milissegundos.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_turn_server.h"
#include "test_util.h"
#include "turn/wrtc_turn.h"
#include "stun/wrtc_stun.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEG    1000000ULL
#define MS     1000ULL
#define LOGMAX 32

static const char* REALM   = "example.org";
static const char* USER = "ana";
static const char* PASSWORD   = "segredo";

typedef struct Network
{
    ServTurn*        s;
    WrtcTurnClient* c;
    WrtcAddress     ec, es, er, ep, ep2;      /* cliente, servidor, relay, par, segundo par */
    uint64_t         now;
    int              lose_successes;           /* descarta as proximas N respostas de sucesso ao cliente */
    int              ev[8];                    /* eventos do cliente, por tipo */
    int              ult_code;
    WrtcAddress     ult_par;
    uint8_t          ult_data[1600];
    size_t           n_ult;
    int              refused_count;                /* wrtc_turn_receive devolveu erro */
    /* o que chegou aos pares pelo relay */
    int              par_n;
    WrtcAddress     par_destination;
    uint8_t          par_data[1600];
    size_t           par_tam;
    /* tudo o que o cliente mandou ao servidor */
    int              n_log;
    int              log_n[LOGMAX];
    uint8_t          log[LOGMAX][1400];
} Network;

static void register_counter(Network* x, const WrtcTurnEvent* ev)
{
    if ((int)ev->type >= 0 && (int)ev->type < 8) x->ev[ev->type]++;
    x->ult_code = ev->code;
    x->ult_par = ev->par;
    if (ev->type == WRTC_TURN_EV_DATA && ev->n <= sizeof x->ult_data)
    {
        memcpy(x->ult_data, ev->data, ev->n);
        x->n_ult = ev->n;
    }
}

static int is_success(const uint8_t* d, int n)
{
    WrtcStunMsg m;
    return wrtc_stun_read(&m, d, (size_t)n) == WRTC_OK && m.cls == WRTC_STUN_SUCCESS;
}

/* Leva tudo o que esta pendente ate a rede ficar quieta (sem avancar o relogio). */
static void pump(Network* x)
{
    uint8_t buf[1600];
    WrtcAddress d;
    int pc, n;
    for (int run_loop = 0; run_loop < 64; run_loop++)
    {
        int touched = 0;
        wrtc_turn_tick(x->c, x->now);
        while ((n = wrtc_turn_next_send(x->c, buf, sizeof buf)) > 0)
        {
            if (x->n_log < LOGMAX && n <= (int)sizeof x->log[0]) { memcpy(x->log[x->n_log], buf, (size_t)n); x->log_n[x->n_log++] = n; }
            serv_turn_of_client(x->s, &x->ec, buf, (size_t)n, x->now);
            touched = 1;
        }
        while ((n = serv_turn_output(x->s, &d, &pc, buf, sizeof buf)) > 0)
        {
            touched = 1;
            if (!pc)
            {
                x->par_n++;
                x->par_destination = d;
                memcpy(x->par_data, buf, (size_t)n);
                x->par_tam = (size_t)n;
                continue;
            }
            if (x->lose_successes > 0 && is_success(buf, n)) { x->lose_successes--; continue; }
            WrtcTurnEvent ev;
            if (wrtc_turn_receive(x->c, buf, (size_t)n, x->now, &ev) != WRTC_OK) { x->refused_count++; continue; }
            register_counter(x, &ev);
        }
        if (!touched) break;
    }
}

/* Avanca o relogio virtual ate 'fim', parando em cada prazo do cliente. */
static void advance_ate(Network* x, uint64_t end)
{
    while (x->now < end)
    {
        uint64_t p = wrtc_turn_deadline(x->c);
        uint64_t next = p < end ? p : end;
        if (next <= x->now) next = x->now + MS;
        x->now = next;
        pump(x);
    }
}

/* O cliente manda 'dados' ao par pelo relay; devolve o codigo do wrtc_turn_send. */
static int client_send(Network* x, const WrtcAddress* par, const char* data)
{
    uint8_t buf[1600];
    int n = wrtc_turn_send(x->c, par, data, strlen(data), buf, sizeof buf);
    if (n <= 0) return n;
    if (x->n_log < LOGMAX && n <= (int)sizeof x->log[0]) { memcpy(x->log[x->n_log], buf, (size_t)n); x->log_n[x->n_log++] = n; }
    serv_turn_of_client(x->s, &x->ec, buf, (size_t)n, x->now);
    pump(x);
    return n;
}

static void par_send(Network* x, const WrtcAddress* par, const char* data)
{
    serv_turn_of_par(x->s, par, (const uint8_t*)data, strlen(data), x->now);
    pump(x);
}

static int data_are(const Network* x, const char* expected)
{
    return x->n_ult == strlen(expected) && memcmp(x->ult_data, expected, x->n_ult) == 0;
}

static int par_received(const Network* x, const char* expected)
{
    return x->par_tam == strlen(expected) && memcmp(x->par_data, expected, x->par_tam) == 0;
}

typedef void (*BodyTurn)(TestResult* r, Network* x);

/* Monta a rede (enderecos de documentacao do RFC 5737), roda o corpo e desmonta sempre. */
static void with_network(TestResult* r, const char* password, BodyTurn body)
{
    t_start(r);
    Network* x = (Network*)calloc(1, sizeof(Network));
    T_ASSERT(r, x != NULL, "out of memory for the test network");
    wrtc_address_from_text(&x->ec, "192.0.2.10", 50000);
    wrtc_address_from_text(&x->es, "198.51.100.1", 3478);
    wrtc_address_from_text(&x->er, "198.51.100.1", 49152);
    wrtc_address_from_text(&x->ep, "203.0.113.7", 60000);
    wrtc_address_from_text(&x->ep2, "203.0.113.9", 61000);
    x->s = serv_turn_create(&x->es, &x->er, REALM, USER, PASSWORD);
    x->c = wrtc_turn_create(&x->es, USER, password);
    x->now = 1 * SEG;
    if (x->s && x->c) body(r, x);
    else t_failf(r, __FILE__, __LINE__, "failed to create server/client");
    wrtc_turn_destroy(x->c);
    serv_turn_destroy(x->s);
    free(x);
}

/* Aloca e confere o basico; devolve 1 se ficou ALOCADO. */
static int alloc(Network* x)
{
    if (wrtc_turn_alloc(x->c, x->now) != WRTC_OK) return 0;
    pump(x);
    return wrtc_turn_state(x->c) == WRTC_TURN_ALLOCATED;
}

/* ------------------------------------------------------------------ ChannelData */

void test_turn_channeldata_format(TestResult* r)
{
    uint8_t b[64];
    const uint8_t* d;
    size_t n;
    uint16_t channel;
    t_start(r);
    int t = wrtc_turn_channeldata_write(0x4000, "hello", 5, b, sizeof b);
    T_ASSERT(r, t == 12, "4 of header + 5 of data + 3 of padding = 12, got %d", t);
    static const uint8_t expected[12] = { 0x40, 0x00, 0x00, 0x05, 'h', 'e', 'l', 'l', 'o', 0, 0, 0 };
    T_ASSERT(r, memcmp(b, expected, 12) == 0, "ChannelData bytes (channel, size without padding, data, zeros)");
    T_ASSERT(r, wrtc_turn_is_channeldata(b, 12), "0x40 is ChannelData");
    T_ASSERT(r, wrtc_turn_channeldata_read(b, 12, &channel, &d, &n) == WRTC_OK && channel == 0x4000 && n == 5 && d == b + 4, "reads back");
    T_ASSERT(r, wrtc_turn_channeldata_read(b, 9, &channel, &d, &n) == WRTC_OK && n == 5, "over UDP the padding may be missing");
    T_ASSERT(r, wrtc_turn_channeldata_read(b, 8, &channel, &d, &n) == WRTC_ERROR_FORMAT, "a size larger than the datagram is refused");
    T_ASSERT(r, wrtc_turn_channeldata_write(0x7FFF, "", 0, b, sizeof b) == 4 && b[0] == 0x7F && b[1] == 0xFF, "maximum channel, without data");
    T_ASSERT(r, wrtc_turn_channeldata_write(0x3FFF, "x", 1, b, sizeof b) == WRTC_ERROR_ARGUMENT, "channel below the range");
    T_ASSERT(r, wrtc_turn_channeldata_write(0x8000, "x", 1, b, sizeof b) == WRTC_ERROR_ARGUMENT, "channel above the range");
    T_ASSERT(r, wrtc_turn_channeldata_write(0x4000, "hello", 5, b, 11) == WRTC_ERROR_SHORT, "does not fit");
    /* separacao pelo primeiro byte (RFC 7983): STUN 0-3, DTLS 20-63, ChannelData 64-79, RTP 128-191 */
    uint8_t v[4] = { 0 };
    for (int p = 0; p < 256; p++)
    {
        v[0] = (uint8_t)p;
        int is = wrtc_turn_is_channeldata(v, 4);
        if (is != (p >= 0x40 && p <= 0x7F)) T_ASSERT(r, 0, "first byte %d classified wrong", p);
    }
    T_ASSERT(r, !wrtc_turn_is_channeldata(b, 3), "less than 4 bytes is not ChannelData");
}

/* ------------------------------------------------------------------ mensagens */

static void body_messages(TestResult* r, Network* x)
{
    WrtcStunMsg m;
    uint16_t n;
    const uint8_t* v;
    char txt[300];
    uint8_t key[16];
    WrtcAddress e;

    T_ASSERT(r, alloc(x), "alocar");
    T_ASSERT(r, x->n_log == 2, "Allocate without credential + Allocate with credential; went %d", x->n_log);

    /* 1o Allocate: sem credencial, REQUESTED-TRANSPORT = UDP (17) */
    T_ASSERT(r, wrtc_stun_read(&m, x->log[0], (size_t)x->log_n[0]) == WRTC_OK, "1st Allocate reads");
    T_ASSERT(r, m.metodo == WRTC_STUN_ALLOCATE && m.cls == WRTC_STUN_REQUEST, "Allocate request");
    v = wrtc_stun_value(&m, WRTC_STUN_A_REQUESTED_TRANSPORT, &n);
    T_ASSERT(r, v && n == 4 && v[0] == 17 && v[1] == 0 && v[2] == 0 && v[3] == 0, "REQUESTED-TRANSPORT 17 + RFFU zerado");
    T_ASSERT(r, !wrtc_stun_has(&m, WRTC_STUN_A_USERNAME) && m.pos_integrity < 0, "without credential before the challenge");
    T_ASSERT(r, m.has_fingerprint, "with FINGERPRINT");
    uint8_t tid1[12];
    memcpy(tid1, m.tid, 12);

    /* 2o Allocate: USERNAME, REALM, NONCE do desafio, MI com a chave MD5(usuario:realm:senha) */
    T_ASSERT(r, wrtc_stun_read(&m, x->log[1], (size_t)x->log_n[1]) == WRTC_OK, "2nd Allocate reads");
    T_ASSERT(r, memcmp(m.tid, tid1, 12) != 0, "new transaction (new id) after the 401");
    T_ASSERT(r, wrtc_stun_text(&m, WRTC_STUN_A_USERNAME, txt, sizeof txt) == WRTC_OK && strcmp(txt, USER) == 0, "USERNAME");
    T_ASSERT(r, wrtc_stun_text(&m, WRTC_STUN_A_REALM, txt, sizeof txt) == WRTC_OK && strcmp(txt, REALM) == 0, "challenge REALM");
    T_ASSERT(r, wrtc_stun_text(&m, WRTC_STUN_A_NONCE, txt, sizeof txt) == WRTC_OK && strncmp(txt, "nonce-test-", 11) == 0, "challenge NONCE");
    T_ASSERT(r, wrtc_stun_long_term_key(USER, REALM, PASSWORD, key) == WRTC_OK, "key");
    T_ASSERT(r, wrtc_stun_check_integrity(&m, key, 16) == WRTC_OK, "MESSAGE-INTEGRITY with the long-term key");
    T_ASSERT(r, wrtc_stun_has(&m, WRTC_STUN_A_REQUESTED_TRANSPORT) && m.has_fingerprint, "repeats REQUESTED-TRANSPORT, with FINGERPRINT");

    /* enderecos aprendidos */
    T_ASSERT(r, wrtc_turn_relayed_address(x->c, &e) == WRTC_OK && wrtc_address_equal(&e, &x->er), "relay address");
    T_ASSERT(r, wrtc_turn_mapped_address(x->c, &e) == WRTC_OK && wrtc_address_equal(&e, &x->ec), "endereco mapeado (reflexivo)");
    T_ASSERT(r, x->ev[WRTC_TURN_EV_ALLOCATED] == 1, "one ALLOCATED event");

    /* CreatePermission */
    T_ASSERT(r, wrtc_turn_allow(x->c, &x->ep, x->now) == WRTC_OK, "permite");
    pump(x);
    T_ASSERT(r, x->n_log == 3 && wrtc_stun_read(&m, x->log[2], (size_t)x->log_n[2]) == WRTC_OK, "CreatePermission sent");
    T_ASSERT(r, m.metodo == WRTC_STUN_CREATE_PERMISSION && m.cls == WRTC_STUN_REQUEST, "CreatePermission method");
    T_ASSERT(r, wrtc_stun_address(&m, WRTC_STUN_A_XOR_PEER_ADDRESS, &e) == WRTC_OK && wrtc_address_equal(&e, &x->ep), "XOR-PEER-ADDRESS");
    T_ASSERT(r, wrtc_stun_check_integrity(&m, key, 16) == WRTC_OK, "CreatePermission authenticated");
    T_ASSERT(r, x->ev[WRTC_TURN_EV_PERMISSION] == 1 && wrtc_address_equal(&x->ult_par, &x->ep), "peer PERMISSION event");

    /* Send indication: sem integridade, XOR-PEER + DATA */
    T_ASSERT(r, client_send(x, &x->ep, "hi peer") > 0, "sends without a channel");
    T_ASSERT(r, wrtc_stun_read(&m, x->log[3], (size_t)x->log_n[3]) == WRTC_OK, "Send reads");
    T_ASSERT(r, m.metodo == WRTC_STUN_SEND && m.cls == WRTC_STUN_INDICATION && m.pos_integrity < 0, "Send indication without MI");
    v = wrtc_stun_value(&m, WRTC_STUN_A_DATA, &n);
    T_ASSERT(r, v && n == 7 && memcmp(v, "hi peer", 7) == 0, "DATA");
    T_ASSERT(r, par_received(x, "hi peer") && wrtc_address_equal(&x->par_destination, &x->ep), "the peer received through the relay");

    /* ChannelBind */
    T_ASSERT(r, wrtc_turn_channel(x->c, &x->ep, x->now) == WRTC_OK, "channel");
    pump(x);
    T_ASSERT(r, wrtc_stun_read(&m, x->log[4], (size_t)x->log_n[4]) == WRTC_OK, "ChannelBind reads");
    T_ASSERT(r, m.metodo == WRTC_STUN_CHANNEL_BIND, "ChannelBind method");
    v = wrtc_stun_value(&m, WRTC_STUN_A_CHANNEL_NUMBER, &n);
    T_ASSERT(r, v && n == 4 && v[0] == 0x40 && v[1] == 0x00 && v[2] == 0 && v[3] == 0, "CHANNEL-NUMBER 0x4000 + RFFU");
    T_ASSERT(r, wrtc_stun_address(&m, WRTC_STUN_A_XOR_PEER_ADDRESS, &e) == WRTC_OK && wrtc_address_equal(&e, &x->ep), "XOR-PEER-ADDRESS");
    T_ASSERT(r, x->ev[WRTC_TURN_EV_CHANNEL] == 1 && wrtc_turn_has_channel(x->c, &x->ep), "CHANNEL event");

    /* com canal, o envio vira ChannelData */
    T_ASSERT(r, client_send(x, &x->ep, "hello") == 12, "12-byte ChannelData");
    T_ASSERT(r, x->log[5][0] == 0x40 && x->log[5][1] == 0x00 && x->log[5][2] == 0 && x->log[5][3] == 5, "ChannelData header");
    T_ASSERT(r, par_received(x, "hello"), "the peer received through the channel");

    /* libera: Refresh com LIFETIME 0 */
    T_ASSERT(r, wrtc_turn_free(x->c, x->now) == WRTC_OK, "release");
    pump(x);
    T_ASSERT(r, wrtc_stun_read(&m, x->log[6], (size_t)x->log_n[6]) == WRTC_OK && m.metodo == WRTC_STUN_REFRESH, "Refresh");
    uint32_t life = 99;
    T_ASSERT(r, wrtc_stun_u32(&m, WRTC_STUN_A_LIFETIME, &life) == WRTC_OK && life == 0, "LIFETIME 0");
    T_ASSERT(r, wrtc_turn_state(x->c) == WRTC_TURN_RELEASED && x->ev[WRTC_TURN_EV_RELEASED] == 1, "LIBERADO");
    T_ASSERT(r, !serv_turn_allocated(x->s, x->now) && serv_turn_counters(x->s)->releases == 1, "the server undid the allocation");
}

void test_turn_messages_field_a_field(TestResult* r) { with_network(r, PASSWORD, body_messages); }

/* ------------------------------------------------------------------ alocacao */

static void body_alloc(TestResult* r, Network* x)
{
    T_ASSERT(r, wrtc_turn_state(x->c) == WRTC_TURN_INITIAL, "starts INITIAL");
    T_ASSERT(r, wrtc_turn_allow(x->c, &x->ep, x->now) == WRTC_ERROR_STATE, "permission before allocating is refused");
    T_ASSERT(r, alloc(x), "ALOCADO");
    const ServTurnCounters* ct = serv_turn_counters(x->s);
    T_ASSERT(r, ct->challenges_401 == 1 && ct->allocations == 1 && ct->refusals_401 == 0, "one challenge, one allocation (401=%d alloc=%d)", ct->challenges_401, ct->allocations);
    T_ASSERT(r, x->ev[WRTC_TURN_EV_ALLOCATED] == 1 && x->ev[WRTC_TURN_EV_FAILURE] == 0, "ALLOCATED event");
    T_ASSERT(r, wrtc_turn_alloc(x->c, x->now) == WRTC_ERROR_STATE, "allocating again while allocated is refused");
    T_ASSERT(r, wrtc_turn_deadline(x->c) == x->now + 540 * SEG, "the next deadline is the Refresh, 60 s before the 600 s lifetime");
    T_ASSERT(r, wrtc_turn_next_send(x->c, x->ult_data, sizeof x->ult_data) == 0, "nothing pending");
}

void test_turn_alloc_with_challenge_401(TestResult* r) { with_network(r, PASSWORD, body_alloc); }

/* ------------------------------------------------------------------ dados */

static void body_data(TestResult* r, Network* x)
{
    const ServTurnCounters* ct = serv_turn_counters(x->s);
    T_ASSERT(r, alloc(x), "ALOCADO");

    /* sem permissao: o cliente recusa enviar e o servidor descarta o que vem do par */
    T_ASSERT(r, client_send(x, &x->ep, "cedo") == WRTC_ERROR_STATE, "sending without permission is refused on the client");
    par_send(x, &x->ep, "intruso");
    T_ASSERT(r, ct->dropped_without_permission == 1 && x->ev[WRTC_TURN_EV_DATA] == 0, "a peer without permission is dropped at the relay");

    /* permissao: Send/Data indication */
    T_ASSERT(r, wrtc_turn_allow(x->c, &x->ep, x->now) == WRTC_OK, "permite");
    pump(x);
    T_ASSERT(r, wrtc_turn_has_permission(x->c, &x->ep), "permissao instalada");
    T_ASSERT(r, client_send(x, &x->ep, "outbound by Send") > 0 && par_received(x, "outbound by Send"), "client -> peer (Send indication)");
    par_send(x, &x->ep, "inbound by Data");
    T_ASSERT(r, x->ev[WRTC_TURN_EV_DATA] == 1 && data_are(x, "inbound by Data") && wrtc_address_equal(&x->ult_par, &x->ep), "peer -> client (Data indication)");
    T_ASSERT(r, ct->send_ind == 1 && ct->to_client_data == 1, "contadores Send/Data");

    /* a permissao e por IP: outra porta do mesmo IP passa */
    WrtcAddress other_port = x->ep;
    other_port.port = 60001;
    par_send(x, &other_port, "mesmo ip");
    T_ASSERT(r, x->ev[WRTC_TURN_EV_DATA] == 2 && wrtc_address_equal(&x->ult_par, &other_port), "the permission holds for the IP (RFC 8656 9)");

    /* outro par continua de fora */
    par_send(x, &x->ep2, "from outside");
    T_ASSERT(r, x->ev[WRTC_TURN_EV_DATA] == 2 && ct->dropped_without_permission == 2, "a second peer without permission is still dropped");

    /* canal: ChannelData nos dois sentidos */
    T_ASSERT(r, wrtc_turn_channel(x->c, &x->ep, x->now) == WRTC_OK, "channel");
    pump(x);
    T_ASSERT(r, wrtc_turn_has_channel(x->c, &x->ep) && serv_turn_channel_of(x->s, &x->ep, x->now) == 0x4000, "channel 0x4000 on both sides");
    T_ASSERT(r, client_send(x, &x->ep, "outbound channel") == 4 + 16 && par_received(x, "outbound channel"), "client -> peer (ChannelData)");
    par_send(x, &x->ep, "inbound by channel");
    T_ASSERT(r, x->ev[WRTC_TURN_EV_DATA] == 3 && data_are(x, "inbound by channel") && wrtc_address_equal(&x->ult_par, &x->ep), "peer -> client (ChannelData)");
    T_ASSERT(r, ct->channeldata_of_client == 1 && ct->to_client_channel == 1, "contadores ChannelData");

    /* segundo canal ganha o numero seguinte */
    T_ASSERT(r, wrtc_turn_allow(x->c, &x->ep2, x->now) == WRTC_OK && wrtc_turn_channel(x->c, &x->ep2, x->now) == WRTC_OK, "segundo par");
    pump(x);
    T_ASSERT(r, serv_turn_channel_of(x->s, &x->ep2, x->now) == 0x4001, "second channel 0x4001");
    par_send(x, &x->ep2, "from the second");
    T_ASSERT(r, data_are(x, "from the second") && wrtc_address_equal(&x->ult_par, &x->ep2), "second peer data through its channel");

    /* 1200 bytes (tamanho tipico de pacote de midia) */
    char large[1201];
    for (int i = 0; i < 1200; i++) large[i] = (char)('a' + i % 26);
    large[1200] = '\0';
    T_ASSERT(r, client_send(x, &x->ep, large) == 1204 && par_received(x, large), "1200 B by channel");
    par_send(x, &x->ep, large);
    T_ASSERT(r, data_are(x, large), "1200 B back");
    T_ASSERT(r, x->refused_count == 0, "no server datagram refused by the client");
}

void test_turn_permission_channel_e_data(TestResult* r) { with_network(r, PASSWORD, body_data); }

/* ------------------------------------------------------------------ renovacao */

static void body_renew(TestResult* r, Network* x)
{
    const ServTurnCounters* ct = serv_turn_counters(x->s);
    serv_turn_nonce_life(x->s, 600);                     /* como o coturn: nonce vence a cada 10 min */
    T_ASSERT(r, alloc(x), "ALOCADO");
    T_ASSERT(r, wrtc_turn_allow(x->c, &x->ep2, x->now) == WRTC_OK, "permission without channel (ep2)");
    T_ASSERT(r, wrtc_turn_channel(x->c, &x->ep, x->now) == WRTC_OK, "channel (ep)");
    pump(x);
    T_ASSERT(r, wrtc_turn_has_permission(x->c, &x->ep2) && wrtc_turn_has_channel(x->c, &x->ep), "instalados");

    uint64_t start = x->now;
    advance_ate(x, start + 3600 * SEG);                  /* uma hora de relogio virtual */

    T_ASSERT(r, wrtc_turn_state(x->c) == WRTC_TURN_ALLOCATED, "stays ALLOCATED after 1 h (state %d, code %d)", (int)wrtc_turn_state(x->c), wrtc_turn_error_code(x->c));
    T_ASSERT(r, serv_turn_allocated(x->s, x->now), "the server kept the allocation");
    T_ASSERT(r, ct->expired_allocation == 0 && ct->expired_permission == 0 && ct->expired_channel == 0,
             "nothing expired on the server (alloc %d, perm %d, channel %d)", ct->expired_allocation, ct->expired_permission, ct->expired_channel);
    /* 3600 / 540 = 6,7 Refresh; permissao a cada 240 s (15 por par); canal a cada 540 s */
    T_ASSERT(r, ct->refreshes >= 6 && ct->refreshes <= 7, "Refresh on schedule: %d", ct->refreshes);
    T_ASSERT(r, ct->permissions >= 15 && ct->permissions <= 34, "CreatePermission on schedule: %d", ct->permissions);
    T_ASSERT(r, ct->channels >= 7 && ct->channels <= 8, "ChannelBind on schedule: %d (with the first)", ct->channels);
    T_ASSERT(r, ct->nonce_438 >= 5, "the nonce expired and was redone without intervention: %d times", ct->nonce_438);
    T_ASSERT(r, ct->refusals_401 == 0 && ct->errors_others == 0, "no refusal (401=%d others=%d)", ct->refusals_401, ct->errors_others);
    T_ASSERT(r, x->ev[WRTC_TURN_EV_FAILURE] == 0, "no failure");

    par_send(x, &x->ep, "still by channel");
    T_ASSERT(r, data_are(x, "still by channel"), "channel active after 1 h");
    par_send(x, &x->ep2, "still permitted");
    T_ASSERT(r, data_are(x, "still permitted"), "permission active after 1 h");

    /* prova inversa: sem tique por 301 s, a permissao vence no servidor e o dado e descartado */
    int before = ct->dropped_without_permission;
    x->now += 301 * SEG;
    serv_turn_of_par(x->s, &x->ep2, (const uint8_t*)"later", 5, x->now);
    T_ASSERT(r, ct->dropped_without_permission == before + 1 && ct->expired_permission >= 1, "without renewal the permission expires (proof that the renewal is what held)");
}

void test_turn_renew_before_of_expire(TestResult* r) { with_network(r, PASSWORD, body_renew); }

/* ------------------------------------------------------------------ nonce */

static void body_nonce(TestResult* r, Network* x)
{
    const ServTurnCounters* ct = serv_turn_counters(x->s);
    T_ASSERT(r, alloc(x), "ALOCADO");
    serv_turn_expires_nonce(x->s);
    T_ASSERT(r, wrtc_turn_allow(x->c, &x->ep, x->now) == WRTC_OK, "permite");
    pump(x);
    T_ASSERT(r, ct->nonce_438 == 1 && x->ev[WRTC_TURN_EV_PERMISSION] == 1, "438 and redone with the new nonce (438=%d)", ct->nonce_438);
    T_ASSERT(r, x->ev[WRTC_TURN_EV_FAILURE] == 0, "no failure");
    serv_turn_expires_nonce(x->s);
    T_ASSERT(r, wrtc_turn_free(x->c, x->now) == WRTC_OK, "release");
    pump(x);
    T_ASSERT(r, ct->nonce_438 == 2 && wrtc_turn_state(x->c) == WRTC_TURN_RELEASED && ct->releases == 1, "Refresh also goes through 438");
}

void test_turn_nonce_expired_recovers(TestResult* r) { with_network(r, PASSWORD, body_nonce); }

/* ------------------------------------------------------------------ senha errada */

static void body_password(TestResult* r, Network* x)
{
    const ServTurnCounters* ct = serv_turn_counters(x->s);
    T_ASSERT(r, !alloc(x), "does not allocate with the wrong password");
    T_ASSERT(r, wrtc_turn_state(x->c) == WRTC_TURN_FAILED && wrtc_turn_error_code(x->c) == 401, "FAILED with 401 (code %d)", wrtc_turn_error_code(x->c));
    T_ASSERT(r, x->ev[WRTC_TURN_EV_FAILURE] == 1 && x->ult_code == 401, "401 FAILURE event");
    T_ASSERT(r, ct->challenges_401 == 1 && ct->refusals_401 == 1 && ct->allocations == 0, "one challenge and one refusal, without insisting");
    int requests = ct->requests;
    advance_ate(x, x->now + 60 * SEG);
    T_ASSERT(r, ct->requests == requests && wrtc_turn_deadline(x->c) == UINT64_MAX, "stopped: nothing more sent and no deadline");
}

void test_turn_password_wrong_failure(TestResult* r) { with_network(r, "errada", body_password); }

/* ------------------------------------------------------------------ sem resposta */

void test_turn_without_response_give_up(TestResult* r)
{
    WrtcAddress es;
    uint8_t buf[1400];
    uint64_t sends[12];
    uint8_t tid[12];
    int k = 0, same_tid = 1;
    t_start(r);
    wrtc_address_from_text(&es, "198.51.100.1", 3478);
    WrtcTurnClient* c = wrtc_turn_create(&es, USER, PASSWORD);
    T_ASSERT(r, c != NULL, "cria");
    const uint64_t t0 = 5 * SEG;
    wrtc_turn_alloc(c, t0);
    uint64_t now = t0;
    for (int run_loop = 0; run_loop < 50 && wrtc_turn_state(c) == WRTC_TURN_ALLOCATING; run_loop++)
    {
        int n;
        wrtc_turn_tick(c, now);
        while ((n = wrtc_turn_next_send(c, buf, sizeof buf)) > 0)
        {
            WrtcStunMsg m;
            if (k < 12) sends[k] = now - t0;
            if (wrtc_stun_read(&m, buf, (size_t)n) == WRTC_OK)
            {
                if (k == 0) memcpy(tid, m.tid, 12);
                else if (memcmp(tid, m.tid, 12) != 0) same_tid = 0;
            }
            k++;
        }
        if (wrtc_turn_state(c) != WRTC_TURN_ALLOCATING) break;
        uint64_t p = wrtc_turn_deadline(c);
        if (p == t0 + 39500 * MS)
        {
            wrtc_turn_tick(c, p - 1);
            if (wrtc_turn_state(c) != WRTC_TURN_ALLOCATING) { k = -100; break; }
        }
        now = p;
    }
    WrtcTurnState est = wrtc_turn_state(c);
    int cod = wrtc_turn_error_code(c);
    uint64_t deadline = wrtc_turn_deadline(c);
    wrtc_turn_destroy(c);
    T_ASSERT(r, k != -100, "gave up before 39.5 s");
    T_ASSERT(r, k == 7, "7 envios (Rc = 7), foram %d", k);
    static const uint64_t expected[7] = { 0, 500, 1500, 3500, 7500, 15500, 31500 };
    for (int i = 0; i < 7; i++)
        T_ASSERT(r, sends[i] == expected[i] * MS, "send %d at %llu ms, expected %llu", i, (unsigned long long)(sends[i] / MS), (unsigned long long)expected[i]);
    T_ASSERT(r, same_tid, "the retransmission repeats the same transaction id");
    T_ASSERT(r, est == WRTC_TURN_FAILED && cod == 0, "FAILED without code (no response), state %d code %d", (int)est, cod);
    T_ASSERT(r, now - t0 == 39500 * MS, "gave up at 39.5 s (31.5 + 16 x 0.5), was at %llu ms", (unsigned long long)((now - t0) / MS));
    T_ASSERT(r, deadline == UINT64_MAX, "no deadline after giving up");
}

/* ------------------------------------------------------------------ perda */

static void body_loss(TestResult* r, Network* x)
{
    const ServTurnCounters* ct = serv_turn_counters(x->s);
    x->lose_successes = 1;                               /* perde a resposta de sucesso do Allocate */
    T_ASSERT(r, wrtc_turn_alloc(x->c, x->now) == WRTC_OK, "allocate");
    pump(x);
    T_ASSERT(r, wrtc_turn_state(x->c) == WRTC_TURN_ALLOCATING, "lost response: still ALLOCATING");
    advance_ate(x, x->now + 600 * MS);
    T_ASSERT(r, wrtc_turn_state(x->c) == WRTC_TURN_ALLOCATED, "the retransmission (500 ms) recovered");
    T_ASSERT(r, ct->allocations == 1 && ct->resends_allocation == 1 && ct->errors_others == 0, "the server recognized the retransmission (alloc %d, resend %d, 437 %d)",
             ct->allocations, ct->resends_allocation, ct->errors_others);

    x->lose_successes = 1;                               /* perde a resposta do CreatePermission */
    T_ASSERT(r, wrtc_turn_allow(x->c, &x->ep, x->now) == WRTC_OK, "permite");
    pump(x);
    T_ASSERT(r, !wrtc_turn_has_permission(x->c, &x->ep), "response lost");
    advance_ate(x, x->now + 600 * MS);
    T_ASSERT(r, wrtc_turn_has_permission(x->c, &x->ep) && x->ev[WRTC_TURN_EV_PERMISSION] == 1, "retransmitted and installed, a single event");
    T_ASSERT(r, ct->permissions == 2, "the server processed both (idempotent): %d", ct->permissions);
}

void test_turn_loss_of_response(TestResult* r) { with_network(r, PASSWORD, body_loss); }

/* ------------------------------------------------------------------ integridade */

static void body_integrity(TestResult* r, Network* x)
{
    serv_turn_without_integrity(x->s, 1);
    T_ASSERT(r, wrtc_turn_alloc(x->c, x->now) == WRTC_OK, "allocate");
    pump(x);
    T_ASSERT(r, wrtc_turn_state(x->c) == WRTC_TURN_ALLOCATING && x->refused_count == 1, "success without MESSAGE-INTEGRITY is ignored (refused %d)", x->refused_count);
    advance_ate(x, x->now + 2 * SEG);
    T_ASSERT(r, wrtc_turn_state(x->c) == WRTC_TURN_ALLOCATING && x->refused_count >= 2, "retransmissions remain ignored without integrity");
    serv_turn_without_integrity(x->s, 0);
    advance_ate(x, x->now + 2500 * MS);
    T_ASSERT(r, wrtc_turn_state(x->c) == WRTC_TURN_ALLOCATED, "with integrity, the next retransmission allocates");
    T_ASSERT(r, serv_turn_counters(x->s)->allocations == 1, "a single allocation");
}

void test_turn_response_without_integrity_ignored(TestResult* r) { with_network(r, PASSWORD, body_integrity); }

/* ------------------------------------------------------------------ limites */

static void body_limits(TestResult* r, Network* x)
{
    WrtcAddress pairs[WRTC_TURN_MAX_PAIRS + 1];
    char ip[32];
    T_ASSERT(r, alloc(x), "ALOCADO");
    for (int i = 0; i <= WRTC_TURN_MAX_PAIRS; i++)
    {
        snprintf(ip, sizeof ip, "203.0.113.%d", 20 + i);
        wrtc_address_from_text(&pairs[i], ip, 7000);
    }
    /* 16 permissoes de uma vez ocupam todas as transacoes */
    for (int i = 0; i < WRTC_TURN_MAX_PAIRS; i++)
        T_ASSERT(r, wrtc_turn_allow(x->c, &pairs[i], x->now) == WRTC_OK, "permite %d", i);
    T_ASSERT(r, wrtc_turn_allow(x->c, &pairs[WRTC_TURN_MAX_PAIRS], x->now) == WRTC_ERROR_SUPPORT, "the 17th peer exceeds the limit");
    T_ASSERT(r, wrtc_turn_channel(x->c, &pairs[0], x->now) == WRTC_ERROR_SUPPORT, "without a free transaction the channel is refused");
    pump(x);
    T_ASSERT(r, x->ev[WRTC_TURN_EV_PERMISSION] == WRTC_TURN_MAX_PAIRS, "16 permissions installed: %d", x->ev[WRTC_TURN_EV_PERMISSION]);
    T_ASSERT(r, wrtc_turn_channel(x->c, &pairs[0], x->now) == WRTC_OK, "a previous refusal did not leave the peer stuck");
    pump(x);
    T_ASSERT(r, wrtc_turn_has_channel(x->c, &pairs[0]), "channel installed afterwards");
    T_ASSERT(r, x->refused_count == 0, "nothing refused");
}

void test_turn_limits_of_pairs_e_transactions(TestResult* r) { with_network(r, PASSWORD, body_limits); }

/* ------------------------------------------------------------------ robustez */

static uint32_t draw = 0x7E57u;
static uint32_t next_value(void) { draw = draw * 1103515245u + 12345u; return draw >> 8; }

static int check_event(const WrtcTurnEvent* ev, const uint8_t* buf, size_t n)
{
    if (ev->type != WRTC_TURN_EV_DATA) return 1;
    return ev->data >= buf && ev->data + ev->n <= buf + n;
}

static void body_corrupted(TestResult* r, Network* x)
{
    uint8_t samples[3][1600];
    int tam[3];
    WrtcAddress d;
    int pc;
    T_ASSERT(r, alloc(x), "ALOCADO");
    T_ASSERT(r, wrtc_turn_allow(x->c, &x->ep2, x->now) == WRTC_OK && wrtc_turn_channel(x->c, &x->ep, x->now) == WRTC_OK, "permission and channel");
    pump(x);

    /* amostras validas: ChannelData, Data indication e uma resposta de sucesso (Refresh) */
    serv_turn_of_par(x->s, &x->ep, (const uint8_t*)"channel bytes", 13, x->now);
    tam[0] = serv_turn_output(x->s, &d, &pc, samples[0], sizeof samples[0]);
    serv_turn_of_par(x->s, &x->ep2, (const uint8_t*)"data payload", 12, x->now);
    tam[1] = serv_turn_output(x->s, &d, &pc, samples[1], sizeof samples[1]);
    x->now += 540 * SEG;
    wrtc_turn_tick(x->c, x->now);
    int nr = wrtc_turn_next_send(x->c, samples[2], sizeof samples[2]);
    T_ASSERT(r, tam[0] > 0 && tam[1] > 0 && nr > 0, "samples");
    serv_turn_of_client(x->s, &x->ec, samples[2], (size_t)nr, x->now);
    tam[2] = serv_turn_output(x->s, &d, &pc, samples[2], sizeof samples[2]);
    T_ASSERT(r, tam[2] > 0 && is_success(samples[2], tam[2]), "Refresh response");

    uint8_t buf[1600];
    WrtcTurnEvent ev;
    /* cortes em todos os tamanhos */
    for (int a = 0; a < 3; a++)
        for (int n = 0; n < tam[a]; n++)
        {
            memcpy(buf, samples[a], (size_t)n);
            wrtc_turn_receive(x->c, buf, (size_t)n, x->now, &ev);
            T_ASSERT(r, check_event(&ev, buf, (size_t)n), "cut %d/%d: data outside the datagram", a, n);
        }
    /* bytes trocados ao acaso (deterministico) */
    for (int i = 0; i < 6000; i++)
    {
        int a = i % 3;
        size_t n = (size_t)tam[a];
        memcpy(buf, samples[a], n);
        int swaps = 1 + (int)(next_value() % 4);
        for (int t = 0; t < swaps; t++) buf[next_value() % n] ^= (uint8_t)(1 + next_value() % 255);
        wrtc_turn_receive(x->c, buf, n, x->now, &ev);
        T_ASSERT(r, check_event(&ev, buf, n), "swap %d: data outside the datagram", i);
        T_ASSERT(r, ev.type != WRTC_TURN_EV_FAILURE && ev.type != WRTC_TURN_EV_RELEASED, "junk does not drop the allocation (swap %d)", i);
    }
    /* lixo puro */
    for (int i = 0; i < 2000; i++)
    {
        size_t n = next_value() % 200;
        for (size_t k = 0; k < n; k++) buf[k] = (uint8_t)next_value();
        wrtc_turn_receive(x->c, buf, n, x->now, &ev);
        T_ASSERT(r, check_event(&ev, buf, n), "junk %d: data outside the datagram", i);
    }
    T_ASSERT(r, wrtc_turn_receive(x->c, NULL, 10, x->now, &ev) == WRTC_ERROR_ARGUMENT, "null");

    /* depois de tudo, segue funcionando */
    pump(x);
    advance_ate(x, x->now + 5 * SEG);
    T_ASSERT(r, wrtc_turn_state(x->c) == WRTC_TURN_ALLOCATED, "stays ALLOCATED");
    par_send(x, &x->ep, "after the junk");
    T_ASSERT(r, data_are(x, "after the junk"), "data still goes through the channel");
}

void test_turn_corrupted_not_split(TestResult* r) { with_network(r, PASSWORD, body_corrupted); }

/* ------------------------------------------------------------------ UDP real */

typedef struct Sockets
{
    WrtcUdp *uc, *us, *ur, *up;                  /* cliente, servidor, relay, par */
    WrtcAddress ec, es, er, ep;
    ServTurn* s;
    WrtcTurnClient* c;
    int ev[8];
    WrtcAddress ult_par;
    uint8_t ult[1600];
    size_t n_ult;
    int par_n;
    WrtcAddress par_origin;
    uint8_t par_data[1600];
    size_t par_tam;
} Sockets;

/* Uma volta da rede real: o que estiver pronto em cada socket e levado adiante. */
static void return_udp(Sockets* k)
{
    uint8_t buf[1600];
    WrtcAddress o, d;
    int n, pc;
    uint64_t now = wrtc_now_us();
    wrtc_turn_tick(k->c, now);
    while ((n = wrtc_turn_next_send(k->c, buf, sizeof buf)) > 0) wrtc_udp_send(k->uc, buf, (size_t)n, &k->es);
    while ((n = wrtc_udp_receive(k->us, buf, sizeof buf, &o, 0)) > 0) serv_turn_of_client(k->s, &o, buf, (size_t)n, now);
    while ((n = wrtc_udp_receive(k->ur, buf, sizeof buf, &o, 0)) > 0) serv_turn_of_par(k->s, &o, buf, (size_t)n, now);
    while ((n = serv_turn_output(k->s, &d, &pc, buf, sizeof buf)) > 0) wrtc_udp_send(pc ? k->us : k->ur, buf, (size_t)n, &d);
    while ((n = wrtc_udp_receive(k->up, buf, sizeof buf, &o, 0)) > 0)
    {
        k->par_n++;
        k->par_origin = o;
        memcpy(k->par_data, buf, (size_t)n);
        k->par_tam = (size_t)n;
    }
    while ((n = wrtc_udp_receive(k->uc, buf, sizeof buf, &o, 1)) > 0)
    {
        WrtcTurnEvent ev;
        if (!wrtc_address_equal(&o, &k->es)) continue;  /* so o servidor fala com o cliente */
        if (wrtc_turn_receive(k->c, buf, (size_t)n, wrtc_now_us(), &ev) != WRTC_OK) continue;
        if ((int)ev.type < 8) k->ev[ev.type]++;
        k->ult_par = ev.par;
        if (ev.type == WRTC_TURN_EV_DATA) { memcpy(k->ult, ev.data, ev.n); k->n_ult = ev.n; }
    }
}

/* Roda a rede ate a condicao valer ou 3 s passarem. */
#define WAIT(k, cond) do { uint64_t lim_ = wrtc_now_us() + 3 * SEG; while (!(cond) && wrtc_now_us() < lim_) return_udp(k); } while (0)

static void udp_body(TestResult* r, Sockets* k)
{
    WrtcAddress e;
    const char* ida = "real out";
    const char* run_loop = "real return";
    uint8_t buf[64];

    T_ASSERT(r, wrtc_turn_alloc(k->c, wrtc_now_us()) == WRTC_OK, "allocate");
    WAIT(k, wrtc_turn_state(k->c) != WRTC_TURN_ALLOCATING);
    T_ASSERT(r, wrtc_turn_state(k->c) == WRTC_TURN_ALLOCATED, "ALLOCATED over real UDP (state %d)", (int)wrtc_turn_state(k->c));
    T_ASSERT(r, wrtc_turn_mapped_address(k->c, &e) == WRTC_OK && wrtc_address_equal(&e, &k->ec), "mapped = real address of the client socket");
    T_ASSERT(r, wrtc_turn_relayed_address(k->c, &e) == WRTC_OK && wrtc_address_equal(&e, &k->er), "relay = relay socket");

    T_ASSERT(r, wrtc_turn_allow(k->c, &k->ep, wrtc_now_us()) == WRTC_OK, "permite");
    WAIT(k, k->ev[WRTC_TURN_EV_PERMISSION] > 0);
    T_ASSERT(r, k->ev[WRTC_TURN_EV_PERMISSION] == 1, "permissao");
    int n = wrtc_turn_send(k->c, &k->ep, ida, strlen(ida), buf, sizeof buf);
    T_ASSERT(r, n > 0 && wrtc_udp_send(k->uc, buf, (size_t)n, &k->es) == n, "Send indication");
    WAIT(k, k->par_n > 0);
    T_ASSERT(r, k->par_tam == strlen(ida) && memcmp(k->par_data, ida, k->par_tam) == 0, "the peer received");
    T_ASSERT(r, wrtc_address_equal(&k->par_origin, &k->er), "coming from the relay address");
    T_ASSERT(r, wrtc_udp_send(k->up, run_loop, strlen(run_loop), &k->er) == (int)strlen(run_loop), "par -> relay");
    WAIT(k, k->ev[WRTC_TURN_EV_DATA] > 0);
    T_ASSERT(r, k->n_ult == strlen(run_loop) && memcmp(k->ult, run_loop, k->n_ult) == 0 && wrtc_address_equal(&k->ult_par, &k->ep), "the client received from the peer (Data indication)");

    T_ASSERT(r, wrtc_turn_channel(k->c, &k->ep, wrtc_now_us()) == WRTC_OK, "channel");
    WAIT(k, k->ev[WRTC_TURN_EV_CHANNEL] > 0);
    T_ASSERT(r, k->ev[WRTC_TURN_EV_CHANNEL] == 1, "channel active");
    n = wrtc_turn_send(k->c, &k->ep, ida, strlen(ida), buf, sizeof buf);
    T_ASSERT(r, n == 12 && buf[0] == 0x40, "ChannelData");
    wrtc_udp_send(k->uc, buf, (size_t)n, &k->es);
    WAIT(k, k->par_n > 1);
    T_ASSERT(r, k->par_n == 2 && k->par_tam == strlen(ida), "the peer received through the channel (the padding does not reach the peer)");
    wrtc_udp_send(k->up, run_loop, strlen(run_loop), &k->er);
    WAIT(k, k->ev[WRTC_TURN_EV_DATA] > 1);
    T_ASSERT(r, k->ev[WRTC_TURN_EV_DATA] == 2 && k->n_ult == strlen(run_loop), "the client received through the channel");
    T_ASSERT(r, serv_turn_counters(k->s)->to_client_channel == 1, "the return was ChannelData");

    T_ASSERT(r, wrtc_turn_free(k->c, wrtc_now_us()) == WRTC_OK, "release");
    WAIT(k, wrtc_turn_state(k->c) != WRTC_TURN_RELEASING);
    T_ASSERT(r, wrtc_turn_state(k->c) == WRTC_TURN_RELEASED, "LIBERADO");
}

void test_turn_udp_real_loopback(TestResult* r)
{
    Sockets k;
    WrtcAddress l;
    int error = 0;
    t_start(r);
    memset(&k, 0, sizeof k);
    T_ASSERT(r, wrtc_network_init() == WRTC_OK, "network");
    wrtc_address_loopback(&l, 4, 0);
    k.uc = wrtc_udp_open(&l, &error);
    k.us = wrtc_udp_open(&l, &error);
    k.ur = wrtc_udp_open(&l, &error);
    k.up = wrtc_udp_open(&l, &error);
    if (k.uc && k.us && k.ur && k.up)
    {
        wrtc_udp_local(k.uc, &k.ec);
        wrtc_udp_local(k.us, &k.es);
        wrtc_udp_local(k.ur, &k.er);
        wrtc_udp_local(k.up, &k.ep);
        k.s = serv_turn_create(&k.es, &k.er, REALM, USER, PASSWORD);
        k.c = wrtc_turn_create(&k.es, USER, PASSWORD);
        if (k.s && k.c) udp_body(r, &k);
        else t_failf(r, __FILE__, __LINE__, "create server/client");
    }
    else t_failf(r, __FILE__, __LINE__, "open sockets on 127.0.0.1 (error %d)", error);
    wrtc_turn_destroy(k.c);
    serv_turn_destroy(k.s);
    wrtc_udp_close(k.uc);
    wrtc_udp_close(k.us);
    wrtc_udp_close(k.ur);
    wrtc_udp_close(k.up);
}

/* ------------------------------------------------------------------ coturn (interoperabilidade) */

typedef struct Externo
{
    WrtcUdp*         uc;                          /* cliente */
    WrtcUdp*         up;                          /* par */
    WrtcAddress     ec, ep, srv;
    WrtcTurnClient* c;
    int              ev[8];
    WrtcAddress     ult_par;
    uint8_t          ult[1600];
    size_t           n_ult;
    int              par_n;
    WrtcAddress     par_origin;
    uint8_t          par_data[1600];
    size_t           par_tam;
} Externo;

static void return_externo(Externo* k)
{
    uint8_t buf[1600];
    WrtcAddress o;
    int n;
    wrtc_turn_tick(k->c, wrtc_now_us());
    while ((n = wrtc_turn_next_send(k->c, buf, sizeof buf)) > 0) wrtc_udp_send(k->uc, buf, (size_t)n, &k->srv);
    while ((n = wrtc_udp_receive(k->up, buf, sizeof buf, &o, 0)) > 0)
    {
        k->par_n++;
        k->par_origin = o;
        memcpy(k->par_data, buf, (size_t)n);
        k->par_tam = (size_t)n;
    }
    while ((n = wrtc_udp_receive(k->uc, buf, sizeof buf, &o, 1)) > 0)
    {
        WrtcTurnEvent ev;
        if (!wrtc_address_equal(&o, &k->srv)) continue;
        if (wrtc_turn_receive(k->c, buf, (size_t)n, wrtc_now_us(), &ev) != WRTC_OK) continue;
        if ((int)ev.type < 8) k->ev[ev.type]++;
        k->ult_par = ev.par;
        if (ev.type == WRTC_TURN_EV_DATA) { memcpy(k->ult, ev.data, ev.n); k->n_ult = ev.n; }
    }
}

#define WAIT_EXT(k, cond) do { uint64_t lim_ = wrtc_now_us() + 3 * SEG; while (!(cond) && wrtc_now_us() < lim_) return_externo(k); } while (0)

static void externo_body(TestResult* r, Externo* k)
{
    WrtcAddress rel, map;
    uint8_t buf[64];
    T_ASSERT(r, wrtc_turn_alloc(k->c, wrtc_now_us()) == WRTC_OK, "allocate");
    WAIT_EXT(k, wrtc_turn_state(k->c) != WRTC_TURN_ALLOCATING);
    T_ASSERT(r, wrtc_turn_state(k->c) == WRTC_TURN_ALLOCATED, "coturn allocated (state %d, code %d)", (int)wrtc_turn_state(k->c), wrtc_turn_error_code(k->c));
    T_ASSERT(r, wrtc_turn_relayed_address(k->c, &rel) == WRTC_OK && rel.family == 4 && rel.port >= 49400 && rel.port <= 49499,
             "relay address in the range configured in coturn (%u)", rel.port);
    T_ASSERT(r, wrtc_turn_mapped_address(k->c, &map) == WRTC_OK && wrtc_address_equal(&map, &k->ec), "mapped = client socket");

    T_ASSERT(r, wrtc_turn_allow(k->c, &k->ep, wrtc_now_us()) == WRTC_OK, "permite");
    WAIT_EXT(k, k->ev[WRTC_TURN_EV_PERMISSION] > 0 || k->ev[WRTC_TURN_EV_FAILURE] > 0);
    T_ASSERT(r, k->ev[WRTC_TURN_EV_PERMISSION] == 1, "coturn installed the permission");
    int n = wrtc_turn_send(k->c, &k->ep, "coturn out", 10, buf, sizeof buf);
    T_ASSERT(r, n > 0 && wrtc_udp_send(k->uc, buf, (size_t)n, &k->srv) == n, "Send indication");
    WAIT_EXT(k, k->par_n > 0);
    T_ASSERT(r, k->par_tam == 10 && memcmp(k->par_data, "coturn out", 10) == 0 && wrtc_address_equal(&k->par_origin, &rel),
             "the peer received from the relay address");
    wrtc_udp_send(k->up, "coturn reply", 12, &rel);
    WAIT_EXT(k, k->ev[WRTC_TURN_EV_DATA] > 0);
    T_ASSERT(r, k->n_ult == 12 && memcmp(k->ult, "coturn reply", 12) == 0 && wrtc_address_equal(&k->ult_par, &k->ep), "coturn Data indication");

    T_ASSERT(r, wrtc_turn_channel(k->c, &k->ep, wrtc_now_us()) == WRTC_OK, "channel");
    WAIT_EXT(k, k->ev[WRTC_TURN_EV_CHANNEL] > 0 || k->ev[WRTC_TURN_EV_FAILURE] > 0);
    T_ASSERT(r, k->ev[WRTC_TURN_EV_CHANNEL] == 1, "coturn bound the channel");
    n = wrtc_turn_send(k->c, &k->ep, "chan sent", 9, buf, sizeof buf);
    T_ASSERT(r, n == 16 && buf[0] == 0x40, "ChannelData");
    wrtc_udp_send(k->uc, buf, (size_t)n, &k->srv);
    WAIT_EXT(k, k->par_n > 1);
    T_ASSERT(r, k->par_n == 2 && k->par_tam == 9 && memcmp(k->par_data, "chan sent", 9) == 0, "the peer received through the channel");
    wrtc_udp_send(k->up, "chan return", 11, &rel);
    WAIT_EXT(k, k->ev[WRTC_TURN_EV_DATA] > 1);
    T_ASSERT(r, k->ev[WRTC_TURN_EV_DATA] == 2 && k->n_ult == 11 && memcmp(k->ult, "chan return", 11) == 0, "the client received ChannelData from coturn");

    T_ASSERT(r, wrtc_turn_free(k->c, wrtc_now_us()) == WRTC_OK, "release");
    WAIT_EXT(k, wrtc_turn_state(k->c) != WRTC_TURN_RELEASING);
    T_ASSERT(r, wrtc_turn_state(k->c) == WRTC_TURN_RELEASED, "coturn released");
    T_ASSERT(r, k->ev[WRTC_TURN_EV_FAILURE] == 0, "no failure");
}

void test_turn_coturn_interop(TestResult* r)
{
    Externo k;
    WrtcAddress l;
    char u[128], s[128];
    int error = 0;
    t_start(r);
    memset(&k, 0, sizeof k);
    if (!wrtc_test_turn_external(&k.srv, u, sizeof u, s, sizeof s))
        T_SKIP(r, "coturn not configured (WRTC_TURN_EXTERNAL); run_linux.sh starts one on loopback");
    wrtc_address_loopback(&l, 4, 0);
    k.uc = wrtc_udp_open(&l, &error);
    k.up = wrtc_udp_open(&l, &error);
    if (k.uc && k.up)
    {
        wrtc_udp_local(k.uc, &k.ec);
        wrtc_udp_local(k.up, &k.ep);
        k.c = wrtc_turn_create(&k.srv, u, s);
        if (k.c) externo_body(r, &k);
        else t_failf(r, __FILE__, __LINE__, "create client");
    }
    else t_failf(r, __FILE__, __LINE__, "sockets (error %d)", error);
    wrtc_turn_destroy(k.c);
    wrtc_udp_close(k.uc);
    wrtc_udp_close(k.up);
}
