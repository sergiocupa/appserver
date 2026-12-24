//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Entrada de audio: leitura da faixa AAC do MP4, sem decodificar (o AAC sai como esta no
//  arquivo). O decode (AAC -> PCM) e da camada de codecs e vem do registro, como qualquer
//  codec: media_decoder_open(MEDIA_CODEC_AAC), atendido pelo plugin codec_aac.

#pragma once
#include <stdint.h>


// ---- Passthrough (AAC codificado, SEM decodificar) ------------------------
// Nao exige decoder de AAC: apenas demux do MP4. Serve p/ remuxar AAC em MP4/fMP4
// (nativo em Chrome/Safari), evitando re-encode.
typedef struct
{
    uint8_t  asc[64]; int asc_len;   // AudioSpecificConfig (p/ esds)
    int      rate, channels;
    uint32_t timescale;              // timescale da media de audio (normalmente == rate)
} AacRawInfo;

// Abre a track AAC e preenche info. Retorna 0 em sucesso. 'ctx' deve ser liberado com aac_close.
int  aac_open_raw(const char* mp4_path, AacRawInfo* info, void** ctx);
void aac_close(void* ctx);

// 1 = preencheu (data pertence ao ctx ate a proxima chamada); 0 = fim; <0 = erro.
// dts_units/dur_units em unidades do timescale de audio (AacRawInfo.timescale).
int  aac_read_raw(void* ctx, const uint8_t** data, int* size, int64_t* dts_units, int* dur_units);

// O decoder por pacote, usado no transcode AAC -> Opus do gateway, nao e chamado pelo nome:
// abre-se com media_decoder_open(MEDIA_CODEC_AAC) e quem atende e o plugin codec_aac.
