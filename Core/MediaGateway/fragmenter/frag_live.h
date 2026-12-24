//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  frag_live: o AO VIVO de camera pela biblioteca de midia (pendencia 3.5, 16/11).
//
//  Antes o live_controller.c (servidor de teste) lia a sessao, abria a camera, montava o perfil e
//  chamava o nucleo (gateway_run) direto -- a excecao registrada na regra M6. Agora a orquestracao
//  mora aqui, como a do VOD mora no frag_process: o controller so traduz HTTP. Cada FragContext
//  tem a sua tabela de transmissoes (ate FRAG_LIVE_MAX), e o frag_context_destroy para as dele.
//
//  Uma transmissao: thread propria -> fonte de camera (no modo de ENTRADA da sessao) -> gateway em
//  GW_LIVE -> janela de segmentos em memoria (live_store). As leituras devolvem COPIAS, feitas sob
//  a trava, para o envio pelo socket acontecer sem segura-la.
//
//  Teste sem camera: frag_live_set_test_source troca a abertura da camera por outra fonte (a mesma
//  para todos os contextos). Testes: Live.* (unittests); Hardware.AoVivoCameraReal com camera.

#pragma once
#include "frag_session.h"
#include "media_source.h"
#include "live_store.h"

#define FRAG_LIVE_MAX        4      // transmissoes simultaneas por contexto
#define FRAG_LIVE_WINDOW     6      // segmentos vivos na janela (6 x 2 s = 12 s de retrocesso)
#define FRAG_LIVE_SEGMENT_MS 2000

typedef struct
{
    int       is_live;               // 1 = a thread da transmissao ainda roda
    int       width, height, qps; // da saida (a medida no init, quando ja existe)
    int       segment_count;            // segmentos na janela
    long long last_seq;           // -1 = nenhum ainda
    int       finished;             // a fonte acabou (playlist com ENDLIST)
    char      encoder[256];         // o que o gateway escolheu (GW_EV_TRACK_START)
    char      error[256];            // ultimo erro ("" = nenhum)
    char      notice[256];           // GW_EV_WARNING; "" again when the encoder (re)starts
}
FragLiveState;

// Abre a fonte no lugar da camera (teste). NULL volta para source_camera_open.
typedef MediaSource* (*FragLiveSource)(void* user, const CameraParams* cam);
void frag_live_set_test_source(FragLiveSource fn, void* user);

// ---- the work: camera -> gateway -> 'store' ----
// What it takes, with no pointers: it can cross to another process.
typedef struct
{
    char   Device[256];                     // "" = the first camera
    char   InFormat[32];                    // codec ("h264") or raw format ("nv12") of the camera
    int    InWidth, InHeight; double InFps;
    char   Codec[16];                       // of the output ("" = the camera's)
    int    Width, Height, Fps, BitrateBps;
}
FragLiveWork;

#define FRAG_LIVE_NO_CAMERA (-20)           // the camera did not open

// Runs until ctl->Stop or the end of the source, on the caller's thread. Returns what gateway_run did,
// or FRAG_LIVE_NO_CAMERA.
int frag_live_work_run(const FragLiveWork* w, LiveStore* store, const GwFeedback* fb, GwControl* ctl);

// Who does the work of the default context (NULL = frag_live_work_run, right here). Same contract; it
// may start the work over (live_store_restart). Set before the first transmission, cleared after the last.
typedef int (*FragLiveRunner)(void* user, const char* session_id, const FragLiveWork* w, LiveStore* store, const GwFeedback* fb, GwControl* ctl);
void frag_live_set_runner(FragLiveRunner fn, void* user);

// Comeca (ou recomeca, com a configuracao atual da sessao) a transmissao da sessao 'id', cuja
// entrada tem de ser uma camera. 1 = comecou (a camera abre na thread: falha dela aparece no
// estado); 0 = recusado, com o motivo em 'erro'. 'estado' (opcional) volta com a saida pedida.
int  frag_live_start_in(FragContext* ctx, const char* id, FragLiveState* state, char* error, int error_cap);
// Para e libera a janela. 1 = havia transmissao.
int  frag_live_stop_in(FragContext* ctx, const char* id);
void frag_live_stop_all_in(FragContext* ctx);
// 1 = ha transmissao (rodando ou terminada, ainda com a janela); 0 = nenhuma.
int  frag_live_state_in(FragContext* ctx, const char* id, FragLiveState* state);
// Playlist HLS da janela (tamanho escrito; 0 = nada ainda), o init e um segmento (copias do
// memory_pool que o chamador libera com memop_free_raw; 1 = ok, 0 = nao ha ou saiu da janela).
int  frag_live_playlist_in(FragContext* ctx, const char* id, char* out, int out_size);
int  frag_live_init_in(FragContext* ctx, const char* id, uint8_t** out, int* size);
int  frag_live_segment_in(FragContext* ctx, const char* id, long long seq, uint8_t** out, int* size);
// The init of a part of the playlist: 0 = "init.mp4", n = "init-<n>.mp4" (after the work started over).
int  frag_live_init_part_in(FragContext* ctx, const char* id, int part, uint8_t** out, int* size);

// O mesmo no contexto padrao.
int  frag_live_start(const char* id, FragLiveState* state, char* error, int error_cap);
int  frag_live_stop(const char* id);
void frag_live_stop_all(void);
int  frag_live_state(const char* id, FragLiveState* state);
int  frag_live_playlist(const char* id, char* out, int out_size);
int  frag_live_init(const char* id, uint8_t** out, int* size);
int  frag_live_segment(const char* id, long long seq, uint8_t** out, int* size);
int  frag_live_init_part(const char* id, int part, uint8_t** out, int* size);
