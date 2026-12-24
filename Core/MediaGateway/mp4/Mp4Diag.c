#include "../../../Libs/xplatbase/Xplatbase/Xplatbase/src/memory_pool.h"
#include "../../../Libs/xplatbase/Xplatbase/Xplatbase/src/string_handler.h"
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
        printf("ERROR! Expected 7 (SPS)\n");
        printf("\n     PROBLEM FOUND: SPS does not have the right NAL type!\n");
        printf("    SOLUTION: the avcC may be in the format without a NAL header.\n");
        printf("              You need to add 0x67 at the start of the SPS.\n");
        ret |= 0b0010;
    }

    uint8_t pps_byte0 = pps->Data[0];
    uint8_t pps_type  = pps_byte0 & 0x1F;

    if (pps_type != 8)
    {
        printf(" ERROR! Expected 8 (PPS)\n");
        printf("\n     PROBLEM FOUND: PPS does not have the right NAL type!\n");
        printf("    SOLUTION: the avcC may be in the format without a NAL header.\n");
        printf("              You need to add 0x68 at the start of the PPS.\n");
        ret |= 0b0100;
    }
    return ret;
}
