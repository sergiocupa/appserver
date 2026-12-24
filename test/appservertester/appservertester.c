//  MIT License – Modified for Mandatory Attribution
//
//  Copyright(c) 2025 Sergio Paludo
//
//  github.com/sergiocupa
//
//  Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files,
//  to use, copy, modify, merge, publish, distribute, and sublicense the software, including for commercial purposes, provided that:
//
//     01. The original author’s credit is retained in all copies of the source code;
//     02. The original author’s credit is included in any code generated, derived, or distributed from this software, including templates, libraries, or code - generating scripts.
//
//  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED.
//
//  appservertester: the test host of the appserver. It only prepares and calls: reads the
//  configuration (appservertester.json and the environment), hands it to the appserver
//  (appmedia_attach, rtv_attach, appserver_create) and serves the test page in web/. The
//  coordination (video library, rooms, admission, moderation, live sessions) belongs to the
//  appserver.


#include "appserver.h"
#include "appserver_media.h"           // video library, sessions, devices, live HLS
#include "appserver_realtime_video.h"  // rooms, realtime WebRTC, direct session
#include "appserver_start.h"           // one attach for both + the first-use routes (/api/start)
#include "appserver_users.h"           // users, login and the access guard (/api/auth)
#include "../simulated_camera/test_camera.h"               // simulated camera (APPSERVERTESTER_CAMERA)
#include <string.h>
#include "yason.h"            // appservertester.json
#include <stdlib.h>

// Frees a tree read by yason_parse (yason has no call for it; same as the fragmenter's yb_free).
static void free_tree(Element* e)
{
    if (!e) return;
    for (int i = 0; i < e->Children.Count; i++) free_tree(e->Children.Items[i]);
    memop_free_raw(e->Children.Items);
    string_release(&e->Name);
    string_release(&e->Value);
    string_release(&e->Comment);
    memop_free_raw(e);
}



// Login: the appserver's user control (appserver_users.h). The fixed admin/admin that lived here
// is gone: the first user created on this machine is the administrator.

MessageEmitterCalback Notification;
void Notification_Result(ResourceBuffer* object)
{
    printf("Notified...");
}



// ---- configuration: appservertester.json next to the executable -------------------------------
// {"web": "<web content folder>", "port": 1234, "cutFiles": "recode|smart|copy",
//  "directPort": 5440, "directTls": 0, "directVideo": "<id>", "publicAccess": true}, all optional. A relative path is taken
// from the EXECUTABLE FOLDER, not from the working directory: started by a service, a script or a
// shortcut from another folder, the server came up and found no file at all. Without the file, or
// without "web", the content is the executable folder itself. The sessions output goes to <web>/hls.
//
// Environment (tests): APPSERVERTESTER_WEB replaces the web folder; REALTIME_VIDEO_LIBRARY replaces
// the realtime video library (the tests use their own -- the user's library is not touched);
// REALTIME_VIDEO_ACCELERATION=sw|hw chooses the live encoder; MEDIA_LEAK_WATCH=1 scans for leaks at
// the end of each session.
static char g_web[MAX_PATH];
static int  g_port = 1234;
static char g_cut_mode[16];
static long long g_min_free_mb = -1, g_library_max_mb = 0;   /* "minFreeMB", "libraryMaxMB" (-1 = the default) */
static int  g_media_process = -1, g_media_stall_ms = 0;       /* "mediaProcess": false = everything in one process; "mediaStallMs" (0 = the default) */
// direct session (WebRtc 6.9): "directPort" (0 = off), "directTls" (0/1), "directVideo" (id in the library)
static int  g_direct_port = 5440, g_direct_tls = 0;
// "publicAccess" (default true): everything answers without login. false: the API and the videos
// ask for a user (the pages stay public so the login screen loads).
static int  g_public_access = 1;
static char g_users_file[MAX_PATH + 40];   // <executable folder>/appservertester-users.json
static char g_direct_video[64];

static int is_absolute(const char* p)
{
    return p[0] == '/' || p[0] == '\\' || (p[0] && p[1] == ':');
}

// Executable path and absolute path: each system has its own call.
#ifdef _WIN32
  #define CFG_SEP "\\"
  static void exe_path(char* out, size_t n) { out[0] = '\0'; GetModuleFileNameA(NULL, out, (DWORD)n); }
  static void full_path(char* out, size_t n, const char* p)
  {
      if (!_fullpath(out, p, n)) snprintf(out, n, "%s", p);
  }
#else
  #include <unistd.h>
  #include <limits.h>
  #define CFG_SEP "/"
  static void exe_path(char* out, size_t n)
  {
      ssize_t k = readlink("/proc/self/exe", out, n - 1);
      out[k > 0 ? k : 0] = '\0';
  }
  static void full_path(char* out, size_t n, const char* p)
  {
      char real[PATH_MAX];
      snprintf(out, n, "%s", realpath(p, real) ? real : p);
  }
#endif

static void load_config(void)
{
    char exe[MAX_PATH] = { 0 };
    exe_path(exe, sizeof(exe));
    char* cut = strrchr(exe, '\\');
    char* cut2 = strrchr(exe, '/');
    if (cut2 > cut) cut = cut2;
    if (cut) *cut = '\0';   // executable folder

    char file[MAX_PATH + 32];   // the executable folder may already be MAX_PATH: room for the file name
    snprintf(file, sizeof(file), "%s" CFG_SEP "appservertester.json", exe);
    char web[MAX_PATH] = { 0 };
    int found = 0;

    char* text = 0; int len = 0;
    if (file_read_text(file, &text, &len) && text)
    {
        found = 1;
        Element* root = yason_parse(text, len, TREE_TYPE_JSON);
        if (root)
        {
            Element* w = yason_find_element(root, "web");
            if (w && w->Value.Length > 0) snprintf(web, sizeof(web), "%s", w->Value.Content);
            Element* p = yason_find_element(root, "port");
            if (p && p->Value.Length > 0 && atoi(p->Value.Content) > 0) g_port = atoi(p->Value.Content);
            Element* dp = yason_find_element(root, "directPort");
            if (dp && dp->Value.Length > 0) g_direct_port = atoi(dp->Value.Content);
            Element* dt = yason_find_element(root, "directTls");
            if (dt && dt->Value.Length > 0) g_direct_tls = atoi(dt->Value.Content) != 0 || !strcmp(dt->Value.Content, "true");
            Element* pa = yason_find_element(root, "publicAccess");
            if (pa && pa->Value.Length > 0) g_public_access = !strcmp(pa->Value.Content, "true") || !strcmp(pa->Value.Content, "1");
            Element* dv = yason_find_element(root, "directVideo");
            if (dv && dv->Value.Length > 0) snprintf(g_direct_video, sizeof(g_direct_video), "%s", dv->Value.Content);
            Element* c = yason_find_element(root, "cutFiles");
            if (c && c->Value.Length > 0) snprintf(g_cut_mode, sizeof(g_cut_mode), "%s", c->Value.Content);
            Element* mf = yason_find_element(root, "minFreeMB");
            if (mf && mf->Value.Length > 0) g_min_free_mb = atoll(mf->Value.Content);
            Element* lm = yason_find_element(root, "libraryMaxMB");
            if (lm && lm->Value.Length > 0) g_library_max_mb = atoll(lm->Value.Content);
            Element* mp = yason_find_element(root, "mediaProcess");
            if (mp && mp->Value.Length > 0) g_media_process = !strcmp(mp->Value.Content, "true") || !strcmp(mp->Value.Content, "1");
            Element* ms = yason_find_element(root, "mediaStallMs");
            if (ms && ms->Value.Length > 0) g_media_stall_ms = atoi(ms->Value.Content);
            free_tree(root);
        }
        else printf("WARNING: %s is not valid JSON; using the defaults\n", file);
        memop_free_raw(text);
    }

    /* APPSERVERTESTER_WEB replaces the web folder (the screen tests use their own, with sessions
     * they generate -- the user's library is not touched; like REALTIME_VIDEO_LIBRARY) */
    const char* web_env = getenv("APPSERVERTESTER_WEB");
    if (web_env && web_env[0]) snprintf(web, sizeof(web), "%s", web_env);

    char joined[MAX_PATH * 2];
    if (!web[0])                         snprintf(joined, sizeof(joined), "%s", exe);
    else if (is_absolute(web))           snprintf(joined, sizeof(joined), "%s", web);
    else                                 snprintf(joined, sizeof(joined), "%s" CFG_SEP "%s", exe, web);
    full_path(g_web, sizeof(g_web), joined);
    size_t n = strlen(g_web);
    while (n > 3 && (g_web[n - 1] == '\\' || g_web[n - 1] == '/')) g_web[--n] = '\0';

    printf("Configuration: %s (%s)\n", file, found ? "read" : "missing: defaults");
    // Users file next to the executable, NOT in the web folder (it would be served).
    snprintf(g_users_file, sizeof(g_users_file), "%s" CFG_SEP "appservertester-users.json", exe);
    printf("Web content: %s | port %d\n", g_web, g_port);
    printf("Access: %s | users: %s\n", g_public_access ? "public (no login needed)" : "login required", g_users_file);
    fflush(stdout);   // redirected output (service/journal): without this the line stayed in the buffer
}

// ---- shutdown (RELEASE.html, item 2.1.9) --------------------------------------------------------
// Ctrl+C, closing the window, shutting the machine down (Windows) or SIGINT/SIGTERM (Linux, service):
// the server stops the live part, cancels the preparations in progress and waits for them to leave
// -- each session becomes "cancelled", with no published output -- and only then exits. The process
// used to die at once: the session stayed "running" and the folder with half the output.
static volatile int g_stop = 0, g_finished = 0;
#ifdef _WIN32
static BOOL WINAPI on_stop(DWORD type)
{
    g_stop = 1;
    // Closing the window, logoff and shutdown kill the process as soon as this handler returns:
    // hold until main finishes the shutdown (Windows gives a few seconds).
    if (type == CTRL_CLOSE_EVENT || type == CTRL_LOGOFF_EVENT || type == CTRL_SHUTDOWN_EVENT)
        for (int i = 0; i < 100 && !g_finished; i++) Sleep(100);
    return TRUE;
}
static void prepare_stop(void) { SetConsoleCtrlHandler(on_stop, TRUE); }
#else
#include <signal.h>
static void on_signal(int s) { (void)s; g_stop = 1; }
static void prepare_stop(void)
{
    struct sigaction sa; memset(&sa, 0, sizeof(sa)); sa.sa_handler = on_signal; sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, 0); sigaction(SIGTERM, &sa, 0);
}
#endif

int main()
{
    platform_init();   // initializes memory_pool + the xplatbase thread hooks (auto-init was suppressed)
    load_config();

    char library[MAX_PATH + 8];
    snprintf(library, sizeof(library), "%s" CFG_SEP "hls", g_web);   // <web>/hls is served at /hls

    // The xplatbase leak monitor. NOTE: platform_init() above ALREADY calls mem_leak_watch_start(NULL).
    // What is missing is to trigger the scan, because the default thresholds (70%/90% of physical RAM)
    // make the automatic scan practically never happen. With
    //   set MEDIA_LEAK_WATCH=1
    // the scan runs at the END OF EACH session, which is the boundary that matters. How to read
    // mem_leak_watch.log: see mem_leak_watch.h (only size-class spans; frame buffers are LARGE blocks
    // -- for them the signal is the "memory" field of session.json; static variables show up as false
    // positives).
    int leak_scan = 0;
    {
        char* on = 0; size_t on_len = 0;
        if (_dupenv_s(&on, &on_len, "MEDIA_LEAK_WATCH") == 0 && on && on[0] == '1')
        {
            leak_scan = 1;
            printf("[mem] reachability scan at the end of each session (mem_leak_watch.log)\n");
        }
        if (on) free(on);
    }

    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);


    FunctionBindList* bind = bind_list_create();
    // One attach (appserver_start.h): media library (sessions under <web>/hls), preparation,
    // devices, live HLS; real-time video (rooms, WebRTC sessions, direct session); and the
    // first-use routes /api/start. Only what differs from the defaults is filled in.
    AppStartConfig start = appstart_config_default();
    start.Users.StorePath    = g_users_file;
    start.Users.PublicAccess = g_public_access;
    test_camera_install(getenv("APPSERVERTESTER_CAMERA"));
    start.Media.LibraryPath    = library;
    start.Media.PublicPrefix   = "/hls";
    start.Media.DefaultCutMode = g_cut_mode[0] ? g_cut_mode : NULL;
    start.Media.LeakScan       = leak_scan;
    if (g_min_free_mb >= 0) start.Media.MinFreeMB = g_min_free_mb;
    start.Media.LibraryMaxMB   = g_library_max_mb;
    if (g_media_process >= 0) start.Media.MediaProcess = g_media_process;
    if (g_media_stall_ms > 0) start.Media.MediaStallMs = g_media_stall_ms;
    const char* rt_library = getenv("REALTIME_VIDEO_LIBRARY");
    start.Realtime.LibraryPath  = rt_library && rt_library[0] ? rt_library : NULL;   // NULL = the media library
    start.Realtime.Acceleration = getenv("REALTIME_VIDEO_ACCELERATION");
    start.Realtime.DirectPort   = g_direct_port;
    start.Realtime.DirectTls    = g_direct_tls;
    start.Realtime.DirectVideo  = g_direct_video[0] ? g_direct_video : NULL;
    {   // live video settings, for the tests: REALTIME_VIDEO_SIZE=1280x720, _FPS, _BITRATE, _FORWARD=1
        const char* z = getenv("REALTIME_VIDEO_SIZE"), * f = getenv("REALTIME_VIDEO_FPS"), * r = getenv("REALTIME_VIDEO_BITRATE"), * w = getenv("REALTIME_VIDEO_FORWARD");
        if (z) sscanf(z, "%dx%d", &start.Realtime.Video.Width, &start.Realtime.Video.Height);
        if (f) start.Realtime.Video.Fps = atoi(f);
        if (r) start.Realtime.Video.BitrateMax = (unsigned)atoi(r);
        if (w) start.Realtime.Video.ForwardH264 = atoi(w);
    }

    Notification = app_add_emitter(bind, "service/notification");

    AppServerConfig cfg = start.Server;
    cfg.AgentName           = "video-service";
    cfg.Port                = g_port;
    cfg.Prefix              = "api";
    cfg.WebContentPath      = g_web;
    cfg.EnableHealthMonitor = true;   // with the health panel: the web page has the health-box
    // Battery device: pool in economy mode; the video jobs ask for performance while they run.
    cfg.PoolProfile          = POOL_PERFIL_ECONOMIA;
    start.Server = cfg;
    AppServerInfo* server = appstart_server_create(&start, bind);
    if (!server) printf("ERROR: the server did not start (see the log)\n");
    prepare_stop();

    while (!g_stop)
        Sleep(200);

    printf("[server] shutting down: stopping the live part and cancelling the preparations in progress...\n"); fflush(stdout);
    {
        int left = appstart_server_stop(server, 30000);   // live part first; each session being prepared becomes "cancelled"
        if (left) printf("[server] %d preparation(s) did not leave in 30 s\n", left);
    }
    appserver_shutdown();
    printf("[server] finished\n"); fflush(stdout);
    g_finished = 1;
    return 0;
}
