//  Testes do caminho de VIDEO: tempos do MP4 (lista de edicao, quadros B), copia sem
//  recodificar, manifestos e sessao.
//
//  O que eles guardam e o que ja quebrou e so apareceu olhando a saida com ferramenta de fora:
//  trecho escondido de arquivo cortado aparecendo no HLS, video comecando um quadro depois do
//  zero, audio atrasado que fazia o player pular o comeco, texto de codec fixo no manifesto,
//  init de H.265 gravado como H.264, manifesto que nao batia com os segmentos a 29,97 fps.
//
//  Todos sao AUTOCONTIDOS: a entrada e gerada aqui, com o encoder e o muxer do projeto. O
//  conteudo dos quadros nao importa para quem copia sem recodificar -- importam os TEMPOS --,
//  entao um arquivo "com quadros B" e um arquivo comum gravado com os tempos de apresentacao
//  e de decodificacao que um arquivo com quadros B teria. A saida e conferida lendo as caixas
//  dos arquivos gerados (tfdt, trun, avcC, hvcC), nao por ida e volta no proprio leitor.

#include "tests.h"
#include "media_codec.h"
#include "memory_pool.h"
#include "media_source.h"
#include "sync_gateway.h"
#include "gw_decode.h"       // gw_vdec_available: H.264/H.265 nao passam pela tabela de decoders de media_codec
#include "gw_path.h"
#include "mux_mp4.h"
#include "mp4_timing.h"
#include "h26x_util.h"
#include "aac_silence.h"
#include "frag_session.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#define LARG 320
#define HEIGHT  240
#define FOLDER t_tmp("video")   /* por processo no CTest (ctest_core.h) */

#define MAXQ  256     // quadros de uma entrada
#define MAXA  1024    // amostras de um segmento
#define MAXS  16      // segmentos de uma faixa

#define AUD_RATE   44100
#define AUD_BYTES  20     // tamanho do quadro "de verdade" (diferente do de silencio, que tem 9)
static const unsigned char ASC_LC_STEREO[2] = { 0x12, 0x10 };   // AAC-LC, 44,1 kHz, 2 canais

// ---- leitura de arquivos e caixas --------------------------------------------------------

static unsigned char* read_file(const char* path, long* n)
{
    FILE* f = fopen(path, "rb");
    unsigned char* d;
    long t;
    *n = 0;
    if (!f) return 0;
    fseek(f, 0, SEEK_END); t = ftell(f); fseek(f, 0, SEEK_SET);
    d = (unsigned char*)malloc((size_t)t + 1);
    if (d && fread(d, 1, (size_t)t, f) != (size_t)t) { free(d); d = 0; }
    fclose(f);
    if (d) { d[t] = 0; *n = t; }
    return d;
}

// Posicao do tipo de caixa (4 letras) a partir de 'de'; -1 se nao ha.
static long find4(const unsigned char* d, long n, const char* t, long from)
{
    long i;
    for (i = from < 0 ? 0 : from; i + 4 <= n; i++) if (memcmp(d + i, t, 4) == 0) return i;
    return -1;
}

static int has_box(const char* path, const char* type)
{
    long n; unsigned char* d = read_file(path, &n);
    int ok = d && find4(d, n, type, 0) >= 0;
    free(d);
    return ok;
}

static unsigned long be32(const unsigned char* p)
{ return ((unsigned long)p[0] << 24) | ((unsigned long)p[1] << 16) | ((unsigned long)p[2] << 8) | p[3]; }

static long long be64(const unsigned char* p) { return ((long long)be32(p) << 32) | (long long)be32(p + 4); }

typedef struct { long long dts, pts; int dur, tam, key; } Sample;
typedef struct { long long tfdt; int trun_ver, n; long long smaller_pts; Sample a[MAXA]; } Segment;

// Um segmento fMP4 (moof + mdat): tempo-base (tfdt) e as amostras do trun. 0 em sucesso.
static int read_segment(const char* path, Segment* s)
{
    long n, p, q; unsigned char* d = read_file(path, &n);
    unsigned long fl, cnt, i;
    long long dts;
    long moof;

    memset(s, 0, sizeof(*s));
    if (!d) return -1;
    if (n < 16 || memcmp(d + 4, "moof", 4) != 0) { free(d); return -2; }
    moof = (long)be32(d);
    if (moof > n) moof = n;

    p = find4(d, moof, "tfdt", 0);
    if (p < 0) { free(d); return -3; }
    s->tfdt = (d[p + 4] == 1) ? be64(d + p + 8) : (long long)be32(d + p + 8);

    p = find4(d, moof, "trun", 0);
    if (p < 0) { free(d); return -4; }
    s->trun_ver = d[p + 4];
    fl  = be32(d + p + 4) & 0xFFFFFF;
    cnt = be32(d + p + 8);
    q = p + 12;
    if (fl & 0x001) q += 4;
    if (fl & 0x004) q += 4;
    dts = s->tfdt;
    for (i = 0; i < cnt && s->n < MAXA && q + 16 <= n; i++)
    {
        Sample* a = &s->a[s->n];
        long cts = 0; unsigned long flg = 0;
        if (fl & 0x100) { a->dur = (int)be32(d + q); q += 4; }
        if (fl & 0x200) { a->tam = (int)be32(d + q); q += 4; }
        if (fl & 0x400) { flg = be32(d + q); q += 4; }
        if (fl & 0x800) { unsigned long b = be32(d + q); cts = (s->trun_ver == 1) ? (long)(int)b : (long)b; q += 4; }
        a->dts = dts; a->pts = dts + cts; a->key = (flg & 0x10000) ? 0 : 1;
        if (s->n == 0 || a->pts < s->smaller_pts) s->smaller_pts = a->pts;
        dts += a->dur; s->n++;
    }
    free(d);
    return (unsigned long)s->n == cnt ? 0 : -5;
}

static Segment g_seg[MAXS];    // os testes rodam um de cada vez
static Segment g_aud[MAXS];

// Escala de tempo (mdhd) do init da faixa; 0 = nao achou.
static unsigned long scale_of_init(const char* folder, const char* name)
{
    char arq[600]; long n, p; unsigned char* d; unsigned long e = 0;
    snprintf(arq, sizeof(arq), "%s/init-%s.mp4", folder, name);
    d = read_file(arq, &n);
    if (!d) return 0;
    p = find4(d, n, "mdhd", 0);
    if (p >= 0 && p + 28 <= n) e = d[p + 4] == 1 ? be32(d + p + 24) : be32(d + p + 16);
    free(d);
    return e;
}

// Todos os segmentos <pasta>/<nome>-N.m4s, em ordem. Devolve quantos leu. O video do HLS e em
// 90000 (pendencia 3.4) e o audio na taxa de amostragem: os tempos do VIDEO voltam em ms, como os
// casos comparam (a fonte e em ms, entao 90000 -> ms e exato). O audio fica na escala dele.
static int read_track(const char* folder, const char* name, Segment* segs)
{
    int k;
    unsigned long esc = scale_of_init(folder, name);
    int converts = esc == 90000;
    for (k = 0; k < MAXS; k++)
    {
        char arq[600];
        snprintf(arq, sizeof(arq), "%s/%s-%d.m4s", folder, name, k);
        if (!gw_file_exists(arq)) break;
        if (read_segment(arq, &segs[k]) != 0) return -1;
        if (converts)
        {
            Segment* s = &segs[k];
            s->tfdt = s->tfdt * 1000 / 90000; s->smaller_pts = s->smaller_pts * 1000 / 90000;
            for (int i = 0; i < s->n; i++)
            { s->a[i].dts = s->a[i].dts * 1000 / 90000; s->a[i].pts = s->a[i].pts * 1000 / 90000; s->a[i].dur = (int)((long long)s->a[i].dur * 1000 / 90000); }
        }
    }
    return k;
}

static int total_samples(const Segment* s, int n) { int t = 0, i; for (i = 0; i < n; i++) t += s[i].n; return t; }

// Inicio de cada segmento da 'qual'-esima <SegmentTimeline> do manifesto (r expandido).
static int read_timeline(const char* txt, int which, long long* t, int max)
{
    const char* p = txt; const char* end;
    int i, n = 0;
    for (i = 0; i <= which; i++) { p = strstr(p, "<SegmentTimeline>"); if (!p) return -1; p += 17; }
    end = strstr(p, "</SegmentTimeline>");
    if (!end) return -1;
    while ((p = strstr(p, "<S ")) != 0 && p < end)
    {
        const char* ft = strstr(p, "t=\""); const char* fd = strstr(p, "d=\""); const char* fr = strstr(p, "r=\"");
        const char* close_item = strchr(p, '>');
        long long tt, dd; int rr = 0, k;
        if (!ft || !fd || !close_item || ft > close_item || fd > close_item) return -1;
        tt = atoll(ft + 3); dd = atoll(fd + 3);
        if (fr && fr < close_item) rr = atoi(fr + 3);
        for (k = 0; k <= rr && n < max; k++) t[n++] = tt + dd * k;
        p = close_item;
    }
    return n;
}

static int cmp_ll(const void* a, const void* b)
{ long long x = *(const long long*)a, y = *(const long long*)b; return x < y ? -1 : x > y ? 1 : 0; }

// ---- entrada: MP4 gravado com os tempos que se quer testar -------------------------------

typedef struct
{
    MediaCodec codec;
    int frames;
    int num, den;        // taxa de quadros = num/den
    int frames_b;       // 1: tempos de arquivo com quadros B (I P B B P B B ..., por grupo); 2: so nos grupos depois de zero
    int hidden;      // quadros apresentados antes de zero (arquivo cortado sem recodificar)
    int audio;           // 1 = faixa AAC
    int audio_ini_ms;    // onde o audio entra: > 0 atrasado (edicao vazia), < 0 comeco escondido
    int key_each;      // pede quadro-chave a cada N (o encoder pode ter a propria cadencia)
    int ends_in_key;   // 1: descarta o que vem depois do ultimo quadro-chave
}
Recipe;

typedef struct { int n, n_audio; long long pts[MAXQ], dts[MAXQ]; int key[MAXQ], tam[MAXQ]; } Times;   // ms; tam em bytes

static long long t_ms(const Recipe* r, long long frame) { return frame * 1000 * r->den / r->num; }

// Ordem de APRESENTACAO do quadro que e o i-esimo na ordem de decodificacao. Com quadros B o
// grupo e I P B B P B B ...: o P e decodificado antes dos dois B que aparecem antes dele. Os
// grupos comecam onde o ENCODER pos quadro-chave (tp->chave), nao onde foi pedido: um
// quadro-chave nunca e apresentado antes de ser decodificado, e um tempo inventado que
// violasse isso nao existiria num arquivo de verdade.
static long long presentation(const Recipe* r, const Times* tp, int i)
{
    int g0 = i, g1 = i + 1, l, tam, trio;
    if (!r->frames_b) return i;
    while (g0 > 0 && !tp->key[g0]) g0--;
    while (g1 < tp->n && !tp->key[g1]) g1++;
    l = i - g0; tam = g1 - g0;
    if (l == 0) return g0;
    // 2: o grupo que tem o trecho escondido fica em ordem de decodificacao. Esse grupo PASSA
    // PELO DECODER, e ali um tempo de quadro B inventado sobre um fluxo que nao reordena de
    // verdade nao bate com a ordem em que o decoder devolve os quadros.
    if (r->frames_b == 2 && g0 <= r->hidden) return i;
    trio = l - ((l - 1) % 3);                 // primeiro do trio P B B
    if (trio + 2 >= tam) return i;            // trio incompleto no fim do grupo: ordem de decodificacao
    return g0 + (((l - 1) % 3 == 0) ? l + 2 : l - 1);
}

static void fills(unsigned char* y, unsigned char* u, unsigned char* v, int frame)
{
    int i, j;
    for (j = 0; j < HEIGHT; j++)
        for (i = 0; i < LARG; i++)
            y[j * LARG + i] = (unsigned char)((i + j + frame * 3) & 0xFF);
    memset(u, 128, (size_t)(LARG / 2) * (HEIGHT / 2));
    memset(v, 128, (size_t)(LARG / 2) * (HEIGHT / 2));
}

typedef struct { H26xToLen conv; Times* tp; unsigned char* datum[MAXQ]; int tam[MAXQ]; } Collector;

// Guarda o pacote (ja com prefixo de tamanho): os tempos so sao atribuidos depois do encode,
// quando se sabe onde cairam os quadros-chave.
static void keep_packet(Collector* g, const MediaPacket* pk)
{
    uint8_t* out = 0;
    int alen = h26x_tl_feed(&g->conv, pk->Data, pk->Size, &out);
    int i = g->tp->n;
    if (alen <= 0 || i >= MAXQ) return;
    g->datum[i] = (unsigned char*)malloc((size_t)alen);
    memcpy(g->datum[i], out, (size_t)alen);
    g->tam[i] = alen;
    g->tp->key[i] = pk->KeyFrame ? 1 : 0;
    g->tp->n++;
}

static Collector g_collector;   // grande demais para a pilha; os testes rodam um de cada vez

// Gera o MP4 da receita. 0 em sucesso; 'tp' recebe os tempos gravados (ms).
static int generate_mp4(const char* path, const Recipe* rc, Times* tp)
{
    MediaEncoderParams p;
    MediaEncoder* enc;
    MediaPacket pk;
    Collector* g = &g_collector;
    Mp4Mux* mux = 0;
    unsigned char *y, *u, *v;
    int f, i, rc_send = 0, encoded = 0;

    memset(tp, 0, sizeof(*tp));
    memset(&p, 0, sizeof(p));
    p.Codec = rc->codec; p.Width = LARG; p.Height = HEIGHT;
    p.Fps = (rc->num + rc->den / 2) / rc->den; p.BitrateBps = 400000; p.Threads = 2;

    enc = media_encoder_open(&p);
    if (!enc) return -1;

    memset(g, 0, sizeof(*g));
    g->tp = tp;
    h26x_tl_init(&g->conv, rc->codec == MEDIA_CODEC_H265);

    y = (unsigned char*)malloc(LARG * HEIGHT);
    u = (unsigned char*)malloc(LARG * HEIGHT / 4);
    v = (unsigned char*)malloc(LARG * HEIGHT / 4);

    for (f = 0; f < rc->frames; f++)
    {
        MediaFrame fr;
        fills(y, u, v, f);
        memset(&fr, 0, sizeof(fr));
        fr.Kind = MEDIA_KIND_VIDEO; fr.Width = LARG; fr.Height = HEIGHT;
        fr.Y = y; fr.StrideY = LARG; fr.U = u; fr.StrideU = LARG / 2; fr.V = v; fr.StrideV = LARG / 2;
        fr.Pts = f;
        fr.KeyFrame = (rc->key_each > 0 && f % rc->key_each == 0);
        if (enc->SendFrame(enc, &fr) < 0) { rc_send = -3; break; }
        while (enc->ReceivePacket(enc, &pk) == 1) keep_packet(g, &pk);
    }
    if (rc_send == 0)
    {
        enc->SendFrame(enc, 0);
        while (enc->ReceivePacket(enc, &pk) == 1) keep_packet(g, &pk);
    }

    if (rc_send == 0 && tp->n > 0 && h26x_tl_ready(&g->conv))
    {
        const uint8_t* asc = rc->audio ? ASC_LC_STEREO : 0;
        int asc_len = rc->audio ? (int)sizeof(ASC_LC_STEREO) : 0;
        if (rc->codec == MEDIA_CODEC_H265)
            mux = mp4_open_hevc(path, LARG, HEIGHT, g->conv.cfg, g->conv.cfg_len, asc, asc_len, AUD_RATE, 2);
        else
            mux = mp4_open2(path, LARG, HEIGHT, g->conv.cfg, g->conv.cfg_len, asc, asc_len, AUD_RATE, 2);
    }

    encoded = tp->n;
    if (rc->ends_in_key)
    {
        int ult = tp->n - 1;
        while (ult > 0 && !tp->key[ult]) ult--;
        if (ult > 0) tp->n = ult + 1;
    }

    if (mux)
    {
        long long end_ms;
        tp->key[0] = 1;   // o primeiro quadro abre o primeiro grupo
        for (i = 0; i < tp->n; i++)
        {
            tp->tam[i] = g->tam[i];
            tp->pts[i] = t_ms(rc, presentation(rc, tp, i) - rc->hidden);
            tp->dts[i] = t_ms(rc, (long long)i - (rc->frames_b ? 1 : 0) - rc->hidden);
            mp4_write_video2(mux, tp->pts[i], tp->dts[i], tp->key[i], g->datum[i], g->tam[i]);
        }
        if (rc->audio)
        {
            unsigned char frame[AUD_BYTES];
            long long samples;
            end_ms = t_ms(rc, tp->n);
            samples = end_ms * AUD_RATE / 1000;
            int na = (int)((samples + 1023) / 1024), k;
            memset(frame, 0x5A, sizeof(frame));
            mp4_set_audio_start(mux, rc->audio_ini_ms);
            for (k = 0; k < na; k++) mp4_write_audio(mux, 1024, frame, (int)sizeof(frame));
            tp->n_audio = na;
        }
        mp4_close(mux);
    }

    for (i = 0; i < encoded; i++) free(g->datum[i]);
    h26x_tl_free(&g->conv);
    enc->Close(enc);
    free(y); free(u); free(v);

    if (rc_send != 0) return rc_send;
    if (!mux) return -2;
    return 0;
}

static void file_path(char* out, int tam, const char* name)
{
    gw_mkdir_p(FOLDER);
    snprintf(out, (size_t)tam, "%s/%s", FOLDER, name);
}

// ---- gateway --------------------------------------------------------------------------------

typedef struct { int done, error; char track[400]; } Ev;

static void on_event(void* user, const GwEvent* e)
{
    Ev* g = (Ev*)user;
    switch (e->Kind)
    {
        case GW_EV_DONE:  g->done = 1; break;
        case GW_EV_ERROR: g->error = 1; break;
        case GW_EV_TRACK_START:
            if (!g->track[0] && e->Message) snprintf(g->track, sizeof(g->track), "%s", e->Message);
            break;
        default: break;
    }
}

static int run_gw(const char* input, const MediaProfile* p, const char* folder, Ev* ev)
{
    MediaSource* src;
    GwFeedback fb;
    int rc;

    gw_rmtree(folder);
    gw_mkdir_p(folder);
    src = source_file_open(input);
    if (!src) return -100;

    memset(ev, 0, sizeof(*ev));
    memset(&fb, 0, sizeof(fb));
    fb.Fn = on_event; fb.User = ev;
    rc = gateway_run(src, p, folder, &fb, 0);
    src->Close(src);
    return rc;
}

// Perfil que herda tudo da entrada: mesma resolucao, mesmo codec, uma pista -- e o pedido de
// copia sem recodificar.
static void profile_copy(MediaProfile* p, Container c)
{
    memset(p, 0, sizeof(*p));
    p->Container = c; p->AudioCodec = MEDIA_CODEC_AAC; p->SegmentMs = 1000; p->Mode = GW_VOD;
}

#define NEEDS_ENCODER(r, c) \
    do { if (!media_codec_available(c)) T_SKIP((r), "%s encoder not available in this build", media_codec_name(c)); } while (0)
#define NEEDS_DECODER(r, c) \
    do { if (!gw_vdec_available(c)) T_SKIP((r), "%s decoder not available in this build", media_codec_name(c)); } while (0)

// As tres receitas que se repetem.
static const Recipe ARQ_COMMON    = { MEDIA_CODEC_H264, 93, 25, 1, 1, 0,  1, 0,    31 };   // com quadros B
static const Recipe ARQ_CUT  = { MEDIA_CODEC_H264, 60, 25, 1, 0, 10, 1, -200, 30 };   // 10 quadros escondidos
static const Recipe ARQ_LATE = { MEDIA_CODEC_H264, 61, 25, 1, 0, 0,  1, 500,  30 };   // audio entra em 0,5 s

// ---- tempos lidos do MP4 --------------------------------------------------------------------

// Confere a tabela de tempos de 'arq' contra os tempos gravados. "" se bate; senao, o motivo.
static const char* check_times(const char* arq, const Times* tp, char* why, int tam)
{
    int64_t *pts = 0, *dts = 0; uint32_t n = 0, i;
    int rc = mp4_video_times_us(arq, &pts, &dts, &n);
    why[0] = 0;
    if (rc != 0) snprintf(why, (size_t)tam, "mp4_video_times_us devolveu %d", rc);
    else if ((int)n != tp->n) snprintf(why, (size_t)tam, "expected %d frames in the table, got %u", tp->n, n);
    else
        for (i = 0; i < n; i++)
            if (pts[i] != tp->pts[i] * 1000 || dts[i] != tp->dts[i] * 1000)
            {
                snprintf(why, (size_t)tam, "frame %u: expected pts=%lld dts=%lld us, got pts=%lld dts=%lld",
                         i, tp->pts[i] * 1000, tp->dts[i] * 1000, (long long)pts[i], (long long)dts[i]);
                break;
            }
    if (pts) memop_free_raw(pts);
    if (dts) memop_free_raw(dts);
    return why;
}

typedef struct { int nst, v_neg, n_video, n_audio; long long preroll, v0_pts, v0_dts, a0_pts; } ReadResult;

// Le a fonte inteira pelo caminho que o gateway usa.
static int read_source(const char* arq, ReadResult* l)
{
    MediaSource* src = source_file_open(arq);
    MediaStreamInfo st[4];
    GwPacket pkt;
    int vidx = -1, aidx = -1, i;

    memset(l, 0, sizeof(*l));
    if (!src) return -1;
    memset(st, 0, sizeof(st));
    src->Info(src, st, 4, &l->nst);
    for (i = 0; i < l->nst; i++) { if (st[i].Type == MSTREAM_VIDEO && vidx < 0) vidx = i; else if (st[i].Type == MSTREAM_AUDIO && aidx < 0) aidx = i; }
    if (vidx >= 0) l->preroll = (long long)st[vidx].PrerollUs;
    while (src->Read(src, &pkt) == 1)
    {
        if (pkt.Stream == vidx)
        {
            if (l->n_video == 0) { l->v0_pts = (long long)pkt.Pts; l->v0_dts = (long long)pkt.Dts; }
            if (pkt.Pts < 0) l->v_neg++;
            l->n_video++;
        }
        else if (pkt.Stream == aidx)
        {
            if (l->n_audio == 0) l->a0_pts = (long long)pkt.Pts;
            l->n_audio++;
        }
    }
    src->Close(src);
    return 0;
}

static long long module(long long v) { return v < 0 ? -v : v; }

void test_times_regular_file(TestResult* r)
{
    char arq[512], why[256];
    Times tp; ReadResult l;
    int64_t vo = 1, on = 1;
    int rc;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    file_path(arq, sizeof(arq), "comum.mp4");

    rc = generate_mp4(arq, &ARQ_COMMON, &tp);
    T_ASSERT(r, rc == 0, "could not generate the input (code %d)", rc);
    T_ASSERT(r, tp.n == ARQ_COMMON.frames, "the encoder returned %d packets for %d frames", tp.n, ARQ_COMMON.frames);

    T_ASSERT(r, check_times(arq, &tp, why, sizeof(why))[0] == 0, "time table: %s", why);

    // arquivo comum: a lista de edicao so compensa o atraso dos quadros B -- nada escondido
    T_ASSERT(r, mp4_edit_offsets(arq, &vo, &on) == 1, "mp4_edit_offsets did not read the moov");
    T_ASSERT(r, vo == 0 && on == 0, "expected offset 0/0, got video=%lld audio=%lld us", (long long)vo, (long long)on);

    T_ASSERT(r, read_source(arq, &l) == 0, "the source did not open the file");
    T_ASSERT(r, l.nst == 2, "expected video + audio, got %d tracks", l.nst);
    T_ASSERT(r, l.preroll == 0, "a regular file has no preroll, the source reported %lld us", l.preroll);
    T_ASSERT(r, l.v0_pts == 0 && l.v0_dts == -40000,
             "first frame: expected pts=0 dts=-40000 us (one frame before zero), got pts=%lld dts=%lld", l.v0_pts, l.v0_dts);
    T_ASSERT(r, l.n_video == tp.n && l.v_neg == 0, "expected %d frames and none before zero, got %d and %d", tp.n, l.n_video, l.v_neg);
    T_ASSERT(r, l.a0_pts == 0, "the audio should start at zero, started at %lld us", l.a0_pts);
}

void test_times_cut_file(TestResult* r)
{
    char arq[512], why[256];
    Times tp; ReadResult l;
    int64_t vo = 0, on = 0;
    int rc;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    file_path(arq, sizeof(arq), "cut.mp4");

    rc = generate_mp4(arq, &ARQ_CUT, &tp);
    T_ASSERT(r, rc == 0, "could not generate the input (code %d)", rc);
    T_ASSERT(r, tp.n == ARQ_CUT.frames, "the encoder returned %d packets for %d frames", tp.n, ARQ_CUT.frames);

    T_ASSERT(r, check_times(arq, &tp, why, sizeof(why))[0] == 0, "time table: %s", why);

    // 10 quadros de 40 ms escondidos no video; 200 ms escondidos no audio
    T_ASSERT(r, mp4_edit_offsets(arq, &vo, &on) == 1, "mp4_edit_offsets did not read the moov");
    T_ASSERT(r, vo == -400000, "video offset: expected -400000 us, got %lld", (long long)vo);
    T_ASSERT(r, on == -200000, "audio offset: expected -200000 us, got %lld", (long long)on);

    T_ASSERT(r, read_source(arq, &l) == 0, "the source did not open the file");
    T_ASSERT(r, l.preroll == 400000, "preroll: expected 400000 us, the source reported %lld", l.preroll);
    T_ASSERT(r, l.v_neg == 10, "expected 10 frames before zero, got %d", l.v_neg);
    T_ASSERT(r, l.n_video == tp.n, "expected %d frames, got %d", tp.n, l.n_video);
    T_ASSERT(r, module(l.a0_pts + 200000) <= 100, "the preroll audio should start from -200000 us, started from %lld", l.a0_pts);
}

void test_times_late_audio(TestResult* r)
{
    char arq[512];
    Times tp; ReadResult l;
    int64_t vo = 1, on = 0;
    int rc;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    file_path(arq, sizeof(arq), "atrasado.mp4");

    rc = generate_mp4(arq, &ARQ_LATE, &tp);
    T_ASSERT(r, rc == 0, "could not generate the input (code %d)", rc);

    T_ASSERT(r, mp4_edit_offsets(arq, &vo, &on) == 1, "mp4_edit_offsets did not read the moov");
    T_ASSERT(r, vo == 0, "video offset: expected 0, got %lld us", (long long)vo);
    T_ASSERT(r, on == 500000, "empty audio edit: expected 500000 us, got %lld", (long long)on);

    T_ASSERT(r, read_source(arq, &l) == 0, "the source did not open the file");
    T_ASSERT(r, l.preroll == 0, "late audio is not video preroll, the source reported %lld", l.preroll);
    T_ASSERT(r, module(l.a0_pts - 500000) <= 100, "the first audio packet should come out at 500000 us, came at %lld", l.a0_pts);
    T_ASSERT(r, l.n_audio == tp.n_audio, "expected %d audio packets, got %d", tp.n_audio, l.n_audio);
}

// ---- copia sem recodificar ------------------------------------------------------------------

void test_mp4_copy_with_b_frames(TestResult* r)
{
    char arq[512], folder[512], output[600], why[256];
    Times tp; Ev ev; MediaProfile p;
    int rc, rate = 0, ch = 0; char acodec[8] = { 0 };

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    file_path(arq, sizeof(arq), "copia_b.mp4");
    file_path(folder, sizeof(folder), "copia_b_out");

    rc = generate_mp4(arq, &ARQ_COMMON, &tp);
    T_ASSERT(r, rc == 0 && tp.n == ARQ_COMMON.frames, "could not generate the input (code %d, %d frames)", rc, tp.n);

    profile_copy(&p, CONT_MP4_FILE);
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);
    T_ASSERT(r, strstr(ev.track, "bypass") != 0, "expected a copy without reencoding, the track reported: %s", ev.track);

    gw_path_join(output, sizeof(output), folder, "output.mp4");
    T_ASSERT(r, gw_file_exists(output), "output.mp4 was not generated");
    // os dois tempos de cada quadro chegam inteiros ao arquivo de saida
    T_ASSERT(r, check_times(output, &tp, why, sizeof(why))[0] == 0, "copy times: %s", why);
    T_ASSERT(r, has_box(output, "ctts"), "a copy of a source with B-frames needs the composition table (ctts)");
    T_ASSERT(r, has_box(output, "elst"), "a copy of a source with B-frames needs the edit list (elst)");
    T_ASSERT(r, mp4_audio_info(output, acodec, &rate, &ch) >= 0 && rate == AUD_RATE, "the audio did not come along (rate read: %d)", rate);
}

void test_hls_copy_starts_at_zero(TestResult* r)
{
    char arq[512], folder[512], name[600], expected[32];
    Times tp; Ev ev; MediaProfile p;
    long long input[MAXQ], output[MAXQ];
    unsigned char* d; char* txt; long n, pos;
    int rc, nseg, naud, i, k, tot = 0, negative = 0;

    t_start(r);
    expected[0] = 0;
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    file_path(arq, sizeof(arq), "hls_b.mp4");
    file_path(folder, sizeof(folder), "hls_b_out");

    rc = generate_mp4(arq, &ARQ_COMMON, &tp);
    T_ASSERT(r, rc == 0 && tp.n == ARQ_COMMON.frames, "could not generate the input (code %d, %d frames)", rc, tp.n);

    profile_copy(&p, CONT_HLS_FMP4);
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);
    T_ASSERT(r, strstr(ev.track, "bypass") != 0, "expected a copy without reencoding, the track reported: %s", ev.track);

    nseg = read_track(folder, "source", g_seg);
    T_ASSERT(r, nseg >= 2, "expected at least 2 video segments (one per keyframe), got %d", nseg);
    T_ASSERT(r, total_samples(g_seg, nseg) == tp.n, "expected %d frames in the segments, got %d", tp.n, total_samples(g_seg, nseg));

    // o video comeca em ZERO: antes a linha do tempo inteira andava um quadro (40 ms)
    T_ASSERT(r, g_seg[0].tfdt == 0, "the first segment base time should be 0, it is %lld", g_seg[0].tfdt);
    T_ASSERT(r, g_seg[0].a[0].pts == 0, "the first frame should be presented at 0, it is at %lld ms", g_seg[0].a[0].pts);
    T_ASSERT(r, g_seg[0].trun_ver == 1, "signed composition requires trun version 1, got version %d", g_seg[0].trun_ver);

    for (k = 0; k < nseg; k++)
    {
        T_ASSERT(r, g_seg[k].a[0].key, "segment %d does not start at a keyframe", k);
        T_ASSERT(r, g_seg[k].tfdt == g_seg[k].smaller_pts,
                 "segment %d: the base time (%lld) should be that of the first presented frame (%lld)", k, g_seg[k].tfdt, g_seg[k].smaller_pts);
        for (i = 0; i < g_seg[k].n; i++)
        {
            if (g_seg[k].a[i].pts < g_seg[k].a[i].dts) negative++;
            output[tot++] = g_seg[k].a[i].pts;
        }
    }
    T_ASSERT(r, negative > 0, "a copied source with B-frames should have samples with negative composition");

    // a apresentacao de cada quadro e a da origem, sem deslocamento
    for (i = 0; i < tp.n; i++) input[i] = tp.pts[i];
    qsort(input, (size_t)tp.n, sizeof(long long), cmp_ll);
    qsort(output, (size_t)tot, sizeof(long long), cmp_ll);
    for (i = 0; i < tp.n; i++)
        T_ASSERT(r, input[i] == output[i], "presentation time %d: source %lld ms, output %lld ms", i, input[i], output[i]);

    naud = read_track(folder, "audio", g_aud);
    T_ASSERT(r, naud >= 1, "the audio track was not written");
    T_ASSERT(r, g_aud[0].tfdt == 0, "the audio should start at 0, starts at sample %lld", g_aud[0].tfdt);

    // texto de codec do manifesto = o que esta no avcC do init
    gw_path_join(name, sizeof(name), folder, "init-source.mp4");
    d = read_file(name, &n);
    T_ASSERT(r, d != 0, "init-source.mp4 was not generated");
    pos = find4(d, n, "avcC", 0);
    if (pos >= 0 && pos + 8 <= n) snprintf(expected, sizeof(expected), "avc1.%02X%02X%02X", d[pos + 5], d[pos + 6], d[pos + 7]);
    free(d);
    T_ASSERT(r, pos >= 0, "the init has no avcC");

    gw_path_join(name, sizeof(name), folder, "master.m3u8");
    txt = (char*)read_file(name, &n);
    T_ASSERT(r, txt != 0, "master.m3u8 was not generated");
    rc = strstr(txt, expected) != 0;
    free(txt);
    T_ASSERT(r, rc, "master.m3u8 should declare %s (what is in the avcC)", expected);

    gw_path_join(name, sizeof(name), folder, "master.mpd");
    txt = (char*)read_file(name, &n);
    T_ASSERT(r, txt != 0, "master.mpd was not generated");
    rc = strstr(txt, expected) != 0;
    free(txt);
    T_ASSERT(r, rc, "master.mpd should declare %s (what is in the avcC)", expected);
}

void test_hls_cut_reencodes(TestResult* r)
{
    char arq[512], folder[512], output[600], why[256];
    Times tp; Ev ev; MediaProfile p;
    int rc, nseg, naud, i, k, presented = ARQ_CUT.frames - ARQ_CUT.hidden;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    file_path(arq, sizeof(arq), "hls_cut.mp4");
    file_path(folder, sizeof(folder), "hls_cut_out");

    rc = generate_mp4(arq, &ARQ_CUT, &tp);
    T_ASSERT(r, rc == 0 && tp.n == ARQ_CUT.frames, "could not generate the input (code %d, %d frames)", rc, tp.n);

    // Pedido de copia (mesma resolucao, mesmo codec) num formato de SEGMENTOS: o trecho escondido
    // nao pode aparecer, entao o gateway recodifica e descarta os quadros anteriores a zero.
    profile_copy(&p, CONT_HLS_FMP4);
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);
    T_ASSERT(r, strstr(ev.track, "reencoded") != 0, "a cut file should be reencoded, the track reported: %s", ev.track);

    nseg = read_track(folder, "source", g_seg);
    T_ASSERT(r, nseg >= 1, "no video segment was written");
    T_ASSERT(r, total_samples(g_seg, nseg) == presented,
             "the output should have the %d frames presented by the source, has %d (the source stores %d)",
             presented, total_samples(g_seg, nseg), tp.n);
    T_ASSERT(r, g_seg[0].tfdt == 0 && g_seg[0].smaller_pts == 0, "the output should start at 0 (base time %lld, first frame %lld)", g_seg[0].tfdt, g_seg[0].smaller_pts);
    for (k = 0; k < nseg; k++)
        for (i = 0; i < g_seg[k].n; i++)
            T_ASSERT(r, g_seg[k].a[i].pts >= 0, "segment %d, sample %d with negative time (%lld ms)", k, i, g_seg[k].a[i].pts);

    // o audio do trecho escondido tambem fica de fora; sobra menos de um quadro no comeco
    naud = read_track(folder, "audio", g_aud);
    T_ASSERT(r, naud >= 1, "the audio track was not written");
    T_ASSERT(r, g_aud[0].tfdt >= 0 && g_aud[0].tfdt < 1024, "the audio should start less than one frame from zero, starts at sample %lld", g_aud[0].tfdt);
    T_ASSERT(r, g_aud[0].a[0].tam == AUD_BYTES, "the first audio frame should be from the source, not silence");

    // No MP4 de arquivo unico a copia continua: ali a lista de edicao esconde o trecho.
    profile_copy(&p, CONT_MP4_FILE);
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "single MP4: gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);
    T_ASSERT(r, strstr(ev.track, "bypass") != 0, "a single MP4 from a cut file should be copied, the track reported: %s", ev.track);
    gw_path_join(output, sizeof(output), folder, "output.mp4");
    T_ASSERT(r, check_times(output, &tp, why, sizeof(why))[0] == 0, "single MP4: copy times: %s", why);
}

// ---- audio que entra atrasado ---------------------------------------------------------------

// Confere a faixa de audio em 'segs': silencio ate 0,5 s e, dali, os quadros da origem.
static const char* check_silence(const Segment* segs, int nseg, int n_origin, char* why, int tam)
{
    int qn = 0, i, k, idx = 0;
    const int expected_list = 22050 / 1024;   // 21 quadros; sobram 546 amostras no comeco
    why[0] = 0;
    aac_silence_frame(ASC_LC_STEREO, (int)sizeof(ASC_LC_STEREO), &qn);

    if (nseg < 1) { snprintf(why, (size_t)tam, "the audio track was not written"); return why; }
    if (segs[0].tfdt != 22050 % 1024)
    { snprintf(why, (size_t)tam, "the audio should start at sample %d, starts at %lld", 22050 % 1024, segs[0].tfdt); return why; }
    for (k = 0; k < nseg && !why[0]; k++)
        for (i = 0; i < segs[k].n; i++, idx++)
        {
            const Sample* a = &segs[k].a[i];
            if (idx < expected_list && a->tam != qn)
            { snprintf(why, (size_t)tam, "sample %d should be silence (%d bytes), has %d", idx, qn, a->tam); break; }
            if (idx == expected_list && (a->tam != AUD_BYTES || a->dts != 22050))
            { snprintf(why, (size_t)tam, "the first source frame should be at sample 22050 with %d bytes; it is at %lld with %d", AUD_BYTES, a->dts, a->tam); break; }
            if (idx > expected_list && a->tam != AUD_BYTES)
            { snprintf(why, (size_t)tam, "sample %d should be from the source (%d bytes), has %d", idx, AUD_BYTES, a->tam); break; }
        }
    if (!why[0] && idx != expected_list + n_origin)
        snprintf(why, (size_t)tam, "expected %d silence frames + %d from the source, got %d in total", expected_list, n_origin, idx);
    return why;
}

void test_hls_late_audio_gets_silence(TestResult* r)
{
    static const unsigned char ASC_HE[2]  = { 0x2B, 0x10 };   // perfil 5 (HE-AAC): fora
    static const unsigned char ASC_51[2]  = { 0x12, 0x30 };   // 6 canais (5.1)
    static const unsigned char ASC_71[2]  = { 0x12, 0x38 };   // 8 canais (7.1): fora
    static const unsigned char ASC_MONO[2] = { 0x12, 0x08 };
    char arq[512], folder[512], why[256];
    Times tp; Ev ev; MediaProfile p;
    int64_t first = -1;
    int rc, nseg, naud, qn = 0;

    t_start(r);

    // o quadro de silencio so existe para o que foi validado
    T_ASSERT(r, aac_silence_frame(ASC_LC_STEREO, 2, &qn) != 0 && qn == 9, "stereo AAC-LC should have a 9-byte silence frame (got %d)", qn);
    T_ASSERT(r, aac_silence_frame(ASC_MONO, 2, &qn) != 0 && qn == 6, "mono AAC-LC should have a 6-byte silence frame (got %d)", qn);
    T_ASSERT(r, aac_silence_frame(ASC_HE, 2, &qn) == 0, "a profile other than LC should not have a silence frame");
    T_ASSERT(r, aac_silence_frame(ASC_51, 2, &qn) != 0 && qn == 26, "AAC-LC 5.1 should have a 26-byte silence frame (got %d)", qn);
    T_ASSERT(r, aac_silence_frame(ASC_71, 2, &qn) == 0, "7.1 should not have a silence frame");
    T_ASSERT(r, aac_silence_count(22050, &first) == 21 && first == 546, "0.5 s at 44.1 kHz: expected 21 frames starting at sample 546");
    T_ASSERT(r, aac_silence_count(1000, &first) == 0 && first == 1000, "less than one frame of delay gets no silence");

    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    file_path(arq, sizeof(arq), "hls_atrasado.mp4");
    file_path(folder, sizeof(folder), "hls_atrasado_out");

    rc = generate_mp4(arq, &ARQ_LATE, &tp);
    T_ASSERT(r, rc == 0, "could not generate the input (code %d)", rc);

    profile_copy(&p, CONT_HLS_FMP4);
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);

    nseg = read_track(folder, "source", g_seg);
    T_ASSERT(r, nseg >= 1 && g_seg[0].tfdt == 0, "the video should start at 0 (%d segments, base time %lld)", nseg, nseg > 0 ? g_seg[0].tfdt : -1);

    naud = read_track(folder, "audio", g_aud);
    T_ASSERT(r, check_silence(g_aud, naud, tp.n_audio, why, sizeof(why))[0] == 0, "%s", why);
}

static int g_count; static const char* g_prefix;
static void count_prefix(void* user, const char* name, int is_dir)
{ (void)user; if (!is_dir && strncmp(name, g_prefix, strlen(g_prefix)) == 0) g_count++; }

void test_dash_late_audio_and2997(TestResult* r)
{
    static const Recipe rc2997 = { MEDIA_CODEC_H264, 61, 30000, 1001, 0, 0, 1, 500, 30 };
    char arq[512], folder[512], name[600], why[256];
    Times tp; Ev ev; MediaProfile p;
    long long tl[MAXS * 4];
    char* txt; long n;
    int rc, naud, nv, na, k;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    NEEDS_ENCODER(r, MEDIA_CODEC_VP9);
    file_path(arq, sizeof(arq), "dash_atrasado.mp4");
    file_path(folder, sizeof(folder), "dash_atrasado_out");

    rc = generate_mp4(arq, &rc2997, &tp);
    T_ASSERT(r, rc == 0, "could not generate the input (code %d)", rc);

    memset(&p, 0, sizeof(p));
    p.Container = CONT_DASH_WEBM; p.VideoCodec = MEDIA_CODEC_VP9; p.AudioCodec = MEDIA_CODEC_OPUS;
    p.SegmentMs = 1000; p.Mode = GW_VOD; p.Width = 160; p.Height = 120;
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);

    // a faixa de audio do DASH (fMP4 separado) tambem ganha o silencio
    naud = read_track(folder, "dash-audio", g_aud);
    T_ASSERT(r, check_silence(g_aud, naud, tp.n_audio, why, sizeof(why))[0] == 0, "%s", why);

    // o manifesto lista exatamente o que foi gravado, a 29,97 fps
    gw_path_join(name, sizeof(name), folder, "manifest-vp9.mpd");
    txt = (char*)read_file(name, &n);
    T_ASSERT(r, txt != 0, "manifest-vp9.mpd was not generated");
    nv = read_timeline(txt, 0, tl, MAXS * 4);
    g_count = 0; g_prefix = "chunk-vp9-"; gw_dir_list(folder, count_prefix, 0);
    if (nv != g_count || nv < 2)
    {
        free(txt);
        T_ASSERT(r, nv == g_count, "the manifest lists %d video segments, the folder has %d", nv, g_count);
        T_ASSERT(r, 0, "expected at least 2 video segments, got %d", nv);
    }

    for (k = 1; ; k++) if (read_timeline(txt, k, tl, MAXS * 4) < 0) break;   // a do audio e a ultima
    na = read_timeline(txt, k - 1, tl, MAXS * 4);
    free(txt);
    T_ASSERT(r, k >= 2, "the manifest should have the audio segment list");
    T_ASSERT(r, na == naud, "the manifest lists %d audio segments, the folder has %d", na, naud);
    for (k = 0; k < na; k++)
        T_ASSERT(r, tl[k] == g_aud[k].tfdt, "audio, segment %d: the manifest says %lld, the file starts at %lld", k, tl[k], g_aud[k].tfdt);
}

// ---- manifestos a 29,97 fps -----------------------------------------------------------------

void test_manifests2997(TestResult* r)
{
    static const Recipe rc2997 = { MEDIA_CODEC_H264, 93, 30000, 1001, 1, 0, 1, 0, 31 };
    char arq[512], folder[512], name[600];
    Times tp; Ev ev; MediaProfile p;
    long long tv[MAXS * 4], ta[MAXS * 4];
    char* txt; const char* q; long n;
    int rc, nseg, naud, nv, na, k, extinf = 0;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    file_path(arq, sizeof(arq), "m2997.mp4");
    file_path(folder, sizeof(folder), "m2997_out");

    rc = generate_mp4(arq, &rc2997, &tp);
    T_ASSERT(r, rc == 0 && tp.n == rc2997.frames, "could not generate the input (code %d, %d frames)", rc, tp.n);

    profile_copy(&p, CONT_HLS_FMP4);
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);

    nseg = read_track(folder, "source", g_seg);
    naud = read_track(folder, "audio", g_aud);
    T_ASSERT(r, nseg >= 2, "expected at least 2 video segments, got %d", nseg);
    T_ASSERT(r, naud >= 1, "the audio track was not written");

    gw_path_join(name, sizeof(name), folder, "master.mpd");
    txt = (char*)read_file(name, &n);
    T_ASSERT(r, txt != 0, "master.mpd was not generated");
    nv = read_timeline(txt, 0, tv, MAXS * 4);
    na = read_timeline(txt, 1, ta, MAXS * 4);
    free(txt);

    // cada segmento listado existe e comeca no tempo declarado
    T_ASSERT(r, nv == nseg, "the manifest lists %d video segments, the folder has %d", nv, nseg);
    for (k = 0; k < nv; k++)
    {
        T_ASSERT(r, tv[k] == g_seg[k].smaller_pts, "video, segment %d: the manifest says %lld ms, the first frame is at %lld ms", k, tv[k], g_seg[k].smaller_pts);
        T_ASSERT(r, module(g_seg[k].tfdt - tv[k]) <= 1, "video, segment %d: base time %lld ms far from the declared %lld ms", k, g_seg[k].tfdt, tv[k]);
    }
    T_ASSERT(r, na == naud, "the manifest lists %d audio segments, the folder has %d", na, naud);
    for (k = 0; k < na; k++)
        T_ASSERT(r, ta[k] == g_aud[k].tfdt, "audio, segment %d: the manifest says %lld, the file starts at %lld", k, ta[k], g_aud[k].tfdt);

    gw_path_join(name, sizeof(name), folder, "source.m3u8");
    txt = (char*)read_file(name, &n);
    T_ASSERT(r, txt != 0, "source.m3u8 was not generated");
    for (q = txt; (q = strstr(q, "#EXTINF:")) != 0; q += 8) extinf++;
    free(txt);
    T_ASSERT(r, extinf == nseg, "the playlist lists %d segments, the folder has %d", extinf, nseg);
}

// ---- H.265 ------------------------------------------------------------------------------------

// general_level_idc lido do SPS guardado no hvcC, tirando os bytes de prevencao de emulacao.
// -1 se nao achou o SPS.
static int level_of_sps(const unsigned char* hvcc, long n)
{
    long p = 23; int arrays, a;
    if (n < 23) return -1;
    arrays = hvcc[22];
    for (a = 0; a < arrays && p + 3 <= n; a++)
    {
        int type = hvcc[p] & 0x3F, qty = (hvcc[p + 1] << 8) | hvcc[p + 2], i;
        p += 3;
        for (i = 0; i < qty && p + 2 <= n; i++)
        {
            int len = (hvcc[p] << 8) | hvcc[p + 1], k, zeros = 0, rn = 0;
            unsigned char rb[32];
            p += 2;
            if (p + len > n) return -1;
            if (type == 33)
            {
                for (k = 0; k < len && rn < 32; k++)
                {
                    if (zeros >= 2 && hvcc[p + k] == 3) { zeros = 0; continue; }
                    zeros = hvcc[p + k] == 0 ? zeros + 1 : 0;
                    rb[rn++] = hvcc[p + k];
                }
                // 2 bytes do cabecalho do NAL + 1 de ids + 11 do perfil; o 12o e o nivel
                return rn > 14 ? rb[14] : -1;
            }
            p += len;
        }
    }
    return -1;
}

void test_hls_h265_init_and_codec(TestResult* r)
{
    static const Recipe h265 = { MEDIA_CODEC_H265, 31, 25, 1, 0, 0, 0, 0, 30 };
    char arq[512], folder[512], name[600], level_l[16], level_h[16];
    Times tp; Ev ev; MediaProfile p;
    unsigned char* d; char* txt; long n, pos;
    int rc, nseg, level_cfg = -1, level_sps = -1, ok;
    char input[5] = { 0 };

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H265);
    file_path(arq, sizeof(arq), "h265.mp4");
    file_path(folder, sizeof(folder), "h265_out");

    rc = generate_mp4(arq, &h265, &tp);
    T_ASSERT(r, rc == 0 && tp.n > 0, "could not generate the H.265 input (code %d, %d frames)", rc, tp.n);

    profile_copy(&p, CONT_HLS_FMP4);
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);

    nseg = read_track(folder, "source", g_seg);
    T_ASSERT(r, nseg >= 1 && total_samples(g_seg, nseg) == tp.n, "expected %d frames in the segments, got %d", tp.n, nseg > 0 ? total_samples(g_seg, nseg) : 0);

    // init: entrada de amostra hvc1 com hvcC -- ja saiu "avc1" com hvcC dentro
    gw_path_join(name, sizeof(name), folder, "init-source.mp4");
    d = read_file(name, &n);
    T_ASSERT(r, d != 0, "init-source.mp4 was not generated");
    pos = find4(d, n, "stsd", 0);                          // versao(4) + contagem(4) + tamanho(4) + TIPO(4)
    if (pos >= 0 && pos + 20 <= n) memcpy(input, d + pos + 16, 4);
    pos = find4(d, n, "hvcC", 0);
    if (pos >= 0 && pos + 4 + 23 <= n)
    {
        level_cfg = d[pos + 4 + 12];                       // general_level_idc do registro
        level_sps = level_of_sps(d + pos + 4, n - pos - 4);
    }
    free(d);
    T_ASSERT(r, strcmp(input, "hvc1") == 0, "the H.265 init sample entry should be hvc1, it is '%s'", input);
    T_ASSERT(r, pos >= 0, "the init has no hvcC");
    T_ASSERT(r, level_cfg > 0, "the hvcC came out with level %d", level_cfg);
    T_ASSERT(r, level_cfg == level_sps, "hvcC level (%d) differs from the one in the SPS (%d)", level_cfg, level_sps);

    // texto de codec: hvc1.<perfil>.<compat>.<L|H><nivel>...
    snprintf(level_l, sizeof(level_l), ".L%d", level_cfg);
    snprintf(level_h, sizeof(level_h), ".H%d", level_cfg);
    gw_path_join(name, sizeof(name), folder, "master.m3u8");
    txt = (char*)read_file(name, &n);
    T_ASSERT(r, txt != 0, "master.m3u8 was not generated");
    ok = strstr(txt, "CODECS=\"hvc1.") != 0 && (strstr(txt, level_l) != 0 || strstr(txt, level_h) != 0) && strstr(txt, "avc1") == 0;
    free(txt);
    T_ASSERT(r, ok, "master.m3u8 should declare hvc1 with level %d and nothing of avc1", level_cfg);

    gw_path_join(name, sizeof(name), folder, "master.mpd");
    txt = (char*)read_file(name, &n);
    T_ASSERT(r, txt != 0, "master.mpd was not generated");
    ok = strstr(txt, "codecs=\"hvc1.") != 0 && strstr(txt, "avc1") == 0;
    free(txt);
    T_ASSERT(r, ok, "master.mpd should declare hvc1 and nothing of avc1");
}

// ---- texto de codec do H.264 por resolucao ----------------------------------------------------

void test_h264_codec_per_resolution(TestResult* r)
{
    static const Recipe simple = { MEDIA_CODEC_H264, 31, 25, 1, 0, 0, 0, 0, 30 };
    static const char* NOMES[2] = { "large", "small" };
    char arq[512], folder[512], name[600], expected[2][32], line[160];
    Times tp; Ev ev; MediaProfile p; PipeTrack tracks[2];
    unsigned char* d; char *m3u8, *mpd; long n, pos;
    int rc, i, ok_m3u8, ok_mpd;

    t_start(r);
    expected[0][0] = 0; expected[1][0] = 0;
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    file_path(arq, sizeof(arq), "ladder.mp4");
    file_path(folder, sizeof(folder), "ladder_out");

    rc = generate_mp4(arq, &simple, &tp);
    T_ASSERT(r, rc == 0, "could not generate the input (code %d)", rc);

    memset(tracks, 0, sizeof(tracks));
    tracks[0].Width = 320; tracks[0].Height = 240; tracks[0].BitrateBps = 400000; tracks[0].Name = NOMES[0];
    tracks[1].Width = 160; tracks[1].Height = 120; tracks[1].BitrateBps = 150000; tracks[1].Name = NOMES[1];
    memset(&p, 0, sizeof(p));
    p.Container = CONT_HLS_FMP4; p.VideoCodec = MEDIA_CODEC_H264; p.AudioCodec = MEDIA_CODEC_AAC;
    p.SegmentMs = 1000; p.Mode = GW_VOD; p.Renditions = tracks; p.RenditionCount = 2;
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);

    for (i = 0; i < 2; i++)
    {
        snprintf(line, sizeof(line), "init-%s.mp4", NOMES[i]);
        gw_path_join(name, sizeof(name), folder, line);
        d = read_file(name, &n);
        T_ASSERT(r, d != 0, "%s was not generated", line);
        pos = find4(d, n, "avcC", 0);
        if (pos >= 0 && pos + 8 <= n) snprintf(expected[i], sizeof(expected[i]), "avc1.%02X%02X%02X", d[pos + 5], d[pos + 6], d[pos + 7]);
        free(d);
        T_ASSERT(r, pos >= 0, "%s has no avcC", line);
    }

    gw_path_join(name, sizeof(name), folder, "master.m3u8");
    m3u8 = (char*)read_file(name, &n);
    gw_path_join(name, sizeof(name), folder, "master.mpd");
    mpd = (char*)read_file(name, &n);
    if (!m3u8 || !mpd) { free(m3u8); free(mpd); T_ASSERT(r, 0, "master.m3u8 or master.mpd was not generated"); }

    // cada resolucao declara o perfil e o nivel do PROPRIO avcC (antes saia um texto fixo)
    for (i = 0; i < 2; i++)
    {
        const char* q;
        snprintf(line, sizeof(line), "CODECS=\"%s\"\n%s.m3u8", expected[i], NOMES[i]);
        ok_m3u8 = strstr(m3u8, line) != 0;
        snprintf(line, sizeof(line), "<Representation id=\"%s\" codecs=\"%s\"", NOMES[i], expected[i]);
        q = strstr(mpd, line);
        ok_mpd = q != 0;
        if (!ok_m3u8 || !ok_mpd)
        {
            free(m3u8); free(mpd);
            T_ASSERT(r, 0, "track %s should declare %s (m3u8=%d mpd=%d)", NOMES[i], expected[i], ok_m3u8, ok_mpd);
        }
    }
    free(m3u8); free(mpd);
}

// ---- formatos guardados na sessao -------------------------------------------------------------

void test_session_keeps_formats(TestResult* r)
{
    char base_folder[512], id[80], dir[600], arq[700];
    char* txt; long n;
    int has_hls, has_dash, has_key;

    t_start(r);
    file_path(base_folder, sizeof(base_folder), "sessions");
    gw_rmtree(base_folder);
    T_ASSERT(r, frag_session_init(base_folder) == 1, "frag_session_init failed in %s", base_folder);
    T_ASSERT(r, frag_session_create("test", id, sizeof(id)) == 1, "could not create the session");
    T_ASSERT(r, frag_session_dir(id, dir, sizeof(dir)) == 1, "the created session has no folder");
    gw_path_join(arq, sizeof(arq), dir, "session.json");

    // o mesmo video pode ter varios formatos prontos na mesma pasta
    T_ASSERT(r, frag_session_set_format(id, "hls", "/hls/x/master.m3u8") == 1, "set_format(hls) failed");
    T_ASSERT(r, frag_session_set_format(id, "dash", "/hls/x/master.mpd") == 1, "set_format(dash) failed");
    T_ASSERT(r, frag_session_set_format(id, "dash-vp9", "/hls/x/manifest-vp9.mpd") == 1, "set_format(dash-vp9) failed");

    txt = (char*)read_file(arq, &n);
    T_ASSERT(r, txt != 0, "session.json was not written");
    has_key = strstr(txt, "\"formats\"") != 0;
    has_hls = strstr(txt, "master.m3u8") != 0;
    has_dash = strstr(txt, "master.mpd") != 0 && strstr(txt, "manifest-vp9.mpd") != 0;
    free(txt);
    T_ASSERT(r, has_key && has_hls && has_dash, "session.json should keep the three formats (formats=%d hls=%d dash=%d)", has_key, has_hls, has_dash);

    // gravar um formato de novo troca a url; url vazia remove so aquele
    T_ASSERT(r, frag_session_set_format(id, "hls", "/hls/x/other.m3u8") == 1, "rewriting the hls format failed");
    T_ASSERT(r, frag_session_set_format(id, "dash", "") == 1, "removing the dash format failed");
    txt = (char*)read_file(arq, &n);
    T_ASSERT(r, txt != 0, "session.json vanished");
    has_hls = strstr(txt, "other.m3u8") != 0 && strstr(txt, "master.m3u8") == 0;
    has_dash = strstr(txt, "master.mpd") != 0;
    has_key = strstr(txt, "manifest-vp9.mpd") != 0;
    free(txt);
    T_ASSERT(r, has_hls, "the hls format should have the new url, and only it");
    T_ASSERT(r, !has_dash, "the dash format should have been removed");
    T_ASSERT(r, has_key, "removing one format cannot take the others");

    // modo de arquivo cortado: campo proprio da sessao, que sobrevive a regravar a saida
    {
        char mode[16] = "x";
        T_ASSERT(r, frag_session_get_cut_mode(id, mode, sizeof(mode)) == 1 && mode[0] == 0, "a new session should not have a cut-file mode (has '%s')", mode);
        T_ASSERT(r, frag_session_set_cut_mode(id, "smart") == 1, "set_cut_mode(smart) failed");
        T_ASSERT(r, frag_session_set_cut_mode(id, "qualquer") == 0, "an unknown mode should be refused");
        T_ASSERT(r, frag_session_set_cut_mode(id, "showall") == 1 && frag_session_set_cut_mode(id, "smart") == 1, "the known modes should be accepted");
        T_ASSERT(r, frag_session_set_output(id, "hls", "h264", 320, 240, 25.0, 0) == 1, "set_output failed");
        T_ASSERT(r, frag_session_get_cut_mode(id, mode, sizeof(mode)) == 1 && strcmp(mode, "smart") == 0, "the mode should remain 'smart' after rewriting the output (is '%s')", mode);
        T_ASSERT(r, frag_session_set_cut_mode(id, "") == 1, "clearing the mode failed");
        T_ASSERT(r, frag_session_get_cut_mode(id, mode, sizeof(mode)) == 1 && mode[0] == 0, "the mode should have been cleared (is '%s')", mode);
    }

    T_ASSERT(r, frag_session_delete(id) == 1, "could not delete the test session");
}

// ---- ultimo segmento ----------------------------------------------------------------------

void test_hls_last_segment_is_not_tiny(TestResult* r)
{
    // o video TERMINA num quadro-chave: sem a espera do sink, esse quadro virava um segmento so dele
    static const Recipe end_in_key = { MEDIA_CODEC_H264, 93, 25, 1, 0, 0, 1, 0, 30, 1 };
    char arq[512], folder[512], name[600];
    Times tp; Ev ev; MediaProfile p;
    long long tv[MAXS * 4];
    char* txt; const char* q; long n;
    int rc, nseg, nv, extinf = 0;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    file_path(arq, sizeof(arq), "end_key.mp4");
    file_path(folder, sizeof(folder), "end_key_out");

    rc = generate_mp4(arq, &end_in_key, &tp);
    T_ASSERT(r, rc == 0, "could not generate the input (code %d)", rc);
    T_ASSERT(r, tp.n >= 26 && tp.key[tp.n - 1], "the input should end on a keyframe more than 1 s from the start (%d frames)", tp.n);

    profile_copy(&p, CONT_HLS_FMP4);
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);

    nseg = read_track(folder, "source", g_seg);
    T_ASSERT(r, nseg >= 1, "no video segment was written");
    T_ASSERT(r, total_samples(g_seg, nseg) == tp.n, "expected %d frames in the segments, got %d", tp.n, total_samples(g_seg, nseg));
    // alvo de 1 s: nenhum segmento com menos de 250 ms (7 quadros a 25 fps)
    T_ASSERT(r, g_seg[nseg - 1].n >= 7, "the last segment got %d frame(s); it should have been joined to the previous one", g_seg[nseg - 1].n);

    // playlist e manifesto listam exatamente os arquivos gravados
    gw_path_join(name, sizeof(name), folder, "source.m3u8");
    txt = (char*)read_file(name, &n);
    T_ASSERT(r, txt != 0, "source.m3u8 was not generated");
    for (q = txt; (q = strstr(q, "#EXTINF:")) != 0; q += 8) extinf++;
    rc = strstr(txt, "#EXT-X-ENDLIST") != 0;
    free(txt);
    T_ASSERT(r, extinf == nseg && rc, "the playlist lists %d segments (end=%d), the folder has %d", extinf, rc, nseg);

    gw_path_join(name, sizeof(name), folder, "master.mpd");
    txt = (char*)read_file(name, &n);
    T_ASSERT(r, txt != 0, "master.mpd was not generated");
    nv = read_timeline(txt, 0, tv, MAXS * 4);
    free(txt);
    T_ASSERT(r, nv == nseg, "the manifest lists %d video segments, the folder has %d", nv, nseg);
}

// ---- arquivo cortado: os outros dois modos --------------------------------------------------

static int read_playlist(const char* path, double* larger, int* target, int* segments);

void test_hls_cut_copy_tells_to_start_later(TestResult* r)
{
    static const char* FILES[3] = { "master.m3u8", "source.m3u8", "audio.m3u8" };
    char arq[512], folder[512], name[600];
    Times tp; Ev ev; MediaProfile p;
    char* txt; long n;
    int rc, nseg, naud, i, k, idx = 0, real = -1;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    file_path(arq, sizeof(arq), "cut_copy.mp4");
    file_path(folder, sizeof(folder), "cut_copy_out");

    rc = generate_mp4(arq, &ARQ_CUT, &tp);
    T_ASSERT(r, rc == 0 && tp.n == ARQ_CUT.frames, "could not generate the input (code %d, %d frames)", rc, tp.n);

    profile_copy(&p, CONT_HLS_FMP4);
    p.CutFileMode = GW_CUT_COPY;
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);
    T_ASSERT(r, strstr(ev.track, "bypass") != 0 && strstr(ev.track, "compressed into") != 0,
             "expected a copy with a notice of the hidden part, the track reported: %s", ev.track);

    // tudo foi copiado, o trecho escondido inclusive, e a linha do tempo comeca em zero
    nseg = read_track(folder, "source", g_seg);
    T_ASSERT(r, nseg >= 1 && total_samples(g_seg, nseg) == tp.n, "expected the %d source frames, got %d", tp.n, nseg > 0 ? total_samples(g_seg, nseg) : 0);
    T_ASSERT(r, g_seg[0].tfdt == 0 && g_seg[0].smaller_pts == 0, "the copy should start at 0 (base time %lld, first frame %lld)", g_seg[0].tfdt, g_seg[0].smaller_pts);

    // os 10 quadros escondidos (400 ms na origem) cabem em 20 ms: 2 ms cada. O primeiro quadro
    // que a origem apresenta vem logo depois, e dali em diante a cadencia e a original.
    {
        long long pts[MAXQ]; int tot = 0, hidden = 0;
        for (k = 0; k < nseg; k++) for (i = 0; i < g_seg[k].n && tot < MAXQ; i++) pts[tot++] = g_seg[k].a[i].pts;
        qsort(pts, (size_t)tot, sizeof(long long), cmp_ll);
        for (i = 0; i < tot; i++) if (pts[i] < 20) hidden++;
        T_ASSERT(r, hidden == 10, "expected the 10 hidden frames in the first 20 ms, there are %d", hidden);
        T_ASSERT(r, pts[10] == 20 && pts[11] == 60, "the first presented frame should be at 20 ms and the next at 60 ms (they are at %lld and %lld)", pts[10], pts[11]);
        T_ASSERT(r, pts[tot - 1] == 20 + 49 * 40, "the last frame should be at %d ms, is at %lld", 20 + 49 * 40, pts[tot - 1]);
    }

    // a duracao cresce so o trecho comprimido: 50 quadros apresentados (2,000 s) + 20 ms, e nao
    // os 400 ms que a origem esconde
    {
        double larger; int target, nsegs; long nn; char* t2; const char* q2; double sum = 0;
        gw_path_join(name, sizeof(name), folder, "source.m3u8");
        T_ASSERT(r, read_playlist(name, &larger, &target, &nsegs) == 0, "source.m3u8 was not generated");
        t2 = (char*)read_file(name, &nn);
        for (q2 = t2; t2 && (q2 = strstr(q2, "#EXTINF:")) != 0; q2 += 8) sum += atof(q2 + 8);
        free(t2);
        T_ASSERT(r, sum > 2.015 && sum < 2.065, "the copy should last 2.020 s (2.000 + 0.020 of the compressed part), lasts %.3f s", sum);
    }

    // os tres manifestos mandam comecar depois do trecho comprimido
    for (i = 0; i < 3; i++)
    {
        gw_path_join(name, sizeof(name), folder, FILES[i]);
        txt = (char*)read_file(name, &n);
        T_ASSERT(r, txt != 0, "%s was not generated", FILES[i]);
        rc = strstr(txt, "#EXT-X-START:TIME-OFFSET=0.020,PRECISE=YES") != 0;
        free(txt);
        T_ASSERT(r, rc, "%s should tell to start at 0.020 s", FILES[i]);
    }

    // o audio do trecho escondido sai fora; o primeiro quadro que fica (9 ms depois do zero da
    // origem) anda os mesmos 20 ms do video
    naud = read_track(folder, "audio", g_aud);
    T_ASSERT(r, naud >= 1, "the audio track was not written");
    for (k = 0; k < naud && real < 0; k++)
        for (i = 0; i < g_aud[k].n; i++, idx++)
            if (g_aud[k].a[i].tam == AUD_BYTES) { real = (int)g_aud[k].a[i].dts; break; }
    T_ASSERT(r, real == 1278, "the first source audio frame should be at sample 1278 (29 ms), is at %d", real);
}

void test_hls_cut_only_first_group(TestResult* r)
{
    // arquivo cortado COM quadros B: a emenda entre o trecho recodificado e a copia e onde os
    // tempos de decodificacao podem se atropelar
    static const Recipe cut_b = { MEDIA_CODEC_H264, 60, 25, 1, 2, 10, 1, -200, 30 };
    char arq[512], folder[512], name[600], input[5] = { 0 };
    Times tp; Ev ev; MediaProfile p;
    static Sample all[MAXQ];
    long long expected[MAXQ], output[MAXQ];
    unsigned char* d; char* txt; long n, pos;
    int rc, nseg, i, k, tot = 0, k1 = -1, presented = 0, copied, ini_copy;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    file_path(arq, sizeof(arq), "cut_group.mp4");
    file_path(folder, sizeof(folder), "cut_group_out");

    rc = generate_mp4(arq, &cut_b, &tp);
    T_ASSERT(r, rc == 0 && tp.n == cut_b.frames, "could not generate the input (code %d, %d frames)", rc, tp.n);
    for (i = 0; i < tp.n; i++)
    {
        if (tp.pts[i] >= 0) expected[presented++] = tp.pts[i];
        if (k1 < 0 && tp.key[i] && tp.pts[i] > 0) k1 = i;   // onde a copia comeca
    }

    profile_copy(&p, CONT_HLS_FMP4);
    p.CutFileMode = GW_CUT_SMART;
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);
    T_ASSERT(r, strstr(ev.track, "first group") != 0, "expected to reencode only the first group, the track reported: %s", ev.track);

    nseg = read_track(folder, "source", g_seg);
    T_ASSERT(r, nseg >= 1, "no video segment was written");
    for (k = 0; k < nseg; k++) for (i = 0; i < g_seg[k].n && tot < MAXQ; i++) all[tot++] = g_seg[k].a[i];

    // os quadros apresentados pela origem, nem um a mais, comecando em zero
    T_ASSERT(r, tot == presented, "the output should have the %d frames presented by the source, has %d", presented, tot);
    T_ASSERT(r, g_seg[0].tfdt == 0 && all[0].pts == 0, "the output should start at 0 (base time %lld, first frame %lld)", g_seg[0].tfdt, all[0].pts);
    for (i = 0; i < tot; i++) output[i] = all[i].pts;
    qsort(expected, (size_t)presented, sizeof(long long), cmp_ll);
    qsort(output, (size_t)tot, sizeof(long long), cmp_ll);
    for (i = 0; i < tot; i++)
        T_ASSERT(r, expected[i] == output[i], "presentation time %d: source %lld ms, output %lld ms", i, expected[i], output[i]);
    // a decodificacao nunca volta no tempo, nem na emenda
    for (i = 1; i < tot; i++)
        T_ASSERT(r, all[i].dts > all[i - 1].dts, "sample %d: decode at %lld ms after %lld ms", i, all[i].dts, all[i - 1].dts);

    // do primeiro quadro-chave apresentado em diante e COPIA: mesmas amostras da origem
    if (k1 > 0)
    {
        copied = tp.n - k1; ini_copy = tot - copied;
        T_ASSERT(r, ini_copy > 0, "nothing was reencoded (copy from frame %d of %d)", k1, tp.n);
        T_ASSERT(r, all[ini_copy].key && all[ini_copy].tam > tp.tam[k1],
                 "the first copied frame should be a keyframe with the source parameters included (%d bytes; the source sample has %d)",
                 all[ini_copy].tam, tp.tam[k1]);
        for (i = 1; i < copied; i++)
            T_ASSERT(r, all[ini_copy + i].tam == tp.tam[k1 + i],
                     "copied frame %d: %d bytes in the output, %d in the source", k1 + i, all[ini_copy + i].tam, tp.tam[k1 + i]);
    }

    // parametros dentro das amostras: entrada 'avc3' no init e no texto de codec
    gw_path_join(name, sizeof(name), folder, "init-source.mp4");
    d = read_file(name, &n);
    T_ASSERT(r, d != 0, "init-source.mp4 was not generated");
    pos = find4(d, n, "stsd", 0);
    if (pos >= 0 && pos + 20 <= n) memcpy(input, d + pos + 16, 4);
    free(d);
    T_ASSERT(r, strcmp(input, "avc3") == 0, "the sample entry should be avc3, is '%s'", input);

    gw_path_join(name, sizeof(name), folder, "master.m3u8");
    txt = (char*)read_file(name, &n);
    T_ASSERT(r, txt != 0, "master.m3u8 was not generated");
    rc = strstr(txt, "CODECS=\"avc3.") != 0 && strstr(txt, "EXT-X-START") == 0;
    free(txt);
    T_ASSERT(r, rc, "master.m3u8 should declare avc3 and not tell to skip the start");
}

// ---- duracao declarada na playlist ----------------------------------------------------------

// Maior EXTINF da playlist e o TARGETDURATION declarado. 0 em sucesso.
static int read_playlist(const char* path, double* larger, int* target, int* segments)
{
    long n; char* txt = (char*)read_file(path, &n); const char* q;
    *larger = 0; *target = -1; *segments = 0;
    if (!txt) return -1;
    q = strstr(txt, "#EXT-X-TARGETDURATION:");
    if (q) *target = atoi(q + 22);
    for (q = txt; (q = strstr(q, "#EXTINF:")) != 0; q += 8)
    { double d = atof(q + 8); if (d > *larger) *larger = d; (*segments)++; }
    free(txt);
    return 0;
}

void test_hls_target_covers_long_segment(TestResult* r)
{
    // sem pedir quadro-chave: os grupos ficam do tamanho que o encoder quiser, bem maiores que
    // o alvo de 0,5 s -- e o caso da copia de uma origem com quadros-chave espacados
    static const Recipe groups_long = { MEDIA_CODEC_H264, 93, 25, 1, 0, 0, 1, 0, 0 };
    static const char* FILES[2] = { "source.m3u8", "audio.m3u8" };
    char arq[512], folder[512], name[600];
    Times tp; Ev ev; MediaProfile p;
    double larger; int rc, i, target, nseg;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    file_path(arq, sizeof(arq), "long_groups.mp4");
    file_path(folder, sizeof(folder), "long_groups_out");

    rc = generate_mp4(arq, &groups_long, &tp);
    T_ASSERT(r, rc == 0, "could not generate the input (code %d)", rc);

    profile_copy(&p, CONT_HLS_FMP4);
    p.SegmentMs = 500;   // o cabecalho declara 1 s
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);

    for (i = 0; i < 2; i++)
    {
        gw_path_join(name, sizeof(name), folder, FILES[i]);
        T_ASSERT(r, read_playlist(name, &larger, &target, &nseg) == 0 && nseg > 0, "%s was not generated or is empty", FILES[i]);
        // regra do HLS: nenhum EXTINF, arredondado, passa do TARGETDURATION
        T_ASSERT(r, target >= (int)(larger + 0.5), "%s declares TARGETDURATION %d and has a %.3f s segment", FILES[i], target, larger);
        if (i == 0) T_ASSERT(r, larger > 1.5, "the input should yield a video segment longer than declared (the longest has %.3f s)", larger);
    }
}

// ---- DASH VP9: ultimo segmento ----------------------------------------------------------------

void test_dash_vp9_last_segment_is_not_tiny(TestResult* r)
{
    // 51 quadros a 25 fps = 2,04 s com alvo de 1 s: sem a espera saiam 2 segmentos e um
    // terceiro de UM quadro
    static const Recipe short_one = { MEDIA_CODEC_H264, 51, 25, 1, 0, 0, 0, 0, 25 };
    char arq[512], folder[512], name[600];
    Times tp; Ev ev; MediaProfile p;
    long long tl[MAXS * 4];
    char* txt; long n;
    int rc, nv;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    NEEDS_ENCODER(r, MEDIA_CODEC_VP9);
    file_path(arq, sizeof(arq), "vp9_curto.mp4");
    file_path(folder, sizeof(folder), "vp9_curto_out");

    rc = generate_mp4(arq, &short_one, &tp);
    T_ASSERT(r, rc == 0 && tp.n == short_one.frames, "could not generate the input (code %d, %d frames)", rc, tp.n);

    memset(&p, 0, sizeof(p));
    p.Container = CONT_DASH_WEBM; p.VideoCodec = MEDIA_CODEC_VP9; p.AudioCodec = MEDIA_CODEC_OPUS;
    p.SegmentMs = 1000; p.Mode = GW_VOD; p.Width = 160; p.Height = 120;
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);

    gw_path_join(name, sizeof(name), folder, "manifest-vp9.mpd");
    txt = (char*)read_file(name, &n);
    T_ASSERT(r, txt != 0, "manifest-vp9.mpd was not generated");
    nv = read_timeline(txt, 0, tl, MAXS * 4);
    free(txt);
    g_count = 0; g_prefix = "chunk-vp9-"; gw_dir_list(folder, count_prefix, 0);
    T_ASSERT(r, nv == g_count, "the manifest lists %d video segments, the folder has %d", nv, g_count);
    T_ASSERT(r, nv == 2, "2.04 s with a 1 s target should give 2 segments (the leftover frame goes with the second), got %d", nv);
}

// ---- H.265: so o primeiro grupo ---------------------------------------------------------------

void test_hls_cut_only_first_group_h265(TestResult* r)
{
    static const Recipe cut = { MEDIA_CODEC_H265, 60, 25, 1, 0, 10, 0, 0, 30 };
    char arq[512], folder[512], name[600], input[5] = { 0 };
    Times tp; Ev ev; MediaProfile p;
    static Sample all[MAXQ];
    unsigned char* d; char* txt; long n, pos;
    int rc, nseg, i, k, tot = 0, presented = 0;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H265);
    NEEDS_DECODER(r, MEDIA_CODEC_H265);
    file_path(arq, sizeof(arq), "cut_h265.mp4");
    file_path(folder, sizeof(folder), "cut_h265_out");

    rc = generate_mp4(arq, &cut, &tp);
    T_ASSERT(r, rc == 0 && tp.n == cut.frames, "could not generate the H.265 input (code %d, %d frames)", rc, tp.n);
    for (i = 0; i < tp.n; i++) if (tp.pts[i] >= 0) presented++;

    profile_copy(&p, CONT_HLS_FMP4);
    p.CutFileMode = GW_CUT_SMART;
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);
    T_ASSERT(r, strstr(ev.track, "first group") != 0, "expected to reencode only the first group, the track reported: %s", ev.track);

    nseg = read_track(folder, "source", g_seg);
    T_ASSERT(r, nseg >= 1, "no video segment was written");
    for (k = 0; k < nseg; k++) for (i = 0; i < g_seg[k].n && tot < MAXQ; i++) all[tot++] = g_seg[k].a[i];
    T_ASSERT(r, tot == presented, "the output should have the %d frames presented by the source, has %d", presented, tot);
    T_ASSERT(r, g_seg[0].tfdt == 0 && g_seg[0].smaller_pts == 0, "the output should start at 0 (base time %lld, first frame %lld)", g_seg[0].tfdt, g_seg[0].smaller_pts);
    for (i = 1; i < tot; i++)
        T_ASSERT(r, all[i].dts > all[i - 1].dts, "sample %d: decode at %lld ms after %lld ms", i, all[i].dts, all[i - 1].dts);

    // parametros dentro das amostras: no H.265 a entrada e 'hev1'
    gw_path_join(name, sizeof(name), folder, "init-source.mp4");
    d = read_file(name, &n);
    T_ASSERT(r, d != 0, "init-source.mp4 was not generated");
    pos = find4(d, n, "stsd", 0);
    if (pos >= 0 && pos + 20 <= n) memcpy(input, d + pos + 16, 4);
    free(d);
    T_ASSERT(r, strcmp(input, "hev1") == 0, "the sample entry should be hev1, is '%s'", input);

    gw_path_join(name, sizeof(name), folder, "master.m3u8");
    txt = (char*)read_file(name, &n);
    T_ASSERT(r, txt != 0, "master.m3u8 was not generated");
    rc = strstr(txt, "CODECS=\"hev1.") != 0;
    free(txt);
    T_ASSERT(r, rc, "master.m3u8 should declare hev1");
}

// ---- H.265 com quadros B: decoder e emenda ----------------------------------------------------

#include "data_hevc_b.h"

static int luma_media(const GwImage* im)
{
    long long sum = 0; int x, y;
    for (y = 0; y < im->Height; y++)
        for (x = 0; x < im->Width; x++) sum += im->Planes[0][y * im->Strides[0] + x];
    return (int)(sum / ((long long)im->Width * im->Height));
}

// Decodifica 'n' unidades (Annex-B; inicio[i]..inicio[i+1]) e devolve a luma media de cada
// quadro, na ordem em que o decoder os entrega. Devolve quantos quadros sairam; < 0 em erro.
static int decode_lumas(const unsigned char* data, const int* start_value, int n, int* lumas, int max)
{
    GwVideoDec* dec = gw_vdec_open_accel(MEDIA_CODEC_H265, MEDIA_ACCEL_SOFTWARE);
    GwImage im; int i, q = 0;
    if (!dec) return -1;
    for (i = 0; i < n; i++)
    {
        gw_vdec_send(dec, data + start_value[i], start_value[i + 1] - start_value[i]);
        while (gw_vdec_next(dec, &im) == 1) { if (q < max) lumas[q] = luma_media(&im); q++; }
    }
    gw_vdec_send(dec, 0, 0);
    while (gw_vdec_next(dec, &im) == 1) { if (q < max) lumas[q] = luma_media(&im); q++; }
    gw_vdec_close(&dec);
    return q;
}

void test_decodes_h265_with_b_frames(TestResult* r)
{
    int lumas[HEVC_B_FRAMES + 8], n, k;

    t_start(r);
    NEEDS_DECODER(r, MEDIA_CODEC_H265);

    n = decode_lumas(HEVC_B_DATA, HEVC_B_START, HEVC_B_FRAMES, lumas, HEVC_B_FRAMES + 8);
    // nenhum quadro a menos: o decoder perdia o ultimo apresentado de cada grupo (3 grupos aqui)
    T_ASSERT(r, n == HEVC_B_FRAMES, "%d frames in and %d out", HEVC_B_FRAMES, n);
    // e na ordem de apresentacao: o cinza de cada quadro diz a posicao dele
    for (k = 0; k < n; k++)
        T_ASSERT(r, lumas[k] >= HEVC_B_LUMA(k) - 3 && lumas[k] <= HEVC_B_LUMA(k) + 3,
                 "frame %d out of order: luma %d, expected %d", k, lumas[k], HEVC_B_LUMA(k));
}

// Tamanho que a unidade 'i' do fluxo de teste ocupa numa amostra com os parametros dentro
// (fatias + VPS/SPS/PPS, cada NAL com 4 bytes de tamanho).
static int hevc_b_size_sample(int i)
{
    const unsigned char* d = HEVC_B_DATA; int end_au = HEVC_B_START[i + 1], p = HEVC_B_START[i], tot = 0;
    while (p + 3 < end_au)
    {
        int ini, j, end, type;
        if (!(d[p] == 0 && d[p + 1] == 0 && d[p + 2] == 1)) { p++; continue; }
        ini = p + 3; j = ini;
        while (j + 2 < end_au && !(d[j] == 0 && d[j + 1] == 0 && (d[j + 2] == 1 || (j + 3 < end_au && d[j + 2] == 0 && d[j + 3] == 1)))) j++;
        end = (j + 2 < end_au) ? j : end_au;
        type = (d[ini] >> 1) & 0x3F;
        if (type <= 34) tot += 4 + (end - ini);
        p = end;
    }
    return tot;
}

void test_hls_cut_h265_b_frames_clean_splice(TestResult* r)
{
    enum { HIDDEN = 4, DELAY = 2 };   // 4 quadros antes de zero; decodificacao 2 quadros a frente
    char arq[512], folder[512], name[600];
    Ev ev; MediaProfile p;
    H26xToLen conv; Mp4Mux* mux = 0;
    static Sample all[MAXQ];
    static unsigned char attachment[1 << 16];
    int start_value[MAXQ + 1], lumas[MAXQ];
    unsigned char* d; long n;
    int rc, nseg, i, k, tot = 0, presented = HEVC_B_FRAMES - HIDDEN, k1 = 10, copied, ini_copy, na = 0, q;
    long pos;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H265);
    NEEDS_DECODER(r, MEDIA_CODEC_H265);
    file_path(arq, sizeof(arq), "cut_h265_b.mp4");
    file_path(folder, sizeof(folder), "cut_h265_b_out");

    // o fluxo de teste vira um MP4 "cortado": os 4 primeiros quadros apresentados ficam antes de zero
    h26x_tl_init(&conv, 1);
    for (i = 0; i < HEVC_B_FRAMES; i++)
    {
        uint8_t* out = 0;
        int alen = h26x_tl_feed(&conv, HEVC_B_DATA + HEVC_B_START[i], HEVC_B_START[i + 1] - HEVC_B_START[i], &out);
        if (!mux && h26x_tl_ready(&conv)) mux = mp4_open_hevc(arq, HEVC_B_LARG, HEVC_B_HEIGHT, conv.cfg, conv.cfg_len, 0, 0, 0, 0);
        if (mux && alen > 0)
            mp4_write_video2(mux, (long long)(HEVC_B_PRES[i] - HIDDEN) * 40, (long long)(i - DELAY - HIDDEN) * 40, HEVC_B_KEY[i], out, alen);
    }
    if (mux) mp4_close(mux);
    h26x_tl_free(&conv);
    T_ASSERT(r, mux != 0, "could not write the input");

    profile_copy(&p, CONT_HLS_FMP4);
    p.CutFileMode = GW_CUT_SMART;
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);
    T_ASSERT(r, strstr(ev.track, "first group") != 0, "expected to reencode only the first group, the track reported: %s", ev.track);

    nseg = read_track(folder, "source", g_seg);
    T_ASSERT(r, nseg >= 1, "no video segment was written");
    for (k = 0; k < nseg; k++) for (i = 0; i < g_seg[k].n && tot < MAXQ; i++) all[tot++] = g_seg[k].a[i];
    T_ASSERT(r, tot == presented, "the output should have the %d frames presented by the source, has %d", presented, tot);
    T_ASSERT(r, g_seg[0].tfdt == 0 && all[0].pts == 0, "the output should start at 0 (base time %lld, first frame %lld)", g_seg[0].tfdt, all[0].pts);
    for (i = 1; i < tot; i++)
        T_ASSERT(r, all[i].dts > all[i - 1].dts, "sample %d: decode at %lld ms after %lld ms", i, all[i].dts, all[i - 1].dts);

    // do segundo grupo em diante e copia: as mesmas amostras da origem, com os parametros dentro
    copied = HEVC_B_FRAMES - k1; ini_copy = tot - copied;
    for (i = 0; i < copied; i++)
        T_ASSERT(r, all[ini_copy + i].tam == hevc_b_size_sample(k1 + i),
                 "copied frame %d: %d bytes in the output, %d in the source", k1 + i, all[ini_copy + i].tam, hevc_b_size_sample(k1 + i));
    for (i = 0; i < copied; i++)
        T_ASSERT(r, all[ini_copy + i].pts == (long long)(HEVC_B_PRES[k1 + i] - HIDDEN) * 40,
                 "copied frame %d: presented at %lld ms, expected %d", k1 + i, all[ini_copy + i].pts, (HEVC_B_PRES[k1 + i] - HIDDEN) * 40);

    // A EMENDA: o trecho recodificado (posicoes 4 a 9 da origem) tem de trazer os SEIS quadros,
    // cada um diferente do anterior. Com o decoder perdendo o ultimo do grupo, o sexto era uma
    // repeticao do quinto. Decodifica-se a saida e confere-se o cinza de cada um.
    T_ASSERT(r, ini_copy == 6, "expected 6 reencoded frames before the copy, got %d", ini_copy);
    gw_path_join(name, sizeof(name), folder, "source-0.m4s");
    d = read_file(name, &n);
    T_ASSERT(r, d != 0, "source-0.m4s was not generated");
    pos = (long)be32(d) + 8;   // dados logo depois do moof e do cabecalho do mdat
    for (i = 0; i < ini_copy && i < g_seg[0].n; i++)
    {
        long end = pos + g_seg[0].a[i].tam, q2 = pos;
        start_value[i] = na;
        while (q2 + 4 <= end && na + 4 < (int)sizeof(attachment))   // tamanho de 4 bytes -> codigo de inicio
        {
            long len = (long)be32(d + q2);
            if (len <= 0 || q2 + 4 + len > end || na + 4 + len > (long)sizeof(attachment)) break;
            attachment[na++] = 0; attachment[na++] = 0; attachment[na++] = 0; attachment[na++] = 1;
            memcpy(attachment + na, d + q2 + 4, (size_t)len); na += (int)len;
            q2 += 4 + len;
        }
        pos = end;
    }
    start_value[i] = na;
    free(d);
    q = decode_lumas(attachment, start_value, ini_copy, lumas, MAXQ);
    T_ASSERT(r, q == ini_copy, "the reencoded part has %d samples and decodes into %d frames", ini_copy, q);
    for (i = 0; i < q; i++)
        T_ASSERT(r, lumas[i] >= HEVC_B_LUMA(HIDDEN + i) - 4 && lumas[i] <= HEVC_B_LUMA(HIDDEN + i) + 4,
                 "reencoded frame %d: luma %d, expected %d (repeated or out of order frame)", i, lumas[i], HEVC_B_LUMA(HIDDEN + i));
}

// ---- DASH AV1: tamanho dos segmentos ----------------------------------------------------------

void test_dash_av1_segments_follow_the_target(TestResult* r)
{
    // 4 s de video com alvo de 2 s. O corte so acontece em quadro-chave, e o encoder AV1 punha
    // um a cada 5 s ou mais: o video inteiro saia num segmento so.
    static const Recipe four_s = { MEDIA_CODEC_H264, 100, 25, 1, 0, 0, 0, 0, 25 };
    char arq[512], folder[512], name[600];
    Times tp; Ev ev; MediaProfile p;
    long long tl[MAXS * 4];
    char* txt; long n;
    int rc, nv, k;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    NEEDS_ENCODER(r, MEDIA_CODEC_AV1);
    file_path(arq, sizeof(arq), "av1_4s.mp4");
    file_path(folder, sizeof(folder), "av1_4s_out");

    rc = generate_mp4(arq, &four_s, &tp);
    T_ASSERT(r, rc == 0 && tp.n == four_s.frames, "could not generate the input (code %d, %d frames)", rc, tp.n);

    memset(&p, 0, sizeof(p));
    p.Container = CONT_DASH_WEBM; p.VideoCodec = MEDIA_CODEC_AV1; p.AudioCodec = MEDIA_CODEC_OPUS;
    p.SegmentMs = 2000; p.Mode = GW_VOD; p.Width = 160; p.Height = 120;
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);

    gw_path_join(name, sizeof(name), folder, "manifest-av1.mpd");
    txt = (char*)read_file(name, &n);
    T_ASSERT(r, txt != 0, "manifest-av1.mpd was not generated");
    nv = read_timeline(txt, 0, tl, MAXS * 4);
    free(txt);
    g_count = 0; g_prefix = "chunk-av1-"; gw_dir_list(folder, count_prefix, 0);
    T_ASSERT(r, nv == g_count, "the manifest lists %d video segments, the folder has %d", nv, g_count);
    T_ASSERT(r, nv >= 2, "4 s with a 2 s target should give at least 2 segments, got %d", nv);
    for (k = 1; k < nv; k++)
        T_ASSERT(r, tl[k] - tl[k - 1] <= 2600, "segment %d with %lld ms for a 2000 ms target", k - 1, tl[k] - tl[k - 1]);
}

// ---- o padrao fica no formato que todo player aceita ------------------------------------------

// Tipo da entrada de amostra do init (avc1, avc3, hvc1, hev1...). "" se nao achou.
static void input_of_init(const char* folder, const char* name, char out[5])
{
    char arq[600]; long n, pos; unsigned char* d;
    out[0] = 0;
    snprintf(arq, sizeof(arq), "%s/%s", folder, name);
    d = read_file(arq, &n);
    if (!d) return;
    pos = find4(d, n, "stsd", 0);
    if (pos >= 0 && pos + 20 <= n) { memcpy(out, d + pos + 16, 4); out[4] = 0; }
    free(d);
}

void test_default_uses_a_format_everyone_accepts(TestResult* r)
{
    // 'avc3'/'hev1' (parametros dentro das amostras) e composicao negativa nao foram testados em
    // todos os players -- o Safari, em particular, historicamente so aceita 'hvc1'. Entao eles so
    // podem aparecer por ESCOLHA: arquivo cortado, no modo padrao, sai recodificado, com a
    // entrada classica e sem composicao negativa. Este teste segura esse padrao.
    static const Recipe cut_h265 = { MEDIA_CODEC_H265, 60, 25, 1, 0, 10, 0, 0, 30 };
    char arq[512], folder[512], input[5];
    Times tp; Ev ev; MediaProfile p;
    int rc, nseg, i, k;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    file_path(arq, sizeof(arq), "default_h264.mp4");
    file_path(folder, sizeof(folder), "default_h264_out");

    rc = generate_mp4(arq, &ARQ_CUT, &tp);
    T_ASSERT(r, rc == 0, "could not generate the input (code %d)", rc);
    profile_copy(&p, CONT_HLS_FMP4);
    T_ASSERT(r, p.CutFileMode == GW_CUT_RECODE, "the default cut-file mode should be reencode");
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);

    input_of_init(folder, "init-source.mp4", input);
    T_ASSERT(r, strcmp(input, "avc1") == 0, "H.264 in default mode should come out with the avc1 entry, came out '%s'", input);
    nseg = read_track(folder, "source", g_seg);
    T_ASSERT(r, nseg >= 1, "no video segment was written");
    for (k = 0; k < nseg; k++)
        for (i = 0; i < g_seg[k].n; i++)
            T_ASSERT(r, g_seg[k].a[i].pts >= g_seg[k].a[i].dts, "segment %d, sample %d with negative composition in default mode", k, i);

    if (media_codec_available(MEDIA_CODEC_H265) && gw_vdec_available(MEDIA_CODEC_H265))
    {
        file_path(arq, sizeof(arq), "default_h265.mp4");
        file_path(folder, sizeof(folder), "default_h265_out");
        rc = generate_mp4(arq, &cut_h265, &tp);
        T_ASSERT(r, rc == 0, "could not generate the H.265 input (code %d)", rc);
        profile_copy(&p, CONT_HLS_FMP4);
        rc = run_gw(arq, &p, folder, &ev);
        T_ASSERT(r, rc == 0 && ev.done && !ev.error, "H.265: gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);
        input_of_init(folder, "init-source.mp4", input);
        T_ASSERT(r, strcmp(input, "hvc1") == 0, "H.265 in default mode should come out with the hvc1 entry, came out '%s'", input);
    }
}

// ---- arquivo cortado: ignorar o corte e usar a linha do tempo toda ----------------------------

void test_cut_file_whole_timeline(TestResult* r)
{
    static const char* NOMES[2] = { "large", "small" };
    char arq[512], folder[512], name[600], input[5];
    Times tp; Ev ev; MediaProfile p; PipeTrack tracks[2];
    long long pts[MAXQ];
    char* txt; long n;
    int rc, nseg, naud, i, k, tot = 0, idx = 0, real = -1;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    file_path(arq, sizeof(arq), "cut_all.mp4");
    file_path(folder, sizeof(folder), "cut_all_out");

    rc = generate_mp4(arq, &ARQ_CUT, &tp);
    T_ASSERT(r, rc == 0 && tp.n == ARQ_CUT.frames, "could not generate the input (code %d, %d frames)", rc, tp.n);

    // 1) copia: os 60 quadros gravados, cada um no seu tempo, sem nada espremido nem aviso de inicio
    profile_copy(&p, CONT_HLS_FMP4);
    p.CutFileMode = GW_CUT_SHOW_ALL;
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);
    T_ASSERT(r, strstr(ev.track, "bypass") != 0 && strstr(ev.track, "file cut ignored") != 0,
             "expected a copy with the cut ignored, the track reported: %s", ev.track);

    nseg = read_track(folder, "source", g_seg);
    T_ASSERT(r, nseg >= 1, "no video segment was written");
    for (k = 0; k < nseg; k++) for (i = 0; i < g_seg[k].n && tot < MAXQ; i++) pts[tot++] = g_seg[k].a[i].pts;
    T_ASSERT(r, tot == tp.n, "the output should have the %d written frames, has %d", tp.n, tot);
    qsort(pts, (size_t)tot, sizeof(long long), cmp_ll);
    for (i = 0; i < tot; i++)
        T_ASSERT(r, pts[i] == (long long)i * 40, "frame %d should be at %d ms, is at %lld (the whole timeline, at the original cadence)", i, i * 40, pts[i]);

    input_of_init(folder, "init-source.mp4", input);
    T_ASSERT(r, strcmp(input, "avc1") == 0, "the copy should keep the avc1 entry, came out '%s'", input);
    gw_path_join(name, sizeof(name), folder, "master.m3u8");
    txt = (char*)read_file(name, &n);
    T_ASSERT(r, txt != 0, "master.m3u8 was not generated");
    rc = strstr(txt, "EXT-X-START") == 0;
    free(txt);
    T_ASSERT(r, rc, "with the whole timeline there is no reason to tell the player to skip the start");

    // o audio anda junto: entrava 200 ms antes do zero do arquivo, entra 200 ms depois do novo zero
    naud = read_track(folder, "audio", g_aud);
    T_ASSERT(r, naud >= 1, "the audio track was not written");
    for (k = 0; k < naud && real < 0; k++)
        for (i = 0; i < g_aud[k].n; i++, idx++)
            if (g_aud[k].a[i].tam == AUD_BYTES) { real = (int)g_aud[k].a[i].dts; break; }
    T_ASSERT(r, real == 8820, "the first source audio frame should be at sample 8820 (0.2 s), is at %d", real);

    // 2) recodificando em escada: o trecho escondido tambem entra (obedecendo o corte seriam 50)
    memset(tracks, 0, sizeof(tracks));
    tracks[0].Width = 320; tracks[0].Height = 240; tracks[0].BitrateBps = 400000; tracks[0].Name = NOMES[0];
    tracks[1].Width = 160; tracks[1].Height = 120; tracks[1].BitrateBps = 150000; tracks[1].Name = NOMES[1];
    memset(&p, 0, sizeof(p));
    p.Container = CONT_HLS_FMP4; p.VideoCodec = MEDIA_CODEC_H264; p.AudioCodec = MEDIA_CODEC_AAC;
    p.SegmentMs = 1000; p.Mode = GW_VOD; p.Renditions = tracks; p.RenditionCount = 2;
    p.CutFileMode = GW_CUT_SHOW_ALL;
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "ladder: gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);
    for (i = 0; i < 2; i++)
    {
        nseg = read_track(folder, NOMES[i], g_seg);
        T_ASSERT(r, nseg >= 1 && total_samples(g_seg, nseg) == tp.n,
                 "ladder, track %s: should have the %d written frames, has %d", NOMES[i], tp.n, nseg > 0 ? total_samples(g_seg, nseg) : 0);
        T_ASSERT(r, g_seg[0].tfdt == 0, "ladder, track %s: should start at 0, starts at %lld ms", NOMES[i], g_seg[0].tfdt);
    }
}

// ---- HLS em H.265 recodificado: tamanho dos segmentos ------------------------------------------

// Tipo do primeiro NAL de fatia (0..31) da primeira amostra de um segmento H.265; -1 se nao achou.
static int first_slice_h265(const char* path)
{
    long n, pos, end; unsigned char* d = read_file(path, &n);
    Segment* s = &g_aud[0];   // rascunho: o teste que chama nao usa a faixa de audio
    int type = -1;
    if (!d) return -1;
    if (read_segment(path, s) == 0 && s->n > 0)
    {
        pos = (long)be32(d) + 8; end = pos + s->a[0].tam;
        while (pos + 6 <= end && pos + 6 <= n)
        {
            long len = (long)be32(d + pos);
            int t = (d[pos + 4] >> 1) & 0x3F;
            if (t <= 31) { type = t; break; }
            if (len <= 0) break;
            pos += 4 + len;
        }
    }
    free(d);
    return type;
}

void test_hls_h265_segments_follow_the_target(TestResult* r)
{
    // 4 s de video recodificado em H.265 com alvo de 2 s. O corte so acontece em quadro-chave, e
    // o encoder punha um a cada 10 s: o video inteiro saia num segmento so.
    static const Recipe four_s = { MEDIA_CODEC_H264, 100, 25, 1, 0, 0, 0, 0, 25 };
    char arq[512], folder[512], name[600];
    Times tp; Ev ev; MediaProfile p;
    int rc, nseg, k, type;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    NEEDS_ENCODER(r, MEDIA_CODEC_H265);
    file_path(arq, sizeof(arq), "h265_4s.mp4");
    file_path(folder, sizeof(folder), "h265_4s_out");

    rc = generate_mp4(arq, &four_s, &tp);
    T_ASSERT(r, rc == 0 && tp.n == four_s.frames, "could not generate the input (code %d, %d frames)", rc, tp.n);

    memset(&p, 0, sizeof(p));
    p.Container = CONT_HLS_FMP4; p.VideoCodec = MEDIA_CODEC_H265; p.AudioCodec = MEDIA_CODEC_AAC;
    p.SegmentMs = 2000; p.Mode = GW_VOD; p.Width = 160; p.Height = 120;
    rc = run_gw(arq, &p, folder, &ev);
    T_ASSERT(r, rc == 0 && ev.done && !ev.error, "gateway_run returned %d (done=%d error=%d)", rc, ev.done, ev.error);

    nseg = read_track(folder, "source", g_seg);
    T_ASSERT(r, nseg >= 1 && total_samples(g_seg, nseg) == tp.n, "expected %d frames in the segments, got %d", tp.n, nseg > 0 ? total_samples(g_seg, nseg) : 0);
    T_ASSERT(r, nseg >= 2, "4 s with a 2 s target should give at least 2 segments, got %d", nseg);
    for (k = 0; k < nseg; k++)
    {
        T_ASSERT(r, g_seg[k].n * 40 <= 2600, "segment %d with %d ms for a 2000 ms target", k, g_seg[k].n * 40);
        // cada segmento tem de comecar num quadro que fecha o grupo (IDR), para decodificar sozinho
        snprintf(name, sizeof(name), "%s/source-%d.m4s", folder, k);
        type = first_slice_h265(name);
        T_ASSERT(r, type == 19 || type == 20, "segment %d starts with a NAL of type %d; should be IDR (19 or 20)", k, type);
    }
}

// =================================================================================================
//  ORQUESTRACAO (Core/MediaGateway/fragmenter/frag_process): o que o servidor pede, sem montar perfil nem
//  chamar o gateway. Estava dentro das rotas HTTP do servidor de teste, onde nao dava para
//  testar sem subir o servidor. Aqui cada caso roda o processamento como o servidor roda.
// =================================================================================================

#include "frag_process.h"

// 2 s a 25 fps, com audio, sem quadros B: o que interessa aqui e a orquestracao, nao os tempos.
static const Recipe ARQ_ORQ = { MEDIA_CODEC_H264, 50, 25, 1, 0, 0, 1, 0, 25 };

typedef struct EvOrq
{
    int    n, order[64];
    int    start, tracks_ini, tracks_end, done, error, cancelado;
    char   msg[200];
    char   url[400], dash[400], codec[32], session[80];
    double elapsed, duration; int seg_ms, output;
    const char*   cancel;   // no START: cancela esta sessao
    const char*   reenter;   // no START: pede OUTRO processamento desta sessao...
    struct EvOrq* internal;    // ...que reporta aqui
    int    rc_internal;
}
EvOrq;

static void on_event_orch(void* user, const FragRun* run, const GwEvent* e)
{
    EvOrq* g = (EvOrq*)user;
    if (g->n < 64) g->order[g->n] = (int)e->Kind;
    g->n++;
    g->output = (int)run->Output;
    snprintf(g->session, sizeof(g->session), "%s", run->SessionId ? run->SessionId : "");
    switch (e->Kind)
    {
        case GW_EV_START:
            g->start++; g->duration = run->Duration; g->seg_ms = run->SegmentMs;
            if (g->cancel) { frag_session_cancel(g->cancel); g->cancel = 0; }
            if (g->reenter)
            {
                const char* id = g->reenter; g->reenter = 0;
                g->rc_internal = frag_process_hls(id, on_event_orch, g->internal);
            }
            break;
        case GW_EV_TRACK_START: g->tracks_ini++; break;
        case GW_EV_TRACK_DONE:  g->tracks_end++; break;
        case GW_EV_DONE:
            g->done++; g->elapsed = run->Elapsed;
            snprintf(g->url, sizeof(g->url), "%s", run->Url ? run->Url : "");
            snprintf(g->dash, sizeof(g->dash), "%s", run->DashUrl ? run->DashUrl : "");
            snprintf(g->codec, sizeof(g->codec), "%s", run->Codec ? run->Codec : "");
            break;
        case GW_EV_ERROR:     g->error++;      snprintf(g->msg, sizeof(g->msg), "%s", e->Message ? e->Message : ""); break;
        case GW_EV_CANCELLED: g->cancelado++; snprintf(g->msg, sizeof(g->msg), "%s", e->Message ? e->Message : ""); break;
        default: break;
    }
}

static int posicao(const EvOrq* g, int type)
{
    int i;
    for (i = 0; i < g->n && i < 64; i++) if (g->order[i] == type) return i;
    return -1;
}

// Sessao nova, numa raiz so deste teste, com a fonte gerada dentro dela. 1 = ok.
static int session_with_source(const char* name_root, const Recipe* rc, char* id, int id_tam, char* dir, int dir_tam)
{
    char base_folder[512], source[900];
    Times tp;
    file_path(base_folder, sizeof(base_folder), name_root);
    gw_rmtree(base_folder);
    if (frag_session_init(base_folder) != 1) return 0;
    if (frag_session_create("orch", id, (size_t)id_tam) != 1) return 0;
    if (frag_session_dir(id, dir, (size_t)dir_tam) != 1) return 0;
    if (!rc) return 1;
    if (frag_session_source_path(id, source, sizeof(source)) != 1) return 0;
    return generate_mp4(source, rc, &tp) == 0;
}

static int session_json_has(const char* dir, const char* snippet)
{
    char arq[900]; char* txt; long n; int has;
    gw_path_join(arq, sizeof(arq), dir, "session.json");
    txt = (char*)read_file(arq, &n);
    if (!txt) return 0;
    has = strstr(txt, snippet) != 0;
    free(txt);
    return has;
}

static int exists_in(const char* dir, const char* name)
{
    char arq[900];
    gw_path_join(arq, sizeof(arq), dir, name);
    return gw_file_exists(arq);
}

// ---- escada ---------------------------------------------------------------------------------

void test_ladder_fits_the_source(TestResult* r)
{
    FragTrack t[FRAG_MAX_TRACKS];
    int n, i;

    t_start(r);
    n = frag_ladder(1920, 1080, t, FRAG_MAX_TRACKS);
    T_ASSERT(r, n == 6, "1080p should give 6 tracks, gave %d", n);
    T_ASSERT(r, t[0].Width == 1920 && t[0].Height == 1080 && t[0].Bandwidth == 5000000 && strcmp(t[0].Name, "1080p") == 0,
             "wrong first 1080p track: %dx%d %d bps '%s'", t[0].Width, t[0].Height, t[0].Bandwidth, t[0].Name);
    T_ASSERT(r, t[5].Width == 256 && t[5].Height == 144 && strcmp(t[5].Name, "144p") == 0, "the last track should be 256x144 '144p', got %dx%d '%s'", t[5].Width, t[5].Height, t[5].Name);
    for (i = 0; i < n; i++)
    {
        T_ASSERT(r, (t[i].Width & 1) == 0 && (t[i].Height & 1) == 0, "track %d with an odd dimension: %dx%d", i, t[i].Width, t[i].Height);
        T_ASSERT(r, i == 0 || (t[i].Height < t[i - 1].Height && t[i].Bandwidth < t[i - 1].Bandwidth), "the ladder should go down: track %d (%dp, %d bps) after %dp", i, t[i].Height, t[i].Bandwidth, t[i - 1].Height);
    }

    // ninguem amplia: so entram as pistas que cabem na fonte
    n = frag_ladder(640, 360, t, FRAG_MAX_TRACKS);
    T_ASSERT(r, n == 3 && t[0].Width == 640 && t[0].Height == 360 && t[2].Height == 144, "a 640x360 source should give 360p, 240p and 144p; gave %d tracks, the first %dx%d", n, t[0].Width, t[0].Height);

    // proporcao diferente de 16:9: a largura acompanha a fonte
    n = frag_ladder(1440, 1080, t, FRAG_MAX_TRACKS);
    T_ASSERT(r, n == 6 && t[0].Width == 1440 && t[2].Width == 640 && t[2].Height == 480, "a 4:3 source should keep the ratio (480p with width 640); got %dx%d", t[2].Width, t[2].Height);

    // fonte menor que a menor pista: uma pista so, na propria resolucao (par)
    n = frag_ladder(101, 99, t, FRAG_MAX_TRACKS);
    T_ASSERT(r, n == 1 && strcmp(t[0].Name, "source") == 0 && t[0].Width == 100 && t[0].Height == 98, "a tiny source should become one 'source' track of 100x98; gave %d track(s), '%s' %dx%d", n, t[0].Name, t[0].Width, t[0].Height);

    // respeita o tamanho do vetor de quem chama, e entrada sem sentido nao gera pista
    T_ASSERT(r, frag_ladder(1920, 1080, t, 2) == 2, "with room for 2 tracks it should fill 2");
    T_ASSERT(r, frag_ladder(0, 0, t, FRAG_MAX_TRACKS) == 0 && frag_ladder(1920, 1080, 0, 6) == 0, "invalid input should give 0 tracks");
}

// ---- plano ----------------------------------------------------------------------------------

void test_source_plan(TestResult* r)
{
    char arq[512];
    Times tp;
    FragPlan p;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);

    file_path(arq, sizeof(arq), "orch_plan.mp4");
    T_ASSERT(r, generate_mp4(arq, &ARQ_ORQ, &tp) == 0, "did not generate the input");
    T_ASSERT(r, frag_plan(arq, &p) == 1, "frag_plan refused a valid MP4");
    T_ASSERT(r, p.Width == LARG && p.Height == HEIGHT, "plan with %dx%d, the source has %dx%d", p.Width, p.Height, LARG, HEIGHT);
    T_ASSERT(r, p.Duration > 1.9 && p.Duration < 2.2, "duration of %.3f s for a 2 s source", p.Duration);
    T_ASSERT(r, p.Fps > 24.5 && p.Fps < 25.5, "rate of %.3f for a 25 fps source", p.Fps);
    T_ASSERT(r, strcmp(p.VideoCodec, "h264") == 0, "video codec '%s', expected 'h264'", p.VideoCodec);
    T_ASSERT(r, strcmp(p.AudioCodec, "aac") == 0 && p.AudioSampleRate == AUD_RATE && p.AudioChannels == 2, "audio '%s' %d Hz %d channels; expected aac %d Hz 2 channels", p.AudioCodec, p.AudioSampleRate, p.AudioChannels, AUD_RATE);
    T_ASSERT(r, p.HiddenSeconds == 0.0 && p.HiddenFrames == 0, "a regular file hides nothing, the plan says %.3f s / %d frames", p.HiddenSeconds, p.HiddenFrames);
    T_ASSERT(r, p.SegmentSeconds == FRAG_HLS_SEGMENT_SECONDS, "target segment of %d s, expected %d", p.SegmentSeconds, FRAG_HLS_SEGMENT_SECONDS);
    // A escada tem teto no bitrate da fonte (item 2.2.2): esta fonte sintetica comprime muito, entao
    // a 240p fica com a banda da fonte e a 144p com no maximo 85% dela.
    T_ASSERT(r, p.VideoBitrate > 0, "the plan should measure the source video bitrate");
    T_ASSERT(r, p.TrackCount == 2 && p.Tracks[0].Height == 240 && p.Tracks[0].Width == LARG && p.Tracks[1].Height == 144,
             "a %dx%d source should give tracks 240p and 144p; gave %d, the first %dx%d", LARG, HEIGHT, p.TrackCount, p.Tracks[0].Width, p.Tracks[0].Height);
    T_ASSERT(r, p.Tracks[0].Bandwidth <= p.VideoBitrate && p.Tracks[1].Bandwidth <= p.Tracks[0].Bandwidth * 85 / 100,
             "a %d bps source: 240p asks %d and 144p asks %d", p.VideoBitrate, p.Tracks[0].Bandwidth, p.Tracks[1].Bandwidth);
    printf("Orchestration.SourcePlan: %d bps source; 240p with %d, 144p with %d\n", p.VideoBitrate, p.Tracks[0].Bandwidth, p.Tracks[1].Bandwidth);

    // arquivo cortado sem recodificar: o plano diz quanto a lista de edicao esconde
    file_path(arq, sizeof(arq), "orch_plan_cut.mp4");
    T_ASSERT(r, generate_mp4(arq, &ARQ_CUT, &tp) == 0, "did not generate the cut input");
    T_ASSERT(r, frag_plan(arq, &p) == 1, "frag_plan refused the cut file");
    T_ASSERT(r, p.HiddenFrames == ARQ_CUT.hidden, "the plan says %d hidden frames, the file has %d", p.HiddenFrames, ARQ_CUT.hidden);
    T_ASSERT(r, p.HiddenSeconds > 0.39 && p.HiddenSeconds < 0.41, "the plan says %.3f s hidden; 10 frames at 25 fps are 0.400 s", p.HiddenSeconds);

    // o que nao e video: recusado, e o plano sai zerado
    file_path(arq, sizeof(arq), "orch_does_not_exist.mp4");
    T_ASSERT(r, frag_plan(arq, &p) == 0 && p.TrackCount == 0, "a missing file should be refused");
    T_ASSERT(r, frag_plan(0, &p) == 0 && frag_plan(arq, 0) == 0, "a null argument should be refused");
}

// ---- HLS pela sessao --------------------------------------------------------------------------

void test_hls_records_result_in_session(TestResult* r)
{
    char id[80], dir[600], waiting[400];
    EvOrq ev;
    int rc, p_start, p_track, p_done;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    T_ASSERT(r, session_with_source("orch_hls", &ARQ_ORQ, id, sizeof(id), dir, sizeof(dir)), "did not set up the session with the source");

    // o prefixo publico e de quem serve os arquivos: as URLs tem de sair com ele
    frag_set_public_prefix("/media/");
    memset(&ev, 0, sizeof(ev));
    rc = frag_process_hls(id, on_event_orch, &ev);
    frag_set_public_prefix("/hls");

    T_ASSERT(r, rc == 0 && ev.error == 0 && ev.cancelado == 0, "processing failed (rc=%d, error='%s')", rc, ev.msg);
    T_ASSERT(r, ev.start == 1 && ev.done == 1, "expected 1 start and 1 end; got %d and %d", ev.start, ev.done);
    // As pistas geradas sao as do plano da mesma fonte (o que a pagina mostra antes de preparar).
    // A escada tem teto no bitrate da fonte (item 2.2.2), entao quantas sao depende dela.
    {
        char source[900]; FragPlan pl; memset(&pl, 0, sizeof(pl));
        T_ASSERT(r, frag_session_source_path(id, source, sizeof(source)) && frag_plan(source, &pl) == 1, "did not build the session source plan");
        T_ASSERT(r, ev.tracks_ini == pl.TrackCount && ev.tracks_end == pl.TrackCount, "%dx%d source: the plan has %d track(s); got %d started and %d done",
                 LARG, HEIGHT, pl.TrackCount, ev.tracks_ini, ev.tracks_end);
        // Uma pista so, do tamanho e no codec da fonte: o gateway copia sem recodificar (BYPASS), e
        // a pista sai com o nome "source". E o caso desta fonte, de bitrate muito baixo.
        int copy = pl.TrackCount == 1;
        snprintf(waiting, sizeof(waiting), "%s.m3u8", copy ? "source" : pl.Tracks[0].Name);
        T_ASSERT(r, exists_in(dir, waiting), "the top track playlist (%s) is missing in %s", waiting, dir);
        snprintf(waiting, sizeof(waiting), "init-%s.mp4", copy ? "source" : pl.Tracks[pl.TrackCount - 1].Name);
        T_ASSERT(r, exists_in(dir, waiting), "the bottom track init (%s) is missing in %s", waiting, dir);
    }
    p_start = posicao(&ev, GW_EV_START); p_track = posicao(&ev, GW_EV_TRACK_START); p_done = posicao(&ev, GW_EV_DONE);
    T_ASSERT(r, p_start == 0 && p_track > p_start && p_done > p_track, "wrong event order: start at %d, first track at %d, end at %d", p_start, p_track, p_done);
    T_ASSERT(r, ev.output == FRAG_OUT_HLS && strcmp(ev.session, id) == 0, "the event context should say HLS and session '%s'; says %d and '%s'", id, ev.output, ev.session);
    T_ASSERT(r, ev.duration > 1.9 && ev.duration < 2.2 && ev.seg_ms == FRAG_HLS_SEGMENT_SECONDS * 1000, "context with duration %.3f s and segment of %d ms", ev.duration, ev.seg_ms);
    T_ASSERT(r, ev.elapsed >= 0.0 && ev.elapsed < 600.0, "meaningless elapsed time: %.1f s", ev.elapsed);

    snprintf(waiting, sizeof(waiting), "/media/%s/master.m3u8", id);
    T_ASSERT(r, strcmp(ev.url, waiting) == 0, "manifest URL '%s', expected '%s'", ev.url, waiting);
    snprintf(waiting, sizeof(waiting), "/media/%s/master.mpd", id);
    T_ASSERT(r, strcmp(ev.dash, waiting) == 0, "DASH URL over the same segments '%s', expected '%s'", ev.dash, waiting);

    // a saida existe e o resultado ficou gravado na sessao (e por ele que a biblioteca abre o video)
    T_ASSERT(r, exists_in(dir, "master.m3u8") && exists_in(dir, "master.mpd"), "the output manifests are missing in %s", dir);
    T_ASSERT(r, session_json_has(dir, "\"state\":\"done\""), "the session should end as 'done'");
    T_ASSERT(r, session_json_has(dir, "\"protocol\":\"hls\"") && session_json_has(dir, ev.url), "the session should keep the protocol and the manifest URL");
    T_ASSERT(r, session_json_has(dir, "\"formats\"") && session_json_has(dir, ev.dash), "the session should keep the hls and dash formats");
    T_ASSERT(r, frag_session_running(id) == 0, "the job should have left the registry");
    T_ASSERT(r, frag_session_delete(id) == 1, "did not delete the test session");
}

// ---- cancelamento -----------------------------------------------------------------------------

void test_cancel_does_not_publish(TestResult* r)
{
    char id[80], dir[600];
    EvOrq ev;
    int rc;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    T_ASSERT(r, session_with_source("orch_cancel", &ARQ_ORQ, id, sizeof(id), dir, sizeof(dir)), "did not set up the session with the source");

    // o pedido de cancelamento chega logo no inicio, como o da tela chegaria no meio
    memset(&ev, 0, sizeof(ev));
    ev.cancel = id;
    rc = frag_process_hls(id, on_event_orch, &ev);

    T_ASSERT(r, rc != 0, "cancelled processing should return an error, returned 0");
    T_ASSERT(r, ev.start == 1 && ev.cancelado == 1 && ev.done == 0, "expected start, cancel and no end; got %d, %d and %d", ev.start, ev.cancelado, ev.done);
    T_ASSERT(r, !exists_in(dir, "master.m3u8") && !exists_in(dir, "master.mpd"), "a cancelled output cannot publish a manifest");
    T_ASSERT(r, session_json_has(dir, "\"state\":\"cancelled\""), "the session should be 'cancelled'");
    T_ASSERT(r, !session_json_has(dir, "master.m3u8"), "a cancelled session cannot keep a manifest URL");
    T_ASSERT(r, frag_session_running(id) == 0, "the cancelled job should have left the registry");

    // e a sessao continua utilizavel: o mesmo pedido, sem cancelar, termina
    memset(&ev, 0, sizeof(ev));
    rc = frag_process_hls(id, on_event_orch, &ev);
    T_ASSERT(r, rc == 0 && ev.done == 1 && exists_in(dir, "master.m3u8"), "after a cancel the session should process normally (rc=%d, error='%s')", rc, ev.msg);
    T_ASSERT(r, frag_session_delete(id) == 1, "did not delete the test session");
}

// ---- um por sessao, e fonte que nao existe --------------------------------------------------------

void test_one_per_session_and_missing_source(TestResult* r)
{
    char id[80], dir[600], empty[80];
    EvOrq ev, inside;
    int rc;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    T_ASSERT(r, session_with_source("orch_one", &ARQ_ORQ, id, sizeof(id), dir, sizeof(dir)), "did not set up the session with the source");

    // com um processamento em andamento, o segundo pedido da MESMA sessao e recusado: os dois
    // gravariam na mesma pasta. (O navegador refaz o pedido sozinho quando a conexao cai.)
    memset(&ev, 0, sizeof(ev)); memset(&inside, 0, sizeof(inside));
    ev.reenter = id; ev.internal = &inside; ev.rc_internal = 12345;
    rc = frag_process_hls(id, on_event_orch, &ev);
    T_ASSERT(r, ev.rc_internal != 12345, "the second request was not even made");
    T_ASSERT(r, ev.rc_internal < 0 && inside.error == 1 && inside.start == 0 && inside.done == 0,
             "the second request should be refused with an error (rc=%d, errors=%d, starts=%d, ends=%d)", ev.rc_internal, inside.error, inside.start, inside.done);
    T_ASSERT(r, strstr(inside.msg, "already running") != 0, "the reason should say one is already running; says '%s'", inside.msg);
    T_ASSERT(r, rc == 0 && ev.done == 1 && ev.error == 0, "the first request could not be affected by the second (rc=%d, error='%s')", rc, ev.msg);

    // sessao sem fonte: erro dito por evento, nada iniciado, nos tres tipos de saida
    T_ASSERT(r, frag_session_create("empty", empty, sizeof(empty)) == 1, "did not create the empty session");
    memset(&ev, 0, sizeof(ev));
    rc = frag_process_hls(empty, on_event_orch, &ev);
    T_ASSERT(r, rc < 0 && ev.error == 1 && ev.start == 0 && strstr(ev.msg, "Source not found") != 0, "HLS without source: rc=%d, errors=%d, starts=%d, reason '%s'", rc, ev.error, ev.start, ev.msg);
    memset(&ev, 0, sizeof(ev));
    rc = frag_process_dash(empty, 0, on_event_orch, &ev);
    T_ASSERT(r, rc < 0 && ev.error == 1 && ev.start == 0 && ev.output == FRAG_OUT_DASH, "DASH without source: rc=%d, errors=%d, starts=%d", rc, ev.error, ev.start);
    memset(&ev, 0, sizeof(ev));
    rc = frag_process_file(empty, "h264", on_event_orch, &ev);
    T_ASSERT(r, rc < 0 && ev.error == 1 && ev.start == 0 && ev.output == FRAG_OUT_FILE, "single file without source: rc=%d, errors=%d, starts=%d", rc, ev.error, ev.start);
    T_ASSERT(r, frag_session_running(empty) == 0, "a refused request cannot leave a job in the registry");

    // nome que nao serve de pasta nao sai da raiz das sessoes: recusado antes de tocar em disco
    memset(&ev, 0, sizeof(ev));
    rc = frag_process_hls("../outside", on_event_orch, &ev);
    T_ASSERT(r, rc < 0 && ev.error == 1 && ev.start == 0, "a session name with '..' should be refused (rc=%d, errors=%d)", rc, ev.error);

    T_ASSERT(r, frag_session_delete(id) == 1 && frag_session_delete(empty) == 1, "did not delete the test sessions");
}

// ---- arquivo unico ----------------------------------------------------------------------------

void test_single_file(TestResult* r)
{
    char id[80], dir[600], waiting[400];
    const char* name;
    EvOrq ev;
    int rc;

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    T_ASSERT(r, session_with_source("orch_file", &ARQ_ORQ, id, sizeof(id), dir, sizeof(dir)), "did not set up the session with the source");
    frag_set_public_prefix("/hls");

    // codec que nao existe: erro por evento, sem iniciar nada
    memset(&ev, 0, sizeof(ev));
    rc = frag_process_file(id, "xyz", on_event_orch, &ev);
    T_ASSERT(r, rc < 0 && ev.error == 1 && ev.start == 0 && strstr(ev.msg, "Unknown codec") != 0, "unknown codec: rc=%d, errors=%d, starts=%d, reason '%s'", rc, ev.error, ev.start, ev.msg);
    T_ASSERT(r, frag_session_running(id) == 0, "a refused request cannot leave a job in the registry");

    // mesmo codec e mesma resolucao da fonte: copia para um MP4 unico
    memset(&ev, 0, sizeof(ev));
    rc = frag_process_file(id, "h264", on_event_orch, &ev);
    T_ASSERT(r, rc == 0 && ev.done == 1 && ev.error == 0, "single file failed (rc=%d, error='%s')", rc, ev.msg);
    T_ASSERT(r, ev.output == FRAG_OUT_FILE && strcmp(ev.codec, "h264") == 0, "the context should say single file in h264; says %d and '%s'", ev.output, ev.codec);
    snprintf(waiting, sizeof(waiting), "/hls/%s/", id);
    T_ASSERT(r, strncmp(ev.url, waiting, strlen(waiting)) == 0 && strstr(ev.url, ".mp4") != 0, "file URL '%s', expected to start with '%s' and be .mp4", ev.url, waiting);
    name = ev.url + strlen(waiting);
    T_ASSERT(r, exists_in(dir, name), "file '%s' is not in the session folder", name);
    T_ASSERT(r, ev.dash[0] == 0, "a single file has no DASH manifest, got '%s'", ev.dash);
    T_ASSERT(r, session_json_has(dir, "\"protocol\":\"mp4\"") && session_json_has(dir, ev.url), "the session should keep protocol 'mp4' and the file URL");
    T_ASSERT(r, frag_session_delete(id) == 1, "did not delete the test session");
}

// ---- pasta pronta para uma fonte nova ---------------------------------------------------------

void test_folder_ready_for_new_source(TestResult* r)
{
    char id[80], dir[600], avulsa[600], arq[900], base_folder[512];
    FILE* f;

    t_start(r);
    T_ASSERT(r, session_with_source("orch_folder", 0, id, sizeof(id), dir, sizeof(dir)), "did not set up the session");

    // numa sessao: o que foi gerado sai, o session.json fica
    gw_path_join(arq, sizeof(arq), dir, "master.m3u8");
    f = fopen(arq, "wb"); T_ASSERT(r, f != 0, "did not write the test file"); fputs("x", f); fclose(f);
    T_ASSERT(r, frag_session_prepare_dir(id) == FRAG_DIR_OK, "prepare_dir on a session should succeed");
    T_ASSERT(r, !exists_in(dir, "master.m3u8") && exists_in(dir, "session.json"), "in a session the old output goes and session.json stays");

    // pasta avulsa (sem sessao): sai tudo e a pasta fica criada, vazia
    file_path(base_folder, sizeof(base_folder), "orch_folder");
    gw_path_join(avulsa, sizeof(avulsa), base_folder, "loose");
    gw_mkdir_p(avulsa);
    gw_path_join(arq, sizeof(arq), avulsa, "rest.m4s");
    f = fopen(arq, "wb"); T_ASSERT(r, f != 0, "did not write the test file"); fputs("x", f); fclose(f);
    T_ASSERT(r, frag_session_prepare_dir("loose") == FRAG_DIR_OK, "prepare_dir on a standalone folder should succeed");
    T_ASSERT(r, gw_dir_exists(avulsa) && !exists_in(avulsa, "rest.m4s"), "the standalone folder should be created and empty");

    // pasta que ainda nao existe: e criada
    T_ASSERT(r, frag_session_prepare_dir("new") == FRAG_DIR_OK, "prepare_dir should create the missing folder");
    gw_path_join(arq, sizeof(arq), base_folder, "new");
    T_ASSERT(r, gw_dir_exists(arq), "folder 'new' should exist");

    // nome que nao serve de pasta: recusado, nada fora da raiz e tocado
    T_ASSERT(r, frag_session_prepare_dir("../outside") == FRAG_DIR_NO_FOLDER && frag_session_prepare_dir("") == FRAG_DIR_NO_FOLDER, "an invalid name should be refused");
    T_ASSERT(r, frag_session_source_path("../outside", arq, sizeof(arq)) == 0, "the source path of an invalid name should be refused");
    T_ASSERT(r, frag_session_source_path(id, arq, sizeof(arq)) == 1 && strstr(arq, "source.mp4") != 0, "wrong source path: %s", arq);
    T_ASSERT(r, frag_session_delete(id) == 1, "did not delete the test session");
}

// ---- apagar a sessao com o job rodando (RELEASE.html, item 2.1.7) -----------------------------
// Apagar cancela o job e tem de ESPERAR ele sair antes de remover a pasta: o encoder grava
// segmentos ali ate perceber o cancelamento. Antes a espera eram 200 voltas de "cede a vez" (quase
// nada): a pasta era removida com o job ainda vivo -- no Windows a remocao falhava nos arquivos
// abertos, e o job seguia gravando numa pasta que ja nao era sessao.

#ifdef _WIN32
#include <windows.h>
static DWORD WINAPI hls_in_fio(LPVOID arg) { frag_process_hls((const char*)arg, 0, 0); return 0; }
static void sleep_1ms(void) { Sleep(1); }
#else
#include <pthread.h>
#include <unistd.h>
static void* hls_in_fio(void* arg) { frag_process_hls((const char*)arg, 0, 0); return 0; }
static void sleep_1ms(void) { usleep(1000); }
#endif

static const Recipe ARQ_LONG = { MEDIA_CODEC_H264, 250, 25, 1, 0, 0, 1, 0, 25 };   // 10 s: o job dura o bastante para ser apagado no meio

void test_delete_waits_for_the_job(TestResult* r)
{
    char id[80], dir[600];
    int i, rc, still_running;
#ifdef _WIN32
    HANDLE fio;
#else
    pthread_t fio;
#endif

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    T_ASSERT(r, session_with_source("orch_delete", &ARQ_LONG, id, sizeof(id), dir, sizeof(dir)), "did not set up the session with the source");

#ifdef _WIN32
    fio = CreateThread(0, 0, hls_in_fio, id, 0, 0);
#else
    pthread_create(&fio, 0, hls_in_fio, id);
#endif
    for (i = 0; i < 5000 && !frag_session_running(id); i++) sleep_1ms();   // espera o job comecar
    T_ASSERT(r, frag_session_running(id), "the job did not start within 5 s");

    rc = frag_session_delete(id);
    still_running = frag_session_running(id);

#ifdef _WIN32
    WaitForSingleObject(fio, INFINITE); CloseHandle(fio);
#else
    pthread_join(fio, 0);
#endif
    T_ASSERT(r, !still_running, "delete returned with the job still running: the folder was removed under the encoder");
    T_ASSERT(r, rc == 1, "deleting the session with the job running failed (the folder had files open by the job)");
    T_ASSERT(r, !gw_dir_exists(dir), "the session folder is still on disk after deleting");
}

// ---- encerrar o processo com preparo em andamento (RELEASE.html, item 2.1.9) -------------------
// O servidor parando (Ctrl+C, SIGTERM) chama frag_session_cancel_all: todo job em voo e cancelado
// e o encerramento espera ele sair. A sessao fica "cancelled", sem manifesto, e nao "running" com a
// saida pela metade, que e como ficava quando o processo simplesmente morria.
void test_shutdown_cancels_and_waits_for_jobs(TestResult* r)
{
    char id[80], dir[600];
    int i, remaining;
#ifdef _WIN32
    HANDLE fio;
#else
    pthread_t fio;
#endif

    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    T_ASSERT(r, session_with_source("orch_shutdown", &ARQ_LONG, id, sizeof(id), dir, sizeof(dir)), "did not set up the session with the source");
#ifdef _WIN32
    fio = CreateThread(0, 0, hls_in_fio, id, 0, 0);
#else
    pthread_create(&fio, 0, hls_in_fio, id);
#endif
    for (i = 0; i < 5000 && !frag_session_running(id); i++) sleep_1ms();
    T_ASSERT(r, frag_session_running(id), "the job did not start within 5 s");

    remaining = frag_session_cancel_all(30000);

    T_ASSERT(r, remaining == 0 && !frag_session_running(id), "shutdown returned with %d job(s) still running", remaining);
#ifdef _WIN32
    WaitForSingleObject(fio, INFINITE); CloseHandle(fio);
#else
    pthread_join(fio, 0);
#endif
    T_ASSERT(r, session_json_has(dir, "\"state\":\"cancelled\""), "the session interrupted by shutdown should be 'cancelled'");
    T_ASSERT(r, !exists_in(dir, "master.m3u8"), "the preparation interrupted by shutdown published a manifest");
    T_ASSERT(r, frag_session_cancel_all(1000) == 0, "without a job in flight, shutdown should return immediately with 0");
    T_ASSERT(r, frag_session_delete(id) == 1, "did not delete the test session");
}

// ---- Metadados finais: DONE so depois do commit ---------------------------------------------
typedef struct
{
    EvOrq ev;
    const char* dir;
    int doBlock, blocked, confirmed_in_done;
} EvPersistence;

static void on_event_persistence(void* user, const FragRun* run, const GwEvent* e)
{
    EvPersistence* p = (EvPersistence*)user;
    if (p->doBlock && !p->blocked && e->Kind == GW_EV_TRACK_DONE)
    {
        // O video/segmento ja terminou; este nome pertence SO ao commit de session.json.
        // Bloqueia a escrita dos metadados finais sem simular erro nos arquivos de midia.
        char arq[900]; gw_path_join(arq, sizeof(arq), p->dir, "session.final.json");
        p->blocked = gw_mkdir_p(arq);
    }
    if (e->Kind == GW_EV_DONE)
        p->confirmed_in_done = !frag_session_running(run->SessionId)
            && run->Url && *run->Url && run->DashUrl && *run->DashUrl
            && session_json_has(p->dir, "\"formats\"")
            && session_json_has(p->dir, "\"state\":\"done\"")
            && session_json_has(p->dir, run->Url) && session_json_has(p->dir, run->DashUrl);
    on_event_orch(&p->ev, run, e);
}

void test_final_metadata_failure_sends_in_done(TestResult* r)
{
    char id[80], dir[600], block[900], base_folder[512]; EvPersistence ev; int rc, ready, preserved, confirmed;
    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    T_ASSERT(r, session_with_source("orch_metadata", &ARQ_ORQ, id, sizeof(id), dir, sizeof(dir)), "did not set up the session");
    memset(&ev, 0, sizeof(ev)); ev.dir = dir; ev.doBlock = 1;
    rc = frag_process_hls(id, on_event_persistence, &ev);
    ready = ev.ev.done;
    preserved = exists_in(dir, "source.mp4") && exists_in(dir, "master.m3u8") && exists_in(dir, "master.mpd");
    int error = ev.ev.error, blocked = ev.blocked, finished = !frag_session_running(id);
    gw_path_join(block, sizeof(block), dir, "session.final.json"); gw_rmtree(block);
    file_path(base_folder, sizeof(base_folder), "orch_metadata"); frag_session_init(base_folder);
    preserved = preserved && exists_in(dir, "source.mp4") && exists_in(dir, "master.m3u8");
    memset(&ev, 0, sizeof(ev)); ev.dir = dir;
    int rc_after = frag_process_hls(id, on_event_persistence, &ev);
    confirmed = rc_after == 0 && ev.ev.done == 1 && !ev.ev.error && ev.confirmed_in_done;
    frag_session_delete(id);
    T_ASSERT(r, blocked, "the test did not reach the final metadata failure point");
    T_ASSERT(r, rc < 0 && error && !ready && finished, "failing to save the final state ended as success (rc=%d, done=%d, error=%d, outside=%d)", rc, ready, error, finished);
    T_ASSERT(r, preserved, "a metadata failure deleted the source or the complete output, including on restart");
    T_ASSERT(r, confirmed, "DONE arrived before the final commit or the next attempt did not work");
}

// ---- VP8: so decode (pendencia 2.2, 16/11) ------------------------------------------------------
// O servidor passa a ler VP8 (o que o Chrome manda, um WebM VP8): decoder da libvpx no modulo do
// VP9, encoder do VP8 desligado. O fluxo de teste e o de data_vp8.h (cinza uniforme por quadro).

#include "data_vp8.h"

typedef struct { int n, lumas[VP8_FRAMES + 8], w, h, errors; } Vp8Output;

/* Manda os quadros [de, ate) pelo decoder do MediaGateway; 'estraga' (>= 0) troca aquele quadro
 * por: 1 = metade dele, 2 = 64 bytes de lixo. */
static void vp8_decode(GwVideoDec* dec, int from, int ate, int corrupt, int como, Vp8Output* s)
{
    GwImage im;
    for (int i = from; i < ate; i++)
    {
        const unsigned char* p = VP8_DATA + VP8_START[i];
        int n = VP8_START[i + 1] - VP8_START[i];
        unsigned char junk[64];
        if (i == corrupt && como == 1) n /= 2;
        if (i == corrupt && como == 2) { for (int k = 0; k < 64; k++) junk[k] = (unsigned char)(k * 37 + 11); p = junk; n = 64; }
        if (gw_vdec_send(dec, p, n) < 0) { s->errors++; continue; }
        while (gw_vdec_next(dec, &im) == 1)
        {
            if (s->n < VP8_FRAMES + 8) s->lumas[s->n] = luma_media(&im);
            s->n++; s->w = im.Width; s->h = im.Height;
        }
    }
}

void test_decodes_vp8(TestResult* r)
{
    Vp8Output s; memset(&s, 0, sizeof s);
    t_start(r);
    T_ASSERT(r, strcmp(media_codec_name(MEDIA_CODEC_VP8), "VP8") == 0, "codec name: %s", media_codec_name(MEDIA_CODEC_VP8));
    T_ASSERT(r, gw_vdec_available(MEDIA_CODEC_VP8) && media_decoder_available(MEDIA_CODEC_VP8), "VP8 decoder unavailable (was libvpx built without it?)");
    T_ASSERT(r, !media_codec_available(MEDIA_CODEC_VP8), "a VP8 encoder showed up: VP8 is decode only");
    GwVideoDec* dec = gw_vdec_open_accel(MEDIA_CODEC_VP8, MEDIA_ACCEL_SOFTWARE);
    T_ASSERT(r, dec != 0, "gw_vdec_open_accel(VP8)");
    const char* be = gw_vdec_backend(dec);
    vp8_decode(dec, 0, VP8_FRAMES, -1, 0, &s);
    gw_vdec_send(dec, 0, 0);
    GwImage im; while (gw_vdec_next(dec, &im) == 1) s.n++;
    gw_vdec_close(&dec);
    printf("Video.DecodesVp8: %d frames %dx%d by %s\n", s.n, s.w, s.h, be ? be : "?");
    T_ASSERT(r, s.n == VP8_FRAMES && s.errors == 0, "%d frames in and %d out (%d errors)", VP8_FRAMES, s.n, s.errors);
    T_ASSERT(r, s.w == VP8_LARG && s.h == VP8_HEIGHT, "resolution %dx%d (expected %dx%d)", s.w, s.h, VP8_LARG, VP8_HEIGHT);
    for (int k = 0; k < VP8_FRAMES; k++)
        T_ASSERT(r, s.lumas[k] >= VP8_LUMA(k) - 3 && s.lumas[k] <= VP8_LUMA(k) + 3, "frame %d: luma %d, expected %d", k, s.lumas[k], VP8_LUMA(k));
}

/* Quem recebe pela rede entra no meio do fluxo: quadro comum antes do primeiro quadro-chave nao
 * vira imagem (nem derruba); do quadro-chave 10 em diante sai certo. */
void test_vp8_starts_at_keyframe(TestResult* r)
{
    Vp8Output s; memset(&s, 0, sizeof s);
    t_start(r);
    GwVideoDec* dec = gw_vdec_open_accel(MEDIA_CODEC_VP8, MEDIA_ACCEL_SOFTWARE);
    T_ASSERT(r, dec != 0, "gw_vdec_open_accel(VP8)");
    vp8_decode(dec, 5, 10, -1, 0, &s);
    int before = s.n;
    vp8_decode(dec, 10, VP8_FRAMES, -1, 0, &s);
    gw_vdec_close(&dec);
    printf("Video.Vp8StartsAtKeyframe: %d images from the initial 5 regular frames, %d from keyframe 10 on\n", before, s.n - before);
    T_ASSERT(r, before == 0, "%d image(s) came out of a regular frame without a prior keyframe", before);
    T_ASSERT(r, s.n - before == VP8_FRAMES - 10, "from keyframe 10 on %d of %d came out", s.n - before, VP8_FRAMES - 10);
    for (int k = 0; k < VP8_FRAMES - 10; k++)
        T_ASSERT(r, s.lumas[before + k] >= VP8_LUMA(10 + k) - 3 && s.lumas[before + k] <= VP8_LUMA(10 + k) + 3,
                 "frame %d: luma %d, expected %d", 10 + k, s.lumas[before + k], VP8_LUMA(10 + k));
}

/* Quadro danificado (pela metade, ou lixo no lugar): o decoder nao cai e volta no proximo
 * quadro-chave, com as imagens certas. */
void test_damaged_vp8(TestResult* r)
{
    t_start(r);
    for (int como = 1; como <= 2; como++)
    {
        Vp8Output s; memset(&s, 0, sizeof s);
        GwVideoDec* dec = gw_vdec_open_accel(MEDIA_CODEC_VP8, MEDIA_ACCEL_SOFTWARE);
        T_ASSERT(r, dec != 0, "gw_vdec_open_accel(VP8)");
        vp8_decode(dec, 0, 20, 13, como, &s);              /* quadro 13 estragado */
        int ate20 = s.n;
        vp8_decode(dec, 20, VP8_FRAMES, -1, 0, &s);       /* do quadro-chave 20 em diante */
        gw_vdec_close(&dec);
        printf("Video.DamagedVp8 (%s): %d images up to 20, %d after; %d decoder errors\n", como == 1 ? "metade" : "garbage", ate20, s.n - ate20, s.errors);
        T_ASSERT(r, ate20 >= 13, "%s: %d of 13 came out before the broken frame", como == 1 ? "metade" : "garbage", ate20);
        T_ASSERT(r, s.n - ate20 == VP8_FRAMES - 20, "%s: from keyframe 20 on %d of %d came out", como == 1 ? "metade" : "garbage", s.n - ate20, VP8_FRAMES - 20);
        for (int k = 0; k < VP8_FRAMES - 20; k++)
            T_ASSERT(r, s.lumas[ate20 + k] >= VP8_LUMA(20 + k) - 3 && s.lumas[ate20 + k] <= VP8_LUMA(20 + k) + 3,
                     "%s: frame %d with luma %d, expected %d", como == 1 ? "metade" : "garbage", 20 + k, s.lumas[ate20 + k], VP8_LUMA(20 + k));
    }
}

/* WebM com VP8 (CodecID V_VP8) pelo leitor do MediaGateway: a pista, os quadros-chave e as imagens. */
void test_webm_vp8(TestResult* r)
{
    char arq[512];
    t_start(r);
    gw_mkdir_p(FOLDER);
    snprintf(arq, sizeof arq, "%s/vp8.webm", FOLDER);
    FILE* f = fopen(arq, "wb");
    T_ASSERT(r, f && fwrite(VP8_WEBM, 1, sizeof VP8_WEBM, f) == sizeof VP8_WEBM, "write %s", arq);
    fclose(f);
    MediaSource* src = source_file_open(arq);
    T_ASSERT(r, src != 0, "source_file_open of a VP8 WebM");
    MediaStreamInfo info[4]; int k = 0, v = -1;
    if (src->Info(src, info, 4, &k) >= 0) for (int i = 0; i < k; i++) if (info[i].Type == MSTREAM_VIDEO) v = i;
    int codec = v >= 0 ? (int)info[v].Codec : -1, w = v >= 0 ? info[v].Width : 0, h = v >= 0 ? info[v].Height : 0;
    GwVideoDec* dec = v >= 0 ? gw_vdec_open_accel(MEDIA_CODEC_VP8, MEDIA_ACCEL_SOFTWARE) : 0;
    int packets = 0, keys = 0, nimg = 0, lumas[VP8_FRAMES + 8], key_in[8], nch = 0;
    GwPacket pk; GwImage im;
    for (;;)
    {
        memset(&pk, 0, sizeof pk);
        if (src->Read(src, &pk) <= 0) break;
        if (pk.Stream != v) continue;
        if (pk.KeyFrame) { if (nch < 8) key_in[nch++] = packets; keys++; }
        packets++;
        if (dec && gw_vdec_send(dec, pk.Data, pk.Size) >= 0)
            while (gw_vdec_next(dec, &im) == 1) { if (nimg < VP8_FRAMES + 8) lumas[nimg] = luma_media(&im); nimg++; }
    }
    if (dec) gw_vdec_close(&dec);
    src->Close(src);
    remove(arq);
    printf("Video.WebmVp8: track %d codec %d %dx%d, %d packets (%d keyframes), %d images\n", v, codec, w, h, packets, keys, nimg);
    T_ASSERT(r, v >= 0 && codec == MEDIA_CODEC_VP8, "the WebM video track did not come as VP8 (codec %d)", codec);
    T_ASSERT(r, w == VP8_LARG && h == VP8_HEIGHT, "WebM resolution %dx%d", w, h);
    T_ASSERT(r, packets == VP8_FRAMES && keys == 3 && key_in[0] == 0 && key_in[1] == 10 && key_in[2] == 20,
             "%d packets, %d keyframes (expected 30 and 3, at frames 0, 10 and 20)", packets, keys);
    T_ASSERT(r, nimg == VP8_FRAMES, "%d images from %d packets", nimg, packets);
    for (int i = 0; i < VP8_FRAMES; i++)
        T_ASSERT(r, lumas[i] >= VP8_LUMA(i) - 3 && lumas[i] <= VP8_LUMA(i) + 3, "imagem %d: luma %d, esperada %d", i, lumas[i], VP8_LUMA(i));
}

// ---- duas bibliotecas de midia no mesmo processo (pendencia 3.1, 16/11) ------------------------
// O que era global no fragmenter (a raiz das sessoes, as travas, os jobs, o prefixo publico, o modo
// de corte) mora num FragContext. Duas bibliotecas, cada uma na sua raiz: a listagem, os jobs, o
// cancelamento e o prefixo de uma nao enxergam a outra, nem o contexto padrao; e as duas preparam
// HLS ao mesmo tempo, cada uma publicando na sua pasta com o seu prefixo.

#include "yason_build.h"   // yb_free: a lista e de quem pediu

typedef struct { FragContext* ctx; char id[80]; EvOrq ev; int rc; } HlsInCtx;

#ifdef _WIN32
static DWORD WINAPI hls_in_ctx(LPVOID arg) { HlsInCtx* h = (HlsInCtx*)arg; h->rc = frag_process_hls_in(h->ctx, h->id, on_event_orch, &h->ev); return 0; }
#else
static void* hls_in_ctx(void* arg) { HlsInCtx* h = (HlsInCtx*)arg; h->rc = frag_process_hls_in(h->ctx, h->id, on_event_orch, &h->ev); return 0; }
#endif

static int sessions_in_list(Element* list)
{
    Element* arr = list ? yason_find_element(list, "sessions") : 0;
    return arr ? arr->Children.Count : -1;
}

void test_two_independent_libraries(TestResult* r)
{
    char root_a[512], root_b[512], dir_a[768], dir_b[768], source[900], idb2[80];
    static HlsInCtx ha, hb;
    Times tp;
    t_start(r);
    NEEDS_ENCODER(r, MEDIA_CODEC_H264);
    NEEDS_DECODER(r, MEDIA_CODEC_H264);
    file_path(root_a, sizeof(root_a), "biblio_a"); gw_rmtree(root_a);
    file_path(root_b, sizeof(root_b), "biblio_b"); gw_rmtree(root_b);
    T_ASSERT(r, frag_context_create(0) == 0 && frag_context_create("") == 0, "a context without root was accepted");
    T_ASSERT(r, frag_context_destroy(frag_context_default(), 0) == 0, "the default context is not destroyed (and should not error)");
    FragContext* a = frag_context_create(root_a);
    FragContext* b = frag_context_create(root_b);
    T_ASSERT(r, a && b && a != b && a != frag_context_default(), "frag_contexto_cria");
    const char* prefix_default = frag_public_prefix();
    char prefix_before[128]; snprintf(prefix_before, sizeof(prefix_before), "%s", prefix_default);

    /* uma sessao em cada uma: cada uma na sua raiz, e a lista de uma nao mostra a outra */
    memset(&ha, 0, sizeof(ha)); memset(&hb, 0, sizeof(hb));
    ha.ctx = a; hb.ctx = b;
    T_ASSERT(r, frag_session_create_in(a, "a", ha.id, sizeof(ha.id)) == 1 && frag_session_create_in(b, "b", hb.id, sizeof(hb.id)) == 1, "create the sessions");
    T_ASSERT(r, frag_session_create_in(b, "b2", idb2, sizeof(idb2)) == 1, "create the second session in B");
    T_ASSERT(r, frag_session_dir_in(a, ha.id, dir_a, sizeof(dir_a)) && frag_session_dir_in(b, hb.id, dir_b, sizeof(dir_b)), "session folders");
    T_ASSERT(r, strstr(dir_a, "biblio_a") && strstr(dir_b, "biblio_b") && gw_dir_exists(dir_a) && gw_dir_exists(dir_b), "the sessions did not stay each in its root: %s and %s", dir_a, dir_b);
    Element* la = frag_session_list_in(a); Element* lb = frag_session_list_in(b);
    int na = sessions_in_list(la), nb = sessions_in_list(lb);
    yb_free(la); yb_free(lb);
    T_ASSERT(r, na == 1 && nb == 2, "listings: A with %d (expected 1), B with %d (expected 2)", na, nb);

    /* prefixo publico de uma nao muda o da outra nem o do padrao */
    frag_set_public_prefix_in(a, "/biblio-a/");
    T_ASSERT(r, strcmp(frag_public_prefix_in(a), "/biblio-a") == 0, "A's prefix: %s", frag_public_prefix_in(a));
    T_ASSERT(r, strcmp(frag_public_prefix_in(b), "/hls") == 0 && strcmp(frag_public_prefix(), prefix_before) == 0,
             "A's prefix leaked: B=%s, default=%s (was %s)", frag_public_prefix_in(b), frag_public_prefix(), prefix_before);
    T_ASSERT(r, frag_set_default_cut_mode_in(a, "copy") == 1 && frag_set_default_cut_mode_in(b, "invalido") == 0, "cut mode per context");

    /* job de A: nao aparece em B; cancelar tudo em B nao o toca; destruir A com ele rodando nao libera */
    GwControl* ja = frag_session_job_begin_in(a, ha.id);
    T_ASSERT(r, ja != 0 && frag_session_running_in(a, ha.id), "job in A");
    T_ASSERT(r, !frag_session_running_in(b, ha.id), "A's job showed up in B");
    T_ASSERT(r, frag_session_cancel_all_in(b, 50) == 0 && ja->Stop == 0, "cancel all in B touched A's job (Stop %d)", ja->Stop);
    int remaining = frag_context_destroy(a, 50);
    T_ASSERT(r, remaining == 1 && ja->Stop == 2, "destroy A with the job running: %d in flight (expected 1), Stop %d (expected 2)", remaining, ja->Stop);
    frag_session_job_end_in(a, ha.id, FRAG_CANCELLED, "test");
    T_ASSERT(r, !frag_session_running_in(a, ha.id), "A's job did not leave");

    /* as duas preparam HLS ao mesmo tempo, cada uma na sua pasta, com o seu prefixo */
    T_ASSERT(r, frag_session_source_path_in(a, ha.id, source, sizeof(source)) && generate_mp4(source, &ARQ_ORQ, &tp) == 0, "source in A");
    T_ASSERT(r, frag_session_source_path_in(b, hb.id, source, sizeof(source)) && generate_mp4(source, &ARQ_ORQ, &tp) == 0, "source in B");
#ifdef _WIN32
    HANDLE fa = CreateThread(0, 0, hls_in_ctx, &ha, 0, 0), fb = CreateThread(0, 0, hls_in_ctx, &hb, 0, 0);
    WaitForSingleObject(fa, INFINITE); CloseHandle(fa); WaitForSingleObject(fb, INFINITE); CloseHandle(fb);
#else
    pthread_t fa, fb;
    pthread_create(&fa, 0, hls_in_ctx, &ha); pthread_create(&fb, 0, hls_in_ctx, &hb);
    pthread_join(fa, 0); pthread_join(fb, 0);
#endif
    printf("Orchestration.TwoIndependentLibraries: A rc %d (%s), B rc %d (%s)\n", ha.rc, ha.ev.url, hb.rc, hb.ev.url);
    T_ASSERT(r, ha.rc == 0 && ha.ev.done == 1 && !ha.ev.error && hb.rc == 0 && hb.ev.done == 1 && !hb.ev.error,
             "the concurrent preparations: A rc %d done %d error '%s'; B rc %d done %d error '%s'", ha.rc, ha.ev.done, ha.ev.msg, hb.rc, hb.ev.done, hb.ev.msg);
    T_ASSERT(r, exists_in(dir_a, "master.m3u8") && exists_in(dir_b, "master.m3u8"), "each library publishes in its folder");
    T_ASSERT(r, strncmp(ha.ev.url, "/biblio-a/", 10) == 0 && strncmp(hb.ev.url, "/hls/", 5) == 0,
             "URLs with each library's prefix: A '%s', B '%s'", ha.ev.url, hb.ev.url);

    T_ASSERT(r, frag_context_destroy(a, 1000) == 0 && frag_context_destroy(b, 1000) == 0, "destroy the contexts");
    gw_rmtree(root_a); gw_rmtree(root_b);
}


// ---- Fase 8.9: composicao de duas fontes (gw_compositor) ---------------------------------------------
// Grade 2x1 de 640x180: a fonte A (320x180) enche a celula da esquerda; a B quadrada (160x160) cabe
// na da direita com a proporcao (180x180, centrada, faixas pretas) -- depois de uma B 16:9 ter
// enchido a celula: as faixas voltam a ser pretas --, e a 16:9 de novo enche. Conferido pixel a pixel.

#include "gw_compositor.h"

static void c89_img(GwImage* im, uint8_t* buf, int w, int h, uint8_t yv, uint8_t uv)
{
    memset(buf, yv, (size_t)w * h);
    memset(buf + (size_t)w * h, uv, (size_t)w * h / 2);
    im->Planes[0] = buf; im->Planes[1] = buf + (size_t)w * h; im->Planes[2] = buf + (size_t)w * h + (size_t)w * h / 4;
    im->Strides[0] = w; im->Strides[1] = im->Strides[2] = w / 2; im->Width = w; im->Height = h;
}

void test_composition_of_two_sources(TestResult* r)
{
    static uint8_t ba[320 * 180 * 3 / 2], bb[160 * 160 * 3 / 2], bc[320 * 180 * 3 / 2];
    t_start(r);
    T_ASSERT(r, gw_compositor_open(641, 180, 2, 1) == NULL && gw_compositor_open(640, 180, 0, 1) == NULL && gw_compositor_open(640, 180, 5, 4) == NULL, "configuracoes invalidas recusadas");
    GwCompositor* c = gw_compositor_open(640, 180, 2, 1);
    T_ASSERT(r, c != NULL, "open");
    GwImage a, b, t;
    c89_img(&a, ba, 320, 180, 200, 90);
    gw_compositor_canvas(c, &t);
    int black = t.Planes[0][90 * 640 + 100] == 16 && t.Planes[1][45 * 320 + 50] == 128;
    /* primeiro B 16:9 enche a celula; depois a B quadrada tem de deixar as faixas pretas de novo */
    GwImage b169;
    c89_img(&b169, bc, 320, 180, 120, 100);
    gw_compositor_put(c, 1, &b169);
    gw_compositor_canvas(c, &t);
    int full = t.Planes[0][90 * 640 + 330] == 120 && t.Planes[0][90 * 640 + 630] == 120;
    c89_img(&b, bb, 160, 160, 60, 160);
    T_ASSERT(r, gw_compositor_put(c, 0, &a) == 0 && gw_compositor_put(c, 1, &b) == 0 && gw_compositor_put(c, 2, &a) == -1, "put in the cells (2 does not exist)");
    T_ASSERT(r, full, "16:9 B fills the cell");
    gw_compositor_canvas(c, &t);
    int x, y, w, h;
    gw_compositor_area(c, 1, &x, &y, &w, &h);
    const uint8_t* Y = t.Planes[0], *U = t.Planes[1];
    T_ASSERT(r, black, "before any frame the screen is black");
    T_ASSERT(r, t.Width == 640 && t.Height == 180 && Y[90 * 640 + 10] == 200 && Y[90 * 640 + 300] == 200 && U[45 * 320 + 100] == 90, "source A fills the left cell");
    T_ASSERT(r, x == 390 && y == 0 && w == 180 && h == 180, "square source B ended at %d,%d %dx%d (expected 390,0 180x180)", x, y, w, h);
    T_ASSERT(r, Y[90 * 640 + 330] == 16 && Y[90 * 640 + 630] == 16 && Y[90 * 640 + 480] == 60 && U[45 * 320 + 240] == 160 && U[45 * 320 + 165] == 128,
             "B with black bars: %d %d %d", Y[90 * 640 + 330], Y[90 * 640 + 480], Y[90 * 640 + 630]);
    gw_compositor_put(c, 1, &b169);
    gw_compositor_canvas(c, &t);
    T_ASSERT(r, t.Planes[0][90 * 640 + 330] == 120 && t.Planes[0][90 * 640 + 630] == 120 && t.Planes[0][90 * 640 + 100] == 200, "16:9 B again fills the cell and A continues");
    gw_compositor_close(c);
}
