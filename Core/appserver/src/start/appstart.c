//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Public API of the first use (see appserver_start.h).

#include "appserver_start.h"
#include "start_controller.h"
#include "appserver_stream.h"
#include "appserver_ai.h"
#include "appserver_log.h"
#include "gw_path.h"
#include "xplatbase.h"
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#define START_DIRECT_PORT 5440

// Paths that the configuration left empty. They live as long as the process (one server per process).
static char g_web[600], g_library[640], g_users_file[640];
static FunctionBindList* g_own_bind;

// Folder of the executable: where a server finds its files however it was started (service,
// shortcut, another working directory).
static void exe_folder(char* out, size_t cap)
{
    out[0] = '\0';
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)cap);
    if (n >= cap) out[0] = '\0';
#else
    ssize_t n = readlink("/proc/self/exe", out, cap - 1);
    out[n > 0 ? n : 0] = '\0';
#endif
    char* a = strrchr(out, '/'), * b = strrchr(out, '\\');
    if (b > a) a = b;
    if (a) *a = '\0'; else snprintf(out, cap, ".");
}

static int empty(const char* s) { return !s || !s[0]; }

static void default_users_file(AppStartConfig* c)
{
    if (!empty(c->Users.StorePath)) return;
    char exe[560];
    exe_folder(exe, sizeof exe);
    snprintf(g_users_file, sizeof g_users_file, "%s/appserver-users.json", exe);
    c->Users.StorePath = g_users_file;
}

AppStartConfig appstart_config_default(void)
{
    AppStartConfig c;
    memset(&c, 0, sizeof c);
    c.Media = appmedia_config_default();
    c.Realtime = rtv_config_default();
    c.Realtime.DirectPort = START_DIRECT_PORT;
    c.EnableUsers = 1;
    c.Users = appusers_config_default();
    c.Server = appserver_config_default();
    return c;
}

int appstart_attach(FunctionBindList* bind, const AppStartConfig* cfg, int* rtv_started)
{
    platform_init();   // before the first thread of the media and real-time parts; calling it again does nothing
    AppStartConfig c = cfg ? *cfg : appstart_config_default();
    if (!c.Realtime.LibraryPath || !c.Realtime.LibraryPath[0]) c.Realtime.LibraryPath = c.Media.LibraryPath;
    int media = appmedia_attach(bind, &c.Media);
    int rtv = rtv_attach(bind, &c.Realtime);
    if (rtv_started) *rtv_started = rtv;
    appstart_controller_init();
    if (bind)
    {
        // "start/file" before "start": the first registered route that matches answers.
        // The upload writes the body and parses the MP4 before answering: long lane.
        app_add_receiver_long(bind, "start/file", appstart_file_route);
        app_add_receiver_long(bind, "start/camera", appstart_camera_route);   // enumerating cameras may take seconds
        app_add_receiver_long(bind, "start/direct", appstart_direct_route);   // the camera choice enumerates devices
        app_add_receiver(bind, "start/room", appstart_room_route, true);
        app_add_receiver(bind, "ai", ai_route, true);                         // frames for AIs and their results (group 11)
        app_add_receiver_long(bind, "stream", appstream_route);                // a file path is copied into the library
        app_add_receiver(bind, "start", appstart_route, true);
    }
    return media;
}

AppServerInfo* appstart_server_create(const AppStartConfig* cfg, FunctionBindList* bind)
{
    platform_init();   // the host does not have to: the log, the users and the media part already need it
    AppStartConfig c = cfg ? *cfg : appstart_config_default();
    app_log_init(NULL);
    if (empty(c.Server.WebContentPath))
    {
        char exe[560];
        exe_folder(exe, sizeof exe);
        snprintf(g_web, sizeof g_web, "%s/web", exe);
        c.Server.WebContentPath = g_web;
    }
    if (empty(c.Media.LibraryPath))
    {
        snprintf(g_library, sizeof g_library, "%s/hls", c.Server.WebContentPath);
        c.Media.LibraryPath = g_library;
    }
    if (!gw_mkdir_p(c.Media.LibraryPath) || !gw_mkdir_p(c.Server.WebContentPath))
        app_log(APPLOG_WARN, "start", NULL, NULL, "could not create the folder %s\n", c.Media.LibraryPath);
    if (c.EnableUsers)
    {
        if (empty(c.Users.ApiPrefix)) c.Users.ApiPrefix = c.Server.Prefix;
        if (!c.Server.RequestGuard) c.Server.RequestGuard = appusers_guard;
    }

    FunctionBindList* list = bind ? bind : bind_list_create();
    if (!list) return 0;
    if (c.EnableUsers)
    {
        default_users_file(&c);
        if (!appusers_attach(list, &c.Users))
            app_log(APPLOG_ERROR, "start", NULL, NULL, "the users file %s could not be read: the protected routes stay closed\n", c.Users.StorePath);
    }
    if (appstart_attach(list, &c, NULL) == 0)
    {
        app_log(APPLOG_ERROR, "start", NULL, NULL, "could not open the video library in %s\n", c.Media.LibraryPath);
        appstart_detach(0);
        if (c.EnableUsers) appusers_detach();
        if (!bind) bind_list_release(list);
        return 0;
    }
    AppServerInfo* server = appserver_create(&c.Server, list);
    if (!server)
    {
        appstart_detach(0);
        if (c.EnableUsers) appusers_detach();
        if (!bind) bind_list_release(list);
        return 0;
    }
    if (!bind) g_own_bind = list;
    app_log(APPLOG_INFO, "start", NULL, NULL, "server on port %d; pages in %s; videos in %s; access %s\n", c.Server.Port, c.Server.WebContentPath,
            c.Media.LibraryPath, !c.EnableUsers || c.Users.PublicAccess ? "public" : "with login");
    return server;
}

int appstart_server_stop(AppServerInfo* server, int timeout_ms)
{
    int left = appstart_detach(timeout_ms);
    if (server) appserver_destroy(server);
    appusers_detach();
    if (g_own_bind) { bind_list_release(g_own_bind); g_own_bind = 0; }
    return left;
}

int appstart_detach(int timeout_ms)
{
    rtv_detach();
    return appmedia_detach(timeout_ms);
}
