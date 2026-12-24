//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  frag_continuous: ver o cabecalho.

#include "frag_continuous.h"
#include "gw_base.h"
#include "gw_path.h"
#include "codec_plugin.h"
#include "thread_handler.h"
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
static void sleep_for_ms(int ms) { Sleep((DWORD)ms); }
static long long now_us(void) { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (long long)(c.QuadPart * 1000000 / f.QuadPart); }
#else
#include <time.h>
#include <unistd.h>
static void sleep_for_ms(int ms) { usleep((useconds_t)ms * 1000); }
static long long now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000; }
#endif

enum { I_FRAME = 1, I_CLOCK, I_AUDIO, I_REQUEST };

typedef struct
{
    int      type, key, n;
    uint32_t ts;
    int64_t  capture;
    uint8_t* d;
} Item;

typedef struct { char name[32]; long long start_ms, duration_ms, frame_count; int w, h; } Part;

/* What partes.txt says: the closed parts, and (as comments) the ones still open and the zero of the
 * timeline, for a recording that is cut by the end of the process. */
typedef struct { Part* parts; int n, cap; int has_ts0; uint32_t ts0; int64_t end; } Index;    /* parts[number - 1]; end: 90 kHz since ts0 */

struct FragContinuous
{
    FragContinuousConfig c;
    char          folder[1024];
    // so da thread
    FragRecording* g;               // a parte (ou a gravacao) corrente
    int           n_parts;
    // a parte anterior fica aberta so para o audio depois da troca: o audio chega depois do video
    // do mesmo instante (o capturado antes do corte e dela), e o da primeira parte espera a
    // referencia do relogio, que so vem com o primeiro SR de quem manda (segundos depois do comeco).
    // Fecha 1 s de video depois de ter a referencia, ou 10 s depois do corte.
    FragRecording* g_prev;
    int           g_has_clock, prev_has_clock;   // a parte recebeu um instante de captura
    long long     audio_items;              // pacotes de audio que chegaram
    int           audio_anchored;           // um deles com instante de captura (o SR do audio)
    int           prev_num;
    int64_t       prev_start, prev_end;
    uint32_t      cut_ts;
    int           has_cut_capture;
    int64_t       cut_capture;
    int           has_ts0;
    uint32_t      ts0, ts_last;      // o primeiro quadro-chave da gravacao; o ultimo quadro
    int64_t       desd;             // desdobrado desde ts0
    int64_t       part_start;        // inicio da parte corrente (90 kHz desde ts0)
    int           part_has_frame;
    int           has_clock;
    uint32_t      rel_ts; int64_t rel_cap;
    FragRecordingCounters sum;    // das partes fechadas
    Part*        parts; int cap_parts;
    int          piece;                     /* without parts: the current one */
    int          base_parts, resumed;       /* resume: the parts from before; the first new one has not begun */
    int           request_pending;
    int64_t       last_request;    // 90 kHz desde ts0
    // fila e retrato (sob a trava)
    xmutex_t      lock;
    Item*         queue; int cap, head_idx, n;
    int           closing, failed;
    uint32_t      owner;                    /* codec_use_owner of who opened it */
    Thread*       thr;
    FragContinuousCounters snapshot;
    int           wanted;
};

static int open_part(FragContinuous* f)
{
    FragRecordingConfig gc;
    memset(&gc, 0, sizeof gc);
    char p[1200];
    if (f->c.part_ms > 0) { snprintf(p, sizeof p, "%s/parte-%04d", f->folder, f->n_parts + 1); gc.folder = p; }
    else gc.folder = frag_continuous_piece(p, sizeof p, f->folder, f->piece);
    gc.format = f->c.format;
    gc.codec = f->c.codec;
    gc.segment_ms = f->c.segment_ms;
    gc.rate_bps = f->c.rate_bps;
    gc.audio_opus = f->c.audio_opus;
    f->g = frag_recording_open(&gc, NULL);
    if (!f->g) return 0;
    f->n_parts++;
    f->part_has_frame = 0;
    return 1;
}

static void add_counters(FragRecordingCounters* a, const FragRecordingCounters* b)
{
    a->received += b->received; a->recorded += b->recorded; a->before_key += b->before_key;
    a->out_of_order += b->out_of_order; a->after_stop += b->after_stop; a->key_count += b->key_count;
    a->segment_count += b->segment_count; a->bytes += b->bytes;
    if (b->write_max_us > a->write_max_us) a->write_max_us = b->write_max_us;
    a->duration_us += b->duration_us;
    a->audio_received += b->audio_received; a->audio_recorded += b->audio_recorded;
    a->audio_no_reference += b->audio_no_reference; a->audio_late += b->audio_late;
    a->audio_errors += b->audio_errors; a->audio_silence_ms += b->audio_silence_ms;
    a->audio_duration_us += b->audio_duration_us;
    if (b->failed) a->failed = 1;
    if (b->stopped_by_params) a->stopped_by_params = 1;
}

static Part* part_at(Part** parts, int* cap, int number)
{
    if (number > *cap)
    {
        int c = *cap ? *cap * 2 : 16;
        while (c < number) c *= 2;
        Part* n = (Part*)GW_CALLOC((size_t)c, sizeof(Part));
        if (!n) return NULL;
        if (*parts) { memcpy(n, *parts, sizeof(Part) * (size_t)*cap); GW_FREE(*parts); }
        *parts = n;
        *cap = c;
    }
    return &(*parts)[number - 1];
}

/* 1 = written. Through another file: whoever reads never finds half of it. */
static int write_index(const char* folder, const Part* parts, int n, const char* open)
{
    char p[1200], t[1210];
    snprintf(p, sizeof p, "%s/partes.txt", folder);
    snprintf(t, sizeof t, "%s.new", p);
    FILE* a = fopen(t, "w");
    if (!a) return 0;
    fprintf(a, "# parte inicio_ms duracao_ms quadros largura altura\n%s", open);
    for (int i = 0; i < n; i++)
        if (parts[i].name[0])
            fprintf(a, "%s %lld %lld %lld %d %d\n", parts[i].name, parts[i].start_ms, parts[i].duration_ms, parts[i].frame_count, parts[i].w, parts[i].h);
    if (fclose(a) != 0) { remove(t); return 0; }
#ifdef _WIN32
    return MoveFileExA(t, p, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return rename(t, p) == 0;
#endif
}

static void index_note(FragContinuous* f)
{
    if (f->c.part_ms <= 0) return;
    char open[160] = "";
    int n = f->has_ts0 ? snprintf(open, sizeof open, "# ts0 %u\n", (unsigned)f->ts0) : 0;
    if (f->g_prev) n += snprintf(open + n, sizeof open - (size_t)n, "# open %d %lld\n", f->prev_num, (long long)f->prev_start);
    if (f->g) snprintf(open + n, sizeof open - (size_t)n, "# open %d %lld\n", f->n_parts, (long long)f->part_start);
    write_index(f->folder, f->parts, f->n_parts < f->cap_parts ? f->n_parts : f->cap_parts, open);
}

static void index_read(const char* folder, Index* x)
{
    char p[1200], line[256];
    memset(x, 0, sizeof *x);
    snprintf(p, sizeof p, "%s/partes.txt", folder);
    FILE* a = fopen(p, "r");
    if (!a) return;
    while (fgets(line, sizeof line, a))
    {
        unsigned ts; int k; long long start;
        Part q, *to;
        memset(&q, 0, sizeof q);
        if (sscanf(line, "# ts0 %u", &ts) == 1) { x->has_ts0 = 1; x->ts0 = ts; }
        else if (sscanf(line, "# open %d %lld", &k, &start) == 2 && k > 0 && k < 100000)
        {
            /* no name: only published parts have one */
            if ((to = part_at(&x->parts, &x->cap, k)) != NULL) to->start_ms = start / 90;
            if (k > x->n) x->n = k;
            if (start > x->end) x->end = start;
        }
        else if (sscanf(line, "%31s %lld %lld %lld %d %d", q.name, &q.start_ms, &q.duration_ms, &q.frame_count, &q.w, &q.h) == 6
                 && sscanf(q.name, "parte-%d", &k) == 1 && k > 0 && k < 100000)
        {
            if ((to = part_at(&x->parts, &x->cap, k)) != NULL) *to = q;
            if (k > x->n) x->n = k;
            if ((q.start_ms + q.duration_ms) * 90 > x->end) x->end = (q.start_ms + q.duration_ms) * 90;
        }
    }
    fclose(a);
}

char* frag_continuous_piece(char* out, size_t size, const char* folder, int k)
{
    if (k > 0) snprintf(out, size, "%s-parte-%04d", folder, k + 1);
    else snprintf(out, size, "%s", folder);
    return out;
}

static int piece_exists(const char* folder, int k)
{
    char p[1200];
    frag_continuous_piece(p, sizeof p, folder, k);
    return gw_dir_exists(p) || gw_file_exists(p);
}

int frag_continuous_next_piece(const char* folder, int known)
{
    int next = 0;
    /* one that recorded nothing leaves a hole, and what the caller knows may be late by some pieces */
    for (int k = 0; k < known + 2 || next == k; k++) if (piece_exists(folder, k)) next = k + 1;
    return next;
}

int frag_continuous_recover(const char* folder, FragRecordFormat format, int part_ms, FragContinuousRecovered* out)
{
    FragContinuousRecovered none, *o = out ? out : &none;
    FragRecovered r;
    int rc = 0;
    memset(o, 0, sizeof *o);
    if (!folder || !gw_dir_exists(folder)) return 0;
    if (part_ms <= 0)
    {
        rc = frag_recording_recover(folder, format, &r);
        if (rc == 1) { o->parts = 1; o->frames = r.frames; o->duration_ms = r.duration_ms; }
        return rc;
    }
    Index x;
    index_read(folder, &x);
    int published = 0;
    /* one more than the known ones: a part that had not been noted yet */
    for (int k = 1, last = x.n + 1; k <= last; k++)
    {
        char p[1200];
        snprintf(p, sizeof p, "%s/parte-%04d", folder, k);
        if (k <= x.n && x.parts && x.parts[k - 1].name[0]) { published++; continue; }
        int one = frag_recording_recover(p, format, &r);
        if (one < 0) rc = -1;
        if (one != 1) continue;
        Part* to = part_at(&x.parts, &x.cap, k);
        if (!to) continue;
        if (k > x.n) { x.n = k; to->start_ms = x.end / 90; }
        snprintf(to->name, sizeof to->name, "parte-%04d", k);
        to->duration_ms = r.duration_ms;
        to->frame_count = r.frames;
        to->w = r.width;
        to->h = r.height;
        if ((to->start_ms + to->duration_ms) * 90 > x.end) x.end = (to->start_ms + to->duration_ms) * 90;
        published++;
        o->parts++;
        o->frames += r.frames;
        o->duration_ms += r.duration_ms;
    }
    if (published)
    {
        char note[40] = "";
        if (x.has_ts0) snprintf(note, sizeof note, "# ts0 %u\n", (unsigned)x.ts0);
        write_index(folder, x.parts, x.n, note);
    }
    else if (rc == 0) gw_rmtree(folder);
    GW_FREE(x.parts);
    return rc < 0 ? -1 : o->parts > 0;
}

/* Fecha uma parte (a 'numero'); guarda o resultado na lista (partes.txt). 1 = publicada. */
static int close_recording(FragContinuous* f, FragRecording* g, int number, int64_t start90, int64_t end90)
{
    if (!g) return 0;
    FragRecordingCounters ct;
    int ok = frag_recording_close(g, &ct) == 0;
    if (ok && f->c.part_ms > 0)
    {
        Part* p = part_at(&f->parts, &f->cap_parts, number);
        if (p)
        {
            snprintf(p->name, sizeof p->name, "parte-%04d", number);
            p->start_ms = start90 / 90;
            p->duration_ms = (end90 - start90) / 90;
            p->frame_count = ct.recorded;
            p->w = ct.width; p->h = ct.height;
        }
    }
    add_counters(&f->sum, &ct);
    thread_mutex_lock_inline(&f->lock);
    if (ok) f->snapshot.parts_published++;
    thread_mutex_unlock_inline(&f->lock);
    return ok;
}

static int close_part(FragContinuous* f, int64_t end90)
{
    int ok = close_recording(f, f->g, f->n_parts, f->part_start, end90);
    f->g = NULL;
    return ok;
}

static void close_previous(FragContinuous* f)
{
    if (!f->g_prev) return;
    close_recording(f, f->g_prev, f->prev_num, f->prev_start, f->prev_end);
    f->g_prev = NULL;
    index_note(f);
}

/* Com audio, a parte so troca depois de a gravacao ter o instante de captura (o primeiro SR): antes
 * dele o audio da parte espera a referencia, e uma parte fechada sem ela perderia o audio todo. A
 * primeira parte fica mais longa (o SR vem segundos depois do comeco). */
static int can_switch(const FragContinuous* f)
{
    if (!f->c.audio_opus || !f->audio_items) return 1;                 /* sem audio chegando: nada a perder */
    if (f->has_clock && f->audio_anchored) return 1;                 /* a referencia e a ancora do audio */
    return f->desd > 900000;                                           /* 10 s sem instante de captura: troca assim mesmo */
}

/* The frame 'it' begins another part (or piece). The previous one stays open for the audio captured
 * before the cut (close_previous). */
static int next_part(FragContinuous* f, const Item* it)
{
    close_previous(f);
    f->g_prev = f->g; f->prev_num = f->n_parts; f->prev_start = f->part_start; f->prev_end = f->desd; f->prev_has_clock = f->g_has_clock;
    f->cut_ts = it->ts; f->has_cut_capture = 0;
    f->g = NULL;
    f->part_start = f->desd;
    if (!f->c.audio_opus) close_previous(f);
    if (f->c.part_ms <= 0) while (piece_exists(f->folder, ++f->piece)) ;      /* never over what is there */
    if (open_part(f)) return 1;
    f->sum.failed = 1;
    return 0;
}

static void process_frame(FragContinuous* f, Item* it)
{
    if (!f->g && !open_part(f)) { f->sum.failed = 1; return; }
    /* tempo desde o primeiro quadro-chave (o de antes nao conta para as partes) */
    int later = 0;
    if (f->has_ts0)
    {
        int32_t d = (int32_t)(it->ts - f->ts_last);
        later = d > 0;
        if (d > 0) { f->desd += d; f->ts_last = it->ts; }
    }
    if (it->key && f->part_has_frame && later)
    {
        /* other parameters (the resolution changed): the file takes only one set of them */
        int changed = frag_recording_new_params(f->g, it->d, it->n);
        /* ou o quadro-chave depois do tempo da parte */
        int due = f->c.part_ms > 0 && f->desd - f->part_start >= (int64_t)f->c.part_ms * 90 && can_switch(f);
        if (changed)
        {
            thread_mutex_lock_inline(&f->lock);
            f->snapshot.param_changes++;
            thread_mutex_unlock_inline(&f->lock);
        }
        if ((changed || due) && !next_part(f, it)) return;
    }
    int rc = frag_recording_frame(f->g, it->d, it->n, it->ts, it->key);
    if (rc == 1)
    {
        if (!f->has_ts0) { f->has_ts0 = 1; f->ts0 = f->ts_last = it->ts; f->desd = 0; f->part_start = 0; }
        if (!f->part_has_frame)
        {
            f->part_has_frame = 1;
            if (f->resumed) { f->resumed = 0; f->part_start = f->desd; }
            if (f->c.part_ms > 0) index_note(f);
            /* a parte nova precisa da referencia do relogio (8.6): a mais recente que chegou */
            f->g_has_clock = 0;
            if (f->has_clock) { frag_recording_clock(f->g, f->rel_ts, f->rel_cap); f->g_has_clock = 1; }
        }
    }
}

static void update_snapshot(FragContinuous* f)
{
    FragRecordingCounters current, tot = f->sum;
    memset(&current, 0, sizeof current);
    if (f->g_prev) { FragRecordingCounters x; frag_recording_counters(f->g_prev, &x); add_counters(&tot, &x); }
    if (f->g) frag_recording_counters(f->g, &current);
    add_counters(&tot, &current);
    tot.width = current.width ? current.width : f->sum.width;
    tot.height = current.height ? current.height : f->sum.height;
    tot.qps = current.qps;
    int wanted = 0;
    if (f->g && f->c.format == FRAG_RECORD_HLS) wanted = frag_recording_wants_key(f->g, 0);
    else if (f->g && f->c.part_ms > 0 && f->part_has_frame)
    {
        int64_t part_len = (int64_t)f->c.part_ms * 90;
        wanted = f->desd - f->part_start >= part_len && can_switch(f) && (!f->request_pending || f->desd - f->last_request >= part_len / 4);
    }
    thread_mutex_lock_inline(&f->lock);
    f->snapshot.ct = tot;
    f->snapshot.parts = f->n_parts - f->base_parts;
    f->snapshot.pieces = f->c.part_ms > 0 ? 0 : f->piece + 1;
    if (tot.failed) f->failed = 1;
    f->wanted = wanted;
    thread_mutex_unlock_inline(&f->lock);
}

#ifdef _WIN32
static DWORD WINAPI worker_main(void* arg)
#else
static void* worker_main(void* arg)
#endif
{
    FragContinuous* f = (FragContinuous*)arg;
    codec_use_owner(f->owner);
    for (;;)
    {
        Item it;
        int has_item = 0, leave = 0;
        thread_mutex_lock_inline(&f->lock);
        if (f->n) { it = f->queue[f->head_idx]; f->head_idx = (f->head_idx + 1) % f->cap; f->n--; has_item = 1; }
        else if (f->closing) leave = 1;
        thread_mutex_unlock_inline(&f->lock);
        if (leave) break;
        if (!has_item) { sleep_for_ms(1); continue; }
        if (!f->sum.failed)
        {
            if (it.type == I_FRAME) process_frame(f, &it);
            else if (it.type == I_CLOCK)
            {
                f->has_clock = 1; f->rel_ts = it.ts; f->rel_cap = it.capture;
                if (f->g_prev && !f->has_cut_capture)
                {
                    /* o instante de captura do quadro do corte, pelo deste (o mesmo relogio de 90 kHz) */
                    f->cut_capture = it.capture - (int64_t)(int32_t)(it.ts - f->cut_ts) * 1000000 / 90000;
                    f->has_cut_capture = 1;
                }
                if (f->g) { frag_recording_clock(f->g, it.ts, it.capture); f->g_has_clock = 1; }
                /* a anterior tambem: o timestamp continua o dela (o mesmo relogio RTP) */
                if (f->g_prev) { frag_recording_clock(f->g_prev, it.ts, it.capture); f->prev_has_clock = 1; }
            }
            else if (it.type == I_AUDIO)
            {
                f->audio_items++;
                if (it.capture >= 0) f->audio_anchored = 1;
                /* o capturado antes do corte vai para a parte anterior, ainda aberta */
                FragRecording* target = f->g;
                if (f->g_prev && it.capture >= 0 && (!f->has_cut_capture || it.capture < f->cut_capture)) target = f->g_prev;
                if (target) frag_recording_audio(target, it.d, it.n, it.ts, it.capture);
            }
            else if (it.type == I_REQUEST)
            {
                if (f->g && f->c.format == FRAG_RECORD_HLS) frag_recording_wants_key(f->g, 1);
                f->request_pending = 1;
                f->last_request = f->desd;
            }
        }
        if (it.type == I_FRAME && it.key && f->c.part_ms > 0) f->request_pending = 0;   /* a chave pedida chegou */
        if (f->g_prev && ((f->prev_has_clock && f->desd - f->prev_end > 90000) || f->desd - f->prev_end > 900000)) close_previous(f);
        GW_FREE(it.d);
        update_snapshot(f);
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

FragContinuous* frag_continuous_open(const FragContinuousConfig* c, const char** reason)
{
    const char* m_ = NULL;
    if (!reason) reason = &m_;
    *reason = NULL;
    if (!c || !c->folder || !c->folder[0]) { *reason = "empty folder"; return NULL; }
    if (c->codec != MEDIA_CODEC_H264) { *reason = "so H.264 e gravado"; return NULL; }
    if (c->format != FRAG_RECORD_MP4 && c->format != FRAG_RECORD_HLS) { *reason = "unknown format"; return NULL; }
    if (c->part_ms < 0 || (c->part_ms > 0 && c->format != FRAG_RECORD_MP4)) { *reason = "parts require MP4"; return NULL; }
    int resume = c->resume && c->part_ms > 0;
    if (!resume && piece_exists(c->folder, c->part_ms > 0 ? 0 : c->piece)) { *reason = "already exists"; return NULL; }
    FragContinuous* f = (FragContinuous*)GW_CALLOC(1, sizeof(FragContinuous));
    if (!f) { *reason = "out of memory"; return NULL; }
    f->c = *c;
    snprintf(f->folder, sizeof f->folder, "%s", c->folder);
    f->c.folder = f->folder;
    f->piece = c->part_ms > 0 ? 0 : c->piece;
    f->cap = c->queue > 0 ? c->queue : 1024;
    f->queue = (Item*)GW_CALLOC((size_t)f->cap, sizeof(Item));
    if (!f->queue) { GW_FREE(f); *reason = "out of memory"; return NULL; }
    if (c->part_ms > 0 && !gw_mkdir_p(f->folder)) { GW_FREE(f->queue); GW_FREE(f); *reason = "could not create the folder"; return NULL; }
    if (resume)
    {
        Index x;
        index_read(f->folder, &x);
        f->parts = x.parts; f->cap_parts = x.cap;
        /* one that could not be finished keeps its folder: goes on after it */
        char p[1200];
        while (snprintf(p, sizeof p, "%s/parte-%04d", f->folder, x.n + 1), gw_dir_exists(p)) x.n++;
        f->n_parts = f->base_parts = x.n;
        f->resumed = 1;
        if (x.has_ts0) { f->has_ts0 = 1; f->ts0 = x.ts0; f->desd = x.end; f->ts_last = x.ts0 + (uint32_t)x.end; }
    }
    /* a primeira parte (ou a gravacao) abre ja: os erros de configuracao (audio) aparecem aqui */
    if (!open_part(f))
    {
        if (c->part_ms > 0 && !f->base_parts) gw_rmtree(f->folder);
        GW_FREE(f->parts); GW_FREE(f->queue); GW_FREE(f);
        *reason = "the recording did not open (no Opus decoder or AAC encoder?)";
        return NULL;
    }
    thread_mutex_init_inline(&f->lock);
    int st = 0;
    f->owner = codec_use_owner_now();
    f->thr = thread_create(worker_main, f, &st);
    if (!f->thr)
    {
        frag_recording_close(f->g, NULL);
        if (c->part_ms > 0 && !f->base_parts) gw_rmtree(f->folder);
        thread_mutex_destroy_inline(&f->lock);
        GW_FREE(f->parts); GW_FREE(f->queue); GW_FREE(f);
        *reason = "could not create the thread";
        return NULL;
    }
    return f;
}

static int put_item(FragContinuous* f, int type, const uint8_t* d, int n, uint32_t ts, int key, int64_t capture)
{
    long long t0 = now_us();
    uint8_t* c = NULL;
    if (d && n > 0)
    {
        c = (uint8_t*)GW_ALLOC((size_t)n);
        if (!c) return 0;
        memcpy(c, d, (size_t)n);
    }
    int rc;
    thread_mutex_lock_inline(&f->lock);
    if (f->failed) rc = -1;
    else if (f->n == f->cap) { f->snapshot.dropped_queue++; rc = 0; }
    else
    {
        Item* it = &f->queue[(f->head_idx + f->n) % f->cap];
        it->type = type; it->d = c; it->n = n; it->ts = ts; it->key = key; it->capture = capture;
        f->n++;
        if (f->n > f->snapshot.queue_max) f->snapshot.queue_max = f->n;
        c = NULL;
        rc = 1;
    }
    long long dt = now_us() - t0;
    if (dt > f->snapshot.call_max_us) f->snapshot.call_max_us = dt;
    thread_mutex_unlock_inline(&f->lock);
    GW_FREE(c);
    return rc;
}

int frag_continuous_frame(FragContinuous* f, const uint8_t* d, int n, uint32_t ts, int key)
{
    if (!f) return -1;
    if (!d || n <= 0) return 0;
    return put_item(f, I_FRAME, d, n, ts, key, 0);
}

void frag_continuous_clock(FragContinuous* f, uint32_t ts, int64_t capture_us)
{
    if (f && capture_us >= 0) put_item(f, I_CLOCK, NULL, 0, ts, 0, capture_us);
}

int frag_continuous_audio(FragContinuous* f, const uint8_t* d, int n, uint32_t ts, int64_t capture_us)
{
    if (!f) return -1;
    if (!d || n <= 0) return 0;
    return put_item(f, I_AUDIO, d, n, ts, 0, capture_us);
}

int frag_continuous_wants_key(FragContinuous* f, int requested)
{
    if (!f) return 0;
    if (requested)
    {
        thread_mutex_lock_inline(&f->lock);
        f->wanted = 0;
        thread_mutex_unlock_inline(&f->lock);
        put_item(f, I_REQUEST, NULL, 0, 0, 0, 0);
        return 0;
    }
    thread_mutex_lock_inline(&f->lock);
    int q = f->wanted && !f->failed;
    thread_mutex_unlock_inline(&f->lock);
    return q;
}

void frag_continuous_counters(FragContinuous* f, FragContinuousCounters* out)
{
    if (!out) return;
    if (!f) { memset(out, 0, sizeof *out); return; }
    thread_mutex_lock_inline(&f->lock);
    *out = f->snapshot;
    thread_mutex_unlock_inline(&f->lock);
}

int frag_continuous_close(FragContinuous* f, FragContinuousCounters* out)
{
    if (!f) { if (out) memset(out, 0, sizeof *out); return -1; }
    thread_mutex_lock_inline(&f->lock);
    f->closing = 1;
    thread_mutex_unlock_inline(&f->lock);
    thread_join(&f->thr);
    for (int i = 0; i < f->n; i++) GW_FREE(f->queue[(f->head_idx + i) % f->cap].d);
    f->n = 0;
    close_previous(f);
    close_part(f, f->desd);
    int rc;
    if (f->c.part_ms > 0)
    {
        /* partes.txt: o tempo de cada parte na linha do tempo da gravacao */
        int n_published = f->snapshot.parts_published;
        if (n_published > 0)
        {
            write_index(f->folder, f->parts, f->n_parts < f->cap_parts ? f->n_parts : f->cap_parts, "");
            rc = 0;
        }
        else if (f->base_parts) { write_index(f->folder, f->parts, f->base_parts < f->cap_parts ? f->base_parts : f->cap_parts, ""); rc = -1; }
        else { gw_rmtree(f->folder); rc = -1; }
    }
    else rc = f->snapshot.parts_published > 0 ? 0 : -1;
    update_snapshot(f);
    FragContinuousCounters r = f->snapshot;
    r.ct = f->sum;
    r.parts = f->n_parts - f->base_parts;
    if (out) *out = r;
    thread_mutex_destroy_inline(&f->lock);
    GW_FREE(f->parts);
    GW_FREE(f->queue);
    GW_FREE(f);
    return rc;
}
