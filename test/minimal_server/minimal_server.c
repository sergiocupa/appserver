//  The smallest server: every default of the appserver and the MediaGateway.
//
//      minimal_server [port] [web folder]
//
//  Without arguments: port 8080, pages in <executable folder>/web, videos in <web>/hls, users in
//  <executable folder>/appserver-users.json, direct session on port 5440. Nothing else is needed for
//  a first video:
//
//      POST /api/stream {"url":"file:C:/videos/a.mp4"}      recorded video, DASH in H.264
//      POST /api/stream {"url":"camera:"}                   the server's camera, WebRTC
//      POST /api/start/room                                 a room between browsers
//      POST /api/auth/setup {"name":"...","password":"..."} the administrator (from this machine)
//
//  The route "hello" shows how to add your own controller next to the ready ones; a route of yours
//  with the name of a ready one replaces it (here "ai", only as an example).

#include "appserver_start.h"
#include "xplatbase.h"
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>

static volatile sig_atomic_t g_stop;
static void on_signal(int s) { (void)s; g_stop = 1; }

static Element* hello(Message* message)
{
    message->Response = message_response_create_text(HTTP_STATUS_OK, "hello from my controller");
    return 0;
}

static Element* my_ai(Message* message)
{
    message->Response = message_response_create_text(HTTP_STATUS_OK, "my own ai route");
    return 0;
}

int main(int argc, char** argv)
{
    platform_init();

    // Only these lines are yours; with appstart_server_create(NULL, NULL) not even they are needed.
    AppStartConfig cfg = appstart_config_default();
    if (argc > 1) cfg.Server.Port = atoi(argv[1]);
    if (argc > 2) cfg.Server.WebContentPath = argv[2];
    if (getenv("MINIMAL_LOGIN")) cfg.Users.PublicAccess = 0;          // everything asks for login

    FunctionBindList* bind = bind_list_create();
    app_add_receiver(bind, "hello", hello, true);
    app_add_receiver(bind, "ai", my_ai, true);

    AppServerInfo* server = appstart_server_create(&cfg, bind);
    if (!server) { printf("the server did not start\n"); return 1; }
    printf("ready: http://127.0.0.1:%d\n", cfg.Server.Port); fflush(stdout);

    signal(SIGINT, on_signal); signal(SIGTERM, on_signal);
    while (!g_stop) xsleep_ms(200);
    appstart_server_stop(server, 30000);
    bind_list_release(bind);
    return 0;
}
