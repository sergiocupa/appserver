//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Ponta WebRTC do servidor de sinalizacao 4.1. O controle usa UDP em
//  loopback: O/oferta, A/oferta remota, R/resposta remota, C/candidato,
//  F/fim de candidatos e Q/sair. Eventos: O, A, C, F, S/estado, X/erro,
//  P/pronto. O HTTP e a pagina ficam em signaling.py.
//
//  Midia (4.3 a 4.6), com argumentos opcionais separados por espaco:
//    V [codec [perfil arquivo fps]]  manda video marcado (codec h264 vp8 vp9 av1 h265; perfil
//                                    do H.264 em hexa: 0, 42, 4d, 64; arquivo em data/media)
//    U [codec [perfil]]              recebe video nesse codec (results/received.264)
//    H [codec [arquivo]]             manda e recebe audio: opus, opus2 (estereo), pcmu, pcma
//    M epoca                          4.7: antes de cada quadro, metadados pelo canal (objeto com
//                                    epoca, PTS e numero do quadro; legendas com inicio e fim)
//    N perda_pm atraso_us jitter_us  4.8: proxy UDP (test_proxy_udp.c) entre o Chrome e a ponta,
//                                    nos dois sentidos; o 1o N vem antes da sinalizacao (os
//                                    nossos candidatos e SDP passam a apontar para o proxy e os
//                                    do Chrome sao descartados: so o proxy liga os dois)
//    G [segundos]                    manda o video; com segundos, em laco ate la (numeros 0..N-1
//                                    repetidos) e um evento T por segundo com as estatisticas
//    L                                4.9: servidor TURN dos testes (test_turn_server.c) em dois
//                                    sockets reais; responde "L porta" (usuario chrome, senha senha49)
//    Z                                4.9: reinicio do ICE pela ponta: nova oferta (evento O)
//    W                                4.9: troca de rede da ponta (socket novo) e reinicio: evento O
//    K perfil                         6.8: aplica um perfil de rede de radio (radio_profiles.h) no proxy
//                                    (precisa do N antes); responde "K" ou erro
//  Argumentos: <porta-local> <porta-pagina> [proxy] [radio]; "radio" (6.8) cria a conexao com os
//  prazos de radio do ICE e do SCTP (wrtc_connection_config_radio).

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "connection/wrtc_connection.h"
#include "test_proxy_udp.h"
#include "radio_profiles.h"
#include "test_turn_server.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "memory_pool.h"
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#endif

#define SDP_CAP 65536

typedef struct Server
{
    WrtcUdp* sig;
    WrtcAddress destination;
    WrtcEngine* engine;
    WrtcConnection* connection;
    int connected;
    int track_video;                     /* a que manda (V) */
    int track_rx;                        /* a que recebe (U); a mesma conexao pode ter as duas */
    int video_active;
    int video_index;
    int video_total;
    int video_fps;
    uint64_t video_start;
    uint8_t* video_data;
    size_t video_tam;
    struct { size_t pos, n; } frames[400];
    FILE* received;
    FILE* received_audio;
    FILE* time_video;
    FILE* time_audio;
    int received_count;
    int track_audio;
    int channel;                            /* o canal de dados aberto pela pagina (-1 = nenhum) */
    int meta_epoch;                       /* 4.7: epoca inicial dos metadados (0 = desligado) */
    uint32_t meta_ts[400];                /* 4.7: PTS de cada quadro mandado */
    ProxyUdp* proxy;                      /* 4.8 */
    ServTurn* turn;                       /* 4.9 */
    WrtcUdp* turn_srv, *turn_relay;
    uint64_t loop_ate;                    /* 4.8: video em laco ate este instante (0 = uma volta) */
    uint64_t next_stats;
    uint64_t deadline;                       /* fim da vida da ponta: 300 s, ou o laco do G + 60 s (4.10) */
    uint64_t diag_ate, diag_start, next_diag;   /* 4.9: ICE a cada 50 ms depois de W/Z */
    int audio_index, audio_total, audio_failures;
    uint8_t* audio_data;
    size_t audio_tam;
    struct { size_t pos, n; } audio_frames[1600];
} Server;

/* Divide "a b c" em ate 'max' palavras (no proprio buffer). */
static int words(char* t, char** v, int max)
{
    int n = 0;
    while (*t && n < max)
    {
        while (*t == ' ') *t++ = 0;
        if (!*t) break;
        v[n++] = t;
        while (*t && *t != ' ') t++;
    }
    return n;
}

static int prepare_audio(Server* s, const char* request, size_t request_n)
{
    char args[256], path[300];
    char* v[2];
    snprintf(args, sizeof args, "%.*s", (int)request_n, request ? request : "");
    int na = words(args, v, 2);
    const char* codec = na >= 1 ? v[0] : "opus";
    WrtcFormat format = WRTC_FMT_OPUS;
    uint8_t stereo = 0, law_a = 0;
    if (!strcmp(codec, "opus2")) stereo = 1;
    else if (!strcmp(codec, "pcmu")) format = WRTC_FMT_G711;
    else if (!strcmp(codec, "pcma")) { format = WRTC_FMT_G711; law_a = 1; }
    else if (strcmp(codec, "opus")) return WRTC_ERROR_ARGUMENT;
    snprintf(path, sizeof path, "Core/WebRtc/test/data/media/%s", na >= 2 ? v[1] : "beeps_opus.bin");
    FILE* f = fopen(path, "rb");
    if (!f) return WRTC_ERROR;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return WRTC_ERROR; }
    long tam = ftell(f);
    if (tam <= 0 || tam > 2000000 || fseek(f, 0, SEEK_SET) != 0)
    { fclose(f); return WRTC_ERROR; }
    s->audio_data = (uint8_t*)wrtc_alloc((size_t)tam);
    if (!s->audio_data) { fclose(f); return WRTC_ERROR; }
    s->audio_tam = (size_t)tam;
    if (fread(s->audio_data, 1, s->audio_tam, f) != s->audio_tam)
    { fclose(f); return WRTC_ERROR; }
    fclose(f);
    size_t pos = 0;
    while (pos + 4 <= s->audio_tam && s->audio_total < 1600)
    {
        uint32_t n;
        memcpy(&n, s->audio_data + pos, 4);
        pos += 4;
        if (!n || pos + n > s->audio_tam) return WRTC_ERROR;
        s->audio_frames[s->audio_total].pos = pos;
        s->audio_frames[s->audio_total++].n = n;
        pos += n;
    }
    if (pos != s->audio_tam || s->audio_total < 100) return WRTC_ERROR;
    WrtcTrackConfig track;
    memset(&track, 0, sizeof track);
    track.type = WRTC_SDP_AUDIO;
    track.direction = WRTC_SDP_SENDRECV;
    track.formats = &format;
    track.n_formats = 1;
    track.id = "beeps45";
    track.opus_stereo = stereo;
    track.g711_lei_a = law_a;
    s->track_audio = wrtc_connection_track(s->connection, &track);
    s->received_audio = fopen("Core/WebRtc/test/interop/results/audio_received.opus", "wb");
    s->time_audio = fopen("Core/WebRtc/test/interop/results/audio_time.csv", "w");
    return s->track_audio < 0 ? s->track_audio : WRTC_OK;
}

static WrtcFormat format_of(const char* name)
{
    if (!strcmp(name, "h264")) return WRTC_FMT_H264;
    if (!strcmp(name, "vp8")) return WRTC_FMT_VP8;
    if (!strcmp(name, "vp9")) return WRTC_FMT_VP9;
    if (!strcmp(name, "av1")) return WRTC_FMT_AV1;
    if (!strcmp(name, "h265")) return WRTC_FMT_H265;
    return (WrtcFormat)0;
}

static int receive_video(Server* s, const char* request, size_t request_n)
{
    char args[128];
    char* v[2];
    snprintf(args, sizeof args, "%.*s", (int)request_n, request ? request : "");
    int na = words(args, v, 2);
    WrtcFormat format = na >= 1 ? format_of(v[0]) : WRTC_FMT_H264;
    if (!format) return WRTC_ERROR_ARGUMENT;
    WrtcTrackConfig track;
    memset(&track, 0, sizeof track);
    track.type = WRTC_SDP_VIDEO;
    track.direction = WRTC_SDP_RECVONLY;
    track.formats = &format;
    track.n_formats = 1;
    track.h264_profile = na >= 2 ? (uint8_t)strtoul(v[1], NULL, 16) : 0;
    s->track_rx = wrtc_connection_track(s->connection, &track);
    if (s->track_rx < 0) return s->track_rx;
    s->received = fopen("Core/WebRtc/test/interop/results/received.264", "wb");
    s->time_video = fopen("Core/WebRtc/test/interop/results/video_time.csv", "w");
    return s->received ? WRTC_OK : WRTC_ERROR;
}

static int prepare_video(Server* s, const char* request, size_t request_n)
{
    const char* name = "Core/WebRtc/test/data/media/marked_h264.264";
    WrtcFormat format = WRTC_FMT_H264;
    char args[256], path[300];
    char* v[4];
    snprintf(args, sizeof args, "%.*s", (int)request_n, request ? request : "");
    int na = words(args, v, 4);
    uint8_t profile = 0;
    int fps = 0;
    if (na == 4)
    {
        /* codec perfil arquivo fps */
        format = format_of(v[0]);
        if (!format) return WRTC_ERROR_ARGUMENT;
        profile = (uint8_t)strtoul(v[1], NULL, 16);
        snprintf(path, sizeof path, "Core/WebRtc/test/data/media/%s", v[2]);
        name = path;
        fps = atoi(v[3]);
        if (fps < 1 || fps > 60) return WRTC_ERROR_ARGUMENT;
    }
    else if (request_n)
    {
        if (request_n == 3 && memcmp(request, "vp8", 3) == 0)
        { name = "Core/WebRtc/test/data/media/marked_vp8.ivf"; format = WRTC_FMT_VP8; }
        else if (request_n == 3 && memcmp(request, "vp9", 3) == 0)
        { name = "Core/WebRtc/test/data/media/marked_vp9.ivf"; format = WRTC_FMT_VP9; }
        else if (request_n == 3 && memcmp(request, "av1", 3) == 0)
        { name = "Core/WebRtc/test/data/media/marked_av1.ivf"; format = WRTC_FMT_AV1; }
        else if (request_n == 4 && memcmp(request, "h265", 4) == 0)
        { name = "Core/WebRtc/test/data/media/marked_h265.265"; format = WRTC_FMT_H265; }
        else return WRTC_ERROR_ARGUMENT;
    }
    s->video_fps = fps ? fps : format == WRTC_FMT_H264 ? 15 : 10;
    FILE* f = fopen(name, "rb");
    if (!f) return WRTC_ERROR;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return WRTC_ERROR; }
    long size = ftell(f);
    if (size <= 0 || size > 4000000 || fseek(f, 0, SEEK_SET) != 0)
    { fclose(f); return WRTC_ERROR; }
    s->video_data = (uint8_t*)wrtc_alloc((size_t)size);
    if (!s->video_data) { fclose(f); return WRTC_ERROR; }
    s->video_tam = (size_t)size;
    if (fread(s->video_data, 1, s->video_tam, f) != s->video_tam)
    { fclose(f); return WRTC_ERROR; }
    fclose(f);
    if (format == WRTC_FMT_VP8 || format == WRTC_FMT_VP9 || format == WRTC_FMT_AV1)
    {
        if (s->video_tam < 32 || memcmp(s->video_data, "DKIF", 4) != 0) return WRTC_ERROR;
        size_t pos = 32;
        while (pos + 12 <= s->video_tam)
        {
            uint32_t n = (uint32_t)s->video_data[pos] |
                ((uint32_t)s->video_data[pos + 1] << 8) |
                ((uint32_t)s->video_data[pos + 2] << 16) |
                ((uint32_t)s->video_data[pos + 3] << 24);
            pos += 12;
            if (!n || pos + n > s->video_tam || s->video_total == 400) return WRTC_ERROR;
            s->frames[s->video_total].pos = pos;
            s->frames[s->video_total++].n = n;
            pos += n;
        }
        if (pos != s->video_tam) return WRTC_ERROR;
    }
    else
    {
        for (size_t i = 0; i + 5 < s->video_tam; i++)
        {
            int sc = 0;
            if (s->video_data[i] == 0 && s->video_data[i + 1] == 0 &&
                s->video_data[i + 2] == 1) sc = 3;
            else if (s->video_data[i] == 0 && s->video_data[i + 1] == 0 &&
                     s->video_data[i + 2] == 0 && s->video_data[i + 3] == 1) sc = 4;
            if (!sc) continue;
            int type = format == WRTC_FMT_H265 ?
                (s->video_data[i + sc] >> 1) & 63 : s->video_data[i + sc] & 31;
            if (type != (format == WRTC_FMT_H265 ? 35 : 9)) continue;
            if (s->video_total > 0)
                s->frames[s->video_total - 1].n = i - s->frames[s->video_total - 1].pos;
            if (s->video_total == 400) return WRTC_ERROR;
            s->frames[s->video_total++].pos = i;
            i += (size_t)sc;
        }
        if (s->video_total > 0)
            s->frames[s->video_total - 1].n = s->video_tam - s->frames[s->video_total - 1].pos;
    }
    if (s->video_total < 30) return WRTC_ERROR;
    WrtcTrackConfig track;
    memset(&track, 0, sizeof track);
    track.type = WRTC_SDP_VIDEO;
    track.direction = WRTC_SDP_SENDONLY;
    track.formats = &format;
    track.n_formats = 1;
    track.id = "marcado43";
    track.h264_profile = profile;
    s->track_video = wrtc_connection_track(s->connection, &track);
    return s->track_video < 0 ? s->track_video : WRTC_OK;
}

static void emit_raw(Server* s, char type, const char* text, size_t n);

/* Com o proxy, o que a ponta anuncia (candidato e SDP) aponta para ele. */
static void emit(Server* s, char type, const char* text, size_t n)
{
    static char other[SDP_CAP];
    if (s->proxy && (type == 'C' || type == 'O' || type == 'A') && n)
    {
        char input[SDP_CAP];
        if (n >= sizeof input) return;
        memcpy(input, text, n);
        input[n] = 0;
        int k = type == 'C' ? proxy_udp_rewrite_candidate(s->proxy, 1, input, other, sizeof other)
                            : proxy_udp_rewrite_sdp(s->proxy, 1, input, other, sizeof other);
        if (k <= 0) return;                                   /* candidato que o proxy nao leva (IPv6) */
        emit_raw(s, type, other, strlen(other));
        return;
    }
    emit_raw(s, type, text, n);
}

static void emit_raw(Server* s, char type, const char* text, size_t n)
{
    uint8_t buf[SDP_CAP + 1];
    if (n > SDP_CAP - 1) return;
    buf[0] = (uint8_t)type;
    if (n) memcpy(buf + 1, text, n);
    wrtc_udp_send(s->sig, buf, n + 1, &s->destination);
}

static void error(Server* s, const char* where, int code)
{
    char text[128];
    int n = snprintf(text, sizeof text, "%s: %d", where, code);
    if (n > 0) emit(s, 'X', text, (size_t)n);
}

static void event(WrtcConnection* c, const WrtcConnectionEvent* e, void* user)
{
    Server* s = (Server*)user;
    char text[32];
    (void)c;
    if (s->diag_ate && (e->type == WRTC_CONNECTION_EV_CANDIDATE || e->type == WRTC_CONNECTION_EV_STATE))
    {
        char t[96];
        int k = snprintf(t, sizeof t, "{\"ms\":%llu,\"event\":%d,\"state\":%d}", (unsigned long long)((wrtc_now_us() - s->diag_start) / 1000), (int)e->type, (int)e->state);
        if (k > 0) emit_raw(s, 'I', t, (size_t)k);
    }
    if (e->type == WRTC_CONNECTION_EV_CANDIDATE && e->text)
        emit(s, 'C', e->text, strlen(e->text));
    else if (e->type == WRTC_CONNECTION_EV_END_OF_CANDIDATES)
        emit(s, 'F', "", 0);
    else if (e->type == WRTC_CONNECTION_EV_STATE)
    {
        int n = snprintf(text, sizeof text, "%d", (int)e->state);
        if (n > 0) emit(s, 'S', text, (size_t)n);
        if (e->state == WRTC_CONNECTION_CONNECTED) s->connected = 1;
    }
    else if (e->type == WRTC_CONNECTION_EV_CHANNEL_OPEN)
        s->channel = e->channel;
    else if (e->type == WRTC_CONNECTION_EV_CHANNEL_MESSAGE && !s->meta_epoch)
    {
        int rc = wrtc_connection_channel_send(c, (uint16_t)e->channel, e->binary, e->data, e->n);
        if (rc != WRTC_OK) error(s, "echo", rc);
    }
    else if (e->type == WRTC_CONNECTION_EV_FRAME && s->received && e->track == s->track_rx)
    {
        uint32_t size = (uint32_t)e->n;
        if (fwrite(&size, sizeof size, 1, s->received) != 1) error(s, "record size", WRTC_ERROR);
        if (fwrite(e->data, 1, e->n, s->received) != e->n) error(s, "write frame", WRTC_ERROR);
        if (s->time_video) fprintf(s->time_video, "%lld,%u,%llu\n", (long long)e->capture_ntp_us, e->ts, (unsigned long long)wrtc_now_us());   /* 4.10: e a chegada */
        s->received_count++;
        if (s->received_count % 15 == 0)
        {
            int n = snprintf(text, sizeof text, "%d", s->received_count);
            if (n > 0) emit(s, 'K', text, (size_t)n);
        }
    }
    else if (e->type == WRTC_CONNECTION_EV_FRAME && s->received_audio && e->track == s->track_audio)
    {
        uint32_t size = (uint32_t)e->n;
        fwrite(&size, sizeof size, 1, s->received_audio);
        fwrite(e->data, 1, e->n, s->received_audio);
        if (s->time_audio) fprintf(s->time_audio, "%lld,%u,%llu\n", (long long)e->capture_ntp_us, e->ts, (unsigned long long)wrtc_now_us());   /* 4.10: e a chegada */
    }
}

/* 4.7: metadados do quadro i, antes dele, pelo canal. Quadros 0-29 na epoca E, 30-59 na E+1;
 * de 30 em diante tambem chega, atrasado, um objeto da epoca velha (caixa "velha", que quem
 * recebe tem de descartar). Legendas: "A" de 10 a 20, "B" de 40 a 50 (fim exclusivo) e uma
 * "VELHA" da epoca antiga. O PTS e o timestamp RTP do quadro (wrtc_connection_rtp_ts). */
static void send_text(Server* s, const char* t)
{
    int rc = wrtc_connection_channel_send(s->connection, (uint16_t)s->channel, 0, t, strlen(t));
    if (rc != WRTC_OK) error(s, "metadado", rc);
}

static void metadados(Server* s, int i, uint64_t capture)
{
    char t[256];
    uint32_t ts;
    if (s->channel < 0 || i < 0 || i >= 400) return;
    int rc = wrtc_connection_rtp_ts(s->connection, s->track_video, capture, &ts);
    if (rc != WRTC_OK) { error(s, "ts rtp", rc); return; }
    s->meta_ts[i] = ts;
    uint32_t of_step = 90000u / (uint32_t)s->video_fps;
    int e = s->meta_epoch + (i >= 30);
    snprintf(t, sizeof t, "{\"t\":\"obj\",\"e\":%d,\"pts\":%u,\"q\":%d,\"x\":%d,\"y\":150,\"w\":12,\"h\":12}", e, ts, i, 20 + (i % 25) * 11);
    send_text(s, t);
    if (i >= 30)
    {
        snprintf(t, sizeof t, "{\"t\":\"obj\",\"e\":%d,\"pts\":%u,\"q\":%d,\"x\":5,\"y\":5,\"w\":12,\"h\":12,\"old\":1}", s->meta_epoch, ts, i - 30);
        send_text(s, t);
    }
    if (i == 10 || i == 40)
    {
        snprintf(t, sizeof t, "{\"t\":\"sub\",\"e\":%d,\"start\":%u,\"end\":%u,\"txt\":\"%s\"}", e, ts, ts + 10u * of_step, i == 10 ? "A" : "B");
        send_text(s, t);
    }
    if (i == 42)
    {
        snprintf(t, sizeof t, "{\"t\":\"sub\",\"e\":%d,\"start\":%u,\"end\":%u,\"txt\":\"OLD\"}", s->meta_epoch, ts, ts + 13u * of_step);
        send_text(s, t);
    }
}

/* O SDP do Chrome sem os candidatos (com o proxy, o caminho e so por ele). */
static size_t without_candidates(const char* in, size_t n, char* out, size_t cap)
{
    WrtcSdp* x = wrtc_sdp_create();
    size_t k = 0;
    if (x && wrtc_sdp_read(x, in, n) == WRTC_OK)
    {
        for (int i = 0; i < x->n_medias; i++) x->medias[i].n_candidates = 0;
        int w = wrtc_sdp_write(x, out, cap);
        if (w > 0) k = (size_t)w;
    }
    wrtc_sdp_destroy(x);
    return k;
}

static void command(Server* s, char type, const char* data, size_t n)
{
    char sdp[SDP_CAP], input[SDP_CAP];
    int rc = WRTC_OK, t;
    if (s->diag_ate && (type == 'R' || type == 'C' || type == 'A' || type == 'F'))
    {
        char d[64];
        int k = snprintf(d, sizeof d, "{\"ms\":%llu,\"cmd\":\"%c\"}", (unsigned long long)((wrtc_now_us() - s->diag_start) / 1000), type);
        if (k > 0) emit_raw(s, 'I', d, (size_t)k);
    }
    switch (type)
    {
        case 'H':
            rc = prepare_audio(s, data, n);
            if (rc != WRTC_OK) error(s, "audio", rc);
            else emit(s, 'H', "", 0);
            return;
        case 'U':
            rc = receive_video(s, data, n);
            if (rc != WRTC_OK) error(s, "receive video", rc);
            else emit(s, 'U', "", 0);
            return;
        case 'V':
            rc = prepare_video(s, data, n);
            if (rc != WRTC_OK) error(s, "video", rc);
            else
            {
                char total[16];
                int k = snprintf(total, sizeof total, "%d", s->video_total);
                emit(s, 'V', total, (size_t)k);
            }
            return;
        case 'M':
            s->meta_epoch = atoi(data);
            if (s->meta_epoch <= 0) { error(s, "metadata", WRTC_ERROR_ARGUMENT); return; }
            emit(s, 'M', "", 0);
            return;
        case 'G':
            if (!s->connected || !s->video_data) { error(s, "video start", WRTC_ERROR); return; }
            s->video_active = 1;
            s->video_index = -1;
            s->video_start = wrtc_now_us() + 100000ULL;
            s->loop_ate = n ? s->video_start + (uint64_t)atoi(data) * 1000000ULL : 0;
            if (s->loop_ate && s->loop_ate + 60000000ULL > s->deadline) s->deadline = s->loop_ate + 60000000ULL;
            s->next_stats = s->video_start + 1000000ULL;
            {
                /* 8.1: o timestamp RTP de cada trilha no instante de captura video_inicio (o relogio
                   de captura e o mesmo das duas e segue continuo nas voltas): com ele o teste sabe
                   que instante de captura o servidor anuncia para cada pacote e confere no Chrome
                   (estimatedPlayoutTimestamp e getSynchronizationSources) se os SR o levam la */
                uint32_t tv = 0, ta = 0;
                int rv = wrtc_connection_rtp_ts(s->connection, s->track_video, s->video_start, &tv);
                int ra = s->audio_data ? wrtc_connection_rtp_ts(s->connection, s->track_audio, s->video_start, &ta) : WRTC_ERROR;
                /* e a hora de parede (NTP, ms desde 1900) da captura 0: o mesmo relogio dos SR */
                uint64_t ntp = wrtc_ntp_now();
                int64_t missing_us = (int64_t)s->video_start - (int64_t)wrtc_now_us();
                double ntp_ms = (double)(ntp >> 32) * 1000.0 + (double)(ntp & 0xFFFFFFFFu) * 1000.0 / 4294967296.0 + (double)missing_us / 1000.0;
                char t[96];
                int k = snprintf(t, sizeof t, "%lld %lld %.1f", rv == WRTC_OK ? (long long)tv : -1LL, ra == WRTC_OK ? (long long)ta : -1LL, ntp_ms);
                if (k > 0) emit(s, 'G', t, (size_t)k);
            }
            return;
        case 'N':
        {
            char args[128];
            char* v[3];
            snprintf(args, sizeof args, "%.*s", (int)n, data);
            if (words(args, v, 3) != 3) { error(s, "proxy", WRTC_ERROR_ARGUMENT); return; }
            if (!s->proxy && !(s->proxy = proxy_udp_create(48u))) { error(s, "proxy", WRTC_ERROR_MEMORY); return; }
            ProxyUdpLink en;
            memset(&en, 0, sizeof en);
            en.loss_pm = (uint32_t)atoi(v[0]);
            en.delay_us = (uint32_t)atoi(v[1]);
            en.variation_us = (uint32_t)atoi(v[2]);
            proxy_udp_both(s->proxy, &en);
            emit_raw(s, 'N', "", 0);
            return;
        }
        case 'K':
        {
            char name[64];
            snprintf(name, sizeof name, "%.*s", (int)n, data);
            const ProfileRadio* f = profile_radio(name);
            if (!s->proxy || !f) { error(s, "profile", s->proxy ? WRTC_ERROR_ARGUMENT : WRTC_ERROR_STATE); return; }
            profile_radio_apply(s->proxy, f);
            emit_raw(s, 'K', "", 0);
            return;
        }
        case 'L':
        {
            WrtcAddress lo, es, er;
            int e1 = 0, e2 = 0;
            char t2[32];
            if (s->turn) { error(s, "turn", WRTC_ERROR_STATE); return; }
            wrtc_address_loopback(&lo, 4, 0);
            s->turn_srv = wrtc_udp_open(&lo, &e1);
            s->turn_relay = wrtc_udp_open(&lo, &e2);
            if (!s->turn_srv || !s->turn_relay || wrtc_udp_local(s->turn_srv, &es) != WRTC_OK || wrtc_udp_local(s->turn_relay, &er) != WRTC_OK
                || !(s->turn = serv_turn_create(&es, &er, "wrtc", "chrome", "password49")))
            { error(s, "turn", WRTC_ERROR); return; }
            int k = snprintf(t2, sizeof t2, "%u", es.port);
            emit_raw(s, 'L', t2, (size_t)k);
            return;
        }
        case 'Z':
        case 'W':
        {
            WrtcAddress lo;
            wrtc_address_loopback(&lo, 4, 0);
            rc = type == 'Z' ? wrtc_connection_restart_ice(s->connection) : wrtc_connection_change_network(s->connection, &lo, 1);
            if (rc != WRTC_OK) { error(s, type == 'Z' ? "restart" : "network switch", rc); return; }
            s->diag_start = s->next_diag = wrtc_now_us();
            s->diag_ate = s->diag_start + 3000000ULL;
            t = wrtc_connection_offer(s->connection, sdp, sizeof sdp);
            if (t > 0) emit(s, 'O', sdp, (size_t)t - 1);
            else error(s, "restart offer", t);
            return;
        }
        case 'O':
            t = wrtc_connection_offer(s->connection, sdp, sizeof sdp);
            if (t > 0) emit(s, 'O', sdp, (size_t)t - 1);
            else error(s, "offer", t);
            return;
        case 'A':
            if (s->proxy) n = without_candidates(data, n, input, sizeof input), data = input;
            rc = wrtc_connection_remote_offer(s->connection, data, n);
            if (rc == WRTC_OK)
            {
                t = wrtc_connection_answer(s->connection, sdp, sizeof sdp);
                if (t > 0) emit(s, 'A', sdp, (size_t)t - 1);
                else error(s, "answer", t);
                return;
            }
            break;
        case 'R':
            if (s->proxy) n = without_candidates(data, n, input, sizeof input), data = input;
            rc = wrtc_connection_remote_answer(s->connection, data, n);
            break;
        case 'C':
            if (s->proxy) return;                             /* so o proxy liga os dois lados */
            rc = wrtc_connection_remote_candidate(s->connection, data);
            break;
        case 'F':
            rc = wrtc_connection_remote_candidate(s->connection, NULL);
            break;
        default:
            error(s, "comando", WRTC_ERROR_ARGUMENT);
            return;
    }
    if (rc != WRTC_OK) error(s, "signaling", rc);
}

int main(int argc, char** argv)
{
    /* 3o argumento "proxy" (4.8): o proxy nasce antes da conexao, para que ate o primeiro
     * candidato anunciado ja aponte para ele */
    int with_proxy = 0, radio = 0;
    for (int i = 3; i < argc; i++)
    {
        if (!strcmp(argv[i], "proxy")) with_proxy = 1;
        else if (!strcmp(argv[i], "radio")) radio = 1;
        else argc = 0;
    }
    if (argc < 3) { fprintf(stderr, "usage: signaling <local-port> <page-port> [proxy] [radio]\n"); return 2; }
    int port = atoi(argv[1]), port_pagina = atoi(argv[2]), code = 0, output = 0;
    if (port < 1 || port > 65535 || port_pagina < 1 || port_pagina > 65535) return 2;
    platform_init();
    Server s;
    memset(&s, 0, sizeof s);
    s.track_video = s.track_rx = s.track_audio = s.channel = -1;
    if (with_proxy) s.proxy = proxy_udp_create(48u);
    WrtcAddress local, host;
    wrtc_address_loopback(&local, 4, (uint16_t)port);
    wrtc_address_loopback(&s.destination, 4, (uint16_t)port_pagina);
    wrtc_address_loopback(&host, 4, 0);
    /* 4.12: com um TURN fora desta maquina (o coturn no WSL), o relay nao alcanca 127.0.0.1 -- a
     * ponta anuncia o endereco pedido (o IP do Windows na rede do WSL) */
    const char* other = getenv("WRTC_SIGNALING_HOST");
    if (other && *other && wrtc_address_from_text(&host, other, 0) != WRTC_OK) { fprintf(stderr, "WRTC_SIGNALING_HOST invalido: %s\n", other); return 2; }
    s.sig = wrtc_udp_open(&local, &code);
    s.engine = wrtc_engine_create(NULL);
    WrtcConnectionConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.callback = event;
    cfg.user = &s;
    cfg.locais = &host;
    cfg.n_locais = 1;
    if (radio) wrtc_connection_config_radio(&cfg);
    s.connection = s.engine ? wrtc_connection_create(s.engine, &cfg) : NULL;
    if (!s.sig || !s.engine || !s.connection || wrtc_connection_data(s.connection) != WRTC_OK)
    {
        fprintf(stderr, "did not create the signaling end (%d)\n", code);
        output = 1;
        goto end;
    }
    emit(&s, 'P', "", 0);
    s.deadline = wrtc_now_us() + 300000000ULL;
    while (wrtc_now_us() < s.deadline)
    {
        uint8_t buf[SDP_CAP + 1];
        WrtcAddress origin;
        wrtc_engine_events(s.engine, 2);
        if (s.turn)
        {
            uint8_t tb[2048];
            WrtcAddress from;
            int tn, to_client;
            uint64_t now = wrtc_now_us();
            while ((tn = wrtc_udp_receive(s.turn_srv, tb, sizeof tb, &from, 0)) > 0) serv_turn_of_client(s.turn, &from, tb, (size_t)tn, now);
            while ((tn = wrtc_udp_receive(s.turn_relay, tb, sizeof tb, &from, 0)) > 0) serv_turn_of_par(s.turn, &from, tb, (size_t)tn, now);
            while ((tn = serv_turn_output(s.turn, &from, &to_client, tb, sizeof tb)) > 0)
                wrtc_udp_send(to_client ? s.turn_srv : s.turn_relay, tb, (size_t)tn, &from);
        }
        if (s.loop_ate && s.video_index == s.video_total && wrtc_now_us() < s.loop_ate)
        {
            /* nova volta: o tempo segue; o indice do quadro volta ao comeco */
            s.video_start += (uint64_t)s.video_total * 1000000ULL / (uint64_t)s.video_fps;
            s.video_index = 0;
            if (s.audio_data) s.audio_index = 0;           /* 4.10: o audio volta junto com o video */
        }
        if (s.diag_ate && wrtc_now_us() >= s.next_diag)
        {
            WrtcConnectionStats st;
            char t[400];
            uint64_t now = wrtc_now_us();
            s.next_diag = now + 50000ULL;
            if (now > s.diag_ate) s.diag_ate = 0;
            if (wrtc_connection_stats(s.connection, &st) == WRTC_OK)
            {
                int k = snprintf(t, sizeof t, "{\"ms\":%llu,\"state\":%d,\"ice\":%d,\"ctl\":%d,\"env\":%d,\"retx\":%d,\"rec\":%d,\"ok\":%d,\"error\":%d,"
                                 "\"r401\":%d,\"prflx\":%d,\"pairs\":%d,\"nominations\":%d,\"remote\":%u,\"c487e\":%d,\"c487r\":%d,\"swaps\":%d,\"failed\":%d,\"r400\":%d}",
                                 (unsigned long long)((now - s.diag_start) / 1000), (int)st.state, st.ice_state, st.controlando,
                                 st.ice.checks_sent, st.ice.retransmissions, st.ice.checks_received, st.ice.respostas_ok,
                                 st.ice.respostas_error, st.ice.refusals_401, st.ice.prflx_remotes, st.ice.pairs, st.ice.nominations, st.remote.port,
                                 st.ice.conflicts_487_sent, st.ice.conflicts_487_received, st.ice.swaps_de_role, st.ice.pairs_failed, st.ice.refusals_400);
                if (k > 0) emit_raw(&s, 'I', t, (size_t)k);
            }
        }
        if (s.next_stats && wrtc_now_us() >= s.next_stats)
        {
            WrtcConnectionStats st;
            char t[1024];
            s.next_stats += 1000000ULL;
            /* 4.10: memoria do processo -- blocos vivos do pool do xplatbase e o que o SO ve */
            MemPoolStats mp;
            unsigned long long ws = 0, privateBytes = 0;
            memop_get_stats(&mp);
#ifdef _WIN32
            PROCESS_MEMORY_COUNTERS_EX pm;
            if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm)) { ws = pm.WorkingSetSize; privateBytes = pm.PrivateUsage; }
#endif
            if (wrtc_connection_stats(s.connection, &st) == WRTC_OK)
            {
                const WrtcTrackStats* tv = s.track_video >= 0 ? &st.tracks[s.track_video] : NULL;
                const WrtcTrackStats* tr = s.track_rx >= 0 ? &st.tracks[s.track_rx] : NULL;
                char ip_l[64] = "", ip_r[64] = "";                /* o caminho escolhido pelo ICE */
                wrtc_address_ip_text(&st.local, ip_l, sizeof ip_l);
                wrtc_address_ip_text(&st.remote, ip_r, sizeof ip_r);
                int k = snprintf(t, sizeof t,
                    "{\"state\":%d,\"rate\":%u,\"received_rate\":%u,\"rtt\":%u,\"env_bytes\":%lld,\"env_pac\":%lld,\"retransmits\":%lld,\"nacks_rx\":%lld,\"plis_rx\":%lld,"
                    "\"rec_frames\":%lld,\"rec_pac\":%lld,\"lost\":%lld,\"nacks_tx\":%lld,\"plis_tx\":%lld,\"srtp_failures\":%lld,"
                    "\"restarts\":%d,\"remote_port\":%u,\"local_port\":%u,\"dtls\":%d,\"turn_peer\":%d,\"turn_client\":%d,\"turn_alloc\":%d,"
                    "\"channel_tx\":%lld,\"channel_rx\":%lld,\"blocks\":%lld,\"reserved_kb\":%llu,\"ws_kb\":%llu,\"private_kb\":%llu,\"a_env\":%lld,\"a_frames\":%lld,\"a_index\":%d,\"a_failures\":%d,"
                    "\"local_ip\":\"%s\",\"remote_ip\":\"%s\"}",
                    (int)st.state, st.rate_bps, st.received_bps, st.rtt_us, tv ? tv->bytes_sent : 0, tv ? tv->packets_sent : 0, tv ? tv->resends : 0,
                    tv ? tv->nacks_received : 0, tv ? tv->plis_received : 0, tr ? tr->frames_received : 0, tr ? tr->packets_received : 0,
                    tr ? tr->lost_count : 0, tr ? tr->nacks_sent : 0, tr ? tr->plis_sent : 0, st.failures_srtp,
                    st.restarts_ice, st.remote.port, st.local.port, st.dtls_state,
                    s.turn ? serv_turn_counters(s.turn)->to_par : 0,
                    s.turn ? serv_turn_counters(s.turn)->to_client_data + serv_turn_counters(s.turn)->to_client_channel : 0,
                    s.turn ? serv_turn_counters(s.turn)->allocations : 0,
                    st.channel_messages_sent, st.channel_messages_received,
                    (long long)mp.alloc_count - (long long)mp.free_count, (unsigned long long)(mp.os_reserved_bytes / 1024),
                    (unsigned long long)(ws / 1024), (unsigned long long)(privateBytes / 1024),
                    s.track_audio >= 0 ? st.tracks[s.track_audio].packets_sent : 0,
                    s.track_audio >= 0 ? st.tracks[s.track_audio].frames_sent : 0, s.audio_index, s.audio_failures, ip_l, ip_r);
                if (k > 0) emit_raw(&s, 'T', t, (size_t)k);
            }
            if (s.loop_ate && wrtc_now_us() >= s.loop_ate + 3000000ULL) s.next_stats = 0;
        }
        if (s.video_active && s.video_index < s.video_total &&
            wrtc_now_us() >= s.video_start + (s.video_index < 0 ? 0ULL :
                250000ULL + (uint64_t)s.video_index * 1000000ULL / (uint64_t)s.video_fps))
        {
            int i = s.video_index < 0 ? 0 : s.video_index;
            int prep = s.video_index < 0;
            s.video_index++;
            uint64_t capture = s.video_start + (prep ? 0ULL :
                250000ULL + (uint64_t)i * 1000000ULL / (uint64_t)s.video_fps);
            if (s.meta_epoch && !prep) metadados(&s, i, capture);
            int rc = wrtc_connection_send_frame(s.connection, s.track_video,
                       s.video_data + s.frames[i].pos, s.frames[i].n,
                       WRTC_INPUT_ANNEX_B, capture);
            if (rc != WRTC_OK) error(&s, "frame", rc);
            if (s.video_index == s.video_total && (!s.loop_ate || wrtc_now_us() >= s.loop_ate))
            {
                char text[32];
                int n = snprintf(text, sizeof text, "%d", s.video_total);
                if (n > 0) emit(&s, 'D', text, (size_t)n);
            }
        }
        /* 8.1: o audio comeca no mesmo instante de captura do video (250 ms): o bipe do pacote 50
           (1 s do arquivo) e o quadro claro de 1 s tem a mesma captura. Era 230 ms, e o servidor
           anunciava o bipe 20 ms antes do quadro claro */
        if (s.video_active && s.audio_data && s.audio_index < s.audio_total &&
            wrtc_now_us() >= s.video_start + 250000ULL + (uint64_t)s.audio_index * 20000ULL)
        {
            int i = s.audio_index++;
            int rc = wrtc_connection_send_frame(s.connection, s.track_audio,
                       s.audio_data + s.audio_frames[i].pos, s.audio_frames[i].n,
                       0, s.video_start + 250000ULL + (uint64_t)i * 20000ULL);
            if (rc != WRTC_OK) { error(&s, "audio frame", rc); s.audio_failures++; }
        }
        int n;
        while ((n = wrtc_udp_receive(s.sig, buf, sizeof buf - 1, &origin, 0)) > 0)
        {
            if (!wrtc_address_equal(&origin, &s.destination)) continue;
            if (buf[0] == 'Q') goto end;
            buf[n] = 0;
            command(&s, (char)buf[0], (const char*)buf + 1, (size_t)n - 1);
        }
    }
    error(&s, "prazo", WRTC_ERROR);
    output = 1;
end:
    if (s.connection) wrtc_connection_close(s.connection);
    if (s.engine) wrtc_engine_destroy(s.engine);
    if (s.sig) wrtc_udp_close(s.sig);
    if (s.proxy) proxy_udp_destroy(s.proxy);
    if (s.turn) serv_turn_destroy(s.turn);
    if (s.turn_srv) wrtc_udp_close(s.turn_srv);
    if (s.turn_relay) wrtc_udp_close(s.turn_relay);
    if (s.received) fclose(s.received);
    if (s.received_audio) fclose(s.received_audio);
    if (s.time_video) fclose(s.time_video);
    if (s.time_audio) fclose(s.time_audio);
    if (s.video_data) wrtc_free(s.video_data);
    if (s.audio_data) wrtc_free(s.audio_data);
    return output;
}
