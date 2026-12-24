//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  frag_recording: grava quadros CODIFICADOS que chegam de fora (ex.: a camera do navegador pelo
//  WebRTC, fase 8.5), sem recodificar, num MP4 de arquivo unico ou num HLS (fMP4).
//
//  Quem chama entrega cada quadro como chegou: H.264 em Annex-B, com o timestamp RTP (relogio
//  de 90 kHz, o do video no RTP) e se e quadro-chave. Daqui para baixo e o MediaGateway: a
//  resolucao vem do SPS do primeiro quadro-chave (lido, sem abrir decoder: o quadro chega na
//  thread de rede), o avcC do SPS/PPS que vem nele, e a escrita pelo media_sink (sink_mp4 ou
//  sink_hls). Quadro-chave sem SPS legivel conta como antes da chave (espera o proximo).
//
//  Linha do tempo: o primeiro quadro-chave e o zero; o timestamp RTP e desdobrado (passa de 2^32
//  a cada ~13 h). Antes do primeiro quadro-chave nada e gravado (nao se decodifica). Quadro com
//  timestamp que nao anda (repetido ou fora de ordem) e descartado e contado: o MP4 nao aceita
//  tempo voltando. Lacuna (quadros perdidos que o receptor nao recuperou) fica como lacuna: o
//  receptor da WebRtc so volta a entregar a partir de um quadro-chave, entao o que se grava
//  continua decodificavel.
//
//  HLS: o segmento fecha num quadro-chave, quando o segmento corrente ja tem segmento_ms.
//  O navegador nao manda quadro-chave sozinho (so quando pedido): frag_recording_wants_key diz
//  quando pedir (PLI) para o proximo corte cair no tempo.
//
//  Parametros que mudam no meio (SPS/PPS diferente num quadro-chave, por exemplo o navegador
//  baixando a resolucao): o MP4 de arquivo unico (entrada 'avc1') e o HLS daqui levam um so
//  avcC, entao a gravacao PARA nesse quadro, guarda o que ja tinha (arquivo valido) e conta
//  (parou_por_parametros). Quem manda deve pedir resolucao fixa (no Chrome,
//  degradationPreference "maintain-resolution").
//
//  Publicacao: so no fim (frag_recording_close). MP4: grava em <pasta>/output.mp4 e, fechado
//  certo, troca o nome para <pasta>/source.mp4 -- o nome que a biblioteca de videos le, entao o
//  gravado ja e um video da biblioteca. HLS: <pasta>/hls/ (master.m3u8 so no fim, pelo sink).
//  Gravacao que falhou (disco) ou sem nenhum quadro-chave nao publica nada e apaga a pasta (que
//  e dela: frag_recording_open recusa pasta que ja existe).
//
//  Audio (fase 8.6): com 'audio_opus' > 0, a gravacao tem uma faixa AAC (o MP4 e o HLS daqui levam
//  AAC). Cada pacote Opus que chega (frag_recording_audio) e decodificado e codificado em AAC-LC a
//  128 kbit/s, 48 kHz. O tempo do audio vem do instante de captura (o NTP do SR de quem manda, que o
//  WebRTC da para cada quadro): frag_recording_clock diz o instante de captura de um quadro de video,
//  e daquele quadro sai a referencia entre a linha do tempo do video e o relogio de captura; o audio
//  cai na mesma linha. O tempo de cada pacote de audio sai do timestamp RTP dele (48 kHz) ancorado no
//  primeiro pacote que chegou com o instante de captura: o que chega antes disso (o primeiro SR do
//  navegador vem uns segundos depois do comeco) espera numa fila e entra no lugar certo quando a
//  ancora e a referencia do video existem -- antes era descartado, e a gravacao comecava muda.
//  Audio antes do zero do video e descartado e contado. Lacuna (pacote perdido) vira silencio do
//  mesmo tamanho, e pacote atrasado que ja ficou para tras e descartado: a linha do tempo do audio
//  nao anda nem volta por perda.
//
//  Threads: uma gravacao e usada por uma thread de cada vez (quem chama serializa).

#pragma once

#include "gw_types.h"   // MediaCodec, mtime_us
#include <stdint.h>

typedef enum { FRAG_RECORD_MP4 = 0, FRAG_RECORD_HLS = 1 } FragRecordFormat;

typedef struct
{
    const char*      folder;         // pasta da gravacao (criada se nao existir)
    FragRecordFormat format;
    MediaCodec       codec;         // so MEDIA_CODEC_H264 por enquanto
    int              segment_ms;   // HLS: duracao alvo do segmento (0 = 2000)
    int              rate_bps;      // HLS: BANDWIDTH declarado no master (0 = 2 Mbit/s)
    int              audio_opus;    // 8.6: canais do Opus que chega (1 ou 2; 0 = sem audio)
} FragRecordingConfig;

typedef struct
{
    long long received;            // quadros entregues a frag_recording_frame
    long long recorded;             // escritos no sink
    long long before_key;       // descartados antes do primeiro quadro-chave
    long long out_of_order;        // descartados: timestamp que nao anda
    long long after_stop;      // descartados: a gravacao ja tinha parado
    long long key_count;               // quadros-chave gravados
    long long segment_count;            // HLS: cortes feitos (o ultimo segmento nao conta)
    long long bytes;                // bytes de quadro gravados
    long long write_max_us;       // maior tempo de uma chamada (o sink; disco)
    int       width, height;      // do primeiro quadro-chave (0 = ainda nao)
    double    qps;                  // estimado dos dois primeiros quadros
    int       stopped_by_params; // 1 = SPS/PPS mudou no meio: parou ali
    int       failed;               // 1 = erro (resolucao, sink, disco): nada e publicado
    mtime_us  duration_us;           // do primeiro ao ultimo quadro gravado
    // audio (8.6)
    long long audio_received;      // pacotes Opus entregues
    long long audio_recorded;       // pacotes AAC escritos no sink
    long long audio_no_reference; // descartados: antes do zero do video, ou sem relogio ate o fim (fila cheia)
    long long audio_late;      // descartados: o tempo ja tinha passado (repetido ou fora de ordem)
    long long audio_errors;          // Opus que nao decodificou (vira silencio)
    long long audio_silence_ms;    // silencio posto em lacunas (e no comeco, ate o primeiro pacote)
    mtime_us  audio_duration_us;     // fim do ultimo AAC gravado
} FragRecordingCounters;

typedef struct FragRecording FragRecording;

// NULL com o motivo em *motivo (opcional): config invalida (codec que nao e H.264, pasta vazia),
// a pasta ja existe (nunca grava por cima de outra gravacao ou de um video) ou sem memoria.
FragRecording* frag_recording_open(const FragRecordingConfig* c, const char** reason);

// Um quadro. 1 = gravado (ou guardado para gravar), 0 = descartado (contado), -1 = a gravacao
// falhou (contadores.falhou).
int  frag_recording_frame(FragRecording* g, const uint8_t* data, int n, uint32_t ts_90k, int key);

// 8.6: o instante de captura (us, o relogio do SR de quem manda) do quadro de video de timestamp
// 'ts_90k' -- de preferencia o de um quadro ja entregue a frag_recording_frame. A primeira chamada
// depois do primeiro quadro-chave fixa a referencia do audio; as outras nao mudam nada.
void frag_recording_clock(FragRecording* g, uint32_t ts_90k, int64_t capture_us);

// 8.6: um pacote Opus, o timestamp RTP dele (48 kHz) e o instante de captura (us, o mesmo relogio;
// -1 = ainda sem SR). 1 = gravado (ou guardado para gravar), 0 = descartado (contado), -1 = a
// gravacao falhou.
int  frag_recording_audio(FragRecording* g, const uint8_t* opus, int n, uint32_t ts_48k, int64_t capture_us);

// HLS: 1 = esta na hora de pedir um quadro-chave a quem manda (o segmento corrente ja tem
// segmento_ms e o ultimo pedido foi ha mais que isso no tempo do video, ou nunca). MP4: 0.
// 'pedido' = 1 registra que quem chama pediu agora.
// 1 = this key frame has other parameters (SPS/PPS): frag_recording_frame would stop at it.
int  frag_recording_new_params(const FragRecording* g, const uint8_t* data, int n);
int frag_recording_wants_key(FragRecording* g, int requested);

// Fecha e publica (MP4: troca para source.mp4). 0 = publicado; -1 = nada publicado (falha ou
// nenhum quadro-chave). Libera tudo; 'out' (opcional) recebe os contadores finais.
int  frag_recording_close(FragRecording* g, FragRecordingCounters* out);

// A recording whose process died in the middle: publishes in the same folder what is on the disk (MP4:
// up to the last frame; HLS: up to the last segment written). 1 = published now, 0 = nothing to do
// (already published, or without a whole frame or segment: that folder is deleted), -1 = could not
// (the files stay). Nobody may be recording there.
typedef struct { long long frames, duration_ms; int width, height; } FragRecovered;   // HLS: only the duration
int  frag_recording_recover(const char* folder, FragRecordFormat format, FragRecovered* out);

void frag_recording_counters(const FragRecording* g, FragRecordingCounters* out);
