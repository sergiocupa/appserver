//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  DataChannel com o Chrome real (ferramenta da etapa 2.12): a nossa ponta de uma conexao so de
//  dados, montada com as camadas prontas (sem a conexao da 3.1): ICE, DTLS e, dentro dele, o
//  nosso SCTP com os canais e o DCEP (datachannel/).
//
//  Le a oferta do Chrome (m=application) e escreve a resposta, como cliente DTLS (setup:active,
//  nossos ids pares) ou como servidor (setup:passive, ids impares). Depois:
//    - todo canal aberto pelo Chrome (e o negociado de id 40) devolve cada mensagem, do mesmo
//      tipo (texto/binario), no mesmo canal: o JavaScript confere os ecos byte a byte;
//    - quando a associacao abre, abrimos o canal "do-servidor" (protocolo "wrtc") e mandamos nele
//      texto, binario de 1000 e de 200000 bytes, texto vazio e binario vazio; quando o Chrome
//      manda "fecha" nele, fechamos o canal (o Chrome tem de ver o onclose);
//    - os canais que o Chrome fecha aparecem como FECHADO aqui.
//  Termina quando a associacao fecha (pc.close() do Chrome) ou depois de <segundos>.
//
//  uso: data_channel <oferta.sdp> <resposta.sdp> <cliente|servidor> <segundos>
//  A saida padrao traz uma linha por evento e o resumo (o data_channel.py confere).

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "base/wrtc_base.h"
#include "base/wrtc_udp.h"
#include "base/wrtc_time.h"
#include "crypto/wrtc_crypto.h"
#include "crypto/wrtc_dtls_engine.h"
#include "sdp/wrtc_sdp.h"
#include "ice/wrtc_ice.h"
#include "dtls/wrtc_dtls.h"
#include "sctp/wrtc_sctp.h"
#include "datachannel/wrtc_datachannel.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEG 1000000ULL
#define MS  1000ULL

static WrtcUdp*       g_u;
static WrtcIceAgent* g_ice;
static WrtcDtls*      g_dtls;
static WrtcDc*        g_dc;
static int            g_server = -1;                       /* id do nosso canal */
static long           g_echoes, g_echoes_bytes, g_open_chrome, g_closed, g_parity_wrong, g_received_server;
static int            g_end, g_client;

static char* read_file(const char* name, size_t* n)
{
    FILE* f = fopen(name, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long t = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* b = (char*)malloc((size_t)t + 1);
    if (b && fread(b, 1, (size_t)t, f) == (size_t)t) { b[t] = 0; *n = (size_t)t; }
    else { free(b); b = NULL; }
    fclose(f);
    return b;
}

static void send_route(const uint8_t* d, size_t n)
{
    WrtcIceRoute route;
    uint8_t tmp[2100];
    if (wrtc_ice_send(g_ice, d, n, tmp, sizeof tmp, &route) == WRTC_OK) wrtc_udp_send(g_u, route.data, route.n, &route.destination);
}

/* SCTP -> DTLS -> ICE/UDP */
static void drain(uint64_t now)
{
    uint8_t buf[2100];
    WrtcAddress d;
    WrtcIceEvent ev;
    int base, n;
    while ((n = wrtc_ice_next_send(g_ice, &base, &d, buf, sizeof buf)) > 0) wrtc_udp_send(g_u, buf, (size_t)n, &d);
    while (wrtc_ice_next_event(g_ice, &ev))
        if (ev.type == WRTC_ICE_EV_STATE) printf("ice: state %d\n", (int)ev.state);
    if (g_dc && g_dtls && wrtc_dtls_state(g_dtls) == WRTC_DTLS_CONNECTED)
        while ((n = wrtc_dc_next_send(g_dc, buf, sizeof buf, now)) > 0) wrtc_dtls_send(g_dtls, buf, (size_t)n, now);
    if (g_dtls) while ((n = wrtc_dtls_next_send(g_dtls, buf, sizeof buf)) > 0) send_route(buf, (size_t)n);
}

static void default_value(uint8_t* b, size_t n, uint32_t seed)
{
    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)(seed * 131u + i * 7u + 3u);
}

/* os eventos dos canais */
static void collects(uint64_t now)
{
    WrtcDcEvent e;
    WrtcDcInfo inf;
    static uint8_t large[200000];
    while (wrtc_dc_next_event(g_dc, &e) == 1)
        switch (e.type)
        {
            case WRTC_DC_EV_CONNECTED:
            {
                printf("sctp: association open\n");
                WrtcDcChannelConfig c;
                memset(&c, 0, sizeof c);
                c.label = "from-server";
                c.protocol = "wrtc";
                g_server = wrtc_dc_open(g_dc, &c, now);
                memset(&c, 0, sizeof c);
                c.label = "negotiated";
                c.negotiated = 1;
                c.id = 40;
                int neg = wrtc_dc_open(g_dc, &c, now);
                printf("channel of ours: id %d; negotiated: %d\n", g_server, neg);
                break;
            }
            case WRTC_DC_EV_OPEN:
                wrtc_dc_info(g_dc, e.channel, &inf);
                printf("opened: id %u, %s, label '%s', protocol '%s', %s, reliability %d/%u, priority %u\n", e.channel, e.fresh ? "by Chrome" : "by us",
                       inf.label, inf.protocol, inf.unordered ? "unordered" : "ordenado", (int)inf.reliability, inf.parametro, inf.priority);
                if (e.fresh)
                {
                    g_open_chrome++;
                    if ((e.channel % 2 == 0) == (g_client != 0)) g_parity_wrong++;   /* o Chrome usa a paridade do outro papel */
                }
                if (!e.fresh && e.channel == g_server)
                {
                    static const uint8_t EMPTY = 0;
                    uint8_t thousand[1000];
                    default_value(thousand, sizeof thousand, 1);
                    default_value(large, sizeof large, 2);
                    wrtc_dc_send(g_dc, e.channel, 0, "hello from the server", 21, now);
                    wrtc_dc_send(g_dc, e.channel, 1, thousand, sizeof thousand, now);
                    wrtc_dc_send(g_dc, e.channel, 0, &EMPTY, 0, now);
                    wrtc_dc_send(g_dc, e.channel, 1, &EMPTY, 0, now);
                    int r = wrtc_dc_send(g_dc, e.channel, 1, large, sizeof large, now);
                    printf("sent on our channel: text, 1000, empty, empty binary, 200000 (%d)\n", r);
                }
                break;
            case WRTC_DC_EV_MESSAGE:
                if (e.channel == g_server)
                {
                    g_received_server++;
                    printf("on our channel: %s of %zu bytes: '%.*s'\n", e.binary ? "binary" : "text", e.n, e.binary ? 0 : (int)(e.n > 60 ? 60 : e.n), (const char*)e.data);
                    if (!e.binary && e.n == 5 && !memcmp(e.data, "close", 5)) printf("close our channel: %d\n", wrtc_dc_close(g_dc, e.channel, now));
                    break;
                }
                if (wrtc_dc_send(g_dc, e.channel, e.binary, e.data, e.n, now) == WRTC_OK) { g_echoes++; g_echoes_bytes += (long)e.n; }
                else printf("echo FAILED on channel %u (%zu bytes)\n", e.channel, e.n);
                break;
            case WRTC_DC_EV_CLOSING: printf("closing: id %u (by Chrome)\n", e.channel); break;
            case WRTC_DC_EV_CLOSED: g_closed++; printf("closed: id %u\n", e.channel); break;
            case WRTC_DC_EV_ASSOCIATION_CLOSED: printf("sctp: association %s\n", e.aborted ? "aborted" : "closed"); g_end = 1; break;
            default: break;
        }
}

static void arrives(const uint8_t* d, size_t n, const WrtcAddress* origin, uint64_t now)
{
    WrtcIceEvent ev;
    uint8_t tmp[2100];
    if (wrtc_ice_receive(g_ice, 0, origin, d, n, now, &ev) != WRTC_OK || ev.type != WRTC_ICE_EV_DATA) return;
    if (!wrtc_dtls_looks_like(ev.data, ev.n) || !g_dtls) return;
    int k = wrtc_dtls_receive(g_dtls, ev.data, ev.n, now, tmp, sizeof tmp);
    while (k > 0)
    {
        if (g_dc) { wrtc_dc_receive(g_dc, tmp, (size_t)k, now); collects(now); drain(now); }
        k = wrtc_dtls_read(g_dtls, tmp, sizeof tmp, now);
    }
}

int main(int argc, char** argv)
{
    if (argc < 5) { fprintf(stderr, "usage: data_channel <offer.sdp> <answer.sdp> <client|server> <seconds>\n"); return 2; }
    platform_init();
    g_client = strcmp(argv[3], "server") != 0;
    int seconds = atoi(argv[4]);
    size_t n_offer = 0;
    char* text = read_file(argv[1], &n_offer);
    if (!text) { fprintf(stderr, "no offer\n"); return 1; }
    WrtcSdp* offer = wrtc_sdp_create();
    WrtcSdp* resp = wrtc_sdp_create();
    if (wrtc_sdp_read(offer, text, n_offer) != WRTC_OK || wrtc_sdp_read(resp, text, n_offer) != WRTC_OK) { fprintf(stderr, "invalid offer\n"); return 1; }
    free(text);
    const WrtcSdpMedia* app = NULL;
    for (int i = 0; i < offer->n_medias; i++) if (offer->medias[i].type == WRTC_SDP_APPLICATION) app = &offer->medias[i];
    if (!app) { printf("the offer has no m=application\n"); return 3; }

    WrtcAddress local;
    int error = 0;
    wrtc_address_loopback(&local, 4, 0);
    g_u = wrtc_udp_open(&local, &error);
    if (!g_u) { fprintf(stderr, "socket %d\n", error); return 1; }
    wrtc_udp_local(g_u, &local);
    WrtcIceConfig icfg;
    memset(&icfg, 0, sizeof icfg);
    g_ice = wrtc_ice_create(&icfg);                              /* controlado: o Chrome ofereceu */
    wrtc_ice_add_base(g_ice, &local);
    wrtc_ice_gather(g_ice, wrtc_now_us());
    wrtc_ice_remote_credentials(g_ice, app->ice_ufrag[0] ? app->ice_ufrag : offer->ice_ufrag, app->ice_pwd[0] ? app->ice_pwd : offer->ice_pwd, wrtc_now_us());
    for (int i = 0; i < offer->n_medias; i++)
        for (int k = 0; k < offer->medias[i].n_candidates; k++) wrtc_ice_add_remote(g_ice, &offer->medias[i].candidates[k], wrtc_now_us());
    wrtc_ice_end_of_remote_candidates(g_ice);
    WrtcCertificate* cert = wrtc_certificate_generate();
    WrtcDtlsContext* ctx = wrtc_dtls_context_create(cert);

    /* resposta: a oferta espelhada, com as nossas credenciais, impressao, papel e candidato */
    WrtcSdpCandidate our;
    wrtc_ice_local_candidate(g_ice, 0, &our);
    resp->session_id = 4242424243ULL;
    resp->session_version = 2;
    for (int i = 0; i < resp->n_medias; i++)
    {
        WrtcSdpMedia* m = &resp->medias[i];
        strcpy(m->ice_ufrag, wrtc_ice_ufrag(g_ice));
        strcpy(m->ice_pwd, wrtc_ice_pwd(g_ice));
        m->ice_trickle = 0;
        strcpy(m->fp_alg, "sha-256");
        strcpy(m->fp, wrtc_certificate_fingerprint(cert));
        m->setup = g_client ? WRTC_SDP_ACTIVE : WRTC_SDP_PASSIVE;
        m->n_candidates = 1;
        m->candidates[0] = our;
        m->end_of_candidates = 1;
        if (m->type == WRTC_SDP_APPLICATION) { m->sctp_port = 5000; m->max_message = 262144; }
    }
    strcpy(resp->ice_ufrag, wrtc_ice_ufrag(g_ice));
    strcpy(resp->ice_pwd, wrtc_ice_pwd(g_ice));
    strcpy(resp->fp_alg, "sha-256");
    strcpy(resp->fp, wrtc_certificate_fingerprint(cert));
    resp->setup = g_client ? WRTC_SDP_ACTIVE : WRTC_SDP_PASSIVE;
    static char text_resp[65536];
    int nr = wrtc_sdp_write(resp, text_resp, sizeof text_resp);
    FILE* fr = fopen(argv[2], "wb");
    if (nr <= 0 || !fr) { fprintf(stderr, "answer %d\n", nr); return 1; }
    fwrite(text_resp, 1, (size_t)nr, fr);
    fclose(fr);
    printf("answer written (%d bytes); we as DTLS %s; Chrome: sctp-port %u, max-message-size %u\n", nr, g_client ? "client" : "server",
           app->sctp_port, app->max_message);
    fflush(stdout);

    uint64_t start = wrtc_now_us(), end = start + (uint64_t)seconds * SEG;
    int dtls_ok = 0;
    uint8_t buf[2100];
    while (!g_end)
    {
        uint64_t now = wrtc_now_us();
        wrtc_ice_tick(g_ice, now);
        if (!g_dtls && wrtc_ice_state(g_ice) == WRTC_ICE_CONNECTED)
        {
            WrtcDtlsConfig dc;
            memset(&dc, 0, sizeof dc);
            dc.client = g_client;
            dc.alg_remote = app->fp_alg[0] ? app->fp_alg : offer->fp_alg;
            dc.fingerprint_remote = app->fp[0] ? app->fp : offer->fp;
            g_dtls = wrtc_dtls_create(ctx, &dc);
            wrtc_dtls_init(g_dtls, now);
            printf("ice connected in %llu ms; DTLS starting (%s)\n", (unsigned long long)((now - start) / MS), g_client ? "client" : "server");
        }
        if (g_dtls) wrtc_dtls_tick(g_dtls, now);
        if (g_dtls && !dtls_ok && wrtc_dtls_state(g_dtls) == WRTC_DTLS_CONNECTED)
        {
            dtls_ok = 1;
            printf("dtls connected in %llu ms (%s)\n", (unsigned long long)((now - start) / MS), wrtc_dtls_engine_version(wrtc_dtls_get_engine(g_dtls)));
            WrtcDcConfig cfg;
            memset(&cfg, 0, sizeof cfg);
            cfg.dtls_client = g_client;
            cfg.max_message_remote = app->max_message ? app->max_message : 65536;
            cfg.sctp.local_port = 5000;
            cfg.sctp.port_remote = app->sctp_port ? app->sctp_port : 5000;
            cfg.sctp.max_message = 262144;
            g_dc = wrtc_dc_create(&cfg, now);
            wrtc_dc_connect(g_dc, now);
        }
        if (g_dtls && wrtc_dtls_state(g_dtls) == WRTC_DTLS_FAILED) { printf("dtls FAILED: %s\n", wrtc_dtls_reason(g_dtls)); break; }
        if (g_dtls && dtls_ok && wrtc_dtls_state(g_dtls) == WRTC_DTLS_CLOSED) { printf("dtls closed by Chrome\n"); break; }
        if (g_dc) { wrtc_dc_tick(g_dc, now); collects(now); }
        drain(now);
        if (now >= end) { printf("time is up\n"); break; }
        if (!dtls_ok && now - start > 20 * SEG) { printf("FAILED: no DTLS in 20 s (ice %d)\n", (int)wrtc_ice_state(g_ice)); break; }
        WrtcAddress origin;
        int n = wrtc_udp_receive(g_u, buf, sizeof buf, &origin, 2);
        while (n > 0)
        {
            arrives(buf, (size_t)n, &origin, wrtc_now_us());
            n = wrtc_udp_receive(g_u, buf, sizeof buf, &origin, 0);
        }
        drain(wrtc_now_us());
    }
    const WrtcSctpCounters* sc = g_dc ? wrtc_sctp_counters(wrtc_dc_sctp(g_dc)) : NULL;
    const WrtcDcCounters* dcc = g_dc ? wrtc_dc_counters(g_dc) : NULL;
    printf("summary: echoes %ld (%ld bytes), channels opened by Chrome %ld (wrong parity %ld), closed %ld, received on our channel %ld\n",
           g_echoes, g_echoes_bytes, g_open_chrome, g_parity_wrong, g_closed, g_received_server);
    if (sc)
        printf("sctp: packets %lld/%lld, checksum errors %lld, tag errors %lld, DATA %lld/%lld, T3 %lld, fast %lld, SACK %lld, resets %lld, FORWARD-TSN %lld\n",
               sc->packets_sent, sc->packets_received, sc->sum_wrong, sc->tag_wrong, sc->data_sent, sc->data_received,
               sc->retransmissions_t3, sc->retransmissions_fast, sc->sacks, sc->resets, sc->forward_tsn);
    if (dcc) printf("dc: discarded %lld, invalid DCEP %lld\n", dcc->discarded, dcc->dcep_invalid);
    int ok = g_dc && sc && sc->sum_wrong == 0 && g_echoes > 0;
    wrtc_dc_destroy(g_dc);
    wrtc_dtls_destroy(g_dtls);
    wrtc_dtls_context_destroy(ctx);
    wrtc_certificate_destroy(cert);
    wrtc_ice_destroy(g_ice);
    wrtc_udp_close(g_u);
    wrtc_sdp_destroy(offer);
    wrtc_sdp_destroy(resp);
    return ok ? 0 : 1;
}
