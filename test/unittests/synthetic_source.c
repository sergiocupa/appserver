//  Fonte sintetica: ver fonte_sintetica.h.

#include "fonte_sintetica.h"
#include "media_codec.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct { MediaSource src; int w, h, fps, total, i; unsigned char* buf; } Sintetica;

static int sint_info(MediaSource* s, MediaStreamInfo* out, int max, int* count)
{
    Sintetica* g = (Sintetica*)s->Ctx;
    if (max < 1) { if (count) *count = 0; return 0; }
    memset(out, 0, sizeof(*out));
    out->Type = MSTREAM_VIDEO; out->Raw = 1; out->PixFmt = GW_PIX_I420;
    out->Width = g->w; out->Height = g->h; out->Fps = g->fps;
    if (count) *count = 1;
    return 1;
}

static int sint_read(MediaSource* s, GwPacket* pk)
{
    Sintetica* g = (Sintetica*)s->Ctx;
    int y, x, cw = (g->w + 1) / 2, ch = (g->h + 1) / 2;
    if (g->i >= g->total) return 0;
    for (y = 0; y < g->h; y++)                          // faixas que descem, com textura para o encoder ter trabalho
        for (x = 0; x < g->w; x++) g->buf[(size_t)y * g->w + x] = (unsigned char)((y + g->i * 5) ^ (x * 3));
    memset(g->buf + (size_t)g->w * g->h, 128, (size_t)cw * ch * 2);
    memset(pk, 0, sizeof(*pk));
    pk->Stream = 0; pk->Data = g->buf; pk->Size = g->w * g->h + cw * ch * 2;
    pk->Pts = pk->Dts = (mtime_us)g->i * 1000000 / g->fps; pk->Dur = 1000000 / g->fps; pk->KeyFrame = 1;
    g->i++;
    return 1;
}

static int  sint_live(MediaSource* s) { (void)s; return 0; }
static void sint_close(MediaSource* s) { Sintetica* g = (Sintetica*)s->Ctx; free(g->buf); free(g); }

MediaSource* fonte_sintetica(int w, int h, int fps, int quadros)
{
    Sintetica* g = (Sintetica*)calloc(1, sizeof(Sintetica));
    if (!g) return 0;
    g->w = w; g->h = h; g->fps = fps > 0 ? fps : 24; g->total = quadros;
    g->buf = (unsigned char*)malloc((size_t)w * h * 2);
    if (!g->buf) { free(g); return 0; }
    g->src.Ctx = g; g->src.Info = sint_info; g->src.Read = sint_read; g->src.IsLive = sint_live; g->src.Close = sint_close;
    return &g->src;
}

// ---- com audio AAC --------------------------------------------------------------------------

void fonte_sintetica_pcm(int16_t* pcm, long long inicio, int n)
{
    const double PI_ = 3.14159265358979323846, P = 2.0 * FONTE_SINT_TAXA;   // periodo de 2 s
    for (int i = 0; i < n; i++)
    {
        // fase de uma varredura linear f(t) = f0 + (f1 - f0) t / T, integrada desde o comeco do periodo
        double t = fmod((double)(inicio + i), P) / FONTE_SINT_TAXA, T = 2.0;
        double fe = 2.0 * PI_ * (200.0 * t + 3800.0 * t * t / (2.0 * T));
        double fd = 2.0 * PI_ * (4000.0 * t - 3800.0 * t * t / (2.0 * T));
        pcm[2 * i] = (int16_t)(12000.0 * sin(fe)); pcm[2 * i + 1] = (int16_t)(12000.0 * sin(fd));
    }
}

typedef struct { uint8_t* d; int n; mtime_us pts; } PacoteAac;

typedef struct
{
    Sintetica  v;                      // o video (o MediaSource e o do video, com Info/Read trocados)
    PacoteAac* a; int na, ia;
    uint8_t    asc[64]; int asc_len;
}
SinteticaAac;

static int sinta_info(MediaSource* s, MediaStreamInfo* out, int max, int* count)
{
    SinteticaAac* g = (SinteticaAac*)s->Ctx;
    if (max < 2) { if (count) *count = 0; return 0; }
    sint_info(s, out, 1, 0);
    memset(&out[1], 0, sizeof(out[1]));
    out[1].Type = MSTREAM_AUDIO; out[1].Raw = 0; out[1].Codec = MEDIA_CODEC_AAC;
    out[1].SampleRate = FONTE_SINT_TAXA; out[1].Channels = 2; out[1].Extra = g->asc; out[1].ExtraLen = g->asc_len;
    if (count) *count = 2;
    return 2;
}

static int sinta_read(MediaSource* s, GwPacket* pk)
{
    SinteticaAac* g = (SinteticaAac*)s->Ctx;
    mtime_us tv = g->v.i < g->v.total ? (mtime_us)g->v.i * 1000000 / g->v.fps : -1;
    if (g->ia < g->na && (tv < 0 || g->a[g->ia].pts < tv))   // em ordem de tempo; empate = video
    {
        PacoteAac* p = &g->a[g->ia++];
        memset(pk, 0, sizeof(*pk));
        pk->Stream = 1; pk->Data = p->d; pk->Size = p->n; pk->Pts = pk->Dts = p->pts;
        pk->Dur = (mtime_us)1024 * 1000000 / FONTE_SINT_TAXA; pk->KeyFrame = 1;
        return 1;
    }
    return sint_read(s, pk);
}

static void sinta_close(MediaSource* s)
{
    SinteticaAac* g = (SinteticaAac*)s->Ctx;
    for (int i = 0; i < g->na; i++) free(g->a[i].d);
    free(g->a); free(g->v.buf); free(g);
}

MediaSource* fonte_sintetica_aac(int w, int h, int fps, int quadros, int aac_bps)
{
    MediaEncoderParams ep; MediaEncoder* e; MediaPacket p; MediaFrame f;
    SinteticaAac* g = (SinteticaAac*)calloc(1, sizeof(SinteticaAac));
    if (!g) return 0;
    g->v.w = w; g->v.h = h; g->v.fps = fps > 0 ? fps : 24; g->v.total = quadros;
    g->v.buf = (unsigned char*)malloc((size_t)w * h * 2);
    memset(&ep, 0, sizeof(ep)); ep.Codec = MEDIA_CODEC_AAC; ep.SampleRate = FONTE_SINT_TAXA; ep.Channels = 2; ep.BitrateBps = aac_bps; ep.AudioProfile = 2;
    e = g->v.buf ? media_encoder_open(&ep) : 0;
    if (!e || e->ExtraLen <= 0 || e->ExtraLen > 64) { if (e) e->Close(e); free(g->v.buf); free(g); return 0; }
    memcpy(g->asc, e->Extra, (size_t)e->ExtraLen); g->asc_len = e->ExtraLen;

    // o audio cobre o video inteiro: amostras = duracao do video
    long long total = (long long)quadros * FONTE_SINT_TAXA / g->v.fps, i;
    int16_t* pcm = (int16_t*)malloc(sizeof(int16_t) * 2 * 1024);
    int cap = (int)(total / 1024) + 16;
    g->a = (PacoteAac*)calloc((size_t)cap, sizeof(PacoteAac));
    for (i = 0; pcm && g->a; i += 1024)   // ate esvaziar o encoder (n = 0), mesmo com total que nao e multiplo de 1024
    {
        int n = total - i <= 0 ? 0 : (total - i < 1024 ? (int)(total - i) : 1024);
        if (n > 0)
        {
            fonte_sintetica_pcm(pcm, i, n);
            memset(&f, 0, sizeof(f)); f.Kind = MEDIA_KIND_AUDIO; f.SampleRate = FONTE_SINT_TAXA; f.Channels = 2; f.Pcm = pcm; f.PcmSamples = n;
            e->SendFrame(e, &f);
        }
        else e->SendFrame(e, 0);
        while (e->ReceivePacket(e, &p) == 1)
        {
            if (p.Pts < 0 || g->na >= cap) continue;   // pre-rolo do encoder: a faixa comeca em zero
            g->a[g->na].d = (uint8_t*)malloc((size_t)p.Size); memcpy(g->a[g->na].d, p.Data, (size_t)p.Size);
            g->a[g->na].n = p.Size; g->a[g->na].pts = (mtime_us)(p.Pts * 1000000 / FONTE_SINT_TAXA); g->na++;
        }
        if (n <= 0) break;
    }
    free(pcm); e->Close(e);
    g->v.src.Ctx = g; g->v.src.Info = sinta_info; g->v.src.Read = sinta_read; g->v.src.IsLive = sint_live; g->v.src.Close = sinta_close;
    return &g->v.src;
}
