//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Nucleo de sincronizacao (VOD). Puxa do source, decodifica/bypass/passthrough,
//  escala por rendition (libyuv), codifica no codec de saida, corta o fragmento no
//  keyframe e escreve no sink. Alocacoes via memory_pool; coberto pela suite do gateway.

#include "sync_gateway.h"
#include "gw_defaults.h"
#include "gw_path.h"   // gravacao conferida (RELEASE.html, item 2.1.4)
#include "dash_output.h"  // empacotamento e publicacao pertencem a saida
#include "gw_audio.h"     // escada de audio: ate duas faixas AAC (item 2.2.3)
#include "media_codec.h"
#include "gw_decode.h"     // GwVideoDec: decode unificado H264/H265/VP9/AV1
#include "enc_select.h"
#include "codec_plugin.h"
#include <string.h>     // backend que atendeu (reportado no TRACK_START)
#include "thread_pool.h"   // pool_* do xplatbase (paraleliza renditions)
#include "xplatbase.h"     // xcpu_count() (nucleos logicos p/ orcamento de threads)
#include "atomics.h"       // xatomic_int (backpressure/progresso)
#include "thread_wait.h"   // xwait_t: espera por sinal (substitui os busy-waits)
#include <stdio.h>
#include <stdlib.h>        // getenv (GW_PROFILE)

#ifdef HAVE_LIBYUV
#include "libyuv/scale.h"
#endif

#define GW_MAXR 10   // a escada tem ate 9 pistas (FRAG_MAX_TRACKS)

// Relogio monotono em segundos, para o perfil por etapa (GW_PROFILE, ver gateway_run).
#ifdef _WIN32
static double gw_now_s(void) { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart / (double)f.QuadPart; }
#else
#include <time.h>
static double gw_now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + t.tv_nsec * 1e-9; }
#endif

// Saida do gw_audio para o sink: a faixa i vai na pista (primeira pista de audio + i).
typedef struct { MediaSink* sink; int is_first; } GwAudioSink;
static void gw_audio_no_sink(void* user, int rendition, const GwPacket* pkt)
{
    GwAudioSink* s = (GwAudioSink*)user;
    if (s->is_first >= 0) s->sink->Write(s->sink, s->is_first + rendition, pkt);
}

// Reamostrador de taxa por PTS. Sem tocar no conteudo: decide QUAIS frames seguem, a
// partir do tempo de apresentacao. out_fps <= 0 desliga (tudo passa).
//
// Detalhe que custa 10% da taxa se ignorado: um pacote H.26x pode render MAIS DE UMA
// imagem, e o gateway atribui a todas o PTS do pacote. Com PTS repetido, a segunda imagem
// cairia sempre no mesmo instante da primeira e seria descartada -- pedir 5 fps entregava
// 4,5. O gate mantem um relogio proprio que avanca pelo menos um intervalo de ENTRADA a
// cada imagem, entao imagens irmas ocupam instantes distintos.
typedef struct
{
    int      out_fps;
    mtime_us next_due;
    mtime_us step;       // intervalo alvo de SAIDA
    mtime_us in_step;    // intervalo tipico de ENTRADA (para desempatar PTS repetido)
    mtime_us clock;      // PTS efetivo da ultima imagem vista
}
GwFpsGate;

static void gw_fps_gate_init(GwFpsGate* g, int out_fps, int in_fps)
{
    GW_ZERO(g, sizeof(*g));
    g->out_fps  = out_fps;
    g->step     = out_fps > 0 ? (mtime_us)(1000000.0 / (double)out_fps + 0.5) : 0;
    g->in_step  = in_fps  > 0 ? (mtime_us)(1000000.0 / (double)in_fps  + 0.5) : 0;
    g->next_due = MTIME_NONE;
    g->clock    = MTIME_NONE;
}

// 1 = esta imagem entra na saida; 0 = descarta.
static int gw_fps_gate_take(GwFpsGate* g, mtime_us pts)
{
    if (g->out_fps <= 0) return 1;

    // PTS que nao avancou (imagens irmas do mesmo pacote): usa o relogio interno.
    if (g->clock != MTIME_NONE && pts <= g->clock) pts = g->clock + (g->in_step > 0 ? g->in_step : 1);
    g->clock = pts;

    if (g->next_due == MTIME_NONE) { g->next_due = pts + g->step; return 1; }
    if (pts + 1 < g->next_due) return 0;          // ainda nao chegou a hora do proximo
    // Avanca a grade sem acumular atraso quando a fonte engasga.
    do { g->next_due += g->step; } while (g->next_due <= pts);
    return 1;
}

// Tempo de cada quadro DECODIFICADO. O decoder devolve os quadros em ordem de apresentacao,
// mas nao o tempo de cada um, e segura alguns pacotes antes de devolver o primeiro (atraso de
// reordenacao/threads). O tempo do pacote que ACABOU de entrar nao serve: era o que se usava,
// e cada quadro saia com o tempo de um pacote posterior -- medido num MP4 1080p: video
// deslocado ~0,54 s no inicio e ~0,83 s dali em diante, contra o audio, que segue o tempo
// da fonte. Aqui cada pacote enviado guarda o proprio tempo numa fila ORDENADA, e cada quadro
// que sai leva o menor: o k-esimo quadro apresentado recebe o k-esimo tempo.
#define GW_PTSQ_CAP 256
typedef struct { mtime_us v[GW_PTSQ_CAP]; int n; mtime_us last, pts_step; } GwPtsQueue;

static void ptsq_init(GwPtsQueue* q, mtime_us pts_step) { q->n = 0; q->last = MTIME_NONE; q->pts_step = pts_step > 0 ? pts_step : 33333; }

static void ptsq_put(GwPtsQueue* q, mtime_us pts)
{
    if (q->n == GW_PTSQ_CAP)   // decoder que descartou quadros: some o mais antigo
    { memmove(q->v, q->v + 1, sizeof(mtime_us) * (GW_PTSQ_CAP - 1)); q->n--; }
    int i = q->n;
    while (i > 0 && q->v[i - 1] > pts) { q->v[i] = q->v[i - 1]; i--; }
    q->v[i] = pts; q->n++;
}

// Fila vazia (um pacote rendeu mais de um quadro, ou o dreno do fim passou do que entrou):
// segue a cadencia a partir do ultimo tempo entregue.
static mtime_us ptsq_take(GwPtsQueue* q)
{
    mtime_us t;
    if (q->n > 0) { t = q->v[0]; memmove(q->v, q->v + 1, sizeof(mtime_us) * (size_t)(q->n - 1)); q->n--; }
    else t = q->last == MTIME_NONE ? 0 : q->last + q->pts_step;
    if (q->last != MTIME_NONE && t <= q->last) t = q->last + 1;   // nunca volta no tempo
    q->last = t;
    return t;
}

typedef struct GwRun GwRun;
typedef struct { GwRun* g; int r; } GwTask;   // arg de cada task do pool (1 rendition)

struct GwRun
{
    MediaSink* sink; const MediaProfile* prof; const GwFeedback* fb;
    int nrend; MediaCodec out_vcodec;
    int rw[GW_MAXR], rh[GW_MAXR], rbw[GW_MAXR]; const char* rname[GW_MAXR];
    MediaEncoder* venc[GW_MAXR];
    uint8_t* ry[GW_MAXR]; uint8_t* ru[GW_MAXR]; uint8_t* rv[GW_MAXR];
    mtime_us* fpts; int fpts_n, fpts_cap;
    mtime_us seg_start; int seg_ms;

    // --- paralelizacao das renditions (pool do xplatbase) ---
    ThreadPool* pool;                 // NULL = caminho serial (fallback)
    GwTask   tctx[GW_MAXR];           // args fixos das tasks (g, r)
    MediaPacket rpkt[GW_MAXR];        // pacote capturado por rendition no frame atual
    int      rhas[GW_MAXR];           // 1 se rpkt[r] tem pacote deste frame
    // frame atual (setado antes de disparar as tasks; valido ate o wait_idle):
    uint8_t *cy, *cu, *cv; int csy, csu, csv, cw, ch; int64_t cidx;

    // --- parametros dentro das amostras (GW_CUT_SMART) ---
    // Cada quadro-chave do trecho recodificado leva os SPS/PPS do ENCODER: a pista muda de
    // parametros no meio, e quem entra num segmento precisa dos que valem ali. O encoder pode
    // manda-los so no primeiro quadro-chave; os seguintes ganham uma copia.
    int      inband;
    uint8_t  enc_ps[2048]; int enc_ps_len;
    uint8_t* inb_buf; int inb_cap;

    // --- perfil por etapa (variavel de ambiente GW_PROFILE=1; RELEASE.html, item 2.2.4) ---
    // Soma, em segundos, do que cada etapa gastou: a leitura e o decode na linha principal, a
    // reducao e o encode de cada pista nas tarefas, o passo inteiro de cada quadro (a barreira)
    // e a gravacao no sink. Sai no stderr no fim do preparo. Desligado, nao mede nada.
    int      profiling;
    double   p_read, p_dec, p_frame, p_emit, p_copy, p_esc[GW_MAXR], p_enc[GW_MAXR];

    // --- quadro nas pistas enquanto a linha principal decodifica o seguinte (item 2.2.4) ---
    int      frame_pending;                // 1 = ha tarefas do quadro atual no pool; o EMIT ainda nao saiu
    uint8_t* qbuf; size_t qcap;       // copia do quadro que as pistas estao lendo

    // --- o caminho por-frame em etapas (item 2.3.1): o que eram variaveis locais do gateway_run ---
    const MediaStreamInfo* vin; const MediaStreamInfo* ain; int vidx, aidx, fps_in;
    mtime_us all_us;                 // GW_CUT_SHOW_ALL: quanto todo pacote anda
    int      v_passthrough, recode_preroll, copy_cut;
    int      hib;                     // modo "primeiro grupo": 1 = recodificando o 1o grupo, 2 = copiando o resto
    mtime_us comp_us;                 // copia de arquivo cortado: o trecho escondido, comprimido
    GwVideoDec* dec; GwFpsGate fps_gate; GwPtsQueue ptsq;
    GwAudio* ga; GwAudioSink as;
    mtime_us shift_p, shift_d; int shift_ok;   // bypass em segmentos: desl_p anda a apresentacao, desl_d so a decodificacao
    uint8_t  ps_orig[2048]; int ps_ok;          // SPS/PPS da origem (modo "primeiro grupo")
    mtime_us last_prog, last_vpts;
};

// Percorre os NALs de um pacote Annex-B. Devolve o inicio do NAL (depois do codigo de inicio)
// e poe em *fim onde ele acaba; -1 quando nao ha mais.
static int gw_nal(const uint8_t* d, int n, int* i, int* end)
{
    while (*i + 3 < n)
    {
        int sc = (d[*i] == 0 && d[*i+1] == 0 && d[*i+2] == 1) ? 3 : (*i + 4 < n && d[*i] == 0 && d[*i+1] == 0 && d[*i+2] == 0 && d[*i+3] == 1) ? 4 : 0;
        if (!sc) { (*i)++; continue; }
        int nal_start = *i + sc, j = nal_start;
        while (j + 3 < n && !(d[j] == 0 && d[j+1] == 0 && (d[j+2] == 1 || (d[j+2] == 0 && d[j+3] == 1)))) j++;
        *end = (j + 3 < n) ? j : n; *i = *end;
        return nal_start;
    }
    return -1;
}

// 1 se o pacote traz um quadro-chave que FECHA o grupo: nada depois dele depende do que veio
// antes. No H.264 e o IDR. No H.265 so IDR_W_RADL e IDR_N_LP (tipos 19 e 20): CRA e BLA tambem
// sao pontos de entrada, mas podem trazer quadros que dependem do grupo anterior.
static int gw_is_closed_gop(const uint8_t* d, int n, int hevc)
{
    int i = 0, end = 0, nal_start;
    while ((nal_start = gw_nal(d, n, &i, &end)) >= 0)
    {
        int type = hevc ? (d[nal_start] >> 1) & 0x3F : d[nal_start] & 0x1F;
        if (hevc ? (type == 19 || type == 20) : type == 5) return 1;
    }
    return 0;
}

// Copia para 'out' so os conjuntos de parametros (SPS/PPS do H.264; VPS/SPS/PPS do H.265) de um
// pacote Annex-B, cada um com o seu codigo de inicio. Devolve o tamanho; 0 se nao ha nenhum.
static int gw_param_sets(const uint8_t* d, int n, uint8_t* out, int cap, int hevc)
{
    int o = 0, i = 0, end = 0, nal_start;
    while ((nal_start = gw_nal(d, n, &i, &end)) >= 0)
    {
        int type = hevc ? (d[nal_start] >> 1) & 0x3F : d[nal_start] & 0x1F;
        int e_ps = hevc ? (type >= 32 && type <= 34) : (type == 7 || type == 8);
        if (e_ps && o + 4 + (end - nal_start) <= cap)
        {
            out[o++] = 0; out[o++] = 0; out[o++] = 0; out[o++] = 1;
            GW_COPY(out + o, d + nal_start, end - nal_start); o += end - nal_start;
        }
    }
    return o;
}

static mtime_us pts_of(GwRun* g, int64_t idx)
{ return (idx >= 0 && idx < g->fpts_n) ? g->fpts[idx] : (g->fpts_n ? g->fpts[g->fpts_n - 1] : 0); }

// Escreve 1 pacote de video no sink; corta o segmento na fronteira (keyframe da rendition 0).
static void emit_vpkt(GwRun* g, int r, const MediaPacket* p)
{
    GwPacket gp; GW_ZERO(&gp, sizeof(gp));
    gp.Stream = r; gp.Data = p->Data; gp.Size = p->Size; gp.KeyFrame = p->KeyFrame;
    gp.Pts = gp.Dts = pts_of(g, p->Pts);
    if (g->inband && r == 0 && p->KeyFrame)
    {
        uint8_t ps[2048]; int n = gw_param_sets(p->Data, p->Size, ps, (int)sizeof(ps), g->out_vcodec == MEDIA_CODEC_H265);
        if (n > 0) { GW_COPY(g->enc_ps, ps, n); g->enc_ps_len = n; }
        else if (g->enc_ps_len > 0)
        {
            int total = g->enc_ps_len + p->Size;
            if (total > g->inb_cap) { g->inb_buf = (uint8_t*)GW_REALLOC(g->inb_buf, (size_t)total); g->inb_cap = total; }
            GW_COPY(g->inb_buf, g->enc_ps, g->enc_ps_len); GW_COPY(g->inb_buf + g->enc_ps_len, p->Data, p->Size);
            gp.Data = g->inb_buf; gp.Size = total;
        }
    }
    if (r == 0 && p->KeyFrame)
    {
        // Tolerancia de 25%: exigir o alvo CHEIO fazia o keyframe que chega um instante
        // antes ser recusado, e o segmento ia ate o keyframe seguinte -- com GOP igual ao
        // alvo (o caso do ao vivo), isso DOBRAVA a duracao (2s viravam ~3,6s).
        if (g->seg_start == MTIME_NONE) g->seg_start = gp.Pts;
        else if (gp.Pts - g->seg_start >= (mtime_us)g->seg_ms * 750) { g->sink->Cut(g->sink, gp.Pts); g->seg_start = gp.Pts; }
    }
    g->sink->Write(g->sink, r, &gp);
}

// Task do pool: escala (se preciso) e codifica 1 frame numa rendition, guardando o
// pacote em g->rpkt[r] (o EMIT no sink e feito depois, na main thread, em ordem).
// So toca estado por-rendition (venc[r], ry/ru/rv[r], rpkt[r]) -> seguro em paralelo.
// memop e thread-safe (mimalloc + remote_free), entao alloc/scale aqui e ok.
static void rend_task(void* arg)
{
    GwTask* t = (GwTask*)arg; GwRun* g = t->g; int r = t->r;
    g->rhas[r] = 0;
    int rw = g->rw[r], rh = g->rh[r];
    uint8_t *Y = g->cy, *U = g->cu, *V = g->cv; int SY = g->csy, SU = g->csu, SV = g->csv;
    double t0 = g->profiling ? gw_now_s() : 0, t1 = t0;
    if (rw != g->cw || rh != g->ch)
    {
        int cw = (rw + 1) / 2, ch = (rh + 1) / 2;
        if (!g->ry[r]) { g->ry[r] = (uint8_t*)GW_ALLOC((size_t)rw * rh); g->ru[r] = (uint8_t*)GW_ALLOC((size_t)cw * ch); g->rv[r] = (uint8_t*)GW_ALLOC((size_t)cw * ch); }
#ifdef HAVE_LIBYUV
        I420Scale(g->cy, g->csy, g->cu, g->csu, g->cv, g->csv, g->cw, g->ch, g->ry[r], rw, g->ru[r], cw, g->rv[r], cw, rw, rh, kFilterBilinear);
#else
        return;   // sem libyuv nao ha rescale
#endif
        Y = g->ry[r]; U = g->ru[r]; V = g->rv[r]; SY = rw; SU = cw; SV = cw;
    }
    if (g->profiling) { t1 = gw_now_s(); g->p_esc[r] += t1 - t0; }
    MediaFrame mf; GW_ZERO(&mf, sizeof(mf));
    mf.Kind = MEDIA_KIND_VIDEO; mf.Width = rw; mf.Height = rh;
    mf.Y = Y; mf.StrideY = SY; mf.U = U; mf.StrideU = SU; mf.V = V; mf.StrideV = SV; mf.Pts = g->cidx;
    g->venc[r]->SendFrame(g->venc[r], &mf);
    // lag_in_frames=0 (realtime) => no maximo 1 pacote por frame. O Data fica valido
    // ate o proximo SendFrame nesta rendition (= proximo frame, apos o emit desta).
    MediaPacket p;
    if (g->venc[r]->ReceivePacket(g->venc[r], &p) == 1) { g->rpkt[r] = p; g->rhas[r] = 1; }
    if (g->profiling) g->p_enc[r] += gw_now_s() - t1;
}

// Termina o quadro que esta nas pistas (se houver): espera as tarefas e faz o EMIT, em ordem de
// pista, na linha principal (o sink e tocado so por ela). Quem vai esvaziar os encoders, trocar
// de modo ou fechar o sink chama isto antes.
static void gw_finish_frame(GwRun* g)
{
    if (!g->frame_pending) return;
    double t0 = g->profiling ? gw_now_s() : 0;
    pool_wait_idle_relative(g->pool);
    double t1 = g->profiling ? gw_now_s() : 0;
    // EMIT em ordem de rendition (r==0 controla o corte de segmento).
    for (int r = 0; r < g->nrend; r++) if (g->rhas[r]) emit_vpkt(g, r, &g->rpkt[r]);
    g->frame_pending = 0;
    if (g->profiling) { double t2 = gw_now_s(); g->p_frame += t1 - t0; g->p_emit += t2 - t1; }
}

// Registra o pts do frame e codifica TODAS as renditions em paralelo (pool).
//
// Com pool, o quadro vai para as pistas e a funcao VOLTA sem esperar (RELEASE.html, item 2.2.4):
// enquanto as pistas reduzem e codificam o quadro N, a linha principal ja le e decodifica o N+1.
// Antes era passo travado -- decode, pistas, espera, decode... --, e no HLS de uma fonte 4K os
// 10 s de decode somavam aos 18,5 s das pistas em vez de correr junto. O quadro e copiado para um
// buffer do gateway porque o do decoder (ou o pacote cru da fonte) vale so ate a proxima chamada.
// A espera pelo quadro anterior fica no comeco (gw_finish_frame), e o EMIT continua em ordem.
static void encode_frame(GwRun* g, uint8_t* y, int sy, uint8_t* u, int su, uint8_t* v, int sv, int w, int h, mtime_us pts)
{
    int idx = g->fpts_n;
    if (g->fpts_n == g->fpts_cap) { g->fpts_cap = g->fpts_cap ? g->fpts_cap * 2 : 1024; g->fpts = (mtime_us*)GW_REALLOC(g->fpts, (size_t)g->fpts_cap * sizeof(mtime_us)); }
    g->fpts[g->fpts_n++] = pts;

    if (!g->pool)
    {
        g->cy = y; g->csy = sy; g->cu = u; g->csu = su; g->cv = v; g->csv = sv; g->cw = w; g->ch = h; g->cidx = idx;
        for (int r = 0; r < g->nrend; r++) g->rhas[r] = 0;
        for (int r = 0; r < g->nrend; r++) if (g->venc[r]) rend_task(&g->tctx[r]);
        for (int r = 0; r < g->nrend; r++) if (g->rhas[r]) emit_vpkt(g, r, &g->rpkt[r]);
        return;
    }

    gw_finish_frame(g);   // as pistas ainda leem o buffer do quadro anterior
    double t0 = g->profiling ? gw_now_s() : 0;
    int cw = (w + 1) / 2, ch = (h + 1) / 2;
    size_t ny = (size_t)w * h, nc = (size_t)cw * ch;
    if (ny + 2 * nc > g->qcap)
    {
        GW_FREE(g->qbuf); g->qbuf = (uint8_t*)GW_ALLOC(ny + 2 * nc); g->qcap = g->qbuf ? ny + 2 * nc : 0;
        if (!g->qbuf) return;   // sem memoria: o quadro fica de fora
    }
    uint8_t *qy = g->qbuf, *qu = qy + ny, *qv = qu + nc;
    for (int j = 0; j < h; j++) GW_COPY(qy + (size_t)j * w, y + (size_t)j * sy, w);
    for (int j = 0; j < ch; j++) { GW_COPY(qu + (size_t)j * cw, u + (size_t)j * su, cw); GW_COPY(qv + (size_t)j * cw, v + (size_t)j * sv, cw); }
    if (g->profiling) g->p_copy += gw_now_s() - t0;

    g->cy = qy; g->csy = w; g->cu = qu; g->csu = cw; g->cv = qv; g->csv = cw; g->cw = w; g->ch = h; g->cidx = idx;
    for (int r = 0; r < g->nrend; r++) g->rhas[r] = 0;
    for (int r = 0; r < g->nrend; r++) if (g->venc[r]) pool_submit_relative(g->pool, rend_task, &g->tctx[r]);
    g->frame_pending = 1;
}

// ============================================================================
//  Segment-parallel (DASH-WebM, video-only): decode UMA vez na main, bufferiza
//  K segmentos e dispara tasks (rendition x segmento) no pool. Cada task tem seu
//  proprio encoder (Threads=1) e entrega o chunk a saida. Com
//  ~nsegs x nrend tasks pequenas, os nucleos ficam cheios. memop e thread-safe.
// ============================================================================
#define GW_SP_KBUF 4        // segmentos em voo (memoria ~ K * frames_seg * bytes_frame); um deles fica retido (ver SP_ALVO)
#define GW_SP_MAXF 256      // teto de frames por segmento (fecha antes se estourar)
#define GW_SP_BUDGET (1024.0 * 1024.0 * 1024.0)   // bytes de quadros em voo; abaixo dele, K cai ate 2 (ver gw_dash_segpar)
#define GW_SP_MAX_PX    (1920 * 1088)                 // maior pista que vai pelo segment-parallel (ver gateway_run)

// Pixels da maior pista do perfil (ja efetivo: sem escada, a resolucao do perfil).
static int gw_largest_track_px(const MediaProfile* p)
{
    int m = p->RenditionCount > 0 ? 0 : p->Width * p->Height;
    for (int r = 0; r < p->RenditionCount; r++) { int px = p->Renditions[r].Width * p->Renditions[r].Height; if (px > m) m = px; }
    return m;
}

typedef struct { uint8_t *y,*u,*v; int sy,su,sv,w,h; int64_t ms; } SpFrame;
typedef struct {
    SpFrame f[GW_SP_MAXF]; int nf; int seg_no;
    xatomic_int pending;    // tasks restantes; 0 => main pode reciclar o slot
    int in_use;
} SpSeg;
typedef struct {
    DashOutput* output; MediaCodec codec; int fps; int seg_ms; int nrend;
    int rw[GW_MAXR], rh[GW_MAXR], rbw[GW_MAXR]; const char* rname[GW_MAXR];
    xatomic_int done[GW_MAXR];   // segmentos concluidos por rendition (progresso)
    xatomic_int abort;           // 1 = cancelamento cooperativo; tasks saem sem gravar
    xatomic_int failed;          // 1 = alguma task falhou (encoder/mux/alloc)
    xwait_t     wait;            // as tasks acordam a main (fim de task) -> sem busy-wait
    const GwFeedback* fb;        // erros das tasks sobem para a UI
    int sw, sh;                  // resolucao em que os quadros sao guardados (0 = a da fonte; ver gw_dash_segpar)
    int kbuf;                    // segmentos em voo nesta execucao (2..GW_SP_KBUF, pelo orcamento de memoria)
    uint32_t owner;                     // codec_use_owner of who started it
} SpCtx;
typedef struct { SpCtx* c; SpSeg* seg; int r; } SpArg;


// Limite REAL de paralelismo do codec para uma resolucao (nao presumido):
//  - VP9: o paralelismo estrutural sao as COLUNAS DE TILE independentes. Cada coluna
//    precisa de >=256px de largura e o total e potencia de 2 (VP9E_SET_TILE_COLUMNS = log2).
//    Ex.: 1920->4, 1280->4, 854->2, 640->2, 428->1, 256->1. (row-mt fica ligado e distribui
//    essas threads pelas linhas; nao aumenta o nro de unidades independentes.)
//  - AV1 (SVT): paraleliza pipeline/tiles/segmentos e usa praticamente todos os cores.
// O orcamento de threads e o de nucleos LOGICOS (ver gateway_run, item 2.2.4).
static int codec_thread_limit(MediaCodec codec, int w, int h, int n_cores)
{
    (void)h;
    if (n_cores < 1) n_cores = 1;
    if (codec == MEDIA_CODEC_AV1)  return n_cores;         // SVT-AV1: pipeline/tiles/segmentos -> cores
    if (codec == MEDIA_CODEC_H265) return n_cores;         // x265: frame-threads + WPP -> escala p/ cores
    if (codec == MEDIA_CODEC_H264)                        // openh264: por SLICES, satura ~2-4
    {
        int t = 4; if (t > n_cores) t = n_cores; return t;
    }
    int tile_cols = 1;                                   // VP9: colunas de tile (>=256px cada)
    while (w / (tile_cols * 2) >= 256 && tile_cols < 64) tile_cols *= 2;
    if (tile_cols > n_cores) tile_cols = n_cores;
    return tile_cols;
}

// Task: encoda 1 rendition de 1 segmento e grava chunk-<name>-<seg+1>.webm.
static void sp_task(void* arg)
{
    SpArg* a = (SpArg*)arg; SpCtx* c = a->c; SpSeg* seg = a->seg; int r = a->r;
    int rw = c->rw[r], rh = c->rh[r];
    MediaEncoderParams ep; GW_ZERO(&ep, sizeof(ep));
    ep.Codec = c->codec; ep.Width = rw; ep.Height = rh; ep.Fps = c->fps; ep.BitrateBps = c->rbw[r]; ep.SpeedPreset = 8; ep.Threads = 1;
    // Segment-parallel fica em SOFTWARE de proposito, mesmo com hardware disponivel:
    //  - abre UM encoder por segmento x rendition, em paralelo; a GeForce limita quantas
    //    sessoes NVENC rodam juntas, entao parte das tasks cairia para software;
    //  - e isso misturaria encoders DENTRO de uma mesma rendition, com cabecalhos de
    //    sequencia diferentes -- o init segment do AV1 carrega um so (av1C).
    // Aqui o degrau que escala e o THREADS: nsegs x nrend tasks enchem todos os nucleos.
    ep.Accel = MEDIA_ACCEL_SOFTWARE;
    if (atomic_get_inline(&c->abort))   // cancelado antes de comecar: nao cria arquivo
    {
        atomic_add_inline(&c->done[r], 1);
        atomic_sub_inline(&seg->pending, 1);
        thread_wait_wake_inline(&c->wait);
        return;
    }
    uint32_t before = codec_use_owner_now();
    codec_use_owner(c->owner);          // the pool's thread works for whoever asked for the gateway
    MediaEncoder* enc = media_encoder_open(&ep);
    codec_use_owner(before);
    DashChunk* cm = dash_output_chunk(c->output, r, seg->seg_no + 1);   // startNumber=1
    if (!enc || !cm)
    {
        // Falha silenciosa aqui produzia um segmento faltando no manifesto (o player
        // morre no meio). Sinaliza para o gateway abortar e reportar.
        atomic_set_inline(&c->failed, 1);
        if (enc) gw_error(c->fb, "gateway: failed to open the output WebM chunk.");
        else     gw_no_codec(c->fb, c->codec, "gateway: video encoder unavailable for a rendition");
    }
    if (enc && cm)
    {
        uint8_t *sy = 0, *su = 0, *sv = 0;
        for (int i = 0; i < seg->nf; i++)
        {
            if (atomic_get_inline(&c->abort)) break;   // cancelamento cooperativo
            SpFrame* f = &seg->f[i];
            uint8_t *Y = f->y, *U = f->u, *V = f->v; int SY = f->sy, SU = f->su, SV = f->sv;
            if (rw != f->w || rh != f->h)
            {
                int cw = (rw + 1) / 2, ch = (rh + 1) / 2;
                if (!sy) { sy = (uint8_t*)GW_ALLOC((size_t)rw * rh); su = (uint8_t*)GW_ALLOC((size_t)cw * ch); sv = (uint8_t*)GW_ALLOC((size_t)cw * ch); }
                if (!sy || !su || !sv) { atomic_set_inline(&c->failed, 1); gw_error(c->fb, "gateway: out of memory to scale the track."); break; }
#ifdef HAVE_LIBYUV
                I420Scale(f->y, f->sy, f->u, f->su, f->v, f->sv, f->w, f->h, sy, rw, su, cw, sv, cw, rw, rh, kFilterBilinear);
                Y = sy; U = su; V = sv; SY = rw; SU = cw; SV = cw;
#else
                continue;   // sem libyuv nao ha rescale
#endif
            }
            MediaFrame mf; GW_ZERO(&mf, sizeof(mf));
            mf.Kind = MEDIA_KIND_VIDEO; mf.Width = rw; mf.Height = rh;
            mf.Y = Y; mf.StrideY = SY; mf.U = U; mf.StrideU = SU; mf.V = V; mf.StrideV = SV; mf.Pts = i;   // vpx timebase 1/fps
            if (enc->SendFrame(enc, &mf) < 0) { atomic_set_inline(&c->failed, 1); gw_error(c->fb, "gateway: the encoder rejected a frame."); break; }
            MediaPacket p; while (enc->ReceivePacket(enc, &p) == 1) dash_chunk_write(cm, f->ms, p.KeyFrame, p.Data, p.Size);
        }
        enc->SendFrame(enc, 0);   // drena
        { MediaPacket p; int64_t lastms = seg->nf ? seg->f[seg->nf - 1].ms : 0; while (enc->ReceivePacket(enc, &p) == 1) dash_chunk_write(cm, lastms, p.KeyFrame, p.Data, p.Size); }
        GW_FREE(sy); GW_FREE(su); GW_FREE(sv);
    }
    if (cm && dash_chunk_close(cm) != 0 && !atomic_get_inline(&c->abort))   // grava chunk-<name>-<seg+1>.webm
    {
        // chunk que nao se gravou: o preparo para e nada e publicado (RELEASE.html, item 2.1.4)
        atomic_set_inline(&c->failed, 1);
        gw_error(c->fb, "gateway: failed to write a WebM chunk (disk full or write error).");
    }
    if (enc) enc->Close(enc);
    atomic_add_inline(&c->done[r], 1);
    atomic_sub_inline(&seg->pending, 1);
    thread_wait_wake_inline(&c->wait);   // libera a main (backpressure / espera final)
}

static void sp_seg_free(SpSeg* s)
{
    for (int i = 0; i < s->nf; i++) { GW_FREE(s->f[i].y); GW_FREE(s->f[i].u); GW_FREE(s->f[i].v); }
    s->nf = 0; s->in_use = 0;
}
// 1 = frame acumulado; 0 = segmento cheio (o chamador deve fechar e abrir outro);
// -1 = falha de alocacao (erro real, o chamador aborta). Antes as tres situacoes eram
// um 'return' mudo: o frame sumia do segmento sem ninguem ficar sabendo.
// Fonte maior que a maior pista nos dois lados: o quadro ja e guardado reduzido para ela (uma
// reducao so, aqui, em vez de uma por task); senao, copiado como chegou.
static int sp_seg_append(const SpCtx* c, SpSeg* s, uint8_t* y, int sy, uint8_t* u, int su, uint8_t* v, int sv, int w, int h, int64_t ms)
{
    if (s->nf >= GW_SP_MAXF) return 0;
    int tw = w, th = h;
#ifdef HAVE_LIBYUV
    if (c->sw > 0 && w > c->sw && h > c->sh) { tw = c->sw; th = c->sh; }
#else
    (void)c;
#endif
    int cw = (tw + 1) / 2, ch = (th + 1) / 2;
    SpFrame* f = &s->f[s->nf];
    f->y = (uint8_t*)GW_ALLOC((size_t)tw * th); f->u = (uint8_t*)GW_ALLOC((size_t)cw * ch); f->v = (uint8_t*)GW_ALLOC((size_t)cw * ch);
    if (!f->y || !f->u || !f->v) { GW_FREE(f->y); GW_FREE(f->u); GW_FREE(f->v); f->y = f->u = f->v = 0; return -1; }
    if (tw != w || th != h)
    {
#ifdef HAVE_LIBYUV
        I420Scale(y, sy, u, su, v, sv, w, h, f->y, tw, f->u, cw, f->v, cw, tw, th, kFilterBilinear);
#endif
    }
    else
    {
        for (int rr = 0; rr < th; rr++) GW_COPY(f->y + (size_t)rr * tw, y + (size_t)rr * sy, tw);
        for (int rr = 0; rr < ch; rr++) { GW_COPY(f->u + (size_t)rr * cw, u + (size_t)rr * su, cw); GW_COPY(f->v + (size_t)rr * cw, v + (size_t)rr * sv, cw); }
    }
    f->sy = tw; f->su = cw; f->sv = cw; f->w = tw; f->h = th; f->ms = ms;
    s->nf++;
    return 1;
}

// 'tl' = inicio REAL de cada segmento despachado. O segmento fecha no primeiro quadro que
// passa de seg_ms, entao so dura seg_ms exatos quando seg_ms e multiplo do tempo de quadro
// (24, 25, 30 fps). A 29,97 fps sao 60 quadros = 2002 ms: declarar "2000" deixava cada
// segmento 2 ms mais adiantado que o anterior no manifesto (medido: 20 ms no 11o; num video
// de 1 h seriam 3,6 s), e o player pedia o segmento errado para o tempo que queria.
// 1 = manifesto gravado inteiro.
// Audio do DASH segment-parallel: processamento entrega pacotes ao contexto opaco de saida.
typedef struct { GwAudio* ga; DashOutput* output; } SpAud;

static void sp_aud_out(void* user, int rendition, const GwPacket* pkt)
{
    SpAud* s = (SpAud*)user;
    dash_output_audio_write(s->output, rendition, pkt);
}

static void sp_aud_open(SpAud* s, const MediaStreamInfo* ain, const MediaProfile* p, SpCtx* c, const GwFeedback* fb)
{
    int sides[GW_MAXR];
    GW_ZERO(s, sizeof(*s)); s->output = c->output;
    for (int r = 0; r < c->nrend; r++) sides[r] = c->rw[r] < c->rh[r] ? c->rw[r] : c->rh[r];
    s->ga = gw_audio_open(ain, p, sides, c->nrend, fb);
    for (int i = 0; i < gw_audio_renditions(s->ga); i++)
    {
        const GwAudioRendition* fa = gw_audio_rendition(s->ga, i);
        MediaTrackOut t; GW_ZERO(&t, sizeof(t));
        t.Type = MSTREAM_AUDIO; t.Codec = MEDIA_CODEC_AAC; t.Name = fa->Name;
        t.Extra = fa->Asc; t.ExtraLen = fa->AscLen; t.SampleRate = fa->SampleRate; t.Channels = fa->Channels;
        if (!dash_output_audio_add(c->output, &t)) atomic_set_inline(&c->failed, 1);
    }
}

static void sp_aud_close(SpAud* s)
{
    gw_audio_close(s->ga); GW_ZERO(s, sizeof(*s));
}

// ---- o laco do segment-parallel, com o estado explicito (RELEASE.html, item 2.3.1) ----------
// Antes eram tres macros (SP_DISPATCH, SP_PEGA, SP_ALVO) que mexiam em quinze variaveis locais
// do gw_dash_segpar. O comportamento e o mesmo; so o estado ficou num lugar so.
typedef struct
{
    SpCtx*      c;
    ThreadPool* pool;
    SpSeg       segs[GW_SP_KBUF];
    SpArg       args[GW_SP_KBUF][GW_MAXR];
    int         seg_no;                 // segmentos despachados (so avanca no despacho)
    int64_t     max_ms;                 // ultimo quadro guardado (ms)
    SpSeg*      cur; int cur_slot; int64_t seg_base;    // segmento que esta enchendo
    SpSeg*      next_seg; int next_slot; int64_t next_base; // o seguinte, quando o atual ja encheu
    SpSeg*      target;                   // onde o quadro atual entra (cur ou prox)
    int         min_ms;                 // o seguinte precisa disto antes do atual ser despachado
}
SpLoop;

// Fecha (dispara) o segmento atual. seg_no so avanca AQUI: antes era incrementado no acquire,
// entao um slot adquirido e nunca despachado (EOF logo apos o acquire) deixava seg_no maior que
// o total real de tasks -> a espera final (done >= seg_no) nunca era satisfeita e o gateway
// travava para sempre.
static void sp_dispatch(SpLoop* L)
{
    SpSeg* cur = L->cur;
    if (cur && cur->nf > 0)
    {
        if (!dash_output_segment(L->c->output, L->seg_base, L->c->seg_ms))
        { atomic_set_inline(&L->c->failed, 1); atomic_set_inline(&L->c->abort, 1); sp_seg_free(cur); L->cur = 0; return; }
        cur->seg_no = L->seg_no++; atomic_set_inline(&cur->pending, L->c->nrend);
        for (int r = 0; r < L->c->nrend; r++)
        {
            SpArg* a = &L->args[L->cur_slot][r]; a->c = L->c; a->seg = cur; a->r = r;
            if (L->pool) pool_submit_relative(L->pool, sp_task, a); else sp_task(a);
        }
    }
    else if (cur) cur->in_use = 0;
    L->cur = 0;
}

// Pega um slot livre (in_use==0) OU concluido (pending==0) p/ reciclar; dorme se cheio.
// A espera e por SINAL (thread_wait): a task acorda a main ao terminar. O busy-wait anterior
// queimava um nucleo inteiro justamente quando o pool estava saturado. 'evita' = slot que a
// main esta SEGURANDO sem ter despachado (in_use com pending 0): sem isso ele seria reciclado
// com os quadros dentro.
static SpSeg* sp_take(SpLoop* L, int avoid, int* slot)
{
    SpSeg* dst = 0;
    for (;;)
    {
        for (int k = 0; k < L->c->kbuf; k++)
        {
            if (k == avoid) continue;
            if (!L->segs[k].in_use) { dst = &L->segs[k]; *slot = k; break; }
            if (atomic_get_inline(&L->segs[k].pending) == 0) { sp_seg_free(&L->segs[k]); dst = &L->segs[k]; *slot = k; break; }
        }
        if (dst) break;
        thread_wait_sleep_for_inline(&L->c->wait, 20000);   // backpressure: teto de 20ms
    }
    dst->nf = 0; dst->in_use = 1; atomic_set_inline(&dst->pending, 0);
    return dst;
}

// Segmento em que o quadro do instante 'fms' entra. Quando o atual enche, ele NAO e despachado
// na hora: os quadros seguintes vao para 'prox', e o atual so segue para o encode quando 'prox'
// ja tem min_ms. Se o video acabar antes, o que esta em 'prox' volta para o atual (ver
// sp_fecha_resto). Sem essa espera, um video de 24,04 s virava 12 segmentos de 2 s e um ultimo
// de UM quadro (41 ms) -- medido.
static void sp_target(SpLoop* L, int64_t fms)
{
    if (!L->cur) { L->cur = sp_take(L, -1, &L->cur_slot); L->seg_base = fms; }
    else if (L->next_seg && (fms - L->next_base) >= L->min_ms)
    { sp_dispatch(L); L->cur = L->next_seg; L->cur_slot = L->next_slot; L->seg_base = L->next_base; L->next_seg = 0; }
    if (!L->next_seg && ((fms - L->seg_base) >= L->c->seg_ms || L->cur->nf >= GW_SP_MAXF))
    { L->next_seg = sp_take(L, L->cur_slot, &L->next_slot); L->next_base = fms; }
    L->target = L->next_seg ? L->next_seg : L->cur;
}

// Guarda um quadro no segmento certo. -1 = sem memoria (o erro ja saiu).
static int sp_frame(SpLoop* L, uint8_t* y, int sy, uint8_t* u, int su, uint8_t* v, int sv, int w, int h, int64_t fms)
{
    sp_target(L, fms);
    if (sp_seg_append(L->c, L->target, y, sy, u, su, v, sv, w, h, fms) < 0)
    { gw_error(L->c->fb, "gateway: out of memory to buffer the segment."); atomic_set_inline(&L->c->abort, 1); return -1; }
    if (fms > L->max_ms) L->max_ms = fms;
    return 0;
}

// Fim do video: despacha o que falta. Interrompido, o segmento parcial nao vai para o disco.
static void sp_close_rest(SpLoop* L, int aborted)
{
    if (aborted) { if (L->cur) { sp_seg_free(L->cur); L->cur = 0; } if (L->next_seg) { sp_seg_free(L->next_seg); L->next_seg = 0; } return; }
    if (!L->next_seg) { sp_dispatch(L); return; }   // ultimo segmento
    // fim do video com um resto em 'prox': curto demais para ser segmento, volta para o atual
    int frame_dur = L->c->fps > 0 ? 1000 / L->c->fps : 33;
    SpSeg *cur = L->cur, *next_seg = L->next_seg;
    if (cur && (L->max_ms - L->next_base) + frame_dur < L->min_ms && cur->nf + next_seg->nf <= GW_SP_MAXF)
    {
        for (int i = 0; i < next_seg->nf; i++) cur->f[cur->nf++] = next_seg->f[i];   // os quadros mudam de dono
        next_seg->nf = 0; next_seg->in_use = 0; L->next_seg = 0;
        sp_dispatch(L);
    }
    else
    {
        sp_dispatch(L);
        L->cur = L->next_seg; L->cur_slot = L->next_slot; L->seg_base = L->next_base; L->next_seg = 0;
        sp_dispatch(L);
    }
}

// Aguarda os encodes, emitindo progresso e "pronto" POR PISTA (barras distintas). done[r] =
// segmentos concluidos da rendition r; total por pista = seg_no. 'demit' marca as pistas cujo
// "pronto" ja saiu. Devolve 'aborted' (uma task pode ter falhado depois do laco de leitura).
static int sp_wait(SpLoop* L, int aborted, int* demit)
{
    SpCtx* c = L->c; int lastp[GW_MAXR];
    for (int r = 0; r < c->nrend; r++) { lastp[r] = -1; demit[r] = 0; }
    for (;;)
    {
        int alldone = 1;
        for (int r = 0; r < c->nrend; r++)
        {
            int d = atomic_get_inline(&c->done[r]);
            if (d != lastp[r] && !aborted) { lastp[r] = d; GwEvent e; GW_ZERO(&e, sizeof(e)); e.Kind = GW_EV_PROGRESS; e.Name = c->rname[r]; e.Progress = L->seg_no > 0 ? (double)d / L->seg_no : 0; gw_emit(c->fb, &e); }
            // seg_no == 0: nenhum segmento chegou a ser despachado (interrompido logo no comeco, ou
            // o init nao se gravou) -- nao ha task a esperar. Antes este laco girava para sempre.
            if (L->seg_no == 0 || d >= L->seg_no)
            {
                if (!demit[r] && !aborted) { demit[r] = 1; GwEvent e; GW_ZERO(&e, sizeof(e)); e.Kind = GW_EV_TRACK_DONE; e.TrackIndex = r; e.Name = c->rname[r]; e.Width = c->rw[r]; e.Height = c->rh[r]; e.Bandwidth = c->rbw[r]; gw_emit(c->fb, &e); }
            }
            else alldone = 0;
        }
        // Uma task pode reportar falha depois do laco de leitura: propaga o abort para
        // as demais em voo (elas saem cedo) em vez de esperar o encode inteiro.
        if (!aborted && atomic_get_inline(&c->failed)) { aborted = 1; atomic_set_inline(&c->abort, 1); }
        if (alldone) break;
        thread_wait_sleep_for_inline(&c->wait, 50000);   // acordado pelas tasks; teto de 50ms
    }
    return aborted;
}

// Contexto das tasks: pistas, nomes dos arquivos, resolucao em que os quadros sao guardados e
// quantos segmentos ficam em voo.
static void sp_build_ctx(SpCtx* c, const MediaStreamInfo* vin, const MediaProfile* profile, const GwFeedback* fb, int fps_in)
{
    c->owner = codec_use_owner_now();
    c->codec = profile->VideoCodec;
    // Encoder trabalha na taxa de SAIDA (o gate do laco descarta o excedente da entrada).
    c->fps = profile->Fps > 0 ? profile->Fps : fps_in;
    c->seg_ms = profile->SegmentMs > 0 ? profile->SegmentMs : 2000;
    int nrend = profile->RenditionCount > 0 ? profile->RenditionCount : 1; if (nrend > GW_MAXR) nrend = GW_MAXR;
    c->nrend = nrend;
    for (int r = 0; r < nrend; r++)
    {
        if (profile->RenditionCount > 0)
        { c->rw[r] = profile->Renditions[r].Width; c->rh[r] = profile->Renditions[r].Height; c->rbw[r] = profile->Renditions[r].BitrateBps; c->rname[r] = profile->Renditions[r].Name; }
        else
        { c->rw[r] = profile->Width; c->rh[r] = profile->Height; c->rbw[r] = profile->BitrateBps; c->rname[r] = "source"; }
        atomic_initialize_inline(&c->done[r], 0);
    }
    atomic_initialize_inline(&c->abort, 0);
    atomic_initialize_inline(&c->failed, 0);
    thread_wait_prepare_inline(&c->wait);
    c->fb = fb;

    // Os quadros em voo sao guardados na resolucao da MAIOR pista, nao na da fonte (RELEASE.html,
    // item 2.1.3): uma fonte 4K com escada ate 1080p guardava quadros 4K, e so eles passavam de
    // 2,8 GB. A maior pista usa o quadro guardado como esta (a mesma reducao que a task dela
    // fazia); as outras reduzem a partir dele. So quando a maior pista tem a proporcao da fonte:
    // com proporcao diferente a reducao intermediaria distorceria as demais.
    {
        int mw = 0, mh = 0;
        for (int r = 0; r < nrend; r++) { if (c->rw[r] > mw) mw = c->rw[r]; if (c->rh[r] > mh) mh = c->rh[r]; }
        double af = vin->Height > 0 ? (double)vin->Width / vin->Height : 0, ap = mh > 0 ? (double)mw / mh : 0;
        if (af > 0 && ap > 0 && (ap > af ? ap / af : af / ap) < 1.01) { c->sw = mw; c->sh = mh; }
    }

    // Segmentos em voo pelo ORCAMENTO de memoria (RELEASE.html, item 2.2.2). Com a pista de 2160p
    // os quadros guardados voltam a ser 4K (12 MB cada): quatro segmentos de 2 s a 30 qps seriam
    // 3 GB so de quadros. Conta o segmento cheio e o quarto de segmento que o seguinte segura
    // antes do despacho (sp_alvo). Minimo 2: o que enche e o que espera o seguinte.
    {
        int fw = c->sw > 0 ? c->sw : vin->Width, fh = c->sh > 0 ? c->sh : vin->Height;
        double nq = (c->fps > 0 ? c->fps : 30) * c->seg_ms / 1000.0 * 1.25; if (nq > GW_SP_MAXF) nq = GW_SP_MAXF;
        double seg_bytes = (double)fw * fh * 1.5 * nq;
        int k = seg_bytes > 0 ? (int)(GW_SP_BUDGET / seg_bytes) : GW_SP_KBUF;
        c->kbuf = k < 2 ? 2 : (k > GW_SP_KBUF ? GW_SP_KBUF : k);
    }
}

// GW_EV_START e o TRACK_START de cada pista, com o encoder que as tasks vao abrir.
static void sp_announce(const SpCtx* c, GwVideoDec* dec, const GwFeedback* fb)
{
    { GwEvent e; GW_ZERO(&e, sizeof(e)); e.Kind = GW_EV_START; e.Total = c->nrend; gw_emit(fb, &e); }
    for (int r = 0; r < c->nrend; r++)
    {
        // Segment-parallel usa software por decisao (ver sp_task). O degrau reportado e o
        // primeiro de software disponivel para o codec -- o mesmo que as tasks vao abrir.
        char enc_desc[320]; snprintf(enc_desc, sizeof(enc_desc), "unavailable");
        EncBackendInfo bi[8]; int nb = media_encoder_list(c->codec, bi, 8); if (nb > 8) nb = 8;
        for (int k = 0; k < nb; k++)
            if (bi[k].Available && bi[k].Tier != ENC_TIER_HARDWARE)
            { snprintf(enc_desc, sizeof(enc_desc), "%s [%s] %s (segment-parallel)", bi[k].Name, enc_tier_name(bi[k].Tier), bi[k].Detail); break; }
        if (dec) { size_t L = strlen(enc_desc); snprintf(enc_desc + L, sizeof(enc_desc) - L, " | decode: %s", gw_vdec_backend(dec)); }
        GwEvent e; GW_ZERO(&e, sizeof(e)); e.Kind = GW_EV_TRACK_START; e.TrackIndex = r; e.Name = c->rname[r]; e.Width = c->rw[r]; e.Height = c->rh[r]; e.Bandwidth = c->rbw[r];
        e.Message = enc_desc; gw_emit(fb, &e);
    }
}

static int gw_dash_segpar(MediaSource* src, MediaStreamInfo* vin, const MediaProfile* profile,
                          const char* base_dir, const GwFeedback* fb, GwControl* ctl, int vidx,
                          MediaStreamInfo* ain, int aidx, mtime_us all_us)
{
    SpCtx c; GW_ZERO(&c, sizeof(c));
    int sp_fps_in = (int)(vin->Fps + 0.5); if (sp_fps_in <= 0) sp_fps_in = 30;
    sp_build_ctx(&c, vin, profile, fb, sp_fps_in);
    GwFpsGate sp_gate;
    gw_fps_gate_init(&sp_gate, (profile->Fps > 0 && profile->Fps < sp_fps_in) ? profile->Fps : 0, sp_fps_in);

    MediaTrackOut video[GW_MAXR]; GW_ZERO(video, sizeof(video));
    for (int r = 0; r < c.nrend; r++)
    {
        video[r].Type = MSTREAM_VIDEO; video[r].Codec = c.codec; video[r].Name = c.rname[r];
        video[r].Width = c.rw[r]; video[r].Height = c.rh[r]; video[r].Bandwidth = c.rbw[r]; video[r].Fps = c.fps;
    }
    c.output = dash_output_open(base_dir, c.codec, c.fps, c.seg_ms, video, c.nrend);
    if (!c.output || dash_output_failed(c.output))
    {
        gw_error(fb, "gateway: failed to open the DASH output.");
        if (c.output) dash_output_close(c.output, 1, 0);
        return -11;
    }

    GwVideoDec* dec = 0;
    if (!vin->Raw) dec = gw_vdec_open(vin->Codec);   // disponibilidade ja checada em gateway_run

    // Audio: AAC em faixas fMP4 proprias (ver aud_fmp4.h), copiado ou recodificado em ate duas
    // faixas (gw_audio.h). Este caminho ignorava o audio, e o caminho por-frame (para onde ia toda
    // fonte com audio) cortava os chunks fora do manifesto: aqui cada segmento e codificado
    // sozinho, entao tem exatamente seg_ms e as resolucoes ficam alinhadas.
    SpAud sa; sp_aud_open(&sa, ain, profile, &c, fb);
    sp_announce(&c, dec, fb);

    SpLoop* L = (SpLoop*)GW_CALLOC(1, sizeof(SpLoop));   // grande para a pilha (os segmentos e os argumentos)
    if (!L) { gw_error(fb, "gateway: out of memory."); sp_aud_close(&sa); dash_output_close(c.output, 1, 0); if (dec) gw_vdec_close(&dec); return -11; }
    L->c = &c; L->cur_slot = -1; L->next_slot = -1; L->seg_base = MTIME_NONE;
    L->pool = pool_create_relative(xcpu_count());   // ~nsegs*nrend tasks pequenas enchem os cores
    for (int k = 0; k < GW_SP_KBUF; k++) atomic_initialize_inline(&L->segs[k].pending, 0);
    L->min_ms = c.seg_ms / 4; if (L->min_ms > 1000) L->min_ms = 1000; if (L->min_ms < 200) L->min_ms = 200;

    GwPacket pkt; int rr; mtime_us last_prog = MTIME_NONE; int aborted = 0;
    mtime_us last_pts = 0;                                  // ultimo PTS lido (base do drain)
    GwPtsQueue ptsq; ptsq_init(&ptsq, (mtime_us)(1000000 / sp_fps_in));
    while ((rr = src->Read(src, &pkt)) == 1)
    {
        // Cancelamento pedido pela UI, ou falha reportada por alguma task: propaga o
        // abort para as tasks em voo (elas saem sem gravar) e para o laco de leitura.
        if ((ctl && ctl->Stop) || atomic_get_inline(&c.failed))
        { aborted = 1; atomic_set_inline(&c.abort, 1); break; }
        pkt.Pts += all_us; pkt.Dts += all_us;   // GW_CUT_SHOW_ALL: nada fica antes de zero
        if (pkt.Stream != vidx)
        {
            if (sa.ga && pkt.Stream == aidx && pkt.Pts >= 0) gw_audio_write(sa.ga, &pkt, sp_aud_out, &sa);   // < 0: audio do pre-rolo (lista de edicao)
            continue;
        }
        int64_t ms = pkt.Pts / 1000;
        last_pts = pkt.Pts;

        // Progresso AO VIVO durante a decode+dispatch (a fase mais longa: o backpressure a
        // atrela ao ritmo do encode). Sem isso o cliente so recebia progresso no loop final
        // (ultimos KBUF segmentos) -> a UI ficava "congelada" por minutos no DASH/VP9. Global
        // por Pts/duracao (o sse_feedback calcula o %), ~1x por segundo de conteudo.
        if (last_prog == MTIME_NONE || pkt.Pts - last_prog >= 1000000)
        { last_prog = pkt.Pts; GwEvent e; GW_ZERO(&e, sizeof(e)); e.Kind = GW_EV_PROGRESS; e.Pts = pkt.Pts; gw_emit(fb, &e); }

        if (vin->Raw)
        {
            if (!gw_fps_gate_take(&sp_gate, pkt.Pts)) continue;
            int w = vin->Width, h = vin->Height, cw = (w + 1) / 2, ch = (h + 1) / 2;
            uint8_t* Y = pkt.Data; uint8_t* U = Y + (size_t)w * h; uint8_t* V = U + (size_t)cw * ch;
            if (sp_frame(L, Y, w, U, cw, V, cw, w, h, ms) < 0) { aborted = 1; break; }
        }
        else if (dec)
        {
            ptsq_put(&ptsq, pkt.Pts);
            gw_vdec_send(dec, pkt.Data, pkt.Size);
            GwImage im;
            while (gw_vdec_next(dec, &im) == 1)
            {
                mtime_us fp = ptsq_take(&ptsq);   // tempo DESTE quadro (ver GwPtsQueue)
                if (fp < 0) continue;             // pre-rolo de arquivo cortado (lista de edicao): decodifica, nao mostra
                if (!gw_fps_gate_take(&sp_gate, fp)) continue;
                if (sp_frame(L, im.Planes[0], im.Strides[0], im.Planes[1], im.Strides[1], im.Planes[2], im.Strides[2], im.Width, im.Height, fp / 1000) < 0) { aborted = 1; break; }
            }
            if (aborted) break;
        }
    }
    if (rr < 0 && !aborted) { gw_error(fb, "gateway: failed to read the source."); aborted = 1; atomic_set_inline(&c.abort, 1); }

    // DRAIN do decoder. Decoder com reordenacao (o dav1d segura alguns frames na fila
    // interna) so devolve os ultimos quando parar de receber entrada; sem este flush o
    // video saia com os frames finais faltando, silenciosamente.
    if (!aborted && dec)
    {
        gw_vdec_send(dec, 0, 0);
        // Os quadros drenados levam os tempos que ficaram na fila (os dos ultimos pacotes);
        // passando disso, a cadencia da entrada.
        GwImage im;
        while (gw_vdec_next(dec, &im) == 1)
        {
            last_pts = ptsq_take(&ptsq);
            if (last_pts < 0) continue;
            if (!gw_fps_gate_take(&sp_gate, last_pts)) continue;
            if (sp_frame(L, im.Planes[0], im.Strides[0], im.Planes[1], im.Strides[1], im.Planes[2], im.Strides[2], im.Width, im.Height, last_pts / 1000) < 0) { aborted = 1; break; }
        }
    }

    sp_close_rest(L, aborted);
    int demit[GW_MAXR];
    aborted = sp_wait(L, aborted, demit);
    if (L->pool) { pool_wait_idle_relative(L->pool); pool_destroy_relative(L->pool); }
    for (int k = 0; k < GW_SP_KBUF; k++) if (L->segs[k].in_use) sp_seg_free(&L->segs[k]);
    if (dec) gw_vdec_close(&dec);
    int64_t max_ms = L->max_ms;
    int segments = L->seg_no;
    GW_FREE(L);

    // A source with video and no video segment: nothing was decoded (e.g. the decoder module is
    // missing next to the executable). Before, the audio alone was published as a "ready" video.
    if (!aborted && segments == 0)
    {
        atomic_set_inline(&c.failed, 1);
        gw_error(fb, "gateway: no video frame could be decoded from the source (is the decoder module next to the executable?).");
        aborted = 1;
    }

    if (aborted)
    {
        // NAO escreve o manifesto. Um .mpd apontando para segmentos que nao existem
        // faz o player morrer no meio, e a sessao fica "meio pronta" -- exatamente o
        // estado que contaminava a proxima fragmentacao. Falha (de task ou de gravacao) ja
        // foi avisada como erro; so o cancelamento sai como cancelado.
        int has_failed = atomic_get_inline(&c.failed);
        if (!has_failed) gw_cancelled(fb, "preparation interrupted");
        sp_aud_close(&sa);
        dash_output_close(c.output, 1, 0);
        gw_emit_mem(fb);
        return has_failed ? -11 : -10;
    }

    for (int r = 0; r < c.nrend; r++) if (!demit[r]) { GwEvent e; GW_ZERO(&e, sizeof(e)); e.Kind = GW_EV_TRACK_DONE; e.TrackIndex = r; e.Name = c.rname[r]; e.Width = c.rw[r]; e.Height = c.rh[r]; e.Bandwidth = c.rbw[r]; gw_emit(fb, &e); }

    gw_audio_end(sa.ga, sp_aud_out, &sa);   // esvazia os encoders de audio
    int published_ok = dash_output_close(c.output, 0, max_ms + (c.fps > 0 ? 1000 / c.fps : 33)) == 0;
    sp_aud_close(&sa);
    if (!published_ok)
    {
        gw_error(fb, "gateway: failed to write the DASH output; the manifest was not published.");
        gw_emit_mem(fb); return -11;
    }
    { GwEvent e; GW_ZERO(&e, sizeof(e)); e.Kind = GW_EV_DONE; e.Playlist = dash_output_manifest(c.codec); gw_emit(fb, &e); }
    gw_emit_mem(fb);
    return 0;
}

// ============================================================================
//  Caminho por-frame (HLS, MP4, DASH em AV1 ou em VP9 acima de 1080p), em etapas com o estado
//  no GwRun (RELEASE.html, item 2.3.1). Antes era uma funcao de ~440 linhas; o comportamento e o
//  mesmo -- conferido pelo roteiro de rotas, que compara a saida byte a byte.
// ============================================================================

// 0/NONE = "herda da entrada": resolvido uma vez so, em gw_effective_profile (gw_defaults.c).

// BYPASS (remux puro): so quando nada de fato muda -- mesmo codec, mesma resolucao, mesma taxa e
// uma unica pista. Qualquer campo diferente obriga a cadeia decode -> escala/reamostra -> encode.
//
// EXCECAO: arquivo CORTADO sem recodificar (a lista de edicao esconde o comeco). Os quadros
// escondidos nao podem ser descartados numa copia -- os seguintes dependem deles -- e um formato
// de segmentos nao tem como esconde-los: copiado direto, o player mostra o trecho (medido: saida
// 2,2 s mais longa que a origem). O MP4 de arquivo unico continua copiando: ali o sink grava a
// propria lista de edicao. Nos segmentos ha tres saidas (GwCutMode):
//   recodifica tudo            -- comeca no quadro exato, em qualquer player
//   so o primeiro grupo        -- idem, e o resto do video sai intacto (so H.264)
//   copia tudo                 -- o manifesto manda comecar depois do trecho
// Sem encoder para o codec so sobra a copia.
static void gw_decide_copy(GwRun* g)
{
    const MediaProfile* profile = g->prof; const MediaStreamInfo* vin = g->vin;
    g->v_passthrough = (!vin->Raw
                      && vin->Codec == profile->VideoCodec
                      && profile->RenditionCount <= 1
                      && profile->Width  == vin->Width
                      && profile->Height == vin->Height
                      && (profile->Fps <= 0 || profile->Fps == g->fps_in));
    if (g->v_passthrough && vin->PrerollUs > 0 && profile->Container != CONT_MP4_FILE)
    {
        GwCutMode mode = profile->CutFileMode;
        int enc_ok = media_codec_available(profile->VideoCodec);
        if (mode == GW_CUT_SMART && !(enc_ok && (profile->VideoCodec == MEDIA_CODEC_H264 || profile->VideoCodec == MEDIA_CODEC_H265))) mode = GW_CUT_RECODE;
        if (mode == GW_CUT_RECODE && !enc_ok) mode = GW_CUT_COPY;
        if      (mode == GW_CUT_RECODE) { g->v_passthrough = 0; g->recode_preroll = 1; }
        else if (mode == GW_CUT_SMART)  { g->v_passthrough = 0; g->hib = 1; }
        else                            g->copy_cut = 1;
    }
    g->out_vcodec = g->v_passthrough ? vin->Codec : profile->VideoCodec;

    // COPIA de arquivo cortado: o trecho escondido fica nos segmentos, comprimido a 2 ms por
    // quadro (menos que isso e dois quadros caem no mesmo milissegundo da escala do segmento).
    // Sem a contagem de quadros nao da para comprimir: o trecho fica com a duracao real.
    g->comp_us = g->copy_cut ? (vin->PrerollFrames > 0 ? (mtime_us)vin->PrerollFrames * 2000 : vin->PrerollUs) : 0;
    if (g->comp_us > vin->PrerollUs) g->comp_us = vin->PrerollUs;

    int nrend = profile->RenditionCount > 0 ? profile->RenditionCount : 1;
    if (nrend > GW_MAXR) nrend = GW_MAXR;
    g->nrend = g->v_passthrough ? 1 : nrend;
    for (int r = 0; r < g->nrend; r++)
    {
        if (profile->RenditionCount > 0 && !g->v_passthrough)
        { g->rw[r] = profile->Renditions[r].Width; g->rh[r] = profile->Renditions[r].Height; g->rbw[r] = profile->Renditions[r].BitrateBps; g->rname[r] = profile->Renditions[r].Name; }
        else
        { g->rw[r] = profile->Width; g->rh[r] = profile->Height; g->rbw[r] = profile->BitrateBps; g->rname[r] = "source"; }
    }
}

// Threads de codec por pista, PELO TRABALHO de cada uma (RELEASE.html, item 2.2.4). Aqui todas as
// pistas codificam o mesmo quadro ao mesmo tempo, e o quadro so termina quando a mais lenta
// termina: a que tem mais pixels por thread. Cada pista comeca com 1 thread, e as que sobram do
// orcamento vao, uma a uma, para a pista com mais pixels por thread, ate o limite do codec
// naquela resolucao (VP9: colunas de tile; H.264: slices). Orcamento: nucleos logicos.
// Antes o orcamento era o de nucleos fisicos (8 aqui), cortado sempre da MAIOR pista: com 8
// pistas, todas ficavam com 1 thread -- inclusive a de 2160p, que tem 32 vezes os pixels da de
// 144p (medido: DASH VP9 de 4K em 107 s com 2,6 nucleos ocupados de 16).
static void gw_threads_per_track(const GwRun* g, int* th)
{
    for (int r = 0; r < GW_MAXR; r++) th[r] = 1;
    if (!g->pool) return;
    int budget = xcpu_count(); if (budget < 2) budget = 2;
    // AV1 (SVT-AV1): cada thread a mais numa instancia custa memoria (buffers por thread), e o
    // ganho de tempo acaba antes da memoria (RELEASE.html, item 2.2.5). Medido na escada de 6
    // pistas de uma fonte 1080p de 10 s: orcamento 16 -> 22,7 s e 2,9 GB de pico; 10 -> 23,7 s e
    // 1,9 GB; 8 -> 34,2 s e 1,5 GB. Fica 1 thread por pista e mais 4 para dividir.
    if (g->out_vcodec == MEDIA_CODEC_AV1 && budget > g->nrend + 4) budget = g->nrend + 4;
    int lim[GW_MAXR], surplus = budget - g->nrend;
    for (int r = 0; r < g->nrend; r++) lim[r] = codec_thread_limit(g->out_vcodec, g->rw[r], g->rh[r], budget);
    while (surplus > 0)
    {
        int mx = -1; double load_value = 0;
        for (int r = 0; r < g->nrend; r++)
            if (th[r] < lim[r]) { double c = (double)g->rw[r] * g->rh[r] / th[r]; if (c > load_value) { load_value = c; mx = r; } }
        if (mx < 0) break;   // todas no limite do codec
        th[mx]++; surplus--;
    }
}

// Decoder, pool e um encoder por pista. 0 = ok; senao o codigo de saida do gateway_run (o erro
// ja saiu, e o que foi aberto aqui fica para gw_close_run).
static int gw_open_codecs(GwRun* g)
{
    const MediaProfile* profile = g->prof;
    if (!g->v_passthrough && !g->vin->Raw)
    {
        g->dec = gw_vdec_open(g->vin->Codec);
        // Sem decoder o laco de leitura ficaria descartando todo pacote de video em
        // silencio e a saida sairia vazia, sem erro nenhum. Melhor falhar aqui.
        if (!g->dec) { gw_no_codec(g->fb, g->vin->Codec, "gateway: no decoder for the input codec"); return -1; }
    }

    // Reamostragem de taxa: so age quando a saida pede MENOS que a entrada. Ligada aqui,
    // antes do encode, para nao gastar escala/encode em frame que sera descartado.
    gw_fps_gate_init(&g->fps_gate, (profile->Fps > 0 && profile->Fps < g->fps_in) ? profile->Fps : 0, g->fps_in);

    // Pool p/ paralelizar as renditions (1 task = 1 rendition por frame). Workers = nrend.
    // Se nrend<=1 ou a criacao falhar, cai no serial.
    for (int r = 0; r < g->nrend; r++) { g->tctx[r].g = g; g->tctx[r].r = r; }
    g->pool = (!g->v_passthrough && g->nrend > 1) ? pool_create_relative(g->nrend) : 0;

    int th[GW_MAXR]; gw_threads_per_track(g, th);
    if (g->v_passthrough) return 0;
    // GOP que divide o segmento (pendencia 3.4, 16/11): cada codec tinha o seu padrao (2 s), e um alvo
    // que nao fosse multiplo dele saia com outra duracao. O GOP e o maior pedaco de ate 2 s em que o
    // segmento se divide inteiro: 2 s e 4 s -> 2 s; 5 s -> 1,667 s; 3 s -> 1,5 s.
    double fps_enc = profile->Fps > 0 ? profile->Fps : g->fps_in;
    int seg = g->seg_ms > 0 ? g->seg_ms : 2000, n_gops = (seg + 1999) / 2000;
    int gop = fps_enc > 0 ? (int)(fps_enc * seg / 1000.0 / n_gops + 0.5) : 0;
    for (int r = 0; r < g->nrend; r++)
    {
        MediaEncoderParams ep; GW_ZERO(&ep, sizeof(ep));
        // Fps do ENCODER e o de saida (o gate ja descartou o excedente): com o da
        // entrada, o codec calcularia GOP e rate control para uma taxa que nao existe.
        ep.Codec = g->out_vcodec; ep.Width = g->rw[r]; ep.Height = g->rh[r];
        ep.Fps = profile->Fps > 0 ? profile->Fps : g->fps_in;
        ep.BitrateBps = g->rbw[r]; ep.SpeedPreset = 8; ep.GopFrames = gop;
        ep.Threads = g->pool ? th[r] : 0;   // com pool: threads por rendition; sem pool: default do codec
        g->venc[r] = media_encoder_open(&ep);
    }
    // Pista sem encoder (nenhum degrau, nem o de software, aceita este codec nesta resolucao): o
    // preparo falha inteiro, antes de gravar qualquer coisa. Antes avisava e seguia, e o
    // manifesto listava a pista com a playlist vazia -- o player que a escolhesse parava
    // (RELEASE.html, item 2.1.5).
    for (int r = 0; r < g->nrend; r++)
        if (!g->venc[r])
        {
            char m[240];
            snprintf(m, sizeof(m), "gateway: no %s encoder accepts track %s (%dx%d); nothing was generated",
                     media_codec_name(g->out_vcodec), g->rname[r] ? g->rname[r] : "?", g->rw[r], g->rh[r]);
            gw_no_codec(g->fb, g->out_vcodec, m);
            return -12;
        }
    return 0;
}

// Audio (ate duas faixas AAC, gw_audio.h), as pistas do sink e o Start dele.
static void gw_open_output(GwRun* g)
{
    const MediaProfile* profile = g->prof; const MediaStreamInfo* vin = g->vin; const MediaStreamInfo* ain = g->ain;
    MediaSink* sink = g->sink;
    // Audio: AAC, em ate duas faixas (gw_audio.h). DASH-WebM tambem: o sink grava o AAC numa faixa
    // fMP4 separada. O ao vivo nao pede audio (AudioCodec NONE) e continua sem.
    int dash_webm = (profile->Container == CONT_DASH_WEBM);
    if (ain && !ain->Raw && (ain->Codec == MEDIA_CODEC_AAC || ain->Codec == MEDIA_CODEC_OPUS) &&   // Opus: vira AAC (pendencia 3.3)
        (profile->AudioCodec == MEDIA_CODEC_AAC || dash_webm))
    {
        int sides[GW_MAXR];
        for (int r = 0; r < g->nrend; r++) sides[r] = g->rw[r] < g->rh[r] ? g->rw[r] : g->rh[r];
        // a copia sem recodificar (bypass) e a de arquivo unico seguem com o AAC da fonte numa faixa
        MediaProfile pa = *profile; if (g->v_passthrough || profile->Container == CONT_MP4_FILE) pa.AudioMainBps = 0;
        g->ga = gw_audio_open(ain, &pa, sides, g->nrend, g->fb);
    }

    MediaTrackOut tr[GW_MAXR + GW_AUDIO_MAX_RENDITIONS]; int tn = 0;
    for (int r = 0; r < g->nrend; r++)
    { MediaTrackOut* t = &tr[tn++]; GW_ZERO(t, sizeof(*t)); t->Type = MSTREAM_VIDEO; t->Codec = g->out_vcodec; t->Width = g->rw[r]; t->Height = g->rh[r]; t->Fps = vin->Fps; t->Bandwidth = g->rbw[r]; t->Name = g->rname[r];
      if (g->copy_cut) t->StartUs = g->comp_us;      // o manifesto manda comecar depois do trecho escondido
      t->InBandParams = g->hib ? 1 : 0; t->AudioTrack = gw_audio_of_track(g->ga, r); }
    int atrack = -1;   // pista do sink da primeira faixa de audio; as outras vem em seguida
    for (int i = 0; i < gw_audio_renditions(g->ga); i++)
    {
        const GwAudioRendition* fa = gw_audio_rendition(g->ga, i);
        MediaTrackOut* t = &tr[tn]; GW_ZERO(t, sizeof(*t)); t->Type = MSTREAM_AUDIO; t->Codec = MEDIA_CODEC_AAC;
        t->SampleRate = fa->SampleRate; t->Channels = fa->Channels; t->Extra = fa->Asc; t->ExtraLen = fa->AscLen;
        t->Name = fa->Name; t->Bandwidth = fa->Bps;
        if (atrack < 0) atrack = tn;
        tn++;
    }
    g->as.sink = sink; g->as.is_first = atrack;
    // O sink que recusa as pistas (nenhuma de video, ou nao conseguiu criar playlist/init) nao
    // recebe nada: o laco de leitura para no primeiro pacote e o preparo termina em erro. Antes o
    // retorno era ignorado e o preparo rodava ate o fim para nada.
    if (sink->Start(sink, tr, tn) != 0 && !sink->Failed)
    { gw_error(g->fb, "gateway: the output could not be prepared (the output format rejected the tracks)."); sink->Failed = 1; }
}

// GW_EV_START e o TRACK_START de cada pista, com quem atendeu.
static void gw_announce(const GwRun* g)
{
    const MediaStreamInfo* vin = g->vin;
    { GwEvent e; GW_ZERO(&e, sizeof(e)); e.Kind = GW_EV_START; e.Total = g->nrend; gw_emit(g->fb, &e); }
    for (int r = 0; r < g->nrend; r++)
    {
        // Qual degrau atendeu esta rendition: e o que a UI mostra para dizer se a GPU foi
        // usada -- e, se nao foi, o que entrou no lugar. No bypass nao ha encoder nenhum.
        char enc_desc[320];
        MediaEncoder* ve = g->venc[r];
        if (g->v_passthrough) snprintf(enc_desc, sizeof(enc_desc), "bypass (no reencode)");
        else if (ve)          snprintf(enc_desc, sizeof(enc_desc), "%s [%s] %s", ve->Backend ? ve->Backend : "?", enc_tier_name((EncTier)ve->Tier), ve->BackendDetail);
        else                  snprintf(enc_desc, sizeof(enc_desc), "unavailable");
        if (g->dec) { size_t L = strlen(enc_desc); snprintf(enc_desc + L, sizeof(enc_desc) - L, " | decode: %s", gw_vdec_backend(g->dec)); }
        if (g->recode_preroll)   // quem pediu a mesma resolucao esperava copia: dizer por que recodificou
        { size_t L = strlen(enc_desc); snprintf(enc_desc + L, sizeof(enc_desc) - L, " | reencoded: the source hides %.3f s at the start (cut file)", (double)vin->PrerollUs / 1000000.0); }
        if (g->hib)
        { size_t L = strlen(enc_desc); snprintf(enc_desc + L, sizeof(enc_desc) - L, " | only the first group of frames is reencoded (the source hides %.3f s at the start); the rest is copied", (double)vin->PrerollUs / 1000000.0); }
        if (g->all_us > 0)
        { size_t L = strlen(enc_desc); snprintf(enc_desc + L, sizeof(enc_desc) - L, " | file cut ignored: the whole timeline, with %.3f s more at the start", (double)g->all_us / 1000000.0); }
        if (g->copy_cut)
        { size_t L = strlen(enc_desc); snprintf(enc_desc + L, sizeof(enc_desc) - L, " | cut file: the hidden part (%.3f s) stays in the segments, compressed into %.3f s, and the manifest starts after it", (double)vin->PrerollUs / 1000000.0, (double)g->comp_us / 1000000.0); }
        GwEvent e; GW_ZERO(&e, sizeof(e)); e.Kind = GW_EV_TRACK_START; e.TrackIndex = r; e.Name = g->rname[r]; e.Width = g->rw[r]; e.Height = g->rh[r]; e.Bandwidth = g->rbw[r];
        e.Message = enc_desc; gw_emit(g->fb, &e);
    }
}

// Tempo de um pacote da copia de arquivo cortado: o que a origem esconde (antes de zero) cabe em
// comp_us; o resto vem logo depois, na cadencia original.
static mtime_us gw_comp(const GwRun* g, mtime_us t)
{ return t < 0 ? g->comp_us + (mtime_us)((double)t * (double)g->comp_us / (double)g->vin->PrerollUs) : t + g->comp_us; }

// SO O PRIMEIRO GRUPO (hib): o grupo que tem o trecho escondido passa por decoder e encoder, como
// na recodificacao. No primeiro quadro-chave APRESENTADO depois de zero o grupo acabou (quadro-
// chave IDR fecha o grupo: nada depois dele depende do que veio antes): esvazia decoder e encoder
// e, dali em diante, copia.
static void gw_first_gop(GwRun* g, const GwPacket* pkt)
{
    const MediaStreamInfo* vin = g->vin;
    if (!g->ps_ok)   // parametros da ORIGEM primeiro: e com eles que o sink monta o init
    {
        int n = gw_param_sets(pkt->Data, pkt->Size, g->ps_orig, (int)sizeof(g->ps_orig), vin->Codec == MEDIA_CODEC_H265);
        if (n > 0) { GwPacket cfg; GW_ZERO(&cfg, sizeof(cfg)); cfg.Stream = 0; cfg.Data = g->ps_orig; cfg.Size = n; g->sink->Write(g->sink, 0, &cfg); }
        g->ps_ok = 1;
    }
    if (!(pkt->KeyFrame && pkt->Pts > 0 && gw_is_closed_gop(pkt->Data, pkt->Size, vin->Codec == MEDIA_CODEC_H265))) return;
    GwImage im, last_image; int has_last = 0;
    gw_vdec_send(g->dec, 0, 0);
    while (gw_vdec_next(g->dec, &im) == 1)
    {
        mtime_us fp = ptsq_take(&g->ptsq);
        last_image = im; has_last = 1;
        if (fp >= 0) encode_frame(g, im.Planes[0], im.Strides[0], im.Planes[1], im.Strides[1], im.Planes[2], im.Strides[2], im.Width, im.Height, fp);
    }
    // Decoder que devolveu MENOS quadros do que recebeu: sobram tempos na fila. O libde265 faz
    // isso com quadros B -- nao devolve o ultimo quadro apresentado do grupo (medido: 602 pacotes,
    // 593 quadros, um a menos por grupo). Sem preencher, a emenda ficava com um quadro faltando;
    // repete-se o ultimo decodificado em cada tempo que sobrou, e a linha do tempo fica inteira.
    while (has_last && g->ptsq.n > 0)
    {
        mtime_us fp = ptsq_take(&g->ptsq);
        if (fp >= 0 && fp < pkt->Pts) encode_frame(g, last_image.Planes[0], last_image.Strides[0], last_image.Planes[1], last_image.Strides[1], last_image.Planes[2], last_image.Strides[2], last_image.Width, last_image.Height, fp);
    }
    gw_finish_frame(g);   // o ultimo quadro recodificado sai antes de esvaziar o encoder
    if (g->venc[0]) { MediaPacket p; g->venc[0]->SendFrame(g->venc[0], 0); while (g->venc[0]->ReceivePacket(g->venc[0], &p) == 1) emit_vpkt(g, 0, &p); }
    g->hib = 2;
    // a copia traz quadros B: a decodificacao anda ate este quadro-chave ser decodificado no
    // instante em que e apresentado (ver o bypass, em gw_packet)
    g->shift_d = pkt->Pts > pkt->Dts ? pkt->Pts - pkt->Dts : 0;
}

// Um pacote de video: copia, quadro cru ou decode -> encode.
static void gw_video_packet(GwRun* g, GwPacket* pkt)
{
    const MediaStreamInfo* vin = g->vin; MediaSink* sink = g->sink;
    g->last_vpts = pkt->Pts;
    if (g->v_passthrough || g->hib == 2)
    {
        if (pkt->KeyFrame)
        {
            if (g->seg_start == MTIME_NONE) g->seg_start = pkt->Pts;
            else if (pkt->Pts - g->seg_start >= (mtime_us)g->seg_ms * 750) { sink->Cut(sink, pkt->Pts); g->seg_start = pkt->Pts; }   // 25% de tolerancia (ver emit_vpkt)
        }
        sink->Write(sink, 0, pkt);
    }
    else if (vin->Raw)
    {
        if (gw_fps_gate_take(&g->fps_gate, pkt->Pts))
        {
            int w = vin->Width, h = vin->Height, cw = (w + 1) / 2, ch = (h + 1) / 2;
            uint8_t* Y = pkt->Data; uint8_t* U = Y + (size_t)w * h; uint8_t* V = U + (size_t)cw * ch;
            encode_frame(g, Y, w, U, cw, V, cw, w, h, pkt->Pts);
        }
    }
    else if (g->dec)
    {
        double a0 = g->profiling ? gw_now_s() : 0, q0 = g->p_frame + g->p_emit + g->p_copy;
        ptsq_put(&g->ptsq, pkt->Pts);
        gw_vdec_send(g->dec, pkt->Data, pkt->Size);
        GwImage im;
        while (gw_vdec_next(g->dec, &im) == 1)
        {
            mtime_us fp = ptsq_take(&g->ptsq);   // tempo DESTE quadro (ver GwPtsQueue)
            if (fp < 0) continue;                // pre-rolo de arquivo cortado: decodifica, nao mostra
            if (!gw_fps_gate_take(&g->fps_gate, fp)) continue;
            encode_frame(g, im.Planes[0], im.Strides[0], im.Planes[1], im.Strides[1], im.Planes[2], im.Strides[2], im.Width, im.Height, fp);
        }
        if (g->profiling) g->p_dec += (gw_now_s() - a0) - ((g->p_frame + g->p_emit + g->p_copy) - q0);   // o decode, sem o passo das pistas
    }
    if (g->last_prog == MTIME_NONE || pkt->Pts - g->last_prog >= 1000000)
    { g->last_prog = pkt->Pts; GwEvent e; GW_ZERO(&e, sizeof(e)); e.Kind = GW_EV_PROGRESS; e.Pts = pkt->Pts; gw_emit(g->fb, &e); }
}

// Um pacote da fonte, de qualquer faixa: os acertos de tempo da copia e o encaminhamento.
static void gw_packet(GwRun* g, GwPacket* pkt)
{
    int bypass_seg = (g->v_passthrough && g->prof->Container != CONT_MP4_FILE);
    pkt->Pts += g->all_us; pkt->Dts += g->all_us;   // GW_CUT_SHOW_ALL: nada fica antes de zero
    // BYPASS: os pacotes vao como estao, com os DOIS tempos (decodificacao e apresentacao).
    // O video pode chegar com tempo negativo: o primeiro dts de um arquivo com quadros B
    // (um quadro antes de zero) e o pre-rolo de um arquivo cortado (lista de edicao), que
    // sem recodificar nao da para descartar -- os quadros seguintes dependem dele.
    //  - MP4 de arquivo unico: o sink grava a propria lista de edicao; nada muda aqui.
    //  - segmentos (HLS), arquivo comum com quadros B: so a DECODIFICACAO anda para a frente
    //    ate o primeiro dts cair em zero (o tempo-base do segmento nao aceita negativo). A
    //    apresentacao fica onde esta -- o sink grava o deslocamento de composicao COM SINAL
    //    (trun versao 1) -- e o video comeca em zero, junto do audio. Antes a linha do tempo
    //    inteira andava um quadro e a saida comecava 41,7 ms depois do zero.
    //  - segmentos, arquivo cortado em modo de copia (GW_CUT_COPY): os quadros escondidos
    //    ficam, comprimidos no tempo (gw_comp); o audio desse trecho sai fora e o restante
    //    anda junto com o video.
    // desl_p anda a apresentacao (video e audio), desl_d anda so a decodificacao do video.
    if (bypass_seg && g->copy_cut)
    {
        if (pkt->Stream == g->vidx) { pkt->Pts = gw_comp(g, pkt->Pts); pkt->Dts = gw_comp(g, pkt->Dts); }
        else if (pkt->Pts >= 0)     { pkt->Pts += g->comp_us; pkt->Dts += g->comp_us; }   // audio antes de zero segue negativo e e descartado
    }
    if (bypass_seg)
    {
        if (!g->shift_ok && pkt->Stream == g->vidx)
        { g->shift_ok = 1; if (pkt->Dts + g->shift_p < 0) g->shift_d = -(pkt->Dts + g->shift_p); }
        pkt->Pts += g->shift_p; pkt->Dts += g->shift_p;
        if (pkt->Stream == g->vidx) pkt->Dts += g->shift_d;
    }
    if (g->hib == 1 && pkt->Stream == g->vidx) gw_first_gop(g, pkt);
    if (g->hib == 2 && pkt->Stream == g->vidx) pkt->Dts += g->shift_d;
    if (pkt->Stream == g->vidx) gw_video_packet(g, pkt);
    else if (g->aidx >= 0 && pkt->Stream == g->aidx && g->as.is_first >= 0)
    {
        // audio anterior a zero (pre-rolo de arquivo cortado, ou o quadro de preparacao do
        // AAC que a lista de edicao esconde): fora. So o MP4 unico copiado o leva, porque
        // ali o sink o esconde com a lista de edicao.
        if (pkt->Pts < 0 && !(g->v_passthrough && g->prof->Container == CONT_MP4_FILE)) return;
        gw_audio_write(g->ga, pkt, gw_audio_no_sink, &g->as);
    }
}

// Fim da fonte: esvazia decoder, pistas, encoders e audio, nesta ordem, e avisa o fim das pistas.
static void gw_drain(GwRun* g, int aborted)
{
    // DRAIN do decoder antes de drenar os encoders -- ver a nota no caminho segment-parallel.
    if (!aborted && g->dec && g->hib != 2)   // hib == 2: decoder e encoder ja foram esvaziados na troca
    {
        gw_vdec_send(g->dec, 0, 0);
        GwImage im;
        while (gw_vdec_next(g->dec, &im) == 1)   // tempos que ficaram na fila (ver nota no segpar)
        {
            g->last_vpts = ptsq_take(&g->ptsq);
            if (g->last_vpts >= 0 && gw_fps_gate_take(&g->fps_gate, g->last_vpts))
                encode_frame(g, im.Planes[0], im.Strides[0], im.Planes[1], im.Strides[1], im.Planes[2], im.Strides[2], im.Width, im.Height, g->last_vpts);
        }
    }

    // O quadro que ainda esta nas pistas termina antes de tudo (tambem no cancelamento: as
    // tarefas usam os encoders, que sao fechados depois).
    gw_finish_frame(g);

    // Drenar os encoders so faz sentido se a saida vai ser publicada. Num cancelamento,
    // drenar so gastaria tempo escrevendo amostras num arquivo que sera descartado.
    if (!aborted && !g->v_passthrough && g->hib != 2)
        for (int r = 0; r < g->nrend; r++)
            if (g->venc[r]) { g->venc[r]->SendFrame(g->venc[r], 0); MediaPacket p; while (g->venc[r]->ReceivePacket(g->venc[r], &p) == 1) emit_vpkt(g, r, &p); }

    if (!aborted) gw_audio_end(g->ga, gw_audio_no_sink, &g->as);   // esvazia os encoders de audio

    if (!aborted)
        for (int r = 0; r < g->nrend; r++)
        { GwEvent e; GW_ZERO(&e, sizeof(e)); e.Kind = GW_EV_TRACK_DONE; e.TrackIndex = r; e.Name = g->rname[r]; e.Width = g->rw[r]; e.Height = g->rh[r]; e.Bandwidth = g->rbw[r]; gw_emit(g->fb, &e); }
}

static void gw_print_profile(const GwRun* g, double total)
{
    fprintf(stderr, "GW_PROFILE total %.2f s | decode %.2f | frame copy %.2f | waiting for tracks %.2f | writing %.2f | other (reading, audio) %.2f\n",
            total, g->p_dec, g->p_copy, g->p_frame, g->p_emit, total - g->p_dec - g->p_copy - g->p_frame - g->p_emit);
    for (int r = 0; r < g->nrend; r++)
        fprintf(stderr, "GW_PROFILE   %-8s %4dx%-4d scaling %.2f s, encode %.2f s (%s)\n", g->rname[r] ? g->rname[r] : "?", g->rw[r], g->rh[r],
                g->p_esc[r], g->p_enc[r], g->venc[r] && g->venc[r]->Backend ? g->venc[r]->Backend : "-");
}

// Fecha o sink (publica, se nada falhou) e libera tudo. Devolve o codigo do gateway_run.
static int gw_close_run(GwRun* g, int aborted)
{
    int write_failed = g->sink->Failed;
    g->sink->Aborted = aborted;   // aborta a publicacao, mas o Close ainda libera tudo
    if (g->sink->Close(g->sink) != 0) write_failed = 1;   // manifesto/patch + GW_EV_DONE + GW_EV_MEM (se nao abortado nem falhou)

    if (g->pool) pool_destroy_relative(g->pool);   // aguarda idle + junta os workers
    if (g->dec) gw_vdec_close(&g->dec);
    gw_audio_close(g->ga);
    for (int r = 0; r < g->nrend; r++) { if (g->venc[r]) g->venc[r]->Close(g->venc[r]); GW_FREE(g->ry[r]); GW_FREE(g->ru[r]); GW_FREE(g->rv[r]); }
    GW_FREE(g->fpts);
    GW_FREE(g->inb_buf);
    GW_FREE(g->qbuf);
    if (aborted && !write_failed) gw_cancelled(g->fb, "preparation interrupted");   // falha de gravacao ja saiu como erro
    gw_emit_mem(g->fb);     // amostra final (deve voltar ao baseline) p/ deteccao de vazamento
    return write_failed ? -11 : (aborted ? -10 : 0);
}

int gateway_run(MediaSource* src, const MediaProfile* profile, const char* base_dir, const GwFeedback* fb, GwControl* ctl)
{
    if (!src || !profile) return -1;

    MediaStreamInfo st[4]; int nst = 0; src->Info(src, st, 4, &nst);
    int vidx = -1, aidx = -1;
    for (int i = 0; i < nst; i++) { if (st[i].Type == MSTREAM_VIDEO && vidx < 0) vidx = i; else if (st[i].Type == MSTREAM_AUDIO && aidx < 0) aidx = i; }
    if (vidx < 0) { gw_error(fb, "gateway: no video stream."); return -2; }
    MediaStreamInfo* vin = &st[vidx]; MediaStreamInfo* ain = aidx >= 0 ? &st[aidx] : 0;

    // GW_CUT_SHOW_ALL: o corte do arquivo e ignorado. Todo pacote anda o tanto que a origem
    // escondia (tudo_us) logo que e lido; dali em diante o arquivo e tratado como um que nao
    // esconde nada -- por isso o pre-rolo da entrada e zerado aqui, uma vez, e nenhum caminho
    // abaixo precisa saber deste modo.
    mtime_us all_us = 0;
    if (profile->CutFileMode == GW_CUT_SHOW_ALL && vin->PrerollUs > 0)
    { all_us = vin->PrerollUs; vin->PrerollUs = 0; vin->PrerollFrames = 0; }

    MediaProfile eff; gw_effective_profile(profile, vin, &eff);
    profile = &eff;

    // Um so ponto de validacao do decode de entrada, ANTES de abrir sink/pool/arquivos:
    // os dois caminhos abaixo (segpar e por-frame) precisam do mesmo decoder, e falhar
    // no meio do setup deixaria diretorio criado e wait preparado para tras.
    if (!vin->Raw && !gw_vdec_available(vin->Codec))
    { gw_no_codec(fb, vin->Codec, "gateway: no decoder for the input codec"); return -4; }

    // DASH-WebM (VP9), com ou sem audio: caminho SEGMENT-PARALLEL (tasks rendition x segmento
    // no pool). O audio vai numa faixa fMP4 separada. HLS, MP4 e AV1: caminho por-frame abaixo.
    //
    // EXCECAO, AV1: o segment-parallel abre UM encoder por (segmento x rendition), e cada
    // instancia do SVT-AV1 e' um pipeline inteiro -- dezenas de threads e centenas de MB.
    // Medido na escada de 6 renditions: 300 threads, 3,6 GB de RAM e 13x de oversubscription
    // de CPU. O libvpx (VP9) aguenta esse padrao porque a instancia dele e' barata; o SVT
    // nao. Para AV1 vale o caminho por-frame: UM encoder por rendition, vivo do inicio ao
    // fim, com memoria e threads limitadas.
    //
    // EXCECAO, VP9 com pista ACIMA de 1080p (fonte 4K, RELEASE.html item 2.2.2): por-frame tambem.
    // O segment-parallel guarda ao menos dois segmentos de quadros na resolucao da maior pista;
    // com a escada ate 2160p o pico passou de 2,8 GB (medido: 2.870 MB, fonte 4K de 20,5 s, 8
    // pistas), e cresce com a taxa de quadros (a 60 qps, o dobro em quadros). Por-frame: 1.518 MB,
    // sem depender da taxa; custou 17% de tempo (105 s contra 90 s).
    if (profile->Container == CONT_DASH_WEBM && profile->VideoCodec != MEDIA_CODEC_AV1 && gw_largest_track_px(profile) <= GW_SP_MAX_PX)
        return gw_dash_segpar(src, vin, profile, base_dir, fb, ctl, vidx, ain, aidx, all_us);   // decode-once: sem re-decode 6x

    MediaSink* sink = media_sink_open(profile, base_dir, fb);
    if (!sink) return -3;   // a fabrica/sink ja emitiu o erro

    GwRun* g = (GwRun*)GW_CALLOC(1, sizeof(GwRun));
    if (!g) { gw_error(fb, "gateway: out of memory."); sink->Aborted = 1; sink->Close(sink); return -1; }
    g->sink = sink; g->prof = profile; g->fb = fb; g->seg_start = MTIME_NONE;
    g->vin = vin; g->ain = ain; g->vidx = vidx; g->aidx = aidx; g->all_us = all_us;
    g->fps_in = (int)(vin->Fps + 0.5);
    g->last_prog = MTIME_NONE;
    { const char* pf = getenv("GW_PROFILE"); g->profiling = pf && *pf && *pf != '0'; }
    g->seg_ms = profile->SegmentMs > 0 ? profile->SegmentMs : 2000;

    gw_decide_copy(g);
    int rc = gw_open_codecs(g);
    if (rc != 0)
    {
        for (int k = 0; k < g->nrend; k++) if (g->venc[k]) g->venc[k]->Close(g->venc[k]);
        if (g->pool) pool_destroy_relative(g->pool);
        if (g->dec) gw_vdec_close(&g->dec);
        sink->Aborted = 1; sink->Close(sink);
        GW_FREE(g);
        return rc;
    }
    gw_open_output(g);
    gw_announce(g);

    GwPacket pkt; int rr; int aborted = 0;
    double p_start = g->profiling ? gw_now_s() : 0;   // perfil: o laco inteiro (o resto e leitura e audio)
    ptsq_init(&g->ptsq, (mtime_us)(g->fps_in > 0 ? 1000000 / g->fps_in : 33333));
    g->inband = g->hib ? 1 : 0;
    while ((rr = src->Read(src, &pkt)) == 1)
    {
        if (ctl && ctl->Stop) { aborted = 1; break; }
        if (sink->Failed) { aborted = 1; break; }   // gravacao falhou (o sink ja avisou): ler o resto so gastaria tempo
        gw_packet(g, &pkt);
    }
    if (rr < 0 && !aborted) { gw_error(fb, "gateway: failed to read the source."); aborted = 1; }

    gw_drain(g, aborted);
    if (g->profiling) gw_print_profile(g, gw_now_s() - p_start);
    rc = gw_close_run(g, aborted);
    GW_FREE(g);
    return rc;
}
