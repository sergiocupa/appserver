//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Metadata of a library video: see the header.

#include "file_metadata.h"
#include "memory_pool.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int add_item(VideoMetaFile* m, const VideoMetaItem* it)
{
    if (m->N == m->Cap)
    {
        int cap = m->Cap ? m->Cap * 2 : 64;
        VideoMetaItem* n = (VideoMetaItem*)memop_alloc_raw(sizeof(VideoMetaItem) * (size_t)cap);
        if (!n) return -1;
        if (m->Items) { memcpy(n, m->Items, sizeof(VideoMetaItem) * (size_t)m->N); memop_free_raw(m->Items); }
        m->Items = n; m->Cap = cap;
    }
    /* in time order (insertion: the files come almost sorted) */
    int k = m->N;
    while (k > 0 && m->Items[k - 1].T > it->T) { m->Items[k] = m->Items[k - 1]; k--; }
    m->Items[k] = *it;
    m->N++;
    if (it->Subtitle) m->Subtitles++; else m->Objects++;
    return 0;
}

/* "hh:mm:ss.mmm" or "mm:ss.mmm" -> us; -1 if it is not a time */
static int64_t vtt_time(const char* s, const char** end)
{
    int64_t parts[3] = { 0, 0, 0 };
    int n = 0;
    const char* p = s;
    while (*p == ' ' || *p == '\t') p++;
    for (;;)
    {
        if (*p < '0' || *p > '9') return -1;
        int64_t v = 0; int dig = 0;
        while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; dig++; }
        if (n >= 3 || dig == 0) return -1;
        parts[n++] = v;
        if (*p == ':') { p++; continue; }
        break;
    }
    if (*p != '.' || n < 2) return -1;
    p++;
    int64_t ms = 0; int dig = 0;
    while (*p >= '0' && *p <= '9' && dig < 3) { ms = ms * 10 + (*p - '0'); p++; dig++; }
    if (dig != 3) return -1;
    int64_t h = n == 3 ? parts[0] : 0, mi = n == 3 ? parts[1] : parts[0], se = n == 3 ? parts[2] : parts[1];
    if (mi > 59 || se > 59) return -1;
    if (end) *end = p;
    return ((h * 3600 + mi * 60 + se) * 1000 + ms) * 1000;
}

/* next line of [*p, end): without the \r\n; returns its length, -1 at the end */
static int next_line(const char** p, const char* end, const char** start)
{
    if (*p >= end) return -1;
    *start = *p;
    const char* e = *p;
    while (e < end && *e != '\n') e++;
    int n = (int)(e - *p);
    if (n && (*p)[n - 1] == '\r') n--;
    *p = e < end ? e + 1 : e;
    return n;
}

int video_meta_parse_vtt(VideoMetaFile* m, const char* text, size_t size)
{
    if (!m || !text) return -1;
    const char* p = text, *end = text + size, *l;
    int n, before = m->N, first = 1, skip_block = 0;
    if (size >= 3 && (uint8_t)p[0] == 0xEF && (uint8_t)p[1] == 0xBB && (uint8_t)p[2] == 0xBF) p += 3;   /* BOM */
    VideoMetaItem it;
    int in_cue = 0;
    while ((n = next_line(&p, end, &l)) >= 0)
    {
        if (first) { first = 0; if (n >= 6 && !memcmp(l, "WEBVTT", 6)) { skip_block = 1; continue; } }
        if (n == 0)
        {
            if (in_cue && add_item(m, &it) != 0) return -1;
            in_cue = 0; skip_block = 0;
            continue;
        }
        if (skip_block) continue;                              /* header, NOTE, STYLE, REGION */
        if (in_cue)
        {
            size_t k = strlen(it.Text);
            if (k && k + 1 < sizeof it.Text) it.Text[k++] = '\n';
            size_t c = (size_t)n < sizeof it.Text - 1 - k ? (size_t)n : sizeof it.Text - 1 - k;
            memcpy(it.Text + k, l, c); it.Text[k + c] = 0;
            continue;
        }
        if ((n >= 4 && !memcmp(l, "NOTE", 4)) || (n >= 5 && !memcmp(l, "STYLE", 5)) || (n >= 6 && !memcmp(l, "REGION", 6))) { skip_block = 1; continue; }
        /* timing line? (otherwise it is the cue identifier) */
        char buf[128];
        size_t c = (size_t)n < sizeof buf - 1 ? (size_t)n : sizeof buf - 1;
        memcpy(buf, l, c); buf[c] = 0;
        const char* arrow = strstr(buf, "-->");
        if (!arrow) continue;
        const char* d;
        int64_t a = vtt_time(buf, &d), b = vtt_time(arrow + 3, NULL);
        if (a < 0 || b < 0 || b <= a) { m->BadLines++; skip_block = 1; continue; }
        memset(&it, 0, sizeof it);
        it.Subtitle = 1; it.T = a; it.Dur = b - a;
        in_cue = 1;
    }
    if (in_cue && add_item(m, &it) != 0) return -1;
    return m->N - before;
}

int video_meta_parse_objects(VideoMetaFile* m, const char* text, size_t size)
{
    if (!m || !text) return -1;
    const char* p = text, *end = text + size, *l;
    int n, before = m->N;
    while ((n = next_line(&p, end, &l)) >= 0)
    {
        char buf[256];
        size_t c = (size_t)n < sizeof buf - 1 ? (size_t)n : sizeof buf - 1;
        memcpy(buf, l, c); buf[c] = 0;
        char* s = buf;
        while (*s == ' ' || *s == '\t') s++;
        if (!*s || *s == '#') continue;
        VideoMetaItem it;
        memset(&it, 0, sizeof it);
        long long t;
        char label[META_TEXT_MAX];
        label[0] = 0;
        int k = sscanf(s, "%lld %d %d %d %d %200s", &t, &it.X, &it.Y, &it.W, &it.H, label);
        if (k < 5 || t < 0 || it.W <= 0 || it.H <= 0) { m->BadLines++; continue; }
        it.T = (int64_t)t * 1000;
        snprintf(it.Text, sizeof it.Text, "%s", label);
        if (add_item(m, &it) != 0) return -1;
    }
    return m->N - before;
}

static char* read_file(const char* path, size_t* n)
{
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long t = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (t < 0 || t > 8 * 1024 * 1024) { fclose(f); return NULL; }
    char* b = (char*)memop_alloc_raw((size_t)t + 1);
    if (b && fread(b, 1, (size_t)t, f) != (size_t)t) { memop_free_raw(b); b = NULL; }
    fclose(f);
    if (b) { b[t] = 0; *n = (size_t)t; }
    return b;
}

int video_meta_load(VideoMetaFile* m, const char* folder)
{
    if (!m || !folder) return -1;
    char c[1024];
    size_t n;
    snprintf(c, sizeof c, "%s/subtitles.vtt", folder);
    char* t = read_file(c, &n);
    if (t) { video_meta_parse_vtt(m, t, n); memop_free_raw(t); }
    snprintf(c, sizeof c, "%s/objects.txt", folder);
    t = read_file(c, &n);
    if (t) { video_meta_parse_objects(m, t, n); memop_free_raw(t); }
    return m->N;
}

void video_meta_free(VideoMetaFile* m)
{
    if (!m) return;
    if (m->Items) memop_free_raw(m->Items);
    memset(m, 0, sizeof *m);
}

void video_meta_restart(VideoMetaFile* m)
{
    if (m) m->Cursor = 0;
}

/* text with " and \ escaped and the line break as \n */
static size_t escape_text(char* d, size_t cap, const char* s)
{
    size_t k = 0;
    for (; *s && k + 3 < cap; s++)
    {
        if (*s == '"' || *s == '\\') { d[k++] = '\\'; d[k++] = *s; }
        else if (*s == '\n') { d[k++] = '\\'; d[k++] = 'n'; }
        else if ((unsigned char)*s >= 0x20) d[k++] = *s;
    }
    d[k] = 0;
    return k;
}

int video_meta_push_until(VideoMetaFile* m, VideoDataSyncManager* ds, int64_t until_us, int64_t offset_us, vepoch_t epoch)
{
    if (!m || !ds) return -1;
    int pushed = 0;
    while (m->Cursor < m->N && m->Items[m->Cursor].T <= until_us)
    {
        const VideoMetaItem* it = &m->Items[m->Cursor];
        VideoTimelineEntry e;
        memset(&e, 0, sizeof e);
        e.PtsUs = (vtime_us)(offset_us + it->T);
        e.EnqueueTimeUs = e.PtsUs;                 /* the object's deadline counts from its frame */
        e.Epoch = epoch;
        e.SchemaVersion = 1;
        char tx[META_TEXT_MAX * 2 + 8];
        escape_text(tx, sizeof tx, it->Text);
        int n;
        if (it->Subtitle)
        {
            snprintf(e.ObjectType, sizeof e.ObjectType, "subtitle");
            e.DeliveryMode = DATA_DELIVERY_RELIABLE_ORDERED;
            n = snprintf((char*)e.Payload, sizeof e.Payload, "\"type\":\"subtitle\",\"text\":\"%s\",\"dur\":%lld", tx, (long long)it->Dur);
        }
        else
        {
            snprintf(e.ObjectType, sizeof e.ObjectType, "box");
            e.DeliveryMode = DATA_DELIVERY_UNRELIABLE_TIMED;
            e.MaxLifetimeUs = META_OBJECT_LIFE_US;
            n = snprintf((char*)e.Payload, sizeof e.Payload, "\"type\":\"box\",\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"label\":\"%s\"", it->X, it->Y, it->W, it->H, tx);
        }
        e.PayloadLen = n > 0 && (size_t)n < sizeof e.Payload ? (size_t)n : 0;
        if (video_datasync_push(ds, &e) == 0) pushed++;
        m->Cursor++;
    }
    return pushed;
}
