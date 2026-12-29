//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Implementation of camera_share (see camera_share.h). One lock for everything: what is done under
//  it is short, and the images are copied outside.

#include "camera_share.h"
#include "gw_base.h"
#include "codec_lock.h"
#include "thread_handler.h"
#include "thread_wait.h"
#include <stdio.h>
#include <string.h>
#ifndef _WIN32
#include <time.h>
#ifndef WINAPI
#define WINAPI
#endif
#endif

#define RING_MAX     600            // packets kept of an encoded camera, at most (20 s at 30 fps)
#define RING_BYTES   (16 << 20)
#define RING_BEHIND  60             // packets kept from before the last key frame, for who is late
#define RING_RAW     3              // images kept of a raw camera
#define POOL_MAX     4              // buffers waiting to be used again
#define SETS_MAX     4096
#define STALE_US     2000000        // without frames for this long: not shared any more
#define WARM_UP_US   6000000        // the same, before the first frame
#define CLOSE_MS     3000           // how long a device may take to close
#define DEVICE_MAX   512

#ifdef _WIN32
#define DEFAULT_DEVICE ""
#else
#define DEFAULT_DEVICE "/dev/video0"
#endif

typedef struct Frame { uint8_t* data; int cap, size, key, refs; mtime_us pts, dts, dur; struct Frame* link; } Frame;

typedef enum { CAP_OPENING, CAP_RUNNING, CAP_CLOSED } CapState;

typedef struct Capture Capture;

typedef struct Reader
{
    Capture* c;
    Frame*   held;                  // the one delivered, valid until the next Read
    int64_t  next;                  // position of the next frame
    int      started;               // 0 = waiting for a frame it can start with
    int      timed;                 // 'shift' is known
    mtime_us shift;                 // its time starts where the camera's started
    int      errors;                // errors of the device already told
    xwait_t  wait;
    struct Reader* link;
}
Reader;

struct Capture
{
    char            device[DEVICE_MAX];
    CameraParams    p;
    CameraDeviceFn  open;
    Thread*         thread;
    CapState        state;
    int             stop;           // 1 = nobody else joins, and the thread ends
    MediaStreamInfo info;
    int             live;

    Reader*         readers;
    int             n;

    Frame*          ring[RING_MAX];
    int64_t         first, next;    // what the ring has: [first, next)
    int64_t         last_key;       // position of the last key frame (-1 = none)
    int64_t         bytes;
    Frame*          pool;
    int             pooled;

    mtime_us        first_pts;
    int64_t         last_frame;     // clock
    int             errors, error;  // how many times the device failed, and what it answered
    uint8_t         sets[SETS_MAX]; // SPS/PPS/VPS: a camera may send them only once
    int             sets_n;         // only the capture's thread uses these two
    Capture*        link;
};

static CodecLock g_lock = CODEC_LOCK_INIT;
static Capture*  g_captures;

static int64_t now_us(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (int64_t)(t.QuadPart / f.QuadPart) * 1000000 + (int64_t)(t.QuadPart % f.QuadPart) * 1000000 / f.QuadPart;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
#endif
}

// ---- key frames --------------------------------------------------------------------------------

// Position of the next start code from 'i' on, and where its NAL starts. n = there is none.
static int next_nal(const uint8_t* d, int n, int i, int* nal)
{
    for (; i + 3 < n; i++)
        if (!d[i] && !d[i + 1] && (d[i + 2] == 1 || (!d[i + 2] && d[i + 3] == 1)))
        {
            *nal = i + (d[i + 2] == 1 ? 3 : 4);
            return i;
        }
    *nal = n;
    return n;
}

// H.264/H.265: 1 = key frame. The parameter sets that come before the image: [*from, *to).
static int h26x_look(const uint8_t* d, int n, int hevc, int* from, int* to)
{
    int nal, i = next_nal(d, n, 0, &nal), sps = 0, key = 0, end;
    *from = *to = 0;
    for (; nal < n; i = end)
    {
        int at = nal, type = hevc ? (d[at] >> 1) & 0x3F : d[at] & 0x1F;
        if (hevc ? type < 32 : type >= 1 && type <= 5) { key = hevc ? type >= 16 && type <= 21 : type == 5; break; }
        end = next_nal(d, n, at, &nal);
        if (hevc ? type >= 32 && type <= 34 : type == 7 || type == 8)
        {
            if (!*to) *from = i;
            *to = end;
            if (type == (hevc ? 33 : 7)) sps = 1;
        }
    }
    if (!sps) *from = *to = 0;
    return key;
}

// Can somebody start here? In a codec that is not looked into, anywhere.
static int starts_here(MediaCodec codec, const uint8_t* d, int n)
{
    if (codec == MEDIA_CODEC_VP9) return (d[0] & 0xC0) == 0x80 && !(d[0] & 0x0C);                 // not a repeated frame, and a key one
    if (codec == MEDIA_CODEC_AV1) return n > 2 && ((d[0] >> 3) & 15) == 2 && ((d[2] >> 3) & 15) == 1;  // sequence header after the delimiter
    return 1;
}

// ---- frames (under the lock) -------------------------------------------------------------------

static void frame_free(Frame* f) { if (f) { GW_FREE(f->data); GW_FREE(f); } }

static void frame_release(Capture* c, Frame* f)
{
    if (!f || --f->refs > 0) return;
    if (c->state == CAP_CLOSED || c->pooled >= POOL_MAX) { frame_free(f); return; }
    f->link = c->pool;
    c->pool = f;
    c->pooled++;
}

static void drop_first(Capture* c)
{
    Frame* f = c->ring[c->first % RING_MAX];
    c->ring[c->first++ % RING_MAX] = 0;
    c->bytes -= f->size;
    frame_release(c, f);
}

static void wake_all(Capture* c) { for (Reader* r = c->readers; r; r = r->link) thread_wait_wake_inline(&r->wait); }

// Too long without frames to be worth joining.
static int stale(const Capture* c) { return c->state == CAP_RUNNING && now_us() - c->last_frame > (c->next ? STALE_US : WARM_UP_US); }

// ---- the capture's thread ----------------------------------------------------------------------

static void publish(Capture* c, const GwPacket* k)
{
    int from = 0, to = 0, key = 1, sets = 0;
    if (!c->info.Raw)
    {
        int hevc = c->info.Codec == MEDIA_CODEC_H265;
        if (hevc || c->info.Codec == MEDIA_CODEC_H264)
        {
            key = h26x_look(k->Data, k->Size, hevc, &from, &to) || k->KeyFrame;
            if (to > from && to - from <= SETS_MAX) { c->sets_n = to - from; GW_COPY(c->sets, k->Data + from, c->sets_n); }
            else if (key && to == from) sets = c->sets_n;           // who starts here needs them
        }
        else key = k->KeyFrame || starts_here(c->info.Codec, k->Data, k->Size);
    }

    codec_lock(&g_lock);
    Frame* f = c->pool;
    if (f) { c->pool = f->link; c->pooled--; }
    codec_unlock(&g_lock);
    if (!f && !(f = (Frame*)GW_CALLOC(1, sizeof(Frame)))) return;
    int size = sets + k->Size;
    if (f->cap < size)
    {
        GW_FREE(f->data);
        f->data = (uint8_t*)GW_ALLOC(size);
        f->cap = f->data ? size : 0;
        if (!f->data) { GW_FREE(f); return; }
    }
    if (sets) GW_COPY(f->data, c->sets, sets);
    GW_COPY(f->data + sets, k->Data, k->Size);
    f->size = size; f->key = key; f->refs = 1; f->link = 0;
    f->pts = k->Pts; f->dts = k->Dts; f->dur = k->Dur;

    codec_lock(&g_lock);
    if (!c->next) c->first_pts = f->pts;
    if (c->next - c->first == RING_MAX) drop_first(c);
    if (key) c->last_key = c->next;
    c->ring[c->next++ % RING_MAX] = f;
    c->bytes += size;
    while (c->info.Raw ? c->next - c->first > RING_RAW
                       : (c->bytes > RING_BYTES && c->next - c->first > 1) || c->last_key - c->first > RING_BEHIND) drop_first(c);
    c->last_frame = now_us();
    wake_all(c);
    codec_unlock(&g_lock);
}

static xthread_result_t WINAPI capture_thread(void* arg)
{
    Capture* c = (Capture*)arg;
    MediaSource* dev = c->open(&c->p);
    int n = 0;
    if (dev && (dev->Info(dev, &c->info, 1, &n) < 1 || c->info.Type != MSTREAM_VIDEO)) { dev->Close(dev); dev = 0; }
    c->live = dev && dev->IsLive ? dev->IsLive(dev) : 1;

    codec_lock(&g_lock);
    c->last_frame = now_us();
    c->state = dev ? CAP_RUNNING : CAP_CLOSED;
    wake_all(c);
    int stop = !dev || c->stop;
    codec_unlock(&g_lock);

    while (!stop)
    {
        GwPacket k;
        GW_ZERO(&k, sizeof(k));
        int got = dev->Read(dev, &k), ok = got == 1 && k.Data && k.Size > 0;
        if (ok) publish(c, &k);
        codec_lock(&g_lock);
        if (got != 1)
        {
            // told to the readers, as if each one had the device; it may still come back by itself
            c->error = got;
            c->errors++;
            if (stale(c)) c->stop = 1;
            wake_all(c);
        }
        stop = c->stop;
        codec_unlock(&g_lock);
        if (!ok && !stop) xsleep_ms(10);
    }

    if (dev) dev->Close(dev);
    codec_lock(&g_lock);
    c->state = CAP_CLOSED;
    c->stop = 1;
    while (c->first < c->next) drop_first(c);
    while (c->pool) { Frame* f = c->pool; c->pool = f->link; frame_free(f); }
    wake_all(c);
    codec_unlock(&g_lock);
    return (xthread_result_t)0;
}

// ---- who opens, reads and closes ---------------------------------------------------------------

// Takes out of the list the captures that ended and nobody reads. Under the lock.
static Capture* take_ended(void)
{
    Capture* out = 0;
    for (Capture** at = &g_captures; *at; )
    {
        Capture* c = *at;
        if (c->state != CAP_CLOSED || c->n) { at = &c->link; continue; }
        *at = c->link;
        c->link = out;
        out = c;
    }
    return out;
}

// Outside the lock: the thread is at its last instruction, or did not start.
static void free_ended(Capture* c)
{
    while (c)
    {
        Capture* link = c->link;
        if (c->thread) thread_join(&c->thread);
        GW_FREE(c);
        c = link;
    }
}

static void attach(Capture* c, Reader* r)
{
    r->c = c;
    r->errors = c->errors;
    r->started = !c->next;          // from the beginning: gets everything the device sends
    r->link = c->readers;
    c->readers = r;
    c->n++;
}

static void detach(Reader* r)
{
    Capture* c = r->c;
    Reader** at = &c->readers;
    while (*at != r) at = &(*at)->link;
    *at = r->link;
    c->n--;
    frame_release(c, r->held);
    r->held = 0;
    if (!c->n) c->stop = 1;
}

// The frame that is this reader's turn, or NULL. Under the lock.
static Frame* take_next(Capture* c, Reader* r)
{
    if (r->next < c->first) r->started = 0;                                     // late: what it was going to read is gone
    if (!r->started)
    {
        int64_t from = c->info.Raw ? c->next - 1 : c->last_key;
        if (from < c->first || from < r->next || c->first == c->next) return 0;
        r->next = from;
        r->started = 1;
    }
    if (r->next >= c->next) return 0;
    Frame* f = c->ring[r->next++ % RING_MAX];
    f->refs++;
    return f;
}

static int share_read(MediaSource* s, GwPacket* k)
{
    Reader* r = (Reader*)s->Ctx;
    Capture* c = r->c;
    Frame* f = 0;
    int rc = -1;
    codec_lock(&g_lock);
    frame_release(c, r->held);
    r->held = 0;
    while (!c->stop && c->state == CAP_RUNNING && !(f = take_next(c, r)))
    {
        if (r->errors != c->errors) { r->errors = c->errors; rc = c->error; break; }
        thread_wait_prepare_inline(&r->wait);
        codec_unlock(&g_lock);
        thread_wait_sleep_inline(&r->wait);
        codec_lock(&g_lock);
    }
    if (f)
    {
        r->held = f;
        if (!r->timed) { r->shift = c->first_pts - f->pts; r->timed = 1; }
    }
    codec_unlock(&g_lock);
    if (!f) return rc;
    GW_ZERO(k, sizeof(*k));
    k->Data = f->data; k->Size = f->size; k->KeyFrame = f->key;
    k->Pts = f->pts + r->shift; k->Dts = f->dts + r->shift; k->Dur = f->dur;
    return 1;
}

static int share_info(MediaSource* s, MediaStreamInfo* out, int max, int* count)
{
    if (max > 0) *out = ((Reader*)s->Ctx)->c->info;
    if (count) *count = max > 0;
    return max > 0;
}

static int share_live(MediaSource* s) { return ((Reader*)s->Ctx)->c->live; }

static void share_close(MediaSource* s)
{
    if (!s) return;
    Reader* r = (Reader*)s->Ctx;
    Capture* c = r->c;
    codec_lock(&g_lock);
    detach(r);
    // The last one leaves with the device closed: what comes next may be to open it again.
    for (int ms = 0; ms < CLOSE_MS; ms += 2)
    {
        int here = 0;               // somebody else may have freed it meanwhile
        for (Capture* i = g_captures; i; i = i->link) here |= i == c && !i->n && i->state != CAP_CLOSED;
        if (!here) break;
        codec_unlock(&g_lock);
        xsleep_ms(2);
        codec_lock(&g_lock);
    }
    Capture* ended = take_ended();
    codec_unlock(&g_lock);
    free_ended(ended);
    GW_FREE(r);
    GW_FREE(s);
}

MediaSource* camera_share_open(const CameraParams* p, CameraDeviceFn open)
{
    if (!p || !open) return 0;
    const char* id = p->Device && p->Device[0] ? p->Device : DEFAULT_DEVICE;
    if (strlen(id) >= DEVICE_MAX) return 0;
    MediaSource* s = (MediaSource*)GW_CALLOC(1, sizeof(MediaSource));
    Reader*      r = (Reader*)GW_CALLOC(1, sizeof(Reader));
    Capture*   own = (Capture*)GW_CALLOC(1, sizeof(Capture));
    if (!s || !r || !own) { GW_FREE(s); GW_FREE(r); GW_FREE(own); return 0; }
    s->Ctx = r; s->Info = share_info; s->Read = share_read; s->IsLive = share_live; s->Close = share_close;

    Capture* c;
    for (int64_t end = now_us() + CLOSE_MS * 1000; ; xsleep_ms(5))
    {
        int closing = 0;
        codec_lock(&g_lock);
        Capture* ended = take_ended();
        for (c = g_captures; c; c = c->link)
        {
            if (strcmp(c->device, id) || c->state == CAP_CLOSED) continue;
            if (!c->stop && stale(c)) { c->stop = 1; wake_all(c); }
            if (!c->stop) break;
            closing = 1;            // one owner at a time, also between one capture and the next
        }
        if (!c && closing && now_us() < end) { codec_unlock(&g_lock); free_ended(ended); continue; }
        if (c) attach(c, r);
        else
        {
            snprintf(own->device, sizeof(own->device), "%s", id);
            own->p = *p;
            own->p.Device = p->Device ? own->device : 0;
            own->open = open;
            own->last_key = -1;
            own->link = g_captures;
            g_captures = own;
            attach(own, r);
        }
        codec_unlock(&g_lock);
        free_ended(ended);
        break;
    }
    if (c) GW_FREE(own);
    else
    {
        int failed = 0;
        Thread* t = thread_create(capture_thread, own, &failed);
        c = own;
        codec_lock(&g_lock);
        c->thread = t;
        if (!t) { c->state = CAP_CLOSED; c->stop = 1; wake_all(c); }
        codec_unlock(&g_lock);
    }

    codec_lock(&g_lock);
    while (c->state == CAP_OPENING)
    {
        thread_wait_prepare_inline(&r->wait);
        codec_unlock(&g_lock);
        thread_wait_sleep_inline(&r->wait);
        codec_lock(&g_lock);
    }
    int ok = c->state == CAP_RUNNING;
    codec_unlock(&g_lock);
    if (ok) return s;
    share_close(s);
    return 0;
}

int camera_share_readers(const MediaSource* s)
{
    if (!s || s->Read != share_read) return 0;
    codec_lock(&g_lock);
    int n = ((const Reader*)s->Ctx)->c->n;
    codec_unlock(&g_lock);
    return n;
}
