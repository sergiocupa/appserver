//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  First use of the appserver (docs/plano-primeiro-uso-appserver.html): one call attaches the
//  media library and the real-time video with their defaults, and the /api/start routes open a
//  session from what the client wants (a file today; camera, RTC client and room in the next
//  phases). Each answer carries the mode, the effective configuration, the state and the next
//  action, so the page only shows it and runs that action.
//
//  Folder Core/appserver/src/start/:
//    POST /api/start/file            upload (body = the file, X-File-Name): opens or reuses the
//                                    video's session and starts the DASH preparation
//    GET  /api/start/state/<id>      state of the session; only reads, never starts work
//    POST /api/start/prepare/<id>    explicit action: prepares (or retries) the session
//
//  Shortest usage: the whole server, with every default --
//      platform_init();
//      AppServerInfo* server = appstart_server_create(NULL, NULL);
//      ...                                        // http://<machine>:8080
//      appstart_server_stop(server, 30000);
//
//  To tune it: AppStartConfig cfg = appstart_config_default(); change what differs; pass &cfg.
//
//  Your own controllers: create the list, add them and pass it. The FIRST registered route that
//  matches answers, so a route of yours with the name of a ready one ("stream", "start/room")
//  replaces it, and every other ready route keeps working --
//      FunctionBindList* bind = bind_list_create();
//      app_add_receiver(bind, "orders", orders_route, true);      // /api/orders
//      appstart_server_create(NULL, bind);
//
//  In parts: appstart_attach(bind, &cfg) before your own appserver_create (with RequestGuard =
//  appusers_guard when access is not public), appstart_detach at the end. appmedia_attach,
//  rtv_attach and appusers_attach stay available for whoever wants only one of them.

#ifndef APPSERVER_START_H
#define APPSERVER_START_H

#include "appserver_media.h"
#include "appserver_realtime_video.h"
#include "appserver_users.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AppStartConfig
{
    AppMediaConfig  Media;        /* LibraryPath empty = <web folder>/hls */
    RtvConfig       Realtime;     /* LibraryPath empty = the same as Media.LibraryPath; direct session on port 5440 */
    /* From here on, only for appstart_server_create (appstart_attach leaves users and server to the host) */
    int             EnableUsers;  /* login routes (/api/auth) and the access guard; on */
    AppUsersConfig  Users;        /* StorePath empty = <executable folder>/appserver-users.json; PublicAccess on */
    AppServerConfig Server;       /* port 8080, prefix "api";
                                   * WebContentPath empty = <executable folder>/web (created if missing) */
} AppStartConfig;

/* Every default filled in (appmedia_config_default, rtv_config_default, appusers_config_default,
 * appserver_config_default) plus the direct session on port 5440. */
AppStartConfig appstart_config_default(void);

/* Attaches the media part, the real-time part and the /api/start routes. Returns the result of
 * appmedia_attach (1 ok, 2 unknown cut mode, 0 library not initialized); 'rtv_started' (may be
 * NULL) gets what rtv_attach returned. */
int  appstart_attach(FunctionBindList* bind, const AppStartConfig* cfg, int* rtv_started);

/* Creates the folders, attaches everything and starts the server. cfg NULL = the defaults; bind NULL
 * = a list of its own. Returns NULL when the server or the video library cannot start (the log says
 * why); a port already taken by the direct session only turns that part off. One per process. */
AppServerInfo* appstart_server_create(const AppStartConfig* cfg, FunctionBindList* bind);

/* Cancels what is being prepared (waiting up to timeout_ms), closes the live part, the login and the
 * server. Returns how many preparations did not leave in time. */
int  appstart_server_stop(AppServerInfo* server, int timeout_ms);

/* rtv_detach + appmedia_detach(timeout_ms). Returns how many preparations did not leave in time. */
int  appstart_detach(int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* APPSERVER_START_H */
