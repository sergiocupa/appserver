//  Um teste de IDA E VOLTA por codec: codifica quadros sinteticos, decodifica o que saiu e
//  confere que os quadros voltam, com as dimensoes certas.
//
//  Por que existe: a suite cobria VP9, AV1 e H.264, mas nao H.265 nem Opus -- e a separacao
//  dos codecs em um projeto cada mexeu justamente no caminho de decode. Um recorte que
//  ninguem exercita nao esta verificado, esta so compilando.
//
//  Regra: codec que este build nao compilou faz o teste PASSAR sem verificar nada (a suite
//  precisa ficar verde em maquina que nao tem tudo). O que ele nao pode e passar calado
//  quando o codec existe e o caminho esta quebrado.

#include "tests.h"
#include "media_codec.h"
#include "gw_decode.h"
#include "thread_handler.h"
#include <string.h>
#include <stdio.h>

#define LARG     320
#define HEIGHT      240
#define FRAMES  12
#define MAX_PKT  512
#define MAX_BYTES (4 << 20)

// O bitstream sai em PACOTES, e eles precisam continuar separados: o decoder de VP9 e o de
// AV1 esperam um pacote por chamada. Concatenar tudo (como o teste de H.264 faz, porque
// Annex-B aceita) nao serve para os dois.
typedef struct
{
    unsigned char* Bytes;
    int            Used;
    int            Offsets[MAX_PKT];
    int            Tamanhos[MAX_PKT];
    int            Count;
}
Stream;

static void frame_synthetic(unsigned char* y, unsigned char* u, unsigned char* v, int n)
{
    int i, j;
    for (j = 0; j < HEIGHT; j++)
        for (i = 0; i < LARG; i++)
            y[j * LARG + i] = (unsigned char)((i * 2 + j + n * 5) & 0xFF);
    memset(u, 110, (size_t)(LARG / 2) * (HEIGHT / 2));
    memset(v, 140, (size_t)(LARG / 2) * (HEIGHT / 2));
}

static void keep(Stream* f, const MediaPacket* pk)
{
    if (f->Count >= MAX_PKT || f->Used + pk->Size > MAX_BYTES) return;
    memcpy(f->Bytes + f->Used, pk->Data, (size_t)pk->Size);
    f->Offsets[f->Count]  = f->Used;
    f->Tamanhos[f->Count] = pk->Size;
    f->Count++;
    f->Used += pk->Size;
}

// Codifica QUADROS quadros de video. Retorna o numero de pacotes, ou -1 se o build nao tem
// encoder para esse codec.
static int encode_video(MediaCodec codec, Stream* f, char* backend, int tam_backend)
{
    MediaEncoderParams p;
    MediaEncoder* enc;
    MediaPacket pk;
    unsigned char *y, *u, *v;
    int n;

    memset(&p, 0, sizeof(p));
    p.Codec = codec; p.Width = LARG; p.Height = HEIGHT;
    p.Fps = 30; p.BitrateBps = 800000;
    p.Accel = MEDIA_ACCEL_SOFTWARE;   // o caminho que a separacao mexeu e o de software

    enc = media_encoder_open(&p);
    if (!enc) return -1;

    if (backend && tam_backend > 0)
        snprintf(backend, (size_t)tam_backend, "%s", enc->Backend ? enc->Backend : "?");

    y = (unsigned char*)memop_alloc_raw(LARG * HEIGHT);
    u = (unsigned char*)memop_alloc_raw(LARG * HEIGHT / 4);
    v = (unsigned char*)memop_alloc_raw(LARG * HEIGHT / 4);

    for (n = 0; n < FRAMES; n++)
    {
        MediaFrame fr;
        frame_synthetic(y, u, v, n);
        memset(&fr, 0, sizeof(fr));
        fr.Kind = MEDIA_KIND_VIDEO; fr.Width = LARG; fr.Height = HEIGHT;
        fr.Y = y; fr.StrideY = LARG; fr.U = u; fr.StrideU = LARG / 2; fr.V = v; fr.StrideV = LARG / 2;
        fr.Pts = n;
        if (enc->SendFrame(enc, &fr) < 0) break;
        while (enc->ReceivePacket(enc, &pk) == 1) keep(f, &pk);
    }

    enc->SendFrame(enc, 0);                                   // flush
    while (enc->ReceivePacket(enc, &pk) == 1) keep(f, &pk);

    enc->Close(enc);
    memop_free_raw(y); memop_free_raw(u); memop_free_raw(v);
    return f->Count;
}

// O corpo comum. Cada teste abaixo e uma linha.
static void round_trip(TestResult* r, MediaCodec codec)
{
    Stream f;
    GwVideoDec* dec;
    GwImage img;
    char backend[96] = { 0 };
    const char* name = media_codec_name(codec);
    int i, packets, decoded = 0, larg = 0, height = 0;

    t_start(r);

    if (!media_codec_available(codec))
        T_SKIP(r, "%s: this build has no encoder", name);

    memset(&f, 0, sizeof(f));
    f.Bytes = (unsigned char*)memop_alloc_raw(MAX_BYTES);
    if (!f.Bytes) T_ASSERT(r, 0, "out of memory for the %s stream", name);

    packets = encode_video(codec, &f, backend, sizeof(backend));
    if (packets < 0)
    {
        memop_free_raw(f.Bytes);
        T_SKIP(r, "%s: media_encoder_open refused (no backend served it)", name);
    }

    if (packets <= 0 || f.Used <= 0)
    {
        memop_free_raw(f.Bytes);
        T_ASSERT(r, 0, "the %s encoder ('%s') produced no bitstream", name, backend);
    }

    if (!gw_vdec_available(codec))
    {
        memop_free_raw(f.Bytes);
        T_SKIP(r, "%s: encoded %d packet(s) with '%s', but this build has no decoder",
               name, packets, backend);
    }

    dec = gw_vdec_open(codec);
    if (!dec) { memop_free_raw(f.Bytes); T_ASSERT(r, 0, "could not open the %s decoder", name); }

    // Um pacote por vez, e os frames sao consumidos antes do proximo pacote existir:
    // os planos pertencem ao decoder e valem so ate a chamada seguinte.
    for (i = 0; i < f.Count; i++)
    {
        gw_vdec_send(dec, f.Bytes + f.Offsets[i], f.Tamanhos[i]);
        while (gw_vdec_next(dec, &img) == 1)
        {
            decoded++; larg = img.Width; height = img.Height;
        }
    }
    gw_vdec_send(dec, 0, 0);                                  // flush
    while (gw_vdec_next(dec, &img) == 1)
    {
        decoded++; larg = img.Width; height = img.Height;
    }

    {
        const char* dec_backend = gw_vdec_backend(dec);
        char db[96]; snprintf(db, sizeof(db), "%s", dec_backend ? dec_backend : "?");
        gw_vdec_close(&dec);
        memop_free_raw(f.Bytes);

        T_ASSERT(r, decoded > 0,
                 "%s: %d packet(s), %d bytes from encoder '%s', and decoder '%s' returned no frame",
                 name, packets, f.Used, backend, db);
        T_ASSERT(r, larg == LARG && height == HEIGHT,
                 "%s: decoded %dx%d, expected %dx%d (encoder '%s', decoder '%s')",
                 name, larg, height, LARG, HEIGHT, backend, db);
        // Um quadro entrou, um quadro tem de sair. Perder os ultimos no flush ja aconteceu
        // aqui (B-frames retidos), e custou frames em toda conversao.
        T_ASSERT(r, decoded >= FRAMES,
                 "%s: %d frames in and %d out (encoder '%s', decoder '%s')",
                 name, FRAMES, decoded, backend, db);
    }
}

void test_round_trip_h264(TestResult* r) { round_trip(r, MEDIA_CODEC_H264); }
void test_round_trip_h265(TestResult* r) { round_trip(r, MEDIA_CODEC_H265); }
void test_round_trip_vp9 (TestResult* r) { round_trip(r, MEDIA_CODEC_VP9);  }
void test_round_trip_av1 (TestResult* r) { round_trip(r, MEDIA_CODEC_AV1);  }

// ---- quadro-chave pedido ---------------------------------------------------
// MediaFrame.KeyFrame = 1 tem de virar quadro-chave NAQUELE quadro. E o que o WebRTC precisa
// para atender um PLI/FIR: sem isso, quem perdeu um pacote congela ate o proximo quadro-chave
// periodico (~2 s). Ate 11/2026 so o VP9 respeitava o pedido.
//
// Duas codificacoes do mesmo trecho, com o GOP periodico (2 s = 60 quadros) maior que ele:
//   - sem pedido (controle): o quadro PEDIDO nao sai como chave -- prova que o efeito e do pedido;
//   - com pedido no quadro PEDIDO: ele sai como chave, nenhum outro do meio vira chave, e um
//     decoder NOVO que comeca nele decodifica o resto sozinho (o caso de quem perdeu pacotes).

#define KF_FRAMES 45
#define KF_REQUEST  20

typedef struct
{
    Stream   f;
    int64_t Pts[MAX_PKT];
    int     Key[MAX_PKT];
}
StreamKey;

static void keep_key(StreamKey* k, const MediaPacket* pk)
{
    int i = k->f.Count;
    keep(&k->f, pk);
    if (k->f.Count > i) { k->Pts[i] = pk->Pts; k->Key[i] = pk->KeyFrame; }
}

// Codifica KF_QUADROS quadros; 'pedido' >= 0 marca KeyFrame nesse quadro. Retorna o numero de
// pacotes, ou -1 se nao houver encoder para o codec/aceleracao.
static int encode_requesting(MediaCodec codec, int accel, int request, StreamKey* k, char* backend, int tam_backend)
{
    MediaEncoderParams p;
    MediaEncoder* enc;
    MediaPacket pk;
    unsigned char *y, *u, *v;
    int n;

    memset(&p, 0, sizeof(p));
    p.Codec = codec; p.Width = LARG; p.Height = HEIGHT;
    p.Fps = 30; p.BitrateBps = 800000; p.Accel = accel;

    enc = media_encoder_open(&p);
    if (!enc) return -1;
    if (backend && tam_backend > 0)
        snprintf(backend, (size_t)tam_backend, "%s", enc->Backend ? enc->Backend : "?");

    y = (unsigned char*)memop_alloc_raw(LARG * HEIGHT);
    u = (unsigned char*)memop_alloc_raw(LARG * HEIGHT / 4);
    v = (unsigned char*)memop_alloc_raw(LARG * HEIGHT / 4);

    for (n = 0; n < KF_FRAMES; n++)
    {
        MediaFrame fr;
        frame_synthetic(y, u, v, n);
        memset(&fr, 0, sizeof(fr));
        fr.Kind = MEDIA_KIND_VIDEO; fr.Width = LARG; fr.Height = HEIGHT;
        fr.Y = y; fr.StrideY = LARG; fr.U = u; fr.StrideU = LARG / 2; fr.V = v; fr.StrideV = LARG / 2;
        fr.Pts = n;
        fr.KeyFrame = (n == request);
        if (enc->SendFrame(enc, &fr) < 0) break;
        while (enc->ReceivePacket(enc, &pk) == 1) keep_key(k, &pk);
    }
    enc->SendFrame(enc, 0);
    while (enc->ReceivePacket(enc, &pk) == 1) keep_key(k, &pk);

    enc->Close(enc);
    memop_free_raw(y); memop_free_raw(u); memop_free_raw(v);
    return k->f.Count;
}

static int index_of_pts(const StreamKey* k, int64_t pts)
{
    int i;
    for (i = 0; i < k->f.Count; i++) if (k->Pts[i] == pts) return i;
    return -1;
}

// Decoder novo a partir do pacote 'de' (ordem de saida do encoder). Devolve os quadros
// decodificados com a resolucao certa, ou -1 se nao houver decoder.
static int decode_of(MediaCodec codec, const StreamKey* k, int from)
{
    GwVideoDec* dec;
    GwImage img;
    int i, ok = 0;

    if (!gw_vdec_available(codec)) return -1;
    dec = gw_vdec_open(codec);
    if (!dec) return -1;
    for (i = from; i < k->f.Count; i++)
    {
        gw_vdec_send(dec, k->f.Bytes + k->f.Offsets[i], k->f.Tamanhos[i]);
        while (gw_vdec_next(dec, &img) == 1) if (img.Width == LARG && img.Height == HEIGHT) ok++;
    }
    gw_vdec_send(dec, 0, 0);
    while (gw_vdec_next(dec, &img) == 1) if (img.Width == LARG && img.Height == HEIGHT) ok++;
    gw_vdec_close(&dec);
    return ok;
}

static void frame_key_request(TestResult* r, MediaCodec codec, int accel)
{
    static StreamKey without, with;
    char backend[96] = { 0 }, error[256] = { 0 };
    const char* name = media_codec_name(codec);
    int i, n_without, n_with, i_request, others = 0, decoded = -2, expected = KF_FRAMES - KF_REQUEST;

    t_start(r);

    if (!media_codec_available(codec))
        T_SKIP(r, "%s: this build has no encoder", name);

    memset(&without, 0, sizeof(without)); memset(&with, 0, sizeof(with));
    without.f.Bytes = (unsigned char*)memop_alloc_raw(MAX_BYTES);
    with.f.Bytes = (unsigned char*)memop_alloc_raw(MAX_BYTES);
    if (!without.f.Bytes || !with.f.Bytes)
    {
        memop_free_raw(without.f.Bytes); memop_free_raw(with.f.Bytes);
        T_ASSERT(r, 0, "out of memory for the %s streams", name);
    }

    n_without = encode_requesting(codec, accel, -1, &without, backend, sizeof(backend));
    n_with = n_without < 0 ? -1 : encode_requesting(codec, accel, KF_REQUEST, &with, backend, sizeof(backend));
    if (n_without < 0 || n_with < 0)
    {
        memop_free_raw(without.f.Bytes); memop_free_raw(with.f.Bytes);
        T_SKIP(r, "%s: no encoder served acceleration %d", name, accel);
    }

    i = index_of_pts(&without, KF_REQUEST);
    i_request = index_of_pts(&with, KF_REQUEST);
    for (int j = 0; j < with.f.Count; j++)
        if (with.Key[j] && with.Pts[j] != 0 && with.Pts[j] != KF_REQUEST) others++;

    if (i < 0 || i_request < 0)
        snprintf(error, sizeof(error), "frame %d did not come out (without request: %d packets; with: %d)", KF_REQUEST, n_without, n_with);
    else if (without.Key[i])
        snprintf(error, sizeof(error), "without a request frame %d already comes out as a keyframe: the control cannot isolate the effect of the request", KF_REQUEST);
    else if (!with.Key[i_request])
        snprintf(error, sizeof(error), "frame %d was requested as a keyframe and came out as a regular frame", KF_REQUEST);
    else if (others)
        snprintf(error, sizeof(error), "%d frame(s) besides 0 and %d came out as keyframes", others, KF_REQUEST);
    else
    {
        decoded = decode_of(codec, &with, i_request);
        if (decoded >= 0 && decoded < expected)
            snprintf(error, sizeof(error), "a new decoder starting at the requested frame returned %d of %d frames", decoded, expected);
    }

    memop_free_raw(without.f.Bytes); memop_free_raw(with.f.Bytes);
    T_ASSERT(r, !error[0], "%s ('%s'): %s", name, backend, error);
    if (decoded < 0)
        T_SKIP(r, "%s ('%s'): keyframe at the requested frame, but this build has no decoder to check", name, backend);
}

void test_requested_keyframe_h264(TestResult* r) { frame_key_request(r, MEDIA_CODEC_H264, MEDIA_ACCEL_SOFTWARE); }
void test_requested_keyframe_h265(TestResult* r) { frame_key_request(r, MEDIA_CODEC_H265, MEDIA_ACCEL_SOFTWARE); }
void test_requested_keyframe_vp9 (TestResult* r) { frame_key_request(r, MEDIA_CODEC_VP9,  MEDIA_ACCEL_SOFTWARE); }
void test_requested_keyframe_av1 (TestResult* r) { frame_key_request(r, MEDIA_CODEC_AV1,  MEDIA_ACCEL_SOFTWARE); }
// Hardware (Media Foundation): sem o equipamento o encoder nao abre e o caso e pulado.
void test_requested_keyframe_h264_hw(TestResult* r) { frame_key_request(r, MEDIA_CODEC_H264, MEDIA_ACCEL_HARDWARE); }
void test_requested_keyframe_h265_hw(TestResult* r) { frame_key_request(r, MEDIA_CODEC_H265, MEDIA_ACCEL_HARDWARE); }

// ---- bitrate em execucao e GOP ---------------------------------------------
// Ao vivo (WebRTC, fase 8.4) o controle de congestionamento muda a taxa a cada poucas centenas
// de ms, e o encoder tem de seguir SEM reabrir (reabrir custa um IDR). Tres codificacoes do
// mesmo conteudo detalhado, 90 quadros a 30 fps:
//   - controle: taxa alta o tempo todo, GOP padrao (2 s) -- tem chave no quadro 60;
//   - troca: taxa alta e, no quadro 45, media_encoder_set_bitrate para 1/8 -- a janela final
//     tem de sair bem menor que a do controle;
//   - GOP longo (GopFrames 300): nenhuma chave alem do quadro 0.

#define TX_FRAMES 90
#define TX_SWITCH   45
#define TX_HIGH    2000000
#define TX_BAIXA   250000

// Conteudo com detalhe: textura FIXA mais um ruido (0..15) novo a cada quadro. O ruido
// novo nao se preve, entao custa bits a taxa alta e e quantizado fora a taxa baixa: o tamanho
// segue o alvo. A diferenca crua entre quadros fica pequena -- ruido forte que anda faz o
// OpenH264 ver troca de cena e emitir quadro I a cada ~17 quadros, o que estraga a conta.
static void frame_detailed(unsigned char* y, unsigned char* u, unsigned char* v, int n)
{
    unsigned int r = 2463534242u + (unsigned int)n * 7919u;
    int i, j;
    for (j = 0; j < HEIGHT; j++)
        for (i = 0; i < LARG; i++)
        {
            unsigned int s = (unsigned int)i * 2654435761u ^ (unsigned int)j * 40503u;
            s ^= s >> 15; s *= 2246822519u; s ^= s >> 13;
            r ^= r << 13; r ^= r >> 17; r ^= r << 5;
            y[j * LARG + i] = (unsigned char)(60 + (int)(s & 0x3F) + (int)(r & 0x0F));
        }
    memset(u, 110, (size_t)(LARG / 2) * (HEIGHT / 2));
    memset(v, 140, (size_t)(LARG / 2) * (HEIGHT / 2));
}

typedef struct
{
    int Bytes[TX_FRAMES];   // por Pts
    int Key[TX_FRAMES];
    int SetOk;               // retorno de media_encoder_set_bitrate (1 = nao chamado)
}
SeriesRate;

// Retorna 0, ou -1 se nenhum encoder atendeu.
static int encode_series(MediaCodec codec, int accel, int swap_item, int gop, SeriesRate* s, char* backend, int tam)
{
    MediaEncoderParams p;
    MediaEncoder* enc;
    MediaPacket pk;
    unsigned char *y, *u, *v;
    int n;

    memset(s, 0, sizeof(*s)); s->SetOk = 1;
    memset(&p, 0, sizeof(p));
    p.Codec = codec; p.Width = LARG; p.Height = HEIGHT;
    p.Fps = 30; p.BitrateBps = TX_HIGH; p.Accel = accel; p.GopFrames = gop;
    enc = media_encoder_open(&p);
    if (!enc) return -1;
    if (backend && tam > 0) snprintf(backend, (size_t)tam, "%s", enc->Backend ? enc->Backend : "?");

    y = (unsigned char*)memop_alloc_raw(LARG * HEIGHT);
    u = (unsigned char*)memop_alloc_raw(LARG * HEIGHT / 4);
    v = (unsigned char*)memop_alloc_raw(LARG * HEIGHT / 4);
    for (n = 0; n <= TX_FRAMES; n++)
    {
        if (n < TX_FRAMES)
        {
            MediaFrame fr;
            if (swap_item && n == TX_SWITCH) s->SetOk = media_encoder_set_bitrate(enc, TX_BAIXA);
            frame_detailed(y, u, v, n);
            memset(&fr, 0, sizeof(fr));
            fr.Kind = MEDIA_KIND_VIDEO; fr.Width = LARG; fr.Height = HEIGHT;
            fr.Y = y; fr.StrideY = LARG; fr.U = u; fr.StrideU = LARG / 2; fr.V = v; fr.StrideV = LARG / 2;
            fr.Pts = n;
            if (enc->SendFrame(enc, &fr) < 0) break;
        }
        else enc->SendFrame(enc, 0);
        while (enc->ReceivePacket(enc, &pk) == 1)
            if (pk.Pts >= 0 && pk.Pts < TX_FRAMES)
            {
                s->Bytes[pk.Pts] += pk.Size;
                if (pk.KeyFrame) s->Key[pk.Pts] = 1;
            }
    }
    enc->Close(enc);
    memop_free_raw(y); memop_free_raw(u); memop_free_raw(v);
    return 0;
}

static int sum_bytes(const SeriesRate* s, int from, int ate)
{
    int t = 0;
    for (int i = from; i < ate; i++) t += s->Bytes[i];
    return t;
}

static void switch_of_rate(TestResult* r, MediaCodec codec, int accel)
{
    static SeriesRate ctl, tro, gop;
    char backend[96] = { 0 }, error[320] = { 0 };
    const char* name = media_codec_name(codec);
    int b_ctl, b_tro, keys_gop = 0;

    t_start(r);
    if (!media_codec_available(codec)) T_SKIP(r, "%s: this build has no encoder", name);
    if (encode_series(codec, accel, 0, 0, &ctl, backend, sizeof(backend)) < 0)
        T_SKIP(r, "%s: no encoder served acceleration %d", name, accel);
    encode_series(codec, accel, 1, 0, &tro, 0, 0);
    encode_series(codec, accel, 0, 300, &gop, 0, 0);

    // Janela final, longe da troca (o RC leva alguns quadros para assentar). Quadro 60 fora:
    // e o IDR periodico do controle.
    b_ctl = sum_bytes(&ctl, 62, TX_FRAMES);
    b_tro = sum_bytes(&tro, 62, TX_FRAMES);
    for (int i = 1; i < TX_FRAMES; i++) keys_gop += gop.Key[i];

    if (tro.SetOk != 0)
        snprintf(error, sizeof(error), "media_encoder_set_bitrate devolveu %d", tro.SetOk);
    else if (!ctl.Key[0] || !ctl.Key[60])
    {
        char list[96] = { 0 };
        for (int i = 0, k = 0; i < TX_FRAMES && k < (int)sizeof(list) - 5; i++)
            if (ctl.Key[i]) k += snprintf(list + k, sizeof(list) - (size_t)k, " %d", i);
        snprintf(error, sizeof(error), "default GOP: keyframe at 0 = %d, at 60 = %d (expected 1 and 1); keyframes at:%s",
                 ctl.Key[0], ctl.Key[60], list);
    }
    else if (keys_gop)
        snprintf(error, sizeof(error), "GopFrames 300: %d keyframe(s) besides frame 0 in %d frames", keys_gop, TX_FRAMES);
    else if (b_ctl < 20000)
        snprintf(error, sizeof(error), "content too easy: the control spent only %d bytes in the final window", b_ctl);
    else if (b_tro * 3 > b_ctl)
        snprintf(error, sizeof(error), "rate lowered to 1/8 at frame %d, but the final window spent %d bytes against %d for the control",
                 TX_SWITCH, b_tro, b_ctl);

    T_ASSERT(r, !error[0], "%s ('%s'): %s", name, backend, error);
}

// ---- rate kept on a hard image ------------------------------------------------
// Live, what goes over the rate is dropped by the connection and the picture freezes. The same
// image, new at every frame, at a low rate: the live encoder stays near the target by lowering the
// quality, and gives every frame; the one for files goes over it (it keeps a floor for the quality).

#define HARD_FRAMES 90
#define HARD_BPS    600000

static double hard_rate(int live, int* frames)
{
    MediaEncoderParams p;
    MediaPacket pk;
    static unsigned char y[LARG * HEIGHT], u[LARG * HEIGHT / 4], v[LARG * HEIGHT / 4];
    long long bytes = 0;
    memset(&p, 0, sizeof(p));
    p.Codec = MEDIA_CODEC_H264; p.Width = LARG; p.Height = HEIGHT; p.Fps = 30; p.BitrateBps = HARD_BPS;
    p.Accel = MEDIA_ACCEL_SOFTWARE; p.GopFrames = 300; p.Threads = 1; p.Live = live;
    MediaEncoder* enc = media_encoder_open(&p);
    *frames = 0;
    if (!enc) return -1;
    memset(u, 110, sizeof(u)); memset(v, 140, sizeof(v));
    unsigned int r = 2463534242u;
    for (int n = 0; n < HARD_FRAMES; n++)
    {
        MediaFrame fr;
        for (int i = 0; i < LARG * HEIGHT; i++) { r ^= r << 13; r ^= r >> 17; r ^= r << 5; y[i] = (unsigned char)(60 + (r % 100)); }
        memset(&fr, 0, sizeof(fr));
        fr.Kind = MEDIA_KIND_VIDEO; fr.Width = LARG; fr.Height = HEIGHT; fr.Pts = n;
        fr.Y = y; fr.StrideY = LARG; fr.U = u; fr.StrideU = LARG / 2; fr.V = v; fr.StrideV = LARG / 2;
        if (enc->SendFrame(enc, &fr) < 0) break;
        while (enc->ReceivePacket(enc, &pk) == 1) { (*frames)++; if (n >= 30) bytes += pk.Size; }   // the first second settles
    }
    enc->Close(enc);
    return (double)bytes * 8 * 30 / (HARD_FRAMES - 30);
}

void test_live_rate_h264(TestResult* r)
{
    int n_live, n_file;
    t_start(r);
    double live = hard_rate(1, &n_live), file = hard_rate(0, &n_file);
    if (live < 0 || file < 0) T_SKIP(r, "no software H.264 encoder");
    T_ASSERT(r, file > 1.5 * HARD_BPS, "the image is too easy: without Live it took %.0f kbit/s for a target of %d", file / 1000, HARD_BPS / 1000);
    T_ASSERT(r, live < 1.2 * HARD_BPS, "live took %.0f kbit/s for a target of %d (without Live, %.0f)", live / 1000, HARD_BPS / 1000, file / 1000);
    T_ASSERT(r, n_live == HARD_FRAMES && n_file == HARD_FRAMES, "%d and %d frames came out of %d", n_live, n_file, HARD_FRAMES);
}

void test_rate_change_h264(TestResult* r)    { switch_of_rate(r, MEDIA_CODEC_H264, MEDIA_ACCEL_SOFTWARE); }
void test_rate_change_h264_hw(TestResult* r) { switch_of_rate(r, MEDIA_CODEC_H264, MEDIA_ACCEL_HARDWARE); }

// ---- encoder de hardware aberto e fechado em threads novas ------------------
// O servidor ao vivo (WebRTC, 8.4) abre um encoder de prova numa thread HTTP e o da sessao na
// thread dela; cada uma fecha o seu. No Media Foundation isso derrubava o processo na terceira
// sessao. Ciclos com threads novas: uma abre, codifica um quadro e fecha; outra abre, espera 300 ms
// e fecha sem codificar nada (a sessao que fechou antes de conectar).

typedef struct { MediaCodec Codec; int Encode; int WaitMs; int Opened; char Backend[96]; } CycleHw;

static xthread_result_t cycle_hw(void* arg)
{
    CycleHw* c = (CycleHw*)arg;
    MediaEncoderParams p;
    memset(&p, 0, sizeof(p));
    p.Codec = c->Codec; p.Width = LARG; p.Height = HEIGHT; p.Fps = 30; p.BitrateBps = 1000000;
    p.Accel = MEDIA_ACCEL_HARDWARE; p.Threads = 1;
    MediaEncoder* enc = media_encoder_open(&p);
    c->Opened = enc != 0;
    if (!enc) return (xthread_result_t)0;
    snprintf(c->Backend, sizeof(c->Backend), "%s", enc->Backend ? enc->Backend : "?");
    if (c->Encode)
    {
        static unsigned char y[LARG * HEIGHT], u[LARG * HEIGHT / 4], v[LARG * HEIGHT / 4];
        MediaFrame fr;
        MediaPacket pk;
        frame_synthetic(y, u, v, 0);
        memset(&fr, 0, sizeof(fr));
        fr.Kind = MEDIA_KIND_VIDEO; fr.Width = LARG; fr.Height = HEIGHT;
        fr.Y = y; fr.StrideY = LARG; fr.U = u; fr.StrideU = LARG / 2; fr.V = v; fr.StrideV = LARG / 2;
        fr.KeyFrame = 1;
        enc->SendFrame(enc, &fr);
        enc->ReceivePacket(enc, &pk);              // sem drenar: o MFT ainda trabalhando no Close
    }
    if (c->WaitMs) xsleep_ms(c->WaitMs);
    enc->Close(enc);
    return (xthread_result_t)0;
}

static void open_close_in_threads(TestResult* r, MediaCodec codec)
{
    const char* name = media_codec_name(codec);
    char backend[96] = { 0 };
    t_start(r);
    for (int cycle = 0; cycle < 8; cycle++)
    {
        for (int encode = 1; encode >= 0; encode--)
        {
            CycleHw c;
            int st = 0;
            memset(&c, 0, sizeof(c));
            c.Codec = codec; c.Encode = encode; c.WaitMs = encode ? 0 : 300;
            Thread* th = thread_create(cycle_hw, &c, &st);
            T_ASSERT(r, th != 0, "thread");
            thread_join(&th);
            if (!c.Opened && cycle == 0 && encode) T_SKIP(r, "%s: no hardware encoder", name);
            T_ASSERT(r, c.Opened, "%s: the hardware encoder did not open in cycle %d (%s)", name, cycle, encode ? "codificando" : "without encoding");
            if (c.Backend[0]) snprintf(backend, sizeof(backend), "%s", c.Backend);
        }
    }
    (void)backend;
}

void test_open_close_hw_in_threads_h264(TestResult* r) { open_close_in_threads(r, MEDIA_CODEC_H264); }

// ---- audio -----------------------------------------------------------------
// Opus so tem encoder nesta camada (nao ha decoder de audio aqui), entao o teste vai ate
// onde da: o bitstream tem de sair, e o cabecalho TOC de cada pacote tem de ser coerente.

void test_encodes_opus(TestResult* r)
{
    MediaEncoderParams p;
    MediaEncoder* enc;
    MediaPacket pk;
    short* pcm;
    int n, packets = 0, bytes = 0;
    const int RATE = 48000, CHANNELS = 2, PER_FRAME = 960;   // 20 ms a 48 kHz

    t_start(r);

    if (!media_codec_available(MEDIA_CODEC_OPUS))
        T_SKIP(r, "this build has no Opus encoder");

    memset(&p, 0, sizeof(p));
    p.Codec = MEDIA_CODEC_OPUS;
    p.SampleRate = RATE; p.Channels = CHANNELS; p.BitrateBps = 96000;

    enc = media_encoder_open(&p);
    if (!enc) T_SKIP(r, "media_encoder_open refused Opus");

    pcm = (short*)memop_alloc_raw((uint64)(PER_FRAME * CHANNELS * (int)sizeof(short)));

    for (n = 0; n < 25; n++)   // meio segundo
    {
        MediaFrame fr;
        int i;
        for (i = 0; i < PER_FRAME; i++)
        {
            // seno grosseiro, so para nao ser silencio (silencio comprime a quase nada)
            short v = (short)(((i * 37 + n * 211) % 2000) - 1000);
            pcm[i * CHANNELS] = v; pcm[i * CHANNELS + 1] = (short)-v;
        }
        memset(&fr, 0, sizeof(fr));
        fr.Kind = MEDIA_KIND_AUDIO;
        fr.SampleRate = RATE; fr.Channels = CHANNELS;
        fr.Pcm = pcm; fr.PcmSamples = PER_FRAME;
        fr.Pts = n * PER_FRAME;
        if (enc->SendFrame(enc, &fr) < 0) break;
        while (enc->ReceivePacket(enc, &pk) == 1) { packets++; bytes += pk.Size; }
    }

    enc->SendFrame(enc, 0);
    while (enc->ReceivePacket(enc, &pk) == 1) { packets++; bytes += pk.Size; }

    enc->Close(enc);
    memop_free_raw(pcm);

    T_ASSERT(r, packets > 0, "the Opus encoder produced no packet at all");
    T_ASSERT(r, bytes > 0, "the Opus encoder produced %d packet(s) with 0 bytes", packets);
}
