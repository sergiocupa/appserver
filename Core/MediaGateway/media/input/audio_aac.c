//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Leitura da faixa AAC do MP4 (stbl: stsd/esds->ASC, stsz/stco/stsc/stts).
//
//  Camada: MediaGateway (entrada). O DECODE de AAC e da camada de codecs, e chega-se a ele
//  pelo registro, como a qualquer codec (media_decoder_open(MEDIA_CODEC_AAC); quem atende e
//  o plugin codec_aac). Aqui so se le o conteiner: o AAC sai codificado (aac_read_raw).
//
//  O moov vem de arquivo que pode estar cortado ou danificado: a leitura e a de mp4_box.h,
//  com cada contagem conferida contra a caixa e cada amostra contra o tamanho do arquivo
//  (RELEASE.html, item 2.1.1). Limitacao conhecida: assume 1 sample entry de audio.

#include "audio_aac.h"
#include "mp4_timing.h"      // mp4_moov_read / mp4_moov_libera: o moov conferido contra o arquivo
#include "mp4_box.h"
#include "memory_pool.h"   // memop_* (evita declaracao implicita -> ponteiro truncado em x64)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define rd32 mp4c_rd32
#define find_box mp4c_find

typedef struct
{
    FILE*     fp;
    uint32_t  timescale;
    // tabela plana de samples
    uint64_t* off; uint32_t* sz; uint64_t* dur; uint32_t count;
    uint32_t  index;
    uint64_t  ts_acc;      // em unidades de timescale
    // ASC (AudioSpecificConfig)
    uint8_t   asc[64]; uint32_t asc_len;
    int       rate, channels;
    // buffers
    uint8_t*  sbuf; uint32_t sbuf_cap;
} Aac;

// Extrai a ASC do esds (dentro do mp4a em stsd). Retorna 1 em sucesso. O 'mp4a' carrega tambem
// MP3 (objectTypeIndication 0x69/0x6B): so o AAC (0x40, e 0x66 a 0x68 do MPEG-2) e aceito. Antes
// qualquer esds com DecSpecificInfo passava, e um audio de outro formato iria para o decoder de AAC
// (RELEASE.html, item 2.2.3).
static int parse_esds_asc(const uint8_t* esds, uint32_t len, uint8_t* asc, uint32_t* asc_len)
{
    // esds: version/flags(4) + tags. ES_Descr(0x03) > DecoderConfigDescr(0x04) > DecSpecificInfo(0x05)=ASC.
    uint32_t p = 4; int oti = -1;
    // varre buscando a tag 0x05 (simplificado: pula tamanhos com bytes de continuacao 0x80).
    while (p < len)
    {
        uint8_t tag = esds[p++];
        uint32_t sz = 0; int b, cnt = 0;
        do { if (p >= len) return 0; b = esds[p++]; sz = (sz << 7) | (b & 0x7F); } while ((b & 0x80) && ++cnt < 4);
        if (tag == 0x05)
        {
            if (oti >= 0 && oti != 0x40 && oti != 0x66 && oti != 0x67 && oti != 0x68) return 0;   // nao e AAC
            if (sz > len - p) sz = len - p;
            if (sz > 64) sz = 64;
            if (sz == 0) return 0;
            memcpy(asc, esds + p, sz); *asc_len = sz; return 1;
        }
        if (tag == 0x03) { p += 3; }            // ES_ID(2)+flags(1)
        else if (tag == 0x04) { if (p < len) oti = esds[p]; p += 13; }   // objType(1)+stream(4)+bufSize(3)+maxBr(4)+avgBr(4)... aprox
        else { if (sz > len - p) return 0; p += sz; }   // desce/pula
    }
    return 0;
}

// Constroi a tabela plana de samples a partir de stsz/stsc/stco(co64)/stts do stbl de audio.
// Cada amostra tem de cair num chunk e terminar dentro do arquivo ('tam').
static int build_samples(Aac* a, const uint8_t* stbl, uint32_t stbl_len, uint64_t file_bytes)
{
    const uint8_t *szs, *stts; uint32_t fixed_size, ns, stts_n = 0, si = 0, e;

    if (mp4c_stsz(stbl, stbl_len, &fixed_size, &ns, &szs) != 1 || ns == 0 || ns > file_bytes) return 0;   // cada amostra ocupa ao menos 1 byte
    a->off = (uint64_t*)memop_alloc_raw(sizeof(uint64_t) * ns);
    a->sz  = (uint32_t*)memop_alloc_raw(sizeof(uint32_t) * ns);
    a->dur = (uint64_t*)memop_alloc_raw(sizeof(uint64_t) * ns);
    if (!a->off || !a->sz || !a->dur) return 0;
    a->count = ns;

    if (mp4c_samples(stbl, stbl_len, file_bytes, a->off, a->sz, ns) != (int64_t)ns) return 0;

    // duracoes (expande stts); sem stts, ou curto, repete a ultima (1024 = um quadro AAC)
    if (mp4c_table(stbl, stbl_len, BOXT('s','t','t','s'), 8, &stts, &stts_n, 0) < 0) return 0;
    for (e = 0; e < stts_n && si < ns; e++)
    {
        uint32_t cnt = rd32(stts + (size_t)e * 8), delta = rd32(stts + (size_t)e * 8 + 4), k;
        for (k = 0; k < cnt && si < ns; k++) a->dur[si++] = delta;
    }
    for (; si < ns; si++) a->dur[si] = si ? a->dur[si - 1] : 1024;
    return 1;
}

// Demux puro (SEM fdk-aac): abre o MP4, monta a tabela de samples AAC + ASC + rate/ch.
// Retorna Aac* (sem decoder) ou NULL. Sempre compilado.
static Aac* aac_demux_open(const char* mp4_path)
{
    uint8_t* moov = 0; uint32_t moov_len = 0, p = 0, t, o, s; uint64_t file_bytes = 0;
    const uint8_t* stbl = 0; uint32_t stbl_len = 0, timescale = 0;
    FILE* fp = 0; Aac* a;

    // 1) moov para a memoria, conferido contra o arquivo
    if (mp4_moov_read(mp4_path, &moov, &moov_len, &file_bytes) != 0) return 0;

    // 2) achar a trak de audio ('soun'): itera 'trak' -> mdia -> hdlr.
    while (mp4c_next(moov, moov_len, &p, &t, &o, &s))
    {
        const uint8_t* trak = moov + o; const uint8_t* mdia;
        uint32_t mo, ml, ho, hl, mdo, mdl, io, il, so, sl;
        if (t != BOXT('t','r','a','k') || !find_box(trak, s, BOXT('m','d','i','a'), &mo, &ml)) continue;
        mdia = trak + mo;
        if (!find_box(mdia, ml, BOXT('h','d','l','r'), &ho, &hl) || hl < 12 || rd32(mdia + ho + 8) != BOXT('s','o','u','n')) continue;
        if (find_box(mdia, ml, BOXT('m','d','h','d'), &mdo, &mdl)) timescale = mp4c_scale(mdia + mdo, mdl);
        if (find_box(mdia, ml, BOXT('m','i','n','f'), &io, &il) && find_box(mdia + io, il, BOXT('s','t','b','l'), &so, &sl)) { stbl = mdia + io + so; stbl_len = sl; }
        break;
    }
    if (!stbl || fopen_s(&fp, mp4_path, "rb") != 0 || !fp) { mp4_moov_free(moov); return 0; }

    a = (Aac*)memop_calloc_raw(1, sizeof(Aac));
    if (!a) { mp4_moov_free(moov); fclose(fp); return 0; }
    a->fp = fp; a->timescale = timescale ? timescale : 48000;

    // 3) ASC via stsd->mp4a->esds; rate/channels do mp4a.
    // Os filhos de uma AudioSampleEntry comecam em +36, nao em +28. O cabecalho e:
    //   8 box(size+type) + 6 reservado + 2 data_ref + 8 reservado
    //   + 2 channelcount + 2 samplesize + 2 pre_defined + 2 reservado + 4 samplerate
    // = 36: channelcount em +24 e samplerate em +32..36. Com +28 o find_box lia como
    // tamanho/tipo de box os ultimos 8 bytes do cabecalho, nao achava o esds e a ASC saia
    // vazia; como a abertura recusa ASC vazia, TODO arquivo perdia o audio.
    #define AAC_SAMPLE_ENTRY_HDR 36
    {
        uint32_t sdo, sdl;
        if (find_box(stbl, stbl_len, BOXT('s','t','s','d'), &sdo, &sdl) && sdl >= 8 + AAC_SAMPLE_ENTRY_HDR)
        {
            const uint8_t* entry = stbl + sdo + 8;       // version/flags(4)+entrycount(4)+entry...
            uint32_t entry_sz = rd32(entry), eo, el;
            if (entry_sz > sdl - 8) entry_sz = sdl - 8;   // entrada maior que a caixa: so o que cabe
            a->channels = (entry[24] << 8) | entry[25];
            a->rate     = (int)(rd32(entry + 32) >> 16);
            if (rd32(entry + 4) == BOXT('m','p','4','a') && entry_sz > AAC_SAMPLE_ENTRY_HDR &&   // AC-3, Opus etc.: nao e AAC
                find_box(entry + AAC_SAMPLE_ENTRY_HDR, entry_sz - AAC_SAMPLE_ENTRY_HDR, BOXT('e','s','d','s'), &eo, &el))
                parse_esds_asc(entry + AAC_SAMPLE_ENTRY_HDR + eo, el, a->asc, &a->asc_len);
        }
    }
    if (a->channels <= 0) a->channels = 2;
    if (a->rate <= 0) a->rate = (int)a->timescale;

    {
        int oks = build_samples(a, stbl, stbl_len, file_bytes);
        mp4_moov_free(moov);
        if (!oks || a->asc_len == 0) { aac_close(a); return 0; }
    }
    return a;
}

// ---- Passthrough (AAC codificado) -----------------------------------------
int aac_open_raw(const char* mp4_path, AacRawInfo* info, void** ctx)
{
    if (ctx) *ctx = 0;
    Aac* a = aac_demux_open(mp4_path);
    if (!a) return -1;
    if (info)
    {
        memcpy(info->asc, a->asc, a->asc_len);
        info->asc_len = (int)a->asc_len;
        info->rate = a->rate; info->channels = a->channels; info->timescale = a->timescale;
    }
    if (ctx) *ctx = a;
    else aac_close(a);
    return 0;
}

// Le a amostra 'idx' para o buffer interno. 1 = ok; -1 = falha de leitura ou de memoria.
static int read_sample(Aac* a, uint32_t idx)
{
    uint32_t need = a->sz[idx];
    if (need > a->sbuf_cap)
    {
        uint8_t* nb = (uint8_t*)memop_realloc_raw(a->sbuf, need);
        if (!nb) return -1;
        a->sbuf = nb; a->sbuf_cap = need;
    }
    if (_fseeki64(a->fp, (long long)a->off[idx], SEEK_SET) != 0) return -1;
    if (need > 0 && fread(a->sbuf, 1, need, a->fp) != need) return -1;
    return 1;
}

int aac_read_raw(void* ctx, const uint8_t** data, int* size, int64_t* dts_units, int* dur_units)
{
    Aac* a = (Aac*)ctx;
    if (!a || a->index >= a->count) return 0;
    uint32_t idx = a->index++;
    if (read_sample(a, idx) != 1) return -1;
    if (data) *data = a->sbuf;
    if (size) *size = (int)a->sz[idx];
    if (dts_units) *dts_units = (int64_t)a->ts_acc;
    if (dur_units) *dur_units = (int)a->dur[idx];
    a->ts_acc += a->dur[idx];
    return 1;
}

void aac_close(void* ctx)
{
    Aac* a = (Aac*)ctx;
    if (!a) return;
    if (a->fp) fclose(a->fp);
    memop_free_raw(a->off); memop_free_raw(a->sz); memop_free_raw(a->dur); memop_free_raw(a->sbuf);
    memop_free_raw(a);
}
