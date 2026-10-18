//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  frag_process: orquestracao do PROCESSAMENTO do video de uma sessao.
//
//  Decide o que fazer com a fonte (escada de resolucoes, perfil de saida, o que fazer com
//  arquivo cortado), chama o nucleo do gateway (media/processo) e registra o resultado na sessao.
//  E a porta por onde se pede um processamento de ARQUIVO com sessao: quem chama (um
//  servidor, um programa de linha de comando, um teste) nao monta MediaProfile, nao abre
//  fonte e nao chama gateway_run.
//
//  Onde fica: MediaGateway/fragmenter, a parte de ORQUESTRACAO do projeto (ja foi um
//  projeto a parte, o MediaFragmenter). O MediaGateway atende sozinho, sem servidor:
//    - precisa fragmentar um arquivo, com sessao, cancelamento e resultado gravado: por aqui;
//    - nao ha fragmentacao a orquestrar (ex.: camera para ao vivo): direto no nucleo,
//      media/processo/sync_gateway.h (gateway_run).
//  Conhece media/ (abaixo); nao conhece HTTP, rota nem SSE. O que quem chama precisa saber
//  durante a execucao chega pelos eventos (FragEventFn).
//
//  Estava espalhado pelo video_controller.c (antes hls_controller.c) do servidor de teste, junto com as rotas: nao dava
//  para testar sem subir o servidor, e outro servidor teria de copiar tudo.

#pragma once

#include "frag_session.h"   // sessoes + tipos do gateway (GwEvent, GwCutMode)

// ---- escada de resolucoes --------------------------------------------------------------

#define FRAG_MAX_TRACKS          9   // 2160p, 1440p, 1080p, 720p, 480p, 360p, 240p, 144p e a original da fonte
#define FRAG_HLS_SEGMENT_SECONDS 5   // alvo do HLS; o DASH em WebM e o arquivo unico usam 2 s

typedef struct
{
    int         Width, Height;
    int         Bandwidth;   // bps
    const char* Name;        // "1080p", ... ou "source" quando a fonte e menor que a menor pista
}
FragTrack;

// Escada para a fonte (RELEASE.html, item 2.2.2, decidido pelo dono do projeto em 2026-10-14):
//  - resolucoes padrao que cabem na fonte, da maior para a menor (ninguem amplia): 2160p, 1440p,
//    1080p, 720p, 480p, 360p, 240p e 144p, contadas pelo lado MENOR (1080x1920 em pe e 1080p);
//  - fonte de lado menor que nao e padrao (entre 144 e 2160): a resolucao original entra no
//    topo, com o nome "original";
//  - bitrate da tabela do H.264 vezes o fator do codec de saida (VP9 e AV1: 65%);
//  - teto no bitrate de video da fonte, convertido para o codec de saida (recodificar acima dele
//    so gasta encoder e disco); 0 = sem teto;
//  - cada pista pede no maximo 85% da banda da de cima (com o teto, a escada desce em degraus de
//    15% em vez de repetir a banda da fonte);
//  - a padrao logo abaixo da original e quase do tamanho dela (lado > 85% do da original) nao entra.
// Fonte menor que a menor pista vira uma pista so, "source", na propria resolucao (par).
// Devolve quantas preencheu.
int frag_ladder_fonte(int source_width, int source_height, int source_video_bps, MediaCodec source_codec,
                      MediaCodec saida, FragTrack* out, int max);

// A mesma escada, sem teto e em H.264 (o que o plano mostra antes de saber a fonte).
int frag_ladder(int source_width, int source_height, FragTrack* out, int max);

// Escada de AUDIO do HLS e do DASH (RELEASE.html, item 2.2.3, decidido pelo dono do projeto em
// 2026-10-14; ver gw_audio.h): AAC-LC a 128 kbps nas pistas de lado menor acima de 240 e HE-AAC a
// 64 kbps nas de 240p e 144p. O AAC da fonte que cabe na faixa e copiado. A decisao fala em
// "480p para cima" e "240p e 144p"; a 360p, que ficou de fora, vai com a de 128 kbps.
#define FRAG_AUDIO_BPS         128000
#define FRAG_AUDIO_BAIXO_BPS    64000
#define FRAG_AUDIO_BAIXO_LADO     240

// ---- configuracao do processo ------------------------------------------------------------

// O que fazer com arquivo cortado quando a sessao nao escolheu: "recode" (padrao), "smart",
// "copy" ou "showall" (ver GwCutMode). 1 = aceito; 0 = texto desconhecido, nada muda.
int frag_set_default_cut_mode(const char* modo);

// Prefixo com que o servidor publica a pasta das sessoes (padrao "/hls"). E com ele que as
// URLs gravadas na sessao e entregues nos eventos sao montadas: <prefixo>/<sessao>/<arquivo>.
void        frag_set_public_prefix(const char* prefixo);
const char* frag_public_prefix(void);

// ---- plano: o que a fonte e, e o que vai ser gerado ---------------------------------------

typedef struct
{
    int       Width, Height;
    double    Duration, Fps;
    char      VideoCodec[16];
    int       VideoBitrate;                   // bits/s medio do video da fonte (teto da escada)
    char      AudioCodec[16];                 // "aac", ou o formato que o preparo nao converte (sai sem audio)
    int       AudioChannels, AudioSampleRate;
    int       AudioBitrate;                   // bits/s medio do audio da fonte (decide a copia)
    // Arquivo cortado sem recodificar: quanto do comeco a lista de edicao esconde.
    double    HiddenSeconds;
    int       HiddenFrames;
    int       SegmentSeconds;                 // alvo do HLS
    FragTrack Tracks[FRAG_MAX_TRACKS];
    int       TrackCount;
}
FragPlan;

// Le a fonte (MP4) e monta o plano. 1 = ok; 0 = arquivo ilegivel ou sem video valido.
int frag_plan(const char* source_path, FragPlan* out);

// ---- execucao -----------------------------------------------------------------------------

typedef enum { FRAG_OUT_FILE = 0, FRAG_OUT_HLS = 1, FRAG_OUT_DASH = 2 } FragOutput;

// Contexto de uma execucao, entregue junto de cada evento. Os ponteiros valem so durante a
// chamada do evento.
typedef struct
{
    const char* SessionId;
    FragOutput  Output;
    const char* Codec;       // DASH: "vp9" ou "av1"; arquivo unico: o codec pedido; HLS: ""
    const char* Ext;         // arquivo unico: "mp4"; senao ""
    double      Duration;    // segundos da fonte (HLS e DASH)
    int         SegmentMs;   // alvo do segmento (HLS e DASH)
    // Preenchidos no GW_EV_DONE (antes dele: 0 / ""):
    double      Elapsed;     // segundos desde o GW_EV_START
    const char* Url;         // URL publica do manifesto (ou do arquivo)
    const char* DashUrl;     // HLS: URL do master.mpd sobre os mesmos segmentos; "" se nao ha
}
FragRun;

typedef void (*FragEventFn)(void* user, const FragRun* run, const GwEvent* ev);

// Processa a fonte da sessao (<pasta da sessao>/source.mp4). BLOQUEIA ate terminar: quem
// chama decide em que thread roda. Uma execucao por sessao de cada vez; a segunda e recusada
// com GW_EV_ERROR. O cancelamento e o da sessao (frag_session_cancel).
//
// No GW_EV_DONE o resultado ja esta gravado na sessao (protocolo, URL, formatos) quando o
// evento chega a 'fn'. Erro e cancelamento chegam por GW_EV_ERROR / GW_EV_CANCELLED.
//
// Retorno: 0 = saida publicada e metadados confirmados; < 0 = falha (motivo por evento).
// -13 = metadados finais nao confirmados; arquivos completos sao preservados para recuperacao.
#define FRAG_ERR_PERSISTENCE (-13)
int frag_process_hls (const char* session_id, FragEventFn fn, void* user);
int frag_process_dash(const char* session_id, int av1, FragEventFn fn, void* user);
// codec: "h264", "h265", "vp9" ou "av1" (minusculas).
int frag_process_file(const char* session_id, const char* codec, FragEventFn fn, void* user);
