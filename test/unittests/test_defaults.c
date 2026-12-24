//  Defaults: what the MediaGateway does when the caller chooses nothing (gw_defaults.h,
//  camera_select.h, enc_select.h). Short on purpose: the encodes here have at most 2 seconds.

#include "tests.h"
#include "gw_defaults.h"
#include "sync_gateway.h"
#include "camera_select.h"
#include "enc_select.h"
#include "synthetic_source.h"
#include "mp4_timing.h"
#include "gw_path.h"
#include "realtime_video/routes/video_tuning.h"
#ifdef HAVE_JPEG
#include "libyuv/convert.h"
#endif
#include <stdio.h>
#include <string.h>

#define FOLDER t_tmp("defaults")

static MediaStreamInfo video_in(int raw, MediaCodec c, int w, int h, double fps)
{
    MediaStreamInfo v; memset(&v, 0, sizeof(v));
    v.Type = MSTREAM_VIDEO; v.Raw = raw; v.Codec = c; v.Width = w; v.Height = h; v.Fps = fps;
    return v;
}

void test_default_bitrate(TestResult* r)
{
    t_start(r);
    int full = gw_default_bitrate(MEDIA_CODEC_H264, 1920, 1080, 30);
    T_ASSERT(r, full == 6000000, "1080p30 H.264 gives %d", full);
    T_ASSERT(r, gw_default_bitrate(MEDIA_CODEC_H264, 1080, 1920, 30) == full, "portrait must match landscape");
    T_ASSERT(r, gw_default_bitrate(MEDIA_CODEC_H264, 1280, 720, 30) == 3500000, "720p30");
    T_ASSERT(r, gw_default_bitrate(MEDIA_CODEC_H264, 1920, 1080, 60) == 9000000, "60 fps asks for 1.5x");
    T_ASSERT(r, gw_default_bitrate(MEDIA_CODEC_VP9, 1920, 1080, 0) == 3900000, "VP9 asks for 65%%");
    int last = 0;
    for (int h = 90; h <= 4320; h += 90)
    {
        int b = gw_default_bitrate(MEDIA_CODEC_H264, h * 16 / 9, h, 30);
        T_ASSERT(r, b >= last && b >= 200000 && b <= 20000000, "%dp gives %d after %d", h, b, last);
        last = b;
    }
}

void test_default_profile(TestResult* r)
{
    MediaProfile p, e; MediaStreamInfo v;
    t_start(r);
    media_profile_default(&p);
    T_ASSERT(r, p.Container == CONT_MP4_FILE && p.AudioCodec == MEDIA_CODEC_AAC, "the default is MP4 with AAC");

    static const struct { int raw; MediaCodec in; int w, h; double fps; MediaCodec out; int ow, oh; } C[] =
    {
        { 1, MEDIA_CODEC_NONE, 1920, 1080, 30, MEDIA_CODEC_H264, 1920, 1080 },
        { 0, MEDIA_CODEC_H264,  640,  360, 25, MEDIA_CODEC_H264,  640,  360 },   // never enlarged
        { 0, MEDIA_CODEC_H264, 3840, 2160, 30, MEDIA_CODEC_H264, 1920, 1080 },
        { 0, MEDIA_CODEC_H264, 2160, 3840, 30, MEDIA_CODEC_H264, 1080, 1920 },   // portrait
        { 0, MEDIA_CODEC_VP9,  1280,  720, 60, MEDIA_CODEC_VP9,  1280,  720 },
        { 0, MEDIA_CODEC_VP8,  1280,  720, 30, MEDIA_CODEC_H264, 1280,  720 },   // MP4 does not carry VP8
    };
    for (int i = 0; i < (int)(sizeof(C) / sizeof(C[0])); i++)
    {
        v = video_in(C[i].raw, C[i].in, C[i].w, C[i].h, C[i].fps);
        gw_effective_profile(&p, &v, &e);
        T_ASSERT(r, e.VideoCodec == C[i].out && e.Width == C[i].ow && e.Height == C[i].oh && e.Fps == (int)C[i].fps,
                 "case %d: codec %d %dx%d@%d", i, e.VideoCodec, e.Width, e.Height, e.Fps);
        T_ASSERT(r, e.BitrateBps == gw_default_bitrate(C[i].out, C[i].ow, C[i].oh, C[i].fps), "case %d: bitrate %d", i, e.BitrateBps);
    }

    // a zeroed profile keeps inheriting everything (existing callers)
    memset(&p, 0, sizeof(p));
    v = video_in(0, MEDIA_CODEC_VP9, 3840, 2160, 30);
    gw_effective_profile(&p, &v, &e);
    T_ASSERT(r, e.VideoCodec == MEDIA_CODEC_VP9 && e.Width == 3840 && e.Height == 2160, "the zeroed profile must inherit the input");

    // and whatever is filled in wins
    media_profile_default(&p); p.VideoCodec = MEDIA_CODEC_H265; p.Width = 800; p.Height = 600; p.Fps = 15; p.BitrateBps = 123456;
    gw_effective_profile(&p, &v, &e);
    T_ASSERT(r, e.VideoCodec == MEDIA_CODEC_H265 && e.Width == 800 && e.Height == 600 && e.Fps == 15 && e.BitrateBps == 123456, "explicit values must win");
}

// What gateway_run says when it opens the output: the backend that encodes, or the copy.
static char g_track[256], g_error[256];
static void on_event(void* user, const GwEvent* ev)
{
    (void)user;
    if (!ev || !ev->Message) return;
    if (ev->Kind == GW_EV_TRACK_START) snprintf(g_track, sizeof(g_track), "%s", ev->Message);
    if (ev->Kind == GW_EV_ERROR)       snprintf(g_error, sizeof(g_error), "%s", ev->Message);
}

static int run_default(MediaSource* src, const char* folder)
{
    MediaProfile p; GwFeedback fb; GwControl ctl = { 0 };
    media_profile_default(&p);
    memset(&fb, 0, sizeof(fb)); fb.Fn = on_event;
    g_track[0] = g_error[0] = 0;
    gw_mkdir_p(folder);
    int rc = src ? gateway_run(src, &p, folder, &fb, &ctl) : -100;
    if (src) src->Close(src);
    return rc;
}

static int info_of(const char* folder, char* codec, int cap, int* w, int* h, double* fps, double* dur)
{
    char path[400];
    snprintf(path, sizeof(path), "%s/output.mp4", folder);
    codec[0] = 0; (void)cap;
    return mp4_video_info(path, w, h, fps, codec, dur);
}

void test_default_raw_source(TestResult* r)
{
    char folder[300], codec[16]; int w = 0, h = 0; double fps = 0, dur = 0;
    t_start(r);
    snprintf(folder, sizeof(folder), "%s/raw", FOLDER);
    int rc = run_default(source_synthetic(1280, 720, 30, 45), folder);
    T_ASSERT(r, rc == 0, "gateway_run gave %d (%s)", rc, g_error);
    info_of(folder, codec, sizeof(codec), &w, &h, &fps, &dur);
    T_ASSERT(r, !strncmp(codec, "h264", 4) && w == 1280 && h == 720, "the output is %s %dx%d", codec, w, h);
    T_ASSERT(r, dur > 1.3 && dur < 1.7 && fps > 29 && fps < 31, "duration %.2f s at %.1f fps", dur, fps);
    printf("Defaults.RawSourceBecomesMp4H264: %s\n", g_track);
}

void test_default_file(TestResult* r)
{
    char raw[300], copy[300], big[300], small[300], path[400], codec[16]; int w = 0, h = 0; double fps = 0, dur = 0;
    t_start(r);
    snprintf(raw, sizeof(raw), "%s/src", FOLDER); snprintf(copy, sizeof(copy), "%s/copy", FOLDER);
    snprintf(big, sizeof(big), "%s/big", FOLDER); snprintf(small, sizeof(small), "%s/small", FOLDER);

    // 360p: the file's own settings, without encoding
    T_ASSERT(r, run_default(source_synthetic(640, 360, 24, 24), raw) == 0, "360p source: %s", g_error);
    snprintf(path, sizeof(path), "%s/output.mp4", raw);
    T_ASSERT(r, run_default(source_file_open(path), copy) == 0, "copy: %s", g_error);
    info_of(copy, codec, sizeof(codec), &w, &h, &fps, &dur);
    T_ASSERT(r, w == 640 && h == 360 && fps > 23.5 && fps < 24.5, "the copy is %dx%d at %.2f fps", w, h, fps);
    {
        unsigned char *a = 0, *b = 0; long na = 0, nb = 0; char other[400];
        snprintf(other, sizeof(other), "%s/output.mp4", copy);
        FILE* fa = fopen(path, "rb"); FILE* fb2 = fopen(other, "rb");
        if (fa) { fseek(fa, 0, SEEK_END); na = ftell(fa); fclose(fa); }
        if (fb2) { fseek(fb2, 0, SEEK_END); nb = ftell(fb2); fclose(fb2); }
        (void)a; (void)b;
        T_ASSERT(r, na > 0 && nb > na * 95 / 100 && nb < na * 105 / 100, "a copy should keep the size: %ld and %ld bytes", na, nb);
    }

    // 1440p: reduced to 1080p
    {
        MediaProfile p; GwFeedback fb; GwControl ctl = { 0 }; MediaSource* s = source_synthetic(2560, 1440, 30, 15);
        media_profile_default(&p); p.MaxSide = 0; memset(&fb, 0, sizeof(fb)); fb.Fn = on_event;
        gw_mkdir_p(big);
        int rc = s ? gateway_run(s, &p, big, &fb, &ctl) : -100; if (s) s->Close(s);
        T_ASSERT(r, rc == 0, "1440p source: %s", g_error);
    }
    snprintf(path, sizeof(path), "%s/output.mp4", big);
    info_of(big, codec, sizeof(codec), &w, &h, &fps, &dur);
    T_ASSERT(r, w == 2560 && h == 1440, "the source is %dx%d", w, h);
    T_ASSERT(r, run_default(source_file_open(path), small) == 0, "reduction: %s", g_error);
    info_of(small, codec, sizeof(codec), &w, &h, &fps, &dur);
    T_ASSERT(r, w == 1920 && h == 1080 && !strncmp(codec, "h264", 4), "the reduction is %s %dx%d", codec, w, h);
}

static CamMode h264(int w, int h, double f) { CamMode m; memset(&m, 0, sizeof(m)); m.Codec = MEDIA_CODEC_H264; m.Supported = 1; m.Width = w; m.Height = h; m.Fps = f; return m; }
static CamMode yuy2(int w, int h, double f) { CamMode m = h264(w, h, f); m.Codec = MEDIA_CODEC_NONE; m.Raw = 1; m.PixFmt = GW_PIX_YUYV; return m; }
static CamMode mjpg(int w, int h, double f) { CamMode m = h264(w, h, f); m.Codec = MEDIA_CODEC_NONE; m.Jpeg = 1; return m; }

#define PICK(want, expected, ...) do { CamMode l[] = { __VA_ARGS__ }; int n = (int)(sizeof(l) / sizeof(l[0])), got = camera_select(l, n, want); \
    T_ASSERT(r, got == (expected), "line %d: mode %d chosen, %d expected", __LINE__, got, (expected)); } while (0)

void test_default_camera_choice(TestResult* r)
{
    t_start(r);
    PICK(0, 1, yuy2(3840, 2160, 5), yuy2(1920, 1080, 30));                             // motion before resolution
    PICK(0, 2, yuy2(1920, 1080, 30), mjpg(1920, 1080, 30), h264(1920, 1080, 30));      // H.264 near the target
    PICK(0, 1, yuy2(1920, 1080, 30), h264(1280, 720, 30));                             // 720p still counts as near
    PICK(0, 1, h264(640, 480, 30), yuy2(1920, 1080, 30));                              // small H.264 loses to raw 1080p
    PICK(0, 0, yuy2(1920, 1080, 30), h264(3840, 2160, 30));                            // 4K H.264 is not near
    PICK(0, 2, yuy2(1920, 1080, 5), yuy2(640, 480, 30), mjpg(1920, 1080, 30));         // the common USB webcam
    PICK(0, 0, yuy2(1920, 1080, 30), mjpg(1920, 1080, 30));                            // equal: raw before MJPEG
    PICK(0, 1, yuy2(1920, 1080, 60), yuy2(1920, 1080, 30));
    PICK(0, 0, yuy2(1280, 720, 20), yuy2(160, 120, 30));                               // not absurdly small
    PICK(0, 0, yuy2(1920, 1080, 0), yuy2(640, 480, 30));                               // unknown rate counts as 30
    { CamMode m = h264(1920, 1080, 30); m.Supported = 0; T_ASSERT(r, camera_select(&m, 1, 0) == -1, "an unsupported mode was chosen"); }
    T_ASSERT(r, camera_select(0, 0, 0) == -1, "empty list");
    {   // the rest of the order is what is tried when the device refuses the first
        CamMode l[3]; int o[3]; l[0] = yuy2(640, 480, 30); l[1] = h264(1920, 1080, 30); l[2] = yuy2(1920, 1080, 30);
        T_ASSERT(r, camera_order(l, 3, 0, o) == 3 && o[0] == 1 && o[1] == 2 && o[2] == 0, "order %d %d %d", o[0], o[1], o[2]);
    }
}

void test_default_camera_requested(TestResult* r)
{
    CameraParams w;
    t_start(r);
    memset(&w, 0, sizeof(w)); w.Width = 640; w.Height = 480;
    PICK(&w, 1, h264(1920, 1080, 30), yuy2(640, 480, 30));
    w.Fps = 15;
    PICK(&w, 2, h264(1920, 1080, 30), yuy2(640, 480, 30), yuy2(640, 480, 15));
    memset(&w, 0, sizeof(w)); w.PixFmt = GW_PIX_YUYV;
    PICK(&w, 1, h264(1920, 1080, 30), yuy2(1280, 720, 30));
    memset(&w, 0, sizeof(w)); w.Codec = MEDIA_CODEC_H264;
    PICK(&w, 0, h264(640, 480, 30), yuy2(1920, 1080, 30));
    memset(&w, 0, sizeof(w)); w.Mode = SRC_RAW;
    PICK(&w, 1, h264(1920, 1080, 30), yuy2(1280, 720, 30));
    memset(&w, 0, sizeof(w)); w.Width = 3840; w.Height = 2160;                          // asked for: slow is accepted
    PICK(&w, 1, yuy2(1920, 1080, 30), yuy2(3840, 2160, 5));
}

void test_default_encoder_order(TestResult* r)
{
    t_start(r);
    { int in[4] = { 1, 0, 1, 0 }, o[4]; enc_hw_order(in, 4, o); T_ASSERT(r, o[0] == 1 && o[1] == 3 && o[2] == 0 && o[3] == 2, "order %d %d %d %d", o[0], o[1], o[2], o[3]); }
    { int in[2] = { 0, 0 }, o[2]; enc_hw_order(in, 2, o); T_ASSERT(r, o[0] == 0 && o[1] == 1, "the system's order must stay"); }

    // the real list of this machine: hardware first, then software; tiers never go back
    EncBackendInfo l[8]; int n = media_encoder_list(MEDIA_CODEC_H264, l, 8), last = -1, usable = 0;
    for (int i = 0; i < n && i < 8; i++)
    {
        printf("Defaults.EncoderOrder: %d. %s [%s] %s %s\n", i + 1, l[i].Name, enc_tier_name(l[i].Tier), l[i].Available ? "available" : l[i].Why, l[i].Detail);
        if (!l[i].Available) continue;
        T_ASSERT(r, (int)l[i].Tier >= last, "%s comes after a lower tier", l[i].Name);
        last = (int)l[i].Tier; usable++;
    }
    T_ASSERT(r, usable > 0, "no H.264 encoder");

    // a size no hardware block takes: the next tier answers and the reason is kept
    MediaEncoderParams p; memset(&p, 0, sizeof(p));
    p.Codec = MEDIA_CODEC_H264; p.Width = 32; p.Height = 32; p.Fps = 30; p.BitrateBps = 100000;
    MediaEncoder* e = media_encoder_open(&p);
    T_ASSERT(r, e != 0, "32x32 was not opened by any encoder");
    printf("Defaults.EncoderOrder: 32x32 -> %s; refused: '%s'\n", e->Backend, media_encoder_refused());
    int fell = e->Tier != ENC_TIER_HARDWARE && last >= 0 && l[0].Available && l[0].Tier == ENC_TIER_HARDWARE;
    e->Close(e);
    T_ASSERT(r, !fell || media_encoder_refused()[0], "fell to the next tier without saying why");
}

void test_default_live_settings(TestResult* r)
{
    t_start(r);
    RtvVideoConfig server, ask, out;
    memset(&server, 0, sizeof server); memset(&ask, 0, sizeof ask);

    rtv_tuning_merge(&server, &ask, &out);                       // nothing said anywhere
    rtv_tuning_rates(&out, 3500000);
    T_ASSERT(r, out.Width == 0 && out.Fps == 0, "automatic size and frame rate");
    T_ASSERT(r, out.BitrateStart > 2300000 && out.BitrateStart < 2400000 && out.BitrateMax == 5250000 && out.BitrateMin == 150000,
             "automatic rates: %u / %u / %u", out.BitrateMin, out.BitrateStart, out.BitrateMax);

    server.Width = 1280; server.Height = 720; server.Fps = 30; server.BitrateMax = 2000000;
    ask.Width = 1920; ask.Height = 1080; ask.Fps = 60; ask.BitrateMax = 9000000;
    rtv_tuning_merge(&server, &ask, &out);                       // the server's values are the ceiling
    T_ASSERT(r, out.Width == 1280 && out.Height == 720 && out.Fps == 30 && out.BitrateMax == 2000000,
             "limits: %dx%d@%d %u", out.Width, out.Height, out.Fps, out.BitrateMax);

    ask.Width = 640; ask.Height = 360; ask.Fps = 15; ask.BitrateMax = 100000;
    rtv_tuning_merge(&server, &ask, &out);
    rtv_tuning_rates(&out, 1000000);
    T_ASSERT(r, out.Width == 640 && out.Fps == 15, "a smaller request is used");
    T_ASSERT(r, out.BitrateMin <= out.BitrateStart && out.BitrateStart <= out.BitrateMax, "order: %u / %u / %u", out.BitrateMin, out.BitrateStart, out.BitrateMax);
}

// MJPEG is how USB cameras reach 720p/1080p at 30 fps. On Windows Media Foundation decodes it; on
// Linux it is libyuv over libjpeg-turbo, when the build has it.
void test_default_camera_jpeg(TestResult* r)
{
    t_start(r);
#ifndef HAVE_JPEG
    T_SKIP(r, "this build has no libjpeg");
#else
    static const unsigned char RED[] = {
        0xff,0xd8,0xff,0xe0,0x00,0x10,0x4a,0x46,0x49,0x46,0x00,0x01,0x02,0x00,0x00,0x01,0x00,0x01,0x00,0x00,0xff,0xfe,0x00,0x10,
        0x4c,0x61,0x76,0x63,0x36,0x32,0x2e,0x31,0x39,0x2e,0x31,0x30,0x30,0x00,0xff,0xdb,0x00,0x43,0x00,0x08,0x0a,0x0a,0x0b,0x0a,
        0x0b,0x0d,0x0d,0x0d,0x0d,0x0d,0x0d,0x10,0x0f,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x12,0x12,0x12,0x15,
        0x15,0x15,0x12,0x12,0x12,0x10,0x10,0x12,0x12,0x14,0x14,0x15,0x15,0x17,0x17,0x17,0x15,0x15,0x15,0x15,0x17,0x17,0x19,0x19,
        0x19,0x1e,0x1e,0x1c,0x1c,0x23,0x23,0x24,0x2b,0x2b,0x33,0xff,0xc4,0x00,0x4c,0x00,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x06,0x01,0x01,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x06,0x07,0x10,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x11,
        0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xc0,0x00,0x11,0x08,0x00,0x10,
        0x00,0x10,0x03,0x01,0x22,0x00,0x02,0x11,0x00,0x03,0x11,0x00,0xff,0xda,0x00,0x0c,0x03,0x01,0x00,0x02,0x11,0x03,0x11,0x00,
        0x3f,0x00,0x8b,0x00,0x4d,0x7f,0x7f,0xff,0xd9 };
    unsigned char y[256], u[64], v[64];
    int e = MJPGToI420(RED, sizeof(RED), y, 16, u, 8, v, 8, 16, 16, 16, 16);
    T_ASSERT(r, e == 0, "MJPGToI420 returned %d", e);
    T_ASSERT(r, y[0] > 60 && y[0] < 95 && u[0] > 70 && u[0] < 100 && v[0] > 220, "red came out as %d %d %d", y[0], u[0], v[0]);
    e = MJPGToI420(RED, 20, y, 16, u, 8, v, 8, 16, 16, 16, 16);
    T_ASSERT(r, e != 0, "a cut frame must be refused");
#endif
}
