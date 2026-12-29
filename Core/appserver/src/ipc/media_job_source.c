//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Source: a file or a camera that becomes encoded frames at their time, plus the file's audio in
//  Opus. Three ways of working (MediaWork):
//    COPY     the file's H.264 as it is (no B frames, unless the receiver says it takes them)
//    FORWARD  the camera's own H.264 as it is
//    ENCODE   decode, compose or scale, encode without B frames
//  COPY and FORWARD become ENCODE when what is asked needs the images (another size, an AI) or, with
//  a camera, when it does not answer a key frame request or the network does not carry its rate.
//
//  Time: the session time (PtsUs) only goes forward, through the loops of the file, the seeks and a
//  restart of the process (BaseUs). A frame is due at t0 + PtsUs; a pause moves t0.
//
//  Everything here runs on the stream's thread. Encoder and decoder open, work and close on it: a
//  hardware one (Media Foundation) opened on one thread and closed on another crashed the process.

#include "media_job.h"
#include "gw_base.h"
#include "gw_decode.h"
#include "gw_compositor.h"
#include "gw_defaults.h"
#include "gw_opus.h"
#include "media_source.h"
#include "mp4_timing.h"
#include "enc_select.h"
#include "codec_plugin.h"
#include "appserver_log.h"
#include "../realtime_video/routes/video_tuning.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <string.h>

#define RING            64              /* frames inside the decoder or the encoder */
#define RATE_FRACTION   0.85            /* of what the network carries, how much goes to video */
#define LATE_US         2000000         /* later than this (machine stopped): do not dump the backlog */
#define FORWARD_US      3000000u        /* a camera that does not answer for this long: re-encode */
#define CAMERA_US       3000000u        /* a camera without frames for this long: reopen */
#define CAMERA_TRIES    6
#define ENCODER_FAILS   30
#define STATUS_US       1000000u
#define NOWHERE         INT64_MIN

typedef struct Mark { int64_t pts, source; int epoch; } Mark;              /* a frame's times */
typedef struct Sent { Mark m; int64_t capture; } Sent;

/* A file read and decoded; the second one of a composition has its own. */
typedef struct Reader
{
    char         path[700];
    MediaSource* src;
    int          vstream, astream;
    MediaCodec   codec;                 /* NONE = raw images (camera) */
    int          w, h, fps;
    GwVideoDec*  dec;
    int          draining, over;        /* over: the end of a file that is not to start over */
    Mark         wait[RING];
    int          n_wait;
    int64_t      base, offset, last, dur;   /* session time = file time - base + offset */
    int          has_base, epoch;
    int64_t      skip;                  /* session time: what comes before is decoded and not shown */
    long long    loops;
} Reader;

typedef struct SourceJob
{
    MediaJob          job;
    MediaSourceParams p;
    RtvVideoConfig    asked;            /* the rates as asked (0 = by size) */
    xmutex_t          lock;             /* the orders */
    struct { int stop, play, key, resize_w, resize_h, image_fps; int64_t seek; uint64_t t_key; uint32_t network; } ask;

    int               work, playing;
    Reader            a, b;
    GwOpus*           opus;
    GwCompositor*     comp;             /* two files, or an output of another size */
    int               composed;
    int64_t           b_pts;
    GwImage           b_img;            /* next image of b, not due yet (valid until b's next step) */
    int               b_has;
    int               out_w, out_h, fps;
    RtvVideoConfig    rate;             /* resolved for the size */
    MediaEncoder*     enc;
    int               software, enc_fails;
    int64_t           idx, idx_key;     /* idx_key: frame forced by a request (-1 = none pending) */
    uint64_t          t_key;
    Sent              sent[RING];
    uint32_t          enc_bps;
    uint64_t          t0;               /* 0 = the clock starts at the next frame */
    uint64_t          paused_at;
    int               brk;              /* the next frame sent is the first after a break */
    /* copy: the frame read and not due yet */
    uint8_t*          buf;
    size_t            cap, n;
    int               pending, key, need_key;
    int64_t           pend_dts;
    Mark              pend;
    /* camera */
    uint64_t          last_frame, wait_key, above_since, window;
    long long         window_bytes;
    int               tries, started;
    int64_t           shown;            /* session time of the last frame shown (NOWHERE = none yet) */
    int               audio_brk;
    int64_t           next_image, slot;
    uint64_t          images;
    uint8_t*          img;
    size_t            img_cap;
    uint64_t          next_status;
    MediaSourceStatus st;
    char              why[320];         /* the codec that is missing, when that is why it did not open */
} SourceJob;

// ---- orders ------------------------------------------------------------------------------------

static void source_command(MediaJob* j, int type, const uint8_t* d, uint32_t n)
{
    SourceJob* s = (SourceJob*)j;
    int32_t v[2] = { 0, 0 };
    if (n <= sizeof v) memcpy(v, d, n);
    thread_mutex_lock_inline(&s->lock);
    switch (type)
    {
    case LINK_CLOSE:    s->ask.stop = 1; break;
    case LINK_PLAY:     s->ask.play = 1; break;
    case LINK_PAUSE:    s->ask.play = 0; break;
    case LINK_KEYFRAME: if (!s->ask.key) { s->ask.key = 1; s->ask.t_key = wrtc_now_us(); } break;
    case LINK_SEEK:     if (n == 8) memcpy(&s->ask.seek, d, 8); break;
    case LINK_RATE:     if (n == 4) memcpy(&s->ask.network, d, 4); break;
    case LINK_IMAGES:   if (n == 4) s->ask.image_fps = v[0]; break;
    case LINK_RESIZE:   if (n == 8 && v[0] > 0 && v[1] > 0) { s->ask.resize_w = v[0]; s->ask.resize_h = v[1]; } break;
    default: break;
    }
    thread_mutex_unlock_inline(&s->lock);
}

/* Something that does not wait for the next frame. */
static int interrupted(SourceJob* s)
{
    thread_mutex_lock_inline(&s->lock);
    int r = s->ask.stop || !s->ask.play || s->ask.seek != NOWHERE;
    thread_mutex_unlock_inline(&s->lock);
    return r;
}

static int stopping(SourceJob* s)
{
    thread_mutex_lock_inline(&s->lock);
    int r = s->ask.stop;
    thread_mutex_unlock_inline(&s->lock);
    return r;
}

static void ask_key(SourceJob* s)
{
    thread_mutex_lock_inline(&s->lock);
    if (!s->ask.key) { s->ask.key = 1; s->ask.t_key = wrtc_now_us(); }
    thread_mutex_unlock_inline(&s->lock);
}

static int image_fps(SourceJob* s)
{
    thread_mutex_lock_inline(&s->lock);
    int r = s->ask.image_fps;
    thread_mutex_unlock_inline(&s->lock);
    return r;
}

static void send_status(SourceJob* s)
{
    s->st.Work = s->work;
    s->st.EncoderBps = s->enc_bps;
    s->st.Software = s->software;
    s->st.Loops = s->a.loops;
    if (s->opus)
    {
        GwOpusCounters c;
        gw_opus_counters(s->opus, &c);
        s->st.AudioErrors = c.error_count;
        s->st.AudioGapsMs = c.gaps_ms;
    }
    s->next_status = wrtc_now_us() + STATUS_US;
    job_send(&s->job, LINK_SOURCE_STATUS, &s->st, sizeof s->st, NULL, 0, 0);
}

static void set_state(SourceJob* s, MediaSourceState state, const char* why)
{
    s->st.State = state;
    snprintf(s->st.Reason, sizeof s->st.Reason, "%s", why ? why : "");
    send_status(s);
}

// ---- reading -----------------------------------------------------------------------------------

static void reader_close(Reader* r)
{
    gw_vdec_close(&r->dec);
    if (r->src) r->src->Close(r->src);
    r->src = NULL;
    r->n_wait = 0;
}

/* Takes 'src' and finds its video (and AAC) streams. */
static int reader_take(SourceJob* s, Reader* r, MediaSource* src, int audio)
{
    MediaStreamInfo info[8];
    int k = 0, v = -1, a = -1;
    if (!src) return 0;
    if (src->Info(src, info, 8, &k) >= 0)
        for (int i = 0; i < k; i++)
        {
            if (v < 0 && info[i].Type == MSTREAM_VIDEO && (info[i].Raw ? info[i].PixFmt == GW_PIX_I420 : gw_vdec_available(info[i].Codec))) v = i;
            if (a < 0 && info[i].Type == MSTREAM_AUDIO && !info[i].Raw && info[i].Codec == MEDIA_CODEC_AAC && info[i].ExtraLen > 0) a = i;
        }
    for (int i = 0; i < k && v < 0; i++)
        if (info[i].Type == MSTREAM_VIDEO && !info[i].Raw) snprintf(s->why, sizeof s->why, "%s", media_codec_missing(info[i].Codec));
    if (v < 0 || info[v].Width <= 0 || info[v].Height <= 0) { src->Close(src); return 0; }
    if (audio && a >= 0 && !s->opus) s->opus = gw_opus_open(&info[a], 0);
    if (r->src) r->src->Close(r->src);
    r->src = src;
    r->vstream = v;
    r->astream = audio && s->opus ? a : -1;
    r->codec = info[v].Raw ? MEDIA_CODEC_NONE : info[v].Codec;
    r->w = info[v].Width;
    r->h = info[v].Height;
    r->fps = info[v].Fps > 1 ? (int)(info[v].Fps + 0.5) : 30;
    return 1;
}

static int64_t reader_end(const Reader* r)        /* where the next file time enters the session time */
{
    return r->has_base ? r->offset + (r->last - r->base) + (r->dur > 0 ? r->dur : 33333) : r->offset;
}

/* The file from its start, with the session time going on. The decoder stays: the frames still
 * inside come out before those of the new loop, and nothing stops. */
static int reader_again(SourceJob* s, Reader* r)
{
    if (!reader_take(s, r, source_file_open(r->path), r == &s->a && s->p.Audio)) return 0;
    r->offset = reader_end(r);
    r->has_base = 0;
    r->loops++;
    r->epoch++;
    return 1;
}

static int64_t time_of(const GwPacket* k) { return k->Pts >= k->Dts ? k->Pts : k->Dts; }

/* Opens the file at the last key frame up to 'target'. exact: what comes before the target is
 * decoded and not shown; otherwise the key frame itself is the first one. */
static int reader_position(SourceJob* s, Reader* r, int64_t target, int exact)
{
    /* from what was shown, not from what was read: a hardware decoder holds up to a second of frames */
    int64_t start = s->shown != NOWHERE ? s->shown + (r->dur > 0 ? r->dur : 33333) : reader_end(r);
    int audio = r == &s->a && s->p.Audio;
    if (audio) { gw_opus_close(s->opus); s->opus = NULL; s->audio_brk = 1; }
    gw_vdec_close(&r->dec);
    r->n_wait = 0;
    r->draining = r->over = 0;
    if (!reader_take(s, r, source_file_open(r->path), audio)) return 0;
    GwPacket k;
    if (r->src->Seek) { if (r->src->Seek(r->src, target) < 0) return 0; }
    else
    {
        /* no index: reads up to the target to know the key frame, and again up to it */
        long long n = 0, key = 0;
        for (memset(&k, 0, sizeof k); r->src->Read(r->src, &k) == 1; memset(&k, 0, sizeof k))
        {
            if (k.Stream != r->vstream) continue;
            if (time_of(&k) > target) break;
            if (k.KeyFrame) key = n;
            n++;
        }
        if (!reader_take(s, r, source_file_open(r->path), audio)) return 0;
        for (n = 0; n < key && r->src->Read(r->src, &k) == 1; ) if (k.Stream == r->vstream) n++;
    }
    r->offset = start;
    r->base = r->last = target;
    r->has_base = exact ? 1 : 0;
    r->skip = start;
    return 1;
}

static void audio_in(SourceJob* s, const GwPacket* k)
{
    Reader* r = &s->a;
    if (!r->has_base) { r->base = r->last = k->Pts; r->has_base = 1; }
    if (k->Pts < r->base) return;                 /* before the point of a seek */
    GwPacket q = *k;
    q.Pts = q.Dts = k->Pts - r->base + r->offset;
    gw_opus_put(s->opus, &q);
    GwOpusPacket o;
    while (gw_opus_take(s->opus, &o) == 1)
    {
        MediaAudioHead h = { o.Pts, 0, o.Dur, s->audio_brk };
        s->audio_brk = 0;
        if (!s->t0) s->t0 = wrtc_now_us() - (uint64_t)o.Pts;       /* the clock starts with what comes first */
        h.CaptureUs = (int64_t)(s->t0 + (uint64_t)o.Pts);
        while (!job_send(&s->job, LINK_AUDIO, &h, sizeof h, o.Data, (uint32_t)o.Size, s->p.Unpaced ? JOB_PENDING_MAX : 0))
        {
            if (!s->p.Unpaced || stopping(s)) { s->st.Dropped++; break; }
            xsleep_ms(2);
        }
        s->st.AudioPackets++;
    }
}

/* The next video packet of a file and its times. 1 = ok; 0 = the end (Once); -1 = failed. */
static int next_packet(SourceJob* s, Reader* r, GwPacket* k, Mark* m)
{
    for (int tries = 0; tries < 100000; tries++)
    {
        memset(k, 0, sizeof *k);
        int e = r->src->Read(r->src, k);
        if (e < 0) return -1;
        if (e == 0)
        {
            if (s->p.Once) return 0;
            if (!reader_again(s, r)) return -1;
            continue;
        }
        if (r == &s->a && s->opus && k->Stream == r->astream && k->Size > 0) { audio_in(s, k); continue; }
        if (k->Stream != r->vstream || k->Size <= 0) continue;
        int64_t t = time_of(k);
        if (!r->has_base) { r->base = r->last = k->Dts; r->has_base = 1; }
        /* the end of the line is the largest PTS: with B frames the last DTS is before it */
        if (t > r->last) r->last = t;
        if (k->Dur > 0) r->dur = k->Dur;
        m->source = t;
        m->pts = t - r->base + r->offset;
        m->epoch = r->epoch;
        return 1;
    }
    return -1;
}

/* The decoder gives the images in presentation order: each one has the smallest time that went in. */
static Mark wait_pop(Reader* r)
{
    Mark v = { r->offset, 0, r->epoch };
    if (!r->n_wait) return v;
    int m = 0;
    for (int i = 1; i < r->n_wait; i++) if (r->wait[i].pts < r->wait[m].pts) m = i;
    v = r->wait[m];
    r->wait[m] = r->wait[--r->n_wait];
    return v;
}

/* The next image of a file. 1 = ok, valid until the next call; 0 = the end; -1 = failed. */
static int next_image(SourceJob* s, Reader* r, GwImage* img, Mark* m)
{
    if (r->over) return 0;
    for (int tries = 0; tries < 100000; tries++)
    {
        if (r->dec && gw_vdec_next(r->dec, img) == 1)
        {
            *m = wait_pop(r);
            if (m->pts < r->skip) { if (stopping(s)) return -1; continue; }
            return 1;
        }
        if (r->draining) { r->over = 1; return 0; }
        if (!r->dec && !(r->dec = gw_vdec_open(r->codec))) return -1;
        GwPacket k;
        Mark in;
        int e = next_packet(s, r, &k, &in);
        if (e < 0) return -1;
        if (e == 0) { gw_vdec_send(r->dec, NULL, 0); r->draining = 1; continue; }
        if (r->n_wait == RING) wait_pop(r);
        r->wait[r->n_wait++] = in;
        if (gw_vdec_send(r->dec, k.Data, k.Size) < 0) r->n_wait--;
    }
    return -1;
}

// ---- camera ------------------------------------------------------------------------------------

static MediaSource* camera_open(SourceJob* s)
{
    CameraParams c;
    memset(&c, 0, sizeof c);
    c.Device = s->p.Device[0] ? s->p.Device : NULL;
    c.Mode = SRC_AUTO;
    c.Width = s->p.Width;
    c.Height = s->p.Height;
    c.Fps = s->p.Fps;
    MediaSource* src = source_camera_open(&c);
    int others = source_camera_readers(src) - 1, n = 0;
    MediaStreamInfo v;
    if (others > 0 && src->Info(src, &v, 1, &n) == 1)
        app_log(APPLOG_INFO, "media", s->p.Tag, s->p.Device, "camera already open: sharing it with %d other session(s), %dx%d@%.0f", others, v.Width, v.Height, v.Fps);
    return src;
}

static int camera_packet(SourceJob* s, GwPacket* k)
{
    memset(k, 0, sizeof *k);
    return s->a.src && !app_fault("camera-stall") && s->a.src->Read(s->a.src, k) == 1 && k->Stream == s->a.vstream && k->Size > 0;
}

static int camera_image(SourceJob* s, GwImage* img)
{
    Reader* r = &s->a;
    for (int tries = 0; tries < 100; tries++)
    {
        if (r->dec && gw_vdec_next(r->dec, img) == 1) return 1;
        GwPacket k;
        if (!camera_packet(s, &k)) return 0;
        if (r->codec == MEDIA_CODEC_NONE)
        {
            size_t ny = (size_t)r->w * r->h;
            if ((size_t)k.Size < ny * 3 / 2) continue;
            img->Planes[0] = k.Data;
            img->Planes[1] = k.Data + ny;
            img->Planes[2] = k.Data + ny + ny / 4;
            img->Strides[0] = r->w;
            img->Strides[1] = img->Strides[2] = r->w / 2;
            img->Width = r->w;
            img->Height = r->h;
            return 1;
        }
        if (!r->dec && !(r->dec = gw_vdec_open(r->codec))) return 0;
        gw_vdec_send(r->dec, k.Data, k.Size);
    }
    return 0;
}

static int camera_reopen(SourceJob* s)
{
    reader_close(&s->a);                          /* first: alone, this closes the device, and it has one owner at a time */
    return reader_take(s, &s->a, camera_open(s), 0);
}

/* No frame for CAMERA_US: opens it again, waiting more each time. 0 = given up. */
static int camera_recover(SourceJob* s)
{
    if (s->tries >= CAMERA_TRIES)
    {
        app_log(APPLOG_ERROR, "media", s->p.Tag, s->p.Device, "the camera did not come back after %d attempts", s->tries);
        set_state(s, MEDIA_SRC_FAILED, "the camera did not come back");
        return 0;
    }
    s->tries++;
    char why[120];
    snprintf(why, sizeof why, "camera without frames: reopening (%d/%d)", s->tries, CAMERA_TRIES);
    app_log(APPLOG_WARN, "media", s->p.Tag, s->p.Device, "%s", why);
    set_state(s, MEDIA_SRC_RECOVERING, why);
    int wait = 500 << (s->tries < 5 ? s->tries - 1 : 4);
    for (int w = 0; w < wait && !stopping(s); w += 50)
    {
        xsleep_ms(50);
        if (wrtc_now_us() >= s->next_status) send_status(s);
    }
    if (!stopping(s) && camera_reopen(s))
    {
        s->st.Reopens++;
        app_log(APPLOG_INFO, "media", s->p.Tag, s->p.Device, "camera reopened");
        ask_key(s);
    }
    s->last_frame = wrtc_now_us();
    return 1;
}

// ---- sending -----------------------------------------------------------------------------------

static int send_video(SourceJob* s, const uint8_t* d, uint32_t n, int key, const Sent* f, unsigned flags)
{
    MediaVideoHead h;
    memset(&h, 0, sizeof h);
    h.PtsUs = f->m.pts;
    h.SourceUs = f->m.source;
    h.CaptureUs = f->capture;
    h.Epoch = f->m.epoch;
    h.Flags = flags | (key ? MEDIA_FRAME_KEY : 0) | (s->brk ? MEDIA_FRAME_BREAK : 0);
    h.Width = s->out_w;
    h.Height = s->out_h;
    while (!job_send(&s->job, LINK_VIDEO, &h, sizeof h, d, n, s->p.Unpaced ? JOB_PENDING_MAX : 0))
    {
        /* live: the receiver is stuck and this frame is lost; the next ones only serve from a key frame on */
        if (!s->p.Unpaced || stopping(s)) { s->st.Dropped++; s->need_key = 1; ask_key(s); return 0; }
        xsleep_ms(2);
    }
    s->brk = 0;
    s->st.Frames++;
    s->st.KeyFrames += key != 0;
    s->st.Bytes += n;
    return 1;
}

/* Waits for the time of a frame. 0 = something else was asked meanwhile. */
static int wait_due(SourceJob* s, int64_t pts)
{
    uint64_t now = wrtc_now_us();
    if (!s->t0) s->t0 = now - (uint64_t)pts;
    if (s->p.Unpaced) return !stopping(s);
    uint64_t when = s->t0 + (uint64_t)pts;
    while ((int64_t)(when - now) > 0)
    {
        if (interrupted(s)) return 0;
        if (now >= s->next_status) send_status(s);
        uint64_t left = (when - now) / 1000;
        xsleep_ms((int)(left > 20 ? 20 : left ? left : 1));
        now = wrtc_now_us();
    }
    if ((int64_t)(now - when) > LATE_US) s->t0 = now - (uint64_t)pts;
    return 1;
}

static void offer_image(SourceJob* s, const GwImage* im, const Sent* f)
{
    int fps = image_fps(s);
    if (fps <= 0) return;
    int64_t t = s->p.Camera ? f->capture : f->m.pts;
    if (t < s->next_image) return;
    int64_t step = 1000000 / fps;
    s->next_image = t - s->next_image > step ? t + step : s->next_image + step;
    int w = im->Width & ~1, h = im->Height & ~1;
    size_t ny = (size_t)w * h, need = ny * 3 / 2;
    if (need > s->img_cap)
    {
        uint8_t* b = (uint8_t*)GW_REALLOC(s->img, need);
        if (!b) return;
        s->img = b;
        s->img_cap = need;
    }
    uint8_t* o = s->img;
    for (int k = 0; k < 3; k++)
    {
        int cw = k ? w / 2 : w, ch = k ? h / 2 : h;
        for (int y = 0; y < ch; y++, o += cw) memcpy(o, im->Planes[k] + (size_t)y * im->Strides[k], (size_t)cw);
    }
    MediaImageHead ih = { f->m.pts, f->capture, s->images++, w, h };
    if (job_send(&s->job, LINK_IMAGE, &ih, sizeof ih, s->img, (uint32_t)need, JOB_PENDING_MAX)) s->st.Images++;
    else s->st.ImagesDropped++;
}

// ---- encoder -----------------------------------------------------------------------------------

static MediaEncoder* open_encoder(SourceJob* s, uint32_t bps)
{
    MediaEncoderParams p;
    memset(&p, 0, sizeof p);
    p.Codec = (MediaCodec)s->p.Codec;
    p.Width = s->out_w;
    p.Height = s->out_h;
    p.Fps = s->fps;
    p.BitrateBps = (int)bps;
    p.GopFrames = s->fps * (s->p.KeyframeSeconds > 0 ? s->p.KeyframeSeconds : 10);
    p.Threads = 1;                                /* one slice: fewer NALs per frame, less delay */
    p.Accel = s->software ? MEDIA_ACCEL_SOFTWARE : s->p.Accel;
    p.Live = 1;                                   /* it goes out on a connection: the bitrate has to hold */
    return media_encoder_open(&p);
}

static uint32_t rate_for(const SourceJob* s, uint32_t network)
{
    if (!network) return s->rate.BitrateStart;
    uint64_t b = (uint64_t)((double)network * RATE_FRACTION);
    if (b < s->rate.BitrateMin) b = s->rate.BitrateMin;
    if (b > s->rate.BitrateMax) b = s->rate.BitrateMax;
    return (uint32_t)b;
}

static void close_encoder(SourceJob* s)
{
    if (s->enc) s->enc->Close(s->enc);
    s->enc = NULL;
}

static int start_encoder(SourceJob* s, int tell)
{
    thread_mutex_lock_inline(&s->lock);
    uint32_t network = s->ask.network;
    thread_mutex_unlock_inline(&s->lock);
    close_encoder(s);
    s->enc_bps = rate_for(s, network);
    s->enc = open_encoder(s, s->enc_bps);
    if (!s->enc && !s->software)
    {
        app_log(APPLOG_WARN, "media", s->p.Tag, "encoder", "the encoder did not open (%dx%d@%d): trying the software one", s->out_w, s->out_h, s->fps);
        s->software = 1;
        s->enc = open_encoder(s, s->enc_bps);
    }
    s->idx = 0;
    s->idx_key = -1;
    s->enc_fails = 0;
    s->need_key = 0;
    if (!s->enc)
    {
        app_log(APPLOG_ERROR, "media", s->p.Tag, "encoder", "no encoder opened, not even software: %s", media_encoder_refused());
        return 0;
    }
    snprintf(s->st.Backend, sizeof s->st.Backend, "%s%s%s", s->enc->Backend ? s->enc->Backend : "?", s->enc->BackendDetail[0] ? " / " : "", s->enc->BackendDetail);
    if (tell) app_log(APPLOG_INFO, "media", s->p.Tag, "encoder", "%s encoder %s%s%s%s", media_codec_name((MediaCodec)s->p.Codec), s->st.Backend, s->software ? " (software)" : "",
            media_encoder_refused()[0] ? "; refused before: " : "", media_encoder_refused());
    return 1;
}

/* The profile_idc the encoder puts in its SPS, which the SDP has to announce: found by encoding a
 * grey frame. 0 = it does not work. */
static int measure_profile(SourceJob* s)
{
    size_t ny = (size_t)s->out_w * s->out_h;
    uint8_t* yuv = (uint8_t*)GW_ALLOC(ny * 3 / 2);
    int profile = 0;
    if (!yuv) return 0;
    memset(yuv, 128, ny * 3 / 2);
    MediaFrame f;
    memset(&f, 0, sizeof f);
    f.Kind = MEDIA_KIND_VIDEO;
    f.Width = s->out_w;
    f.Height = s->out_h;
    f.Y = yuv; f.StrideY = s->out_w;
    f.U = yuv + ny; f.StrideU = s->out_w / 2;
    f.V = f.U + ny / 4; f.StrideV = s->out_w / 2;
    f.KeyFrame = 1;
    MediaPacket k;
    int any = 0;
    for (int i = 0; i < 3 && !profile; i++)
    {
        f.Pts = i;
        if (s->enc->SendFrame(s->enc, i < 2 ? &f : NULL) < 0) break;
        while (s->enc->ReceivePacket(s->enc, &k) == 1)
        {
            any = 1;
            if (!profile && s->p.Codec == MEDIA_CODEC_H264) h264_look(k.Data, (uint32_t)k.Size, &profile);
        }
    }
    GW_FREE(yuv);
    return s->p.Codec == MEDIA_CODEC_H264 ? profile : any;
}

/* The size of the output, the rates it gives and the compositor, if it takes one. */
static int set_output(SourceJob* s, int w, int h)
{
    s->out_w = w & ~1;
    s->out_h = h & ~1;
    if (s->out_w < 2 || s->out_h < 2) return 0;
    s->rate = s->asked;
    rtv_tuning_rates(&s->rate, gw_default_bitrate((MediaCodec)s->p.Codec, s->out_w, s->out_h, s->fps));
    gw_compositor_close(s->comp);
    s->comp = NULL;
    if (s->composed && !(s->comp = gw_compositor_open(s->out_w, s->out_h, 2, 1))) return 0;
    return 1;
}

static void packets_out(SourceJob* s)
{
    MediaPacket k;
    while (s->enc && s->enc->ReceivePacket(s->enc, &k) == 1)
    {
        Sent now = { { 0, 0, 0 }, (int64_t)wrtc_now_us() };
        const Sent* f = k.Pts >= 0 && k.Pts < s->idx && s->idx - k.Pts <= RING ? &s->sent[k.Pts % RING] : &now;
        unsigned flags = 0;
        if (k.KeyFrame && s->idx_key >= 0 && k.Pts >= s->idx_key)
        {
            int64_t t = (int64_t)(wrtc_now_us() - s->t_key);
            s->st.KeysServed++;
            s->st.KeyLatencySumUs += t;
            if (t > s->st.KeyLatencyMaxUs) s->st.KeyLatencyMaxUs = t;
            s->idx_key = -1;
            flags = MEDIA_FRAME_ANSWER;
        }
        else if (k.KeyFrame && k.Pts != 0) s->st.KeysPeriodic++;
        if (k.KeyFrame) s->need_key = 0;
        if (s->need_key) { s->st.Dropped++; continue; }
        send_video(s, k.Data, (uint32_t)k.Size, k.KeyFrame, f, flags);
    }
}

/* Encodes one image and sends what comes out. 0 = there is no encoder left. */
static int encode(SourceJob* s, const GwImage* im, const Sent* f)
{
    thread_mutex_lock_inline(&s->lock);
    int key = s->ask.key;
    uint64_t t_key = s->ask.t_key;
    s->ask.key = 0;
    uint32_t network = s->ask.network;
    thread_mutex_unlock_inline(&s->lock);

    int force = key && s->idx_key < 0;            /* already on the way: the same key frame serves */
    if (force) { s->idx_key = s->idx; s->t_key = t_key; }
    if (network)
    {
        uint32_t want = rate_for(s, network), d = want > s->enc_bps ? want - s->enc_bps : s->enc_bps - want;
        if (d > s->enc_bps / 20)
        {
            if (media_encoder_set_bitrate(s->enc, (int)want) == 0) { s->enc_bps = want; s->st.RateChanges++; }
            else s->st.RateFailures++;
        }
    }
    MediaFrame m;
    memset(&m, 0, sizeof m);
    m.Kind = MEDIA_KIND_VIDEO;
    m.Width = s->out_w;
    m.Height = s->out_h;
    m.Y = im->Planes[0]; m.StrideY = im->Strides[0];
    m.U = im->Planes[1]; m.StrideU = im->Strides[1];
    m.V = im->Planes[2]; m.StrideV = im->Strides[2];
    m.Pts = s->idx;
    m.KeyFrame = force;
    s->sent[s->idx % RING] = *f;
    if (app_fault("encoder-fail") || s->enc->SendFrame(s->enc, &m) < 0)
    {
        s->st.Failures++;
        if (force) { s->idx_key = -1; ask_key(s); }        /* lost: or the viewer waits for a key frame that never comes */
        if (++s->enc_fails >= ENCODER_FAILS && !s->software)
        {
            app_log(APPLOG_WARN, "media", s->p.Tag, "encoder", "%d failures in a row: moving to the software encoder", s->enc_fails);
            set_state(s, MEDIA_SRC_RECOVERING, "encoder failing: moving to software");
            s->software = 1;
            if (!start_encoder(s, 1)) return 0;
            ask_key(s);
            set_state(s, MEDIA_SRC_PLAYING, NULL);
            return 1;
        }
    }
    else
    {
        s->idx++;                    /* only what it took: the packets come numbered by the frames that went in */
        s->enc_fails = 0;
    }
    packets_out(s);
    return 1;
}

/* The second file up to the time of the first: its last image stays on the screen. */
static void second_until(SourceJob* s, int64_t pts)
{
    for (int i = 0; i < RING; i++)
    {
        if (!s->b_has)
        {
            Mark m;
            if (next_image(s, &s->b, &s->b_img, &m) != 1) return;
            s->b_pts = m.pts;
            s->b_has = 1;
        }
        if (s->b_pts > pts) return;
        gw_compositor_put(s->comp, 1, &s->b_img);
        s->b_has = 0;
    }
}

/* Decoded image -> encoder. 0 = cannot go on. */
static int show(SourceJob* s, GwImage* im, const Sent* f)
{
    if (!s->composed && im->Width == s->out_w && im->Height == s->out_h) { offer_image(s, im, f); return encode(s, im, f); }
    if (!s->comp && !(s->comp = gw_compositor_open(s->out_w, s->out_h, 1, 1))) { s->st.Failures++; return 0; }
    if (s->composed) second_until(s, f->m.pts);
    gw_compositor_put(s->comp, 0, im);
    GwImage o;
    gw_compositor_canvas(s->comp, &o);
    offer_image(s, &o, f);
    return encode(s, &o, f);
}

// ---- the three ways of working -----------------------------------------------------------------

/* From copying to re-encoding, from the point where it is. */
static int leave_copy(SourceJob* s, const char* why)
{
    app_log(APPLOG_INFO, "media", s->p.Tag, NULL, "back to re-encoding: %s", why);
    if (s->work == MEDIA_WORK_COPY && !reader_position(s, &s->a, s->pend.source, 1)) return 0;
    if (s->work == MEDIA_WORK_FORWARD) camera_reopen(s);      /* the decoder needs a key frame: this brings one at once */
    s->pending = 0;
    s->out_w &= ~1;
    s->out_h &= ~1;
    s->work = MEDIA_WORK_ENCODE;
    s->last_frame = wrtc_now_us();
    if (!start_encoder(s, 1)) return 0;
    ask_key(s);
    s->brk = 1;
    send_status(s);
    return 1;
}

static int keep(SourceJob* s, const GwPacket* k)
{
    if ((size_t)k->Size > s->cap)
    {
        uint8_t* b = (uint8_t*)GW_REALLOC(s->buf, (size_t)k->Size);
        if (!b) return 0;
        s->buf = b;
        s->cap = (size_t)k->Size;
    }
    memcpy(s->buf, k->Data, (size_t)k->Size);
    s->n = (size_t)k->Size;
    return 1;
}

/* Each step returns 1 = go on, 0 = the end of the file, -1 = failed. */
static int step_copy(SourceJob* s)
{
    if (image_fps(s) > 0) return leave_copy(s, "the images were asked for") ? 1 : -1;
    if (!s->pending)
    {
        GwPacket k;
        int e = next_packet(s, &s->a, &k, &s->pend);
        if (e != 1) return e;
        if (!keep(s, &k)) return -1;
        s->key = k.KeyFrame;
        s->pend_dts = k.Dts - s->a.base + s->a.offset;
        s->pending = 1;
    }
    if (!wait_due(s, s->pend_dts)) return 1;
    s->pending = 0;
    if (s->key) s->need_key = 0;
    if (s->need_key) { s->st.Dropped++; return 1; }
    unsigned flags = 0;
    thread_mutex_lock_inline(&s->lock);
    if (s->key && s->ask.key) { s->ask.key = 0; s->st.KeysServed++; flags = MEDIA_FRAME_ANSWER; }   /* the file's own is the only one there is */
    thread_mutex_unlock_inline(&s->lock);
    Sent f = { s->pend, (int64_t)(s->t0 + (uint64_t)s->pend.pts) };
    s->shown = s->pend.pts;
    send_video(s, s->buf, (uint32_t)s->n, s->key, &f, flags);
    return 1;
}

static int step_forward(SourceJob* s)
{
    GwPacket k;
    int got = camera_packet(s, &k);
    uint64_t now = wrtc_now_us();
    const char* why = NULL;
    if (!got)
    {
        if (now - s->last_frame <= FORWARD_US) { xsleep_ms(5); return 1; }
        return leave_copy(s, "the camera stopped delivering") ? 1 : -1;
    }
    s->last_frame = now;
    if (!s->t0) s->t0 = now - (uint64_t)s->a.offset;
    int key = h264_look(k.Data, (uint32_t)k.Size, NULL);
    if (key) { s->started = 1; s->need_key = 0; }
    if (!s->started)
    {
        if (!s->wait_key) s->wait_key = now;
        if (now - s->wait_key > FORWARD_US) why = "no key frame to start with";
    }
    else if (s->need_key) s->st.Dropped++;
    else
    {
        unsigned flags = 0;
        thread_mutex_lock_inline(&s->lock);
        if (key && s->ask.key) { s->ask.key = 0; s->st.KeysServed++; flags = MEDIA_FRAME_ANSWER; }
        thread_mutex_unlock_inline(&s->lock);
        Sent f = { { (int64_t)(now - s->t0), 0, 0 }, (int64_t)now };
        send_video(s, k.Data, (uint32_t)k.Size, key, &f, flags);
    }
    thread_mutex_lock_inline(&s->lock);
    int wants = s->ask.key;
    uint64_t t_key = s->ask.t_key;
    uint32_t network = s->ask.network;
    thread_mutex_unlock_inline(&s->lock);
    s->window_bytes += k.Size;
    if (!s->window) s->window = now;
    if (now - s->window >= 1000000u)
    {
        uint64_t bps = (uint64_t)s->window_bytes * 8000000u / (now - s->window);
        if (network && bps > network) { if (!s->above_since) s->above_since = s->window; } else s->above_since = 0;
        s->window = now;
        s->window_bytes = 0;
    }
    if (wants && (int64_t)(now - t_key) > (int64_t)FORWARD_US) why = "a key frame was asked for and the camera did not send one";
    else if (s->above_since && now - s->above_since > FORWARD_US) why = "the network is below the camera's bitrate";
    else if (image_fps(s) > 0) why = "the images were asked for";
    return !why || leave_copy(s, why) ? 1 : -1;
}

static int step_encode(SourceJob* s)
{
    GwImage im;
    Sent f;
    memset(&im, 0, sizeof im);
    memset(&f, 0, sizeof f);
    if (s->p.Camera)
    {
        int got = camera_image(s, &im);
        uint64_t now = wrtc_now_us();
        if (!got)
        {
            if (now - s->last_frame > CAMERA_US) return camera_recover(s) ? 1 : -1;
            xsleep_ms(10);
            return 1;
        }
        s->last_frame = now;
        if (s->tries) { s->tries = 0; set_state(s, MEDIA_SRC_PLAYING, NULL); }
        if (!s->t0) s->t0 = now - (uint64_t)s->a.offset;
        f.m.pts = (int64_t)(now - s->t0);
        f.capture = (int64_t)now;
        return show(s, &im, &f) ? 1 : -1;
    }
    int e = next_image(s, &s->a, &im, &f.m);
    if (e < 0) return -1;
    if (e == 0)
    {
        s->enc->SendFrame(s->enc, NULL);          /* what the encoder still holds */
        packets_out(s);
        return 0;
    }
    /* fewer frames per second than the file: leaves out the ones in between */
    if (s->fps < s->a.fps)
    {
        int64_t slot = (f.m.pts + 1000) * s->fps / 1000000;      /* 1 ms: times rounded down */
        if (slot == s->slot) return 1;
        s->slot = slot;
    }
    if (!wait_due(s, f.m.pts)) return 1;    /* a frame less, right before a pause or a seek */
    f.capture = (int64_t)(s->t0 + (uint64_t)f.m.pts);
    s->shown = f.m.pts;
    return show(s, &im, &f) ? 1 : -1;
}

// ---- opening -----------------------------------------------------------------------------------

/* 1 = the file can go as it is: H.264 whose first frames are not reordered. Leaves it at the start. */
static int can_copy(SourceJob* s, int* profile)
{
    if (s->p.Mode == MEDIA_SOURCE_COPY) return s->a.codec == MEDIA_CODEC_H264 && !s->composed;
    if (s->p.Mode != MEDIA_SOURCE_AUTO || s->composed || s->a.codec != MEDIA_CODEC_H264 || s->p.Codec != MEDIA_CODEC_H264) return 0;
    if ((s->p.Width && s->p.Width != s->a.w) || (s->p.Height && s->p.Height != s->a.h) || (s->p.Fps && s->p.Fps < s->a.fps)) return 0;
    if (s->p.OutWidth && (s->p.OutWidth != s->a.w || s->p.OutHeight != s->a.h)) return 0;
    int ok = 1;
    GwPacket k;
    for (int i = 0; i < 90 && ok; )
    {
        memset(&k, 0, sizeof k);
        if (s->a.src->Read(s->a.src, &k) != 1) break;
        if (k.Stream != s->a.vstream || k.Size <= 0) continue;
        if (k.Pts != k.Dts) ok = 0;
        if (!*profile) h264_look(k.Data, (uint32_t)k.Size, profile);
        i++;
    }
    if (!reader_take(s, &s->a, source_file_open(s->a.path), s->p.Audio)) { reader_close(&s->a); return 0; }
    return ok && *profile;
}

/* A camera with its own H.264: its profile, within 2 s. */
static int camera_profile(SourceJob* s, int* profile)
{
    GwPacket k;
    for (uint64_t end = wrtc_now_us() + 2000000u; wrtc_now_us() < end && !stopping(s); )
    {
        if (!camera_packet(s, &k)) { xsleep_ms(5); continue; }
        h264_look(k.Data, (uint32_t)k.Size, profile);
        if (*profile) return 1;
    }
    app_log(APPLOG_WARN, "media", s->p.Tag, "camera", "no H.264 parameters from the camera in 2 s: re-encoding");
    return 0;
}

static int fail(MediaOpened* o, MediaOpenResult r, const char* why)
{
    o->Result = r;
    snprintf(o->Error, sizeof o->Error, "%s", why);
    return 0;
}

static int fail_reader(SourceJob* s, MediaOpened* o, const char* what)
{
    snprintf(o->Error, sizeof o->Error, "%s: %s", what, s->why);
    o->Result = s->why[0] ? MEDIA_OPEN_FAILED : MEDIA_OPEN_NOT_FOUND;
    return 0;
}

static int fail_encoder(SourceJob* s, MediaOpened* o)
{
    const char* why = media_codec_missing((MediaCodec)s->p.Codec);
    char m[400];
    snprintf(m, sizeof m, "could not open the encoder for this size%s%s", why[0] ? ": " : "", why);
    return fail(o, MEDIA_OPEN_FAILED, m);
}

static int open_all(SourceJob* s, MediaOpened* o)
{
    s->a.offset = s->p.BaseUs;
    s->a.epoch = s->p.Epoch;
    snprintf(s->a.path, sizeof s->a.path, "%s", s->p.Path);
    if (s->p.Camera)
    {
        if (!reader_take(s, &s->a, camera_open(s), 0)) return s->why[0] ? fail_reader(s, o, "the camera's video cannot be decoded") : fail(o, MEDIA_OPEN_NOT_FOUND, "camera not found (or a format that cannot be decoded here)");
        s->last_frame = wrtc_now_us();
    }
    else if (!reader_take(s, &s->a, source_file_open(s->a.path), s->p.Audio)) return s->why[0] ? fail_reader(s, o, "the video cannot be decoded") : fail(o, MEDIA_OPEN_NOT_FOUND, "video not found (or no decoder for it)");
    if (s->p.Path2[0])
    {
        if (s->p.Camera) return fail(o, MEDIA_OPEN_FAILED, "the second file goes with a first file");
        snprintf(s->b.path, sizeof s->b.path, "%s", s->p.Path2);
        s->b.offset = s->p.BaseUs;
        if (!reader_take(s, &s->b, source_file_open(s->b.path), 0)) return s->why[0] ? fail_reader(s, o, "the second video cannot be decoded") : fail(o, MEDIA_OPEN_NOT_FOUND, "second video not found (or no decoder for it)");
        s->composed = 1;
    }
    s->fps = !s->p.Camera && s->p.Fps > 0 && s->p.Fps < s->a.fps ? s->p.Fps : s->a.fps;
    int w = s->composed ? 2 * (s->a.w & ~1) : s->a.w, h = s->a.h;
    if (!s->p.Camera && s->p.Width > 0 && s->p.Height > 0) { w = s->p.Width; h = s->p.Height; }
    if (s->p.OutWidth > 0 && s->p.OutHeight > 0) { w = s->p.OutWidth; h = s->p.OutHeight; }

    int profile = 0;
    s->work = MEDIA_WORK_ENCODE;
    if (s->p.Camera) { if (s->p.ForwardH264 && !s->p.OutWidth && s->a.codec == MEDIA_CODEC_H264 && s->p.Codec == MEDIA_CODEC_H264 && camera_profile(s, &profile)) s->work = MEDIA_WORK_FORWARD; }
    else if (can_copy(s, &profile)) s->work = MEDIA_WORK_COPY;
    if (!s->a.src) return fail(o, MEDIA_OPEN_FAILED, "the video could not be opened again");
    if (s->p.Mode == MEDIA_SOURCE_COPY && s->work != MEDIA_WORK_COPY) return fail(o, MEDIA_OPEN_FAILED, "the video is not H.264");
    if (!set_output(s, w, h)) return fail(o, MEDIA_OPEN_FAILED, "invalid size, or no memory for the composition");
    if (s->work != MEDIA_WORK_ENCODE)
    {
        s->out_w = s->a.w;
        s->out_h = s->a.h;
        snprintf(s->st.Backend, sizeof s->st.Backend, s->p.Camera ? "camera H.264 (not re-encoded)" : "file H.264 (not re-encoded)");
        if (s->p.Camera) app_log(APPLOG_INFO, "media", s->p.Tag, "camera", "sending the camera's own H.264 (%dx%d@%d)", s->out_w, s->out_h, s->fps);
    }
    else
    {
        if (!start_encoder(s, s->p.Silent)) return fail_encoder(s, o);
        if (!s->p.Silent)
        {
            /* a clean encoder for the session: this one already has a grey frame inside */
            profile = measure_profile(s);
            if (!profile || !start_encoder(s, 1)) return fail_encoder(s, o);
        }
    }
    if (!s->p.Camera && s->p.StartUs > 0 && !reader_position(s, &s->a, s->p.StartUs, s->work == MEDIA_WORK_ENCODE))
        return fail(o, MEDIA_OPEN_FAILED, "could not go to the position in the file");
    o->Work = s->work;
    o->Width = s->out_w;
    o->Height = s->out_h;
    o->Fps = s->fps;
    o->SourceCodec = s->a.codec;
    o->Profile = profile;
    o->HasAudio = s->opus != NULL;
    if (!s->p.Camera && !s->p.Silent)
    {
        long long bps = (long long)mp4_video_bitrate(s->a.path);
        o->SourceBps = bps > 0 && bps < UINT32_MAX ? (uint32_t)bps : 0;
    }
    o->BitrateMin = s->rate.BitrateMin;
    o->BitrateStart = s->rate.BitrateStart;
    o->BitrateMax = s->rate.BitrateMax;
    snprintf(o->Backend, sizeof o->Backend, "%s", s->st.Backend);
    return 1;
}

// ---- the thread --------------------------------------------------------------------------------

static int do_orders(SourceJob* s)              /* 0 = failed */
{
    thread_mutex_lock_inline(&s->lock);
    int play = s->ask.play, w = s->ask.resize_w, h = s->ask.resize_h;
    int64_t seek = s->ask.seek;
    s->ask.resize_w = s->ask.resize_h = 0;
    s->ask.seek = NOWHERE;
    thread_mutex_unlock_inline(&s->lock);

    uint64_t now = wrtc_now_us();
    if (play != s->playing)
    {
        s->playing = play;
        if (play) { if (s->t0 && s->paused_at) s->t0 += now - s->paused_at; s->last_frame = now; }
        else s->paused_at = now;
        if (s->st.State != MEDIA_SRC_ENDED) set_state(s, play ? MEDIA_SRC_PLAYING : MEDIA_SRC_PAUSED, NULL);
    }
    if (seek != NOWHERE && !s->p.Camera)
    {
        int ended = s->st.State == MEDIA_SRC_ENDED;
        if (!reader_position(s, &s->a, seek > 0 ? seek : 0, s->work == MEDIA_WORK_ENCODE)) return 0;
        s->pending = 0;
        s->pend.source = seek > 0 ? seek : 0;
        s->brk = 1;
        s->next_image = 0;
        if (ended) { s->t0 = 0; if (s->work == MEDIA_WORK_ENCODE && !start_encoder(s, 1)) return 0; }
        if (s->work == MEDIA_WORK_ENCODE) ask_key(s);
        if (ended) set_state(s, s->playing ? MEDIA_SRC_PLAYING : MEDIA_SRC_PAUSED, NULL);
    }
    if (w && ((w & ~1) != s->out_w || (h & ~1) != s->out_h))
    {
        int copying = s->work != MEDIA_WORK_ENCODE;
        if (!set_output(s, w, h)) return 0;
        if (copying) return leave_copy(s, "another size was asked for");
        if (!start_encoder(s, 1)) return 0;
        s->brk = 1;
        send_status(s);
    }
    return 1;
}

static xthread_result_t WINAPI source_thread(void* arg)
{
    SourceJob* s = (SourceJob*)arg;
    codec_use_owner(s->job.id);
    MediaOpened o;
    memset(&o, 0, sizeof o);
    int ok = open_all(s, &o);
    job_send(&s->job, LINK_OPENED, &o, sizeof o, NULL, 0, 0);
    if (ok) send_status(s);
    while (ok && !stopping(s))
    {
        while (atomic_get_inline(&s->job.stall)) xsleep_ms(1000);
        if (!do_orders(s)) { set_state(s, MEDIA_SRC_FAILED, "the order could not be carried out"); break; }
        if (wrtc_now_us() >= s->next_status) send_status(s);
        if (!s->playing || s->st.State == MEDIA_SRC_ENDED)
        {
            GwPacket k;
            /* a camera goes on being read: old frames would be the first ones later */
            if (!s->p.Camera || !camera_packet(s, &k)) xsleep_ms(5);
            continue;
        }
        int r = s->work == MEDIA_WORK_COPY ? step_copy(s) : s->work == MEDIA_WORK_FORWARD ? step_forward(s) : step_encode(s);
        if (r == 0) set_state(s, MEDIA_SRC_ENDED, NULL);
        if (r < 0)
        {
            if (stopping(s)) break;
            if (s->st.State != MEDIA_SRC_FAILED) set_state(s, MEDIA_SRC_FAILED, s->enc || s->work != MEDIA_WORK_ENCODE ? "the source could not be read" : media_encoder_refused()[0] ? media_encoder_refused() : "no encoder");
            app_log(APPLOG_ERROR, "media", s->p.Tag, s->p.Camera ? "camera" : s->p.Path, "stopped: %s", s->st.Reason);
            break;
        }
    }
    close_encoder(s);
    gw_opus_close(s->opus);
    s->opus = NULL;
    reader_close(&s->a);
    reader_close(&s->b);
    gw_compositor_close(s->comp);
    s->comp = NULL;
    /* a stream that failed stays until it is closed: who opened it is told by the status */
    job_send(&s->job, LINK_CLOSED, NULL, 0, NULL, 0, 0);
    atomic_set_inline(&s->job.done, 1);
    return 0;
}

static void source_release(MediaJob* j)
{
    SourceJob* s = (SourceJob*)j;
    GW_FREE(s->buf);
    GW_FREE(s->img);
    thread_mutex_destroy_inline(&s->lock);
    GW_FREE(s);
}

MediaJob* media_source_job_start(uint32_t id, const MediaSourceParams* p, MediaJobsSend send, void* user)
{
    SourceJob* s = (SourceJob*)GW_CALLOC(1, sizeof *s);
    if (!s) return NULL;
    s->p = *p;
    s->p.Tag[sizeof s->p.Tag - 1] = s->p.Path[sizeof s->p.Path - 1] = s->p.Path2[sizeof s->p.Path2 - 1] = s->p.Device[sizeof s->p.Device - 1] = '\0';
    if (!s->p.Codec) s->p.Codec = MEDIA_CODEC_H264;
    s->asked.BitrateMin = p->BitrateMin;
    s->asked.BitrateStart = p->BitrateStart;
    s->asked.BitrateMax = p->BitrateMax;
    s->ask.play = !p->Paused;
    s->ask.seek = NOWHERE;
    s->ask.image_fps = p->ImageFps;
    s->ask.network = p->NetworkBps;
    s->a.skip = s->b.skip = NOWHERE;
    s->brk = 1;
    s->slot = -1;
    s->shown = NOWHERE;
    s->audio_brk = 1;
    s->job.id = id;
    s->job.send = send;
    s->job.user = user;
    s->job.source = 1;
    s->job.command = source_command;
    s->job.release = source_release;
    thread_mutex_init_inline(&s->lock);
    int st = 0;
    s->job.thr = thread_create(source_thread, s, &st);
    if (s->job.thr) return &s->job;
    source_release(&s->job);
    return NULL;
}
