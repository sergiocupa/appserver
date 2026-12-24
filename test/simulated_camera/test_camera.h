//  Simulated camera for the test host (environment APPSERVERTESTER_CAMERA=raw|h264): moving frames
//  at real pace, so the camera paths can be exercised on machines without one (WSL, CI, ARM64).
#pragma once
int test_camera_install(const char* kind);   // 1 = the simulated camera replaces the real ones
