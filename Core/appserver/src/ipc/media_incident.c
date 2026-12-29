#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Incidents of the media process (see media_incident.h).

#include "media_incident.h"
#include "appserver_log.h"
#include "yason_build.h"
#include "gw_base.h"
#include "gw_path.h"
#include "xplatbase.h"
#include "thread_handler.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/time.h>
#endif

#define LINES     40
#define LINE      320
#define AFFECTED  64
#define OPEN_MAX  4             /* incidents still changing; an older one stays as it is on the disk */
#define STACK     8192

typedef struct Item
{
    uint64_t key;
    int      back;
    int      after_ms;
    char     kind[12], session[80], source[400], codec[16], work[12], encoder[120];
} Item;

typedef struct Incident
{
    MediaIncidentSummary s;     /* the counts are made when read */
    char     at[32];
    long     pid;
    int      start, failure, wait_ms, dump, text;
    double   up_s;
    char     pool[160];
    int      instances;
    uint64_t began;
    int      alone;             /* one session: the process went on */
    int      n, more;           /* affected; and how many did not fit */
    Item     item[AFFECTED];
    int      lines;
    char     line[LINES][LINE];
    char     stack[STACK];
    int      dirty, told;
} Incident;

struct MediaIncidents
{
    xmutex_t  lock;             /* everything but the files */
    xmutex_t  files;            /* taken before 'lock' */
    char      dir[1024];
    Incident* open[OPEN_MAX];   /* newest first */
    char      ring[LINES][LINE];
    int       next, count;
    char      newest[20];       /* the last id given, here or by a server before */
};

static void stamp(char id[32], char at[32])
{
    int y, mo, d, h, mi, s, ms;
#ifdef _WIN32
    SYSTEMTIME t;
    GetLocalTime(&t);
    y = t.wYear; mo = t.wMonth; d = t.wDay; h = t.wHour; mi = t.wMinute; s = t.wSecond; ms = t.wMilliseconds;
#else
    struct timeval tv;
    struct tm t;
    gettimeofday(&tv, NULL);
    localtime_r(&tv.tv_sec, &t);
    y = t.tm_year + 1900; mo = t.tm_mon + 1; d = t.tm_mday; h = t.tm_hour; mi = t.tm_min; s = t.tm_sec; ms = (int)(tv.tv_usec / 1000);
#endif
    snprintf(id, 32, "%04d%02d%02d-%02d%02d%02d-%03d", y, mo, d, h, mi, s, ms);
    snprintf(at, 32, "%04d-%02d-%02dT%02d:%02d:%02d.%03d", y, mo, d, h, mi, s, ms);
}

// ---- files ---------------------------------------------------------------------------------------

static int is_id(const char* t)          /* 20261222-231501-123 */
{
    for (int i = 0; i < 19; i++)
        if (i == 8 || i == 15 ? t[i] != '-' : t[i] < '0' || t[i] > '9') return 0;
    return t[19] == '.' || t[19] == '\0';
}

typedef struct Names { char (*id)[20]; int n, cap; const char* dir; int stale; } Names;

static void on_name(void* user, const char* name, int is_dir)
{
    Names* k = (Names*)user;
    if (is_dir) return;
    if (k->stale && !strncmp(name, "pid-", 4))          /* of a server that ended before taking them */
    {
        char p[1400];
        snprintf(p, sizeof p, "%s/%s", k->dir, name);
        remove(p);
        return;
    }
    if (strlen(name) < 20 || !is_id(name)) return;
    for (int i = 0; i < k->n; i++) if (!strncmp(k->id[i], name, 19)) return;
    if (k->n == k->cap)
    {
        int cap = k->cap ? k->cap * 2 : 32;
        char (*b)[20] = GW_CALLOC((size_t)cap, sizeof *b);
        if (!b) return;
        if (k->n) memcpy(b, k->id, (size_t)k->n * sizeof *b);
        GW_FREE(k->id);
        k->id = b;
        k->cap = cap;
    }
    memcpy(k->id[k->n], name, 19);
    k->id[k->n++][19] = '\0';
}

/* The ids only grow, or the newest incident would be the first one deleted: the clock may have been set back
 * (or two fell in the same millisecond). 'at' keeps the real time. */
static void after(char id[32], const char newest[20])
{
    snprintf(id, 32, "%s", newest);
    for (int i = 18; i > 8; i--)
    {
        if (id[i] == '-') continue;
        if (id[i] != '9') { id[i]++; return; }
        id[i] = '0';
    }
}

static int newer(const void* a, const void* b) { return strcmp((const char*)b, (const char*)a); }

/* Newest first; GW_FREE(id). */
static Names names(const char* dir, int stale)
{
    Names k = { NULL, 0, 0, dir, stale };
    gw_dir_list(dir, on_name, &k);
    if (k.n > 1) qsort(k.id, (size_t)k.n, sizeof *k.id, newer);
    return k;
}

static void prune(MediaIncidents* m)
{
    static const char* const ext[] = { "json", "dmp", "txt", "part" };
    Names k = names(m->dir, 0);
    for (int i = MEDIA_INCIDENTS_KEEP; i < k.n; i++)
        for (int e = 0; e < 4; e++)
        {
            char p[1200];
            snprintf(p, sizeof p, "%s/%s.%s", m->dir, k.id[i], ext[e]);
            remove(p);
        }
    GW_FREE(k.id);
}

static int replace(const char* from, const char* to)
{
#ifdef _WIN32
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return rename(from, to) == 0;
#endif
}

static char* read_all(const char* path, size_t max, size_t* n)
{
    FILE* f = gw_fopen_rb(path);
    char* b = f ? (char*)GW_ALLOC(max + 1) : NULL;
    *n = b ? fread(b, 1, max, f) : 0;
    if (b) b[*n] = '\0';
    if (f) fclose(f);
    return b;
}

static int adopt(MediaIncidents* m, long pid, const char* id, const char* ext)
{
    char a[1200], b[1200];
    snprintf(a, sizeof a, "%s/pid-%ld.%s", m->dir, pid, ext);
    snprintf(b, sizeof b, "%s/%s.%s", m->dir, id, ext);
    return gw_file_exists(a) && replace(a, b);
}

// ---- JSON ----------------------------------------------------------------------------------------

static const char* const BACK[] = { "pending", "back", "lost", "closed" };

static void count(const Incident* x, MediaIncidentSummary* s)
{
    *s = x->s;
    s->Sessions = x->n + x->more;
    s->Back = s->Lost = 0;
    for (int i = 0; i < x->n; i++) { s->Back += x->item[i].back == MEDIA_BACK_YES; s->Lost += x->item[i].back == MEDIA_BACK_NO; }
}

static void str(Element* e, const char* name, const char* v) { if (v && v[0]) yb_str(e, name, v); }

/* With the lock. */
static StringX* render(const Incident* x)
{
    char name[48];
    Element* r = yb_root_object();
    yb_str(r, "id", x->s.Id);
    yb_str(r, "at", x->at);
    yb_str(r, "kind", x->s.Kind);
    yb_str(r, "cause", x->s.Cause);
    yb_int(r, "pid", x->pid);
    yb_int(r, "start", x->start);
    yb_num(r, "upSeconds", x->up_s, 1);
    str(r, "poolInstance", x->pool);
    if (x->pool[0]) yb_int(r, "poolInstances", x->instances);
    if (!x->alone)
    {
        yb_int(r, "failure", x->failure);
        yb_int(r, "waitMs", x->wait_ms);
        if (x->s.RestartMs >= 0) yb_int(r, "restartMs", x->s.RestartMs);
    }
    if (x->dump) { snprintf(name, sizeof name, "%s.dmp", x->s.Id); yb_str(r, "dump", name); }
    if (x->text) { snprintf(name, sizeof name, "%s.txt", x->s.Id); yb_str(r, "stackFile", name); }
    Element* a = yb_array(r, "sessions");
    for (int i = 0; i < x->n; i++)
    {
        const Item* k = &x->item[i];
        Element* o = yb_array_object(a);
        yb_str(o, "kind", k->kind);
        str(o, "session", k->session);
        str(o, "source", k->source);
        str(o, "codec", k->codec);
        str(o, "work", k->work);
        str(o, "encoder", k->encoder);
        yb_str(o, "result", BACK[k->back]);
        if (k->back) yb_int(o, "afterMs", k->after_ms);
    }
    if (x->more) yb_int(r, "sessionsNotListed", x->more);
    a = yb_array(r, "stack");
    for (const char* p = x->stack; *p; )
    {
        char l[420];
        size_t n = strcspn(p, "\r\n"), c = n < sizeof l - 1 ? n : sizeof l - 1;
        memcpy(l, p, c);
        l[c] = '\0';
        if (n) yb_array_str(a, l);
        p += n;
        p += strspn(p, "\r\n");
    }
    a = yb_array(r, "log");
    for (int i = 0; i < x->lines; i++) yb_array_str(a, x->line[i]);
    StringX* t = yb_render(r);
    yb_free(r);
    return t;
}

static int save(MediaIncidents* m, const char* id, const StringX* t)
{
    char a[1200], b[1200];
    snprintf(a, sizeof a, "%s/%s.part", m->dir, id);
    snprintf(b, sizeof b, "%s/%s.json", m->dir, id);
    FILE* f = fopen(a, "wb");
    if (!f) return 0;
    int ok = fwrite(t->Content, 1, (size_t)t->Length, f) == (size_t)t->Length;
    ok = fclose(f) == 0 && ok;
    ok = ok && replace(a, b);
    if (!ok) remove(a);
    return ok;
}

// ---- API -----------------------------------------------------------------------------------------

MediaIncidents* media_incidents_create(const char* dir)
{
    MediaIncidents* m = (MediaIncidents*)GW_CALLOC(1, sizeof *m);
    if (!m) return NULL;
    thread_mutex_init_inline(&m->lock);
    thread_mutex_init_inline(&m->files);
    if (dir && dir[0] && snprintf(m->dir, sizeof m->dir, "%s", dir) < (int)sizeof m->dir && gw_mkdir_p(dir))
    {
        Names k = names(m->dir, 1);
        if (k.n) memcpy(m->newest, k.id[0], sizeof m->newest);
        GW_FREE(k.id);
    }
    else
    {
        if (dir && dir[0]) app_log(APPLOG_WARN, "media", NULL, dir, "the folder of the incidents could not be created: they stay in the log only\n");
        m->dir[0] = '\0';
    }
    return m;
}

const char* media_incidents_dir(MediaIncidents* m) { return m ? m->dir : ""; }

void media_incidents_destroy(MediaIncidents* m)
{
    if (!m) return;
    media_incidents_flush(m);
    for (int i = 0; i < OPEN_MAX; i++) GW_FREE(m->open[i]);
    thread_mutex_destroy_inline(&m->files);
    thread_mutex_destroy_inline(&m->lock);
    GW_FREE(m);
}

void media_incidents_line(MediaIncidents* m, int level, const char* module, const char* session, const char* text)
{
    static const char* const L[] = { "DEBUG", "INFO", "WARN", "ERROR" };
    if (!m) return;
    char id[32], at[32];
    stamp(id, at);
    thread_mutex_lock_inline(&m->lock);
    snprintf(m->ring[m->next], LINE, "%s %s [%s]%s%s %s", at + 11, L[level & 3], module, session[0] ? " s=" : "", session, text);
    m->next = (m->next + 1) % LINES;
    if (m->count < LINES) m->count++;
    thread_mutex_unlock_inline(&m->lock);
}

void media_incident_begin(MediaIncidents* m, const MediaIncidentCause* c, char id[32])
{
    id[0] = '\0';
    Incident* x = m ? (Incident*)GW_CALLOC(1, sizeof *x) : NULL;
    if (!x) return;
    thread_mutex_lock_inline(&m->files);
    stamp(x->s.Id, x->at);
    if (strcmp(x->s.Id, m->newest) <= 0) after(x->s.Id, m->newest);
    memcpy(m->newest, x->s.Id, sizeof m->newest);
    snprintf(id, 32, "%s", x->s.Id);
    snprintf(x->s.Kind, sizeof x->s.Kind, "%s", c->Kind);
    snprintf(x->s.Cause, sizeof x->s.Cause, "%s", c->Text);
    x->alone = !strcmp(c->Kind, "session");
    x->s.RestartMs = x->alone ? 0 : -1;
    x->pid = c->Pid; x->start = c->Start; x->failure = c->Failure; x->wait_ms = c->WaitMs; x->up_s = c->UpSeconds;
    snprintf(x->pool, sizeof x->pool, "%s", c->Pool ? c->Pool : "");
    x->instances = c->Instances;
    x->began = wrtc_now_us();
    if (m->dir[0])
    {
        x->dump = adopt(m, c->Pid, id, "dmp");
        x->text = adopt(m, c->Pid, id, "txt");
        if (x->text)
        {
            char p[1200];
            size_t n;
            snprintf(p, sizeof p, "%s/%s.txt", m->dir, id);
            char* t = read_all(p, sizeof x->stack - 1, &n);
            if (t) memcpy(x->stack, t, n);
            GW_FREE(t);
        }
    }
    thread_mutex_lock_inline(&m->lock);
    for (int i = 0; i < m->count; i++) memcpy(x->line[i], m->ring[(m->next - m->count + i + LINES) % LINES], LINE);
    x->lines = m->count;
    Incident* old = m->open[OPEN_MAX - 1];
    memmove(m->open + 1, m->open, sizeof *m->open * (OPEN_MAX - 1));
    m->open[0] = x;
    StringX* last = old && old->dirty ? render(old) : NULL;
    StringX* t = render(x);
    thread_mutex_unlock_inline(&m->lock);
    if (m->dir[0])
    {
        if (last) save(m, old->s.Id, last);
        if (t && !save(m, id, t)) app_log(APPLOG_WARN, "media", NULL, m->dir, "the incident %s could not be written\n", id);
        prune(m);
    }
    yb_free_render(last);
    yb_free_render(t);
    GW_FREE(old);
    thread_mutex_unlock_inline(&m->files);
}

void media_incident_affected(MediaIncidents* m, const MediaAffected* a)
{
    if (!m) return;
    thread_mutex_lock_inline(&m->lock);
    Incident* x = m->open[0];
    if (x && x->n == AFFECTED) x->more++;
    else if (x)
    {
        Item* k = &x->item[x->n++];
#define COPY(to, from) snprintf(k->to, sizeof k->to, "%s", from ? from : "")
        COPY(kind, a->Kind); COPY(session, a->Session); COPY(source, a->Source);
        COPY(codec, a->Codec); COPY(work, a->Work); COPY(encoder, a->Encoder);
#undef COPY
        k->key = a->Key;
    }
    if (x) { x->dirty = 1; x->told = 0; }
    thread_mutex_unlock_inline(&m->lock);
}

void media_incidents_up(MediaIncidents* m)
{
    if (!m) return;
    thread_mutex_lock_inline(&m->lock);
    for (int i = 0; i < OPEN_MAX && m->open[i]; i++)
    {
        Incident* x = m->open[i];
        if (x->s.RestartMs >= 0) continue;
        x->s.RestartMs = (int)((wrtc_now_us() - x->began) / 1000);
        x->dirty = 1;
    }
    thread_mutex_unlock_inline(&m->lock);
}

void media_incidents_result(MediaIncidents* m, uint64_t key, MediaBack r)
{
    if (!m) return;
    thread_mutex_lock_inline(&m->lock);
    for (int i = 0; i < OPEN_MAX && m->open[i]; i++)
        for (int j = 0; j < m->open[i]->n; j++)
        {
            Incident* x = m->open[i];
            Item* k = &x->item[j];
            if (k->key != key || k->back != MEDIA_BACK_PENDING) continue;
            k->back = r;
            k->after_ms = (int)((wrtc_now_us() - x->began) / 1000);
            x->dirty = 1;
        }
    thread_mutex_unlock_inline(&m->lock);
}

void media_incidents_flush(MediaIncidents* m)
{
    if (!m) return;
    thread_mutex_lock_inline(&m->files);
    for (int i = 0; i < OPEN_MAX; i++)
    {
        MediaIncidentSummary s;
        int over = 0;
        StringX* t = NULL;
        thread_mutex_lock_inline(&m->lock);
        Incident* x = m->open[i];
        if (x && x->dirty)
        {
            x->dirty = 0;
            t = m->dir[0] ? render(x) : NULL;
            count(x, &s);
            over = !x->told && s.RestartMs >= 0;
            for (int j = 0; j < x->n; j++) over &= x->item[j].back != MEDIA_BACK_PENDING;
            x->told |= over;
        }
        thread_mutex_unlock_inline(&m->lock);
        if (t) save(m, s.Id, t);
        yb_free_render(t);
        if (over && s.Sessions)
            app_log(s.Lost ? APPLOG_WARN : APPLOG_INFO, "media", NULL, NULL, "incident %s over: %d of %d session(s) back, %d lost\n", s.Id, s.Back, s.Sessions, s.Lost);
    }
    thread_mutex_unlock_inline(&m->files);
}

int media_incidents_last(MediaIncidents* m, MediaIncidentSummary* out)
{
    memset(out, 0, sizeof *out);
    if (!m) return 0;
    thread_mutex_lock_inline(&m->lock);
    int ok = m->open[0] != NULL;
    if (ok) count(m->open[0], out);
    thread_mutex_unlock_inline(&m->lock);
    return ok;
}

StringX* media_incidents_json(MediaIncidents* m)
{
    if (!m) return NULL;
    Element* r = yb_root_object();
    yb_str(r, "folder", m->dir);
    yb_int(r, "keep", MEDIA_INCIDENTS_KEEP);
    StringX* out = yb_render(r);
    yb_free(r);
    if (!out) return NULL;
    /* the files are JSON already: put together as they are, inside this one's braces */
    uint64_t n = out->Length;
    while (n > 0 && out->Content[n - 1] != '}') n--;
    if (!n) { yb_free_render(out); return NULL; }
    out->Length = n - 1;
    out->Content[n - 1] = '\0';
    yason_string_append(out, ",\"incidents\":[");
    int some = 0;
    thread_mutex_lock_inline(&m->files);
    if (m->dir[0])
    {
        Names k = names(m->dir, 0);
        for (int i = 0; i < k.n && i < MEDIA_INCIDENTS_KEEP; i++)
        {
            char p[1200];
            size_t got;
            snprintf(p, sizeof p, "%s/%s.json", m->dir, k.id[i]);
            char* t = read_all(p, 512 * 1024, &got);
            if (t && got && t[0] == '{' && got < 512 * 1024) { if (some++) yason_string_append(out, ","); yason_string_append(out, t); }
            GW_FREE(t);
        }
        GW_FREE(k.id);
    }
    else
    {
        thread_mutex_lock_inline(&m->lock);
        for (int i = 0; i < OPEN_MAX && m->open[i]; i++)
        {
            StringX* t = render(m->open[i]);
            if (t) { if (some++) yason_string_append(out, ","); yason_string_append(out, t->Content); }
            yb_free_render(t);
        }
        thread_mutex_unlock_inline(&m->lock);
    }
    thread_mutex_unlock_inline(&m->files);
    yason_string_append(out, "]}");
    return out;
}
