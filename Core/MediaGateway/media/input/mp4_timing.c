//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Parse embutido de MP4 (sem ffprobe): tempos por amostra (stts/ctts), lista de edicao,
//  metadados de video/audio (stsd/mdhd) e descritivos (udta/meta).
//
//  O moov vem de arquivo que pode estar cortado ou danificado: toda leitura passa pelas
//  funcoes conferidas de mp4_box.h, toda contagem e conferida contra a caixa e contra o
//  tamanho do arquivo, e toda conta de tempo e feita sem estourar 64 bits. O teste e
//  test/unittests/test_bad_mp4.c (RELEASE.html, itens 2.1.1 e 2.1.2).

#include "mp4_timing.h"
#include "mp4_box.h"
#include "memory_pool.h"   // memop_* (evita declaracao implicita -> ponteiro truncado em x64)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define rd32 mp4c_rd32
#define rd64 mp4c_rd64
#define rd16 mp4c_rd16
#define find_box mp4c_find

#define MOOV_MAX  (256u * 1024u * 1024u)   // um filme de horas tem poucos MB de moov
#define DIM_MAX   16384                      // largura/altura acima disso e campo corrompido
#define TIME_LIMIT ((int64_t)1 << 61)         // tempo (em unidades da escala) acima disso nao e de arquivo real

// ---- buffer do moov (ver mp4_timing.h) -------------------------------------------------
static void* (*g_moov_alloc)(size_t)  = 0;
static void  (*g_moov_free)(void*)  = 0;

void mp4_moov_set_allocator(void* (*alloc_fn)(size_t), void (*free_fn)(void*)) { g_moov_alloc = alloc_fn; g_moov_free = free_fn; }

uint8_t* mp4_moov_alloc(uint32_t n)
{
    return (uint8_t*)(g_moov_alloc ? g_moov_alloc((size_t)n) : memop_alloc_raw(n));
}

void mp4_moov_free(uint8_t* p)
{
    if (!p) return;
    if (g_moov_free) g_moov_free(p); else memop_free_raw(p);
}

int mp4_moov_read(const char* path, uint8_t** out, uint32_t* out_len, uint64_t* file_size)
{
    FILE* fp = 0; uint64_t file_bytes, pos = 0; uint8_t h[16]; int rc = -2;
    *out = 0; *out_len = 0;
    if (file_size) *file_size = 0;
    if (fopen_s(&fp, path, "rb") != 0 || !fp) return -1;
    if (_fseeki64(fp, 0, SEEK_END) != 0 || _ftelli64(fp) < 0) { fclose(fp); return -1; }
    file_bytes = (uint64_t)_ftelli64(fp);

    while (pos + 8 <= file_bytes)
    {
        uint64_t bsz; uint32_t hl = 8, ty;
        if (_fseeki64(fp, (long long)pos, SEEK_SET) != 0 || fread(h, 1, 8, fp) != 8) break;
        bsz = rd32(h); ty = rd32(h + 4);
        if (bsz == 1) { if (fread(h + 8, 1, 8, fp) != 8) break; bsz = rd64(h + 8); hl = 16; }
        else if (bsz == 0) bsz = file_bytes - pos;
        if (bsz < hl || bsz > file_bytes - pos) break;          // caixa maior que o resto do arquivo: cortado
        if (ty == BOXT('m','o','o','v'))
        {
            uint64_t n = bsz - hl; uint8_t* m;
            if (n == 0 || n > MOOV_MAX) { rc = -3; break; }
            m = mp4_moov_alloc((uint32_t)n);
            if (!m) { rc = -3; break; }
            if (fread(m, 1, (size_t)n, fp) != (size_t)n) { mp4_moov_free(m); rc = -4; break; }
            *out = m; *out_len = (uint32_t)n; rc = 0;
            break;
        }
        pos += bsz;
    }
    fclose(fp);
    if (rc == 0 && file_size) *file_size = file_bytes;
    return rc;
}

// ---- contas de tempo que nao estouram -------------------------------------------------
// As tabelas podem vir corrompidas com qualquer valor: a conta direta (v * 1000000 / ts)
// estoura 64 bits, e estouro de inteiro com sinal e comportamento indefinido em C. Para os
// valores de arquivo real o resultado e o mesmo da conta direta.

// v * mult / ts, truncado (v >= 0).
static int64_t scale_trunc(uint64_t v, uint32_t ts, uint32_t mult)
{
    uint64_t q = v / ts, r = v % ts;
    if (q > (uint64_t)TIME_LIMIT / mult) return TIME_LIMIT;
    return (int64_t)(q * mult + r * mult / ts);
}

// v * 1000000 / ts arredondado para o mais proximo (meio para longe de zero).
static int64_t scale_us(int64_t v, uint32_t ts)
{
    uint64_t m = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v, q = m / ts, r = m % ts, res;
    res = q > (uint64_t)TIME_LIMIT / 1000000 ? (uint64_t)TIME_LIMIT : q * 1000000 + (r * 1000000 + ts / 2) / ts;
    return v < 0 ? -(int64_t)res : (int64_t)res;
}

// v * 1000000 / ts truncado em direcao a zero, como a divisao do C.
static int64_t scale_us_trunc(int64_t v, uint32_t ts)
{
    uint64_t m = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v, q = m / ts, r = m % ts, res;
    res = q > (uint64_t)TIME_LIMIT / 1000000 ? (uint64_t)TIME_LIMIT : q * 1000000 + r * 1000000 / ts;
    return v < 0 ? -(int64_t)res : (int64_t)res;
}

// ---- trak ----------------------------------------------------------------------------

typedef struct
{
    const uint8_t* trak; uint32_t trak_len;
    const uint8_t* mdia; uint32_t mdia_len;
    const uint8_t* stbl; uint32_t stbl_len;
    uint32_t handler, timescale;
}
Trak;

// mdia/hdlr/mdhd/minf/stbl de uma trak. 1 se tem handler e stbl.
static int trak_read(const uint8_t* t, uint32_t tl, Trak* k)
{
    uint32_t mo, ml, ho, hl, mdo, mdl, io, il, so, sl;
    memset(k, 0, sizeof(*k));
    k->trak = t; k->trak_len = tl;
    if (!find_box(t, tl, BOXT('m','d','i','a'), &mo, &ml)) return 0;
    k->mdia = t + mo; k->mdia_len = ml;
    if (find_box(k->mdia, ml, BOXT('h','d','l','r'), &ho, &hl) && hl >= 12) k->handler = rd32(k->mdia + ho + 8);
    if (find_box(k->mdia, ml, BOXT('m','d','h','d'), &mdo, &mdl)) k->timescale = mp4c_scale(k->mdia + mdo, mdl);
    if (find_box(k->mdia, ml, BOXT('m','i','n','f'), &io, &il) && find_box(k->mdia + io, il, BOXT('s','t','b','l'), &so, &sl))
    { k->stbl = k->mdia + io + so; k->stbl_len = sl; }
    return k->handler != 0 && k->stbl != 0;
}

// Primeira trak com o handler pedido ('vide' ou 'soun').
static int trak_find(const uint8_t* moov, uint32_t len, uint32_t handler, Trak* k)
{
    uint32_t p = 0, t, o, s;
    while (mp4c_next(moov, len, &p, &t, &o, &s))
        if (t == BOXT('t','r','a','k') && trak_read(moov + o, s, k) && k->handler == handler) return 1;
    return 0;
}

static uint32_t movie_timescale(const uint8_t* moov, uint32_t len)
{
    uint32_t vo, vl;
    return find_box(moov, len, BOXT('m','v','h','d'), &vo, &vl) ? mp4c_scale(moov + vo, vl) : 0;
}

// Numero de amostras pelo stts. 0 se passa de 'maximo' (cada amostra ocupa ao menos um byte
// do arquivo: mais amostras que bytes e tabela inventada).
static uint32_t stts_total(const uint8_t* e, uint32_t n, uint64_t max_total)
{
    uint64_t t = 0; uint32_t i;
    for (i = 0; i < n; i++) { t += rd32(e + (size_t)i * 8); if (t > max_total || t > 0xFFFFFFFFu) return 0; }
    return (uint32_t)t;
}

// Lista de edicao da trak: soma das edicoes vazias antes da primeira nao vazia (vazio), o
// media_time dela e a soma de todas as duracoes (apresentado), em unidades da escala do filme.
// 1 = achou uma edicao nao vazia; 0 = sem lista utilizavel (ausente, so vazias ou fora de faixa).
// So a PRIMEIRA edicao nao vazia conta (montagens com varias nao sao lidas).
static int elst_read(const uint8_t* trak, uint32_t tl, int64_t* empty_dur, int64_t* media_time, uint64_t* presented)
{
    uint32_t eo, el, lo, ll, elst_version, n, i, q = 8; const uint8_t* e;
    int64_t vz = 0, mt0 = 0; uint64_t ap = 0; int edit_found = 0;
    *empty_dur = 0; *media_time = 0; if (presented) *presented = 0;
    if (!find_box(trak, tl, BOXT('e','d','t','s'), &eo, &el) || !find_box(trak + eo, el, BOXT('e','l','s','t'), &lo, &ll) || ll < 8) return 0;
    e = trak + eo + lo; elst_version = e[0]; n = rd32(e + 4);
    for (i = 0; i < n; i++)
    {
        uint64_t sd; int64_t mt;
        if (elst_version == 1) { if (q + 20 > ll) break; sd = rd64(e + q); mt = (int64_t)rd64(e + q + 8); q += 20; }
        else          { if (q + 12 > ll) break; sd = rd32(e + q); mt = (int64_t)(int32_t)rd32(e + q + 4); q += 12; }
        if (sd > (uint64_t)TIME_LIMIT || mt > TIME_LIMIT) return 0;      // nenhum arquivo real chega perto: lista corrompida
        ap += sd; if (ap > (uint64_t)TIME_LIMIT) return 0;
        if (edit_found) continue;
        if (mt < 0) { vz += (int64_t)sd; if (vz > TIME_LIMIT) return 0; }   // edicao vazia: a faixa entra atrasada
        else { mt0 = mt; edit_found = 1; }
    }
    if (!edit_found) return 0;
    *empty_dur = vz; *media_time = mt0; if (presented) *presented = ap;
    return 1;
}

// ---- tempos ----------------------------------------------------------------------------

int mp4_video_pts_ms(const char* mp4_path, int64_t** out_pts, uint32_t* out_count)
{
    uint8_t* moov = 0; uint32_t moov_len = 0, n, total, si = 0, e; uint64_t file_bytes = 0, acc = 0;
    const uint8_t* stts; int64_t* pts; Trak k;

    *out_pts = 0; *out_count = 0;
    if (mp4_moov_read(mp4_path, &moov, &moov_len, &file_bytes) != 0) return -1;
    if (!trak_find(moov, moov_len, BOXT('v','i','d','e'), &k) || !k.timescale) { mp4_moov_free(moov); return -2; }
    if (mp4c_table(k.stbl, k.stbl_len, BOXT('s','t','t','s'), 8, &stts, &n, 0) != 1) { mp4_moov_free(moov); return -3; }
    total = stts_total(stts, n, file_bytes);
    if (total == 0) { mp4_moov_free(moov); return -4; }

    pts = (int64_t*)memop_alloc_raw(sizeof(int64_t) * total);
    if (!pts) { mp4_moov_free(moov); return -5; }
    for (e = 0; e < n && si < total; e++)
    {
        uint32_t cnt = rd32(stts + (size_t)e * 8), delta = rd32(stts + (size_t)e * 8 + 4), j;
        for (j = 0; j < cnt && si < total; j++) { pts[si++] = scale_trunc(acc, k.timescale, 1000); acc += delta; }
    }
    mp4_moov_free(moov);
    *out_pts = pts; *out_count = total;
    return 0;
}

int mp4_video_times_us(const char* mp4_path, int64_t** out_pts, int64_t** out_dts, uint32_t* out_count)
{
    uint8_t* moov = 0; uint32_t moov_len = 0, movie_ts, sn, total, cn = 0, si = 0, ce = 0, ck = 0, e;
    uint64_t file_bytes = 0; const uint8_t *stts, *ctts = 0; uint8_t cver = 0;
    int64_t empty_dur = 0, media_time = 0, sum_us, acc = 0, *pts, *dts; Trak k;

    *out_pts = 0; *out_dts = 0; *out_count = 0;
    if (mp4_moov_read(mp4_path, &moov, &moov_len, &file_bytes) != 0) return -1;
    movie_ts = movie_timescale(moov, moov_len);
    if (!trak_find(moov, moov_len, BOXT('v','i','d','e'), &k) || !k.timescale) { mp4_moov_free(moov); return -2; }
    if (mp4c_table(k.stbl, k.stbl_len, BOXT('s','t','t','s'), 8, &stts, &sn, 0) != 1) { mp4_moov_free(moov); return -3; }
    total = stts_total(stts, sn, file_bytes);
    if (total == 0) { mp4_moov_free(moov); return -4; }
    if (mp4c_table(k.stbl, k.stbl_len, BOXT('c','t','t','s'), 8, &ctts, &cn, &cver) < 0) { mp4_moov_free(moov); return -3; }

    // primeira edicao nao vazia (e as vazias antes dela)
    if (!elst_read(k.trak, k.trak_len, &empty_dur, &media_time, 0)) { empty_dur = 0; media_time = 0; }
    sum_us = movie_ts ? scale_us_trunc(empty_dur, movie_ts) : 0;

    pts = (int64_t*)memop_alloc_raw(sizeof(int64_t) * total);
    dts = (int64_t*)memop_alloc_raw(sizeof(int64_t) * total);
    if (!pts || !dts) { if (pts) memop_free_raw(pts); if (dts) memop_free_raw(dts); mp4_moov_free(moov); return -5; }

    for (e = 0; e < sn && si < total; e++)
    {
        uint32_t cnt = rd32(stts + (size_t)e * 8), delta = rd32(stts + (size_t)e * 8 + 4), j;
        for (j = 0; j < cnt && si < total; j++)
        {
            int64_t off = 0;
            if (ctts && ce < cn)
            {
                uint32_t raw_cts = rd32(ctts + (size_t)ce * 8 + 4);
                off = (cver == 1) ? (int64_t)(int32_t)raw_cts : (int64_t)raw_cts;
                if (++ck >= rd32(ctts + (size_t)ce * 8)) { ce++; ck = 0; }
            }
            dts[si] = scale_us(acc - media_time, k.timescale) + sum_us;
            pts[si] = scale_us(acc + off - media_time, k.timescale) + sum_us;
            si++;
            if (acc > TIME_LIMIT) { memop_free_raw(pts); memop_free_raw(dts); mp4_moov_free(moov); return -6; }
            acc += delta;
        }
    }
    mp4_moov_free(moov);
    *out_pts = pts; *out_dts = dts; *out_count = total;
    return 0;
}

// ---- lista de edicao -----------------------------------------------------------------

// Deslocamento de UMA faixa (ver mp4_timing.h), em us. 'trak' = conteudo do box trak.
// *dur_s recebe a duracao APRESENTADA (soma das edicoes), ou fica como esta se nao ha elst.
static int64_t trak_edit_offset(const uint8_t* trak, uint32_t tl, uint32_t movie_ts, double* dur_s)
{
    uint32_t mo, ml, mdo, mdl, io, il, so, sl, ts;
    int64_t smallest = 0, empty_dur = 0, media_time = 0; uint64_t presented = 0;
    const uint8_t* mdia;
    if (!find_box(trak, tl, BOXT('m','d','i','a'), &mo, &ml)) return 0;
    mdia = trak + mo;
    if (!find_box(mdia, ml, BOXT('m','d','h','d'), &mdo, &mdl)) return 0;
    ts = mp4c_scale(mdia + mdo, mdl);
    if (!ts || !movie_ts) return 0;

    // menor tempo de composicao (stts + ctts) no comeco da faixa: com quadros B o primeiro
    // quadro APRESENTADO nao esta no tempo de midia 0, e a edicao costuma apontar para ele
    if (find_box(mdia, ml, BOXT('m','i','n','f'), &io, &il) && find_box(mdia + io, il, BOXT('s','t','b','l'), &so, &sl))
    {
        const uint8_t *stbl = mdia + io + so, *ctts, *stts; uint32_t cn, sn; uint8_t elst_version;
        if (mp4c_table(stbl, sl, BOXT('c','t','t','s'), 8, &ctts, &cn, &elst_version) == 1 && mp4c_table(stbl, sl, BOXT('s','t','t','s'), 8, &stts, &sn, 0) == 1)
        {
            uint32_t ce = 0, ck = 0, se = 0, sk = 0; int64_t dts = 0; int is_first_cts = 1, i;
            for (i = 0; i < 64 && ce < cn && se < sn; i++)
            {
                uint32_t raw_cts = rd32(ctts + (size_t)ce * 8 + 4);
                int64_t cts = dts + (elst_version == 1 ? (int64_t)(int32_t)raw_cts : (int64_t)raw_cts);
                if (is_first_cts || cts < smallest) { smallest = cts; is_first_cts = 0; }
                dts += rd32(stts + (size_t)se * 8 + 4);
                if (++ck >= rd32(ctts + (size_t)ce * 8)) { ce++; ck = 0; }
                if (++sk >= rd32(stts + (size_t)se * 8)) { se++; sk = 0; }
            }
        }
    }

    if (!elst_read(trak, tl, &empty_dur, &media_time, &presented)) media_time = smallest, empty_dur = 0;   // sem lista: comeca no primeiro quadro apresentado
    else if (dur_s && presented > 0) *dur_s = (double)presented / movie_ts;

    return scale_us_trunc(empty_dur, movie_ts) - scale_us_trunc(media_time, ts) + scale_us_trunc(smallest, ts);
}

static int edit_offsets(const uint8_t* moov, uint32_t moov_len, int64_t* video_us, int64_t* audio_us, double* video_dur_s)
{
    uint32_t movie_ts = movie_timescale(moov, moov_len), p = 0, t, o, s;
    int v = 0, a = 0;
    while (mp4c_next(moov, moov_len, &p, &t, &o, &s))
    {
        const uint8_t* trak = moov + o; uint32_t mo, ml, ho, hl;
        if (t != BOXT('t','r','a','k')) continue;
        if (find_box(trak, s, BOXT('m','d','i','a'), &mo, &ml) && find_box(trak + mo, ml, BOXT('h','d','l','r'), &ho, &hl) && hl >= 12)
        {
            uint32_t handler = rd32(trak + mo + ho + 8);
            if (handler == BOXT('v','i','d','e') && !v) { int64_t d = trak_edit_offset(trak, s, movie_ts, video_dur_s); if (video_us) *video_us = d; v = 1; }
            if (handler == BOXT('s','o','u','n') && !a) { int64_t d = trak_edit_offset(trak, s, movie_ts, 0); if (audio_us) *audio_us = d; a = 1; }
        }
    }
    return 1;
}

int mp4_edit_offsets(const char* mp4_path, int64_t* video_us, int64_t* audio_us)
{
    uint8_t* moov = 0; uint32_t moov_len = 0;
    if (video_us) *video_us = 0;
    if (audio_us) *audio_us = 0;
    if (mp4_moov_read(mp4_path, &moov, &moov_len, 0) != 0) return 0;
    edit_offsets(moov, moov_len, video_us, audio_us, 0);
    mp4_moov_free(moov);
    return 1;
}

// ---- metadados de video e audio --------------------------------------------------------

int mp4_video_info(const char* mp4_path, int* w, int* h, double* fps, char codec[8], double* duration)
{
    uint8_t* moov = 0; uint32_t moov_len = 0, so, sl, n; uint64_t file_bytes = 0; const uint8_t* stts; Trak k;

    if (w) *w = 0; if (h) *h = 0; if (fps) *fps = 0; if (duration) *duration = 0; if (codec) codec[0] = 0;
    if (mp4_moov_read(mp4_path, &moov, &moov_len, &file_bytes) != 0) return -1;
    if (!trak_find(moov, moov_len, BOXT('v','i','d','e'), &k)) { mp4_moov_free(moov); return -2; }

    // stsd -> VisualSampleEntry: width@entry+32, height@entry+34; type = codec.
    if (find_box(k.stbl, k.stbl_len, BOXT('s','t','s','d'), &so, &sl) && sl >= 8 + 36)
    {
        const uint8_t* entry = k.stbl + so + 8;   // apos version/flags(4)+entrycount(4)
        uint32_t ty = rd32(entry + 4);
        int lw = (int)rd16(entry + 32), lh = (int)rd16(entry + 34);
        if (lw > DIM_MAX || lh > DIM_MAX) lw = lh = 0;      // campo corrompido: o plano recusa
        if (w) *w = lw;
        if (h) *h = lh;
        if (codec)
        {
            if (ty == BOXT('a','v','c','1') || ty == BOXT('a','v','c','3')) strcpy_s(codec, 8, "h264");
            else if (ty == BOXT('h','v','c','1') || ty == BOXT('h','e','v','1')) strcpy_s(codec, 8, "hevc");
            else strcpy_s(codec, 8, "h264");
        }
    }

    // fps e duracao a partir do stts (com a contagem de amostras conferida contra o arquivo).
    if (k.timescale && mp4c_table(k.stbl, k.stbl_len, BOXT('s','t','t','s'), 8, &stts, &n, 0) == 1 && stts_total(stts, n, file_bytes) > 0)
    {
        double total_dur = 0, total_cnt = 0; uint32_t e;
        for (e = 0; e < n; e++) { uint32_t c = rd32(stts + (size_t)e * 8), d = rd32(stts + (size_t)e * 8 + 4); total_cnt += c; total_dur += (double)c * d; }
        if (duration) *duration = total_dur / (double)k.timescale;
        if (fps && total_dur > 0) *fps = total_cnt * (double)k.timescale / total_dur;
    }
    // A duracao que vale e a APRESENTADA: num arquivo cortado a midia tem o trecho anterior ao
    // corte, que a lista de edicao esconde (e que a fonte agora tambem descarta).
    if (duration) edit_offsets(moov, moov_len, 0, 0, duration);
    mp4_moov_free(moov);
    return 0;
}

// Formato do audio pela entrada de amostra (e, no 'mp4a', pelo objectTypeIndication do esds: o
// mesmo 'mp4a' carrega AAC e MP3). Antes toda faixa de som era anunciada como "aac", e a pagina
// prometia audio que o preparo nao entrega (RELEASE.html, item 2.2.3).
static void audio_codec_label(const uint8_t* entry, uint32_t entry_sz, char codec[8])
{
    uint32_t ty = rd32(entry + 4), eo, el;
    const char* name = 0;
    if (ty == BOXT('m','p','4','a'))
    {
        name = "mp4a";
        if (entry_sz > 36 && find_box(entry + 36, entry_sz - 36, BOXT('e','s','d','s'), &eo, &el) && el > 4)
        {
            const uint8_t* e = entry + 36 + eo; uint32_t p = 4;   // depois de versao/flags
            while (p < el)
            {
                uint8_t tag = e[p++]; uint32_t sz = 0; int b, cnt = 0;
                do { if (p >= el) break; b = e[p++]; sz = (sz << 7) | (b & 0x7F); } while ((b & 0x80) && ++cnt < 4);
                if (tag == 0x04)
                {
                    uint8_t oti = p < el ? e[p] : 0;
                    name = (oti == 0x40 || oti == 0x66 || oti == 0x67 || oti == 0x68) ? "aac"
                         : (oti == 0x69 || oti == 0x6B) ? "mp3" : (oti == 0xA5) ? "ac3" : (oti == 0xA6) ? "eac3" : "mp4a";
                    break;
                }
                if (tag == 0x03) p += 3;   // ES_ID + flags; o DecoderConfigDescriptor vem dentro
                else p += sz;
            }
        }
    }
    else if (ty == BOXT('a','c','-','3')) name = "ac3";
    else if (ty == BOXT('e','c','-','3')) name = "eac3";
    else if (ty == BOXT('O','p','u','s')) name = "opus";
    else if (ty == BOXT('f','L','a','C')) name = "flac";
    else if (ty == BOXT('a','l','a','c')) name = "alac";
    else if (ty == BOXT('s','a','m','r')) name = "amr";
    else if (ty == BOXT('l','p','c','m') || ty == BOXT('s','o','w','t') || ty == BOXT('t','w','o','s') || ty == BOXT('i','n','2','4') ||
             ty == BOXT('i','n','3','2') || ty == BOXT('f','l','3','2') || ty == BOXT('f','l','6','4') || ty == BOXT('r','a','w',' ')) name = "pcm";
    if (name) { strcpy_s(codec, 8, name); return; }
    for (int i = 0; i < 4; i++) { char ch = (char)entry[4 + i]; codec[i] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ((ch > ' ' && ch < 127) ? ch : '_'); }
    codec[4] = 0;
}

int mp4_audio_info(const char* mp4_path, char codec[8], int* rate, int* channels)
{
    uint8_t* moov = 0; uint32_t moov_len = 0, so, sl; Trak k;

    if (codec) codec[0] = 0; if (rate) *rate = 0; if (channels) *channels = 0;
    if (mp4_moov_read(mp4_path, &moov, &moov_len, 0) != 0) return -1;
    if (!trak_find(moov, moov_len, BOXT('s','o','u','n'), &k)) { mp4_moov_free(moov); return -2; }

    if (find_box(k.stbl, k.stbl_len, BOXT('s','t','s','d'), &so, &sl) && sl >= 8 + 36)
    {
        const uint8_t* entry = k.stbl + so + 8;   // AudioSampleEntry
        uint32_t entry_sz = rd32(entry); if (entry_sz > sl - 8) entry_sz = sl - 8;
        if (channels) *channels = (int)rd16(entry + 24);
        if (rate)     *rate     = (int)(rd32(entry + 32) >> 16);
        if (codec)    audio_codec_label(entry, entry_sz, codec);
    }
    mp4_moov_free(moov);
    return 0;
}

// ---- bitrate de uma faixa ----------------------------------------------------------------

// Soma dos tamanhos das amostras da faixa sobre a duracao da midia, em bits/s. 0 = nao leu.
static int track_bitrate(const char* mp4_path, uint32_t handler)
{
    uint8_t* moov = 0; uint32_t moov_len = 0, fixed_size, ns, n, i; uint64_t file_bytes = 0, bytes = 0; double dur = 0;
    const uint8_t *szs, *stts; Trak k; int bps = 0;
    if (mp4_moov_read(mp4_path, &moov, &moov_len, &file_bytes) != 0) return 0;
    if (trak_find(moov, moov_len, handler, &k) && k.timescale &&
        mp4c_stsz(k.stbl, k.stbl_len, &fixed_size, &ns, &szs) == 1 && ns > 0 &&
        mp4c_table(k.stbl, k.stbl_len, BOXT('s','t','t','s'), 8, &stts, &n, 0) == 1)
    {
        for (i = 0; i < ns; i++) bytes += fixed_size ? fixed_size : rd32(szs + (size_t)i * 4);
        for (i = 0; i < n; i++) dur += (double)rd32(stts + (size_t)i * 8) * rd32(stts + (size_t)i * 8 + 4);
        dur /= k.timescale;
        if (dur > 0 && bytes <= file_bytes) { double b = (double)bytes * 8.0 / dur; bps = b > 2e9 ? 2000000000 : (int)(b + 0.5); }
    }
    mp4_moov_free(moov);
    return bps;
}

int mp4_video_bitrate(const char* mp4_path) { return track_bitrate(mp4_path, BOXT('v','i','d','e')); }
int mp4_audio_bitrate(const char* mp4_path) { return track_bitrate(mp4_path, BOXT('s','o','u','n')); }

// ---- amostras dentro do arquivo -----------------------------------------------------------

int mp4_samples_in_file(const char* mp4_path)
{
    uint8_t* moov = 0; uint32_t moov_len = 0, p = 0, t, o, s; uint64_t file_bytes = 0; int ok = 1, n_bands = 0; Trak k;
    if (mp4_moov_read(mp4_path, &moov, &moov_len, &file_bytes) != 0) return 0;
    while (ok && mp4c_next(moov, moov_len, &p, &t, &o, &s))
        if (t == BOXT('t','r','a','k') && trak_read(moov + o, s, &k) && (k.handler == BOXT('v','i','d','e') || k.handler == BOXT('s','o','u','n')))
        {
            n_bands++;
            ok = mp4c_samples(k.stbl, k.stbl_len, file_bytes, 0, 0, 0) >= 0;
        }
    mp4_moov_free(moov);
    return ok && n_bands > 0;
}

// ---- metadados descritivos (titulo, autor, ...) ------------------------------

// Copia texto UTF-8 de 'n' bytes, sem caracteres de controle e sem espacos nas pontas.
static void meta_text(char* out, size_t cap, const uint8_t* p, uint32_t n)
{
    size_t k = 0;
    for (uint32_t i = 0; i < n && k + 1 < cap; i++)
    {
        uint8_t c = p[i];
        if (c == 0) break;
        if (c < 0x20) c = ' ';
        if (k == 0 && c == ' ') continue;
        out[k++] = (char)c;
    }
    while (k > 0 && out[k - 1] == ' ') k--;
    out[k] = 0;
}

static char* meta_field(Mp4Meta* m, uint32_t type, size_t* cap)
{
    switch (type)
    {
        case BOXT(0xA9,'n','a','m'):                              *cap = sizeof(m->Title);    return m->Title;
        case BOXT(0xA9,'A','R','T'): case BOXT('a','A','R','T'): *cap = sizeof(m->Author);     return m->Author;
        case BOXT(0xA9,'a','l','b'):                              *cap = sizeof(m->Album);     return m->Album;
        case BOXT(0xA9,'d','a','y'):                              *cap = sizeof(m->Data);      return m->Data;
        case BOXT('d','e','s','c'): case BOXT('l','d','e','s'):
        case BOXT(0xA9,'c','m','t'): case BOXT(0xA9,'d','e','s'): *cap = sizeof(m->Description); return m->Description;
        case BOXT(0xA9,'g','e','n'):                              *cap = sizeof(m->Genre);    return m->Genre;
        default: return 0;
    }
}

// ilst: cada item e um box com o tipo do campo e, dentro, um 'data' [tipo 4][locale 4][valor].
// So texto UTF-8 (tipo 1); o primeiro valor encontrado de cada campo vale.
static void meta_ilst(Mp4Meta* m, const uint8_t* b, uint32_t len)
{
    uint32_t p = 0;
    while (p + 8 <= len)
    {
        uint32_t sz = rd32(b + p), ty = rd32(b + p + 4);
        if (sz < 8 || sz > len - p) break;
        size_t cap; char* dst = meta_field(m, ty, &cap);
        uint32_t d_o, d_l;
        if (dst && !dst[0] && find_box(b + p + 8, sz - 8, BOXT('d','a','t','a'), &d_o, &d_l) && d_l >= 8 && rd32(b + p + 8 + d_o) == 1)
            meta_text(dst, cap, b + p + 8 + d_o + 8, d_l - 8);
        p += sz;
    }
}

// meta e um "full box" (4 bytes de versao/flags antes dos filhos); o ilst esta dentro dele.
static void meta_box(Mp4Meta* m, const uint8_t* b, uint32_t len)
{
    if (len < 4) return;
    uint32_t io, il;
    if (find_box(b + 4, len - 4, BOXT('i','l','s','t'), &io, &il)) meta_ilst(m, b + 4 + io, il);
}

// udta: o meta/ilst (iTunes) ou, no QuickTime antigo, os campos direto ([tam 2][idioma 2][texto]).
static void meta_udta(Mp4Meta* m, const uint8_t* b, uint32_t len)
{
    uint32_t p = 0;
    while (p + 8 <= len)
    {
        uint32_t sz = rd32(b + p), ty = rd32(b + p + 4);
        if (sz < 8 || sz > len - p) break;
        if (ty == BOXT('m','e','t','a')) meta_box(m, b + p + 8, sz - 8);
        else
        {
            size_t cap; char* dst = meta_field(m, ty, &cap);
            if (dst && !dst[0] && sz >= 12)
            {
                uint32_t n = rd16(b + p + 8);
                if (n <= sz - 12) meta_text(dst, cap, b + p + 12, n);
            }
        }
        p += sz;
    }
}

int mp4_metadata(const char* mp4_path, Mp4Meta* m)
{
    uint8_t* moov = 0; uint32_t moov_len = 0, o, l;
    memset(m, 0, sizeof(*m));
    if (mp4_moov_read(mp4_path, &moov, &moov_len, 0) != 0) return 0;
    if (find_box(moov, moov_len, BOXT('u','d','t','a'), &o, &l)) meta_udta(m, moov + o, l);
    if (find_box(moov, moov_len, BOXT('m','e','t','a'), &o, &l)) meta_box(m, moov + o, l);   // meta direto no moov
    mp4_moov_free(moov);
    return 1;
}

int mp4_metadata_is_descriptive(const Mp4Meta* m)
{
    return m && (m->Title[0] || m->Author[0] || m->Album[0] || m->Description[0]);
}
