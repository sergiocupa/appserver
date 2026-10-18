#include "../../appserver/submodules/xplatbase/Xplatbase/Xplatbase/src/memory_pool.h"
#include "../../appserver/submodules/xplatbase/Xplatbase/Xplatbase/src/string_handler.h"
#include "Mp4Diag.h"
#include "Mp4Types.h"
#include <stdio.h>

// O resto do diagnostico (impressao do indice e dos metadados, analisador de caixas de init e de
// fragmento) nao tinha chamador e saiu (RELEASE.html, item 2.4.2).

int mp4diag_validate_sps_pps(const MediaBuffer* sps, const MediaBuffer* pps)
{
    int ret = 0;

    if (!sps || !pps)
    {
        fprintf(stderr, "SPS ou PPS NULL!\n");
        ret |= 0b0001;
        return ret;
    }

    uint8_t sps_byte0 = sps->Data[0];
    uint8_t sps_type  = sps_byte0 & 0x1F;

    if (sps_type != 7)
    {
        printf("ERRO! Esperado 7 (SPS)\n");
        printf("\n     PROBLEMA IDENTIFICADO: SPS não tem NAL type correto!\n");
        printf("    SOLUÇÃO: O avcC pode estar no formato sem NAL header.\n");
        printf("              Você precisa adicionar 0x67 no início do SPS.\n");
        ret |= 0b0010;
    }

    uint8_t pps_byte0 = pps->Data[0];
    uint8_t pps_type  = pps_byte0 & 0x1F;

    if (pps_type != 8)
    {
        printf(" ERRO! Esperado 8 (PPS)\n");
        printf("\n     PROBLEMA IDENTIFICADO: PPS não tem NAL type correto!\n");
        printf("    SOLUÇÃO: O avcC pode estar no formato sem NAL header.\n");
        printf("              Você precisa adicionar 0x68 no início do PPS.\n");
        ret |= 0b0100;
    }
    return ret;
}
