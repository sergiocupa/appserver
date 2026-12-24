//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): H.264 (RFC 6184, modo 1) e H.265 (RFC 7798).
//
//  Os dois tem a mesma forma: NAL unico, agregacao (STAP-A tipo 24 / AP tipo 48) e fragmentacao
//  (FU-A tipo 28 / FU tipo 49). Muda o tamanho do cabecalho do NAL (1 ou 2 bytes) e onde fica o
//  tipo. STAP-B, MTAP, FU-B e PACI (e DONL) nao sao usados pelo WebRTC e sao recusados.
//
//  Quadro-chave: os conjuntos de parametros (SPS/PPS; no H.265 tambem o VPS) vao DUAS vezes -- os
//  da frente, como vieram, e uma copia num pacote proprio logo antes da primeira fatia. O H.264
//  e o H.265 no RTP nao marcam o comeco do quadro, e o libwebrtc acha o comeco andando para tras
//  enquanto houver pacote com o mesmo timestamp: perdido justamente o primeiro pacote (o dos
//  parametros), ele montava o IDR sem SPS/PPS antes de o reenvio chegar, recusava como chave e
//  pedia outra -- e quem manda arquivo nao atende (medido na 8.3 com 10% de perda: ~2 s parado,
//  1 rodada em ~7). Com a copia, o comeco que ele acha ja tem os parametros. Custa um pacote de
//  algumas dezenas de bytes por quadro-chave. A copia vai na ordem dos originais: na ordem
//  inversa (PPS antes do SPS) o Chrome nao aceitava o comeco do fluxo -- o primeiro PPS chega antes
//  de qualquer SPS (medido: a imagem so comecava no terceiro quadro-chave). Medido com o primeiro
//  pacote de TODO quadro-chave derrubado: sem a copia o Chrome nao mostra nada (71 PLI); com ela,
//  422/422 quadros e nenhum PLI. Aqui, a copia tambem prova o comeco do quadro (prova_inicio):
//  perdido o primeiro pacote, o quadro-chave sai sem o AUD e o SEI (que nao sao repetidos), com
//  SPS, PPS e fatias iguais. Ao desempacotar, o parametro igual a um ja posto no mesmo quadro
//  (inteiro ou em FU) e descartado: com tudo chegando, o quadro montado aqui e o mandado.

#include "media/formats/wrtc_fmt_internal.h"
#include <string.h>

static const uint8_t START[4] = { 0, 0, 0, 1 };

static int type_de(const uint8_t* nal, int h265) { return h265 ? (nal[0] >> 1) & 0x3F : nal[0] & 0x1F; }
static int is_key(int type, int h265) { return h265 ? (type >= 16 && type <= 21) : type == 5; }
/* NAL que pode ir sozinha, dentro de agregacao ou fragmentada: nao e agregacao/fragmento nem tipo 0 */
static int type_simple(int type, int h265) { return h265 ? type < 48 : type >= 1 && type <= 23; }
static int e_parametro(int type, int h265) { return h265 ? type >= 32 && type <= 34 : type == 7 || type == 8; }
static int e_slice(int type, int h265) { return h265 ? type <= 31 : type >= 1 && type <= 5; }

/* A NAL ja esta no quadro em montagem, nos primeiros 'ate' bytes (Annex-B com codigo de inicio de
 * 4 bytes, como poe_nal grava)? */
static int ja_no_frame(const WrtcDepacketizer* d, size_t ate, const uint8_t* nal, size_t n)
{
    size_t i = 0;
    while (i + 4 <= ate)
    {
        size_t ini = i + 4, end = ini;
        while (end + 4 <= ate && !(d->buf[end] == 0 && d->buf[end + 1] == 0 && d->buf[end + 2] == 0 && d->buf[end + 3] == 1)) end++;
        if (end + 4 > ate) end = ate;
        if (end - ini == n && memcmp(d->buf + ini, nal, n) == 0) return 1;
        i = end;
    }
    return 0;
}

/* ================================================================== desempacotar */

static int put_nal(WrtcDepacketizer* d, const uint8_t* nal, size_t n, int h265)
{
    if (n < (size_t)(h265 ? 2 : 1)) return WRTC_ERROR_FORMAT;
    if (!type_simple(type_de(nal, h265), h265)) return WRTC_ERROR_FORMAT;     /* agregacao dentro de agregacao */
    if (e_parametro(type_de(nal, h265), h265) && ja_no_frame(d, d->n, nal, n)) { d->ct.parameters_repeated++; return WRTC_OK; }   /* a copia do quadro-chave */
    if (is_key(type_de(nal, h265), h265)) d->key = 1;
    int r = wrtc_fmt_append(d, START, 4);
    return r == WRTC_OK ? wrtc_fmt_append(d, nal, n) : r;
}

int wrtc_fmt_nal_depacketizer(WrtcDepacketizer* d, const uint8_t* c, size_t n, int h265)
{
    size_t cab = h265 ? 2 : 1;
    if (n < cab + 1) return WRTC_ERROR_FORMAT;
    int type = type_de(c, h265);
    int aggregate = h265 ? 48 : 24, fragment = h265 ? 49 : 28;
    if (type == aggregate)
    {
        if (d->is_open) return WRTC_ERROR_FORMAT;
        int k = 0;
        for (size_t i = cab; i < n;)
        {
            if (i + 2 > n) return WRTC_ERROR_FORMAT;
            size_t t = ((size_t)c[i] << 8) | c[i + 1];
            if (!t || i + 2 + t > n) return WRTC_ERROR_FORMAT;
            int r = put_nal(d, c + i + 2, t, h265);
            if (r != WRTC_OK) return r;
            i += 2 + t;
            k++;
        }
        return k ? WRTC_OK : WRTC_ERROR_FORMAT;
    }
    if (type == fragment)
    {
        if (n < cab + 2) return WRTC_ERROR_FORMAT;
        uint8_t fu = c[cab];
        int s = fu >> 7, e = (fu >> 6) & 1, ft = h265 ? fu & 0x3F : fu & 0x1F;
        if (s && e) return WRTC_ERROR_FORMAT;               /* inicio e fim no mesmo FU: proibido */
        if (s)
        {
            if (d->is_open || !type_simple(ft, h265)) return WRTC_ERROR_FORMAT;
            uint8_t h[2];
            if (h265) { h[0] = (uint8_t)((c[0] & 0x81) | (ft << 1)); h[1] = c[1]; }
            else h[0] = (uint8_t)((c[0] & 0xE0) | ft);
            d->fu_ini = d->n;
            int r = wrtc_fmt_append(d, START, 4);
            if (r == WRTC_OK) r = wrtc_fmt_append(d, h, cab);
            if (r != WRTC_OK) return r;
            if (is_key(ft, h265)) d->key = 1;
            d->is_open = 1;
            d->fu_type = ft;
        }
        else if (!d->is_open || d->fu_type != ft) return WRTC_ERROR_FORMAT;   /* pedaco sem o inicio */
        int r = wrtc_fmt_append(d, c + cab + 1, n - cab - 1);
        if (r != WRTC_OK) return r;
        if (e)
        {
            d->is_open = 0;
            /* parametro em FU igual a um ja posto no quadro: a copia do quadro-chave sai */
            if (e_parametro(ft, h265) && ja_no_frame(d, d->fu_ini, d->buf + d->fu_ini + 4, d->n - d->fu_ini - 4))
            {
                d->n = d->fu_ini;
                d->ct.parameters_repeated++;
            }
        }
        return WRTC_OK;
    }
    if (d->is_open) return WRTC_ERROR_FORMAT;                /* FU interrompido */
    if (!h265 && (type == 0 || type >= 25)) return WRTC_ERROR_SUPPORT;    /* STAP-B, MTAP, FU-B, reservados */
    if (h265 && type >= 48) return WRTC_ERROR_SUPPORT;                    /* PACI e reservados */
    return put_nal(d, c, n, h265);
}

/* ================================================================== empacotar */

int wrtc_fmt_nal_frame(WrtcPacketizer* e, int input)
{
    int h265 = e->f == WRTC_FMT_H265;
    int k = wrtc_nal_units(e->q, e->n, input, e->unid, WRTC_PACKETIZER_MAX_UNITS);
    if (k <= 0) return k < 0 ? k : WRTC_ERROR_FORMAT;
    e->n_unid = k;
    for (int i = 0; i < k; i++)
    {
        if (e->unid[i].n < (size_t)(h265 ? 3 : 2)) return WRTC_ERROR_FORMAT;
        if (is_key(type_de(e->q + e->unid[i].pos, h265), h265)) e->key = 1;
    }
    if (!e->key) return WRTC_OK;
    /* quadro-chave: copia dos parametros que vem antes da primeira fatia, num pacote proprio logo
     * antes dela (ver o cabecalho) */
    int slice = 0, np = 0;
    while (slice < k && !e_slice(type_de(e->q + e->unid[slice].pos, h265), h265)) slice++;
    for (int i = 0; i < slice; i++) np += e_parametro(type_de(e->q + e->unid[i].pos, h265), h265);
    if (!np || slice >= k || k + np > WRTC_PACKETIZER_MAX_UNITS) return WRTC_OK;
    for (int i = k - 1; i >= slice; i--) e->unid[i + np] = e->unid[i];
    for (int i = 0, j = slice; i < slice; i++)
        if (e_parametro(type_de(e->q + e->unid[i].pos, h265), h265)) e->unid[j++] = e->unid[i];
    e->n_unid = k + np;
    e->split = slice;
    return WRTC_OK;
}

int wrtc_fmt_nal_next(WrtcPacketizer* e, uint8_t* c, size_t cap, int* last)
{
    int h265 = e->f == WRTC_FMT_H265;
    size_t cab = h265 ? 2 : 1, max = e->payload_max < cap ? e->payload_max : cap;
    if (e->u >= e->n_unid) return 0;
    const uint8_t* nal = e->q + e->unid[e->u].pos;
    size_t tam = e->unid[e->u].n;

    if (!e->inside && tam <= max)
    {
        /* agrega os seguintes enquanto couberem (pelo menos dois; senao vai sozinho) */
        size_t total = cab;
        int k = 0;
        while (e->u + k < e->n_unid && total + 2 + e->unid[e->u + k].n <= max && !(k > 0 && e->split && e->u + k == e->split))
        { total += 2 + e->unid[e->u + k].n; k++; }
        if (k >= 2)
        {
            uint8_t f = 0, nri = 0, layer = 0x3F, tid = 7;
            for (int i = 0; i < k; i++)
            {
                const uint8_t* x = e->q + e->unid[e->u + i].pos;
                if (h265)
                {
                    uint8_t lid = (uint8_t)(((x[0] & 1) << 5) | (x[1] >> 3)), t = x[1] & 7;
                    f |= x[0] & 0x80;
                    if (lid < layer) layer = lid;
                    if (t < tid) tid = t;
                }
                else
                {
                    f |= x[0] & 0x80;
                    if ((x[0] & 0x60) > nri) nri = x[0] & 0x60;
                }
            }
            size_t o = 0;
            if (h265) { c[o++] = (uint8_t)(f | (48 << 1) | (layer >> 5)); c[o++] = (uint8_t)((layer << 3) | tid); }
            else c[o++] = (uint8_t)(f | nri | 24);
            for (int i = 0; i < k; i++)
            {
                const WrtcUnit* un = &e->unid[e->u + i];
                c[o++] = (uint8_t)(un->n >> 8);
                c[o++] = (uint8_t)un->n;
                memcpy(c + o, e->q + un->pos, un->n);
                o += un->n;
            }
            e->u += k;
            *last = e->u >= e->n_unid;
            return (int)o;
        }
        memcpy(c, nal, tam);
        e->u++;
        *last = e->u >= e->n_unid;
        return (int)tam;
    }

    /* fragmenta: pedacos de tamanho parecido; o cabecalho do NAL vai so no primeiro (reconstruido) */
    size_t util = max - cab - 1, data = tam - cab;
    if (!e->inside) e->remain = wrtc_fmt_packets(data, util);
    if (!e->remain) return WRTC_ERROR;
    size_t remains = data - e->inside, k = (remains + e->remain - 1) / e->remain;
    e->remain--;
    int s = e->inside == 0, end = k == remains;
    int ft = type_de(nal, h265);
    size_t o = 0;
    if (h265) { c[o++] = (uint8_t)((nal[0] & 0x81) | (49 << 1)); c[o++] = nal[1]; c[o++] = (uint8_t)((s << 7) | (end << 6) | ft); }
    else { c[o++] = (uint8_t)((nal[0] & 0xE0) | 28); c[o++] = (uint8_t)((s << 7) | (end << 6) | ft); }
    memcpy(c + o, nal + cab + e->inside, k);
    o += k;
    e->inside += k;
    if (end) { e->inside = 0; e->u++; }
    *last = e->u >= e->n_unid;
    return (int)o;
}
