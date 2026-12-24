//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Implementacao de frag_live (ver frag_live.h). Veio do live_controller.c do servidor de teste,
//  onde estava misturado com as rotas HTTP; o comportamento e o mesmo, com a tabela de
//  transmissoes no FragContext e a abertura da fonte trocavel para teste.

#include "frag_live.h"
#include "frag_context_internal.h"
#include "sync_gateway.h"
#include "live_store.h"
#include "media_codec.h"
#include "memory_pool.h"
#include "gw_base.h"           // GW_CALLOC/GW_FREE
#include <stdio.h>
#include <string.h>

typedef struct
{
    int          used;
    char         id[FRAG_ID_MAX];
    FragContext* ctx;
    LiveStore*   store;
    GwControl    ctl;
    Thread*      thread;
    volatile int running;
    FragLiveWork work;                    // SAIDA em branco na sessao: a da camera
    char         encoder[256];
    char         error[256];
    char         notice[256];
}
LiveSlot;

struct FragLiveSet { LiveSlot s[FRAG_LIVE_MAX]; };

static FragLiveSource g_test_source;
static void*         g_test_source_user;

void frag_live_set_test_source(FragLiveSource fn, void* user) { g_test_source = fn; g_test_source_user = user; }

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

// Formato CRU da camera (a UI grava o pixfmt quando o modo nao e comprimido).
static GwPixFmt pixfmt_of(const char* s)
{
    if (!s || !*s) return GW_PIX_NONE;
    if (equal_no_case(s, "nv12"))  return GW_PIX_NV12;
    if (equal_no_case(s, "i420") || equal_no_case(s, "yv12")) return GW_PIX_I420;
    if (equal_no_case(s, "yuyv") || equal_no_case(s, "yuy2")) return GW_PIX_YUYV;
    if (equal_no_case(s, "rgb24")) return GW_PIX_RGB24;
    return GW_PIX_NONE;
}

static MediaCodec codec_of(const char* s)
{
    if (!s || !*s) return MEDIA_CODEC_NONE;
    if (equal_no_case(s, "h264") || equal_no_case(s, "avc"))  return MEDIA_CODEC_H264;
    if (equal_no_case(s, "h265") || equal_no_case(s, "hevc")) return MEDIA_CODEC_H265;
    if (equal_no_case(s, "vp9")) return MEDIA_CODEC_VP9;
    if (equal_no_case(s, "av1")) return MEDIA_CODEC_AV1;
    return MEDIA_CODEC_NONE;
}

// ---- tabela (sob ctx->lock) -----------------------------------------------------------------

static struct FragLiveSet* live_table(FragContext* ctx, int create)
{
    if (!ctx->live_set && create) ctx->live_set = (struct FragLiveSet*)GW_CALLOC(1, sizeof(struct FragLiveSet));
    return ctx->live_set;
}

static LiveSlot* find_slot(FragContext* ctx, const char* id)
{
    struct FragLiveSet* t = ctx->ready ? live_table(ctx, 0) : 0;
    if (!t || !id || !*id) return 0;
    for (int i = 0; i < FRAG_LIVE_MAX; i++) if (t->s[i].used && strcmp(t->s[i].id, id) == 0) return &t->s[i];
    return 0;
}

// ---- thread da transmissao ------------------------------------------------------------------

static void on_event(void* user, const GwEvent* ev)
{
    LiveSlot* s = (LiveSlot*)user;
    if (!s || !ev || !ev->Message) return;
    if (ev->Kind != GW_EV_TRACK_START && ev->Kind != GW_EV_ERROR && ev->Kind != GW_EV_WARNING) return;
    thread_mutex_lock_inline(&s->ctx->lock);
    if (ev->Kind == GW_EV_TRACK_START)
    {
        snprintf(s->encoder, sizeof(s->encoder), "%s", ev->Message);
        s->notice[0] = 0;                   // working again
    }
    else if (ev->Kind == GW_EV_WARNING) snprintf(s->notice, sizeof(s->notice), "%s", ev->Message);
    else                               snprintf(s->error, sizeof(s->error), "%s", ev->Message);
    thread_mutex_unlock_inline(&s->ctx->lock);
}

int frag_live_work_run(const FragLiveWork* w, LiveStore* store, const GwFeedback* fb, GwControl* ctl)
{
    // A camera abre no modo escolhido na ENTRADA (resolucao, taxa e formato). A resolucao de
    // SAIDA e outra coisa: se diferir, quem reduz e o gateway.
    CameraParams cam; memset(&cam, 0, sizeof(cam));
    cam.Device = w->Device[0] ? w->Device : 0;
    cam.Width  = w->InWidth; cam.Height = w->InHeight; cam.Fps = w->InFps;
    cam.Codec  = codec_of(w->InFormat);
    cam.PixFmt = pixfmt_of(w->InFormat);
    cam.Mode   = cam.Codec  != MEDIA_CODEC_NONE ? SRC_ENCODED
               : cam.PixFmt != GW_PIX_NONE      ? SRC_RAW
                                                : SRC_AUTO;   // formato que nao reconhecemos

    MediaSource* src = g_test_source ? g_test_source(g_test_source_user, &cam) : source_camera_open(&cam);
    if (!src) { gw_error(fb, "could not open the camera"); return FRAG_LIVE_NO_CAMERA; }

    MediaProfile profile; memset(&profile, 0, sizeof(profile));
    profile.Container  = CONT_LIVE_MEM;
    profile.VideoCodec = codec_of(w->Codec);     // NONE = herda o da camera
    profile.AudioCodec = MEDIA_CODEC_NONE;       // ao vivo: so video por enquanto
    profile.SegmentMs  = FRAG_LIVE_SEGMENT_MS;
    profile.Mode       = GW_LIVE;
    profile.Width      = w->Width; profile.Height = w->Height;
    profile.Fps        = w->Fps;     profile.BitrateBps = w->BitrateBps;
    profile.Live       = store;

    int rc = gateway_run(src, &profile, 0, fb, ctl);
    src->Close(src);
    return rc;
}

static FragLiveRunner g_runner;
static void*          g_runner_user;

void frag_live_set_runner(FragLiveRunner fn, void* user) { g_runner = fn; g_runner_user = user; }

static xthread_result_t live_thread(void* arg)
{
    LiveSlot* s = (LiveSlot*)arg;
    GwFeedback fb = { on_event, s };
    FragLiveRunner run = s->ctx == frag_context_default() && !g_test_source ? g_runner : 0;
    int rc = run ? run(g_runner_user, s->id, &s->work, s->store, &fb, &s->ctl) : frag_live_work_run(&s->work, s->store, &fb, &s->ctl);
    printf("[live] stream '%s' ended rc=%d stop=%d error='%s'\n", s->id, rc, s->ctl.Stop, s->error);
    s->running = 0;
    return (xthread_result_t)0;
}

// ---- acoes ----------------------------------------------------------------------------------

// Para e libera o slot. Ordem: sinaliza, espera a thread acabar e so entao libera a janela -- a
// leitura so enxerga o store com a trava.
static void stop_slot(FragContext* ctx, LiveSlot* s)
{
    s->ctl.Stop = 1;
    if (s->thread) thread_join(&s->thread);
    s->thread = 0;
    s->running = 0;
    thread_mutex_lock_inline(&ctx->lock);
    LiveStore* store = s->store;
    s->store = 0; s->used = 0; s->id[0] = 0;
    thread_mutex_unlock_inline(&ctx->lock);
    live_store_free(&store);
}

int frag_live_stop_in(FragContext* ctx, const char* id)
{
    if (!ctx || !ctx->ready) return 0;
    thread_mutex_lock_inline(&ctx->lock);
    LiveSlot* s = find_slot(ctx, id);
    thread_mutex_unlock_inline(&ctx->lock);
    if (!s) return 0;
    stop_slot(ctx, s);
    return 1;
}

void frag_live_stop_all_in(FragContext* ctx)
{
    if (!ctx || !ctx->ready) return;
    for (int i = 0; i < FRAG_LIVE_MAX; i++)
    {
        thread_mutex_lock_inline(&ctx->lock);
        struct FragLiveSet* t = live_table(ctx, 0);
        LiveSlot* s = (t && t->s[i].used) ? &t->s[i] : 0;
        thread_mutex_unlock_inline(&ctx->lock);
        if (s) stop_slot(ctx, s);
    }
}

static void fill_state(const LiveSlot* s, FragLiveState* e)
{
    int w = 0, h = 0, bw = 0, segs = 0, end = 0; long long last_no = -1;
    memset(e, 0, sizeof(*e));
    if (s->store) live_store_info(s->store, &w, &h, &bw, &last_no, &segs, &end);
    e->is_live = s->running ? 1 : 0;
    e->width = w > 0 ? w : s->work.Width; e->height = h > 0 ? h : s->work.Height; e->qps = s->work.Fps;
    e->segment_count = segs; e->last_seq = last_no; e->finished = end;
    snprintf(e->encoder, sizeof(e->encoder), "%s", s->encoder);
    snprintf(e->error, sizeof(e->error), "%s", s->error);
    snprintf(e->notice, sizeof(e->notice), "%s", s->notice);
}

int frag_live_start_in(FragContext* ctx, const char* id, FragLiveState* state, char* error, int error_cap)
{
    char tmp[8]; if (!error || error_cap <= 0) { error = tmp; error_cap = (int)sizeof(tmp); }
    error[0] = 0;
    if (state) memset(state, 0, sizeof(*state));
    if (ctx && !ctx->ready) frag_session_init_in(ctx, 0);
    if (!ctx || !id || !*id || strlen(id) >= FRAG_ID_MAX || !frag_session_exists_in(ctx, id))
    { snprintf(error, (size_t)error_cap, "session not found"); return 0; }

    // Ja rodando: para e recomeca com a configuracao nova (trocar resolucao ao vivo e reabrir a
    // camera e o encoder; nao ha estado a preservar).
    frag_live_stop_in(ctx, id);

    char type[16] = { 0 }, device[256] = { 0 }, in_format[32] = { 0 };
    int in_w = 0, in_h = 0; double in_qps = 0.0;
    frag_session_get_input_in(ctx, id, type, sizeof(type), device, sizeof(device), in_format, sizeof(in_format), &in_w, &in_h, &in_qps);
    if (strcmp(type, "camera") != 0) { snprintf(error, (size_t)error_cap, "the session input is not a camera"); return 0; }

    char codec[32] = { 0 }; int out_w = 0, out_h = 0, bitrate = 0; double out_qps = 0.0;
    frag_session_get_output_in(ctx, id, codec, sizeof(codec), &out_w, &out_h, &out_qps, &bitrate);

    thread_mutex_lock_inline(&ctx->lock);
    struct FragLiveSet* t = live_table(ctx, 1);
    LiveSlot* s = 0;
    if (t) for (int i = 0; i < FRAG_LIVE_MAX && !s; i++) if (!t->s[i].used) s = &t->s[i];
    if (s)
    {
        memset(s, 0, sizeof(*s));
        s->used = 1; s->ctx = ctx;
        snprintf(s->id, sizeof(s->id), "%s", id);
        FragLiveWork* w = &s->work;
        snprintf(w->Device, sizeof(w->Device), "%s", device);
        snprintf(w->Codec, sizeof(w->Codec), "%s", codec);
        snprintf(w->InFormat, sizeof(w->InFormat), "%s", in_format);
        w->InWidth = in_w; w->InHeight = in_h; w->InFps = in_qps;
        // Resolucao da SAIDA (a barra do player); em branco, a da propria camera.
        w->Width  = out_w > 0 ? out_w : in_w;
        w->Height = out_h > 0 ? out_h : in_h;
        w->Fps    = (int)((out_qps > 0.0 ? out_qps : in_qps) + 0.5);
        w->BitrateBps = bitrate;
        s->store   = live_store_create(FRAG_LIVE_WINDOW, FRAG_LIVE_SEGMENT_MS / 1000);
        s->running = 1;
        if (!s->store) { s->used = 0; s->running = 0; }
    }
    thread_mutex_unlock_inline(&ctx->lock);

    if (!t)        { snprintf(error, (size_t)error_cap, "out of memory"); return 0; }
    if (!s)        { snprintf(error, (size_t)error_cap, "simultaneous stream limit reached"); return 0; }
    if (!s->used) { snprintf(error, (size_t)error_cap, "out of memory for the window"); return 0; }

    int st = 0;
    s->thread = thread_create(live_thread, s, &st);
    if (!s->thread)
    {
        stop_slot(ctx, s);
        snprintf(error, (size_t)error_cap, "could not create the stream thread");
        return 0;
    }
    if (state)
    {
        thread_mutex_lock_inline(&ctx->lock);
        fill_state(s, state);
        thread_mutex_unlock_inline(&ctx->lock);
    }
    return 1;
}

int frag_live_state_in(FragContext* ctx, const char* id, FragLiveState* state)
{
    if (!ctx || !state) return 0;
    memset(state, 0, sizeof(*state)); state->last_seq = -1;
    if (!ctx->ready) return 0;
    thread_mutex_lock_inline(&ctx->lock);
    LiveSlot* s = find_slot(ctx, id);
    if (s) fill_state(s, state);
    thread_mutex_unlock_inline(&ctx->lock);
    return s ? 1 : 0;
}

int frag_live_playlist_in(FragContext* ctx, const char* id, char* out, int out_size)
{
    int n = 0;
    if (!ctx || !out || out_size <= 0) return 0;
    if (!ctx->ready) return 0;
    thread_mutex_lock_inline(&ctx->lock);
    LiveSlot* s = find_slot(ctx, id);
    if (s && s->store) n = live_store_playlist(s->store, out, out_size);
    thread_mutex_unlock_inline(&ctx->lock);
    return n;
}

int frag_live_init_in(FragContext* ctx, const char* id, uint8_t** out, int* size) { return frag_live_init_part_in(ctx, id, -1, out, size); }

int frag_live_init_part_in(FragContext* ctx, const char* id, int part, uint8_t** out, int* size)
{
    int ok = 0;
    if (!ctx || !out || !size) return 0;
    *out = 0; *size = 0;
    if (!ctx->ready) return 0;
    thread_mutex_lock_inline(&ctx->lock);
    LiveSlot* s = find_slot(ctx, id);
    if (s && s->store) ok = live_store_init_copy_part(s->store, part, out, size);
    thread_mutex_unlock_inline(&ctx->lock);
    return ok && *out && *size > 0;
}

int frag_live_segment_in(FragContext* ctx, const char* id, long long seq, uint8_t** out, int* size)
{
    int ok = 0;
    if (!ctx || !out || !size) return 0;
    *out = 0; *size = 0;
    if (!ctx->ready) return 0;
    thread_mutex_lock_inline(&ctx->lock);
    LiveSlot* s = find_slot(ctx, id);
    if (s && s->store) ok = live_store_segment_copy(s->store, seq, out, size);
    thread_mutex_unlock_inline(&ctx->lock);
    return ok && *out && *size > 0;
}

// Chamado pelo frag_context_destroy: para as transmissoes e libera a tabela.
void frag_live_free_in(FragContext* ctx)
{
    if (!ctx) return;
    frag_live_stop_all_in(ctx);
    GW_FREE(ctx->live_set);
    ctx->live_set = 0;
}

// ---- o contexto padrao ----------------------------------------------------------------------

int  frag_live_start(const char* id, FragLiveState* e, char* error, int t) { return frag_live_start_in(frag_context_default(), id, e, error, t); }
int  frag_live_stop(const char* id)                                        { return frag_live_stop_in(frag_context_default(), id); }
void frag_live_stop_all(void)                                            { frag_live_stop_all_in(frag_context_default()); }
int  frag_live_state(const char* id, FragLiveState* e)                   { return frag_live_state_in(frag_context_default(), id, e); }
int  frag_live_playlist(const char* id, char* out, int n)                  { return frag_live_playlist_in(frag_context_default(), id, out, n); }
int  frag_live_init(const char* id, uint8_t** out, int* n)                 { return frag_live_init_in(frag_context_default(), id, out, n); }
int  frag_live_init_part(const char* id, int part, uint8_t** out, int* n)   { return frag_live_init_part_in(frag_context_default(), id, part, out, n); }
int  frag_live_segment(const char* id, long long seq, uint8_t** out, int* n) { return frag_live_segment_in(frag_context_default(), id, seq, out, n); }
