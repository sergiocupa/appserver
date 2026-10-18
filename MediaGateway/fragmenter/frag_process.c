//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Implementacao de frag_process: escada, plano, perfil de saida e execucao do gateway sob o
//  registro de jobs da sessao. Veio do video_controller.c (antes hls_controller.c) do servidor de teste, onde estava
//  misturado com as rotas HTTP; o comportamento e o mesmo.

#include "frag_process.h"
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

static const char ERRO_FONTE[] = "Fonte nao encontrada. Refaca o upload.";

static MediaCodec codec_from_slug(const char* slug);

// ---- configuracao ------------------------------------------------------------------------

static GwCutMode g_cortado = GW_CUT_RECODE;
static char      g_prefixo[128] = "/hls";

static int modo_cortado(const char* modo, GwCutMode* out)
{
    if      (modo && strcmp(modo, "recode")  == 0) *out = GW_CUT_RECODE;
    else if (modo && strcmp(modo, "smart")   == 0) *out = GW_CUT_SMART;
    else if (modo && strcmp(modo, "copy")    == 0) *out = GW_CUT_COPY;
    else if (modo && strcmp(modo, "showall") == 0) *out = GW_CUT_SHOW_ALL;
    else return 0;
    return 1;
}

int frag_set_default_cut_mode(const char* modo) { return modo_cortado(modo, &g_cortado); }

void frag_set_public_prefix(const char* prefixo)
{
    snprintf(g_prefixo, sizeof(g_prefixo), "%s", prefixo ? prefixo : "");
    size_t n = strlen(g_prefixo);
    while (n > 0 && g_prefixo[n - 1] == '/') g_prefixo[--n] = '\0';   // a barra entra na montagem da URL
}

const char* frag_public_prefix(void) { return g_prefixo; }

// ---- escada ------------------------------------------------------------------------------

// Tabela do H.264 (bits/s), pelo lado MENOR do quadro: video em pe de 1080x1920 e "1080p", como
// o 1920x1080 deitado. A banda e a de um quadro 16:9 dessa altura.
#define ESCADA_N 8
static const int   g_lado[ESCADA_N]  = { 2160, 1440, 1080, 720, 480, 360, 240, 144 };
static const int   g_banda[ESCADA_N] = { 16000000, 8000000, 5000000, 3000000, 1400000, 800000, 500000, 300000 };
static const char* g_nome[ESCADA_N]  = { "2160p", "1440p", "1080p", "720p", "480p", "360p", "240p", "144p" };

// Banda que cada codec precisa para a mesma qualidade, em fracao da do H.264. VP9 e AV1: 65%
// (decisao de 2026-10-14). H.265 na SAIDA fica com a tabela do H.264 enquanto ninguem decide
// outra coisa; como FONTE ele conta como os outros codecs novos (ver fator_fonte).
static double fator_saida(MediaCodec c) { return (c == MEDIA_CODEC_VP9 || c == MEDIA_CODEC_AV1) ? 0.65 : 1.0; }
static double fator_fonte(MediaCodec c) { return (c == MEDIA_CODEC_H265 || c == MEDIA_CODEC_VP9 || c == MEDIA_CODEC_AV1) ? 0.65 : 1.0; }

// Banda da tabela para um lado que nao e padrao: interpolada entre os dois degraus vizinhos pela
// quantidade de pixels de um quadro 16:9, como a tabela (uma fonte 4:3 de 1200x900 fica com a
// banda da 1600x900, senao a pista de 720p abaixo dela sairia da escada por nao economizar).
static double banda_do_lado(int lado)
{
    double px = (double)lado * lado;
    for (int i = 0; i < ESCADA_N - 1; i++)
    {
        double pa = (double)g_lado[i] * g_lado[i], pb = (double)g_lado[i + 1] * g_lado[i + 1];
        if (px >= pb) return g_banda[i + 1] + (px > pa ? 1.0 : (px - pb) / (pa - pb)) * (g_banda[i] - g_banda[i + 1]);
    }
    return g_banda[ESCADA_N - 1];
}

static int par(double v) { int n = (int)(v + 0.5); return n & 1 ? n + 1 : n; }

int frag_ladder_fonte(int source_width, int source_height, int source_video_bps, MediaCodec source_codec,
                      MediaCodec saida, FragTrack* tracks, int max)
{
    int count = 0, deitado = source_width >= source_height;
    int lado = deitado ? source_height : source_width;   // lado menor da fonte
    double fs = fator_saida(saida);
    // Teto: o bitrate da fonte convertido para o codec de saida. Fonte H.265 a 2 Mbps tem a
    // qualidade de um H.264 a ~3 Mbps; uma pista VP9 dela nao precisa passar de ~2 Mbps.
    double teto = source_video_bps > 0 ? source_video_bps * fs / fator_fonte(source_codec) : 0;
    if (!tracks || max <= 0 || source_width <= 0 || source_height <= 0) return 0;

    // Fonte de lado que nao e padrao, entre 144p e 2160p: a resolucao original no topo. Acima de
    // 2160p nao ha pista original (recodificar 8K nao esta no escopo): o topo e 2160p.
    int padrao = 0, original = 0;
    for (int i = 0; i < ESCADA_N; i++) if (g_lado[i] == lado) padrao = 1;
    if (!padrao && lado > g_lado[ESCADA_N - 1] && lado < g_lado[0])
    {
        original = 1;
        double b = banda_do_lado(lado) * fs;
        if (teto > 0 && b > teto) b = teto;
        tracks[count].Width = source_width & ~1; tracks[count].Height = source_height & ~1;
        tracks[count].Bandwidth = (int)(b + 0.5); tracks[count].Name = "original";
        count++;
    }

    for (int i = 0; i < ESCADA_N && count < max; i++)
    {
        if (g_lado[i] > lado) continue;                      // ninguem amplia
        // Logo abaixo da original e quase do mesmo tamanho (ex.: 720p sob uma fonte de 800): a
        // original ja cobre essa resolucao.
        if (count == 1 && original && g_lado[i] > lado * 0.85) continue;
        double b = g_banda[i] * fs;
        if (teto > 0 && b > teto) b = teto;
        // Cada pista pede no maximo 85% da de cima. Com o teto, as de cima ficam todas com a banda
        // da fonte; tira-las abriria um buraco (fonte 1080p de 1,5 Mbps ia de 1080p direto para
        // 360p, e quem tem 1,2 Mbps caia para 360p). Assim a escada desce em degraus de 15%.
        if (count > 0) { int lim = (int)((long long)tracks[count - 1].Bandwidth * 85 / 100); if (b > lim) b = lim; }
        int outro = par((double)(deitado ? source_width : source_height) * g_lado[i] / lado);
        tracks[count].Width  = deitado ? outro : g_lado[i];
        tracks[count].Height = deitado ? g_lado[i] : outro;
        tracks[count].Bandwidth = (int)(b + 0.5);
        tracks[count].Name = g_nome[i];
        count++;
    }
    if (count == 0)
    {
        double b = 600000 * fs;
        if (teto > 0 && b > teto) b = teto;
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
    return frag_ladder_fonte(source_width, source_height, 0, MEDIA_CODEC_H264, MEDIA_CODEC_H264, tracks, max);
}

// ---- plano -------------------------------------------------------------------------------

int frag_plan(const char* source_path, FragPlan* p)
{
    if (!p) return 0;
    memset(p, 0, sizeof(*p));
    p->SegmentSeconds = FRAG_HLS_SEGMENT_SECONDS;
    if (!source_path || !*source_path) return 0;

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
    p->TrackCount = frag_ladder_fonte(p->Width, p->Height, p->VideoBitrate, codec_from_slug(p->VideoCodec),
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

static int igual_sem_caso(const char* a, const char* b)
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
    if (igual_sem_caso(slug, "h264") || igual_sem_caso(slug, "avc"))  return MEDIA_CODEC_H264;
    if (igual_sem_caso(slug, "h265") || igual_sem_caso(slug, "hevc")) return MEDIA_CODEC_H265;
    if (igual_sem_caso(slug, "vp9"))  return MEDIA_CODEC_VP9;
    if (igual_sem_caso(slug, "av1"))  return MEDIA_CODEC_AV1;
    return MEDIA_CODEC_NONE;
}

// Modo de arquivo cortado do perfil: o da sessao (escolhido na tela) vale mais que o do servidor.
static void aplica_modo_cortado(const char* session_id, MediaProfile* profile)
{
    char modo[16] = { 0 };
    profile->CutFileMode = g_cortado;
    if (frag_session_get_cut_mode(session_id, modo, sizeof(modo)) && modo[0]) modo_cortado(modo, &profile->CutFileMode);
}

// Aplica no perfil o que a UI gravou em "output" da sessao. Campo em branco/zero fica
// como esta: o gateway trata 0/NONE como "herda da entrada" e, se NADA mudar, faz bypass.
// O codec so e sobrescrito quando o container aceita (WebM nao carrega H.26x).
static void apply_session_output(const char* session_id, MediaProfile* profile)
{
    char codec[32] = { 0 };
    int  w = 0, h = 0, bitrate = 0;
    double fps = 0.0;

    if (!frag_session_get_output(session_id, codec, sizeof(codec), &w, &h, &fps, &bitrate)) return;

    MediaCodec chosen = codec_from_slug(codec);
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

static unsigned long long agora_ms(void)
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
    unsigned long long start_ms;      // tick no START; a duracao sai no DONE
    char               url[400];
    char               dash[400];
    char               aviso[220];    // aviso que sai logo depois do GW_EV_START (audio que nao e AAC)
    FragSessionResult  result;
    GwEvent            done;
    int                has_done, has_error;
    char               done_playlist[160], done_name[160], done_message[256];
}
Exec;

// O gateway terminou os arquivos. Monta o candidato, mas o DONE so chega ao chamador
// depois de fechar a fonte e persistir resultado + formatos + estado em uma transacao.
static void prepara_resultado(Exec* x, const GwEvent* ev)
{
    const char* id  = x->run.SessionId;
    FragOutput  out = x->run.Output;
    char dir[768], arq[900];

    x->run.Elapsed = x->start_ms ? (double)(agora_ms() - x->start_ms) / 1000.0 : 0.0;

    // O sink do HLS grava tambem um manifesto DASH (master.mpd) sobre os mesmos segmentos.
    x->dash[0] = '\0';
    if (out == FRAG_OUT_HLS && frag_session_dir(id, dir, sizeof(dir)))
    {
        gw_path_join(arq, sizeof(arq), dir, "master.mpd");
        if (gw_file_exists(arq)) snprintf(x->dash, sizeof(x->dash), "%s/%s/master.mpd", g_prefixo, id);
        // Copia de arquivo cortado: o HLS manda comecar depois do trecho escondido com
        // EXT-X-START. O DASH nao tem equivalente no manifesto (o deslocamento de
        // apresentacao faz o navegador descartar ate o quadro-chave seguinte -- medido:
        // o video so comecava 2,5 s depois), entao o ponto de inicio vai na URL, como
        // ancora de MPD (#t=segundos), que o dash.js respeita.
        if (x->dash[0])
        {
            char linha[256]; double ini = 0.0;
            gw_path_join(arq, sizeof(arq), dir, "master.m3u8");
            FILE* fh = gw_fopen_rb(arq);
            if (fh)
            {
                while (fgets(linha, sizeof(linha), fh))
                    if (strncmp(linha, "#EXT-X-START:TIME-OFFSET=", 25) == 0) { ini = atof(linha + 25); break; }
                fclose(fh);
            }
            if (ini > 0.0) { size_t L = strlen(x->dash); snprintf(x->dash + L, sizeof(x->dash) - L, "#t=%.3f", ini); }
        }
    }

    const char* nome = ev->Playlist ? ev->Playlist
                     : (out == FRAG_OUT_DASH ? "manifest.mpd" : (out == FRAG_OUT_HLS ? "master.m3u8" : "output.mp4"));
    snprintf(x->url, sizeof(x->url), "%s/%s/%s", g_prefixo, id, nome);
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

static void ao_evento(void* user, const GwEvent* ev)
{
    Exec* x = (Exec*)user;
    if (ev->Kind == GW_EV_START) x->start_ms = agora_ms();   // inicia o cronometro
    else if (ev->Kind == GW_EV_DONE)
    {
        x->has_done = 1; x->done = *ev;
        // O sink pode liberar estes textos ao fechar. O callback final roda depois disso.
        snprintf(x->done_playlist, sizeof(x->done_playlist), "%s", ev->Playlist ? ev->Playlist : "");
        snprintf(x->done_name, sizeof(x->done_name), "%s", ev->Name ? ev->Name : "");
        snprintf(x->done_message, sizeof(x->done_message), "%s", ev->Message ? ev->Message : "");
        x->done.Playlist = ev->Playlist ? x->done_playlist : 0;
        x->done.Name = ev->Name ? x->done_name : 0; x->done.Message = ev->Message ? x->done_message : 0;
        prepara_resultado(x, ev);
        return;
    }
    if (ev->Kind == GW_EV_ERROR) x->has_error = 1;
    if (x->fn) x->fn(x->user, &x->run, ev);
    if (ev->Kind == GW_EV_START && x->aviso[0])
    {
        GwEvent w; memset(&w, 0, sizeof(w)); w.Kind = GW_EV_WARNING; w.Message = x->aviso;
        if (x->fn) x->fn(x->user, &x->run, &w);
        x->aviso[0] = 0;
    }
}

// Escada de audio no perfil (gw_audio.h). Audio que nao e AAC: a fonte nem o entrega ao gateway
// (so o AAC e lido), entao o aviso sai daqui, de quem conhece o arquivo, e o preparo segue sem
// audio (decisao do dono do projeto, 2026-10-14). Antes o video saia mudo, calado.
static void escada_de_audio(const char* fonte, MediaProfile* profile, Exec* x)
{
    char ac[8] = { 0 }; int taxa = 0, canais = 0;
    profile->AudioMainBps = FRAG_AUDIO_BPS; profile->AudioLowBps = FRAG_AUDIO_BAIXO_BPS; profile->AudioLowSide = FRAG_AUDIO_BAIXO_LADO;
    profile->AudioSourceBps = mp4_audio_bitrate(fonte);
    if (mp4_audio_info(fonte, ac, &taxa, &canais) >= 0 && ac[0] && strcmp(ac, "aac") != 0)
        snprintf(x->aviso, sizeof(x->aviso), "O audio da fonte esta em %s, que o preparo nao converte: o video sai sem audio.", ac);
}

// ---- execucao ----------------------------------------------------------------------------

// Roda o gateway sob o registro de jobs da sessao: o id fica associado a um GwControl,
// entao frag_session_cancel(id) interrompe de forma cooperativa e a saida NAO e
// publicada. Sem isso, quem pediu ir embora nao parava nada -- o processamento
// seguia ate o fim gravando numa sessao que o usuario ja tinha abandonado.
// Assume a posse de 'src': fecha a fonte AQUI, antes de encerrar o job. O balanco de
// memoria da sessao e medido no job_end, e a fonte MP4 segura o indice de frames e os
// buffers de leitura -- medir antes de fecha-la contabilizava esses blocos como se
// fossem sobra da sessao. Tambem garante que a fonte fecha em todos os caminhos.
static int run_gateway_session(const char* session_id, MediaSource* src, const MediaProfile* profile,
                               const char* base_dir, const GwFeedback* fb)
{
    Exec* x = (Exec*)fb->User;
    GwControl* ctl = frag_session_job_begin(session_id);
    if (!ctl)
    {
        gw_error(fb, frag_session_running(session_id)
                     ? "ja existe uma fragmentacao em andamento nesta pasta"
                     : "nao foi possivel salvar o inicio do preparo ou nao ha vaga; verifique o armazenamento e tente novamente");
        src->Close(src);
        return -1;
    }

    int rc = gateway_run(src, profile, base_dir, fb, ctl);
    src->Close(src); // posse da fonte termina AQUI, em qualquer retorno do gateway
    int cancelled = ctl->Stop;
    if (rc == 0 && !x->has_done)
    {
        rc = FRAG_ERR_PERSISTENCE;
        gw_error(fb, "o preparo terminou sem confirmar a publicacao da saida");
    }
    // Cancelamento depois da publicacao chegou tarde: o resultado ja esta completo.
    FragState state = rc == 0 ? FRAG_DONE : (cancelled ? FRAG_CANCELLED : FRAG_ERROR);
    const char* message = rc == 0 ? "" : cancelled == 2 ? "cancelada: o servidor foi encerrado no meio do preparo"
                         : cancelled ? "cancelada pelo usuario" : "falha na preparacao";
    int saved = frag_session_job_finish(session_id, state, message, rc == 0 ? &x->result : 0);
    if (!saved)
    {
        x->run.Url = ""; x->run.DashUrl = "";
        if (!x->has_error) gw_error(fb, "a saida foi preservada, mas nao foi possivel salvar o estado final; verifique o armazenamento e tente novamente");
        return FRAG_ERR_PERSISTENCE;
    }
    if (rc == 0 && x->fn) x->fn(x->user, &x->run, &x->done);
    return rc;
}

// Pasta e fonte da sessao. 0 = nome de sessao que nao serve de pasta.
static int caminhos(const char* session_id, char* base, size_t base_size, char* fonte, size_t fonte_size)
{
    return frag_session_dir(session_id, base, base_size) && frag_session_source_path(session_id, fonte, fonte_size);
}

static void exec_init(Exec* x, const char* session_id, FragOutput out, FragEventFn fn, void* user)
{
    memset(x, 0, sizeof(*x));
    x->fn = fn; x->user = user;
    x->run.SessionId = session_id ? session_id : "";
    x->run.Output = out;
    x->run.Codec = ""; x->run.Ext = ""; x->run.Url = ""; x->run.DashUrl = "";
}

// Escada da fonte no formato que o perfil do gateway espera, no codec que o perfil ja tem.
// Chamada DEPOIS de apply_session_output: a sessao pode ter trocado o codec (a banda muda) ou
// escolhido a resolucao a mao (pista unica, sem escada).
static void escada_do_perfil(const char* fonte, int sw, int sh, const char* src_codec, MediaProfile* profile, PipeTrack* pts)
{
    FragTrack tracks[FRAG_MAX_TRACKS];
    memset(pts, 0, sizeof(PipeTrack) * FRAG_MAX_TRACKS);
    if (profile->Width > 0 && profile->Height > 0) { profile->Renditions = 0; profile->RenditionCount = 0; return; }
    int n = frag_ladder_fonte(sw, sh, mp4_video_bitrate(fonte), codec_from_slug(src_codec), profile->VideoCodec, tracks, FRAG_MAX_TRACKS);
    for (int i = 0; i < n; i++)
    {
        pts[i].Width = tracks[i].Width; pts[i].Height = tracks[i].Height;
        pts[i].BitrateBps = tracks[i].Bandwidth; pts[i].Name = tracks[i].Name;
    }
    profile->Renditions = pts; profile->RenditionCount = n;
}

// HLS (H.264 multi-resolucao): source_mp4 -> decode/scale/encode -> sink_hls.
int frag_process_hls(const char* session_id, FragEventFn fn, void* user)
{
    Exec x; exec_init(&x, session_id, FRAG_OUT_HLS, fn, user);
    GwFeedback fb = { ao_evento, &x };
    char base[768], fonte[900];
    if (!caminhos(session_id, base, sizeof(base), fonte, sizeof(fonte))) { gw_error(&fb, ERRO_FONTE); return -1; }

    int sw = 0, sh = 0; double duration = 0.0; char src_codec[16] = { 0 };
    mp4_video_info(fonte, &sw, &sh, 0, src_codec, &duration);
    if (sw <= 0 || sh <= 0 || duration <= 0.0) { gw_error(&fb, ERRO_FONTE); return -1; }

    PipeTrack pts[FRAG_MAX_TRACKS];
    MediaProfile profile; memset(&profile, 0, sizeof(profile));
    profile.Container = CONT_HLS_FMP4; profile.VideoCodec = MEDIA_CODEC_H264; profile.AudioCodec = MEDIA_CODEC_AAC;
    profile.SegmentMs = FRAG_HLS_SEGMENT_SECONDS * 1000; profile.Mode = GW_VOD;
    escada_de_audio(fonte, &profile, &x);
    aplica_modo_cortado(session_id, &profile);
    apply_session_output(session_id, &profile);
    escada_do_perfil(fonte, sw, sh, src_codec, &profile, pts);

    x.run.Duration = duration; x.run.SegmentMs = profile.SegmentMs;

    MediaSource* src = source_file_open(fonte);
    if (!src) { gw_error(&fb, ERRO_FONTE); return -1; }
    return run_gateway_session(session_id, src, &profile, base, &fb);   // fecha a fonte
}

// DASH + VP9/AV1 (WebM): source_mp4 -> decode/scale/encode {VP9|AV1} -> sink_dash, com o AAC
// da fonte numa faixa fMP4 propria.
int frag_process_dash(const char* session_id, int av1, FragEventFn fn, void* user)
{
    Exec x; exec_init(&x, session_id, FRAG_OUT_DASH, fn, user);
    GwFeedback fb = { ao_evento, &x };
    char base[768], fonte[900];
    if (!caminhos(session_id, base, sizeof(base), fonte, sizeof(fonte))) { gw_error(&fb, ERRO_FONTE); return -1; }

    int sw = 0, sh = 0; double duration = 0.0; char src_codec[16] = { 0 };
    mp4_video_info(fonte, &sw, &sh, 0, src_codec, &duration);
    if (sw <= 0 || sh <= 0 || duration <= 0.0) { gw_error(&fb, ERRO_FONTE); return -1; }

    PipeTrack pts[FRAG_MAX_TRACKS];
    MediaProfile profile; memset(&profile, 0, sizeof(profile));
    profile.Container = CONT_DASH_WEBM; profile.VideoCodec = av1 ? MEDIA_CODEC_AV1 : MEDIA_CODEC_VP9; profile.AudioCodec = MEDIA_CODEC_OPUS;
    profile.SegmentMs = 2000; profile.Mode = GW_VOD;
    escada_de_audio(fonte, &profile, &x);
    aplica_modo_cortado(session_id, &profile);
    apply_session_output(session_id, &profile);
    escada_do_perfil(fonte, sw, sh, src_codec, &profile, pts);

    x.run.Duration = duration; x.run.SegmentMs = profile.SegmentMs;
    x.run.Codec = (profile.VideoCodec == MEDIA_CODEC_AV1) ? "av1" : "vp9";   // o perfil da sessao pode ter trocado

    MediaSource* src = source_file_open(fonte);
    if (!src) { gw_error(&fb, ERRO_FONTE); return -1; }
    return run_gateway_session(session_id, src, &profile, base, &fb);   // fecha a fonte
}

// Arquivo unico: transcodifica a fonte inteira para um MP4 no codec pedido (o AAC original
// vai junto). Fonte no mesmo codec e resolucao => copia sem recodificar.
int frag_process_file(const char* session_id, const char* codec, FragEventFn fn, void* user)
{
    Exec x; exec_init(&x, session_id, FRAG_OUT_FILE, fn, user);
    GwFeedback fb = { ao_evento, &x };
    char base[768], fonte[900];
    if (!codec) codec = "";
    x.run.Codec = codec; x.run.Ext = "mp4";
    if (!caminhos(session_id, base, sizeof(base), fonte, sizeof(fonte))) { gw_error(&fb, ERRO_FONTE); return -1; }

    int sw = 0, sh = 0; double dur = 0.0; char src_codec[16] = { 0 };
    mp4_video_info(fonte, &sw, &sh, 0, src_codec, &dur);
    if (dur <= 0.0) { gw_error(&fb, ERRO_FONTE); return -1; }

    MediaCodec vcodec;
    if      (strcmp(codec, "av1")  == 0) vcodec = MEDIA_CODEC_AV1;
    else if (strcmp(codec, "vp9")  == 0) vcodec = MEDIA_CODEC_VP9;
    else if (strcmp(codec, "h265") == 0) vcodec = MEDIA_CODEC_H265;
    else if (strcmp(codec, "h264") == 0) vcodec = MEDIA_CODEC_H264;
    else { gw_error(&fb, "Codec desconhecido (use h264/h265/vp9/av1)."); return -1; }

    // VP9/AV1 tambem vao em MP4, com o AAC original: no WebM o audio teria de virar Opus, e
    // sem decoder de AAC o arquivo saia mudo.
    MediaProfile profile; memset(&profile, 0, sizeof(profile));
    profile.Container = CONT_MP4_FILE;
    profile.VideoCodec = vcodec;
    profile.AudioCodec = MEDIA_CODEC_AAC; profile.SegmentMs = 2000; profile.Mode = GW_VOD;
    aplica_modo_cortado(session_id, &profile);
    apply_session_output(session_id, &profile);

    MediaSource* src = source_file_open(fonte);
    if (!src) { gw_error(&fb, ERRO_FONTE); return -1; }
    return run_gateway_session(session_id, src, &profile, base, &fb);   // fecha a fonte
}
