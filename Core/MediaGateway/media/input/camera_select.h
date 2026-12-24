//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  camera_select: which of the modes a camera announces should be opened. One rule for both
//  capture backends and for the pages that announce the mode before opening it.
//
//  What the caller asks for (size, format, frame rate) always comes first. With nothing asked the
//  target is 1920x1080 at 30 fps, in this order:
//    1. fluid modes (24 fps or more) of a useful size; resolution never wins over motion;
//    2. H.264 between 720p and 1440p: the camera already delivers what the output needs;
//    3. the size closest to 1080p;
//    4. raw frames, then H.265/VP9/AV1, then MJPEG;
//    5. the frame rate closest to 30.
//  Pure logic: no device is touched here.

#pragma once
#include "media_source.h"
#include "device_enum.h"

#define CAM_MAX_MODES 512

typedef struct
{
    int        Raw;             // 1 = raw frames (PixFmt)
    int        Jpeg;            // 1 = MJPEG: decoded by the capture, delivered as raw
    MediaCodec Codec;           // valid when neither Raw nor Jpeg
    GwPixFmt   PixFmt;
    int        Supported;       // 0 = never chosen
    int        Width, Height;   // 0 = the driver does not say
    double     Fps;             // 0 = the driver does not say (counts as 30)
    int        Tag;             // owner's index (native type, position in the device tree)
}
CamMode;

// Sorts the usable modes from best to worst: order[0] is the one to open and the others are the
// next attempts. Returns how many are usable. 'want' NULL = nothing asked.
int camera_order(const CamMode* modes, int count, const CameraParams* want, int* order);

// Index of the best mode, or -1.
int camera_select(const CamMode* modes, int count, const CameraParams* want);

// Every stream x resolution x frame rate of a device as a flat list. Tag = position in Streams.
int camera_modes_of(const DevInfo* dev, CamMode* out, int max);
