//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Sink: what a browser sends -- H.264 frames and Opus packets, as they came out of the RTP -- is
//  recorded without re-encoding (frag_continuous) and, if asked, decoded into images that go back to
//  the server for whoever wants them (AI).
//
//  After a fall of the process (Falls > 0) it first publishes what the recording left on the disk, and
//  goes on in a new part, from the next key frame (asked for here).

#include "media_job.h"
#include "gw_base.h"
#include "gw_decode.h"
#include "codec_plugin.h"
#include "appserver_log.h"
#include "base/wrtc_time.h"
#include <string.h>

#define QUEUE_BYTES  (32u << 20)
#define QUEUE_ITEMS  2048
#define STATUS_US    500000u
#define KEY_AGAIN_US 1000000u

typedef struct Item { struct Item* next; int type; MediaSinkHead h; uint32_t n; } Item;      /* the data follows */

typedef struct SinkJob
{
    MediaJob        job;
    MediaSinkParams p;
    xmutex_t        lock;
    Item*           head;
    Item*           tail;
    uint32_t        bytes, items;
    int             close, image_fps, lost;     /* lost: a frame was dropped, the decoder needs a key frame */
    long long       dropped;
    /* only the thread */
    FragContinuous* rec;
    GwVideoDec*     dec;
    int             dec_ready, had_key;
    uint64_t        key_asked;
    int64_t         ts_ext;                     /* the 32-bit timestamp unrolled */
    uint32_t        ts_last;
    int             has_ts;
    int64_t         next_image;                 /* 90 kHz */
    uint64_t        number;
    uint8_t*        img;
    size_t          img_cap;
    MediaSinkStatus st;
} SinkJob;

static void sink_command(MediaJob* j, int type, const uint8_t* data, uint32_t n)
{
    SinkJob* s = (SinkJob*)j;
    if (type == LINK_CLOSE)
    {
        thread_mutex_lock_inline(&s->lock);
        s->close = 1;
        thread_mutex_unlock_inline(&s->lock);
        return;
    }
    if (type == LINK_IMAGES && n == 4)
    {
        thread_mutex_lock_inline(&s->lock);
        memcpy(&s->image_fps, data, 4);
        thread_mutex_unlock_inline(&s->lock);
        return;
    }
    if ((type != LINK_SINK_VIDEO && type != LINK_SINK_AUDIO) || n <= sizeof(MediaSinkHead)) return;
    uint32_t size = n - (uint32_t)sizeof(MediaSinkHead);
    Item* it = (Item*)GW_ALLOC(sizeof(Item) + size);
    if (it)
    {
        it->next = NULL;
        it->type = type;
        it->n = size;
        memcpy(&it->h, data, sizeof it->h);
        memcpy(it + 1, data + sizeof it->h, size);
    }
    thread_mutex_lock_inline(&s->lock);
    int room = it && !s->close && s->items < QUEUE_ITEMS && s->bytes + size <= QUEUE_BYTES;
    if (room)
    {
        if (s->tail) s->tail->next = it; else s->head = it;
        s->tail = it;
        s->items++;
        s->bytes += size;
    }
    else
    {
        s->dropped++;
        if (type == LINK_SINK_VIDEO) s->lost = 1;
    }
    thread_mutex_unlock_inline(&s->lock);
    if (!room && it) GW_FREE(it);
}

static void ask_key(SinkJob* s, uint64_t now)
{
    if (s->key_asked && now - s->key_asked < KEY_AGAIN_US) return;
    if (!job_send(&s->job, LINK_WANTS_KEY, NULL, 0, NULL, 0, 0)) return;
    s->key_asked = now;
    s->st.KeyRequests++;
}

static void send_image(SinkJob* s, const GwImage* im, const MediaSinkHead* h, int fps)
{
    if (s->ts_ext < s->next_image) return;
    /* from the previous due time, not from this frame: the rate asked for is kept on average */
    int64_t step = 90000 / fps;
    s->next_image = s->ts_ext - s->next_image > step ? s->ts_ext + step : s->next_image + step;
    int w = im->Width & ~1, hh = im->Height & ~1;
    size_t ny = (size_t)w * hh, need = ny * 3 / 2;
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
        int cw = k ? w / 2 : w, ch = k ? hh / 2 : hh;
        for (int y = 0; y < ch; y++, o += cw) memcpy(o, im->Planes[k] + (size_t)y * im->Strides[k], (size_t)cw);
    }
    MediaImageHead ih;
    memset(&ih, 0, sizeof ih);
    ih.PtsUs = s->ts_ext * 100 / 9;
    ih.CaptureUs = h->CaptureUs;
    ih.Number = s->number;
    ih.Width = w;
    ih.Height = hh;
    if (job_send(&s->job, LINK_IMAGE, &ih, sizeof ih, s->img, (uint32_t)need, JOB_PENDING_MAX)) s->st.Images++;
    else s->st.ImagesDropped++;
}

static void decode(SinkJob* s, const Item* it, int fps, int lost)
{
    if (fps <= 0)
    {
        gw_vdec_close(&s->dec);
        s->dec_ready = 0;
        return;
    }
    if (lost) s->dec_ready = 0;
    /* in software: each frame gives its image at once. The hardware decoder of Windows holds up to a
     * second of them, which is late for an AI, and says nothing of the ones it holds */
    if (!s->dec && !(s->dec = gw_vdec_open_accel((MediaCodec)s->p.Codec, MEDIA_ACCEL_SOFTWARE))) { s->st.DecodeErrors++; return; }
    if (!s->dec_ready)
    {
        if (!it->h.Key) { ask_key(s, wrtc_now_us()); return; }
        s->dec_ready = 1;
        s->next_image = s->ts_ext;
    }
    if (gw_vdec_send(s->dec, (const uint8_t*)(it + 1), (int)it->n) < 0)
    {
        s->st.DecodeErrors++;
        s->dec_ready = 0;
        ask_key(s, wrtc_now_us());
        return;
    }
    for (GwImage im; gw_vdec_next(s->dec, &im) == 1; ) send_image(s, &im, &it->h, fps);
}

static void take_item(SinkJob* s, const Item* it, int fps, int lost)
{
    const uint8_t* d = (const uint8_t*)(it + 1);
    if (it->type == LINK_SINK_AUDIO)
    {
        if (s->rec) frag_continuous_audio(s->rec, d, (int)it->n, it->h.Timestamp, it->h.CaptureUs);
        return;
    }
    if (!s->has_ts) { s->has_ts = 1; s->ts_ext = 0; }
    else s->ts_ext += (int32_t)(it->h.Timestamp - s->ts_last);
    s->ts_last = it->h.Timestamp;
    s->number++;
    if (it->h.Key) { s->key_asked = 0; s->had_key = 1; }
    else if (s->rec && s->p.Falls && !s->had_key) ask_key(s, wrtc_now_us());      /* the new part begins with one */
    if (s->rec)
    {
        frag_continuous_frame(s->rec, d, (int)it->n, it->h.Timestamp, it->h.Key);
        frag_continuous_clock(s->rec, it->h.Timestamp, it->h.CaptureUs);
    }
    decode(s, it, fps, lost);
}

/* What the dead process left. Without parts each fall and each change of resolution made another folder,
 * and more than one may be unfinished. */
static void recover(SinkJob* s)
{
    char p[760];
    int pieces = s->p.PartMs > 0 ? 1 : frag_continuous_next_piece(s->p.Folder, s->p.Pieces);
    for (int k = 0; k < pieces; k++)
    {
        FragContinuousRecovered r;
        int rc = frag_continuous_recover(frag_continuous_piece(p, sizeof p, s->p.Folder, k), (FragRecordFormat)s->p.Format, s->p.PartMs, &r);
        s->st.Recovered += r.parts;
        s->st.RecoveredFrames += r.frames;
        s->st.RecoveredMs += r.duration_ms;
        if (r.parts) app_log(APPLOG_WARN, "media", s->p.Tag, p, "recording cut by the fall: what it had was published (%.1f s)", (double)r.duration_ms / 1000.0);
        if (rc < 0) app_log(APPLOG_ERROR, "media", s->p.Tag, p, "recording cut by the fall: it could not be finished; its files stay in the folder");
    }
    if (s->p.PartMs <= 0) s->st.Recording.pieces = pieces;
}

static xthread_result_t WINAPI sink_thread(void* arg)
{
    SinkJob* s = (SinkJob*)arg;
    codec_use_owner(s->job.id);
    MediaOpened o;
    memset(&o, 0, sizeof o);
    s->st.Falls = s->p.Falls;
    if (s->p.Folder[0] && s->p.Falls) recover(s);
    if (s->p.Folder[0] && !s->p.RecoverOnly)
    {
        FragContinuousConfig c;
        memset(&c, 0, sizeof c);
        c.folder = s->p.Folder;
        c.piece = s->p.Falls && s->p.PartMs <= 0 ? frag_continuous_next_piece(s->p.Folder, s->p.Pieces) : 0;
        c.resume = s->p.Falls > 0;
        c.format = (FragRecordFormat)s->p.Format;
        c.codec = (MediaCodec)s->p.Codec;
        c.part_ms = s->p.PartMs;
        c.segment_ms = s->p.SegmentMs;
        c.rate_bps = s->p.RateBps;
        c.audio_opus = s->p.AudioChannels;
        const char* why = NULL;
        s->rec = frag_continuous_open(&c, &why);
        if (!s->rec)
        {
            o.Result = why && !strcmp(why, "already exists") ? MEDIA_OPEN_EXISTS : MEDIA_OPEN_FAILED;
            snprintf(o.Error, sizeof o.Error, "%s", why ? why : "could not open the recording");
        }
    }
    o.SourceCodec = s->p.Codec;
    job_send(&s->job, LINK_OPENED, &o, sizeof o, NULL, 0, 0);

    uint64_t next_status = 0;
    while (o.Result == MEDIA_OPEN_OK && !s->p.RecoverOnly)
    {
        thread_mutex_lock_inline(&s->lock);
        Item* it = s->head;
        int lost = 0, fps = s->image_fps, close = s->close;
        if (it)
        {
            s->head = it->next;
            if (!s->head) s->tail = NULL;
            s->items--;
            s->bytes -= it->n;
            if (it->type == LINK_SINK_VIDEO) { lost = s->lost; s->lost = 0; }
        }
        s->st.Dropped = s->dropped;
        thread_mutex_unlock_inline(&s->lock);
        if (it) { take_item(s, it, fps, lost); GW_FREE(it); }
        else if (close) break;                      /* everything that arrived before was taken */
        else xsleep_ms(2);

        if (s->rec && frag_continuous_wants_key(s->rec, 0) && job_send(&s->job, LINK_WANTS_KEY, NULL, 0, NULL, 0, 0))
        {
            frag_continuous_wants_key(s->rec, 1);
            s->st.KeyRequests++;
        }
        uint64_t now = wrtc_now_us();
        if (now >= next_status)
        {
            next_status = now + STATUS_US;
            if (s->rec) frag_continuous_counters(s->rec, &s->st.Recording);
            job_send(&s->job, LINK_SINK_STATUS, &s->st, sizeof s->st, NULL, 0, 0);
        }
    }
    if (s->rec)
    {
        uint64_t t = wrtc_now_us();
        s->st.Published = frag_continuous_close(s->rec, &s->st.Recording) == 0;
        s->st.CloseUs = (long long)(wrtc_now_us() - t);
        s->rec = NULL;
    }
    gw_vdec_close(&s->dec);
    job_send(&s->job, LINK_CLOSED, &s->st, sizeof s->st, NULL, 0, 0);
    atomic_set_inline(&s->job.done, 1);
    return 0;
}

static void sink_release(MediaJob* j)
{
    SinkJob* s = (SinkJob*)j;
    while (s->head) { Item* it = s->head; s->head = it->next; GW_FREE(it); }
    GW_FREE(s->img);
    thread_mutex_destroy_inline(&s->lock);
    GW_FREE(s);
}

MediaJob* media_sink_job_start(uint32_t id, const MediaSinkParams* p, MediaJobsSend send, void* user)
{
    SinkJob* s = (SinkJob*)GW_CALLOC(1, sizeof *s);
    if (!s) return NULL;
    s->p = *p;
    s->p.Tag[sizeof s->p.Tag - 1] = s->p.Folder[sizeof s->p.Folder - 1] = '\0';
    if (!s->p.Codec) s->p.Codec = MEDIA_CODEC_H264;
    s->image_fps = p->ImageFps;
    s->job.id = id;
    s->job.send = send;
    s->job.user = user;
    s->job.command = sink_command;
    s->job.release = sink_release;
    thread_mutex_init_inline(&s->lock);
    int st = 0;
    s->job.thr = thread_create(sink_thread, s, &st);
    if (s->job.thr) return &s->job;
    sink_release(&s->job);
    return NULL;
}
