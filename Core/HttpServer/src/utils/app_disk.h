//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Internal to the HttpServer (app_disk_space is public, in appserver.h).

#ifndef APP_DISK_H
#define APP_DISK_H

#include "../../include/appserver.h"

/* Free space that must remain on the temporary folder's volume after a body is written there. */
#define APP_DISK_BODY_MARGIN ((int64)256 * 1024 * 1024)

/* Removes from 'dir' the upload temporaries (appsrv_<pid>_<n>.body) whose process no longer
 * exists: left by a server that crashed or was killed. Files of this process and of any process
 * still alive stay. Returns how many were removed; 'bytes' (may be NULL) gets their size. */
int app_temp_cleanup(const char* dir, int64* bytes);

#endif
