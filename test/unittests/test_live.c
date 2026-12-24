//  Ao vivo pela biblioteca de midia (pendencia 3.5, 16/11): frag_live.
//
//  A transmissao (sessao -> camera -> gateway em GW_LIVE -> janela em memoria) saiu do
//  live_controller.c do servidor de teste e foi para o MediaGateway. Sem camera, a abertura da
//  camera e trocada por uma fonte sintetica (frag_live_set_test_source), que tambem confere os
//  parametros que a camera receberia. Cada caso usa o proprio FragContext (a tabela de
//  transmissoes e por contexto). Com camera, Hardware.LiveRealCamera; sem, ele pula.

#include "tests.h"
#include "synthetic_source.h"
#include "frag_live.h"
#include "device_enum.h"
#include "gw_path.h"
#include "memory_pool.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
static void sleep_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <unistd.h>
static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }
#endif

#define FOLDER_LIVE t_tmp("live")

typedef struct { int calls, frames, null; CameraParams cam; char device[256]; } LiveTest;
static LiveTest g_lt;

static MediaSource* source_test(void* user, const CameraParams* cam)
{
    LiveTest* t = (LiveTest*)user;
    t->calls++;
    t->cam = *cam;
    snprintf(t->device, sizeof(t->device), "%s", cam->Device ? cam->Device : "");
    t->cam.Device = t->device;
    if (t->null) return 0;
    return source_synthetic(cam->Width > 0 ? cam->Width : 64, cam->Height > 0 ? cam->Height : 48, cam->Fps > 0 ? (int)cam->Fps : 25, t->frames);
}

/* Contexto proprio com uma sessao de camera. */
static FragContext* context(const char* sub, char* id, int idt, int w, int h, double qps)
{
    char base_folder[400];
    snprintf(base_folder, sizeof(base_folder), "%s/%s", FOLDER_LIVE, sub);
    gw_rmtree(base_folder); gw_mkdir_p(base_folder);
    FragContext* ctx = frag_context_create(base_folder);
    if (!ctx) return 0;
    if (id && (frag_session_create_in(ctx, "live", id, (size_t)idt) != 1 ||
               frag_session_set_input_in(ctx, id, "camera", "test-camera", "i420", w, h, qps, 0) != 1 ||
               frag_session_set_output_in(ctx, id, "hls", "h264", 0, 0, 0, 300000) != 1))
    { frag_context_destroy(ctx, 1000); return 0; }
    return ctx;
}

/* Espera a condicao (ate 'ms'): 0 = rodando ate terminar; 1 = ate ter 'segs' segmentos. */
static int waiting(FragContext* ctx, const char* id, int ate_segs, int ms, FragLiveState* e)
{
    for (int t = 0; t < ms; t += 50)
    {
        if (!frag_live_state_in(ctx, id, e)) return 0;
        if (ate_segs > 0 ? e->segment_count >= ate_segs : !e->is_live) return 1;
        sleep_ms(50);
    }
    return 0;
}

// ---- Live.StreamWithTestSource -----------------------------------------------------------
// 5 s de fonte (125 quadros a 25 qps, 320x240): a camera recebe o modo de ENTRADA da sessao (o
// dispositivo, 320x240, 25 qps, cru I420); a janela tem segmentos, o init, a playlist com ENDLIST
// quando a fonte acaba, e o encoder escolhido; segmento que nao existe nao sai.
void test_stream_with_test_source(TestResult* r)
{
    char id[80], err_msg[160], play[4096]; FragLiveState e; uint8_t* d = 0; int n = 0, np, ok;
    t_start(r);
    FragContext* ctx = context("source", id, sizeof(id), 320, 240, 25);
    T_ASSERT(r, ctx != 0, "did not set up the context with the camera session");
    memset(&g_lt, 0, sizeof(g_lt)); g_lt.frames = 125;
    frag_live_set_test_source(source_test, &g_lt);
    ok = frag_live_start_in(ctx, id, &e, err_msg, sizeof(err_msg));
    if (!ok) { frag_live_set_test_source(0, 0); frag_context_destroy(ctx, 1000); }
    T_ASSERT(r, ok, "frag_live_start refused: %s", err_msg);
    T_ASSERT(r, e.width == 320 && e.height == 240 && e.qps == 25, "the requested output came back %dx%d at %d qps", e.width, e.height, e.qps);
    ok = waiting(ctx, id, 0, 30000, &e);
    printf("Live.StreamWithTestSource: camera '%s' %dx%d %.0f qps mode %d pix %d; %d segments, last %lld, finished %d, encoder '%s', error '%s'\n",
           g_lt.device, g_lt.cam.Width, g_lt.cam.Height, g_lt.cam.Fps, (int)g_lt.cam.Mode, (int)g_lt.cam.PixFmt, e.segment_count, e.last_seq, e.finished, e.encoder, e.error);
    np = frag_live_playlist_in(ctx, id, play, sizeof(play));
    int has_init = frag_live_init_in(ctx, id, &d, &n) && n > 8 && memcmp(d + 4, "ftyp", 4) == 0;
    if (d) memop_free_raw(d);
    d = 0; n = 0;
    int has_seg = e.last_seq >= 0 && frag_live_segment_in(ctx, id, e.last_seq, &d, &n) && n > 8 && memcmp(d + 4, "moof", 4) == 0;
    if (d) memop_free_raw(d);
    d = 0; n = 0;
    int outside = frag_live_segment_in(ctx, id, e.last_seq + 100, &d, &n);
    if (d) memop_free_raw(d);
    int stopped = frag_live_stop_in(ctx, id);
    FragLiveState after; int still = frag_live_state_in(ctx, id, &after);
    frag_live_set_test_source(0, 0);
    frag_context_destroy(ctx, 2000);

    T_ASSERT(r, ok, "the 5 s broadcast did not finish within 30 s");
    T_ASSERT(r, g_lt.calls == 1 && !strcmp(g_lt.device, "test-camera") && g_lt.cam.Width == 320 && g_lt.cam.Height == 240 &&
                g_lt.cam.Fps > 24.9 && g_lt.cam.Fps < 25.1 && g_lt.cam.Mode == SRC_RAW && g_lt.cam.PixFmt == GW_PIX_I420,
             "the camera did not receive the session's input mode");
    T_ASSERT(r, !e.error[0] && e.encoder[0], "error '%s', encoder '%s'", e.error, e.encoder);
    T_ASSERT(r, e.segment_count >= 2 && e.finished, "%d segments in the window, finished %d (5 s in 2 s segments)", e.segment_count, e.finished);
    T_ASSERT(r, np > 0 && strstr(play, "#EXTINF") && strstr(play, "#EXT-X-ENDLIST"), "window playlist:\n%s", np > 0 ? play : "(empty)");
    T_ASSERT(r, has_init && has_seg, "init %d, last segment %d", has_init, has_seg);
    T_ASSERT(r, !outside, "a segment that does not exist left the window");
    T_ASSERT(r, stopped && !still, "after stopping, the broadcast still shows up (stop %d, state %d)", stopped, still);
}

// ---- Live.StopAndSwitchRepeatedly ---------------------------------------------------------------------
// Fonte sem fim (64x48, leve): para no meio, recomeca a mesma sessao (fica uma so), aceita ate
// FRAG_LIVE_MAX transmissoes e recusa a seguinte, e o frag_context_destroy para as que ficaram.
void test_stop_and_switch_repeatedly(TestResult* r)
{
    char ids[FRAG_LIVE_MAX + 1][80], err_msg[160]; FragLiveState e; int ok, i;
    t_start(r);
    FragContext* ctx = context("no_end", 0, 0, 0, 0, 0);
    T_ASSERT(r, ctx != 0, "did not set up the context");
    for (i = 0; i <= FRAG_LIVE_MAX; i++)
    {
        ok = frag_session_create_in(ctx, "live", ids[i], sizeof(ids[i])) == 1 &&
             frag_session_set_input_in(ctx, ids[i], "camera", "no-end", "i420", 64, 48, 15, 0) == 1;
        if (!ok) frag_context_destroy(ctx, 1000);
        T_ASSERT(r, ok, "did not create session %d", i);
    }
    memset(&g_lt, 0, sizeof(g_lt)); g_lt.frames = 0x7FFFFFFF;
    frag_live_set_test_source(source_test, &g_lt);

    ok = frag_live_start_in(ctx, ids[0], 0, err_msg, sizeof(err_msg)) && waiting(ctx, ids[0], 1, 20000, &e);
    int restarted = ok && frag_live_start_in(ctx, ids[0], 0, err_msg, sizeof(err_msg)) && waiting(ctx, ids[0], 1, 20000, &e);
    int state_one = frag_live_state_in(ctx, ids[0], &e) && e.is_live;
    int opened = g_lt.calls;
    int stopped = frag_live_stop_in(ctx, ids[0]);
    int vanished = !frag_live_state_in(ctx, ids[0], &e) && frag_live_playlist_in(ctx, ids[0], err_msg, sizeof(err_msg)) == 0;
    int accepted = 0;
    for (i = 0; i < FRAG_LIVE_MAX; i++) accepted += frag_live_start_in(ctx, ids[i], 0, err_msg, sizeof(err_msg));
    char error5[160]; int fifth = frag_live_start_in(ctx, ids[FRAG_LIVE_MAX], 0, error5, sizeof(error5));
    int running = 0;
    for (i = 0; i < FRAG_LIVE_MAX; i++) running += frag_live_state_in(ctx, ids[i], &e) && e.is_live;
    int destroy = frag_context_destroy(ctx, 5000);
    frag_live_set_test_source(0, 0);

    printf("Live.StopAndSwitchRepeatedly: started %d, restarted %d (%d openings), stopped %d, accepted %d, fifth %d ('%s'), running %d, destroys %d\n",
           ok, restarted, opened, stopped, accepted, fifth, error5, running, destroy);
    T_ASSERT(r, ok && restarted && state_one && opened == 2, "start and restart the same session (%d %d %d, %d openings)", ok, restarted, state_one, opened);
    T_ASSERT(r, stopped && vanished, "stop the endless broadcast (stop %d, gone %d)", stopped, vanished);
    T_ASSERT(r, accepted == FRAG_LIVE_MAX && !fifth && strstr(error5, "limit reached"), "accepted %d of %d and the next one %d ('%s')", accepted, FRAG_LIVE_MAX, fifth, error5);
    T_ASSERT(r, running == FRAG_LIVE_MAX, "%d of %d running", running, FRAG_LIVE_MAX);
    T_ASSERT(r, destroy == 0, "frag_context_destroy returned %d with broadcasts running", destroy);
}

// ---- Live.RefusesWrongRequests -----------------------------------------------------------------
// Sessao que nao existe e sessao que nao e de camera: recusadas, sem abrir nada. Camera que nao
// abre: a transmissao comeca, termina sozinha e o estado diz por que.
void test_refuses_wrong_requests(TestResult* r)
{
    char id[80], arq[80], error1[160], error2[160], error3[160]; FragLiveState e; int a, b, c, end;
    t_start(r);
    FragContext* ctx = context("refusal", id, sizeof(id), 320, 240, 25);
    T_ASSERT(r, ctx != 0, "did not set up the context");
    int ok = frag_session_create_in(ctx, "file", arq, sizeof(arq)) == 1 &&
             frag_session_set_input_in(ctx, arq, "file", "", "h264", 320, 240, 25, 10) == 1;
    memset(&g_lt, 0, sizeof(g_lt)); g_lt.null = 1;
    frag_live_set_test_source(source_test, &g_lt);
    a = frag_live_start_in(ctx, "does-not-exist", 0, error1, sizeof(error1));
    b = ok ? frag_live_start_in(ctx, arq, 0, error2, sizeof(error2)) : -1;
    int calls = g_lt.calls;
    c = frag_live_start_in(ctx, id, 0, error3, sizeof(error3));
    end = c && waiting(ctx, id, 0, 10000, &e);
    frag_live_stop_in(ctx, id);
    frag_live_set_test_source(0, 0);
    frag_context_destroy(ctx, 2000);
    printf("Live.RefusesWrongRequests: missing %d ('%s'), file %d ('%s'), camera that does not open %d -> finished %d, error '%s'\n",
           a, error1, b, error2, c, end, end ? e.error : "");
    T_ASSERT(r, ok, "did not set up the file session");
    T_ASSERT(r, !a && !strcmp(error1, "session not found"), "missing session: %d '%s'", a, error1);
    T_ASSERT(r, !b && strstr(error2, "is not a camera"), "file session: %d '%s'", b, error2);
    T_ASSERT(r, calls == 0, "the camera was opened %d time(s) for refused requests", calls);
    T_ASSERT(r, c && end && strstr(e.error, "open the camera") && !e.is_live, "camera that does not open: started %d, finished %d, error '%s'", c, end, end ? e.error : "");
}

// ---- Hardware.LiveRealCamera -----------------------------------------------------------------
// Com camera de verdade: o primeiro modo suportado da primeira camera, 8 s de transmissao. Sem
// camera (ou sem modo que o gateway consuma), pula -- rodar numa maquina com camera.
void test_live_real_camera(TestResult* r)
{
    char id[80], err_msg[160], fmt[16] = { 0 }; FragLiveState e; int w = 0, h = 0; double q = 0;
    t_start(r);
    DevList* l = device_list_new();
    int n = l ? device_enum_video(l) : -1;
    const DevInfo* dv = 0;
    for (int i = 0; n > 0 && i < l->Count && !dv; i++)
        for (int s = 0; s < l->Items[i].StreamCount && !dv; s++)
        {
            const DevStream* st = &l->Items[i].Streams[s];
            if (!st->Supported || st->ResCount <= 0) continue;
            dv = &l->Items[i];
            w = st->Res[0].Width; h = st->Res[0].Height; q = st->Res[0].FpsCount > 0 ? st->Res[0].Fps[0] : 30;
            snprintf(fmt, sizeof(fmt), "%s", st->Label);
            for (char* p = fmt; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p + 32);
        }
    if (!dv) { if (l) device_list_free(l); T_SKIP(r, "no camera on this machine: run where there is one (docs/pendencias.html, 3.5)"); }
    char device[320]; snprintf(device, sizeof(device), "%s", dv->Id);
    device_list_free(l);

    FragContext* ctx = context("camera", id, sizeof(id), w, h, q);
    T_ASSERT(r, ctx != 0, "did not set up the context");
    frag_session_set_input_in(ctx, id, "camera", device, fmt, w, h, q, 0);
    int ok = frag_live_start_in(ctx, id, 0, err_msg, sizeof(err_msg));
    int segs = ok && waiting(ctx, id, 3, 20000, &e);
    frag_live_state_in(ctx, id, &e);
    frag_live_stop_in(ctx, id);
    frag_context_destroy(ctx, 2000);
    printf("Hardware.LiveRealCamera: '%s' %s %dx%d %.1f qps: %d segments, encoder '%s', error '%s'\n", device, fmt, w, h, q, e.segment_count, e.encoder, e.error);
    T_ASSERT(r, ok, "frag_live_start refused: %s", err_msg);
    T_ASSERT(r, segs && !e.error[0] && e.encoder[0], "the camera did not produce 3 segments in 20 s (error '%s')", e.error);
}

// ---- Live.PlaylistAfterRestart -------------------------------------------------------------
// The producer starts over in the middle: the numbers go on, the playlist marks the discontinuity and
// names another init, and both leave together when the old segments leave the window.
void test_live_playlist_after_restart(TestResult* r)
{
    char p[4096]; uint8_t* d = 0; int n = 0;
    t_start(r);
    LiveStore* s = live_store_create(3, 2);
    T_ASSERT(r, s != 0, "no window");
    live_store_restart(s);                                  /* nothing written yet: nothing to mark */
    live_store_set_init(s, (const uint8_t*)"AA", 2, 64, 48, 1000);
    live_store_push(s, (const uint8_t*)"s0", 2, 2.0);
    live_store_push(s, (const uint8_t*)"s1", 2, 2.0);
    int plain = live_store_playlist(s, p, sizeof p) > 0 && strstr(p, "URI=\"init.mp4\"") && !strstr(p, "DISCONTINUITY");
    live_store_restart(s);
    live_store_restart(s);
    live_store_set_init(s, (const uint8_t*)"BBB", 3, 64, 48, 1000);
    live_store_push(s, (const uint8_t*)"s2", 2, 2.0);
    int len = live_store_playlist(s, p, sizeof p);
    const char* cut = len > 0 ? strstr(p, "seg-1.m4s\n#EXT-X-DISCONTINUITY\n#EXT-X-MAP:URI=\"init-1.mp4\"\n#EXTINF:2.000,\nseg-2.m4s\n") : 0;
    int two = cut && strstr(p, "#EXT-X-MAP:URI=\"init.mp4\"\n#EXTINF:2.000,\nseg-0.m4s") && !strstr(p, "DISCONTINUITY-SEQUENCE");
    char seen[600]; snprintf(seen, sizeof seen, "%s", p);
    int old_init = live_store_init_copy_part(s, 0, &d, &n) && n == 2; if (d) memop_free_raw(d);
    int new_init = live_store_init_copy_part(s, 1, &d, &n) && n == 3; if (d) memop_free_raw(d);
    int newest = live_store_init_copy(s, &d, &n) && n == 3; if (d) memop_free_raw(d);
    live_store_push(s, (const uint8_t*)"s3", 2, 2.0);
    live_store_push(s, (const uint8_t*)"s4", 2, 2.0);
    live_store_playlist(s, p, sizeof p);
    int after = strstr(p, "#EXT-X-DISCONTINUITY-SEQUENCE:1\n") && strstr(p, "init-1.mp4") && !strstr(p, "#EXT-X-DISCONTINUITY\n") && !strstr(p, "init.mp4");
    int gone = !live_store_init_copy_part(s, 0, &d, &n); if (d) memop_free_raw(d);
    live_store_free(&s);
    T_ASSERT(r, plain, "a restart before the first segment must not show");
    T_ASSERT(r, two, "playlist with the two parts:\n%s", seen);
    T_ASSERT(r, old_init && new_init && newest, "inits: old %d, new %d, newest %d", old_init, new_init, newest);
    T_ASSERT(r, after && gone, "after the old part left (its init gone: %d):\n%s", gone, p);
}
