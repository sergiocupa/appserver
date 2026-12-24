//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  gw_opus: o audio de um arquivo da biblioteca para o WebRTC (fase 8.6). O WebRTC do navegador
//  toca Opus; o arquivo traz AAC (qualquer taxa, mono ou estereo). Aqui o AAC e decodificado,
//  reamostrado para 48 kHz estereo (o arquivo pode ser 44,1 kHz; interpolacao linear) e codificado em
//  Opus, em pacotes de 20 ms -- o que o WebRTC manda num pacote RTP.
//
//  Tempo: o primeiro pacote AAC da o instante do comeco; dali em diante o tempo de cada pacote Opus
//  e o das amostras (o pacote k comeca em t0 + k x 20 ms). Pacote AAC que nao decodifica vira
//  silencio da mesma duracao; o tempo de entrada que pula para frente (lacuna) ganha silencio, e o
//  que volta para tras (repetido) e descartado: a linha do tempo do audio fica a do arquivo. O atraso
//  do codificador Opus (6,5 ms) nao e descontado -- o navegador manda o dele do mesmo jeito.
//
//  Testes: Audio.OpusDoArquivoParaWebRtc (unittests); Chrome: Core/WebRtc/test/interop/realtime86.py.

#pragma once
#include "gw_types.h"

typedef struct GwOpus GwOpus;

typedef struct
{
    const uint8_t* Data;   // vale ate a proxima chamada
    int            Size;
    mtime_us       Pts;    // na linha do tempo da entrada
    mtime_us       Dur;    // 20 ms
} GwOpusPacket;

typedef struct
{
    long long input, error_count, gaps_ms, repeated, output;
} GwOpusCounters;

// 'ain': a faixa AAC da fonte (Extra = AudioSpecificConfig). 'bps': bitrate do Opus (0 = 64 kbit/s).
// NULL: nao e AAC, sem decoder de AAC ou sem encoder de Opus.
GwOpus* gw_opus_open(const MediaStreamInfo* ain, int bps);

// Um pacote AAC (tempo em us na linha do tempo de quem chama). 0 = ok, -1 = erro.
int     gw_opus_put(GwOpus* o, const GwPacket* pkt);

// O proximo pacote Opus pronto. 1 = em *out; 0 = nenhum.
int     gw_opus_take(GwOpus* o, GwOpusPacket* out);

void    gw_opus_counters(const GwOpus* o, GwOpusCounters* out);
void    gw_opus_close(GwOpus* o);
