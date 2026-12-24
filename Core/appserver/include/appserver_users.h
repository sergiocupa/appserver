//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Simple user control for whoever hosts the appserver.
//
//  Rules:
//    - The first user is the administrator. It is created, and it signs in, only from this machine
//      (127.x / ::1).
//    - The administrator creates the other users, who may sign in from the network. A setting of
//      the administrator lets visitors create their own user ("public sign-up"; off by default).
//    - PublicAccess (configuration of the host, default on): everything answers without login.
//      Off: the API (except /<prefix>/auth and /<prefix>/health) and the protected static folders
//      ask for a session; the pages themselves stay public, so the login screen loads.
//
//  Storage: one JSON file (StorePath), outside the web folder. Passwords: salt + iterated SHA-256.
//  Sessions: in memory, by an HttpOnly cookie (it also goes with EventSource and video segments);
//  restarting the server signs everyone out.
//
//  Routes (/<prefix>/auth/...):
//    GET  status                    {publicAccess, needsSetup, allowSignup, local, user}
//    POST setup     {name,password} first user = administrator (this machine only)
//    POST login     {name,password}
//    POST logout
//    POST signup    {name,password} when public sign-up is on
//    GET  users                     administrator: users with their activity
//    POST users/create {name,password}
//    POST users/active {name,active}
//    POST settings  {allowSignup}
//
//  Usage: appusers_config_default, fill in, appusers_attach(bind, &cfg) before appserver_create,
//  and set AppServerConfig.RequestGuard = appusers_guard. appusers_detach at the end.

#ifndef APPSERVER_USERS_H
#define APPSERVER_USERS_H

#include "appserver.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AppUsersConfig
{
    const char* StorePath;        /* users file; required (keep it outside the web folder) */
    int         PublicAccess;     /* 1 = no login needed (default) */
    const char* ApiPrefix;        /* "api" (default) */
    const char* ProtectedStatic;  /* static folder that also asks for a session ("hls" default; NULL = none) */
    int         SessionHours;     /* session lifetime (default 12) */
} AppUsersConfig;

AppUsersConfig appusers_config_default(void);

/* Loads the users file and registers the routes. 1 = ok; 0 = the file exists but could not be read
 * (the routes answer 503 and the guard refuses everything that is protected). */
int  appusers_attach(FunctionBindList* bind, const AppUsersConfig* cfg);

/* For AppServerConfig.RequestGuard. */
int  appusers_guard(Message* request, void* args);

void appusers_detach(void);

#ifdef __cplusplus
}
#endif

#endif /* APPSERVER_USERS_H */
