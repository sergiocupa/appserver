//  Simulated camera. See test_camera.h.
//
//  It announces modes on purpose: a 4K one at 5 fps (that must NOT be chosen), a small one and the
//  one of the test -- 1280x720 at 30 fps, raw or already encoded in H.264 (a key frame every 2 s).
//  Like a real one, it has a single owner: whoever opens it takes it from the one that had it.

#include "test_camera.h"
#include "camera_select.h"
#include "media_codec.h"
#include "gw_decode.h"
#include "atomics.h"
#include "../unittests/synthetic_source.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <string.h>

static int g_h264, g_detail;
static xatomic_int g_owner;       /* number of the last opening: the only one that gets frames */

static void add(DevInfo* d, const char* label, int raw, int w, int h, double fps)
{
    DevStream* s = &d->Streams[d->StreamCount++];
    snprintf(s->Label, sizeof(s->Label), "%s", label);
    s->Raw = raw; s->Codec = raw ? MEDIA_CODEC_NONE : MEDIA_CODEC_H264; s->PixFmt = raw ? GW_PIX_NV12 : GW_PIX_NONE; s->Supported = 1;
    s->Res[0].Width = w; s->Res[0].Height = h; s->Res[0].Fps[0] = fps; s->Res[0].FpsCount = 1; s->ResCount = 1;
}

static void describe(DevInfo* d)
{
    memset(d, 0, sizeof(*d));
    snprintf(d->Id, sizeof(d->Id), "test-camera"); snprintf(d->Name, sizeof(d->Name), "Simulated camera"); snprintf(d->Kind, sizeof(d->Kind), "camera");
    add(d, "YUY2", 1, 3840, 2160, 5);
    add(d, "NV12", 1, 640, 480, 30);
    if (g_detail) add(d, "I420", 1, 1920, 1080, 30);
    else if (g_h264) add(d, "H264", 0, 1280, 720, 30); else add(d, "I420", 1, 1280, 720, 30);
}

static int enumerate(DevList* out, void* user) { (void)user; memset(out, 0, sizeof(*out)); describe(&out->Items[0]); return out->Count = 1; }

typedef struct { MediaSource* raw; MediaEncoder* enc; int w, h, fps; long long n; uint64_t t0; uint8_t* pk; int cap, turn; } Cam;

/* Fine texture that zooms in and out in the middle of the image: the motion search finds little to reuse. */
#define TEXTURE 1024
#define DETAIL_LEVELS 150      /* contrast of the texture */
static void draw_detail(uint8_t* y, int w, int h, long long n)
{
    static uint8_t texture[TEXTURE * TEXTURE];
    static volatile int ready;
    if (!ready)
    {
        for (uint32_t i = 0; i < TEXTURE * TEXTURE; i++) { uint32_t s = i * 2654435761u; s ^= s >> 15; s *= 2246822519u; s ^= s >> 13; texture[i] = (uint8_t)(s % DETAIL_LEVELS); }
        ready = 1;                                            /* the same values, whoever writes them */
    }
    int t = (int)(n % 120), zoom = 52000 + 400 * (t < 60 ? t : 120 - t), from = w * 35 / 100, to = w * 65 / 100;
    for (int j = 0; j < h; j++)
    {
        const uint8_t* line = texture + (size_t)(((j * (long long)zoom) >> 16) % TEXTURE) * TEXTURE;
        for (int i = from; i < to; i++) y[(size_t)j * w + i] = (uint8_t)(70 + line[((i * (long long)zoom) >> 16) % TEXTURE]);
    }
}

static int cam_info(MediaSource* s, MediaStreamInfo* out, int max, int* count)
{
    Cam* c = (Cam*)s->Ctx;
    if (max < 1) return 0;
    memset(out, 0, sizeof(*out));
    out->Type = MSTREAM_VIDEO; out->Width = c->w; out->Height = c->h; out->Fps = c->fps;
    out->Raw = !c->enc; out->PixFmt = c->enc ? GW_PIX_NONE : GW_PIX_I420; out->Codec = c->enc ? MEDIA_CODEC_H264 : MEDIA_CODEC_NONE;
    if (count) *count = 1;
    return 1;
}

static int cam_read(MediaSource* s, GwPacket* pkt)
{
    Cam* c = (Cam*)s->Ctx;
    for (;;)
    {
        if (atomic_get_inline(&g_owner) != c->turn) return -1;
        int r = c->raw->Read(c->raw, pkt);
        if (r != 1) return r;
        uint64_t when = c->t0 + (uint64_t)(c->n * 1000000 / c->fps), now = wrtc_now_us();
        if (now < when) wrtc_sleep_ms((uint32_t)((when - now) / 1000 + 1));
        else if (now > when + 500000) c->t0 = now - (uint64_t)(c->n * 1000000 / c->fps);   // nobody was reading: no burst
        if (g_detail) draw_detail(pkt->Data, c->w, c->h, c->n);
        if (!c->enc) { c->n++; return 1; }

        MediaFrame f; MediaPacket p;
        size_t ny = (size_t)c->w * c->h;
        memset(&f, 0, sizeof(f));
        f.Kind = MEDIA_KIND_VIDEO; f.Width = c->w; f.Height = c->h; f.Pts = c->n++;
        f.Y = pkt->Data; f.StrideY = c->w; f.U = f.Y + ny; f.StrideU = c->w / 2; f.V = f.U + ny / 4; f.StrideV = c->w / 2;
        if (c->enc->SendFrame(c->enc, &f) < 0) return -1;
        if (c->enc->ReceivePacket(c->enc, &p) != 1) continue;
        pkt->Data = p.Data; pkt->Size = p.Size; pkt->KeyFrame = p.KeyFrame;
        return 1;
    }
}

static int cam_live(MediaSource* s) { (void)s; return 1; }

static void cam_close(MediaSource* s)
{
    Cam* c = (Cam*)s->Ctx;
    if (c->enc) c->enc->Close(c->enc);
    if (c->raw) c->raw->Close(c->raw);
    GW_FREE(c); GW_FREE(s);
}

static MediaSource* open_cam(const CameraParams* p, void* user)
{
    (void)user;
    DevInfo* d = (DevInfo*)GW_CALLOC(1, sizeof(DevInfo));
    CamMode m[8]; int n, i;
    if (!d) return 0;
    describe(d); n = camera_modes_of(d, m, 8); i = camera_select(m, n, p);
    GW_FREE(d);
    if (i < 0) return 0;

    MediaSource* s = (MediaSource*)GW_CALLOC(1, sizeof(MediaSource));
    Cam* c = (Cam*)GW_CALLOC(1, sizeof(Cam));
    if (!s || !c) { GW_FREE(s); GW_FREE(c); return 0; }
    s->Ctx = c; s->Info = cam_info; s->Read = cam_read; s->IsLive = cam_live; s->Close = cam_close;
    c->w = m[i].Width; c->h = m[i].Height; c->fps = (int)m[i].Fps; c->t0 = wrtc_now_us();
    c->raw = source_synthetic(c->w, c->h, c->fps, 1 << 30);
    if (!m[i].Raw)
    {
        MediaEncoderParams e; memset(&e, 0, sizeof(e));
        e.Codec = MEDIA_CODEC_H264; e.Width = c->w; e.Height = c->h; e.Fps = c->fps; e.BitrateBps = 3000000;
        e.GopFrames = c->fps * 2; e.Threads = 1; e.Accel = MEDIA_ACCEL_SOFTWARE;
        c->enc = media_encoder_open(&e);
    }
    if (!c->raw || (!m[i].Raw && !c->enc)) { cam_close(s); return 0; }
    c->turn = atomic_add_inline(&g_owner, 1) + 1;
    return s;
}

int test_camera_install(const char* kind)
{
    if (!kind || !kind[0]) return 0;
    g_h264 = !strcmp(kind, "h264");
    g_detail = !strcmp(kind, "detail");
    device_enum_set_test(enumerate, 0);
    source_camera_set_test(open_cam, 0);
    printf("[test] simulated camera: %s at 30 fps\n", g_detail ? "raw 1920x1080, detailed" : g_h264 ? "H.264 1280x720" : "raw 1280x720"); fflush(stdout);
    return 1;
}
