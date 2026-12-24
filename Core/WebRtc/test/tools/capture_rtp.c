//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Captura de RTP/RTCP reais do Chrome (ferramenta da etapa 2.7; tambem o primeiro contato
//  da nossa pilha com o Chrome: ICE, DTLS-SRTP e a derivacao de chaves do GCM).
//
//  E a nossa ponta de uma conexao com o Chrome, montada so com as camadas prontas (sem a
//  conexao da 3.1): le a oferta do Chrome, escreve a resposta (setup:active, nossa impressao,
//  nosso candidato em loopback), conecta pelo nosso ICE, faz o handshake DTLS como cliente,
//  abre o SRTP com as chaves exportadas e grava em claro o RTP e o RTCP que chegam.
//  Para o Chrome mandar tambem RTCP de receptor (RR, NACK, PLI, TWCC), manda de volta um video
//  sintetico com transport-cc e mid, com buracos na sequencia e carga que nao decodifica,
//  mais SR + SDES uma vez por segundo.
//
//  Com <codec> (VP8, VP9, H264, H265, AV1), a resposta deixa no video so esse codec e o RTX
//  dele (sem RED e ULPFEC), para a etapa 2.8 receber o codec puro.
//
//  Com 'twcc' (etapa 2.10), a nossa ponta responde ao que o Chrome manda com o feedback TWCC do
//  nosso gerador (wrtc_twcc): e o que deixa a estimativa de banda dele subir.
//
//  uso: capture_rtp <oferta.sdp> <resposta.sdp> <saida.bin> <segundos> [codec|-] [twcc]
//  saida.bin: registros [tipo 1 byte: 'R' RTP, 'C' RTCP][tamanho 2 bytes][bytes em claro].
//  O resumo vai para a saida padrao (o capture_rtp.py mostra).

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "base/wrtc_base.h"
#include "base/wrtc_udp.h"
#include "base/wrtc_time.h"
#include "base/wrtc_bytes.h"
#include "crypto/wrtc_crypto.h"
#include "crypto/wrtc_dtls_engine.h"
#include "sdp/wrtc_sdp.h"
#include "ice/wrtc_ice.h"
#include "dtls/wrtc_dtls.h"
#include "srtp/wrtc_srtp.h"
#include "rtp/wrtc_rtp.h"
#include "rtp/wrtc_rtcp.h"
#include "media/congestion/wrtc_twcc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEG 1000000ULL
#define MS  1000ULL

static WrtcUdp*       g_u;
static WrtcIceAgent* g_ice;
static WrtcDtls*      g_dtls;
static WrtcSrtp*      g_srtp;
static FILE*          g_output;
static long           g_rtp, g_rtcp, g_failure_srtp, g_dtls_app, g_twcc_fb;
static WrtcTwccReceiver* g_twcc;
static uint8_t        g_twcc_ext;
static long           g_pt[128], g_type[256][32];
static int            g_ext_vista[256];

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

static void record(char type, const uint8_t* d, int n)
{
    uint8_t c[3] = { (uint8_t)type, (uint8_t)(n >> 8), (uint8_t)n };
    fwrite(c, 1, 3, g_output);
    fwrite(d, 1, (size_t)n, g_output);
}

static void send_route(const uint8_t* d, size_t n)
{
    WrtcIceRoute route;
    uint8_t tmp[2100];
    if (wrtc_ice_send(g_ice, d, n, tmp, sizeof tmp, &route) == WRTC_OK) wrtc_udp_send(g_u, route.data, route.n, &route.destination);
}

static void drain(void)
{
    uint8_t buf[2100];
    WrtcAddress d;
    WrtcIceEvent ev;
    int base, n;
    while ((n = wrtc_ice_next_send(g_ice, &base, &d, buf, sizeof buf)) > 0) wrtc_udp_send(g_u, buf, (size_t)n, &d);
    while (wrtc_ice_next_event(g_ice, &ev))
        if (ev.type == WRTC_ICE_EV_STATE) printf("ice: state %d\n", (int)ev.state);
    if (g_dtls) while ((n = wrtc_dtls_next_send(g_dtls, buf, sizeof buf)) > 0) send_route(buf, (size_t)n);
}

static void note(const uint8_t* d, int n, int rtcp)
{
    if (rtcp)
    {
        WrtcRtcpReader l;
        WrtcRtcpPacket p;
        wrtc_rtcp_reader(&l, d, (size_t)n);
        while (wrtc_rtcp_next(&l, &p) == 1) g_type[p.type][p.fmt & 31]++;
        return;
    }
    WrtcRtp p;
    if (wrtc_rtp_read(&p, d, (size_t)n) != WRTC_OK) return;
    g_pt[p.pt & 127]++;
    for (int i = 0; i < p.n_ext; i++) g_ext_vista[p.ext[i].id] = 1;
}

static void arrives(const uint8_t* d, size_t n, const WrtcAddress* origin, uint64_t now)
{
    WrtcIceEvent ev;
    uint8_t tmp[2100];
    if (wrtc_ice_receive(g_ice, 0, origin, d, n, now, &ev) != WRTC_OK || ev.type != WRTC_ICE_EV_DATA) return;
    if (wrtc_dtls_looks_like(ev.data, ev.n))
    {
        if (g_dtls && wrtc_dtls_receive(g_dtls, ev.data, ev.n, now, tmp, sizeof tmp) > 0) g_dtls_app++;
        return;
    }
    if (!g_srtp || ev.n < 12 || ev.n > sizeof tmp || ev.data[0] < 128 || ev.data[0] > 191) return;
    memcpy(tmp, ev.data, ev.n);
    int rtcp = wrtc_rtp_e_rtcp(tmp, ev.n);
    int m = rtcp ? wrtc_srtcp_unprotect(g_srtp, tmp, ev.n) : wrtc_srtp_unprotect(g_srtp, tmp, ev.n);
    if (m < 0) { g_failure_srtp++; return; }
    record(rtcp ? 'C' : 'R', tmp, m);
    if (!rtcp && g_twcc) wrtc_twcc_receiver_packet(g_twcc, tmp, (size_t)m, g_twcc_ext, now);
    note(tmp, m, rtcp);
    if (rtcp) g_rtcp++;
    else g_rtp++;
}

static int equal(const char* a, const char* b)
{
    for (; *a && *b; a++, b++) if ((*a | 0x20) != (*b | 0x20)) return 0;
    return *a == *b;
}

/* Deixa na midia so o codec pedido (o primeiro com esse nome; H.264 com packetization-mode=1,
 * VP9 com o perfil 0) e o RTX dele. Devolve o tipo de carga, ou -1 se a oferta nao tem. */
static int only_codec(WrtcSdpMedia* m, const char* codec)
{
    int e = -1;
    for (int k = 0; k < m->n_codecs && e < 0; k++)
    {
        const WrtcSdpCodec* c = &m->codecs[k];
        if (!equal(c->name, codec)) continue;
        if (equal(codec, "H264") && !strstr(c->fmtp, "packetization-mode=1")) continue;
        if (equal(codec, "VP9") && strstr(c->fmtp, "profile-id=") && !strstr(c->fmtp, "profile-id=0")) continue;
        e = k;
    }
    if (e < 0) return -1;
    WrtcSdpCodec remain[2];
    char apt[16];
    int n = 0;
    remain[n++] = m->codecs[e];
    snprintf(apt, sizeof apt, "apt=%d", m->codecs[e].pt);
    for (int k = 0; k < m->n_codecs && n < 2; k++)
        if (equal(m->codecs[k].name, "rtx") && strcmp(m->codecs[k].fmtp, apt) == 0) remain[n++] = m->codecs[k];
    memcpy(m->codecs, remain, (size_t)n * sizeof remain[0]);
    m->n_codecs = n;
    return remain[0].pt;
}

static int ext_id(const WrtcSdpMedia* m, const char* uri)
{
    for (int i = 0; i < m->n_ext; i++) if (strcmp(m->ext[i].uri, uri) == 0) return m->ext[i].id;
    return 0;
}

int main(int argc, char** argv)
{
    if (argc < 5) { fprintf(stderr, "usage: capture_rtp <offer.sdp> <answer.sdp> <output.bin> <seconds> [codec]\n"); return 2; }
    platform_init();
    int seconds = atoi(argv[4]);
    const char* codec = argc > 5 && strcmp(argv[5], "-") != 0 ? argv[5] : NULL;
    int with_twcc = argc > 6 && strcmp(argv[6], "twcc") == 0;
    size_t n_offer = 0;
    char* text = read_file(argv[1], &n_offer);
    if (!text) { fprintf(stderr, "no offer\n"); return 1; }
    WrtcSdp* offer = wrtc_sdp_create();
    WrtcSdp* resp = wrtc_sdp_create();
    if (wrtc_sdp_read(offer, text, n_offer) != WRTC_OK || wrtc_sdp_read(resp, text, n_offer) != WRTC_OK) { fprintf(stderr, "invalid offer\n"); return 1; }
    free(text);

    /* socket em loopback (o Chrome precisa de --allow-loopback-in-peer-connection) */
    WrtcAddress local;
    int error = 0;
    wrtc_address_loopback(&local, 4, 0);
    g_u = wrtc_udp_open(&local, &error);
    if (!g_u) { fprintf(stderr, "socket %d\n", error); return 1; }
    wrtc_udp_local(g_u, &local);

    WrtcIceConfig icfg;
    memset(&icfg, 0, sizeof icfg);
    g_ice = wrtc_ice_create(&icfg);                          /* controlado: o Chrome ofereceu */
    wrtc_ice_add_base(g_ice, &local);
    wrtc_ice_gather(g_ice, wrtc_now_us());
    const WrtcSdpMedia* m0 = &offer->medias[0];
    wrtc_ice_remote_credentials(g_ice, m0->ice_ufrag, m0->ice_pwd, wrtc_now_us());
    int remotes = 0;
    for (int i = 0; i < offer->n_medias; i++)
        for (int k = 0; k < offer->medias[i].n_candidates; k++)
            if (wrtc_ice_add_remote(g_ice, &offer->medias[i].candidates[k], wrtc_now_us()) == WRTC_OK) remotes++;
    wrtc_ice_end_of_remote_candidates(g_ice);

    WrtcCertificate* cert = wrtc_certificate_generate();
    WrtcDtlsContext* ctx = wrtc_dtls_context_create(cert);

    /* resposta: a oferta espelhada, com as nossas credenciais, impressao, papel e candidato */
    WrtcSdpCandidate our;
    wrtc_ice_local_candidate(g_ice, 0, &our);
    uint32_t ssrc_video = 0x5EED0001u;
    int mid_ext = 0, twcc_ext = 0, abs_ext = 0, pt_video = -1;
    char mid_video[32] = "";
    resp->session_id = 4242424242ULL;
    resp->session_version = 2;
    for (int i = 0; i < resp->n_medias; i++)
    {
        WrtcSdpMedia* m = &resp->medias[i];
        strcpy(m->ice_ufrag, wrtc_ice_ufrag(g_ice));
        strcpy(m->ice_pwd, wrtc_ice_pwd(g_ice));
        m->ice_trickle = 0;
        strcpy(m->fp_alg, "sha-256");
        strcpy(m->fp, wrtc_certificate_fingerprint(cert));
        m->setup = WRTC_SDP_ACTIVE;
        m->n_ssrc = 0;
        m->n_groups = 0;
        m->msid[0] = 0;
        m->n_candidates = 1;
        m->candidates[0] = our;
        m->end_of_candidates = 1;
        if (m->type == WRTC_SDP_VIDEO && pt_video < 0)
        {
            m->direction = WRTC_SDP_SENDRECV;
            strcpy(m->msid, "wrtc-flow wrtc-video");
            m->n_ssrc = 1;
            m->ssrc[0].ssrc = ssrc_video;
            strcpy(m->ssrc[0].cname, "wrtc-capture");
            strcpy(m->ssrc[0].msid, "wrtc-flow wrtc-video");
            if (codec && (pt_video = only_codec(m, codec)) < 0) { printf("the browser did not offer %s\n", codec); return 3; }
            if (!codec) pt_video = m->n_codecs ? m->codecs[0].pt : 96;
            strcpy(mid_video, m->mid);
            mid_ext = ext_id(m, "urn:ietf:params:rtp-hdrext:sdes:mid");
            twcc_ext = ext_id(m, "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01");
            abs_ext = ext_id(m, "http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time");
        }
        else m->direction = WRTC_SDP_RECVONLY;
    }
    strcpy(resp->ice_ufrag, wrtc_ice_ufrag(g_ice));
    strcpy(resp->ice_pwd, wrtc_ice_pwd(g_ice));
    strcpy(resp->fp_alg, "sha-256");
    strcpy(resp->fp, wrtc_certificate_fingerprint(cert));
    resp->setup = WRTC_SDP_ACTIVE;
    static char text_resp[65536];
    int nr = wrtc_sdp_write(resp, text_resp, sizeof text_resp);
    FILE* fr = fopen(argv[2], "wb");
    if (nr <= 0 || !fr) { fprintf(stderr, "answer %d\n", nr); return 1; }
    fwrite(text_resp, 1, (size_t)nr, fr);
    fclose(fr);
    printf("answer written (%d bytes); %d Chrome candidates; ours %s:%u; video pt %d, mid ext %d, twcc ext %d\n",
           nr, remotes, our.address, our.port, pt_video, mid_ext, twcc_ext);
    fflush(stdout);

    if (with_twcc && twcc_ext)
    {
        WrtcTwccReceiverConfig tc;
        memset(&tc, 0, sizeof tc);
        tc.local_ssrc = ssrc_video;
        tc.ssrc_media = 0;                              /* o SSRC do que chega (o libwebrtc exige um SSRC dele) */
        g_twcc = wrtc_twcc_receiver_create(&tc);
        g_twcc_ext = (uint8_t)twcc_ext;
    }
    g_output = fopen(argv[3], "wb");
    if (!g_output) return 1;
    uint64_t start = wrtc_now_us(), end = 0, next_video = 0, next_sr = 0;
    uint16_t seq = 1000, twcc = 0;
    uint32_t ts = 90000, sent = 0, octets = 0;
    int dtls_ok = 0;
    uint8_t buf[2100];
    while (1)
    {
        uint64_t now = wrtc_now_us();
        wrtc_ice_tick(g_ice, now);
        if (!g_dtls && wrtc_ice_state(g_ice) == WRTC_ICE_CONNECTED)
        {
            WrtcDtlsConfig dc;
            memset(&dc, 0, sizeof dc);
            dc.client = 1;                                 /* setup:active */
            dc.alg_remote = m0->fp_alg;
            dc.fingerprint_remote = m0->fp;
            g_dtls = wrtc_dtls_create(ctx, &dc);
            wrtc_dtls_init(g_dtls, now);
            printf("ice connected in %llu ms; DTLS starting\n", (unsigned long long)((now - start) / MS));
        }
        if (g_dtls) wrtc_dtls_tick(g_dtls, now);
        if (g_dtls && !dtls_ok && wrtc_dtls_state(g_dtls) == WRTC_DTLS_CONNECTED)
        {
            WrtcSrtpKeys k;
            dtls_ok = 1;
            wrtc_dtls_srtp_keys(g_dtls, &k);
            g_srtp = wrtc_srtp_create(k.profile, k.local_key, k.local_salt, k.remote_key, k.remote_salt);
            end = now + (uint64_t)seconds * SEG;
            next_video = next_sr = now;
            printf("dtls connected in %llu ms (%s), SRTP profile %d\n", (unsigned long long)((now - start) / MS),
                   wrtc_dtls_engine_version(wrtc_dtls_get_engine(g_dtls)), k.profile);
        }
        if (g_dtls && wrtc_dtls_state(g_dtls) == WRTC_DTLS_FAILED) { printf("dtls FAILED: %s\n", wrtc_dtls_reason(g_dtls)); break; }
        if (g_srtp && now >= next_video)
        {
            /* video sintetico: 1 de cada 10 nao sai (NACK), carga que nao decodifica (PLI) */
            uint8_t payload[300], t16[2], t24[3];
            WrtcRtp p;
            memset(&p, 0, sizeof p);
            p.pt = (uint8_t)pt_video;
            p.marker = 1;
            p.seq = seq++;
            p.ts = (ts += 3000);
            p.ssrc = ssrc_video;
            if (mid_ext) wrtc_rtp_put_ext(&p, (uint8_t)mid_ext, mid_video, (uint8_t)strlen(mid_video));
            uint32_t ast = (uint32_t)((((now / 1000) << 18) / 1000) & 0xFFFFFF);
            t24[0] = (uint8_t)(ast >> 16); t24[1] = (uint8_t)(ast >> 8); t24[2] = (uint8_t)ast;
            if (abs_ext) wrtc_rtp_put_ext(&p, (uint8_t)abs_ext, t24, 3);
            wrtc_put_be16(t16, twcc++);
            if (twcc_ext) wrtc_rtp_put_ext(&p, (uint8_t)twcc_ext, t16, 2);
            payload[0] = 0x10;
            for (size_t i = 1; i < sizeof payload; i++) payload[i] = (uint8_t)(i * 37 + seq);
            p.payload = payload;
            p.n_payload = sizeof payload;
            int n = wrtc_rtp_write(&p, buf, sizeof buf);
            if (n > 0 && p.seq % 10 != 7)
            {
                int m = wrtc_srtp_protect(g_srtp, buf, (size_t)n, sizeof buf);
                if (m > 0) { send_route(buf, (size_t)m); sent++; octets += sizeof payload; }
            }
            next_video += 33 * MS;
        }
        if (g_srtp && now >= next_sr)
        {
            WrtcRtcpWriter w;
            wrtc_rtcp_writer(&w, buf, sizeof buf);
            wrtc_rtcp_put_sr(&w, ssrc_video, wrtc_ntp_now(), ts, sent, octets, NULL, 0);
            wrtc_rtcp_put_cname(&w, ssrc_video, "wrtc-capture");
            int m = w.error ? -1 : wrtc_srtcp_protect(g_srtp, buf, w.n, sizeof buf);
            if (m > 0) send_route(buf, (size_t)m);
            next_sr += SEG;
        }
        if (g_twcc && g_srtp && wrtc_twcc_receiver_deadline(g_twcc, now) <= now)
        {
            /* feedback TWCC do que o Chrome mandou (RTCP reduzido: o Chrome ofereceu rtcp-rsize) */
            WrtcRtcpWriter w;
            wrtc_rtcp_writer(&w, buf, sizeof buf);
            int k = wrtc_twcc_receiver_rtcp(g_twcc, now, &w, 0);
            int m = k > 0 && !w.error ? wrtc_srtcp_protect(g_srtp, buf, w.n, sizeof buf) : -1;
            if (m > 0) { send_route(buf, (size_t)m); g_twcc_fb += k; }
        }
        drain();
        if (end && now >= end) break;
        if (!end && now - start > 20 * SEG) { printf("FAILED: no DTLS in 20 s (ice %d)\n", (int)wrtc_ice_state(g_ice)); break; }
        WrtcAddress origin;
        int n = wrtc_udp_receive(g_u, buf, sizeof buf, &origin, 2);
        while (n > 0)
        {
            arrives(buf, (size_t)n, &origin, wrtc_now_us());
            n = wrtc_udp_receive(g_u, buf, sizeof buf, &origin, 0);
        }
        drain();
    }
    fclose(g_output);

    printf("captured: %ld RTP, %ld RTCP; SRTP failures: %ld; sent: %u RTP\n", g_rtp, g_rtcp, g_failure_srtp, sent);
    for (int i = 0; i < 128; i++) if (g_pt[i]) printf("  RTP pt %d: %ld\n", i, g_pt[i]);
    for (int t = 0; t < 256; t++)
        for (int f = 0; f < 32; f++)
            if (g_type[t][f]) printf("  RTCP type %d fmt %d: %ld\n", t, f, g_type[t][f]);
    if (g_twcc) printf("  TWCC feedbacks sent: %ld\n", g_twcc_fb);
    wrtc_twcc_receiver_destroy(g_twcc);
    printf("  extensoes vistas:");
    for (int i = 0; i < 256; i++) if (g_ext_vista[i]) printf(" %d", i);
    printf("\n");
    wrtc_srtp_destroy(g_srtp);
    wrtc_dtls_destroy(g_dtls);
    wrtc_dtls_context_destroy(ctx);
    wrtc_certificate_destroy(cert);
    wrtc_ice_destroy(g_ice);
    wrtc_udp_close(g_u);
    wrtc_sdp_destroy(offer);
    wrtc_sdp_destroy(resp);
    return g_rtp > 0 && g_rtcp > 0 ? 0 : 1;
}
