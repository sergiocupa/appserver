//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Bounded capture queue. See the header.

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "camera_capture.h"
#include "memory_pool.h"
#include <string.h>

static void copy_text(char* dst, size_t cap, const char* src)
{
    size_t n = src ? strlen(src) : 0;
    if (n >= cap) n = cap - 1;
    if (n) memcpy(dst, src, n);
    dst[n] = 0;
}

CameraCaptureSession* camera_capture_create(const char* device_id, const CameraFormatInfo* format, int queue_limit)
{
    CameraCaptureSession* s = (CameraCaptureSession*)memop_alloc_raw(sizeof(CameraCaptureSession));
    if (!s) return NULL;
    memset(s, 0, sizeof(*s));
    copy_text(s->DeviceId, sizeof(s->DeviceId), device_id);
    if (format) s->SelectedFormat = *format;
    s->QueueLimit = (queue_limit <= 0 || queue_limit > CAMERA_QUEUE_MAX) ? DEFAULT_CAPTURE_QUEUE_LIMIT : queue_limit;
    s->CurrentEpoch = 1;
    s->NextFrameId = 1;
    thread_mutex_init_inline(&s->Lock);
    return s;
}

/* ---- buffers (with the lock held) ---- */

static void give_back(CameraCaptureSession* s, uint8_t* buf, size_t cap)
{
    if (!buf) return;
    if (s->NFree < (int)(sizeof(s->FreeBuffers) / sizeof(s->FreeBuffers[0]))) { s->FreeBuffers[s->NFree] = buf; s->FreeCaps[s->NFree] = cap; s->NFree++; }
    else memop_free_raw(buf);
}

/* A buffer of at least 'n' bytes: a returned one that fits, a grown one, or a new one. */
static uint8_t* take_buffer(CameraCaptureSession* s, size_t n, size_t* cap)
{
    for (int i = 0; i < s->NFree; i++)
        if (s->FreeCaps[i] >= n)
        {
            uint8_t* b = s->FreeBuffers[i];
            *cap = s->FreeCaps[i];
            s->FreeBuffers[i] = s->FreeBuffers[s->NFree - 1]; s->FreeCaps[i] = s->FreeCaps[s->NFree - 1]; s->NFree--;
            return b;
        }
    /* the new (or grown) buffer is rounded up to 4 KB: frames whose size changes a little fit in
     * the same buffer, and allocations stop at about one per buffer (8.11: with the exact size, the
     * thread order -- slower in Debug -- made it reallocate more than the test ceiling) */
    n = (n + 4095) & ~(size_t)4095;
    uint8_t* b;
    if (s->NFree > 0)                                         /* none fits: grow one */
    {
        s->NFree--;
        b = (uint8_t*)memop_realloc_raw(s->FreeBuffers[s->NFree], n);
        if (!b) { memop_free_raw(s->FreeBuffers[s->NFree]); return NULL; }
    }
    else b = (uint8_t*)memop_alloc_raw(n);
    if (b) { *cap = n; s->Allocations++; }
    return b;
}

static void drop_oldest(CameraCaptureSession* s)
{
    CameraCapturedFrame* q = &s->Queue[s->QueueTail];
    give_back(s, q->BufferCopy, q->BufferCap);
    memset(q, 0, sizeof(*q));
    s->QueueTail = (s->QueueTail + 1) % s->QueueLimit;
    s->QueueCount--;
}

static void empty_queue(CameraCaptureSession* s)
{
    while (s->QueueCount > 0) drop_oldest(s);
    s->QueueHead = s->QueueTail = 0;
}

/* ---- lifecycle ---- */

int camera_capture_start(CameraCaptureSession* s, vepoch_t initial_epoch)
{
    if (!s) return 0;
    thread_mutex_lock_inline(&s->Lock);
    s->IsRunning = true;
    s->IsPaused = false;
    if (initial_epoch > 0) s->CurrentEpoch = initial_epoch;
    thread_mutex_unlock_inline(&s->Lock);
    return 1;
}

int camera_capture_pause(CameraCaptureSession* s)
{
    if (!s) return 0;
    thread_mutex_lock_inline(&s->Lock);
    int ok = s->IsRunning;
    if (ok) s->IsPaused = true;
    thread_mutex_unlock_inline(&s->Lock);
    return ok;
}

int camera_capture_resume(CameraCaptureSession* s, vepoch_t new_epoch)
{
    if (!s) return 0;
    thread_mutex_lock_inline(&s->Lock);
    int ok = s->IsRunning;
    if (ok)
    {
        s->IsPaused = false;
        if (new_epoch > s->CurrentEpoch) s->CurrentEpoch = new_epoch;
    }
    thread_mutex_unlock_inline(&s->Lock);
    return ok;
}

int camera_capture_stop(CameraCaptureSession* s)
{
    if (!s) return 0;
    thread_mutex_lock_inline(&s->Lock);
    s->IsRunning = false;
    s->IsPaused = false;
    empty_queue(s);
    thread_mutex_unlock_inline(&s->Lock);
    return 1;
}

void camera_capture_destroy(CameraCaptureSession* s)
{
    if (!s) return;
    camera_capture_stop(s);
    for (int i = 0; i < s->NFree; i++) memop_free_raw(s->FreeBuffers[i]);
    thread_mutex_destroy_inline(&s->Lock);
    memop_free_raw(s);
}

/* ---- queue ---- */

static int push_frame(CameraCaptureSession* s, const void* data, size_t n, vtime_us pts_us, int encoded, boolean key)
{
    if (!s || !data || n == 0) return 0;
    thread_mutex_lock_inline(&s->Lock);
    if (!s->IsRunning || s->IsPaused) { thread_mutex_unlock_inline(&s->Lock); return 0; }
    if (s->QueueCount >= s->QueueLimit) { drop_oldest(s); s->FramesDropped++; }
    size_t cap = 0;
    uint8_t* b = take_buffer(s, n, &cap);
    if (!b) { thread_mutex_unlock_inline(&s->Lock); return 0; }
    memcpy(b, data, n);
    CameraCapturedFrame* q = &s->Queue[s->QueueHead];
    memset(q, 0, sizeof(*q));
    q->IsEncoded = encoded ? true : false;
    q->BufferCopy = b;
    q->BufferSize = n;
    q->BufferCap = cap;
    uint64_t dur = s->SelectedFormat.Fps > 0 ? (uint64_t)(1000000 / s->SelectedFormat.Fps) : 33333u;
    if (encoded)
    {
        q->Encoded.Epoch = s->CurrentEpoch;
        q->Encoded.FrameId = s->NextFrameId++;
        q->Encoded.PtsUs = q->Encoded.DtsUs = pts_us;
        q->Encoded.DurationUs = dur;
        q->Encoded.Codec = s->SelectedFormat.Codec;
        q->Encoded.IsKeyFrame = key;
        q->Encoded.Data = b;
        q->Encoded.Size = n;
        q->Encoded.ForwardMode = FORWARD_DIRECT;
        q->Encoded.ForwardReason = REASON_MATCHING_CODEC_AND_PROFILE;
    }
    else
    {
        q->Raw.Epoch = s->CurrentEpoch;
        q->Raw.FrameId = s->NextFrameId++;
        q->Raw.PtsUs = pts_us;
        q->Raw.DurationUs = dur;
        q->Raw.Width = s->SelectedFormat.Width;
        q->Raw.Height = s->SelectedFormat.Height;
        q->Raw.Fps = s->SelectedFormat.Fps;
        q->Raw.PixFmt = s->SelectedFormat.PixelFormat;
        q->Raw.Planes[0] = b;
        q->Raw.TotalBytes = n;
    }
    s->QueueHead = (s->QueueHead + 1) % s->QueueLimit;
    s->QueueCount++;
    s->FramesCaptured++;
    s->LastTimestampUs = pts_us;
    thread_mutex_unlock_inline(&s->Lock);
    return 1;
}

int camera_capture_push_raw(CameraCaptureSession* s, const void* pixel_data, size_t size, vtime_us pts_us)
{
    return push_frame(s, pixel_data, size, pts_us, 0, false);
}

int camera_capture_push_encoded(CameraCaptureSession* s, const void* packet_data, size_t size, vtime_us pts_us, boolean is_keyframe)
{
    return push_frame(s, packet_data, size, pts_us, 1, is_keyframe);
}

int camera_capture_pop(CameraCaptureSession* s, CameraCapturedFrame* out)
{
    if (!s || !out) return 0;
    thread_mutex_lock_inline(&s->Lock);
    if (s->QueueCount == 0) { thread_mutex_unlock_inline(&s->Lock); return 0; }
    CameraCapturedFrame* q = &s->Queue[s->QueueTail];
    *out = *q;                                                /* the buffer belongs to the caller until release */
    memset(q, 0, sizeof(*q));
    s->QueueTail = (s->QueueTail + 1) % s->QueueLimit;
    s->QueueCount--;
    thread_mutex_unlock_inline(&s->Lock);
    return 1;
}

void camera_capture_release_frame(CameraCaptureSession* s, CameraCapturedFrame* f)
{
    if (!f) return;
    if (f->BufferCopy)
    {
        if (s)
        {
            thread_mutex_lock_inline(&s->Lock);
            give_back(s, f->BufferCopy, f->BufferCap);
            thread_mutex_unlock_inline(&s->Lock);
        }
        else memop_free_raw(f->BufferCopy);
    }
    f->BufferCopy = NULL;
    f->BufferSize = f->BufferCap = 0;
}

void camera_capture_get_stats(CameraCaptureSession* s, uint64_t* out_captured, uint64_t* out_dropped, int* out_queue_depth)
{
    if (!s) return;
    thread_mutex_lock_inline(&s->Lock);
    if (out_captured) *out_captured = s->FramesCaptured;
    if (out_dropped) *out_dropped = s->FramesDropped;
    if (out_queue_depth) *out_queue_depth = s->QueueCount;
    thread_mutex_unlock_inline(&s->Lock);
}
