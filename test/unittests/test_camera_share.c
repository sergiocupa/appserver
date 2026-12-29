//  One capture shared by everybody who opens the same camera (camera_share.h), with a device made
//  here: it counts openings, numbers its frames and fails on request. Like a real one it has a single
//  owner, so two openings at the same time are the defect these tests look for (30/12/2026: two
//  sessions on one USB camera took it from each other every 3 to 4 s).

#include "tests.h"
#include "media_source.h"
#include "gw_base.h"
#include "thread_handler.h"
#include "atomics.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <string.h>

#define W 64
#define H 48
#define RAW_SIZE (W * H * 3 / 2)
#define GOP 40
#define FIRST_PTS 5000000

/* What the device does, and what was done to it. */
static struct Device
{
    int encoded, pace_us, open_ms, refuse;      /* refuse: how many openings fail */
    xatomic_int fail_at, quiet_at;              /* from this frame on: error at each Read; or a Read that takes 2.6 s and fails */
    xatomic_int opens, open_now, together;      /* together: opened while somebody had it */
    int width;                                  /* asked by the last opening */
} g;

typedef struct { int n; uint64_t t0; uint8_t data[RAW_SIZE]; } Fake;

static int fake_info(MediaSource* s, MediaStreamInfo* out, int max, int* count)
{
    (void)s; (void)max;
    memset(out, 0, sizeof *out);
    out->Type = MSTREAM_VIDEO; out->Width = W; out->Height = H; out->Fps = 30;
    out->Raw = !g.encoded; out->Codec = g.encoded ? MEDIA_CODEC_H264 : MEDIA_CODEC_NONE; out->PixFmt = g.encoded ? GW_PIX_NONE : GW_PIX_I420;
    *count = 1;
    return 1;
}

static int fake_read(MediaSource* s, GwPacket* k)
{
    Fake* f = (Fake*)s->Ctx;
    int fail = atomic_get_inline(&g.fail_at), quiet = atomic_get_inline(&g.quiet_at);
    if (fail && f->n >= fail) return -1;
    if (quiet && f->n >= quiet) { xsleep_ms(2600); return -1; }
    uint64_t due = f->t0 + (uint64_t)f->n * (uint64_t)g.pace_us;
    while (wrtc_now_us() < due) xsleep_ms(1);
    int at = 0;
    if (g.encoded)
    {
        /* the parameter sets come once, as in some cameras */
        static const uint8_t sets[] = { 0,0,0,1, 0x67,1,2,3, 0,0,0,1, 0x68,4,5 };
        if (!f->n) { memcpy(f->data, sets, sizeof sets); at = sizeof sets; }
        static const uint8_t start[] = { 0,0,0,1 };
        memcpy(f->data + at, start, 4);
        f->data[at + 4] = f->n % GOP ? 0x41 : 0x65;
        at += 5;
    }
    for (int i = 0; i < 4; i++) f->data[at + i] = (uint8_t)(0x80 | (f->n >> (7 * i) & 0x7F));      /* never looks like a start code */
    memset(k, 0, sizeof *k);
    k->Data = f->data; k->Size = g.encoded ? at + 4 : RAW_SIZE; k->KeyFrame = !g.encoded;
    k->Pts = k->Dts = FIRST_PTS + (int64_t)f->n * 1000; k->Dur = 1000;
    f->n++;
    return 1;
}

static int fake_live(MediaSource* s) { (void)s; return 1; }

static void fake_close(MediaSource* s)
{
    xsleep_ms(1);
    atomic_add_inline(&g.open_now, -1);
    GW_FREE(s->Ctx); GW_FREE(s);
}

static MediaSource* fake_open(const CameraParams* p, void* user)
{
    (void)user;
    atomic_add_inline(&g.opens, 1);
    if (atomic_add_inline(&g.open_now, 1) > 0) atomic_add_inline(&g.together, 1);
    if (g.open_ms) xsleep_ms(g.open_ms);
    if (g.refuse > 0) { g.refuse--; atomic_add_inline(&g.open_now, -1); return NULL; }
    g.width = p->Width;
    MediaSource* s = (MediaSource*)GW_CALLOC(1, sizeof *s);
    Fake* f = (Fake*)GW_CALLOC(1, sizeof *f);
    f->t0 = wrtc_now_us();
    s->Ctx = f; s->Info = fake_info; s->Read = fake_read; s->IsLive = fake_live; s->Close = fake_close;
    return s;
}

static void device(int encoded, int pace_us)
{
    memset(&g, 0, sizeof g);
    g.encoded = encoded; g.pace_us = pace_us;
    source_camera_set_test(fake_open, NULL);
}

static MediaSource* camera(int width)
{
    CameraParams p;
    memset(&p, 0, sizeof p);
    p.Device = "test"; p.Width = width; p.Height = width * 3 / 4;
    return source_camera_open(&p);
}

/* Number of a frame; for the encoded ones also its kind (0x65 = key) and if the SPS comes with it. */
static int number(const GwPacket* k, int* kind, int* sets)
{
    const uint8_t* d = k->Data + (g.encoded ? k->Size - 4 : 0);
    if (g.encoded) { *kind = k->Data[k->Size - 5]; *sets = (k->Data[4] & 0x1F) == 7; }
    return (d[0] & 0x7F) | (d[1] & 0x7F) << 7 | (d[2] & 0x7F) << 14 | (d[3] & 0x7F) << 21;
}

/* Reads on a thread of its own, taking 'work_ms' with each frame. */
typedef struct { MediaSource* s; int frames, work_ms; int got, first, jumps, back; xatomic_int last, rc; int64_t pts; Thread* t; } Viewer;

static xthread_result_t
#ifdef _WIN32
WINAPI
#endif
viewer(void* arg)
{
    Viewer* v = (Viewer*)arg;
    for (int last = 0; v->got < v->frames; v->got++)
    {
        GwPacket k;
        int kind, sets, rc = v->s->Read(v->s, &k);
        atomic_set_inline(&v->rc, rc);
        if (rc != 1) break;
        int n = number(&k, &kind, &sets);
        if (!v->got) { v->first = n; v->pts = k.Pts; }
        else if (n <= last) v->back++;
        else if (n != last + 1) v->jumps++;
        if (v->work_ms) xsleep_ms(v->work_ms);
        if (number(&k, &kind, &sets) != n) v->back += 1000;     /* the frame changed while it was being used */
        atomic_set_inline(&v->last, last = n);
    }
    return (xthread_result_t)0;
}

static void start(Viewer* v, MediaSource* s, int frames, int work_ms)
{
    int st;
    memset(v, 0, sizeof *v);
    v->s = s; v->frames = frames; v->work_ms = work_ms;
    v->t = thread_create(viewer, v, &st);
}

// ---- Camera.OneCaptureForAll: a second viewer does not take the camera from the first ------------
void test_camera_shared(TestResult* r)
{
    t_start(r);
    device(0, 10000);
    MediaSource* a = camera(640);
    T_ASSERT(r, a, "did not open");
    static Viewer v[2];                          /* static: a failed check leaves with them reading */
    start(&v[0], a, 60, 0);
    xsleep_ms(200);
    MediaSource* b = camera(1280);
    T_ASSERT(r, b && source_camera_readers(a) == 2, "the second one did not open (%d reading)", source_camera_readers(a));
    MediaStreamInfo i;
    int n = 0;
    b->Info(b, &i, 1, &n);
    T_ASSERT(r, n == 1 && i.Width == W && i.Raw && b->IsLive(b) && g.width == 640, "the mode is not the first one's (%dx%d)", i.Width, i.Height);
    start(&v[1], b, 60, 0);
    thread_join(&v[0].t);
    a->Close(a);
    T_ASSERT(r, atomic_get_inline(&g.open_now) == 1, "the first one left and took the camera with it");
    thread_join(&v[1].t);
    T_ASSERT(r, v[0].got == 60 && v[1].got == 60 && !v[0].back && !v[1].back, "frames %d and %d, wrong %d and %d", v[0].got, v[1].got, v[0].back, v[1].back);
    T_ASSERT(r, v[0].jumps + v[1].jumps <= 4, "frames skipped: %d and %d", v[0].jumps, v[1].jumps);
    T_ASSERT(r, v[1].first > 5 && v[0].pts == FIRST_PTS && v[1].pts == FIRST_PTS, "the time of the second one starts at %lld (frame %d)", (long long)v[1].pts, v[1].first);
    b->Close(b);
    T_ASSERT(r, atomic_get_inline(&g.open_now) == 0, "the camera is still open after the last one left");
    T_ASSERT(r, atomic_get_inline(&g.opens) == 1, "opened %d times", atomic_get_inline(&g.opens));

    MediaSource* c = camera(320);
    T_ASSERT(r, c && g.width == 320 && atomic_get_inline(&g.opens) == 2, "alone again, it has to open as asked");
    c->Close(c);
    source_camera_set_test(NULL, NULL);
}

// ---- Camera.LateReader: who is slow skips frames, and only that one --------------------------------
void test_camera_late_reader(TestResult* r)
{
    t_start(r);
    device(0, 10000);
    MediaSource *a = camera(0), *b = camera(0);
    T_ASSERT(r, a && b, "did not open");
    static Viewer fast, slow;
    start(&fast, a, 100, 0);
    start(&slow, b, 10, 100);
    thread_join(&slow.t);
    int behind = atomic_get_inline(&fast.last) - atomic_get_inline(&slow.last);
    thread_join(&fast.t);
    a->Close(a); b->Close(b);
    T_ASSERT(r, fast.got == 100 && fast.jumps <= 3 && !fast.back, "the slow one disturbed the other: %d frames, %d skipped", fast.got, fast.jumps);
    T_ASSERT(r, slow.got == 10 && slow.jumps >= 5 && !slow.back, "the slow one: %d frames, %d jumps, %d wrong", slow.got, slow.jumps, slow.back);
    T_ASSERT(r, behind < 30, "the slow one is %d frames behind", behind);
    source_camera_set_test(NULL, NULL);
}

// ---- Camera.StartsAtKeyFrame: encoded video, in the middle of a GOP and after falling behind -------
void test_camera_key_frame(TestResult* r)
{
    t_start(r);
    device(1, 2000);
    MediaSource* a = camera(0);
    T_ASSERT(r, a, "did not open");
    GwPacket k;
    int kind = 0, sets = 0, n = 0;
    for (int i = 0; i < GOP + GOP / 2; i++)
        T_ASSERT(r, a->Read(a, &k) == 1 && number(&k, &kind, &sets) == i, "packet %d is %d", i, number(&k, &kind, &sets));

    MediaSource* b = camera(0);
    T_ASSERT(r, b && b->Read(b, &k) == 1, "the second one got nothing");
    n = number(&k, &kind, &sets);
    T_ASSERT(r, kind == 0x65 && sets && k.KeyFrame && n >= GOP, "it starts at packet %d, kind %02x, parameter sets %d", n, kind, sets);
    for (int i = 1; i < 3 * GOP; i++)
        T_ASSERT(r, b->Read(b, &k) == 1 && number(&k, &kind, &sets) == n + i, "a hole after packet %d", n + i - 1);

    /* 'a' stopped reading long ago: it goes on at a key frame, not in the middle of nothing */
    for (int i = 0; i < 5 * GOP; i++) b->Read(b, &k);
    T_ASSERT(r, a->Read(a, &k) == 1, "the late one got nothing");
    n = number(&k, &kind, &sets);
    T_ASSERT(r, kind == 0x65 && sets && n >= 4 * GOP, "the late one goes on at packet %d, kind %02x", n, kind);
    T_ASSERT(r, a->Read(a, &k) == 1 && number(&k, &kind, &sets) == n + 1, "a hole after the key frame");
    a->Close(a); b->Close(b);
    T_ASSERT(r, atomic_get_inline(&g.opens) == 1 && !atomic_get_inline(&g.open_now), "opened %d times", atomic_get_inline(&g.opens));
    source_camera_set_test(NULL, NULL);
}

// ---- Camera.ReplacedWhenItStops: an error or a silent device reach everybody, and opening again works
void test_camera_replaced(TestResult* r)
{
    t_start(r);
    for (int quiet = 0; quiet < 2; quiet++)
    {
        device(0, 5000);
        atomic_set_inline(quiet ? &g.quiet_at : &g.fail_at, 20);
        MediaSource *a = camera(0), *b = camera(0);
        T_ASSERT(r, a && b, "did not open");
        static Viewer v[2];
        start(&v[0], a, 1000, 0);
        start(&v[1], b, 1000, 0);
        xsleep_ms(quiet ? 2300 : 300);
        if (!quiet) T_ASSERT(r, atomic_get_inline(&v[0].rc) == -1 && atomic_get_inline(&v[1].rc) == -1, "the error did not reach both");
        /* the first one to come back, while the others still have the old one */
        if (!quiet) xsleep_ms(2000);
        atomic_set_inline(&g.fail_at, 0);
        atomic_set_inline(&g.quiet_at, 0);
        MediaSource* c = camera(0);
        GwPacket k;
        T_ASSERT(r, c && c->Read(c, &k) == 1, "case %d: it did not come back", quiet);
        thread_join(&v[0].t); thread_join(&v[1].t);
        int rc[2] = { atomic_get_inline(&v[0].rc), atomic_get_inline(&v[1].rc) };
        T_ASSERT(r, rc[0] == -1 && rc[1] == -1 && v[0].got >= 15 && v[1].got >= 15, "case %d: %d and %d frames, %d and %d", quiet, v[0].got, v[1].got, rc[0], rc[1]);
        a->Close(a);
        a = camera(0);
        T_ASSERT(r, a && source_camera_readers(a) == 2 && a->Read(a, &k) == 1, "case %d: the other one did not join the new capture", quiet);
        a->Close(a); b->Close(b); c->Close(c);
        T_ASSERT(r, atomic_get_inline(&g.opens) == 2 && !atomic_get_inline(&g.together) && !atomic_get_inline(&g.open_now),
                 "case %d: opened %d times, %d together, %d left", quiet, atomic_get_inline(&g.opens), atomic_get_inline(&g.together), atomic_get_inline(&g.open_now));
    }
    source_camera_set_test(NULL, NULL);
}

// ---- Camera.OpenAndCloseInThreads: never two owners, nothing left -----------------------------------
static xatomic_int g_bad;

static xthread_result_t
#ifdef _WIN32
WINAPI
#endif
visitor(void* arg)
{
    unsigned seed = (unsigned)(size_t)arg * 7919u;
    for (int i = 0; i < 40; i++)
    {
        MediaSource* s = camera(0);
        if (!s) { atomic_add_inline(&g_bad, 1); continue; }
        seed = seed * 1103515245u + 12345u;
        for (unsigned n = (seed >> 16) % 4; n; n--) { GwPacket k; if (s->Read(s, &k) != 1) atomic_add_inline(&g_bad, 1); }
        s->Close(s);
        if ((seed >> 20) % 3 == 0) xsleep_ms((int)((seed >> 24) % 8));
    }
    return (xthread_result_t)0;
}

void test_camera_threads(TestResult* r)
{
    t_start(r);
    device(0, 1000);
    g.open_ms = 2;
    MemPoolStats m;
    memop_get_stats(&m);
    long long before = (long long)(m.alloc_count - m.free_count);
    atomic_set_inline(&g_bad, 0);
    Thread* t[8];
    int st;
    for (int i = 0; i < 8; i++) t[i] = thread_create(visitor, (void*)(size_t)(i + 1), &st);
    for (int i = 0; i < 8; i++) thread_join(&t[i]);
    memop_get_stats(&m);
    long long left = (long long)(m.alloc_count - m.free_count) - before;
    T_ASSERT(r, !atomic_get_inline(&g_bad), "%d openings or frames failed", atomic_get_inline(&g_bad));
    T_ASSERT(r, !atomic_get_inline(&g.together) && !atomic_get_inline(&g.open_now), "%d openings with the camera already open, %d left open", atomic_get_inline(&g.together), atomic_get_inline(&g.open_now));
    T_ASSERT(r, left <= 0, "%lld blocks left", left);

    /* it did not open: nobody gets it, and the next attempt works */
    g.refuse = 1;
    T_ASSERT(r, !camera(0), "it opened a camera that refused");
    MediaSource* s = camera(0);
    T_ASSERT(r, s, "it did not open after a refusal");
    s->Close(s);
    source_camera_set_test(NULL, NULL);
}
