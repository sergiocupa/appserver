//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//  Saida do DASH por segmentos independentes. Nao conhece decoder, encoder nem tasks.
#pragma once
#include "gw_types.h"

typedef struct DashOutput DashOutput;
typedef struct DashChunk DashChunk;

// Os descritores sao copiados; nomes e ponteiros do chamador nao ficam retidos.
DashOutput* dash_output_open(const char* dir, MediaCodec codec, int fps, int segment_ms,
                             const MediaTrackOut* video, int count);
int dash_output_audio_add(DashOutput* out, const MediaTrackOut* audio);
void dash_output_audio_write(DashOutput* out, int track, const GwPacket* packet);
int dash_output_failed(const DashOutput* out);
// Somente o coordenador registra os cortes; chunks diferentes podem ser escritos em paralelo.
int dash_output_segment(DashOutput* out, int64_t start_ms, int64_t duration_ms);
DashChunk* dash_output_chunk(DashOutput* out, int track, int number);
int dash_chunk_write(DashChunk* chunk, int64_t pts_ms, int key, const uint8_t* data, int size);
int dash_chunk_close(DashChunk* chunk);
// Consome o contexto. Publica somente se !aborted e todas as gravacoes terminaram bem.
// 0 = publicado/abortado limpo; -1 = falha de saida.
int dash_output_close(DashOutput* out, int aborted, int64_t video_end_ms);
const char* dash_output_manifest(MediaCodec codec);
