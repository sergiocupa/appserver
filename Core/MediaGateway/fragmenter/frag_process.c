//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Implementacao de frag_process: escada, plano, perfil de saida e execucao do gateway sob o
//  registro de jobs da sessao. Veio do video_controller.c (antes hls_controller.c) do servidor de teste, onde estava
//  misturado com as rotas HTTP; o comportamento e o mesmo.

#include "frag_process.h"
#include "frag_context_internal.h"   // o modo de corte e o prefixo moram no contexto (3.1)
#include "media_source.h"   // source_file_open
#include "mp4_timing.h"     // mp4_video_info / mp4_audio_info / lista de edicao
#include "gw_path.h"
#include "memory_pool.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <time.h>
#endif

static const char SOURCE_ERROR[] = "Source not found. Upload it again.";

static MediaCodec codec_from_slug(const char* slug);

// ---- configuracao ------------------------------------------------------------------------

static int parse_cut_mode(const char* mode, GwCutMode* out)
{
    if      (mode && strcmp(mode, "recode")  == 0) *out = GW_CUT_RECODE;
    else if (mode && strcmp(mode, "smart")   == 0) *out = GW_CUT_SMART;
    else if (mode && strcmp(mode, "copy")    == 0) *out = GW_CUT_COPY;
    else if (mode && strcmp(mode, "showall") == 0) *out = GW_CUT_SHOW_ALL;
    else return 0;
    return 1;
}

int frag_set_default_cut_mode_in(FragContext* ctx, const char* mode) { return parse_cut_mode(mode, &ctx->cut_mode); }

void frag_set_public_prefix_in(FragContext* ctx, const char* prefix)
{
    snprintf(ctx->prefix, sizeof(ctx->prefix), "%s", prefix ? prefix : "");
    size_t n = strlen(ctx->prefix);
    while (n > 0 && ctx->prefix[n - 1] == '/') ctx->prefix[--n] = '\0';   // a barra entra na montagem da URL
}

const char* frag_public_prefix_in(FragContext* ctx) { return ctx->prefix; }

// ---- escada ------------------------------------------------------------------------------

// Tabela do H.264 (bits/s), pelo lado MENOR do quadro: video em pe de 1080x1920 e "1080p", como
// o 1920x1080 deitado. A banda e a de um quadro 16:9 dessa altura.
#define LADDER_N 8
static const int   g_side[LADDER_N]  = { 2160, 1440, 1080, 720, 480, 360, 240, 144 };
static const int   g_bandwidth[LADDER_N] = { 16000000, 8000000, 5000000, 3000000, 1400000, 800000, 500000, 300000 };
static const char* g_label[LADDER_N]  = { "2160p", "1440p", "1080p", "720p", "480p", "360p", "240p", "144p" };

// Banda que cada codec precisa para a mesma qualidade, em fracao da do H.264. VP9 e AV1: 65%
// (decisao de 2026-10-14). H.265 na SAIDA fica com a tabela do H.264 enquanto ninguem decide
// outra coisa; como FONTE ele conta como os outros codecs novos (ver fator_fonte).
static double output_factor(MediaCodec c) { return (c == MEDIA_CODEC_VP9 || c == MEDIA_CODEC_AV1) ? 0.65 : 1.0; }
static double source_factor(MediaCodec c) { return (c == MEDIA_CODEC_H265 || c == MEDIA_CODEC_VP9 || c == MEDIA_CODEC_AV1) ? 0.65 : 1.0; }

// Banda da tabela para um lado que nao e padrao: interpolada entre os dois degraus vizinhos pela
// quantidade de pixels de um quadro 16:9, como a tabela (uma fonte 4:3 de 1200x900 fica com a
// banda da 1600x900, senao a pista de 720p abaixo dela sairia da escada por nao economizar).
static double bandwidth_for_side(int side)
{
    double px = (double)side * side;
    for (int i = 0; i < LADDER_N - 1; i++)
    {
        double pa = (double)g_side[i] * g_side[i], pb = (double)g_side[i + 1] * g_side[i + 1];
        if (px >= pb) return g_bandwidth[i + 1] + (px > pa ? 1.0 : (px - pb) / (pa - pb)) * (g_bandwidth[i] - g_bandwidth[i + 1]);
    }
    return g_bandwidth[LADDER_N - 1];
}

static int make_even(double v) { int n = (int)(v + 0.5); return n & 1 ? n + 1 : n; }

int frag_ladder_source(int source_width, int source_height, int source_video_bps, MediaCodec source_codec,
                      MediaCodec output_codec, FragTrack* tracks, int max)
{
    int count = 0, landscape = source_width >= source_height;
    int side = landscape ? source_height : source_width;   // lado menor da fonte
    double fs = output_factor(output_codec);
    // Teto: o bitrate da fonte convertido para o codec de saida. Fonte H.265 a 2 Mbps tem a
    // qualidade de um H.264 a ~3 Mbps; uma pista VP9 dela nao precisa passar de ~2 Mbps.
    double ceiling = source_video_bps > 0 ? source_video_bps * fs / source_factor(source_codec) : 0;
    if (!tracks || max <= 0 || source_width <= 0 || source_height <= 0) return 0;

    // Fonte de lado que nao e padrao, entre 144p e 2160p: a resolucao original no topo. Acima de
    // 2160p nao ha pista original (recodificar 8K nao esta no escopo): o topo e 2160p.
    int default_index = 0, original = 0;
    for (int i = 0; i < LADDER_N; i++) if (g_side[i] == side) default_index = 1;
    if (!default_index && side > g_side[LADDER_N - 1] && side < g_side[0])
    {
        original = 1;
        double b = bandwidth_for_side(side) * fs;
        if (ceiling > 0 && b > ceiling) b = ceiling;
        tracks[count].Width = source_width & ~1; tracks[count].Height = source_height & ~1;
        tracks[count].Bandwidth = (int)(b + 0.5); tracks[count].Name = "original";
        count++;
    }

    for (int i = 0; i < LADDER_N && count < max; i++)
    {
        if (g_side[i] > side) continue;                      // ninguem amplia
        // Logo abaixo da original e quase do mesmo tamanho (ex.: 720p sob uma fonte de 800): a
        // original ja cobre essa resolucao.
        if (count == 1 && original && g_side[i] > side * 0.85) continue;
        double b = g_bandwidth[i] * fs;
        if (ceiling > 0 && b > ceiling) b = ceiling;
        // Cada pista pede no maximo 85% da de cima. Com o teto, as de cima ficam todas com a banda
        // da fonte; tira-las abriria um buraco (fonte 1080p de 1,5 Mbps ia de 1080p direto para
        // 360p, e quem tem 1,2 Mbps caia para 360p). Assim a escada desce em degraus de 15%.
        if (count > 0) { int lim = (int)((long long)tracks[count - 1].Bandwidth * 85 / 100); if (b > lim) b = lim; }
        int other_side = make_even((double)(landscape ? source_width : source_height) * g_side[i] / side);
        tracks[count].Width  = landscape ? other_side : g_side[i];
        tracks[count].Height = landscape ? g_side[i] : other_side;
        tracks[count].Bandwidth = (int)(b + 0.5);
        tracks[count].Name = g_label[i];
        count++;
    }
    if (count == 0)
    {
        double b = 600000 * fs;
        if (ceiling > 0 && b > ceiling) b = ceiling;
        tracks[0].Height = source_height & ~1;
        tracks[0].Width = source_width & ~1;
        tracks[0].Bandwidth = (int)(b + 0.5);
        tracks[0].Name = "source";
        count = 1;
    }
    return count;
}

int frag_ladder(int source_width, int source_height, FragTrack* tracks, int max)
{
    return frag_ladder_source(source_width, source_height, 0, MEDIA_CODEC_H264, MEDIA_CODEC_H264, tracks, max);
}

// ---- a fonte: MP4 ou WebM ------------------------------------------------------------------
//
// O upload grava qualquer arquivo como source.mp4 (o nome fixo da sessao) e a leitura escolhe o
// demux pelo CONTEUDO (source_file_open). Os metadados, porem, eram lidos so pelo parse de MP4:
// um WebM enviado (o que o MediaRecorder do navegador grava) nao gerava plano e nem chegava ao
// demux de WebM (pendencia 3.3, 16/11). Fonte que nao e MP4 e lida pelo demux: as faixas pelo
// Info, a duracao e os bitrates por uma passada nos pacotes (sem decodificar). Arquivo sem
// nenhum quadro de video, ou com erro de leitura no meio, e recusado.

typedef struct
{
    int    mp4;                                 // 1 = os metadados sairam do parse de MP4
    int    w, h; double fps, dur;
    char   vcodec[16]; int vbps;
    char   acodec[16]; int arate, ach, abps;
}
SourceInfo;

static const char* slug_of(MediaCodec c)
{
    switch (c)
    {
        case MEDIA_CODEC_H264: return "h264";
        case MEDIA_CODEC_H265: return "hevc";
        case MEDIA_CODEC_VP8:  return "vp8";
        case MEDIA_CODEC_VP9:  return "vp9";
        case MEDIA_CODEC_AV1:  return "av1";
        case MEDIA_CODEC_AAC:  return "aac";
        case MEDIA_CODEC_OPUS: return "opus";
        default:               return "";
    }
}

static int source_by_demux(const char* path, SourceInfo* fi)
{
    MediaSource* src = source_file_open(path);
    if (!src) return 0;
    MediaStreamInfo st[8]; int n = 0, vi = -1, ai = -1;
    memset(st, 0, sizeof(st));
    if (src->Info(src, st, 8, &n) < 0 || n < 0) n = 0;
    for (int i = 0; i < n; i++)
    {
        if (st[i].Type == MSTREAM_VIDEO && vi < 0) vi = i;
        if (st[i].Type == MSTREAM_AUDIO && ai < 0) ai = i;
    }
    if (vi < 0 || st[vi].Raw) { src->Close(src); return 0; }
    fi->w = st[vi].Width; fi->h = st[vi].Height; fi->fps = st[vi].Fps;
    snprintf(fi->vcodec, sizeof(fi->vcodec), "%s", slug_of(st[vi].Codec));
    if (ai >= 0)
    {
        const char* a = slug_of(st[ai].Codec);
        snprintf(fi->acodec, sizeof(fi->acodec), "%s", a[0] ? a : "unknown");
        fi->arate = st[ai].SampleRate; fi->ach = st[ai].Channels;
    }

    GwPacket pkt; int rr; long long vbytes = 0, abytes = 0; int frame_count = 0;
    mtime_us vini = MTIME_NONE, vmax = 0, v_end_us = 0, a_start_us = MTIME_NONE, a_end_us = 0;
    while ((rr = src->Read(src, &pkt)) == 1)
    {
        mtime_us end = pkt.Pts + (pkt.Dur > 0 ? pkt.Dur : 0);
        if (pkt.Stream == vi)
        {
            vbytes += pkt.Size; frame_count++;
            if (vini == MTIME_NONE || pkt.Pts < vini) vini = pkt.Pts;
            if (pkt.Pts > vmax) vmax = pkt.Pts;
            if (end > v_end_us) v_end_us = end;
        }
        else if (pkt.Stream == ai)
        {
            abytes += pkt.Size;
            if (a_start_us == MTIME_NONE || pkt.Pts < a_start_us) a_start_us = pkt.Pts;
            if (end > a_end_us) a_end_us = end;
        }
    }
    src->Close(src);
    if (rr < 0 || frame_count == 0 || vini == MTIME_NONE) return 0;
    // Quadros sem duracao no arquivo (SimpleBlock): o ultimo vale um intervalo medio.
    double vdur;
    if (v_end_us > vmax)       vdur = (double)(v_end_us - vini) / 1e6;
    else if (frame_count > 1)  vdur = (double)(vmax - vini) / 1e6 * frame_count / (frame_count - 1);
    else                   vdur = fi->fps > 0 ? 1.0 / fi->fps : 1.0 / 30;
    if (vdur <= 0.0) return 0;
    // A taxa medida vale mais que a declarada: sem DefaultDuration (o MediaRecorder nao grava) o
    // demux declara 30 qps, um palpite.
    if (frame_count > 1 && vmax > vini) fi->fps = (double)(frame_count - 1) * 1e6 / (double)(vmax - vini);
    else if (fi->fps <= 0.0) fi->fps = frame_count / vdur;
    fi->dur = vdur;
    fi->vbps = (int)(vbytes * 8 / vdur);
    if (ai >= 0 && a_start_us != MTIME_NONE && a_end_us > a_start_us) fi->abps = (int)(abytes * 8 / ((double)(a_end_us - a_start_us) / 1e6));
    return fi->w > 0 && fi->h > 0;
}

// 1 = ha video legivel. Nao confere o arquivo inteiro (isso e do plano).
static int source_info(const char* path, SourceInfo* fi)
{
    memset(fi, 0, sizeof(*fi));
    if (!path || !*path) return 0;
    char vc[8] = { 0 };
    mp4_video_info(path, &fi->w, &fi->h, &fi->fps, vc, &fi->dur);
    if (fi->w > 0 && fi->h > 0 && fi->dur > 0.0)
    {
        char ac[8] = { 0 };
        fi->mp4 = 1;
        snprintf(fi->vcodec, sizeof(fi->vcodec), "%s", vc);
        fi->vbps = mp4_video_bitrate(path);
        mp4_audio_info(path, ac, &fi->arate, &fi->ach);
        snprintf(fi->acodec, sizeof(fi->acodec), "%s", ac);
        if (ac[0]) fi->abps = mp4_audio_bitrate(path);
        return 1;
    }
    memset(fi, 0, sizeof(*fi));
    return source_by_demux(path, fi);
}

// ---- plano -------------------------------------------------------------------------------

int frag_plan(const char* source_path, FragPlan* p)
{
    if (!p) return 0;
    memset(p, 0, sizeof(*p));
    p->SegmentSeconds = FRAG_HLS_SEGMENT_SECONDS;
    if (!source_path || !*source_path) return 0;

    SourceInfo fi;
    if (!source_info(source_path, &fi)) return 0;
    if (!fi.mp4)
    {
        // WebM/Matroska: o que o demux leu. Sem lista de edicao nem tabela de amostras.
        p->Width = fi.w; p->Height = fi.h; p->Fps = fi.fps; p->Duration = fi.dur;
        snprintf(p->VideoCodec, sizeof(p->VideoCodec), "%s", fi.vcodec);
        snprintf(p->AudioCodec, sizeof(p->AudioCodec), "%s", fi.acodec);
        p->AudioSampleRate = fi.arate; p->AudioChannels = fi.ach; p->AudioBitrate = fi.abps;
        p->VideoBitrate = fi.vbps;
        p->TrackCount = frag_ladder_source(p->Width, p->Height, p->VideoBitrate, codec_from_slug(p->VideoCodec),
                                          MEDIA_CODEC_H264, p->Tracks, FRAG_MAX_TRACKS);
        return 1;
    }

    // Metadados por parse EMBUTIDO do MP4 (sem ffprobe).
    mp4_video_info(source_path, &p->Width, &p->Height, &p->Fps, p->VideoCodec, &p->Duration);
    if (p->Width <= 0 || p->Height <= 0 || p->Duration <= 0.0) return 0;
    // Arquivo cortado (upload interrompido) ou com tabela de amostras incoerente: recusado ja
    // no plano, antes de alguem gastar minutos de encoder com a metade do video.
    if (!mp4_samples_in_file(source_path)) { memset(p, 0, sizeof(*p)); p->SegmentSeconds = FRAG_HLS_SEGMENT_SECONDS; return 0; }

    mp4_audio_info(source_path, p->AudioCodec, &p->AudioSampleRate, &p->AudioChannels);
    if (p->AudioCodec[0]) p->AudioBitrate = mp4_audio_bitrate(source_path);
    // A escada do plano e a do HLS (H.264), com o teto no bitrate da fonte: e a que o preparo usa.
    p->VideoBitrate = mp4_video_bitrate(source_path);
    p->TrackCount = frag_ladder_source(p->Width, p->Height, p->VideoBitrate, codec_from_slug(p->VideoCodec),
                                      MEDIA_CODEC_H264, p->Tracks, FRAG_MAX_TRACKS);

    // Arquivo recortado sem recodificar: quanto do comeco a lista de edicao esconde. Quem
    // apresenta o plano pergunta o que fazer com esse trecho antes de processar.
    int64_t vo = 0, ao = 0;
    mp4_edit_offsets(source_path, &vo, &ao);
    if (vo < -1000)
    {
        int64_t *tp = 0, *td = 0; uint32_t tn = 0;
        p->HiddenSeconds = (double)(-vo) / 1000000.0;
        if (mp4_video_times_us(source_path, &tp, &td, &tn) == 0)
            for (uint32_t i = 0; i < tn; i++) if (tp[i] < -1000) p->HiddenFrames++;
        if (tp) memop_free_raw(tp);
        if (td) memop_free_raw(td);
    }
    return 1;
}

// ---- perfil de saida -----------------------------------------------------------------------

static int equal_no_case(const char* a, const char* b)
{
    for (;; a++, b++)
    {
        int ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return 0;
        if (!ca) return 1;
    }
}

static MediaCodec codec_from_slug(const char* slug)
{
    if (!slug || !*slug) return MEDIA_CODEC_NONE;
    if (equal_no_case(slug, "h264") || equal_no_case(slug, "avc"))  return MEDIA_CODEC_H264;
    if (equal_no_case(slug, "h265") || equal_no_case(slug, "hevc")) return MEDIA_CODEC_H265;
    if (equal_no_case(slug, "vp8"))  return MEDIA_CODEC_VP8;
    if (equal_no_case(slug, "vp9"))  return MEDIA_CODEC_VP9;
    if (equal_no_case(slug, "av1"))  return MEDIA_CODEC_AV1;
    return MEDIA_CODEC_NONE;
}

// Modo de arquivo cortado: o da sessao (escolhido na tela) vale mais que o do servidor.
static GwCutMode session_cut_mode(FragContext* ctx, const char* session_id)
{
    char mode[16] = { 0 };
    GwCutMode m = ctx->cut_mode;
    if (frag_session_get_cut_mode_in(ctx, session_id, mode, sizeof(mode)) && mode[0]) parse_cut_mode(mode, &m);
    return m;
}

// Aplica no perfil o que a UI gravou em "output" da sessao. Campo em branco/zero fica
// como esta: o gateway trata 0/NONE como "herda da entrada" e, se NADA mudar, faz bypass.
// O codec so e sobrescrito quando o container aceita (WebM nao carrega H.26x).
static void apply_output(const FragWork* k, MediaProfile* profile)
{
    int    w = k->Width, h = k->Height, bitrate = k->Bitrate;
    double fps = k->Fps;

    MediaCodec chosen = codec_from_slug(k->WantCodec);
    if (chosen != MEDIA_CODEC_NONE)
    {
        int webm = (profile->Container == CONT_DASH_WEBM);
        int webm_ok = (chosen == MEDIA_CODEC_VP9 || chosen == MEDIA_CODEC_AV1);
        if (webm == webm_ok) profile->VideoCodec = chosen;
    }

    if (w > 0)       profile->Width      = w;
    if (h > 0)       profile->Height     = h;
    if (fps > 0.0)   profile->Fps        = (int)(fps + 0.5);
    if (bitrate > 0) profile->BitrateBps = bitrate;

    // Resolucao escolhida a mao = uma pista so. A escada de renditions e o modo
    // "adaptativo"; misturar os dois entregaria uma escada que ignora o pedido.
    if (w > 0 && h > 0) { profile->Renditions = 0; profile->RenditionCount = 0; }

    // Formato "do arquivo" (protocol=auto) fixa o CODEC, nao a resolucao: a escada de
    // renditions continua igual aos formatos fixos. Pista unica (e, com ela, a chance de
    // BYPASS) so acontece quando a resolucao e escolhida a mao, acima.
}

// ---- eventos: do gateway para quem pediu, com o contexto da execucao ----------------------

static unsigned long long now_ms(void)
{
#ifdef _WIN32
    return (unsigned long long)GetTickCount64();
#else
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000ULL + (unsigned long long)(t.tv_nsec / 1000000);
#endif
}

typedef struct
{
    FragRun            run;
    FragEventFn        fn;
    void*              user;
    FragContext*      ctx;           // a biblioteca desta execucao (o callback do gateway le daqui)
    unsigned long long start_ms;      // tick no START; a duracao sai no DONE
    char               url[400];
    char               dash[400];
    char               codec[16];
    FragSessionResult  result;
    GwEvent            done;
    int                has_done, has_error;
    char               done_playlist[160], done_name[160], done_message[256];
}
Exec;

// O gateway terminou os arquivos. Monta o candidato, mas o DONE so chega ao chamador
// depois de fechar a fonte e persistir resultado + formatos + estado em uma transacao.
static void prepare_result(FragContext* ctx, Exec* x, const GwEvent* ev)
{
    const char* id  = x->run.SessionId;
    FragOutput  out = x->run.Output;
    char dir[768], arq[900];

    x->run.Elapsed = x->start_ms ? (double)(now_ms() - x->start_ms) / 1000.0 : 0.0;

    // O sink do HLS grava tambem um manifesto DASH (master.mpd) sobre os mesmos segmentos.
    x->dash[0] = '\0';
    if (out == FRAG_OUT_HLS && frag_session_dir_in(ctx, id, dir, sizeof(dir)))
    {
        gw_path_join(arq, sizeof(arq), dir, "master.mpd");
        if (gw_file_exists(arq)) snprintf(x->dash, sizeof(x->dash), "%s/%s/master.mpd", ctx->prefix, id);
        // Copia de arquivo cortado: o HLS manda comecar depois do trecho escondido com
        // EXT-X-START. O DASH nao tem equivalente no manifesto (o deslocamento de
        // apresentacao faz o navegador descartar ate o quadro-chave seguinte -- medido:
        // o video so comecava 2,5 s depois), entao o ponto de inicio vai na URL, como
        // ancora de MPD (#t=segundos), que o dash.js respeita.
        if (x->dash[0])
        {
            char line[256]; double start_offset_s = 0.0;
            gw_path_join(arq, sizeof(arq), dir, "master.m3u8");
            FILE* fh = gw_fopen_rb(arq);
            if (fh)
            {
                while (fgets(line, sizeof(line), fh))
                    if (strncmp(line, "#EXT-X-START:TIME-OFFSET=", 25) == 0) { start_offset_s = atof(line + 25); break; }
                fclose(fh);
            }
            if (start_offset_s > 0.0) { size_t L = strlen(x->dash); snprintf(x->dash + L, sizeof(x->dash) - L, "#t=%.3f", start_offset_s); }
        }
    }

    const char* name = ev->Playlist ? ev->Playlist
                     : (out == FRAG_OUT_DASH ? "manifest.mpd" : (out == FRAG_OUT_HLS ? "master.m3u8" : "output.mp4"));
    snprintf(x->url, sizeof(x->url), "%s/%s/%s", ctx->prefix, id, name);
    x->run.Url = x->url; x->run.DashUrl = x->dash;

    x->result.Protocol = out == FRAG_OUT_DASH ? "dash" : (out == FRAG_OUT_HLS ? "hls" : "mp4");
    x->result.Playlist = x->url; x->result.Elapsed = x->run.Elapsed;
    if (out == FRAG_OUT_HLS)
    {
        x->result.FormatKey[0] = "hls";  x->result.FormatUrl[0] = x->url;
        x->result.FormatKey[1] = "dash"; x->result.FormatUrl[1] = x->dash;
    }
    else if (out == FRAG_OUT_DASH)
    {
        int av1 = x->run.Codec && strcmp(x->run.Codec, "av1") == 0;
        x->result.FormatKey[0] = av1 ? "dash-av1" : "dash-vp9";
        x->result.FormatUrl[0] = x->url;
    }

}

static void on_event(void* user, const GwEvent* ev)
{
    Exec* x = (Exec*)user;
    FragContext* ctx = x->ctx;
    if (ev->Kind == GW_EV_START) { if (!x->start_ms) x->start_ms = now_ms(); }   // inicia o cronometro
    else if (ev->Kind == GW_EV_DONE)
    {
        x->has_done = 1; x->done = *ev;
        // O sink pode liberar estes textos ao fechar. O callback final roda depois disso.
        snprintf(x->done_playlist, sizeof(x->done_playlist), "%s", ev->Playlist ? ev->Playlist : "");
        snprintf(x->done_name, sizeof(x->done_name), "%s", ev->Name ? ev->Name : "");
        snprintf(x->done_message, sizeof(x->done_message), "%s", ev->Message ? ev->Message : "");
        x->done.Playlist = ev->Playlist ? x->done_playlist : 0;
        x->done.Name = ev->Name ? x->done_name : 0; x->done.Message = ev->Message ? x->done_message : 0;
        prepare_result(ctx, x, ev);
        return;
    }
    if (ev->Kind == GW_EV_ERROR) x->has_error = 1;
    if (x->fn) x->fn(x->user, &x->run, ev);
}

static void on_info(void* user, const FragWorkInfo* info)
{
    Exec* x = (Exec*)user;
    x->run.Duration = info->Duration;
    x->run.SegmentMs = info->SegmentMs;
    if (info->Codec[0]) { snprintf(x->codec, sizeof(x->codec), "%s", info->Codec); x->run.Codec = x->codec; }
}

// Escada de audio no perfil (gw_audio.h). Audio que nao e AAC: a fonte nem o entrega ao gateway
// (so o AAC e lido), entao o aviso sai daqui, de quem conhece o arquivo, e o preparo segue sem
// audio (decisao do dono do projeto, 2026-10-14). Antes o video saia mudo, calado.
// Opus (WebM enviado) e convertido para AAC pelo gw_audio (pendencia 3.3).
static void audio_ladder(const SourceInfo* fi, MediaProfile* profile, char* warning, size_t cap)
{
    profile->AudioMainBps = FRAG_AUDIO_BPS; profile->AudioLowBps = FRAG_AUDIO_LOW_BPS; profile->AudioLowSide = FRAG_AUDIO_LOW_SIDE;
    profile->AudioSourceBps = fi->abps;
    if (fi->acodec[0] && strcmp(fi->acodec, "aac") != 0 && strcmp(fi->acodec, "opus") != 0)
        snprintf(warning, cap, "The source audio is %s, which the preparation does not convert: no audio output.", fi->acodec);
}

// ---- execucao ----------------------------------------------------------------------------

// Escada da fonte no formato que o perfil do gateway espera, no codec que o perfil ja tem.
// Chamada DEPOIS de apply_output: a sessao pode ter trocado o codec (a banda muda) ou
// escolhido a resolucao a mao (pista unica, sem escada).
static void profile_ladder(const SourceInfo* fi, MediaProfile* profile, PipeTrack* pts)
{
    FragTrack tracks[FRAG_MAX_TRACKS];
    memset(pts, 0, sizeof(PipeTrack) * FRAG_MAX_TRACKS);
    if (profile->Width > 0 && profile->Height > 0) { profile->Renditions = 0; profile->RenditionCount = 0; return; }
    int n = frag_ladder_source(fi->w, fi->h, fi->vbps, codec_from_slug(fi->vcodec), profile->VideoCodec, tracks, FRAG_MAX_TRACKS);
    for (int i = 0; i < n; i++)
    {
        pts[i].Width = tracks[i].Width; pts[i].Height = tracks[i].Height;
        pts[i].BitrateBps = tracks[i].Bandwidth; pts[i].Name = tracks[i].Name;
    }
    profile->Renditions = pts; profile->RenditionCount = n;
}

// Repassa os eventos do gateway e solta o aviso do audio logo depois do GW_EV_START.
typedef struct { const GwFeedback* fb; char warning[220]; } WorkEvents;
static void work_event(void* user, const GwEvent* ev)
{
    WorkEvents* w = (WorkEvents*)user;
    gw_emit(w->fb, ev);
    if (ev->Kind == GW_EV_START && w->warning[0]) { gw_warning(w->fb, w->warning); w->warning[0] = 0; }
}

// A parte que toca o arquivo: nao conhece sessao nem session.json, por isso pode rodar noutro
// processo (FragRunner).
int frag_work_run(const FragWork* k, FragWorkInfoFn info, void* info_user, const GwFeedback* fb, GwControl* ctl)
{
    SourceInfo fi;
    if (!source_info(k->Source, &fi)) { gw_error(fb, SOURCE_ERROR); return -1; }

    PipeTrack pts[FRAG_MAX_TRACKS];
    WorkEvents ev; memset(&ev, 0, sizeof(ev)); ev.fb = fb;
    GwFeedback out = { work_event, &ev };
    FragWorkInfo wi; memset(&wi, 0, sizeof(wi));
    MediaProfile profile; memset(&profile, 0, sizeof(profile));
    profile.Mode = GW_VOD;
    profile.CutFileMode = (GwCutMode)k->CutMode;
    if (k->Output == FRAG_OUT_HLS)
    {
        // H.264 multi-resolucao: source_mp4 -> decode/scale/encode -> sink_hls.
        profile.Container = CONT_HLS_FMP4; profile.VideoCodec = MEDIA_CODEC_H264; profile.AudioCodec = MEDIA_CODEC_AAC;
        profile.SegmentMs = FRAG_HLS_SEGMENT_SECONDS * 1000;
    }
    else if (k->Output == FRAG_OUT_DASH)
    {
        // VP9/AV1 em WebM, com o AAC da fonte numa faixa fMP4 propria.
        profile.Container = CONT_DASH_WEBM; profile.VideoCodec = codec_from_slug(k->Codec); profile.AudioCodec = MEDIA_CODEC_OPUS;
        profile.SegmentMs = 2000;
    }
    else
    {
        // Arquivo unico. VP9/AV1 tambem vao em MP4, com o AAC original: no WebM o audio teria de virar
        // Opus, e sem decoder de AAC o arquivo saia mudo.
        profile.Container = CONT_MP4_FILE; profile.VideoCodec = codec_from_slug(k->Codec); profile.AudioCodec = MEDIA_CODEC_AAC;
        profile.SegmentMs = 2000;
    }
    if (k->Output != FRAG_OUT_FILE) audio_ladder(&fi, &profile, ev.warning, sizeof(ev.warning));
    apply_output(k, &profile);
    if (k->Output != FRAG_OUT_FILE)
    {
        profile_ladder(&fi, &profile, pts);
        wi.Duration = fi.dur; wi.SegmentMs = profile.SegmentMs;
    }
    if (k->Output == FRAG_OUT_DASH)   // a saida escolhida na sessao pode ter trocado o codec
        snprintf(wi.Codec, sizeof(wi.Codec), "%s", profile.VideoCodec == MEDIA_CODEC_AV1 ? "av1" : "vp9");
    if (info) info(info_user, &wi);

    MediaSource* src = source_file_open(k->Source);
    if (!src) { gw_error(fb, SOURCE_ERROR); return -1; }
    int rc = gateway_run(src, &profile, k->Base, &out, ctl);
    src->Close(src);
    return rc;
}

// Roda o trabalho sob o registro de jobs da sessao: o id fica associado a um GwControl,
// entao frag_session_cancel(id) interrompe de forma cooperativa e a saida NAO e
// publicada. Sem isso, quem pediu ir embora nao parava nada -- o processamento
// seguia ate o fim gravando numa sessao que o usuario ja tinha abandonado.
// O balanco de memoria e medido no job_end, com a fonte ja fechada pelo frag_work_run.
static int run_session(FragContext* ctx, const char* session_id, FragOutput output, const char* codec, FragEventFn fn, void* user)
{
    Exec x; memset(&x, 0, sizeof(x));
    x.fn = fn; x.user = user; x.ctx = ctx;
    x.run.SessionId = session_id ? session_id : "";
    x.run.Output = output;
    x.run.Codec = codec; x.run.Ext = output == FRAG_OUT_FILE ? "mp4" : ""; x.run.Url = ""; x.run.DashUrl = "";
    GwFeedback fb = { on_event, &x };

    FragWork k; memset(&k, 0, sizeof(k));
    k.Output = output;
    snprintf(k.Codec, sizeof(k.Codec), "%s", codec);
    if (!frag_session_dir_in(ctx, session_id, k.Base, sizeof(k.Base)) || !frag_session_source_path_in(ctx, session_id, k.Source, sizeof(k.Source))
        || !gw_file_exists(k.Source)) { gw_error(&fb, SOURCE_ERROR); return -1; }
    if (output == FRAG_OUT_FILE && strcmp(codec, "h264") && strcmp(codec, "h265") && strcmp(codec, "vp9") && strcmp(codec, "av1"))
    { gw_error(&fb, "Unknown codec (use h264/h265/vp9/av1)."); return -1; }
    k.CutMode = session_cut_mode(ctx, session_id);
    frag_session_get_output_in(ctx, session_id, k.WantCodec, sizeof(k.WantCodec), &k.Width, &k.Height, &k.Fps, &k.Bitrate);

    GwControl* ctl = frag_session_job_begin_in(ctx, session_id);
    if (!ctl)
    {
        gw_error(&fb, frag_session_running_in(ctx, session_id)
                     ? "a fragmentation is already running in this folder"
                     : "could not save the preparation start or no slot is free; check the storage and try again");
        return -1;
    }

    FragWorkMemory mem; memset(&mem, 0, sizeof(mem));
    int rc = ctx->runner ? ctx->runner(ctx->runner_user, session_id, &k, on_info, &x, &fb, ctl, &mem)
                         : frag_work_run(&k, on_info, &x, &fb, ctl);
    if (mem.Valid) frag_session_job_memory_in(ctx, session_id, &mem);
    int cancelled = ctl->Stop;
    if (rc == 0 && !x.has_done)
    {
        rc = FRAG_ERR_PERSISTENCE;
        gw_error(&fb, "the preparation ended without confirming publication");
    }
    // Cancelamento depois da publicacao chegou tarde: o resultado ja esta completo.
    FragState state = rc == 0 ? FRAG_DONE : (cancelled ? FRAG_CANCELLED : FRAG_ERROR);
    const char* message = rc == 0 ? "" : cancelled == 2 ? "cancelled: the server shut down during preparation"
                         : cancelled ? "cancelled by the user"
                         : rc == FRAG_ERR_CRASHED ? "the file made the processing fail" : "preparation failed";
    int saved = frag_session_job_finish_in(ctx, session_id, state, message, rc == 0 ? &x.result : 0);
    if (!saved)
    {
        x.run.Url = ""; x.run.DashUrl = "";
        if (!x.has_error) gw_error(&fb, "the output was preserved, but the final state could not be saved; check the storage and try again");
        return FRAG_ERR_PERSISTENCE;
    }
    if (rc == 0 && x.fn) x.fn(x.user, &x.run, &x.done);
    return rc;
}

int frag_process_hls_in(FragContext* ctx, const char* session_id, FragEventFn fn, void* user)
{
    return run_session(ctx, session_id, FRAG_OUT_HLS, "", fn, user);
}

int frag_process_dash_in(FragContext* ctx, const char* session_id, int av1, FragEventFn fn, void* user)
{
    return run_session(ctx, session_id, FRAG_OUT_DASH, av1 ? "av1" : "vp9", fn, user);
}

// Transcodifica a fonte inteira para um MP4 no codec pedido (o AAC original vai junto). Fonte no
// mesmo codec e resolucao => copia sem recodificar.
int frag_process_file_in(FragContext* ctx, const char* session_id, const char* codec, FragEventFn fn, void* user)
{
    return run_session(ctx, session_id, FRAG_OUT_FILE, codec ? codec : "", fn, user);
}

void frag_set_runner_in(FragContext* ctx, FragRunner run, void* user) { ctx->runner_user = user; ctx->runner = run; }
void frag_set_runner(FragRunner run, void* user) { frag_set_runner_in(frag_context_default(), run, user); }

// ---- o contexto padrao: a API de sempre (uma biblioteca por processo) ----------------------

void frag_set_public_prefix(const char* prefix)
{
    frag_set_public_prefix_in(frag_context_default(), prefix);
}

int frag_process_hls(const char* session_id, FragEventFn fn, void* user)
{
    return frag_process_hls_in(frag_context_default(), session_id, fn, user);
}

int frag_process_dash(const char* session_id, int av1, FragEventFn fn, void* user)
{
    return frag_process_dash_in(frag_context_default(), session_id, av1, fn, user);
}

int frag_process_file(const char* session_id, const char* codec, FragEventFn fn, void* user)
{
    return frag_process_file_in(frag_context_default(), session_id, codec, fn, user);
}

int frag_set_default_cut_mode(const char* mode)
{
    return frag_set_default_cut_mode_in(frag_context_default(), mode);
}

const char* frag_public_prefix(void)
{
    return frag_public_prefix_in(frag_context_default());
}
