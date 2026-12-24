//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Simple user control (see appserver_users.h). Everything here is under one lock: the file is
//  small, the operations are few and none of them waits on the network.

#include "appserver_users.h"
#include "appserver_log.h"
#include "crypto/wrtc_crypto.h"   // random, SHA-256, constant-time compare (BoringSSL behind it)
#include "yason.h"
#include "yason_build.h"
#include "thread_handler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <strings.h>
#define _strnicmp strncasecmp
#endif

#define MAX_USERS     256
#define MAX_SESSIONS  512
#define NAME_MAX_LEN  32
#define PASS_MIN_LEN  6
#define HASH_ROUNDS   50000
#define COOKIE_NAME   "appsession"

typedef struct
{
    char      name[NAME_MAX_LEN + 1];
    char      salt[33];          // 16 bytes, hex
    char      hash[65];          // 32 bytes, hex
    int       admin, active;
    long long created, last_login;
    char      created_by[NAME_MAX_LEN + 1];
    char      last_address[64];
    int       logins;
} User;

typedef struct
{
    char      token[65];
    char      user[NAME_MAX_LEN + 1];
    long long expires, last_seen;
    char      address[64];
} Session;

static struct
{
    int       ready, broken;
    xmutex_t  lock;
    AppUsersConfig cfg;
    char      store[1024], prefix[32], protected_static[64];
    int       allow_signup;
    User      users[MAX_USERS];
    int       count;
    Session   sessions[MAX_SESSIONS];
} G;

// ---- small helpers -------------------------------------------------------------------------------

static long long now_s(void) { return (long long)time(NULL); }

static void hex(const unsigned char* in, size_t n, char* out)
{
    static const char* d = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[i * 2] = d[in[i] >> 4]; out[i * 2 + 1] = d[in[i] & 15]; }
    out[n * 2] = '\0';
}

static int valid_name(const char* s)
{
    size_t n = s ? strlen(s) : 0;
    if (n < 1 || n > NAME_MAX_LEN) return 0;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]) && s[i] != '_' && s[i] != '-' && s[i] != '.') return 0;
    return 1;
}

static int same_name(const char* a, const char* b)
{
#ifdef _WIN32
    return _stricmp(a, b) == 0;
#else
    return strcasecmp(a, b) == 0;
#endif
}

static void password_hash(const char* salt_hex, const char* password, char out_hex[65])
{
    size_t np = strlen(password), ns = strlen(salt_hex);
    size_t cap = 32 + ns + np;
    unsigned char* buf = (unsigned char*)malloc(cap);
    unsigned char h[32];
    if (!buf) { out_hex[0] = '\0'; return; }
    memcpy(buf, salt_hex, ns); memcpy(buf + ns, password, np);
    wrtc_sha256(buf, ns + np, h);
    for (int i = 1; i < HASH_ROUNDS; i++)
    {
        memcpy(buf, h, 32); memcpy(buf + 32, salt_hex, ns); memcpy(buf + 32 + ns, password, np);
        wrtc_sha256(buf, cap, h);
    }
    memset(buf, 0, cap);
    free(buf);
    hex(h, 32, out_hex);
}

static int password_ok(const User* u, const char* password)
{
    char h[65];
    password_hash(u->salt, password, h);
    return h[0] && wrtc_equal_constant_time(h, u->hash, 64);
}

static void set_password(User* u, const char* password)
{
    unsigned char s[16];
    wrtc_random(s, sizeof s);
    hex(s, sizeof s, u->salt);
    password_hash(u->salt, password, u->hash);
}

// Address of the client without the port: "1.2.3.4:5678" -> "1.2.3.4", "[::1]:5678" -> "::1".
static void address_of(Message* m, char* out, size_t n)
{
    const char* r = app_request_address(m);
    if (r[0] == '[')
    {
        const char* e = strchr(r, ']');
        snprintf(out, n, "%.*s", e ? (int)(e - r - 1) : (int)strlen(r + 1), r + 1);
        return;
    }
    const char* c = strchr(r, ':');
    if (c && !strchr(c + 1, ':')) snprintf(out, n, "%.*s", (int)(c - r), r);   // IPv4 with port
    else snprintf(out, n, "%s", r);                                            // bare IPv6 or no port
}

// The request comes from this machine.
static int is_local(Message* m)
{
    char a[64];
    address_of(m, a, sizeof a);
    return strncmp(a, "127.", 4) == 0 || strcmp(a, "::1") == 0 || strncmp(a, "::ffff:127.", 11) == 0;
}

static User* find_user(const char* name)
{
    for (int i = 0; i < G.count; i++) if (same_name(G.users[i].name, name)) return &G.users[i];
    return 0;
}

static int has_admin(void)
{
    for (int i = 0; i < G.count; i++) if (G.users[i].admin) return 1;
    return 0;
}

// ---- file ----------------------------------------------------------------------------------------

static Element* child(Element* e, const char* name)
{
    for (int i = 0; e && i < e->Children.Count; i++)
    {
        Element* c = (Element*)e->Children.Items[i];
        if (c && c->Name.Content && strcmp(c->Name.Content, name) == 0) return c;
    }
    return 0;
}
static const char* text_of(Element* e) { return e && e->Value.Content ? e->Value.Content : ""; }
static long long int_of(Element* e) { return e && e->Value.Content ? atoll(e->Value.Content) : 0; }
static int bool_of(Element* e) { const char* t = text_of(e); return !strcmp(t, "true") || !strcmp(t, "1"); }

// 1 = loaded (or no file yet); 0 = the file exists and is not valid.
static int load(void)
{
    G.count = 0; G.allow_signup = 0;
    char* text = 0; int len = 0;
    if (!file_read_text(G.store, &text, &len) || !text) return 1;   // first start: no users
    Element* root = yason_parse(text, len, TREE_TYPE_JSON);
    memop_free_raw(text);
    if (!root) return 0;
    G.allow_signup = bool_of(child(root, "allowSignup"));
    Element* list = child(root, "users");
    for (int i = 0; list && i < list->Children.Count && G.count < MAX_USERS; i++)
    {
        Element* e = (Element*)list->Children.Items[i];
        User* u = &G.users[G.count];
        memset(u, 0, sizeof *u);
        snprintf(u->name, sizeof u->name, "%s", text_of(child(e, "name")));
        snprintf(u->salt, sizeof u->salt, "%s", text_of(child(e, "salt")));
        snprintf(u->hash, sizeof u->hash, "%s", text_of(child(e, "hash")));
        if (!valid_name(u->name) || strlen(u->hash) != 64) continue;
        u->admin = bool_of(child(e, "admin"));
        u->active = bool_of(child(e, "active"));
        u->created = int_of(child(e, "created"));
        u->last_login = int_of(child(e, "lastLogin"));
        u->logins = (int)int_of(child(e, "logins"));
        snprintf(u->created_by, sizeof u->created_by, "%s", text_of(child(e, "createdBy")));
        snprintf(u->last_address, sizeof u->last_address, "%s", text_of(child(e, "lastAddress")));
        G.count++;
    }
    yb_free(root);
    return 1;
}

// Writes a temporary file and swaps it in: the file is never left half written.
static int save(void)
{
    Element* root = yb_root_object();
    yb_bool(root, "allowSignup", G.allow_signup);
    Element* list = yb_array(root, "users");
    for (int i = 0; i < G.count; i++)
    {
        User* u = &G.users[i];
        Element* e = yb_array_object(list);
        yb_str(e, "name", u->name);
        yb_str(e, "salt", u->salt);
        yb_str(e, "hash", u->hash);
        yb_bool(e, "admin", u->admin);
        yb_bool(e, "active", u->active);
        yb_int(e, "created", u->created);
        yb_str(e, "createdBy", u->created_by);
        yb_int(e, "lastLogin", u->last_login);
        yb_str(e, "lastAddress", u->last_address);
        yb_int(e, "logins", u->logins);
    }
    StringX* s = yb_render(root);
    yb_free(root);
    if (!s) return 0;
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", G.store);
    FILE* f = 0;
    int ok = fopen_s(&f, tmp, "wb") == 0 && f;
    if (ok) { ok = fwrite(s->Content, 1, (size_t)s->Length, f) == (size_t)s->Length; ok = (fclose(f) == 0) && ok; }
    yb_free_render(s);
#ifdef _WIN32
    if (ok) ok = MoveFileExA(tmp, G.store, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    if (ok) ok = rename(tmp, G.store) == 0;
#endif
    if (!ok) { remove(tmp); app_log(APPLOG_WARN, "users", NULL, NULL, "could not write %s\n", G.store); }
    return ok;
}

// ---- sessions ------------------------------------------------------------------------------------

static Session* session_of(Message* m)
{
    for (int i = 0; i < m->Fields.Count; i++)
    {
        MessageField* f = (MessageField*)m->Fields.Items[i];
        if (!f || f->Name.Length != 6 || _strnicmp(f->Name.Content, "cookie", 6) != 0 || f->Raw.Length <= 0) continue;
        const char* p = f->Raw.Content;
        const char* end = p + f->Raw.Length;
        size_t key = strlen(COOKIE_NAME);
        while (p < end)
        {
            while (p < end && (*p == ' ' || *p == ';')) p++;
            const char* q = p;
            while (q < end && *q != ';') q++;
            if ((size_t)(q - p) == key + 1 + 64 && !strncmp(p, COOKIE_NAME "=", key + 1))
            {
                long long now = now_s();
                for (int k = 0; k < MAX_SESSIONS; k++)
                {
                    Session* s = &G.sessions[k];
                    if (s->token[0] && s->expires > now && wrtc_equal_constant_time(s->token, p + key + 1, 64))
                    {
                        User* u = find_user(s->user);
                        if (!u || !u->active) { memset(s, 0, sizeof *s); return 0; }
                        return s;
                    }
                }
            }
            p = q;
        }
    }
    return 0;
}

static Session* session_new(const char* user, Message* m)
{
    long long now = now_s();
    Session* slot = 0;
    for (int k = 0; k < MAX_SESSIONS && !slot; k++)
        if (!G.sessions[k].token[0] || G.sessions[k].expires <= now) slot = &G.sessions[k];
    if (!slot)   // all in use: the one idle the longest gives way
    {
        slot = &G.sessions[0];
        for (int k = 1; k < MAX_SESSIONS; k++) if (G.sessions[k].last_seen < slot->last_seen) slot = &G.sessions[k];
    }
    memset(slot, 0, sizeof *slot);
    unsigned char t[32];
    wrtc_random(t, sizeof t);
    hex(t, sizeof t, slot->token);
    snprintf(slot->user, sizeof slot->user, "%s", user);
    slot->expires = now + (long long)G.cfg.SessionHours * 3600;
    slot->last_seen = now;
    address_of(m, slot->address, sizeof slot->address);
    return slot;
}

static void sessions_drop_user(const char* user)
{
    for (int k = 0; k < MAX_SESSIONS; k++)
        if (G.sessions[k].token[0] && same_name(G.sessions[k].user, user)) memset(&G.sessions[k], 0, sizeof G.sessions[k]);
}

// ---- guard ---------------------------------------------------------------------------------------

static int seg_is(Message* m, int i, const char* s)
{
    if (i >= m->Route.Count) return 0;
    StringX* x = (StringX*)m->Route.Items[i];
    return x->Length == (int)strlen(s) && memcmp(x->Content, s, x->Length) == 0;
}

int appusers_guard(Message* request, void* args)
{
    (void)args;
    if (!G.ready || !request || request->Route.Count == 0) return 0;
    int needs = 0;
    if (seg_is(request, 0, G.prefix))
        needs = !seg_is(request, 1, "auth") && !seg_is(request, 1, "health") && !G.cfg.PublicAccess;
    else if (G.protected_static[0] && seg_is(request, 0, G.protected_static))
        needs = !G.cfg.PublicAccess;

    thread_mutex_lock_inline(&G.lock);
    Session* s = session_of(request);
    if (s) { s->last_seen = now_s(); address_of(request, s->address, sizeof s->address); }
    int refused = needs && (!s || G.broken) ? HTTP_STATUS_UNAUTHORIZED : 0;
    thread_mutex_unlock_inline(&G.lock);
    return refused;
}

// ---- routes --------------------------------------------------------------------------------------

static void respond(Message* m, Element* root, int status, const char* cookie)
{
    StringX* s = yb_render(root);
    yb_free(root);
    if (!s) { m->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "render failed"); return; }
    m->Response = message_response_create_content(status, APPLICATION_JSON, s->Content, (int)s->Length);
    yb_free_render(s);
    if (cookie && m->Response)
    {
        message_field_list_add_v(&m->Response->Fields, "Set-Cookie", cookie);
    }
}

static void fail(Message* m, int status, const char* text)
{
    Element* root = yb_root_object();
    yb_bool(root, "ok", 0);
    yb_str(root, "error", text);
    respond(m, root, status, 0);
}

static const char* body_text(Message* m, const char* a, const char* b)
{
    Element* obj = (Element*)m->Object;
    Element* e = obj ? child(obj, a) : 0;
    if (!e && b && obj) e = child(obj, b);
    return text_of(e);
}

static int body_bool(Message* m, const char* name)
{
    Element* obj = (Element*)m->Object;
    return bool_of(obj ? child(obj, name) : 0);
}

static void user_json(Element* parent, const char* key, const User* u)
{
    Element* e = yb_object(parent, key);
    yb_str(e, "name", u->name);
    yb_bool(e, "admin", u->admin);
}

static void status_route(Message* m, Session* s)
{
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    yb_bool(root, "publicAccess", G.cfg.PublicAccess);
    yb_bool(root, "needsSetup", !has_admin());
    yb_bool(root, "allowSignup", G.allow_signup);
    yb_bool(root, "local", is_local(m));
    User* u = s ? find_user(s->user) : 0;
    if (u) user_json(root, "user", u);
    respond(m, root, HTTP_STATUS_OK, 0);
}

static void signed_in(Message* m, User* u)
{
    u->last_login = now_s();
    u->logins++;
    address_of(m, u->last_address, sizeof u->last_address);
    save();
    Session* s = session_new(u->name, m);
    char cookie[256];
    snprintf(cookie, sizeof cookie, COOKIE_NAME "=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=%d",
             s->token, G.cfg.SessionHours * 3600);
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    user_json(root, "user", u);
    respond(m, root, HTTP_STATUS_OK, cookie);
}

// New user. 'by' = who created it ("setup", "public" or the administrator's name).
static User* create_user(Message* m, const char* name, const char* password, int admin, const char* by)
{
    if (!valid_name(name)) { fail(m, HTTP_STATUS_BAD_REQUEST, "Name: 1 to 32 letters, digits, '.', '_' or '-'."); return 0; }
    if (strlen(password) < PASS_MIN_LEN) { fail(m, HTTP_STATUS_BAD_REQUEST, "Password: at least 6 characters."); return 0; }
    if (find_user(name)) { fail(m, HTTP_STATUS_CONFLICT, "This name is already in use."); return 0; }
    if (G.count >= MAX_USERS) { fail(m, HTTP_STATUS_CONFLICT, "User limit reached."); return 0; }
    User* u = &G.users[G.count];
    memset(u, 0, sizeof *u);
    snprintf(u->name, sizeof u->name, "%s", name);
    set_password(u, password);
    u->admin = admin;
    u->active = 1;
    u->created = now_s();
    snprintf(u->created_by, sizeof u->created_by, "%s", by);
    G.count++;
    if (!save()) { G.count--; fail(m, HTTP_STATUS_INTERNAL_ERROR, "Could not save the users file."); return 0; }
    app_log(APPLOG_INFO, "users", NULL, NULL, "'%s' created by %s%s\n", name, by, admin ? " (administrator)" : "");
    return u;
}

static void users_route(Message* m)
{
    long long now = now_s();
    Element* root = yb_root_object();
    yb_bool(root, "ok", 1);
    yb_bool(root, "allowSignup", G.allow_signup);
    yb_bool(root, "publicAccess", G.cfg.PublicAccess);
    Element* list = yb_array(root, "users");
    for (int i = 0; i < G.count; i++)
    {
        User* u = &G.users[i];
        int online = 0; long long seen = 0; char addr[64] = { 0 };
        for (int k = 0; k < MAX_SESSIONS; k++)
        {
            Session* s = &G.sessions[k];
            if (!s->token[0] || s->expires <= now || !same_name(s->user, u->name)) continue;
            online++;
            if (s->last_seen > seen) { seen = s->last_seen; snprintf(addr, sizeof addr, "%s", s->address); }
        }
        Element* e = yb_array_object(list);
        yb_str(e, "name", u->name);
        yb_bool(e, "admin", u->admin);
        yb_bool(e, "active", u->active);
        yb_int(e, "created", u->created);
        yb_str(e, "createdBy", u->created_by);
        yb_int(e, "lastLogin", u->last_login);
        yb_int(e, "logins", u->logins);
        yb_int(e, "sessions", online);
        yb_int(e, "lastSeen", seen);
        yb_str(e, "address", seen ? addr : u->last_address);
    }
    yb_int(root, "now", now);
    respond(m, root, HTTP_STATUS_OK, 0);
}

static Element* auth_route(Message* m)
{
    if (!m) return 0;
    int base = -1;
    for (int i = 0; i < m->Route.Count && base < 0; i++) if (seg_is(m, i, "auth")) base = i;
    char action[32] = { 0 }, sub[32] = { 0 };
    if (base >= 0 && base + 1 < m->Route.Count)
    {
        StringX* a = (StringX*)m->Route.Items[base + 1];
        snprintf(action, sizeof action, "%.*s", (int)a->Length, a->Content);
    }
    if (base >= 0 && base + 2 < m->Route.Count)
    {
        StringX* b = (StringX*)m->Route.Items[base + 2];
        snprintf(sub, sizeof sub, "%.*s", (int)b->Length, b->Content);
    }

    thread_mutex_lock_inline(&G.lock);
    if (G.broken) { fail(m, HTTP_STATUS_SERVICE_UNAVAILABLE, "The users file could not be read; fix or remove it and restart."); goto done; }
    Session* s = session_of(m);
    User* me = s ? find_user(s->user) : 0;
    int local = is_local(m);

    if (!strcmp(action, "status")) status_route(m, s);
    else if (!strcmp(action, "setup"))
    {
        if (has_admin()) fail(m, HTTP_STATUS_CONFLICT, "The administrator already exists.");
        else if (!local) fail(m, HTTP_STATUS_FORBIDDEN, "The administrator is created only on the server machine.");
        else
        {
            User* u = create_user(m, body_text(m, "name", "UserName"), body_text(m, "password", "Password"), 1, "setup");
            if (u) signed_in(m, u);
        }
    }
    else if (!strcmp(action, "login"))
    {
        User* u = find_user(body_text(m, "name", "UserName"));
        const char* pw = body_text(m, "password", "Password");
        if (!u || !password_ok(u, pw)) fail(m, HTTP_STATUS_UNAUTHORIZED, "Invalid user or password.");
        else if (!u->active) fail(m, HTTP_STATUS_FORBIDDEN, "This user is disabled. Ask the administrator.");
        else if (u->admin && !local) fail(m, HTTP_STATUS_FORBIDDEN, "The administrator signs in only on the server machine.");
        else signed_in(m, u);
    }
    else if (!strcmp(action, "logout"))
    {
        if (s) memset(s, 0, sizeof *s);
        Element* root = yb_root_object();
        yb_bool(root, "ok", 1);
        respond(m, root, HTTP_STATUS_OK, COOKIE_NAME "=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0");
    }
    else if (!strcmp(action, "signup"))
    {
        if (!has_admin()) fail(m, HTTP_STATUS_CONFLICT, "The server has no administrator yet.");
        else if (!G.allow_signup) fail(m, HTTP_STATUS_FORBIDDEN, "Creating users is closed. Ask the administrator.");
        else
        {
            User* u = create_user(m, body_text(m, "name", "UserName"), body_text(m, "password", "Password"), 0, "public");
            if (u) signed_in(m, u);
        }
    }
    else if (!me || !me->admin || !local)
        fail(m, me && me->admin ? HTTP_STATUS_FORBIDDEN : HTTP_STATUS_UNAUTHORIZED,
             "Administrator only, on the server machine.");
    else if (!strcmp(action, "users") && !sub[0]) users_route(m);
    else if (!strcmp(action, "users") && !strcmp(sub, "create"))
    {
        User* u = create_user(m, body_text(m, "name", 0), body_text(m, "password", 0), 0, me->name);
        if (u) users_route(m);
    }
    else if (!strcmp(action, "users") && !strcmp(sub, "active"))
    {
        User* u = find_user(body_text(m, "name", 0));
        if (!u) fail(m, HTTP_STATUS_NOT_FOUND, "User not found.");
        else if (u->admin) fail(m, HTTP_STATUS_BAD_REQUEST, "The administrator cannot be disabled.");
        else
        {
            u->active = body_bool(m, "active");
            if (!u->active) sessions_drop_user(u->name);   // disabled: signed out at once
            save();
            app_log(APPLOG_INFO, "users", NULL, NULL, "'%s' %s by %s\n", u->name, u->active ? "enabled" : "disabled", me->name);
            users_route(m);
        }
    }
    else if (!strcmp(action, "settings"))
    {
        G.allow_signup = body_bool(m, "allowSignup");
        save();
        app_log(APPLOG_INFO, "users", NULL, NULL, "public sign-up %s by %s\n", G.allow_signup ? "open" : "closed", me->name);
        users_route(m);
    }
    else fail(m, HTTP_STATUS_NOT_FOUND, "Unknown action.");
done:
    thread_mutex_unlock_inline(&G.lock);
    return 0;
}

// ---- public API ----------------------------------------------------------------------------------

AppUsersConfig appusers_config_default(void)
{
    AppUsersConfig c;
    memset(&c, 0, sizeof c);
    c.PublicAccess = 1;
    c.ApiPrefix = "api";
    c.ProtectedStatic = "hls";
    c.SessionHours = 12;
    return c;
}

int appusers_attach(FunctionBindList* bind, const AppUsersConfig* cfg)
{
    if (!G.ready) { thread_mutex_init_inline(&G.lock); G.ready = 1; }
    thread_mutex_lock_inline(&G.lock);
    G.cfg = cfg ? *cfg : appusers_config_default();
    if (G.cfg.SessionHours <= 0) G.cfg.SessionHours = 12;
    snprintf(G.store, sizeof G.store, "%s", G.cfg.StorePath ? G.cfg.StorePath : "");
    snprintf(G.prefix, sizeof G.prefix, "%s", G.cfg.ApiPrefix && G.cfg.ApiPrefix[0] ? G.cfg.ApiPrefix : "api");
    snprintf(G.protected_static, sizeof G.protected_static, "%s", G.cfg.ProtectedStatic ? G.cfg.ProtectedStatic : "");
    memset(G.sessions, 0, sizeof G.sessions);
    G.broken = !G.store[0] || !load();
    if (G.broken) app_log(APPLOG_WARN, "users", NULL, NULL, "users file '%s' missing in the configuration or invalid\n", G.store);
    else app_log(APPLOG_INFO, "users", NULL, NULL, "%d user(s); %s; public sign-up %s\n", G.count,
                G.cfg.PublicAccess ? "public access (no login needed)" : "login required",
                G.allow_signup ? "open" : "closed");
    int ok = !G.broken;
    thread_mutex_unlock_inline(&G.lock);
    if (bind) app_add_receiver(bind, "auth", auth_route, true);
    return ok;
}

void appusers_detach(void)
{
    if (!G.ready) return;
    thread_mutex_lock_inline(&G.lock);
    memset(G.sessions, 0, sizeof G.sessions);
    thread_mutex_unlock_inline(&G.lock);
}
