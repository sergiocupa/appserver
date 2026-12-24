//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Amostras marcadas da sessao direta (ver direct_sample.h).

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "direct_sample.h"
#include "media/wrtc_format.h"
#include "base/wrtc_crc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_NALS   64
#define SEI_TEXT  21                     /* "n=XXXXXXXX c=XXXXXXXX" */
#define SEI_BODY  (3 + 16 + SEI_TEXT + 1)   /* 06 05 tam + UUID + texto + 80 */

static const uint8_t UUID[16] = { 'w', 'r', 't', 'c', '-', 'd', 'i', 'r', 'e', 't', 'o', '-', '6', '.', '7', '!' };

/* ------------------------------------------------------------------ video */

static uint8_t* read_file(const char* name, size_t* n)
{
    static const char* PREFIXES[] = { "", "Core/WebRtc/test/data/media/", "test/data/media/", "data/media/" };
    for (size_t i = 0; i < sizeof PREFIXES / sizeof PREFIXES[0]; i++)
    {
        char path[512];
        snprintf(path, sizeof path, "%s%s", PREFIXES[i], name);
        FILE* f = fopen(path, "rb");
        if (!f) continue;
        long tam = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
        uint8_t* b = tam > 0 && fseek(f, 0, SEEK_SET) == 0 ? (uint8_t*)malloc((size_t)tam) : NULL;
        if (b && fread(b, 1, (size_t)tam, f) != (size_t)tam) { free(b); b = NULL; }
        fclose(f);
        if (b) { *n = (size_t)tam; return b; }
    }
    return NULL;
}

DaVideo* da_video_read(const char* file)
{
    DaVideo* v = (DaVideo*)calloc(1, sizeof *v);
    if (!v) return NULL;
    v->bruto = read_file(file ? file : "marked_h264_640.264", &v->n);
    if (!v->bruto) { free(v); return NULL; }
    /* um quadro por AUD (tipo 9), comecando no codigo de inicio */
    size_t cap = 64;
    v->ini = (size_t*)malloc(sizeof(size_t) * (cap + 1));
    for (size_t i = 0; v->ini && i + 3 < v->n; i++)
    {
        const uint8_t* b = v->bruto;
        if (b[i] || b[i + 1] || b[i + 2] != 1) continue;
        if ((b[i + 3] & 0x1F) == 9)
        {
            if ((size_t)v->nq == cap)
            {
                size_t* x = (size_t*)realloc(v->ini, sizeof(size_t) * (cap * 2 + 1));
                if (!x) { da_video_free(v); return NULL; }
                v->ini = x;
                cap *= 2;
            }
            v->ini[v->nq++] = (i > 0 && b[i - 1] == 0) ? i - 1 : i;
        }
        i += 2;
    }
    if (!v->ini || !v->nq) { da_video_free(v); return NULL; }
    v->ini[v->nq] = v->n;
    v->key = (uint8_t*)calloc((size_t)v->nq, 1);
    if (!v->key) { da_video_free(v); return NULL; }
    for (int q = 0; q < v->nq; q++)
    {
        WrtcUnit u[MAX_NALS];
        int k = wrtc_nal_units(v->bruto + v->ini[q], v->ini[q + 1] - v->ini[q], WRTC_INPUT_ANNEX_B, u, MAX_NALS);
        for (int i = 0; i < k; i++) if ((v->bruto[v->ini[q] + u[i].pos] & 0x1F) == 5) v->key[q] = 1;
    }
    return v;
}

void da_video_free(DaVideo* v)
{
    if (!v) return;
    free(v->bruto);
    free(v->ini);
    free(v->key);
    free(v);
}

int da_video_next_key(const DaVideo* v, int q)
{
    for (int i = 0; i < v->nq; i++) if (v->key[(q + i) % v->nq]) return (q + i) % v->nq;
    return 0;
}

static uint32_t crc_padding(uint32_t crc, size_t n)
{
    uint8_t FF[256], h = 0x0C, t = 0x80;
    memset(FF, 0xFF, sizeof FF);
    crc = wrtc_crc32c(crc, &h, 1);
    while (n) { size_t k = n < sizeof FF ? n : sizeof FF; crc = wrtc_crc32c(crc, FF, k); n -= k; }
    return wrtc_crc32c(crc, &t, 1);
}

int da_video_frame(const DaVideo* v, int q, uint32_t num, size_t bytes, uint8_t* output, size_t cap)
{
    if (!v || !output) return WRTC_ERROR_ARGUMENT;
    q %= v->nq;
    const uint8_t* f = v->bruto + v->ini[q];
    size_t nf = v->ini[q + 1] - v->ini[q];
    WrtcUnit u[MAX_NALS];
    int k = wrtc_nal_units(f, nf, WRTC_INPUT_ANNEX_B, u, MAX_NALS);
    if (k <= 0) return WRTC_ERROR_FORMAT;
    size_t total = 4 + SEI_BODY;
    uint32_t crc = 0;
    for (int i = 0; i < k; i++) { total += 4 + u[i].n; crc = wrtc_crc32c(crc, f + u[i].pos, u[i].n); }
    size_t ff = bytes > total + 6 ? bytes - total - 6 : 0;    /* NAL de preenchimento: 4 + 0C + ff + 80 */
    if (ff) { crc = crc_padding(crc, ff); total += 6 + ff; }
    if (total > cap) return WRTC_ERROR_SHORT;
    uint8_t* p = output;
    int sei_done = 0;
    for (int i = 0; i <= k; i++)
    {
        /* o SEI logo depois do AUD (ou no comeco, se nao ha AUD) */
        if (!sei_done && (i == k || i > 0 || (f[u[0].pos] & 0x1F) != 9))
        {
            static const uint8_t START[4] = { 0, 0, 0, 1 };
            memcpy(p, START, 4); p += 4;
            *p++ = 0x06; *p++ = 0x05; *p++ = (uint8_t)(16 + SEI_TEXT);
            memcpy(p, UUID, 16); p += 16;
            char t[SEI_TEXT + 1];
            snprintf(t, sizeof t, "n=%08X c=%08X", num, crc);
            memcpy(p, t, SEI_TEXT); p += SEI_TEXT;
            *p++ = 0x80;
            sei_done = 1;
        }
        if (i == k) break;
        *p++ = 0; *p++ = 0; *p++ = 0; *p++ = 1;
        memcpy(p, f + u[i].pos, u[i].n);
        p += u[i].n;
    }
    if (ff)
    {
        *p++ = 0; *p++ = 0; *p++ = 0; *p++ = 1; *p++ = 0x0C;
        memset(p, 0xFF, ff); p += ff;
        *p++ = 0x80;
    }
    return (int)(p - output);
}

/* ------------------------------------------------------------------ audio, objeto, mensagem */

static uint8_t law_mu(int s)
{
    int sig = s < 0 ? 0x80 : 0;
    int x = s < 0 ? -s : s;
    if (x > 32635) x = 32635;
    x += 0x84;
    int e = 7;
    for (int m = 0x4000; !(x & m) && e > 0; e--, m >>= 1) {}
    return (uint8_t)~(sig | (e << 4) | ((x >> (e + 3)) & 0x0F));
}

static int of_law_mu(uint8_t u)
{
    u = (uint8_t)~u;
    int e = (u >> 4) & 7, x = ((((u & 0x0F) << 3) + 0x84) << e) - 0x84;
    return (u & 0x80) ? -x : x;
}

void da_audio_frame(uint32_t k, uint8_t output[DA_AUDIO_BYTES])
{
    /* 1 kHz a 8 kHz: 8 amostras por ciclo */
    static const int SINE[8] = { 0, 5657, 8000, 5657, 0, -5657, -8000, -5657 };
    int beep = (k % 50) < 5;
    for (int j = 0; j < DA_AUDIO_BYTES; j++) output[j] = law_mu(beep ? SINE[(k * DA_AUDIO_BYTES + (uint32_t)j) % 8] : 0);
}

int da_object(uint32_t num, char* output, size_t cap) { return snprintf(output, cap, "{\"q\":%u}", num); }

int da_object_real(uint32_t num, uint32_t crc, int64_t pts_us, char* output, size_t cap)
{
    return snprintf(output, cap, "{\"q\":%u,\"c\":\"%08X\",\"pts\":%lld}", num, crc, (long long)pts_us);
}

uint32_t da_crc_nals(const uint8_t* q, size_t n)
{
    WrtcUnit u[MAX_NALS];
    int k = wrtc_nal_units(q, n, WRTC_INPUT_ANNEX_B, u, MAX_NALS);
    uint32_t crc = 0;
    for (int i = 0; i < k; i++) crc = wrtc_crc32c(crc, q + u[i].pos, u[i].n);
    return crc;
}

/* Midia real: o objeto (numero e CRC) e o quadro do mesmo timestamp. */
static void match_real(DaCheck* c, uint32_t crc_frame, uint32_t crc_object)
{
    if (crc_frame == crc_object) c->c.matched++;
    else c->c.corrompidos++;
}

static void real_video(DaCheck* c, const uint8_t* q, size_t n, uint32_t ts)
{
    uint32_t crc = da_crc_nals(q, n);
    int i = (int)(ts % DA_WINDOW);
    if (c->pend_has[i] && c->pend_ts[i] == ts) { match_real(c, crc, c->pend_crc[i]); c->pend_has[i] = 0; }
    c->real_ts[i] = ts;
    c->real_crc[i] = crc;
    c->real_has[i] = 1;
}

static void real_object(DaCheck* c, uint32_t num, uint32_t crc, uint32_t ts_ref)
{
    if (!c->has_obj) { c->has_obj = 1; c->obj_smaller = c->obj_larger = num; }
    if (num < c->obj_smaller) c->obj_smaller = num;
    if (num > c->obj_larger) c->obj_larger = num;
    int i = (int)(ts_ref % DA_WINDOW);
    if (c->real_has[i] && c->real_ts[i] == ts_ref) { match_real(c, c->real_crc[i], crc); return; }
    if (c->pend_has[i]) c->c.without_frame++;
    c->pend_ts[i] = ts_ref;
    c->pend_crc[i] = crc;
    c->pend_num[i] = num;
    c->pend_has[i] = 1;
}
int da_message(uint32_t seg, char* output, size_t cap) { return snprintf(output, cap, "seg=%u", seg); }

/* ------------------------------------------------------------------ conferencia */

void da_conf_init(DaCheck* c) { memset(c, 0, sizeof *c); }

static int known(const DaCheck* c, uint32_t num) { int i = (int)(num % DA_WINDOW); return c->has[i] && c->num[i] == num; }

static void match_object(DaCheck* c, uint32_t num, uint32_t ts_ref)
{
    if (c->ts[num % DA_WINDOW] == ts_ref) c->c.matched++;
    else c->c.object_wrong++;
}

static void match_beep(DaCheck* c, int64_t cap, uint32_t num)
{
    int64_t cv = c->cap[num % DA_WINDOW];
    if (cv < 0 || cap < 0) return;
    double d = (double)(cap - cv);
    if (d < 0) d = -d;
    c->c.pairs++;
    c->c.skew_sum_us += d;
    if (d > c->c.skew_max_us) c->c.skew_max_us = d;
}

void da_conf_video(DaCheck* c, const uint8_t* q, size_t n, uint32_t ts, int64_t cap_ntp_us)
{
    WrtcUnit u[MAX_NALS];
    c->c.video++;
    c->c.video_bytes += (long long)n;
    int k = wrtc_nal_units(q, n, WRTC_INPUT_ANNEX_B, u, MAX_NALS);
    int found = 0, key = 0;
    uint32_t num = 0, crc_stated = 0, crc = 0;
    for (int i = 0; i < k; i++)
    {
        const uint8_t* b = q + u[i].pos;
        if ((b[0] & 0x1F) == 5) key = 1;
        if (!found && (b[0] & 0x1F) == 6 && u[i].n == SEI_BODY && b[1] == 5 && b[2] == 16 + SEI_TEXT && !memcmp(b + 3, UUID, 16))
        {
            char t[SEI_TEXT + 1];
            memcpy(t, b + 19, SEI_TEXT);
            t[SEI_TEXT] = 0;
            if (sscanf(t, "n=%8X c=%8X", &num, &crc_stated) == 2) { found = 1; continue; }
        }
        crc = wrtc_crc32c(crc, b, u[i].n);
    }
    if (k > 0 && !found && (c->real || !c->c.has_video))
    {
        /* sem o SEI: midia real (o objeto do quadro traz o CRC) */
        c->real = 1;
        c->c.has_video = 1;
        if (key) c->c.keys++;
        real_video(c, q, n, ts);
        return;
    }
    if (k <= 0 || !found || crc != crc_stated) { c->c.corrompidos++; return; }
    if (key) c->c.keys++;
    if (known(c, num)) { c->c.repeated++; return; }
    if (c->c.has_video && num < c->c.largest) c->c.outside_of_order++;
    if (!c->c.has_video) { c->c.has_video = 1; c->c.first = c->c.largest = num; }
    if (num < c->c.first) c->c.first = num;
    if (num > c->c.largest) c->c.largest = num;
    int i = (int)(num % DA_WINDOW);
    c->num[i] = num;
    c->ts[i] = ts;
    c->cap[i] = cap_ntp_us;
    c->has[i] = 1;
    if (cap_ntp_us >= 0 && !c->has_ref) { c->has_ref = 1; c->ref_num = num; c->ref_cap = cap_ntp_us; }
    /* objeto que chegou antes do quadro */
    if (c->obj_has[i] && c->obj_num[i] == num) { match_object(c, num, c->obj_ts[i]); c->obj_has[i] = 0; }
    /* bipe esperando este quadro */
    for (int b = 0; b < c->n_bipes; b++)
        if (c->beep_num[b] == num) { match_beep(c, c->beep_cap[b], num); c->beep_num[b] = c->beep_num[--c->n_bipes]; c->beep_cap[b] = c->beep_cap[c->n_bipes]; b--; }
    /* objeto velho cujo quadro nunca chegou */
    uint32_t stale = num - 300;
    int iv = (int)(stale % DA_WINDOW);
    if (num >= 300 && c->obj_has[iv] && c->obj_num[iv] == stale) { c->c.without_frame++; c->obj_has[iv] = 0; }
}

void da_conf_audio(DaCheck* c, const uint8_t* q, size_t n, uint32_t ts, int64_t cap_ntp_us)
{
    c->c.audio++;
    int previous_ok = c->with_audio && ts == c->audio_ts + DA_AUDIO_BYTES;
    if (c->with_audio && ts != c->audio_ts + DA_AUDIO_BYTES)
    {
        uint32_t jump = (ts - c->audio_ts) / DA_AUDIO_BYTES;
        if (jump > 1 && jump < 100000)
        {
            c->c.audio_lost += jump - 1;
            if ((long long)jump - 1 > c->c.audio_larger_gap) c->c.audio_larger_gap = jump - 1;
        }
    }
    long sum = 0;
    for (size_t j = 0; j < n; j++) { int x = of_law_mu(q[j]); sum += x < 0 ? -x : x; }
    int beep = n && sum / (long)n > 2000;
    /* comeco de bipe: o quadro anterior chegou e era silencio (senao o comeco pode ter se perdido) */
    if (beep && previous_ok && !c->last_beep)
    {
        c->c.bipes++;
        if (cap_ntp_us >= 0 && c->has_ref)
        {
            double k = (double)(cap_ntp_us - c->ref_cap) / DA_FRAME_US;
            int64_t est = (int64_t)c->ref_num + (int64_t)(k + (k >= 0 ? 0.5 : -0.5));
            int64_t s = (est + DA_FPS / 2) / DA_FPS;
            uint32_t num = (uint32_t)(s * DA_FPS);
            if (known(c, num)) match_beep(c, cap_ntp_us, num);
            else if (c->n_bipes < 64) { c->beep_num[c->n_bipes] = num; c->beep_cap[c->n_bipes++] = cap_ntp_us; }
        }
    }
    c->last_beep = beep;
    c->with_audio = 1;
    c->audio_ts = ts;
}

void da_conf_object(DaCheck* c, uint8_t type, uint32_t ts_ref, const uint8_t* d, size_t n)
{
    char t[64];
    uint32_t num;
    c->c.objects++;
    snprintf(t, sizeof t, "%.*s", (int)(n < 63 ? n : 63), (const char*)d);
    uint32_t crc;
    if (type == WRTC_OBJECT_JSON && sscanf(t, "{\"q\":%u,\"c\":\"%8X\"", &num, &crc) == 2) { real_object(c, num, crc, ts_ref); return; }
    if (type != WRTC_OBJECT_JSON || sscanf(t, "{\"q\":%u}", &num) != 1) { c->c.object_malformed++; return; }
    if (known(c, num)) { match_object(c, num, ts_ref); return; }
    int i = (int)(num % DA_WINDOW);
    if (c->obj_has[i]) c->c.without_frame++;                    /* o lugar era de um objeto mais velho */
    c->obj_num[i] = num;
    c->obj_ts[i] = ts_ref;
    c->obj_has[i] = 1;
}

void da_conf_message(DaCheck* c, const uint8_t* d, size_t n)
{
    char t[32];
    uint32_t seg;
    c->c.messages++;
    snprintf(t, sizeof t, "%.*s", (int)(n < 31 ? n : 31), (const char*)d);
    if (sscanf(t, "seg=%u", &seg) != 1 || (c->has_message && seg != c->last_message + 1)) c->c.message_outside++;
    c->last_message = seg;
    c->has_message = 1;
}

void da_conf_close(DaCheck* c)
{
    for (int i = 0; i < DA_WINDOW; i++) if (c->obj_has[i]) { c->c.without_frame++; c->obj_has[i] = 0; }
    for (int i = 0; i < DA_WINDOW; i++) if (c->pend_has[i]) { c->c.without_frame++; c->pend_has[i] = 0; }
    long long unique = c->c.video - c->c.corrompidos - c->c.repeated;
    if (c->real) c->c.lost_count = c->has_obj ? (long long)(c->obj_larger - c->obj_smaller + 1) - c->c.matched - c->c.corrompidos : 0;
    else c->c.lost_count = c->c.has_video ? (long long)(c->c.largest - c->c.first + 1) - unique : 0;
    if (c->c.lost_count < 0) c->c.lost_count = 0;
}

int da_conf_ok(const DaCheck* c, double skew_max_ms, char* reason, size_t cap)
{
    const DaCount* k = &c->c;
    const char* m = NULL;
    if (!k->has_video) m = "no video frame";
    else if (k->corrompidos) m = "corrupted frame";
    else if (k->object_wrong) m = "object outside its frame";
    else if (k->object_malformed) m = "objeto malformado";
    else if (k->message_outside) m = "message out of order";
    else if (k->pairs && k->skew_max_us > skew_max_ms * 1000.0) m = "beep x video offset above the limit";
    if (reason && cap) snprintf(reason, cap, "%s", m ? m : "everything checks");
    return m == NULL;
}

int da_conf_json(const DaCheck* c, char* output, size_t cap)
{
    const DaCount* k = &c->c;
    return snprintf(output, cap,
                    "{\"video\":%lld,\"lost\":%lld,\"corrupted\":%lld,\"duplicates\":%lld,\"keys\":%lld,\"audio\":%lld,\"audio_lost\":%lld,\"audio_max_gap_ms\":%lld,"
                    "\"beeps\":%lld,\"pairs\":%lld,\"skew_max_ms\":%.3f,\"objects\":%lld,\"matched\":%lld,\"wrong_object\":%lld,"
                    "\"no_frame\":%lld,\"messageList\":%lld,\"message_outside\":%lld}",
                    k->video, k->lost_count, k->corrompidos, k->repeated, k->keys, k->audio, k->audio_lost, k->audio_larger_gap * 20, k->bipes, k->pairs,
                    k->skew_max_us / 1000.0, k->objects, k->matched, k->object_wrong, k->without_frame, k->messages, k->message_outside);
}
