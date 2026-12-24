//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  direct_client (etapa 6.7): o papel cliente da sessao direta para os testes de campo. Conecta no
//  direct_server (ou no appserver), recebe as amostras marcadas e confere tudo (direct_sample.h):
//  numeros e CRC dos quadros, objeto no quadro certo, audio continuo, bipes e a defasagem bipe x
//  video, mensagens em ordem. Linha por segundo; resumo no fim (--json: uma linha RESULTADO {...}).
//  Saida 0 se tudo confere.
//
//  Com --loss/--delay/--delay-variation ou --profile (rede de radio, 6.8: radio_profiles.h), a midia passa
//  por um proxy UDP no proprio processo (testes locais: o proxy escuta em 127.0.0.1). Atraso de
//  ponta a ponta de cada quadro: da captura (pelo SR) ate chegar (mesma maquina, mesmo relogio).
//  --series grava uma linha por segundo (CSV) para medir a adaptacao da taxa.
//
//  uso: direct_client [--server 127.0.0.1:5440] [--fingerprint AA:BB:..|--no-tls] [--modes ...] [--fec auto|sem]
//                      [--duration s] [--json] [--quiet] [--loss pm] [--delay ms] [--delay-variation ms]
//                      [--profile nome] [--series arquivo.csv] [--send "texto"]
//  --send: manda a mensagem pelo canal de controle na metade da duracao (6.9: "open <id>" troca o
//  video da sessao no appserver); a resposta do servidor ("opened <id>" ou "could not open <id>") vai no
//  resumo e no RESULTADO, fora da conferencia das mensagens.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "direct/wrtc_direct.h"
#include "direct/wrtc_direct_diag.h"
#include "direct/wrtc_stream_client.h"
#include "srtp/wrtc_protection.h"
#include "media/wrtc_format.h"
#include "base/wrtc_time.h"
#include "direct_sample.h"
#include "test_proxy_udp.h"
#include "radio_profiles.h"
#include "media/wrtc_sync.h"
#include "xplatbase.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct Options
{
    const char* server;
    const char* fingerprint;
    int         tls, modes, fec, json, quiet;
    double      duration;
    uint32_t    loss_pm, delay_ms, variation_ms;
    int         proxy;
    const char* profile;
    const char* series;
    const char* send_msg;
    const char* api;           /* --api http://host:port: the server and fingerprint come from POST /api/stream */
    const char* url;           /* --url: the source (file:<id>, camera:[dev]); default camera: */
    int         duration_given;
} Options;

static char g_response[80];
static char g_open[64];        /* from the plan: what the session asks right after it opens ("open camera") */
static char g_server_buf[300], g_fp_buf[160];

/* atraso de ponta a ponta do video: histograma de 5 ms ate 5 s, e o maior de cada segundo */
#define DELAY_RANGES 1000
static long long g_delay[DELAY_RANGES + 1], g_delay_n;
static double    g_delay_max_ms, g_delay_seg_max_ms;

/* O agora em NTP para o atraso, sem os saltos do relogio de parede: no WSL2, com o relogio do host
 * 4 min fora do NTP, o ajuste de hora o leva e traz de volta a cada ~5 s (por 200-500 ms). Fica o
 * deslocamento parede - monotonico que durou 2 s sem saltar; ate haver um, nao ha medida (0). */
static int now_ntp_us(int64_t* now)
{
    static int64_t offset, cand;
    static uint64_t cand_since;
    static int has, has_cand;
    uint64_t mono = wrtc_now_us();
    int64_t d = wrtc_ntp_to_us(wrtc_ntp_now()) - (int64_t)mono;
    if (!has_cand || d - cand >= 1000000 || cand - d >= 1000000) { cand_since = mono; has_cand = 1; }
    cand = d;
    if (mono - cand_since >= 2000000u) { offset = d; has = 1; }
    if (!has) return 0;
    *now = (int64_t)mono + offset;
    return 1;
}

static void note_delay(int64_t cap_ntp_us)
{
    int64_t now;
    if (cap_ntp_us < 0 || !now_ntp_us(&now)) return;
    double ms = (double)(now - cap_ntp_us) / 1000.0;
    if (ms < 0) ms = 0;
    int f = (int)(ms / 5.0);
    g_delay[f > DELAY_RANGES ? DELAY_RANGES : f]++;
    g_delay_n++;
    if (ms > g_delay_max_ms) g_delay_max_ms = ms;
    if (ms > g_delay_seg_max_ms) g_delay_seg_max_ms = ms;
}

static double delay_quantile(double q)
{
    long long target = (long long)(q * (double)g_delay_n), sum = 0;
    for (int i = 0; i <= DELAY_RANGES; i++) { sum += g_delay[i]; if (sum > target) return i * 5.0 + 2.5; }
    return 0;
}

static Options          g_o;
static DaCheck   g_c;
static WrtcDirect*     g_d;
static ProxyUdp*       g_px;
static int             g_fv = -1, g_fa = -1, g_fo = -1, g_state, g_flows, g_channel_dropped, g_channel_voltou, g_states_without_traffic;
static volatile int    g_stop;

static void to(int s) { (void)s; g_stop = 1; }

static void cb(WrtcDirect* d, const WrtcDirectEvent* e, void* u)
{
    (void)u;
    switch (e->type)
    {
        case WRTC_DIRECT_EV_FLOWS:
        {
            WrtcDirectFlow f[WRTC_DIRECT_MAX_FLOWS];
            int n = wrtc_direct_flows(d, f, WRTC_DIRECT_MAX_FLOWS);
            for (int i = 0; i < n; i++)
            {
                if (f[i].flow_dir != WRTC_DIRECT_FROM_SERVER) continue;
                if (f[i].type == WRTC_DIRECT_VIDEO && g_fv < 0) g_fv = i;
                if (f[i].type == WRTC_DIRECT_AUDIO && g_fa < 0) g_fa = i;
                if (f[i].type == WRTC_DIRECT_OBJECT && g_fo < 0) g_fo = i;
            }
            if (g_px)
            {
                WrtcAddress r;
                if (wrtc_direct_diag_udp_remote(d, &r) == WRTC_OK) proxy_udp_destination(g_px, 1, &r);
            }
            WrtcDirectStats st;
            wrtc_direct_stats(d, &st);
            printf("session %u: %d flows (video %d, audio %d, object %d), protection %s\n", st.id, n, g_fv, g_fa, g_fo, wrtc_protection_text(st.mode));
            g_flows = 1;
            if (g_open[0] && wrtc_direct_message(d, g_open, strlen(g_open)) == WRTC_OK) printf("asked '%s'\n", g_open);
            break;
        }
        case WRTC_DIRECT_EV_STATE:
            g_state = e->state;
            if (e->state == WRTC_DIRECT_NO_TRAFFIC) g_states_without_traffic++;
            printf("state: %s%s\n", wrtc_direct_state_text(e->state), e->state >= WRTC_DIRECT_CLOSED ? (e->reason >= 0 ? " (by the other side)" : " (prazo)") : "");
            break;
        case WRTC_DIRECT_EV_FRAME:
            if (e->flow == g_fv)
            {
                da_conf_video(&g_c, e->data, e->n, e->ts, e->capture_ntp_us);
                note_delay(e->capture_ntp_us);
            }
            else if (e->flow == g_fa) da_conf_audio(&g_c, e->data, e->n, e->ts, e->capture_ntp_us);
            break;
        case WRTC_DIRECT_EV_OBJECT: if (e->flow == g_fo) da_conf_object(&g_c, e->object_type, e->ts_ref, e->data, e->n); break;
        case WRTC_DIRECT_EV_MESSAGE:
            if ((g_o.send_msg || g_open[0]) && ((e->n > 7 && !memcmp(e->data, "opened ", 7)) || (e->n > 15 && !memcmp(e->data, "could not open ", 15))))
                snprintf(g_response, sizeof g_response, "%.*s", (int)(e->n < 79 ? e->n : 79), (const char*)e->data);
            else da_conf_message(&g_c, e->data, e->n);
            break;
        case WRTC_DIRECT_EV_CHANNEL:
            if (e->channel_ok) g_channel_voltou++; else g_channel_dropped++;
            printf("control channel %s\n", e->channel_ok ? "back" : "caiu");
            break;
        default: break;
    }
}

static int use(void)
{
    fprintf(stderr, "usage: direct_client [--server 127.0.0.1:5440] [--fingerprint AA:BB:..|--no-tls] [--modes ...] [--fec auto|none]\n"
                    "                     [--duration s] [--json] [--quiet] [--loss pm] [--delay ms] [--delay-variation ms]\n"
                    "                     [--profile name] [--series file.csv] [--api http://host:port [--url camera:|file:<id>]]\n");
    int n;
    const ProfileRadio* f = profiles_radio(&n);
    for (int i = 0; i < n; i++) fprintf(stderr, "  profile %-14s %4.0f s: %s\n", f[i].name, f[i].length_ms / 1000.0, f[i].description);
    return 2;
}

static int address(const char* t, WrtcAddress* e)
{
    char ip[128];
    const char* p = strrchr(t, ':');
    if (!p || (size_t)(p - t) >= sizeof ip) return WRTC_ERROR_ARGUMENT;
    memcpy(ip, t, (size_t)(p - t));
    ip[p - t] = 0;
    return wrtc_address_from_text(e, ip, (uint16_t)atoi(p + 1));
}

static int modes_of(const char* t)
{
    int m = 0;
    if (strstr(t, "ciphered")) m |= WRTC_PROTECTION_CIPHERED;
    if (strstr(t, "authenticated")) m |= WRTC_PROTECTION_AUTHENTICATED;
    if (strstr(t, "verified")) m |= WRTC_PROTECTION_VERIFIED;
    if (strstr(t, "open")) m |= WRTC_PROTECTION_OPEN;
    return m;
}

int main(int argc, char** argv)
{
    memset(&g_o, 0, sizeof g_o);
    g_o.server = "127.0.0.1:5440";
    g_o.tls = 1;
    g_o.fec = WRTC_DIRECT_FEC_ROWS | WRTC_DIRECT_FEC_2D;
    g_o.duration = 10;
    for (int i = 1; i < argc; i++)
    {
        const char* a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--no-tls")) g_o.tls = 0;
        else if (!strcmp(a, "--json")) g_o.json = 1;
        else if (!strcmp(a, "--quiet")) g_o.quiet = 1;
        else if (!v) return use();
        else if (!strcmp(a, "--server")) { g_o.server = v; i++; }
        else if (!strcmp(a, "--fingerprint")) { g_o.fingerprint = v; i++; }
        else if (!strcmp(a, "--modes")) { g_o.modes = modes_of(v); i++; }
        else if (!strcmp(a, "--fec")) { g_o.fec = strcmp(v, "none") ? WRTC_DIRECT_FEC_ROWS | WRTC_DIRECT_FEC_2D : 0; i++; }
        else if (!strcmp(a, "--duration")) { g_o.duration = atof(v); g_o.duration_given = 1; i++; }
        else if (!strcmp(a, "--loss")) { g_o.loss_pm = (uint32_t)atoi(v); g_o.proxy = 1; i++; }
        else if (!strcmp(a, "--delay")) { g_o.delay_ms = (uint32_t)atoi(v); g_o.proxy = 1; i++; }
        else if (!strcmp(a, "--delay-variation")) { g_o.variation_ms = (uint32_t)atoi(v); g_o.proxy = 1; i++; }
        else if (!strcmp(a, "--profile")) { g_o.profile = v; g_o.proxy = 1; i++; }
        else if (!strcmp(a, "--series")) { g_o.series = v; i++; }
        else if (!strcmp(a, "--send")) { g_o.send_msg = v; i++; }
        else if (!strcmp(a, "--api")) { g_o.api = v; i++; }
        else if (!strcmp(a, "--url")) { g_o.url = v; i++; }
        else return use();
    }
    if (g_o.api)
    {
        /* stream by URL (8.6): the server says where the RTC direct session is and how to ask for the source */
        char body[700], ans[16384], kind[32] = "", tls[8] = "", msg[240] = "";
        snprintf(body, sizeof body, "{\"url\":\"%s\",\"client\":\"native\"}", g_o.url ? g_o.url : "camera:");
        wrtc_network_init();
        int status = stream_client_http(g_o.api, "POST", "/api/stream", body, ans, sizeof ans);
        stream_client_json_text(ans, "connect", "kind", kind, sizeof kind);
        if (status != 200 || strcmp(kind, "rtc-direct"))
        {
            stream_client_json_text(ans, NULL, "message", msg, sizeof msg);
            fprintf(stderr, "the server refused %s (HTTP %d): %s\n", g_o.url ? g_o.url : "camera:", status, msg[0] ? msg : "no answer");
            return 1;
        }
        stream_client_json_text(ans, "connect", "server", g_server_buf, sizeof g_server_buf);
        stream_client_json_text(ans, "connect", "fingerprint", g_fp_buf, sizeof g_fp_buf);
        stream_client_json_text(ans, "connect", "tls", tls, sizeof tls);
        stream_client_json_text(ans, "connect", "open", g_open, sizeof g_open);
        g_o.server = g_server_buf;
        g_o.tls = !strcmp(tls, "true");
        g_o.fingerprint = g_o.tls ? g_fp_buf : NULL;
        printf("plan: %s -> rtc-direct at %s%s%s\n", g_o.url ? g_o.url : "camera:", g_o.server, g_o.tls ? " (TLS)" : "", g_open[0] ? ", asks the camera" : "");
    }
    if (g_o.tls && !g_o.fingerprint) { fprintf(stderr, "with TLS (default) pass --fingerprint (the one the server writes), or --no-tls\n"); return 2; }
    const ProfileRadio* profile = g_o.profile ? profile_radio(g_o.profile) : NULL;
    if (g_o.profile && !profile) { fprintf(stderr, "unknown profile: %s\n", g_o.profile); return use(); }
    if (profile && !g_o.duration_given) g_o.duration = profile->length_ms / 1000.0 + 6;    /* o perfil e mais 6 s limpos (a ultima fase dele fica) */
    FILE* series = g_o.series ? fopen(g_o.series, "w") : NULL;
    if (g_o.series && !series) { fprintf(stderr, "could not create %s\n", g_o.series); return 2; }
    if (series) fprintf(series, "t,state,channel,step,video_q,video_kbps,missing,corrupted,audio_q,audio_lost,objects,matched,delay_max_ms,fec_rec,nacks,packets_v,lost_v,plis,frames_v\n");
    platform_init();
    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGINT, to);
    wrtc_network_init();
    WrtcAddress srv;
    if (address(g_o.server, &srv) != WRTC_OK) { fprintf(stderr, "invalid server: %s\n", g_o.server); return 2; }
    da_conf_init(&g_c);
    WrtcEngine* m = wrtc_engine_create(NULL);
    if (g_o.proxy)
    {
        g_px = proxy_udp_create(20261104u);
        ProxyUdpLink e;
        memset(&e, 0, sizeof e);
        e.loss_pm = g_o.loss_pm;
        e.delay_us = g_o.delay_ms * 1000u;
        e.variation_us = g_o.variation_ms * 1000u;
        if (g_px) proxy_udp_both(g_px, &e);
    }
    WrtcDirectConfig c;
    memset(&c, 0, sizeof c);
    c.callback = cb;
    c.modes = g_o.modes;
    c.fec = g_o.fec;
    c.fingerprint_server = g_o.tls ? g_o.fingerprint : NULL;
    g_d = m ? wrtc_direct_connect(m, &srv, &c) : NULL;
    if (!g_d) { fprintf(stderr, "could not create the session\n"); return 1; }
    if (g_px)
    {
        /* o proxy entrega ao nosso UDP pelo loopback; a nossa midia vai para ele */
        WrtcAddress ul, lo;
        if (wrtc_direct_diag_udp_local(g_d, &ul) == WRTC_OK) { wrtc_address_loopback(&lo, 4, ul.port); proxy_udp_destination(g_px, 0, &lo); }
        wrtc_direct_diag_fixed_destination(g_d, proxy_udp_address(g_px, 0));
        if (profile) { profile_radio_apply(g_px, profile); printf("local proxy: profile %s (%.0f s): %s\n", profile->name, profile->length_ms / 1000.0, profile->description); }
        else printf("local proxy: loss %u per thousand, delay %u ms, jitter %u ms (each direction)\n", g_o.loss_pm, g_o.delay_ms, g_o.variation_ms);
    }
    uint64_t start = wrtc_now_us(), next = start + 1000000u;
    DaCount ant;
    memset(&ant, 0, sizeof ant);
    WrtcDirectStats st0;
    memset(&st0, 0, sizeof st0);
    int seg = 0, send_done = 0;
    while (!g_stop && (g_o.duration <= 0 || wrtc_now_us() - start < (uint64_t)(g_o.duration * 1e6)))
    {
        wrtc_engine_events(m, 20);
        if (g_state == WRTC_DIRECT_FAILED || g_state == WRTC_DIRECT_CLOSED) break;
        if (g_o.send_msg && g_flows && !send_done && wrtc_now_us() - start >= (uint64_t)(g_o.duration * 5e5))
        {
            send_done = wrtc_direct_message(g_d, g_o.send_msg, strlen(g_o.send_msg)) == WRTC_OK;
            if (send_done) printf("mandou '%s'\n", g_o.send_msg);
        }
        if (wrtc_now_us() < next) continue;
        next += 1000000u;
        seg++;
        WrtcDirectStats st;
        if (wrtc_direct_stats(g_d, &st) != WRTC_OK) continue;
        const DaCount* k = &g_c.c;
        long long unique = k->video - k->corrompidos - k->repeated;
        /* midia real (sem o SEI): o que falta e o objeto que ficou sem o quadro */
        long long missing = g_c.real ? k->without_frame : k->has_video ? (long long)(k->largest - k->first + 1) - unique : 0;
        const WrtcDirectFlowStats* fv = g_fv >= 0 ? &st.flows[g_fv] : NULL;
        int of_step = g_px ? proxy_udp_step(g_px, NULL) : -1;
        if (!g_o.quiet)
            printf("%3ds %-11s channel %-5s | video %3lld/s %5lld kbit/s missing %lld corrupted %lld max delay %.0f ms | audio %3lld/s lost %lld beeps %lld offset %.2f ms |"
                   " objects %lld matched %lld | fec rec %lld nack %lld%s\n",
                   seg, wrtc_direct_state_text(st.state), st.channel_ok ? "ok" : "caido", k->video - ant.video, (k->video_bytes - ant.video_bytes) * 8 / 1000,
                   missing, k->corrompidos, g_delay_seg_max_ms, k->audio - ant.audio, k->audio_lost, k->bipes, k->skew_max_us / 1000.0, k->objects - ant.objects,
                   k->matched, fv ? fv->recovered_fec : 0, fv ? fv->nacks_tx : 0, of_step >= 0 ? "" : "");
        if (series)
            fprintf(series, "%d,%d,%d,%d,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%.1f,%lld,%lld,%lld,%lld,%lld,%lld\n", seg, st.state, st.channel_ok, of_step, k->video - ant.video,
                    (k->video_bytes - ant.video_bytes) * 8 / 1000, missing, k->corrompidos, k->audio - ant.audio, k->audio_lost, k->objects - ant.objects,
                    k->matched, g_delay_seg_max_ms, fv ? fv->recovered_fec : 0, fv ? fv->nacks_tx : 0, fv ? fv->packets_rec : 0, fv ? fv->lost_count : 0,
                    fv ? fv->plis_tx : 0, fv ? fv->frames_rec : 0);
        g_delay_seg_max_ms = 0;
        ant = *k;
        st0 = st;
    }
    da_conf_close(&g_c);
    char reason[96], json[1024];
    int ok = da_conf_ok(&g_c, 5.0, reason, sizeof reason) && g_flows && g_state != WRTC_DIRECT_FAILED;
    if (!g_flows) snprintf(reason, sizeof reason, "the session did not open");
    WrtcDirectStats st;
    if (wrtc_direct_stats(g_d, &st) != WRTC_OK) st = st0;
    da_conf_json(&g_c, json, sizeof json);
    const DaCount* k = &g_c.c;
    printf("summary: %s | video %lld (lost %lld, corrupted %lld, IDR %lld) audio %lld (lost %lld) beeps %lld (max offset %.2f ms at %lld)"
           "objects %lld (matched %lld, without frame %lld, wrong %lld) messages %lld | resumes %d, no traffic %d time(s)\n",
           reason, k->video, k->lost_count, k->corrompidos, k->keys, k->audio, k->audio_lost, k->bipes, k->skew_max_us / 1000.0, k->pairs, k->objects,
           k->matched, k->without_frame, k->object_wrong, k->messages, st.resumptions, g_states_without_traffic);
    if (g_o.send_msg) printf("answer to '%s': %s\n", g_o.send_msg, g_response[0] ? g_response : "(none)");
    if (g_o.json)
    {
        size_t n = strlen(json);
        if (n && json[n - 1] == '}') json[n - 1] = 0;
        printf("RESULT %s,\"ok\":%d,\"reason\":\"%s\",\"mode\":%d,\"resumptions\":%d,\"no_traffic\":%d,\"channel_dropped\":%d,\"fec_recovered\":%lld,\"seconds\":%d,"
               "\"final_state\":%d,\"delay_p50_ms\":%.1f,\"delay_p95_ms\":%.1f,\"delay_max_ms\":%.1f,\"reply\":\"%s\"}\n",
               json, ok, reason, st.mode, st.resumptions, g_states_without_traffic, g_channel_dropped, g_fv >= 0 ? st.flows[g_fv].recovered_fec : 0, seg,
               (int)st.state, delay_quantile(0.5), delay_quantile(0.95), g_delay_max_ms, g_response);
    }
    if (series) fclose(series);
    wrtc_direct_close(g_d);
    wrtc_engine_destroy(m);
    if (g_px) proxy_udp_destroy(g_px);
    return ok ? 0 : 1;
}
