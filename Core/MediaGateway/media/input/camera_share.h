//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  camera_share: one capture for each camera, shared by everybody who opens it. A camera has one
//  owner: opened twice, each session takes it from the other and both keep losing the image. Here
//  the first one to open starts the capture, on a thread of its own, and the others read the same
//  frames; the device closes when the last one leaves.
//
//  - The mode is the first one's. Who arrives later gets the size already open (Info says which).
//  - A reader that is late skips frames and never holds the others.
//  - Encoded video starts at a key frame for every reader: the packets since the last one are kept.
//  - A capture without frames is not shared: opening again replaces it, and the readers of the old
//    one get an error, as when the device fails, and join the new one when they open again.
//
//  Used by source_camera_open; nobody else needs to call it.

#pragma once
#include "media_source.h"

// Opens the device itself. Runs on the capture's thread, which also reads and closes it.
typedef MediaSource* (*CameraDeviceFn)(const CameraParams* p);

// NULL = the device did not open. Close() returns with the device already closed when it was the last.
MediaSource* camera_share_open(const CameraParams* p, CameraDeviceFn open);

// How many are reading the camera of 's' now, 's' included (0 = not from here).
int camera_share_readers(const MediaSource* s);
