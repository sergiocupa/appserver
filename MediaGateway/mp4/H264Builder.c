#include "FileUtil.h"   // mp4_fseek/mp4_ftell: posicao de 64 bits
#include "../../appserver/submodules/xplatbase/Xplatbase/Xplatbase/src/memory_pool.h"
#include "../../appserver/submodules/xplatbase/Xplatbase/Xplatbase/src/string_handler.h"
//  MIT License – Modified for Mandatory Attribution
//  
//  Copyright(c) 2025 Sergio Paludo
//
//  github.com/sergiocupa
//  
//  Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files, 
//  to use, copy, modify, merge, publish, distribute, and sublicense the software, including for commercial purposes, provided that:
//  
//     01. The original author’s credit is retained in all copies of the source code;
//     02. The original author’s credit is included in any code generated, derived, or distributed from this software, including templates, libraries, or code - generating scripts.
//  
//  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED.



#include "Mp4Demux.h"




uint8_t* h264_create_annexb(VideoMetadata* meta, int* length)
{
    *length = meta->Pps.Size + meta->Sps.Size + 8;
    uint8_t* annexb = memop_alloc_raw(*length);
    annexb[0] = 0;
    annexb[1] = 0;
    annexb[2] = 0;
    annexb[3] = 1;
    int pos = 4;

    memop_copy_raw(annexb + pos, meta->Sps.Data, meta->Sps.Size);
    pos += meta->Sps.Size;

    annexb[pos] = 0;
    annexb[pos + 1] = 0;
    annexb[pos + 2] = 0;
    annexb[pos + 3] = 1;
    pos += 4;

    memop_copy_raw(annexb + pos, meta->Pps.Data, meta->Pps.Size);
    return annexb;
}


int h264_create_single_frame(FILE* f, FrameIndex* frame, VideoMetadata* metadata, MediaBuffer* output)
{
    if (!frame || frame->Nals.Count == 0)
    {
        fprintf(stderr, "Frame inválido ou sem NALs.\n");
        return -1;
    }

    if (!metadata || metadata->LengthSize < 1 || metadata->LengthSize > 4)
    {
        fprintf(stderr, "Metadata ou length_size inválido.\n");
        return -2;
    }

    // Verifica se frame contém IDR (tipo 5 para H.264)
    int has_idr = 0;
    int has_sps = 0;
    int has_pps = 0;

    for (uint32_t i = 0; i < frame->Nals.Count; i++)
    {
        uint8_t nal_type = frame->Nals.Items[i]->Type;
        if (nal_type == 5) has_idr = 1;      // IDR slice
        if (nal_type == 7) has_sps = 1;      // SPS
        if (nal_type == 8) has_pps = 1;      // PPS
    }

    // Se tem IDR mas não tem SPS/PPS, precisamos injetar
    int need_inject_sps = (has_idr && !has_sps && metadata->Sps.Data && metadata->Sps.Size > 0);
    int need_inject_pps = (has_idr && !has_pps && metadata->Pps.Data && metadata->Pps.Size > 0);

    // Calcula tamanho necessário para Annex B:
    // Para cada NAL: 4 bytes (start code) + tamanho do NAL
    // + SPS/PPS se necessário
    size_t total_size = 0;

    if (need_inject_sps)
    {
        total_size += 4 + metadata->Sps.Size;  // start code + SPS
    }
    if (need_inject_pps)
    {
        total_size += 4 + metadata->Pps.Size;  // start code + PPS
    }

    for (uint32_t i = 0; i < frame->Nals.Count; i++)
    {
        total_size += 4 + frame->Nals.Items[i]->Size;
    }

    // Em erro daqui para baixo o buffer continua do chamador, valido: libera-lo aqui (como era)
    // deixava o ponteiro dele apontando para memoria liberada -- o quadro seguinte escrevia
    // nela e o fechamento da fonte liberava duas vezes (Mp4Ruim.LeituraQueFalhaViraErro).
    // Reusa o buffer do chamador (cresce se preciso). Trocar o ponteiro aqui vazava
    // um buffer POR FRAME: os 6 chamadores reusam um MediaBuffer no laco e liberam um so.
    if (!mbuffer_ensure(output, total_size))
    {
        fprintf(stderr, "Falha na alocação de memória (%zu bytes).\n", total_size);
        return -3;
    }

    size_t pos = 0;

    // Injeta SPS antes do frame se necessário
    if (need_inject_sps)
    {
        output->Data[pos++] = 0x00;
        output->Data[pos++] = 0x00;
        output->Data[pos++] = 0x00;
        output->Data[pos++] = 0x01;
        memop_copy_raw(output->Data + pos, metadata->Sps.Data, metadata->Sps.Size);
        pos += metadata->Sps.Size;

#ifdef DEBUG_NALS
        fprintf(stderr, "Injetado SPS (%d bytes) antes de IDR frame\n", metadata->sps_len);
#endif
    }

    // Injeta PPS antes do frame se necessário
    if (need_inject_pps)
    {
        output->Data[pos++] = 0x00;
        output->Data[pos++] = 0x00;
        output->Data[pos++] = 0x00;
        output->Data[pos++] = 0x01;
        memop_copy_raw(output->Data + pos, metadata->Pps.Data, metadata->Pps.Size);
        pos += metadata->Pps.Size;

#ifdef DEBUG_NALS
        fprintf(stderr, "Injetado PPS (%d bytes) antes de IDR frame\n", metadata->pps_len);
#endif
    }

    // Processa NALs do frame
    for (uint32_t j = 0; j < frame->Nals.Count; j++)
    {
        NALUIndex* nal = frame->Nals.Items[j];

        // Adiciona start code Annex B: 00 00 00 01
        if (pos + 4 > total_size)
        {
            fprintf(stderr, "Overflow no buffer Annex B (start code).\n");
            return -4;
        }

        output->Data[pos++] = 0x00;
        output->Data[pos++] = 0x00;
        output->Data[pos++] = 0x00;
        output->Data[pos++] = 0x01;

        // nal->Offset já aponta para o início do NAL (sem o prefixo de tamanho)
        if (mp4_fseek(f, nal->Offset, SEEK_SET) != 0)
        {
            fprintf(stderr, "Erro no fseek para NAL %d (offset=%llu).\n", j, (unsigned long long)nal->Offset);
            return -5;
        }

        // Tamanho do NAL (header + payload)
        size_t nal_data_size = nal->Size;

        if (pos + nal_data_size > total_size)
        {
            fprintf(stderr, "NAL %d size (%zu) excede buffer alocado (pos=%zu, total=%zu).\n", j, nal_data_size, pos, total_size);
            return -6;
        }

        // Lê o NAL unit completo do arquivo
        size_t bytes_read = fread(output->Data + pos, 1, nal_data_size, f);
        if (bytes_read != nal_data_size)
        {
            fprintf(stderr, "Falha ao ler NAL %d: esperado %zu bytes, lido %zu bytes.\n", j, nal_data_size, bytes_read);
            return -7;
        }

#ifdef DEBUG_NALS
        fprintf(stderr, "NAL %d: tipo=%d, size=%zu\n", j, nal->Type, nal_data_size);
#endif

        pos += nal_data_size;
    }

    output->Size = (int)pos;   // pos <= total_size, que coube no buffer

    // Verificação de integridade
    if (pos != total_size)
    {
        fprintf(stderr, "AVISO: Tamanho final (%zu) diferente do esperado (%zu).\n", pos, total_size);
        return -8;
    }

    return 0;
}
