//  The media work behind media_link: the same messages with the real appserver-media and inside this
//  process. Sources (copy, re-encode, camera), the orders during a session, the way back (record and
//  decode what a browser sends) and the return after the media process falls.
//  Short synthetic files: 3 s, 320x180.

#include "tests.h"
#include "ipc/media_link.h"
#include "media_source.h"
#include "media_codec.h"
#include "codec_loader.h"
#include "sync_gateway.h"
#include "synthetic_source.h"
#include "device_enum.h"
#include "../simulated_camera/test_camera.h"
#include "gw_path.h"
#include "xplatbase.h"
#include "thread_handler.h"
#include "base/wrtc_time.h"
#include "base/wrtc_crc.h"
#include "media/wrtc_sender.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char* t_media_exe(void);              /* test_ipc.c */
void        t_pid_kill(long pid);

#define W 320
#define H 180
#define FPS 24
#define FRAMES 72
#define FOLDER t_tmp("medialink")
#define MAXV 4096

typedef struct Got
{
    xmutex_t lock;
    int      video, audio, images, keys, answers, wants, down, back, lost, bad_time, bad_size, breaks;
    uint32_t crc_video, crc_audio;
    uint64_t bytes;
    MediaVideoHead h[MAXV];
    uint32_t size[MAXV];
    MediaImageHead image;
    int      first_after_back_key;
    MediaStream* feed;                      /* the frames go on to this sink, as if a browser sent them */
} Got;

static void on_video(void* u, const MediaVideoHead* h, const uint8_t* d, uint32_t n)
{
    Got* g = (Got*)u;
    thread_mutex_lock_inline(&g->lock);
    if (g->video && h->PtsUs <= g->h[(g->video - 1) % MAXV].PtsUs) g->bad_time++;
    if (g->back && g->first_after_back_key < 0) g->first_after_back_key = (h->Flags & MEDIA_FRAME_KEY) != 0;
    g->h[g->video % MAXV] = *h;
    g->size[g->video % MAXV] = n;
    g->video++;
    g->keys += (h->Flags & MEDIA_FRAME_KEY) != 0;
    g->answers += (h->Flags & MEDIA_FRAME_ANSWER) != 0;
    g->breaks += (h->Flags & MEDIA_FRAME_BREAK) != 0;
    g->bytes += n;
    g->crc_video = wrtc_crc32c(g->crc_video, d, n);
    MediaStream* feed = g->feed;
    thread_mutex_unlock_inline(&g->lock);
    if (feed) media_link_sink_video(feed, d, n, (uint32_t)(h->PtsUs * 9 / 100), (h->Flags & MEDIA_FRAME_KEY) != 0, 5000000 + h->PtsUs);
}
static void on_audio(void* u, const MediaAudioHead* h, const uint8_t* d, uint32_t n)
{
    Got* g = (Got*)u;
    thread_mutex_lock_inline(&g->lock);
    g->audio++;
    g->crc_audio = wrtc_crc32c(g->crc_audio, d, n);
    MediaStream* feed = g->feed;
    thread_mutex_unlock_inline(&g->lock);
    if (feed) media_link_sink_audio(feed, d, n, (uint32_t)(h->PtsUs * 48 / 1000), 5000000 + h->PtsUs);
}
static void on_image(void* u, const MediaImageHead* h, const uint8_t* d, uint32_t n)
{
    Got* g = (Got*)u;
    (void)d;
    thread_mutex_lock_inline(&g->lock);
    g->images++;
    g->image = *h;
    if (n != (uint32_t)(h->Width * h->Height * 3 / 2)) g->bad_size++;
    thread_mutex_unlock_inline(&g->lock);
}
static void on_wants(void* u) { Got* g = (Got*)u; thread_mutex_lock_inline(&g->lock); g->wants++; thread_mutex_unlock_inline(&g->lock); }
static void on_state(void* u, MediaLinkState st, const char* why)
{
    Got* g = (Got*)u;
    (void)why;
    thread_mutex_lock_inline(&g->lock);
    if (st == MEDIA_LINK_DOWN) { g->down++; g->first_after_back_key = -1; }
    if (st == MEDIA_LINK_BACK) g->back++;
    if (st == MEDIA_LINK_LOST) g->lost++;
    thread_mutex_unlock_inline(&g->lock);
}

static Got* got_new(void)
{
    Got* g = (Got*)calloc(1, sizeof *g);
    if (g) { thread_mutex_init_inline(&g->lock); g->first_after_back_key = -1; }
    return g;
}
static void got_free(Got* g) { if (g) { thread_mutex_destroy_inline(&g->lock); free(g); } }
static MediaStreamEvents events(Got* g) { MediaStreamEvents e = { on_video, on_audio, on_image, on_wants, on_state, g }; return e; }

static int wait_count(Got* g, int* v, int want, int ms)
{
    for (int t = 0; ; t += 5)
    {
        thread_mutex_lock_inline(&g->lock);
        int now = *v;
        thread_mutex_unlock_inline(&g->lock);
        if (now >= want) return 1;
        if (t >= ms) return 0;
        xsleep_ms(5);
    }
}
static MediaVideoHead last(Got* g)
{
    thread_mutex_lock_inline(&g->lock);
    MediaVideoHead h = g->h[(g->video + MAXV - 1) % MAXV];
    thread_mutex_unlock_inline(&g->lock);
    return h;
}
static int wait_state(MediaStream* s, int state, int ms)
{
    MediaSourceStatus st;
    for (int t = 0; t < ms; t += 5, xsleep_ms(5)) { media_link_source_status(s, &st); if (st.State == state) return 1; }
    return 0;
}

/* <FOLDER>/source.mp4: H.264 without B frames and AAC */
static int make_file_of(char* path, size_t cap, int w, int h, int frames)
{
    MediaProfile p;
    GwFeedback fb;
    gw_rmtree(FOLDER);
    gw_mkdir_p(FOLDER);
    MediaSource* src = source_synthetic_aac(w, h, FPS, frames, 128000);
    if (!src) return 0;
    memset(&p, 0, sizeof p);
    memset(&fb, 0, sizeof fb);
    p.Container = CONT_MP4_FILE;
    p.VideoCodec = MEDIA_CODEC_H264;
    p.AudioCodec = MEDIA_CODEC_AAC;
    p.SegmentMs = 1000;
    p.Width = w; p.Height = h; p.BitrateBps = 400000;
    int rc = gateway_run(src, &p, FOLDER, &fb, 0);
    src->Close(src);
    snprintf(path, cap, "%s/output.mp4", FOLDER);
    return rc == 0 && gw_file_exists(path);
}
static int make_file(char* path, size_t cap) { return make_file_of(path, cap, W, H, FRAMES); }

static MediaLink* link_open(int separate)
{
    MediaSupervisorConfig c = media_supervisor_config_default();
    c.ExePath = t_media_exe();
    c.BackoffFirstMs = 100;
    c.TestHooks = 1;
    c.SessionStallMs = 1500;
    MediaLink* l = media_link_create(separate ? &c : NULL);
    if (l && media_link_separate(l) != separate) { media_link_destroy(l); return NULL; }
    return l;
}

static MediaSourceParams file_params(const char* path)
{
    MediaSourceParams p;
    memset(&p, 0, sizeof p);
    snprintf(p.Tag, sizeof p.Tag, "test");
    snprintf(p.Path, sizeof p.Path, "%s", path);
    p.Accel = MEDIA_ACCEL_SOFTWARE;
    p.Audio = 1;
    return p;
}

// ---- MediaLink.SameOutputInBothModes: copy and re-encode, video, audio and images ---------------
void test_link_same_output(TestResult* r)
{
    t_start(r);
    char path[600];
    T_ASSERT(r, make_file(path, sizeof path), "the test file was not made");
    for (int encode = 0; encode < 2; encode++)
    {
        Got* g[2] = { got_new(), got_new() };
        MediaOpened o[2];
        for (int separate = 0; separate < 2; separate++)
        {
            MediaLink* l = link_open(separate);
            T_ASSERT(r, l, "no link (separate %d)", separate);
            MediaSourceParams p = file_params(path);
            p.Mode = encode ? MEDIA_SOURCE_ENCODE : MEDIA_SOURCE_AUTO;
            p.Once = p.Unpaced = 1;
            p.ImageFps = encode ? 6 : 0;
            MediaStreamEvents e = events(g[separate]);
            MediaStream* s = media_link_source_open(l, &p, &e, &o[separate], 20000);
            T_ASSERT(r, s, "did not open: %s", o[separate].Error);
            T_ASSERT(r, wait_state(s, MEDIA_SRC_ENDED, 20000), "the end did not come (%d frames)", g[separate]->video);
            T_ASSERT(r, media_link_close(s, NULL, 5000), "it did not close");
            media_link_destroy(l);
            T_ASSERT(r, o[separate].Work == (encode ? MEDIA_WORK_ENCODE : MEDIA_WORK_COPY) && o[separate].Width == W && o[separate].Height == H
                     && o[separate].Fps == FPS && o[separate].HasAudio && o[separate].Profile > 0,
                     "opened: work %d %dx%d@%d audio %d profile %d", o[separate].Work, o[separate].Width, o[separate].Height, o[separate].Fps, o[separate].HasAudio, o[separate].Profile);
            T_ASSERT(r, g[separate]->video == FRAMES && g[separate]->bad_time == 0, "%d frames of %d, %d out of order", g[separate]->video, FRAMES, g[separate]->bad_time);
            T_ASSERT(r, g[separate]->audio >= 140 && g[separate]->audio <= 155, "%d Opus packets for 3 s", g[separate]->audio);
            T_ASSERT(r, !encode || (g[separate]->images >= 17 && g[separate]->images <= 19 && !g[separate]->bad_size), "%d images at 6 per second in 3 s", g[separate]->images);
        }
        T_ASSERT(r, o[0].Profile == o[1].Profile && !strcmp(o[0].Backend, o[1].Backend), "not the same encoder: %s, %s", o[0].Backend, o[1].Backend);
        T_ASSERT(r, g[0]->crc_video == g[1]->crc_video && g[0]->bytes == g[1]->bytes, "encode %d: the video differs between the modes", encode);
        T_ASSERT(r, g[0]->crc_audio == g[1]->crc_audio && g[0]->audio == g[1]->audio, "encode %d: the audio differs between the modes", encode);
        for (int i = 0; i < FRAMES; i++) T_ASSERT(r, g[0]->h[i].PtsUs == g[1]->h[i].PtsUs && g[0]->h[i].SourceUs == g[1]->h[i].SourceUs, "frame %d: other times", i);
        got_free(g[0]); got_free(g[1]);
    }
    gw_rmtree(FOLDER);
}

// ---- MediaLink.Orders: each one changes the output, and the session time never goes back --------
static void orders(TestResult* r, const char* path, int separate)
{
    MediaLink* l = link_open(separate);
    T_ASSERT(r, l, "no link");
    Got* g = got_new();
    MediaStreamEvents e = events(g);
    MediaOpened o;
    MediaSourceStatus st;
    MediaSourceParams p = file_params("/no/such/file.mp4");
    T_ASSERT(r, !media_link_source_open(l, &p, &e, &o, 20000) && o.Result == MEDIA_OPEN_NOT_FOUND, "a file that does not exist: %d %s", o.Result, o.Error);

    p = file_params(path);
    p.Mode = MEDIA_SOURCE_ENCODE;
    p.Paused = 1;
    p.BitrateMin = 100000; p.BitrateStart = 500000; p.BitrateMax = 1000000;
    MediaStream* s = media_link_source_open(l, &p, &e, &o, 20000);
    T_ASSERT(r, s, "did not open: %s", o.Error);
    xsleep_ms(200);
    T_ASSERT(r, g->video == 0, "%d frames before play", g->video);
    uint64_t t = wrtc_now_us();
    media_link_play(s);
    T_ASSERT(r, wait_count(g, &g->video, 25, 5000), "no frames after play");
    double took = (double)(wrtc_now_us() - t) / 1e6;
    T_ASSERT(r, took > 0.8 && took < 2.0, "25 frames at 24 fps took %.2f s", took);

    /* key frame */
    int before = g->answers;
    T_ASSERT(r, before == 0, "an answer nobody asked for");
    media_link_keyframe(s);
    T_ASSERT(r, wait_count(g, &g->answers, 1, 1000), "the key frame did not come");
    T_ASSERT(r, last(g).Flags & MEDIA_FRAME_KEY || g->keys >= 2, "the answer is not a key frame");

    /* rate: 85% of what the network carries, inside the limits */
    media_link_rate(s, 300000);
    for (int i = 0; i < 300; i++) { media_link_source_status(s, &st); if (st.EncoderBps == 255000) break; xsleep_ms(10); }
    T_ASSERT(r, st.EncoderBps == 255000 && st.RateChanges == 1, "encoder at %u after the network fell to 300000", st.EncoderBps);

    /* pause */
    media_link_pause(s);
    T_ASSERT(r, wait_state(s, MEDIA_SRC_PAUSED, 1000), "it did not pause");
    xsleep_ms(50);
    int n = g->video;
    MediaVideoHead a = last(g);
    xsleep_ms(400);
    T_ASSERT(r, g->video == n, "%d frames during the pause", g->video - n);
    media_link_play(s);
    T_ASSERT(r, wait_count(g, &g->video, n + 1, 1000), "it did not go on");
    int64_t jump = g->h[n].PtsUs - a.PtsUs;
    T_ASSERT(r, jump > 0 && jump < 200000, "the pause left a hole of %lld us in the session time", (long long)jump);
    T_ASSERT(r, g->h[n].CaptureUs - a.CaptureUs > 380000, "the clock did not move with the pause");

    /* seek */
    n = g->breaks;
    media_link_seek(s, 2000000);
    T_ASSERT(r, wait_count(g, &g->breaks, n + 1, 2000), "nothing after the seek");
    int at = -1;
    for (int i = g->video - 1; i >= 0; i--) if (g->h[i].Flags & MEDIA_FRAME_BREAK) { at = i; break; }
    T_ASSERT(r, at > 0 && g->h[at].SourceUs >= 1990000 && g->h[at].SourceUs < 2050000, "went to %lld instead of 2000000", at >= 0 ? (long long)g->h[at].SourceUs : -1);
    jump = g->h[at].PtsUs - g->h[at - 1].PtsUs;
    T_ASSERT(r, jump > 0 && jump < 500000, "the seek moved the session time by %lld us", (long long)jump);

    /* size */
    n = g->breaks;
    media_link_resize(s, 160, 90);
    T_ASSERT(r, wait_count(g, &g->breaks, n + 1, 2000), "nothing after the new size");
    a = last(g);
    T_ASSERT(r, a.Width == 160 && a.Height == 90, "%dx%d after asking for 160x90", a.Width, a.Height);

    /* images, and the loop of the file */
    media_link_images(s, 10);
    T_ASSERT(r, wait_count(g, &g->images, 3, 2000) && g->image.Width == 160, "no images of the new size");
    media_link_images(s, 0);
    for (int i = 0; i < 400 && last(g).Epoch == 0; i++) xsleep_ms(10);
    T_ASSERT(r, last(g).Epoch == 1, "the file did not start over");
    n = g->video;
    T_ASSERT(r, wait_count(g, &g->video, n + 5, 1000) && g->bad_time == 0, "%d frames out of order", g->bad_time);
    T_ASSERT(r, media_link_close(s, NULL, 3000), "it did not close");
    n = g->video;
    xsleep_ms(100);
    T_ASSERT(r, g->video == n, "frames after closing");

    /* a copy that has to become a re-encoding */
    memset(&g->video, 0, sizeof g->video);
    p = file_params(path);
    s = media_link_source_open(l, &p, &e, &o, 20000);
    T_ASSERT(r, s && o.Work == MEDIA_WORK_COPY, "work %d: %s", s ? o.Work : -1, o.Error);
    T_ASSERT(r, wait_count(g, &g->video, 12, 3000), "no frames");
    n = g->breaks;
    media_link_resize(s, 160, 90);
    T_ASSERT(r, wait_count(g, &g->breaks, n + 1, 2000), "nothing after the new size");
    n = g->video;
    T_ASSERT(r, wait_count(g, &g->video, n + 5, 1000) && g->bad_time == 0, "%d frames out of order", g->bad_time);
    media_link_source_status(s, &st);
    T_ASSERT(r, st.Work == MEDIA_WORK_ENCODE && last(g).Width == 160 && last(g).SourceUs < 1500000, "work %d, width %d, position %lld", st.Work, last(g).Width, (long long)last(g).SourceUs);
    T_ASSERT(r, media_link_close(s, NULL, 3000), "it did not close");
    media_link_destroy(l);
    got_free(g);
}

void test_link_orders(TestResult* r)
{
    t_start(r);
    char path[600];
    T_ASSERT(r, make_file(path, sizeof path), "the test file was not made");
    orders(r, path, 1);
    if (r->ok) orders(r, path, 0);
    gw_rmtree(FOLDER);
}

// ---- MediaLink.RecordsAndDecodes: the way back --------------------------------------------------
void test_link_sink(TestResult* r)
{
    t_start(r);
    char path[600], rec[600], out[700];
    T_ASSERT(r, make_file(path, sizeof path), "the test file was not made");
    for (int separate = 0; separate < 2; separate++)
    {
        MediaLink* l = link_open(separate);
        T_ASSERT(r, l, "no link");
        Got* g = got_new(), * back = got_new();
        MediaStreamEvents e = events(g), eb = events(back);
        MediaSinkParams k;
        MediaOpened o;
        memset(&k, 0, sizeof k);
        snprintf(rec, sizeof rec, "%s/rec%d", FOLDER, separate);
        snprintf(k.Folder, sizeof k.Folder, "%s", rec);
        k.AudioChannels = 2;
        k.ImageFps = 8;
        MediaStream* sink = media_link_sink_open(l, &k, &eb, &o, 20000);
        T_ASSERT(r, sink, "the recording did not open: %s", o.Error);
        T_ASSERT(r, !media_link_sink_open(l, &k, &eb, &o, 5000) && o.Result == MEDIA_OPEN_EXISTS, "the same folder twice: %d %s", o.Result, o.Error);
        g->feed = sink;
        MediaSourceParams p = file_params(path);
        p.Once = p.Unpaced = 1;
        MediaStream* s = media_link_source_open(l, &p, &e, &o, 20000);
        T_ASSERT(r, s && wait_state(s, MEDIA_SRC_ENDED, 20000), "the frames did not come: %s", o.Error);
        media_link_close(s, NULL, 5000);
        MediaSinkStatus st;
        wait_count(back, &back->images, 23, 5000);       /* none comes after closing */
        T_ASSERT(r, media_link_close(sink, &st, 10000), "the recording did not close");
        T_ASSERT(r, st.Published && st.Recording.ct.recorded == FRAMES && st.Dropped == 0, "published %d, %lld of %d frames, %lld lost",
                 st.Published, st.Recording.ct.recorded, FRAMES, st.Dropped);
        T_ASSERT(r, st.Recording.ct.audio_recorded > 130, "%lld audio packets recorded", st.Recording.ct.audio_recorded);
        T_ASSERT(r, back->images >= 23 && back->images <= 25 && !back->bad_size && back->image.Width == W, "%d images at 8 per second in 3 s (%lld decoding errors, %lld dropped)", back->images, st.DecodeErrors, st.ImagesDropped);
        snprintf(out, sizeof out, "%s/source.mp4", rec);
        MediaSource* f = source_file_open(out);
        T_ASSERT(r, f, "the recording does not open");
        int n = 0;
        GwPacket pk;
        for (memset(&pk, 0, sizeof pk); f->Read(f, &pk) == 1; memset(&pk, 0, sizeof pk)) n += pk.Stream == 0;
        f->Close(f);
        T_ASSERT(r, n == FRAMES, "%d frames in the recording", n);
        media_link_destroy(l);
        got_free(g); got_free(back);
    }
    gw_rmtree(FOLDER);
}

// ---- MediaLink.ReopensAfterFall: the process is killed; the sources go on by themselves ----------
void test_link_reopens(TestResult* r)
{
    t_start(r);
    char path[600];
    T_ASSERT(r, make_file(path, sizeof path), "the test file was not made");
    MediaLink* l = link_open(1);
    T_ASSERT(r, l, "no link");
    Got* g[3] = { got_new(), got_new(), got_new() };
    MediaStream* s[3];
    MediaOpened o;
    for (int i = 0; i < 2; i++)
    {
        MediaStreamEvents e = events(g[i]);
        MediaSourceParams p = file_params(path);
        p.Mode = i ? MEDIA_SOURCE_ENCODE : MEDIA_SOURCE_AUTO;
        T_ASSERT(r, (s[i] = media_link_source_open(l, &p, &e, &o, 20000)) != NULL, "did not open: %s", o.Error);
    }
    MediaSinkParams k;
    memset(&k, 0, sizeof k);
    snprintf(k.Folder, sizeof k.Folder, "%s/cut", FOLDER);
    MediaStreamEvents e = events(g[2]);
    T_ASSERT(r, (s[2] = media_link_sink_open(l, &k, &e, &o, 5000)) != NULL, "the recording did not open: %s", o.Error);
    media_link_resize(s[1], 160, 90);
    T_ASSERT(r, wait_count(g[0], &g[0]->video, 20, 5000) && wait_count(g[1], &g[1]->video, 20, 5000), "no frames");

    MediaSupervisorInfo f;
    media_link_info(l, &f);
    uint64_t t = wrtc_now_us();
    t_pid_kill(f.Pid);
    for (int i = 0; i < 2; i++) T_ASSERT(r, wait_count(g[i], &g[i]->down, 1, 3000), "source %d was not told", i);
    T_ASSERT(r, wait_count(g[2], &g[2]->down, 1, 3000), "the recording was not told");
    MediaVideoHead a[2] = { last(g[0]), last(g[1]) };
    int n[2] = { g[0]->video, g[1]->video };
    for (int i = 0; i < 2; i++)
    {
        T_ASSERT(r, wait_count(g[i], &g[i]->back, 1, 20000) && wait_count(g[i], &g[i]->video, n[i] + 10, 5000), "source %d did not come back", i);
        MediaVideoHead b = g[i]->h[n[i]];
        T_ASSERT(r, g[i]->first_after_back_key == 1, "source %d came back without a key frame", i);
        T_ASSERT(r, g[i]->bad_time == 0 && b.CaptureUs > a[i].CaptureUs, "source %d: the time went back", i);
        /* the session time advanced as much as the clock: the RTP times go on from it */
        int64_t off = (b.PtsUs - a[i].PtsUs) - (b.CaptureUs - a[i].CaptureUs);
        T_ASSERT(r, off > -2000000 && off <= 0, "source %d: session and clock apart by %lld us", i, (long long)off);
        /* the copy starts at a key frame, up to one GOP before; the re-encoding, at the point itself */
        int64_t moved = b.SourceUs - a[i].SourceUs;
        T_ASSERT(r, b.Epoch == a[i].Epoch && (i ? moved >= 0 && moved < 100000 : moved <= 42000 && moved > -2100000), "source %d: the file moved %lld us", i, (long long)moved);
        T_ASSERT(r, g[i]->down == 1 && g[i]->lost == 0, "source %d: down %d lost %d", i, g[i]->down, g[i]->lost);
    }
    T_ASSERT(r, wait_count(g[2], &g[2]->back, 1, 3000) && g[2]->lost == 0, "the recording did not come back");
    T_ASSERT(r, last(g[1]).Width == 160, "the size asked for was forgotten: %d", last(g[1]).Width);
    T_ASSERT(r, (wrtc_now_us() - t) < 6000000u, "it took %.1f s", (double)(wrtc_now_us() - t) / 1e6);
    for (int i = 0; i < 3; i++) media_link_close(s[i], NULL, 3000);
    media_link_destroy(l);
    for (int i = 0; i < 3; i++) got_free(g[i]);
    gw_rmtree(FOLDER);
}

// ---- MediaLink.NothingLeft: the process lives for months; each stream gives back what it took ----
static int64_t live_blocks(MediaLink* l)
{
    MediaSupervisorInfo f;
    xsleep_ms(500);                             /* several answers (each 100 ms) after the last closing */
    media_link_info(l, &f);
    return f.LiveBlocks;
}

void test_link_nothing_left(TestResult* r)
{
    t_start(r);
    char path[600];
    T_ASSERT(r, make_file(path, sizeof path), "the test file was not made");
    MediaSupervisorConfig c = media_supervisor_config_default();
    c.ExePath = t_media_exe();
    c.HeartbeatMs = 100;
    MediaLink* l = media_link_create(&c);
    T_ASSERT(r, l && media_link_separate(l), "no media process");
    int64_t before = 0;
    for (int i = 0; i < 12; i++)
    {
        if (i == 4) before = live_blocks(l);    /* what is created once is created by then */
        Got* g = got_new();
        MediaStreamEvents e = events(g);
        MediaOpened o;
        MediaSinkParams k;
        memset(&k, 0, sizeof k);
        snprintf(k.Folder, sizeof k.Folder, "%s/leak%d", FOLDER, i);
        k.AudioChannels = 2;
        k.ImageFps = 5;
        MediaStream* sink = media_link_sink_open(l, &k, &e, &o, 20000);
        g->feed = sink;
        MediaSourceParams p = file_params(path);
        p.Mode = i & 1 ? MEDIA_SOURCE_ENCODE : MEDIA_SOURCE_AUTO;
        p.Once = p.Unpaced = 1;
        MediaStream* s = media_link_source_open(l, &p, &e, &o, 20000);
        T_ASSERT(r, s && sink && wait_state(s, MEDIA_SRC_ENDED, 20000), "round %d: %s", i, o.Error);
        T_ASSERT(r, media_link_close(s, NULL, 5000) && media_link_close(sink, NULL, 5000), "round %d did not close", i);
        got_free(g);
    }
    int64_t after = live_blocks(l);
    media_link_destroy(l);
    gw_rmtree(FOLDER);
    /* static xplatbase: each codec module has its own pool, and what one takes and the other gives back
     * makes this count go down; it says nothing then (the shared one, as on Windows, does) */
    if (after < before - 8) T_SKIP(r, "static xplatbase: the count goes down (%lld in 8 rounds)", (long long)(after - before));
    /* a thread that just ended may still hold a block or two; 8 rounds that leaked would be 8 or more */
    T_ASSERT(r, after - before < 8, "%lld blocks more after 8 rounds", (long long)(after - before));
}

// ---- MediaLink.Camera: simulated; raw is encoded, and one with H.264 is sent on -----------------
static void camera_env(const char* kind)
{
#ifdef _WIN32
    _putenv_s("APPSERVERTESTER_CAMERA", kind);
#else
    setenv("APPSERVERTESTER_CAMERA", kind, 1);
#endif
}

void test_link_camera(TestResult* r)
{
    t_start(r);
    static const char* kind[2] = { "raw", "h264" };
    for (int i = 0; i < 4; i++)
    {
        int separate = i / 2, h264 = i % 2;
        if (separate) camera_env(kind[h264]); else test_camera_install(kind[h264]);
        MediaLink* l = link_open(separate);
        Got* g = got_new();
        MediaStreamEvents e = events(g);
        MediaOpened o;
        MediaSourceParams p;
        memset(&p, 0, sizeof p);
        p.Camera = 1;
        p.ForwardH264 = 1;
        p.Accel = MEDIA_ACCEL_SOFTWARE;
        MediaStream* s = l ? media_link_source_open(l, &p, &e, &o, 20000) : NULL;
        int opened = s != NULL, frames = opened && wait_count(g, &g->video, 20, 6000), images = 1, work = o.Work, after = work;
        if (frames && h264)
        {
            media_link_images(s, 5);            /* it has to decode now */
            images = wait_count(g, &g->images, 2, 6000);
            MediaSourceStatus st;
            media_link_source_status(s, &st);
            after = st.Work;
            int n = g->video;
            images = images && wait_count(g, &g->video, n + 5, 3000);
        }
        int closed = opened && media_link_close(s, NULL, 5000);
        media_link_destroy(l);
        camera_env("");
        source_camera_set_test(NULL, NULL);
        device_enum_set_test(NULL, NULL);
        T_ASSERT(r, opened, "case %d: did not open: %s", i, o.Error);
        T_ASSERT(r, frames && g->bad_time == 0 && o.Width == 1280 && o.Height == 720, "case %d: %d frames, %d out of order, %dx%d", i, g->video, g->bad_time, o.Width, o.Height);
        T_ASSERT(r, work == (h264 ? MEDIA_WORK_FORWARD : MEDIA_WORK_ENCODE), "case %d: work %d", i, work);
        T_ASSERT(r, !h264 || (images && after == MEDIA_WORK_ENCODE), "case %d: the images did not come (work %d)", i, after);
        T_ASSERT(r, closed, "case %d: it did not close", i);
        got_free(g);
    }
}

// ---- MediaLink.StuckSource: one source stops for good; the others do not notice ------------------
void test_link_stuck(TestResult* r)
{
    t_start(r);
    char path[600];
    T_ASSERT(r, make_file(path, sizeof path), "the test file was not made");
    MediaLink* l = link_open(1);
    T_ASSERT(r, l, "no link");
    Got* g[2] = { got_new(), got_new() };
    MediaStream* s[2];
    MediaOpened o;
    for (int i = 0; i < 2; i++)
    {
        MediaStreamEvents e = events(g[i]);
        MediaSourceParams p = file_params(path);
        T_ASSERT(r, (s[i] = media_link_source_open(l, &p, &e, &o, 20000)) != NULL, "did not open: %s", o.Error);
    }
    T_ASSERT(r, wait_count(g[0], &g[0]->video, 10, 5000) && wait_count(g[1], &g[1]->video, 10, 5000), "no frames");
    MediaSupervisorInfo a, b;
    media_link_info(l, &a);

    /* alone: the newest one, opened again in the same process */
    media_link_fault(l, "stall");
    T_ASSERT(r, wait_count(g[1], &g[1]->back, 1, 6000), "the stuck source did not come back (told %d times)", g[1]->down);
    int n = g[1]->video;
    T_ASSERT(r, wait_count(g[1], &g[1]->video, n + 10, 3000) && g[1]->first_after_back_key == 1 && g[1]->bad_time == 0,
             "after coming back: %d frames, key %d, %d out of order", g[1]->video - n, g[1]->first_after_back_key, g[1]->bad_time);
    media_link_info(l, &b);
    T_ASSERT(r, a.Pid == b.Pid && g[0]->down == 0, "the other source was disturbed (process %ld -> %ld)", a.Pid, b.Pid);

    /* the opening does not answer either: the process is restarted and both come back */
    media_link_fault(l, "stall-all");
    T_ASSERT(r, wait_count(g[1], &g[1]->back, 2, 15000) && wait_count(g[0], &g[0]->back, 1, 5000), "not back after the restart (%d, %d)", g[0]->back, g[1]->back);
    media_link_info(l, &b);
    T_ASSERT(r, a.Pid != b.Pid && b.Failures == 1 && strstr(b.LastCause, "could not be opened again"), "process %ld -> %ld, cause: %s", a.Pid, b.Pid, b.LastCause);
    n = g[1]->video;
    T_ASSERT(r, wait_count(g[1], &g[1]->video, n + 10, 3000) && g[1]->lost == 0, "no frames after the restart");
    MediaSourceStatus st;
    media_link_source_status(s[1], &st);
    T_ASSERT(r, st.Frames + 60 >= g[1]->video, "the counters started again: %lld of %d frames", st.Frames, g[1]->video);
    for (int i = 0; i < 2; i++) T_ASSERT(r, media_link_close(s[i], NULL, 5000), "source %d did not close", i);
    media_link_destroy(l);
    for (int i = 0; i < 2; i++) got_free(g[i]);
    gw_rmtree(FOLDER);
}

// ---- Rtp.ContinuityAcrossRestart: what a browser receives while the media process is replaced ----
typedef struct Rtp { WrtcSender* s; WrtcPacer* p; int packets, bad_seq, bad_ssrc, back_ts, frames, last_key; uint16_t seq; uint32_t ts, gap; } Rtp;

static void rtp_video(void* u, const MediaVideoHead* h, const uint8_t* d, uint32_t n)
{
    Rtp* t = (Rtp*)u;
    uint8_t b[1600];
    int cls, k;
    uint64_t now = wrtc_now_us();
    wrtc_sender_frame(t->s, t->p, d, n, WRTC_INPUT_ANNEX_B, (uint64_t)h->CaptureUs, now);
    for (int i = 0; i < 3000 && (k = wrtc_pacer_next(t->p, now + (uint64_t)i * 1000, b, sizeof b, &cls)) >= 0; i++)
    {
        if (k < 12) continue;
        uint16_t seq = (uint16_t)(b[2] << 8 | b[3]);
        uint32_t ts = (uint32_t)b[4] << 24 | (uint32_t)b[5] << 16 | (uint32_t)b[6] << 8 | b[7], ssrc = (uint32_t)b[8] << 24 | (uint32_t)b[9] << 16 | (uint32_t)b[10] << 8 | b[11];
        if (t->packets && seq != (uint16_t)(t->seq + 1)) t->bad_seq++;
        if (t->packets && (int32_t)(ts - t->ts) < 0) t->back_ts++;
        if (t->packets && ts - t->ts > t->gap && (int32_t)(ts - t->ts) > 0) { t->gap = ts - t->ts; t->last_key = (h->Flags & MEDIA_FRAME_KEY) != 0; }
        if (ssrc != 0x1234) t->bad_ssrc++;
        t->seq = seq; t->ts = ts; t->packets++;
    }
    t->frames++;
}

void test_rtp_continuity(TestResult* r)
{
    t_start(r);
    char path[600];
    T_ASSERT(r, make_file(path, sizeof path), "the test file was not made");
    for (int mode = 0; mode < 2; mode++)
    {
        MediaLink* l = link_open(1);
        T_ASSERT(r, l, "no link");
        Rtp t;
        memset(&t, 0, sizeof t);
        WrtcSenderConfig c;
        memset(&c, 0, sizeof c);
        c.format = WRTC_FMT_H264; c.ssrc = 0x1234; c.pt = 96;
        c.seq_ts_fixed = 1; c.seq_initial = 65500; c.ts_initial = 0xFFFF0000u;      /* both wrap around during the test */
        t.s = wrtc_sender_create(&c, wrtc_now_us());
        t.p = wrtc_pacer_create(NULL);
        MediaStreamEvents e;
        memset(&e, 0, sizeof e);
        e.OnVideo = rtp_video;
        e.User = &t;
        MediaSourceParams p = file_params(path);
        p.Mode = mode ? MEDIA_SOURCE_ENCODE : MEDIA_SOURCE_AUTO;
        MediaOpened o;
        MediaStream* s = media_link_source_open(l, &p, &e, &o, 20000);
        T_ASSERT(r, s, "did not open: %s", o.Error);
        for (int i = 0; i < 1000 && t.frames < 20; i++) xsleep_ms(5);
        MediaSupervisorInfo f;
        media_link_info(l, &f);
        int before = t.frames;
        uint64_t t0 = wrtc_now_us();
        t_pid_kill(f.Pid);
        for (int i = 0; i < 3000 && t.frames < before + 30; i++) xsleep_ms(5);
        double took = (double)(wrtc_now_us() - t0) / 1e6;
        media_link_close(s, NULL, 5000);
        media_link_destroy(l);
        wrtc_sender_destroy(t.s);
        wrtc_pacer_destroy(t.p);
        T_ASSERT(r, before >= 20 && t.frames >= before + 30, "mode %d: %d frames before, %d after", mode, before, t.frames - before);
        T_ASSERT(r, !t.bad_seq && !t.bad_ssrc && !t.back_ts, "mode %d: %d numbering gaps, %d other SSRC, %d timestamps going back", mode, t.bad_seq, t.bad_ssrc, t.back_ts);
        /* the largest step of the timestamp is the interruption itself: as long as it lasted, ended by a key frame */
        T_ASSERT(r, t.last_key && t.gap > 9000 && (double)t.gap / 90000.0 < took, "mode %d: step of %.2f s in %.2f s, key %d", mode, (double)t.gap / 90000.0, took, t.last_key);
    }
    gw_rmtree(FOLDER);
}

// ---- MediaLink.RecordingContinues: the process is killed during a recording ---------------------
/* frames of an MP4 and how many samples of audio; -1 = it does not open */
static int count_frames(const char* path, int* audio)
{
    MediaSource* f = gw_file_exists(path) ? source_file_open(path) : NULL;
    int n = 0;
    *audio = 0;
    if (!f) return -1;
    GwPacket pk;
    for (memset(&pk, 0, sizeof pk); f->Read(f, &pk) == 1; memset(&pk, 0, sizeof pk)) { if (pk.Stream == 0) n++; else (*audio)++; }
    f->Close(f);
    return n;
}

static int text_of(const char* path, char* out, size_t cap)
{
    FILE* f = gw_fopen_rb(path);
    size_t n = f ? fread(out, 1, cap - 1, f) : 0;
    if (f) fclose(f);
    out[n] = 0;
    return n > 0;
}

void test_link_recording_continues(TestResult* r)
{
    t_start(r);
    char path[600], rec[600], a[800], b[800], text[4096];
    T_ASSERT(r, make_file(path, sizeof path), "the test file was not made");
    /* one file; in parts; HLS; and one closed while there is no process */
    for (int i = 0; i < 4; i++)
    {
        MediaLink* from = link_open(0), * l = link_open(1);
        T_ASSERT(r, from && l, "no link");
        Got* g = got_new(), * back = got_new();
        MediaStreamEvents e = events(g), eb = events(back);
        MediaSinkParams k;
        MediaOpened o;
        memset(&k, 0, sizeof k);
        snprintf(rec, sizeof rec, "%s/cut%d", FOLDER, i);
        snprintf(k.Folder, sizeof k.Folder, "%s", rec);
        k.AudioChannels = 2;
        k.PartMs = i == 1 ? 60000 : 0;
        k.Format = i == 2 ? FRAG_RECORD_HLS : FRAG_RECORD_MP4;
        k.SegmentMs = 500;
        MediaStream* sink = media_link_sink_open(l, &k, &eb, &o, 20000);
        T_ASSERT(r, sink, "case %d: the recording did not open: %s", i, o.Error);
        g->feed = sink;
        MediaSourceParams p = file_params(path);
        MediaStream* s = media_link_source_open(from, &p, &e, &o, 20000);
        T_ASSERT(r, s && wait_count(g, &g->video, 90, 10000), "case %d: the frames did not come", i);     /* 3.7 s */
        MediaSupervisorInfo f;
        media_link_info(l, &f);
        int before = g->video, whole = 1;
        t_pid_kill(f.Pid);
        if (i < 3)
        {
            T_ASSERT(r, wait_count(back, &back->back, 1, 8000) && back->down == 1 && !back->lost, "case %d: not back (told %d, lost %d)", i, back->down, back->lost);
            int n = g->video;
            whole = wait_count(g, &g->video, n + 90, 10000);
        }
        else T_ASSERT(r, wait_count(back, &back->down, 1, 5000), "case %d: the fall was not told", i);
        media_link_close(s, NULL, 5000);
        MediaSinkStatus st;
        uint64_t t0 = wrtc_now_us();
        media_link_leave(sink);
        int early = i == 3 && media_link_left(sink);
        int closed = media_link_close(sink, &st, 15000);
        double took = (double)(wrtc_now_us() - t0) / 1e6;
        media_link_destroy(l);
        media_link_destroy(from);
        T_ASSERT(r, whole && closed && !early && st.Published && st.Falls == 1 && st.Recovered == 1, "case %d: closed %d (early %d) in %.1f s, published %d, falls %d, recovered %d",
                 i, closed, early, took, st.Published, st.Falls, st.Recovered);
        snprintf(a, sizeof a, i == 1 ? "%s/parte-0001/source.mp4" : i == 2 ? "%s/hls/master.m3u8" : "%s/source.mp4", rec);
        snprintf(b, sizeof b, i == 1 ? "%s/parte-0002/source.mp4" : i == 2 ? "%s-parte-0002/hls/master.m3u8" : "%s-parte-0002/source.mp4", rec);
        int audio[2] = { 0, 0 };
        if (i == 2)
        {
            T_ASSERT(r, gw_file_exists(a) && gw_file_exists(b), "HLS: master playlists %d %d", gw_file_exists(a), gw_file_exists(b));
            snprintf(a, sizeof a, "%s/hls/video.m3u8", rec);
            T_ASSERT(r, text_of(a, text, sizeof text) && strstr(text, "video-1.m4s\n") && strstr(text, "#EXT-X-ENDLIST"), "HLS: the playlist of the first part: %s", text);
            snprintf(a, sizeof a, "%s/hls/audio.m3u8", rec);
            T_ASSERT(r, text_of(a, text, sizeof text) && strstr(text, "audio-0.m4s\n") && strstr(text, "#EXT-X-ENDLIST"), "HLS: the audio of the first part: %s", text);
        }
        else
        {
            int n1 = count_frames(a, &audio[0]), n2 = i == 3 ? 0 : count_frames(b, &audio[1]);
            /* up to the last frame that got there; the first part loses nothing but what was on its way */
            T_ASSERT(r, n1 >= before - 6 && n1 == st.RecoveredFrames && audio[0] > 120, "case %d: %d frames and %d of audio in the first part, of %d", i, n1, audio[0], before);
            T_ASSERT(r, i == 3 || (n2 >= 50 && audio[1] > 80), "case %d: %d frames and %d of audio in the second part", i, n2, audio[1]);
            T_ASSERT(r, i != 3 || !gw_dir_exists(b), "a part was opened just to close it");
        }
        if (i == 1)
        {
            long long s1, d1, q1, s2, d2, q2;
            snprintf(a, sizeof a, "%s/partes.txt", rec);
            char* l1, * l2;
            T_ASSERT(r, text_of(a, text, sizeof text) && (l1 = strstr(text, "parte-0001 ")) != NULL && (l2 = strstr(text, "parte-0002 ")) != NULL
                     && sscanf(l1, "parte-0001 %lld %lld %lld", &s1, &d1, &q1) == 3 && sscanf(l2, "parte-0002 %lld %lld %lld", &s2, &d2, &q2) == 3, "partes.txt: %s", text);
            T_ASSERT(r, s1 == 0 && s2 >= d1 && s2 < d1 + 6000, "the second part at %lld ms, after %lld ms", s2, d1);
            T_ASSERT(r, !strstr(text, "# open"), "partes.txt has an open part: %s", text);
        }
        snprintf(a, sizeof a, "%s/output.mp4.journal", rec);
        T_ASSERT(r, !gw_file_exists(a), "the journal stayed");
        got_free(g); got_free(back);
    }
    gw_rmtree(FOLDER);
}

// ---- Prepare.*: DASH/HLS, reading a file and the devices through the link (phase 5 of the plan) ----

typedef struct Heard
{
    MediaLink* link;
    int  kill_at_start, cancel_at_start;    /* on the first event */
    int  start, tracks, done, error, cancelled, warnings;
    char message[300], url[300], id[80];
} Heard;

static void on_prepare(void* u, const FragRun* run, const GwEvent* ev)
{
    Heard* h = (Heard*)u;
    if (ev->Kind == GW_EV_START)
    {
        h->start++;
        if (h->kill_at_start)
        {
            MediaSupervisorInfo f;
            media_link_info(h->link, &f);
            h->kill_at_start = 0;
            t_pid_kill(f.Pid);
        }
        if (h->cancel_at_start) frag_session_cancel(h->id);
    }
    if (ev->Kind == GW_EV_TRACK_START) h->tracks++;
    if (ev->Kind == GW_EV_DONE) { h->done++; snprintf(h->url, sizeof h->url, "%s", run->Url); }
    if (ev->Kind == GW_EV_CANCELLED) h->cancelled++;
    if (ev->Kind == GW_EV_WARNING) h->warnings++;
    if (ev->Kind == GW_EV_ERROR) { h->error++; snprintf(h->message, sizeof h->message, "%s", ev->Message); }
}

static int run_by_link(void* user, const char* id, const FragWork* w, FragWorkInfoFn info, void* iu, const GwFeedback* fb, GwControl* ctl, FragWorkMemory* mem)
{
    return media_link_prepare((MediaLink*)user, id, w, info, iu, fb, ctl, 2, mem);
}

static void hooks_on(void)
{
#ifdef _WIN32
    _putenv_s("APPSERVER_TEST_HOOKS", "1");
#else
    setenv("APPSERVER_TEST_HOOKS", "1", 1);
#endif
}

/* 'to' = the file at 'from', with the trap (media_job_task.c) in a box of its own at the end; when = NULL: without */
static int copy_with(const char* from, const char* to, const char* when)
{
    FILE* a = fopen(from, "rb"), * b = fopen(to, "wb");
    char buf[8192];
    size_t n;
    int ok = a && b;
    while (ok && (n = fread(buf, 1, sizeof buf, a)) > 0) ok = fwrite(buf, 1, n, b) == n;
    if (ok && when)
    {
        uint8_t box[108] = { 0, 0, 0, 108, 'f', 'r', 'e', 'e' };
        char t[48];
        int k = snprintf(t, sizeof t, "appserver-test-crash-%s", when);
        memcpy(box + sizeof box - k, t, (size_t)k);
        ok = fwrite(box, 1, sizeof box, b) == sizeof box;
    }
    if (a) fclose(a);
    if (b) ok &= fclose(b) == 0;
    return ok;
}

static int new_session(char* id, size_t cap, const char* file, const char* when)
{
    char to[900];
    return frag_session_create("prepare", id, cap) && frag_session_source_path(id, to, sizeof to) && copy_with(file, to, when);
}

static int in_session(const char* id, const char* name)
{
    char dir[768], p[900];
    frag_session_dir(id, dir, sizeof dir);
    snprintf(p, sizeof p, "%s/%s", dir, name);
    return gw_file_exists(p);
}

static int session_says(const char* id, const char* what)
{
    char dir[768], p[900], text[8192];
    frag_session_dir(id, dir, sizeof dir);
    snprintf(p, sizeof p, "%s/session.json", dir);
    FILE* f = fopen(p, "rb");
    size_t n = f ? fread(text, 1, sizeof text - 1, f) : 0;
    if (f) fclose(f);
    text[n] = 0;
    return strstr(text, what) != NULL;
}

/* the same preparation in both modes; and with the process killed in the middle */
void test_prepare_starts_over(TestResult* r)
{
    t_start(r);
    char path[600], root[600], id[80];
    T_ASSERT(r, make_file(path, sizeof path), "the test file was not made");
    snprintf(root, sizeof root, "%s/lib", FOLDER);
    T_ASSERT(r, frag_session_init(root) == 1, "no library");
    int tracks = 0;
    for (int i = 0; i < 5; i++)
    {
        /* one process; two; and the process killed at the start: HLS, DASH and one file */
        MediaLink* l = link_open(i > 0);
        T_ASSERT(r, l && new_session(id, sizeof id, path, NULL), "case %d: no link or no session", i);
        frag_set_runner(run_by_link, l);
        Heard h = { l, i > 1 };
        int rc = i < 3 ? frag_process_hls(id, on_prepare, &h) : i == 3 ? frag_process_dash(id, 0, on_prepare, &h) : frag_process_file(id, "vp9", on_prepare, &h);
        frag_set_runner(NULL, NULL);
        MediaSupervisorInfo f;
        media_link_info(l, &f);
        media_link_destroy(l);
        if (!i) tracks = h.tracks;
        T_ASSERT(r, rc == 0 && h.done == 1 && !h.error, "case %d: rc %d, done %d, error %d %s", i, rc, h.done, h.error, h.message);
        T_ASSERT(r, h.start == 1 && (i > 2 || (h.tracks == tracks && tracks > 0)), "case %d: the page was told %d starts and %d tracks of %d", i, h.start, h.tracks, tracks);
        T_ASSERT(r, i < 2 ? !f.Failures && !h.warnings : f.Failures == 1 && h.warnings == 1, "case %d: %d falls, %d warnings", i, f.Failures, h.warnings);
        const char* out = strrchr(h.url, '/');
        T_ASSERT(r, out && in_session(id, out + 1) && session_says(id, "\"done\""), "case %d: %s is missing, or the session does not say done", i, h.url);
    }
    frag_session_init("");
    gw_rmtree(FOLDER);
}

void test_prepare_crash_limit(TestResult* r)
{
    t_start(r);
    char path[600], root[600], id[80];
    hooks_on();
    T_ASSERT(r, make_file(path, sizeof path), "the test file was not made");
    snprintf(root, sizeof root, "%s/lib", FOLDER);
    T_ASSERT(r, frag_session_init(root) == 1 && new_session(id, sizeof id, path, "prepare"), "no library");
    MediaLink* l = link_open(1);
    T_ASSERT(r, l, "no link");
    frag_set_runner(run_by_link, l);
    Heard h = { l };
    int rc = frag_process_hls(id, on_prepare, &h);
    MediaSupervisorInfo f;
    media_link_info(l, &f);
    T_ASSERT(r, rc == FRAG_ERR_CRASHED && f.Failures == 2, "rc %d after %d falls", rc, f.Failures);
    T_ASSERT(r, h.error == 1 && !h.done && strstr(h.message, "2 times"), "error %d, done %d: %s", h.error, h.done, h.message);
    T_ASSERT(r, session_says(id, "\"error\"") && session_says(id, "the file made the processing fail"), "the session does not say why");
    T_ASSERT(r, in_session(id, "source.mp4") && !in_session(id, "master.m3u8"), "the source is gone, or something was published");
    xsleep_ms(1500);
    media_link_info(l, &f);
    T_ASSERT(r, f.Failures == 2 && f.State == MEDIA_PROC_UP && !frag_session_running(id), "it was tried again: %d falls", f.Failures);
    /* the next file is not affected */
    T_ASSERT(r, new_session(id, sizeof id, path, NULL), "no session");
    memset(&h, 0, sizeof h);
    T_ASSERT(r, frag_process_hls(id, on_prepare, &h) == 0 && h.done == 1, "a good file after it: %s", h.message);
    /* cancelled: nothing published */
    T_ASSERT(r, new_session(id, sizeof id, path, NULL), "no session");
    memset(&h, 0, sizeof h);
    h.cancel_at_start = 1;
    snprintf(h.id, sizeof h.id, "%s", id);
    rc = frag_process_dash(id, 1, on_prepare, &h);
    T_ASSERT(r, rc != 0 && h.cancelled == 1 && !h.done && session_says(id, "\"cancelled\""), "cancelled: rc %d, %d, done %d", rc, h.cancelled, h.done);
    frag_set_runner(NULL, NULL);
    media_link_destroy(l);
    frag_session_init("");
    gw_rmtree(FOLDER);
}

void test_prepare_probe(TestResult* r)
{
    t_start(r);
    char path[600], bad[600], id[32];
    hooks_on();
    T_ASSERT(r, make_file(path, sizeof path), "the test file was not made");
    snprintf(bad, sizeof bad, "%s/bad.mp4", FOLDER);
    MediaProbed* p = (MediaProbed*)calloc(1, sizeof *p);
    FragPlan plan;
    T_ASSERT(r, p && frag_plan(path, &plan) && frag_video_id(path, id, sizeof id, NULL, NULL), "the file is not read here");
    for (int separate = 0; separate < 2; separate++)
    {
        MediaLink* l = link_open(separate);
        T_ASSERT(r, l && media_link_probe(l, path, 1, p) == MEDIA_PROBE_OK, "separate %d: not read", separate);
        T_ASSERT(r, p->Plan.Width == plan.Width && p->Plan.Height == plan.Height && p->Plan.TrackCount == plan.TrackCount && p->Plan.VideoBitrate == plan.VideoBitrate
                 && !strcmp(p->Plan.Tracks[0].Name, plan.Tracks[0].Name) && p->HasId && !strcmp(p->Id, id), "separate %d: it reads another thing (%s, %s)", separate, p->Id, id);
        FILE* f = fopen(bad, "wb");
        if (f) { for (int i = 0; i < 4000; i++) fputc(i * 7, f); fclose(f); }
        T_ASSERT(r, media_link_probe(l, bad, 1, p) == MEDIA_PROBE_INVALID, "separate %d: rubbish was taken for a video", separate);
        if (separate)
        {
            MediaSupervisorInfo a;
            T_ASSERT(r, copy_with(path, bad, "probe") && media_link_probe(l, bad, 1, p) == MEDIA_PROBE_CRASHED, "a file that kills the process was not refused");
            media_link_info(l, &a);
            T_ASSERT(r, a.Failures == 2, "%d falls", a.Failures);
            T_ASSERT(r, media_link_probe(l, path, 1, p) == MEDIA_PROBE_OK, "the next file was not read");
        }
        MediaDevices* d = media_link_devices(l, 1);
        T_ASSERT(r, d && d->Backends > 0 && (d->Count >= 0 || d->Why[0]), "separate %d: devices %d, backends %d", separate, d ? d->Count : -9, d ? d->Backends : -9);
        media_devices_free(d);
        media_link_destroy(l);
    }
    free(p);
    gw_rmtree(FOLDER);
}

/* A live HLS from the simulated camera: the process is killed in the middle, and the window goes on */
typedef struct LiveRun { MediaLink* link; LiveStore* store; GwControl ctl; int rc, encoders, notices, errors; volatile int over; } LiveRun;

static void on_live(void* u, const GwEvent* ev)
{
    LiveRun* x = (LiveRun*)u;
    if (ev->Kind == GW_EV_TRACK_START) x->encoders++;
    if (ev->Kind == GW_EV_WARNING) x->notices++;
    if (ev->Kind == GW_EV_ERROR) x->errors++;
}

static xthread_result_t WINAPI live_run(void* arg)
{
    LiveRun* x = (LiveRun*)arg;
    FragLiveWork w;
    memset(&w, 0, sizeof w);
    snprintf(w.InFormat, sizeof w.InFormat, "i420");
    snprintf(w.Codec, sizeof w.Codec, "h264");
    GwFeedback fb = { on_live, x };
    x->rc = media_link_live(x->link, "live-test", &w, x->store, &fb, &x->ctl);
    x->over = 1;
    return 0;
}

static int segments_until(LiveStore* s, long long last, int ms)
{
    long long now = -1;
    for (int t = 0; t < ms; t += 20, xsleep_ms(20)) { live_store_info(s, NULL, NULL, NULL, &now, NULL, NULL); if (now >= last) return 1; }
    return 0;
}

void test_prepare_live_starts_over(TestResult* r)
{
    t_start(r);
    hooks_on();
#ifdef _WIN32
    _putenv_s("APPSERVERTESTER_CAMERA", "raw");
#else
    setenv("APPSERVERTESTER_CAMERA", "raw", 1);
#endif
    LiveRun x;
    char p[4096];
    int st = 0, end = 0;
    MediaSupervisorInfo f;
    memset(&x, 0, sizeof x);
    x.link = link_open(1);
    x.store = live_store_create(6, 2);
    T_ASSERT(r, x.link && x.store, "no link or no window");
    Thread* t = thread_create(live_run, &x, &st);
    int first = t && segments_until(x.store, 0, 15000);
    media_link_info(x.link, &f);
    if (first) t_pid_kill(f.Pid);
    int again = first && segments_until(x.store, 2, 20000);
    live_store_playlist(x.store, p, sizeof p);
    x.ctl.Stop = 1;
    int stopped = 0;
    for (int i = 0; i < 400 && !(stopped = x.over); i++) xsleep_ms(10);
    if (t) thread_join(&t);
    live_store_info(x.store, NULL, NULL, NULL, NULL, NULL, &end);
    media_link_info(x.link, &f);
    media_link_destroy(x.link);
    live_store_free(&x.store);
#ifdef _WIN32
    _putenv_s("APPSERVERTESTER_CAMERA", "");
#else
    unsetenv("APPSERVERTESTER_CAMERA");
#endif
    T_ASSERT(r, first && again, "segments before the fall %d, after %d (%d errors)", first, again, x.errors);
    T_ASSERT(r, f.Failures == 1 && x.notices == 1 && x.encoders == 2 && !x.errors, "%d falls, %d notices, %d encoders, %d errors", f.Failures, x.notices, x.encoders, x.errors);
    T_ASSERT(r, strstr(p, "#EXT-X-DISCONTINUITY\n#EXT-X-MAP:URI=\"init-1.mp4\""), "no discontinuity:\n%s", p);
    T_ASSERT(r, stopped && end, "stopped %d, the playlist ends %d", stopped, end);
}

/* The incident tells which sessions there were, and that they came back; the same for one stuck alone */
void test_link_incident(TestResult* r)
{
    t_start(r);
    hooks_on();
    char path[300];
    T_ASSERT(r, make_file(path, sizeof path), "could not write the file");
    gw_rmtree("test_link_incidents");
    MediaSupervisorConfig c = media_supervisor_config_default();
    c.ExePath = t_media_exe();
    c.BackoffFirstMs = 100;
    c.TestHooks = 1;
    c.SessionStallMs = 1500;
    c.IncidentDir = "test_link_incidents";
    MediaLink* l = media_link_create(&c);
    T_ASSERT(r, l && media_link_separate(l), "no link");
    Got* g = got_new();
    MediaStreamEvents e = events(g);
    MediaOpened o;
    MediaSourceParams p = file_params(path);
    p.Mode = MEDIA_SOURCE_ENCODE;
    snprintf(p.Tag, sizeof p.Tag, "told");
    MediaStream* s = media_link_source_open(l, &p, &e, &o, 20000);
    T_ASSERT(r, s && wait_count(g, &g->video, 5, 5000), "did not open: %s", o.Error);
    for (int i = 0; i < 2; i++)
    {
        media_link_fault(l, i ? "stall" : "crash");
        T_ASSERT(r, wait_count(g, &g->back, i + 1, 15000), "round %d: it did not come back", i);
        xsleep_ms(200);                                  /* the supervisor's next turn writes it */
        MediaIncidentSummary f;
        media_incidents_last(media_link_incidents(l), &f);
        T_ASSERT(r, !strcmp(f.Kind, i ? "session" : "crash") && f.Sessions == 1 && f.Back == 1 && !f.Lost, "round %d: %s, %d sessions, %d back, %d lost", i, f.Kind, f.Sessions, f.Back, f.Lost);
        StringX* j = media_incidents_json(media_link_incidents(l));
        T_ASSERT(r, j && strstr(j->Content, "\"told\"") && strstr(j->Content, "\"encode\"") && strstr(j->Content, "\"codec\""), "round %d: %.700s", i, j ? j->Content : "");
        string_release(j);
        memop_free_raw(j);
    }
    media_link_close(s, NULL, 3000);
    media_link_destroy(l);
    got_free(g);
    gw_rmtree("test_link_incidents");
    gw_rmtree(FOLDER);
}

// ---- MediaLink.EncoderFails: an encoder that refuses frames for a while ---------------------------
void test_link_encoder_fails(TestResult* r)
{
    t_start(r);
    char path[600];
    T_ASSERT(r, make_file(path, sizeof path), "the test file was not made");
    Got* g = got_new();
    hooks_on();                             /* for the media process, which inherits it */
    MediaLink* l = link_open(1);
    T_ASSERT(r, g && l, "no link");
    MediaSourceParams p = file_params(path);
    MediaStreamEvents e = events(g);
    MediaOpened o;
    p.Mode = MEDIA_SOURCE_ENCODE;
    p.Audio = 0;
    MediaStream* s = media_link_source_open(l, &p, &e, &o, 20000);
    T_ASSERT(r, s, "did not open: %s", o.Error);
    T_ASSERT(r, wait_count(g, &g->video, 24, 5000), "%d frames in 5 s", g->video);
    /* both at the same frame: the time of the media and the time of the clock */
    int64_t media = last(g).PtsUs, clock = (int64_t)wrtc_now_us();
    media_link_fault(l, "encoder-fail");                  /* past the change to the software encoder, which is refused too */
    xsleep_ms(2500);
    media_link_fault(l, "-encoder-fail");
    int before = g->video, answered = 0;
    int back = wait_count(g, &g->video, before + 24, 8000);
    int64_t late = ((int64_t)wrtc_now_us() - clock) - (last(g).PtsUs - media);
    MediaSourceStatus st;
    media_link_source_status(s, &st);
    for (int i = 0; i < 3; i++, xsleep_ms(100))
    {
        int had = g->answers;
        media_link_keyframe(s);
        answered += wait_count(g, &g->answers, had + 1, 1000);
    }
    int closed = media_link_close(s, NULL, 5000);      /* before the checks: a failed one leaves from here */
    media_link_destroy(l);
    gw_rmtree(FOLDER);
    T_ASSERT(r, back, "the video did not come back: %d frames, %d before", g->video, before);
    T_ASSERT(r, st.Software && st.Failures > 30, "software %d, %lld failures: the case was not the one meant", st.Software, (long long)st.Failures);
    T_ASSERT(r, answered == 3, "%d of 3 key frame requests answered in 1 s", answered);
    T_ASSERT(r, late < 250000 && late > -250000, "the frames carry the time of others: %lld ms away from the clock", (long long)(late / 1000));
    T_ASSERT(r, g->bad_time == 0, "%d frames out of order", g->bad_time);
    T_ASSERT(r, closed, "it did not close");
    got_free(g);
}

// ---- MediaLink.CloseWhileListing: the server closed with a listing of the devices on the way -------
typedef struct Listing { MediaLink* l; volatile int begun, over; } Listing;
static xthread_result_t WINAPI listing_run(void* u)
{
    Listing* x = (Listing*)u;
    x->begun = 1;
    media_devices_free(media_link_devices(x->l, 1));
    x->over = 1;
    return 0;
}
void test_link_close_listing(TestResult* r)
{
    t_start(r);
    /* the answer comes after the listing was given up, at a different point of the closing each time */
    static const int wait[] = { 0, 5, 10, 20, 40, 80 };
    int slow = 0, open = 0, st = 0;
    for (int separate = 0; separate < 2; separate++)
        for (int i = 0; i < 6; i++)
        {
            Listing x = { link_open(separate), 0, 0 };
            T_ASSERT(r, x.l, "no link");
            media_devices_free(media_link_devices(x.l, 1));     /* the process is up from here on */
            Thread* t = thread_create(listing_run, &x, &st);
            T_ASSERT(r, t, "no thread");
            while (!x.begun) xsleep_ms(1);
            xsleep_ms(wait[i]);
            uint64_t t0 = wrtc_now_us();
            media_link_destroy(x.l);
            slow += wrtc_now_us() - t0 > 8000000;
            for (int k = 0; k < 400 && !x.over; k++) xsleep_ms(5);
            open += !x.over;
            thread_join(&t);
        }
    T_ASSERT(r, !slow, "%d of 12 closings took more than 8 s", slow);
    T_ASSERT(r, !open, "%d of 12 listings did not come back", open);
}

// ---- MediaLink.RemovesACodec: refused in use, forced, blocked across a fall, and back ------------------
static const MediaCodecState* state_of(const MediaCodecs* c, const char* name)
{
    for (int i = 0; c && i < c->Count; i++) if (!strcmp(c->Codec[i].Info.Name, name)) return &c->Codec[i];
    return NULL;
}

typedef struct Removed
{
    int refused, named, kept, unknown, removed, ended, told, others, blocked, refused_open, restarted_blocked, back, closed;
    char why[200];
} Removed;

/* A copying session (needs no codec for the video, H.264 for the images) and one that encodes in VP9 */
static void removal(MediaLink* l, const char* path, Got* a, Got* b, int separate, Removed* o)
{
    MediaSourceParams p = file_params(path);
    MediaStreamEvents ea = events(a), eb = events(b);
    MediaOpened oa, ob, oc;
    MediaCodecRemoval* rm = (MediaCodecRemoval*)calloc(1, sizeof *rm);
    p.Audio = 0;
    p.Once = 0;
    p.Mode = MEDIA_SOURCE_COPY;
    MediaStream* sa = media_link_source_open(l, &p, &ea, &oa, 20000);
    p.Mode = MEDIA_SOURCE_ENCODE;
    p.Codec = MEDIA_CODEC_VP9;
    snprintf(p.Tag, sizeof p.Tag, "vp9-session");
    MediaStream* sb = media_link_source_open(l, &p, &eb, &ob, 20000);
    if (!sa || !sb || !rm) { snprintf(o->why, sizeof o->why, "did not open: '%s' '%s'", oa.Error, ob.Error); media_link_close(sa, NULL, 5000); media_link_close(sb, NULL, 5000); free(rm); return; }
    wait_count(b, &b->video, 10, 5000);

    MediaCodecs* c = media_link_codec_unload(l, "codec_vp9", 0, 0, rm);
    const MediaCodecState* v = state_of(c, "codec_vp9");
    o->refused = rm->Result == MEDIA_CODEC_IN_USE;
    o->named = v && v->Users == 1 && !strcmp(v->User[0].Session, "vp9-session") && !strcmp(v->User[0].Kind, "source") && !v->Info.Blocked;
    media_codecs_free(c);
    int had = b->video;
    o->kept = wait_count(b, &b->video, had + 10, 3000);
    media_codecs_free(media_link_codec_unload(l, "codec_none", 1, 0, rm));
    o->unknown = rm->Result == MEDIA_CODEC_UNKNOWN;

    c = media_link_codec_unload(l, "codec_vp9", 1, 0, rm);
    v = state_of(c, "codec_vp9");
    o->removed = rm->Result == MEDIA_CODEC_REMOVED && !rm->Restarted;
    o->ended = rm->Ended == 1 && !strcmp(rm->User[0].Session, "vp9-session");
    o->blocked = v && v->Info.Blocked && !v->Info.Loaded && v->Info.Installed;
    media_codecs_free(c);
    o->told = b->lost == 1;
    had = a->video;
    o->others = wait_count(a, &a->video, had + 24, 3000) && !a->down && !a->lost;
    o->closed = media_link_close(sb, NULL, 5000);

    MediaStream* sc = media_link_source_open(l, &p, NULL, &oc, 20000);
    o->refused_open = !sc && strstr(oc.Error, "removed") != NULL;
    snprintf(o->why, sizeof o->why, "%s", oc.Error);
    media_link_close(sc, NULL, 5000);
    if (separate)
    {
        media_link_fault(l, "exit");
        wait_count(a, &a->back, 1, 15000);
        sc = media_link_source_open(l, &p, NULL, &oc, 20000);
        o->restarted_blocked = !sc && strstr(oc.Error, "removed") != NULL;
        media_link_close(sc, NULL, 5000);
    }
    c = media_link_codecs(l, 1, "codec_vp9");
    v = state_of(c, "codec_vp9");
    int loaded = v && v->Info.Loaded && !v->Info.Blocked;
    media_codecs_free(c);
    sc = media_link_source_open(l, &p, NULL, &oc, 20000);
    o->back = loaded && sc;
    media_link_close(sc, NULL, 5000);
    media_link_close(sa, NULL, 5000);
    free(rm);
}

void test_link_removes_codec(TestResult* r)
{
    char path[1200];
    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_VP9) || !media_codec_available(MEDIA_CODEC_H264)) T_SKIP(r, "no VP9 or H.264 here");
    T_ASSERT(r, make_file(path, sizeof path), "no test file");
    hooks_on();
    for (int separate = 1; separate >= 0; separate--)
    {
        Removed o;
        memset(&o, 0, sizeof o);
        Got* a = got_new(), * b = got_new();
        MediaLink* l = link_open(separate);
        T_ASSERT(r, a && b && l, "no link");
        removal(l, path, a, b, separate, &o);
        media_link_destroy(l);
        got_free(a);
        got_free(b);
        const char* w = separate ? "separate" : "single";
        T_ASSERT(r, o.refused && o.named && o.kept, "%s: in use: refused %d, session named %d, went on %d (%s)", w, o.refused, o.named, o.kept, o.why);
        T_ASSERT(r, o.unknown, "%s: a codec that does not exist was accepted", w);
        T_ASSERT(r, o.removed && o.ended && o.told && o.closed, "%s: forced: removed %d, ended %d, told %d, closed %d", w, o.removed, o.ended, o.told, o.closed);
        T_ASSERT(r, o.others, "%s: the session of another codec was disturbed", w);
        T_ASSERT(r, o.blocked && o.refused_open, "%s: still out: %d, opening refused %d ('%s')", w, o.blocked, o.refused_open, o.why);
        T_ASSERT(r, !separate || o.restarted_blocked, "%s: the codec came back when the process was restarted", w);
        T_ASSERT(r, o.back, "%s: it did not come back when asked", w);
    }
    gw_rmtree(FOLDER);
}

// ---- Prepare.EndedByRemoval: a preparation that uses the codec ends in error, saying why ----------------
typedef struct Cut
{
    MediaLink* l;
    Thread*    t;
    int        begun, errors, cancelled, done, result, ended, kind_ok;
    char       message[240];
} Cut;

static xthread_result_t WINAPI cut_run(void* u)
{
    Cut* x = (Cut*)u;
    MediaCodecRemoval* rm = (MediaCodecRemoval*)calloc(1, sizeof *rm);
    if (!rm) return 0;
    media_codecs_free(media_link_codec_unload(x->l, "codec_vp9", 1, 0, rm));
    x->result = rm->Result;
    x->ended = rm->Ended;
    x->kind_ok = rm->Ended == 1 && !strcmp(rm->User[0].Kind, "prepare");
    free(rm);
    return 0;
}

static void on_cut(void* user, const FragRun* run, const GwEvent* e)
{
    Cut* x = (Cut*)user;
    (void)run;
    int st = 0;
    if (e->Kind == GW_EV_PROGRESS && !x->t) x->t = thread_create(cut_run, x, &st);
    x->cancelled += e->Kind == GW_EV_CANCELLED;
    x->done += e->Kind == GW_EV_DONE;
    if (e->Kind == GW_EV_ERROR) { x->errors++; snprintf(x->message, sizeof x->message, "%s", e->Message ? e->Message : ""); }
}

void test_prepare_ended_by_removal(TestResult* r)
{
    char path[600], root[600], id[80];
    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_VP9)) T_SKIP(r, "no VP9 here");
    T_ASSERT(r, make_file_of(path, sizeof path, 1280, 720, 240), "the test file was not made");
    snprintf(root, sizeof root, "%s/lib", FOLDER);
    T_ASSERT(r, frag_session_init(root) == 1, "no library");
    for (int separate = 1; separate >= 0; separate--)
    {
        Cut x;
        memset(&x, 0, sizeof x);
        x.l = link_open(separate);
        T_ASSERT(r, x.l && new_session(id, sizeof id, path, NULL), "no link or no session");
        frag_set_runner(run_by_link, x.l);
        int rc = frag_process_file(id, "vp9", on_cut, &x);
        if (x.t) thread_join(&x.t);
        frag_set_runner(NULL, NULL);
        media_codecs_free(media_link_codecs(x.l, 1, NULL));
        media_link_destroy(x.l);
        T_ASSERT(r, x.result == MEDIA_CODEC_REMOVED && x.ended == 1 && x.kind_ok, "separate %d: result %d, %d ended, a preparation %d", separate, x.result, x.ended, x.kind_ok);
        T_ASSERT(r, rc != 0 && x.errors == 1 && !x.done && !x.cancelled, "separate %d: rc %d, %d errors, done %d, cancelled %d", separate, rc, x.errors, x.done, x.cancelled);
        T_ASSERT(r, strstr(x.message, "removed") && session_says(id, "\"error\""), "separate %d: the page was told '%s'", separate, x.message);
    }
    frag_session_init("");
    gw_rmtree(FOLDER);
}

// ---- MediaLink.RemovesAStuckCodec: the session that uses it does not close, and only the media process restarts ----
void test_link_removes_stuck_codec(TestResult* r)
{
    char path[1200];
    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_VP9)) T_SKIP(r, "no VP9 here");
    T_ASSERT(r, make_file(path, sizeof path), "no test file");
    hooks_on();
    Got* a = got_new(), * b = got_new();
    MediaLink* l = link_open(1);
    MediaCodecRemoval* rm = (MediaCodecRemoval*)calloc(1, sizeof *rm);
    T_ASSERT(r, a && b && l && rm, "no link");
    MediaSourceParams p = file_params(path);
    MediaStreamEvents ea = events(a), eb = events(b);
    MediaOpened oa, ob;
    MediaSupervisorInfo f0, f1;
    p.Audio = 0;
    p.Mode = MEDIA_SOURCE_COPY;
    MediaStream* sa = media_link_source_open(l, &p, &ea, &oa, 20000);
    p.Mode = MEDIA_SOURCE_ENCODE;
    p.Codec = MEDIA_CODEC_VP9;
    MediaStream* sb = media_link_source_open(l, &p, &eb, &ob, 20000);
    int playing = sa && sb && wait_count(b, &b->video, 10, 5000);
    media_link_info(l, &f0);
    media_link_fault(l, "stall");                       /* the newest source: stopped for good, as in a driver */
    xsleep_ms(300);
    media_codecs_free(media_link_codec_unload(l, "codec_vp9", 1, 2000, rm));
    int back = wait_count(a, &a->back, 1, 15000), had = a->video;
    int goes_on = wait_count(a, &a->video, had + 24, 5000);
    media_link_info(l, &f1);
    media_link_close(sb, NULL, 2000);
    media_link_close(sa, NULL, 5000);
    media_link_destroy(l);
    gw_rmtree(FOLDER);
    T_ASSERT(r, playing, "the sessions did not play: '%s' '%s'", oa.Error, ob.Error);
    T_ASSERT(r, rm->Result == MEDIA_CODEC_REMOVED && rm->Restarted && rm->Ended == 1, "result %d, restarted %d, %d ended in %d ms", rm->Result, rm->Restarted, rm->Ended, rm->Ms);
    T_ASSERT(r, f1.Pid != f0.Pid && rm->Ms < 12000, "pid %ld and then %ld, in %d ms", (long)f0.Pid, (long)f1.Pid, rm->Ms);
    T_ASSERT(r, back && goes_on && !a->lost, "the session of another codec: back %d, frames %d, lost %d", back, goes_on, a->lost);
    T_ASSERT(r, b->lost == 1 && !b->back, "the session of the removed codec: lost %d, back %d", b->lost, b->back);
    free(rm);
    got_free(a);
    got_free(b);
}

// ---- MediaLink.DefaultCodecFromTheStart: H.264, AAC and Opus are loaded before any request, also after a fall, unless it was removed ----
static int loaded_module(MediaLink* l, const char* name, int wanted)
{
    int is = -1;
    for (int i = 0; i < 100 && is != wanted; i++)
    {
        MediaCodecs* c = media_link_codecs(l, 0, NULL);
        const MediaCodecState* v = state_of(c, name);
        if (v) is = v->Info.Loaded;
        media_codecs_free(c);
        if (is != wanted) xsleep_ms(50);
    }
    return is;
}

static int loaded_h264(MediaLink* l, int wanted) { return loaded_module(l, "codec_h264", wanted); }
static int loaded_sound(MediaLink* l) { return loaded_module(l, "codec_aac", 1) == 1 && loaded_module(l, "codec_opus", 1) == 1; }

void test_link_default_codec(TestResult* r)
{
    t_start(r);
    if (media_codec_missing(MEDIA_CODEC_H264)[0] || media_codec_missing(MEDIA_CODEC_AAC)[0] || media_codec_missing(MEDIA_CODEC_OPUS)[0]) T_SKIP(r, "no H.264, AAC or Opus module here");
    MediaLink* l = link_open(1);
    MediaCodecRemoval* rm = (MediaCodecRemoval*)calloc(1, sizeof *rm);
    T_ASSERT(r, l && rm, "no link");
    MediaSupervisorInfo f;
    int start = loaded_h264(l, 1), sound = loaded_sound(l), others = 0;
    MediaCodecs* c = media_link_codecs(l, 0, NULL);
    for (int i = 0; c && i < c->Count; i++) others += c->Codec[i].Info.Loaded;
    media_codecs_free(c);
    media_link_info(l, &f);
    long first = (long)f.Pid;
    t_pid_kill(f.Pid);
    for (int i = 0; i < 200 && (f.Pid == first || !f.Pid); i++) { xsleep_ms(50); media_link_info(l, &f); }
    int again = loaded_h264(l, 1) == 1 && loaded_sound(l);
    media_codecs_free(media_link_codec_unload(l, "codec_h264", 1, 0, rm));
    int out = rm->Result == MEDIA_CODEC_REMOVED && loaded_h264(l, 0) == 0;
    media_link_info(l, &f);
    long second = (long)f.Pid;
    t_pid_kill(f.Pid);
    for (int i = 0; i < 200 && (f.Pid == second || !f.Pid); i++) { xsleep_ms(50); media_link_info(l, &f); }
    xsleep_ms(500);
    int stays_out = loaded_h264(l, 0) == 0 && loaded_sound(l);
    media_link_destroy(l);
    free(rm);
    /* everything in one process: here too, without a request */
    int gone = codec_plugin_unload("codec_h264") == 1 && codec_plugin_unload("codec_aac") == 1 && codec_plugin_unload("codec_opus") == 1;
    l = link_open(0);
    int one = loaded_h264(l, 1) == 1 && loaded_sound(l);
    media_link_destroy(l);
    T_ASSERT(r, start == 1 && sound && others == 3, "at the start: H.264 loaded %d, sound %d, %d modules loaded", start, sound, others);
    T_ASSERT(r, first != second && again == 1, "after a fall: loaded %d (pid %ld and %ld)", again, first, second);
    T_ASSERT(r, out && stays_out, "removed %d, still out after another fall %d", out, stays_out);
    T_ASSERT(r, gone && one == 1, "one process: unloaded %d, loaded at the start %d", gone, one);
}
