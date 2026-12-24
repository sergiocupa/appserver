#include "../../../Libs/xplatbase/Xplatbase/Xplatbase/src/memory_pool.h"
#include "../../../Libs/xplatbase/Xplatbase/Xplatbase/src/string_handler.h"
#include "Mp4Demux.h"
#include "Mp4MetadataUtil.h"
#include "FileUtil.h"
#include "BufferUtil.h"


static int extract_sample_sizes(uint8_t* buffer, size_t buffer_size, uint32_t expected_count, uint32_t** sizes_out, uint32_t* actual_count_out)
{
    if (!buffer || !sizes_out || !actual_count_out) {
        return -1;
    }

    uint32_t* sizes = (uint32_t*)memop_alloc_raw(expected_count * sizeof(uint32_t));
    if (!sizes) {
        return -1;
    }

    uint32_t count = 0;
    size_t offset = 0;

    while (offset < buffer_size && count < expected_count) {
        if (offset + 4 > buffer_size) {
            break;
        }

        // Ler tamanho (4 bytes, big-endian)
        uint32_t size = ((uint32_t)buffer[offset] << 24) |
            ((uint32_t)buffer[offset + 1] << 16) |
            ((uint32_t)buffer[offset + 2] << 8) |
            ((uint32_t)buffer[offset + 3]);

        if (size == 0 || size > buffer_size - offset - 4) {
            break;
        }

        sizes[count] = size + 4;  // size do sample + 4 bytes do campo size
        count++;
        offset += 4 + size;
    }

    *sizes_out = sizes;
    *actual_count_out = count;
    return 0;
}


// Quantas entradas de 'larg' bytes cabem do ponto atual do arquivo ate 'next' (fim da caixa).
// A contagem que vem no arquivo nao e confiavel: e ela que pedia memoria para milhoes de
// entradas numa caixa de poucos bytes.
static uint32_t entries_that_fit(FILE* f, uint64_t next, uint32_t entry_width)
{
    long long aqui = mp4_ftell(f);
    uint64_t remaining = (aqui >= 0 && (uint64_t)aqui < next) ? next - (uint64_t)aqui : 0;
    remaining /= entry_width;
    return remaining > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)remaining;
}

// 'depth' limita a descida: cada nivel gasta so 8 bytes de cabecalho, e um arquivo feito de
// caixas aninhadas estourava a pilha. 'file_end' limita a tabela de tamanho fixo (stsz), que
// nao tem uma entrada por amostra para ser conferida contra a caixa.
static void parse_video_track_tables(FILE* f, uint64_t end, int is_video, StszData* stsz, StcoData* stco, StscData* stsc, SttsData* stts, uint32_t* timescale, int* codec,
                                     uint64_t file_end, int depth)
{
    uint8_t name[5] = { 0 };

    while ((uint64_t)mp4_ftell(f) < end)
    {
        long long box_start = mp4_ftell(f);
        uint32_t size = read32(f);
        if (fread(name, 1, 4, f) != 4) break;

        uint64_t box_size = size;
        uint64_t header_size = 8;

        if (size == 1)
        {
            box_size = read64(f);
            header_size = 16;
        }
        else if (size == 0)
        {
            box_size = end - box_start;  // CORRIGIDO: usa 'end', não file end
        }

        // Caixa menor que o proprio cabecalho, ou maior que quem a contem: o resto deste nivel
        // nao se le. Seguir dali so le lixo, e um 'next' alem do fim, convertido para o long do
        // fseek, podia voltar para tras e girar para sempre.
        if (box_size < header_size || box_size > end - (uint64_t)box_start) break;

        uint64_t next = box_start + box_size;
        uint64_t payload_start = box_start + header_size;

        // hdlr para confirmar vídeo
        if (!memcmp(name, "hdlr", 4))
        {
            mp4_fseek(f, payload_start, SEEK_SET);  // CORRIGIDO: vai para payload_start
            mp4_fseek(f, 8, SEEK_CUR);  // version/flags + pre_defined
            uint8_t handler[5] = { 0 };
            if (fread(handler, 1, 4, f) == 4)
            {
                if (!memcmp(handler, "vide", 4))
                {
                    is_video = 1;
                }
            }
            mp4_fseek(f, next, SEEK_SET);
            continue;
        }

        // mdhd para timescale
        if (!memcmp(name, "mdhd", 4) && is_video)
        {
            mp4_fseek(f, payload_start, SEEK_SET);  // CORRIGIDO
            uint8_t version = read8(f);
            mp4_fseek(f, 3, SEEK_CUR);  // flags

            if (version == 1)
            {
                mp4_fseek(f, 16, SEEK_CUR);  // creation + modification time (64-bit)
                *timescale = read32(f);
            }
            else
            {
                mp4_fseek(f, 8, SEEK_CUR);  // creation + modification time (32-bit)
                *timescale = read32(f);
            }
            mp4_fseek(f, next, SEEK_SET);
            continue;
        }

        // stsd para codec
        if (!memcmp(name, "stsd", 4) && is_video)
        {
            mp4_fseek(f, payload_start, SEEK_SET);  // CORRIGIDO
            uint8_t version = read8(f);
            mp4_fseek(f, 3, SEEK_CUR);  // flags
            uint32_t entry_count = read32(f);

            if (entry_count > 0 && entry_count < 256)
            {
                for (uint32_t i = 0; i < entry_count; i++)
                {
                    long long entry_start = mp4_ftell(f);
                    uint32_t entry_size = read32(f);

                    if (entry_size < 8 || (uint64_t)(entry_start + entry_size) > next) break;

                    uint8_t entry_name[5] = { 0 };
                    if (fread(entry_name, 1, 4, f) != 4) break;

                    if (!memcmp(entry_name, "avc1", 4) || !memcmp(entry_name, "avc3", 4))
                    {
                        *codec = 264;
                    }
                    else if (!memcmp(entry_name, "hvc1", 4) || !memcmp(entry_name, "hev1", 4))
                    {
                        *codec = 265;
                    }

                    mp4_fseek(f, entry_start + entry_size, SEEK_SET);
                }
            }
            mp4_fseek(f, next, SEEK_SET);
            continue;
        }

        // stts para deltas de tempo
        if (!memcmp(name, "stts", 4) && is_video)
        {
            mp4_fseek(f, payload_start, SEEK_SET);  // CORRIGIDO
            uint8_t version = read8(f);
            mp4_fseek(f, 3, SEEK_CUR);  // flags

            stts->count = read32(f);
            if (stts->count > entries_that_fit(f, next, 8)) stts->count = entries_that_fit(f, next, 8);
            if (stts->entries) { memop_free_raw(stts->entries); stts->entries = 0; }   // tabela repetida: fica a ultima

            if (stts->count > 0 && stts->count < 1000000)
            {  // CORRIGIDO: validação
                stts->entries = memop_alloc_raw(stts->count * sizeof(struct SttsEntry));
                if (!stts->entries)
                {
                    stts->count = 0;
                    mp4_fseek(f, next, SEEK_SET);
                    continue;
                }

                for (uint32_t i = 0; i < stts->count; i++)
                {
                    if ((uint64_t)(mp4_ftell(f) + 8) > next) {  // CORRIGIDO: verificação de bounds
                        stts->count = i;
                        break;
                    }
                    stts->entries[i].count = read32(f);
                    stts->entries[i].delta = read32(f);
                }
            }
            mp4_fseek(f, next, SEEK_SET);
            continue;
        }

        // stsc para mapeamento sample-to-chunk
        if (!memcmp(name, "stsc", 4) && is_video)
        {
            mp4_fseek(f, payload_start, SEEK_SET);  // CORRIGIDO
            uint8_t version = read8(f);
            mp4_fseek(f, 3, SEEK_CUR);  // flags

            stsc->count = read32(f);
            if (stsc->count > entries_that_fit(f, next, 12)) stsc->count = entries_that_fit(f, next, 12);
            if (stsc->entries) { memop_free_raw(stsc->entries); stsc->entries = 0; }

            if (stsc->count > 0 && stsc->count < 1000000)
            {  // CORRIGIDO: validação
                stsc->entries = memop_alloc_raw(stsc->count * sizeof(struct StscEntry));
                if (!stsc->entries)
                {
                    stsc->count = 0;
                    mp4_fseek(f, next, SEEK_SET);
                    continue;
                }

                for (uint32_t i = 0; i < stsc->count; i++)
                {
                    if ((uint64_t)(mp4_ftell(f) + 12) > next)
                    {  // CORRIGIDO: verificação de bounds
                        stsc->count = i;
                        break;
                    }
                    stsc->entries[i].first_chunk = read32(f);
                    stsc->entries[i].samples_per_chunk = read32(f);
                    stsc->entries[i].sample_desc_id = read32(f);
                }
            }
            mp4_fseek(f, next, SEEK_SET);
            continue;
        }

        // stsz para tamanhos de samples
        if (!memcmp(name, "stsz", 4) && is_video)
        {
            mp4_fseek(f, payload_start, SEEK_SET);  // CORRIGIDO
            uint8_t version = read8(f);
            mp4_fseek(f, 3, SEEK_CUR);  // flags

            uint32_t sample_size = read32(f);
            stsz->count = read32(f);
            // um tamanho por amostra: tem de caber na caixa; tamanho fixo: as amostras tem de caber no arquivo
            if (sample_size == 0 && stsz->count > entries_that_fit(f, next, 4)) stsz->count = entries_that_fit(f, next, 4);
            if (sample_size != 0 && (uint64_t)stsz->count * sample_size > file_end) stsz->count = 0;
            if (stsz->sizes) { memop_free_raw(stsz->sizes); stsz->sizes = 0; }

            if (stsz->count > 0 && stsz->count < 10000000)
            {  // CORRIGIDO: validação
                stsz->sizes = memop_alloc_raw(stsz->count * sizeof(uint32_t));
                if (!stsz->sizes)
                {
                    stsz->count = 0;
                    mp4_fseek(f, next, SEEK_SET);
                    continue;
                }

                if (sample_size == 0) {  // Tamanhos variáveis
                    for (uint32_t i = 0; i < stsz->count; i++)
                    {
                        if ((uint64_t)(mp4_ftell(f) + 4) > next)
                        {  // CORRIGIDO: verificação de bounds
                            stsz->count = i;
                            break;
                        }
                        stsz->sizes[i] = read32(f);
                    }
                }
                else
                {  // Tamanho fixo
                    for (uint32_t i = 0; i < stsz->count; i++)
                    {
                        stsz->sizes[i] = sample_size;
                    }
                }
            }
            mp4_fseek(f, next, SEEK_SET);
            continue;
        }

        // stco ou co64 para offsets de chunks
        if ((!memcmp(name, "stco", 4) || !memcmp(name, "co64", 4)) && is_video)
        {
            stco->is_co64 = !memcmp(name, "co64", 4);

            mp4_fseek(f, payload_start, SEEK_SET);  // CORRIGIDO
            uint8_t version = read8(f);
            mp4_fseek(f, 3, SEEK_CUR);  // flags

            stco->count = read32(f);
            if (stco->count > entries_that_fit(f, next, stco->is_co64 ? 8 : 4)) stco->count = entries_that_fit(f, next, stco->is_co64 ? 8 : 4);
            if (stco->offsets) { memop_free_raw(stco->offsets); stco->offsets = 0; }

            if (stco->count > 0 && stco->count < 1000000)
            {  // CORRIGIDO: validação
                stco->offsets = memop_alloc_raw(stco->count * sizeof(uint64_t));
                if (!stco->offsets)
                {
                    stco->count = 0;
                    mp4_fseek(f, next, SEEK_SET);
                    continue;
                }

                for (uint32_t i = 0; i < stco->count; i++)
                {
                    int bytes_needed = stco->is_co64 ? 8 : 4;
                    if ((uint64_t)(mp4_ftell(f) + bytes_needed) > next)
                    {  // CORRIGIDO: verificação de bounds
                        stco->count = i;
                        break;
                    }
                    stco->offsets[i] = stco->is_co64 ? read64(f) : (uint64_t)read32(f);
                }
            }
            mp4_fseek(f, next, SEEK_SET);
            continue;
        }

        // Recursa para containers, propagando is_video
        if (!memcmp(name, "moov", 4) || !memcmp(name, "trak", 4) ||
            !memcmp(name, "mdia", 4) || !memcmp(name, "minf", 4) ||
            !memcmp(name, "stbl", 4) || !memcmp(name, "moof", 4) || !memcmp(name, "edts", 4))
        {
            if (depth < 8) parse_video_track_tables(f, next, is_video, stsz, stco, stsc, stts, timescale, codec, file_end, depth + 1);
        }

        if (next > end) break;  // CORRIGIDO: evita ultrapassar o limite
        mp4_fseek(f, next, SEEK_SET);
    }
}


FrameIndexList* mp4builder_get_frames(const char* path)
{
    FILE* f = fopen(path, "rb");
    if (!f)
    {
        perror("Failed to open the file");
        return NULL;
    }
    // Adicionado: Extrai metadata cedo para obter length_size do avcC
    //   Fazer uma funcao só para esta info
    //   Por fim validar tamanho do frame, com tamanho total dos NALs.

    VideoMetadata meta = { 0 };
    if (mp4meta_load_video_metadata(f, &meta) != 0)
    {
        printf("Failed to load metadata for length_size.\n");
        fclose(f);
        return NULL;
    }
    mp4_fseek(f, 0, SEEK_SET);

    // Nao pega length_size, mas de onde vem isso? Assumiu que tem este dado. Perguntar como obter este dado
    // Daqui em diante 'meta' e dono do SPS/PPS/VPS (memop). Saida com erro tem de libera-los:
    // so viram da lista (e do mframe_list_release) no fim, quando a lista existe.
    #define META_FREE() do { if (meta.Sps.Data) memop_free_raw(meta.Sps.Data); if (meta.Pps.Data) memop_free_raw(meta.Pps.Data); \
                               if (meta.Vps.Data) memop_free_raw(meta.Vps.Data); } while (0)
    int length_size = meta.LengthSize;  // Adicionado: Usa length_size extraído (geralmente 4, mas dinâmico)
    if (length_size < 1 || length_size > 4)
    {
        printf("Invalid length_size: %d\n", length_size);
        META_FREE();
        fclose(f);
        return NULL;
    }

    // Parse tables
    StszData stsz = { 0 };
    StcoData stco = { 0 };
    StscData stsc = { 0 };
    SttsData stts = { 0 };
    uint32_t timescale = 0;
    rewind(f);
    mp4_fseek(f, 0, SEEK_END);
    uint64_t file_end = mp4_ftell(f);
    rewind(f);
    parse_video_track_tables(f, file_end, 0, &stsz, &stco, &stsc, &stts, &timescale, &meta.Codec, file_end, 0);
    if (stsz.count == 0 || meta.Codec == 0 || stco.count == 0 || stsc.count == 0)
    {
        printf("Failed to parse the video tables.\n");
        // as tabelas que chegaram a ser lidas antes da falha tambem ficavam para tras
        // (medido: 3 blocos por abertura que falha, com um MP4 sem stsz)
        if (stsz.sizes)   memop_free_raw(stsz.sizes);
        if (stco.offsets) memop_free_raw(stco.offsets);
        if (stsc.entries) memop_free_raw(stsc.entries);
        if (stts.entries) memop_free_raw(stts.entries);
        META_FREE();
        fclose(f);
        return NULL;
    }

    // Onde cada amostra comeca: o stsc diz quantas amostras ha em cada chunk (a entrada vale a
    // partir do seu primeiro chunk, contado de 1) e o stco onde o chunk comeca. Toda amostra
    // tem de cair num chunk e terminar dentro do arquivo: arquivo cortado (upload
    // interrompido) tem as tabelas inteiras e as amostras pela metade, e e recusado aqui. Antes
    // um stsc vazio derrubava (ponteiro nulo) e amostra sem chunk ficava com posicao de lixo.
    uint64_t* sample_offsets = memop_alloc_raw((uint64_t)stsz.count * sizeof(uint64_t));
    uint32_t sample_idx = 0, entry_idx = 0;
    for (uint32_t c = 0; sample_offsets && c < stco.count && sample_idx < stsz.count; c++)
    {
        while (entry_idx + 1 < stsc.count && (uint64_t)c + 1 >= stsc.entries[entry_idx + 1].first_chunk) entry_idx++;
        uint64_t off = stco.offsets[c];
        for (uint32_t k = 0; k < stsc.entries[entry_idx].samples_per_chunk && sample_idx < stsz.count; k++, sample_idx++)
        {
            if (off > file_end || stsz.sizes[sample_idx] > file_end - off) { sample_idx = 0; c = stco.count; break; }
            sample_offsets[sample_idx] = off;
            off += stsz.sizes[sample_idx];
        }
    }
    if (!sample_offsets || sample_idx != stsz.count)
    {
        printf("Video samples outside the file or without a chunk (truncated or damaged file).\n");
        if (sample_offsets) memop_free_raw(sample_offsets);
        memop_free_raw(stsz.sizes);
        if (stco.offsets) memop_free_raw(stco.offsets);
        if (stsc.entries) memop_free_raw(stsc.entries);
        if (stts.entries) memop_free_raw(stts.entries);
        META_FREE();
        fclose(f);
        return NULL;
    }
    #undef META_FREE

    // Cria lista ordenada
    FrameIndexList* list = mframe_list_new(stsz.count);
    list->Metadata.Pps.Data = meta.Pps.Data; list->Metadata.Pps.Size = meta.Pps.Size;
    list->Metadata.Sps.Data = meta.Sps.Data; list->Metadata.Sps.Size = meta.Sps.Size;
    list->Metadata.Vps.Data = meta.Vps.Data; list->Metadata.Vps.Size = meta.Vps.Size;
    list->Metadata.LengthSize = meta.LengthSize;
    list->Metadata.Codec = meta.Codec; list->Metadata.Fps = meta.Fps; list->Metadata.Timescale = meta.Timescale;
    list->Metadata.Width = meta.Width; list->Metadata.Height = meta.Height;
    // Para cada sample (frame)
    for (uint32_t i = 0; i < stsz.count; i++)
    {
        uint64_t offset = sample_offsets[i];
        uint32_t size = stsz.sizes[i];
        FrameIndex* frame = mframe_new(offset);
        frame->Size = size;





        // Parse NALs dentro do sample (formato AVCC/HVCC: length-prefixed)
        mp4_fseek(f, offset, SEEK_SET);
        uint64_t pos = 0;
        while (pos < size)
        {
            // Ler tamanho do NAL (length_size bytes)
            uint8_t nal_len_buf[4] = { 0 };
            if (fread(nal_len_buf, 1, length_size, f) != (size_t)length_size) break;
            uint32_t nal_len = read_n(nal_len_buf, length_size);
            if (nal_len < (uint32_t)(meta.Codec == 265 ? 2 : 1) || pos + nal_len + length_size > size) break;   // menor que o cabecalho do NAL: tamanho corrompido

            uint8_t nal_type = 0;

            if (meta.Codec == 265)
            {
                // H.265/HEVC: NAL header tem 2 bytes
                // [forbidden_zero_bit(1) | nal_unit_type(6) | nuh_layer_id(6) | nuh_temporal_id_plus1(3)]
                uint8_t nal_header[2];
                if (fread(nal_header, 1, 2, f) != 2) break;
                nal_type = (nal_header[0] >> 1) & 0x3F;

                // Pular resto do NAL (2 bytes do header já lidos)
                mp4_fseek(f, nal_len - 2, SEEK_CUR);
            }
            else
            {
                // H.264/AVC: NAL header tem 1 byte
                // [forbidden_zero_bit(1) | nal_ref_idc(2) | nal_unit_type(5)]
                uint8_t nal_header = read8(f);
                nal_type = nal_header & 0x1F;

                // Pular resto do NAL (1 byte do header já lido)
                mp4_fseek(f, nal_len - 1, SEEK_CUR);
            }

            mnalu_list_add(&frame->Nals, offset + pos + length_size, nal_len, nal_type);

            pos += nal_len + length_size;
        }




        // Adicionado: Verificação de depuração para garantir que todo o sample foi parseado
        if (pos != size)
        {
            fprintf(stderr, "Warning: sample %u was only partly parsed (pos=%llu, size=%u)\n", i, (unsigned long long)pos, size);
        }
        mframe_list_add(list, frame);
    }
    // Libera recursos
    memop_free_raw(sample_offsets);
    memop_free_raw(stsz.sizes);
    memop_free_raw(stco.offsets);
    memop_free_raw(stsc.entries);
    memop_free_raw(stts.entries);

    fclose(f);

    return list;
}
