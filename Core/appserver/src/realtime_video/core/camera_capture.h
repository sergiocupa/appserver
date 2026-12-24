//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Bounded capture queue (phase 8.1): the capturer pushes frames (raw or encoded), the sender pops
//  them, dropping the oldest when full. Safe to use from two threads: everything goes through a
//  lock (finding CAM-02). Buffers are reused: a popped frame is returned with
//  camera_capture_release_frame and its buffer goes back to the session, with no new allocation
//  per frame.
//
//  Camera discovery was removed (finding CAM-01: it returned two fake cameras): the real list is
//  the MediaGateway's (Media Foundation on Windows, V4L2 on Linux).

#ifndef RTV_CAMERA_CAPTURE_H
#define RTV_CAMERA_CAPTURE_H

#ifdef __cplusplus
extern "C" {
#endif

#include "xplatbase.h"
#include "thread_handler.h"
#include "protocol_contracts.h"
#include <stdint.h>
#include <stddef.h>

#define DEFAULT_CAPTURE_QUEUE_LIMIT 10
#define CAMERA_QUEUE_MAX (DEFAULT_CAPTURE_QUEUE_LIMIT * 2)

/* Format the source delivers */
typedef struct CameraFormatInfo
{
    VideoCodecType   Codec;         /* VCODEC_RAW, VCODEC_MJPEG, VCODEC_H264... */
    VideoPixelFormat PixelFormat;   /* for raw */
    int              Width;
    int              Height;
    int              Fps;
    boolean          IsCompressed;
} CameraFormatInfo;

/* A frame in the queue (what camera_capture_pop returns). BufferCopy belongs to the session:
 * return it with camera_capture_release_frame. */
typedef struct CameraCapturedFrame
{
    boolean            IsEncoded;
    VideoRawFrame      Raw;
    VideoEncodedPacket Encoded;
    uint8_t*           BufferCopy;
    size_t             BufferSize;
    size_t             BufferCap;
} CameraCapturedFrame;

typedef struct CameraCaptureSession
{
    char                DeviceId[64];
    CameraFormatInfo    SelectedFormat;
    boolean             IsRunning;
    boolean             IsPaused;
    vepoch_t            CurrentEpoch;
    vframe_id_t         NextFrameId;

    xmutex_t            Lock;
    int                 QueueLimit;
    int                 QueueHead;
    int                 QueueTail;
    int                 QueueCount;
    CameraCapturedFrame Queue[CAMERA_QUEUE_MAX];

    /* returned buffers, ready for the next frame */
    int                 NFree;
    uint8_t*            FreeBuffers[CAMERA_QUEUE_MAX + 2];
    size_t              FreeCaps[CAMERA_QUEUE_MAX + 2];

    uint64_t            FramesCaptured;
    uint64_t            FramesDropped;
    uint64_t            Allocations;      /* buffers allocated or grown (reuse is measured here) */
    vtime_us            LastTimestampUs;
} CameraCaptureSession;

CameraCaptureSession* camera_capture_create(const char* device_id, const CameraFormatInfo* format, int queue_limit);
int  camera_capture_start(CameraCaptureSession* session, vepoch_t initial_epoch);
int  camera_capture_pause(CameraCaptureSession* session);
int  camera_capture_resume(CameraCaptureSession* session, vepoch_t new_epoch);
int  camera_capture_stop(CameraCaptureSession* session);
void camera_capture_destroy(CameraCaptureSession* session);

/* Pushes a frame (copies the bytes). When full, drops the oldest. 1 = queued, 0 = refused. */
int  camera_capture_push_raw(CameraCaptureSession* session, const void* pixel_data, size_t size, vtime_us pts_us);
int  camera_capture_push_encoded(CameraCaptureSession* session, const void* packet_data, size_t size, vtime_us pts_us, boolean is_keyframe);

/* Pops the oldest. 1 = delivered, 0 = empty. */
int  camera_capture_pop(CameraCaptureSession* session, CameraCapturedFrame* out_frame);
/* Returns the buffer of a popped frame to the session (or frees it if the session has enough). */
void camera_capture_release_frame(CameraCaptureSession* session, CameraCapturedFrame* frame);

void camera_capture_get_stats(CameraCaptureSession* session, uint64_t* out_captured, uint64_t* out_dropped, int* out_queue_depth);

#ifdef __cplusplus
}
#endif

#endif /* RTV_CAMERA_CAPTURE_H */
