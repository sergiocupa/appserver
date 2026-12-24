//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Leitura conferida de caixas MP4 num buffer em memoria (o moov lido por mp4_moov_read).
//  Uso interno da entrada: mp4_timing.c e audio_aac.c.
//
//  Toda leitura aqui confere o tamanho antes de ler. O moov vem do arquivo, e arquivo
//  cortado ou danificado chega com tamanho de caixa maior que o buffer, contagem de tabela
//  maior que a caixa e deslocamento de amostra alem do fim do arquivo. Quem usa estas funcoes
//  so le o que elas devolveram como valido (RELEASE.html, item 2.1.1).

#pragma once
#include <stdint.h>

#define BOXT(a,b,c,d) (((uint32_t)(a)<<24)|((uint32_t)(b)<<16)|((uint32_t)(c)<<8)|(d))

static inline uint32_t mp4c_rd32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static inline uint64_t mp4c_rd64(const uint8_t* p) { return ((uint64_t)mp4c_rd32(p) << 32) | mp4c_rd32(p + 4); }
static inline uint32_t mp4c_rd16(const uint8_t* p) { return ((uint32_t)p[0] << 8) | p[1]; }

// Proxima caixa filha dentro de [buf, len), a partir de *p. Devolve 1 com o tipo, o inicio e o
// tamanho do conteudo, e avanca *p; 0 no fim ou se a caixa nao cabe (o resto e ignorado).
static inline int mp4c_next(const uint8_t* buf, uint32_t len, uint32_t* p, uint32_t* type, uint32_t* off, uint32_t* body_len)
{
    uint32_t q = *p, hdr = 8; uint64_t bsz;
    if (q > len || len - q < 8) return 0;
    bsz = mp4c_rd32(buf + q);
    if (bsz == 1) { if (len - q < 16) return 0; bsz = mp4c_rd64(buf + q + 8); hdr = 16; }
    else if (bsz == 0) bsz = len - q;                    // ate o fim do pai
    if (bsz < hdr || bsz > (uint64_t)(len - q)) return 0;
    *type = mp4c_rd32(buf + q + 4); *off = q + hdr; *body_len = (uint32_t)(bsz - hdr);
    *p = q + (uint32_t)bsz;
    return 1;
}

// Primeiro filho direto do tipo pedido. 1 com inicio e tamanho do conteudo.
static inline int mp4c_find(const uint8_t* buf, uint32_t len, uint32_t type, uint32_t* off, uint32_t* body_len)
{
    uint32_t p = 0, t, o, s;
    while (mp4c_next(buf, len, &p, &t, &o, &s)) if (t == type) { *off = o; *body_len = s; return 1; }
    return 0;
}

// Escala de tempo de um mvhd ou mdhd (o leiaute e o mesmo ate ela; versao 1 tem tempos de 64
// bits). 0 se a caixa e curta demais.
static inline uint32_t mp4c_scale(const uint8_t* b, uint32_t n)
{
    if (n < 4) return 0;
    if (b[0] == 1) return n >= 24 ? mp4c_rd32(b + 20) : 0;
    return n >= 16 ? mp4c_rd32(b + 12) : 0;
}

// Tabela "full box" com contagem: [versao/flags 4][n 4][n entradas de 'larg' bytes].
// 1 = presente e coerente (*ent e *n); 0 = ausente; -1 = a contagem nao cabe na caixa.
static inline int mp4c_table(const uint8_t* stbl, uint32_t sl, uint32_t type, uint32_t entry_width, const uint8_t** ent, uint32_t* n, uint8_t* version)
{
    uint32_t o, l;
    *ent = 0; *n = 0; if (version) *version = 0;
    if (!mp4c_find(stbl, sl, type, &o, &l)) return 0;
    if (l < 8) return -1;
    if (mp4c_rd32(stbl + o + 4) > (l - 8) / entry_width) return -1;
    *n = mp4c_rd32(stbl + o + 4);
    if (version) *version = stbl[o];
    *ent = stbl + o + 8;
    return 1;
}

// stsz: [versao/flags 4][tamanho fixo 4][n 4][n tamanhos de 4 bytes, so se o fixo for 0].
// 1 = coerente; -1 = ausente ou com mais tamanhos do que cabem na caixa.
static inline int mp4c_stsz(const uint8_t* stbl, uint32_t sl, uint32_t* fixed_size, uint32_t* n, const uint8_t** ent)
{
    uint32_t o, l;
    *fixed_size = 0; *n = 0; *ent = 0;
    if (!mp4c_find(stbl, sl, BOXT('s','t','s','z'), &o, &l) || l < 12) return -1;
    *fixed_size = mp4c_rd32(stbl + o + 4); *n = mp4c_rd32(stbl + o + 8); *ent = stbl + o + 12;
    if (*fixed_size == 0 && *n > (l - 12) / 4) { *n = 0; return -1; }
    return 1;
}

// Percorre as amostras de uma stbl: cada uma (stsz) cai num chunk (stsc + stco/co64) e tem de
// terminar dentro do arquivo ('tam_arquivo'). Com off/tam preenche onde cada uma esta (cabem
// 'max'). Devolve quantas amostras ha, ou -1 se a tabela e inconsistente, se sobra amostra sem
// chunk ou se alguma sai do arquivo -- como num upload interrompido, que deixa as tabelas
// inteiras e as amostras pela metade.
static inline int64_t mp4c_samples(const uint8_t* stbl, uint32_t sl, uint64_t file_size, uint64_t* off_out, uint32_t* size_out, uint32_t max)
{
    const uint8_t *sz, *co, *sc; uint32_t fixed_size, ns, nc, nsc, c, e = 0, i = 0; int co64 = 0, rc;
    if (mp4c_stsz(stbl, sl, &fixed_size, &ns, &sz) != 1) return -1;
    if (ns == 0) return 0;
    rc = mp4c_table(stbl, sl, BOXT('s','t','c','o'), 4, &co, &nc, 0);
    if (rc == 0) { rc = mp4c_table(stbl, sl, BOXT('c','o','6','4'), 8, &co, &nc, 0); co64 = 1; }
    if (rc != 1 || nc == 0) return -1;
    if (mp4c_table(stbl, sl, BOXT('s','t','s','c'), 12, &sc, &nsc, 0) != 1 || nsc == 0) return -1;
    for (c = 0; c < nc && i < ns; c++)
    {
        uint64_t off = co64 ? mp4c_rd64(co + (size_t)c * 8) : mp4c_rd32(co + (size_t)c * 4);
        uint32_t spc, k;
        // a entrada do stsc vale a partir do seu primeiro chunk (contado de 1)
        while (e + 1 < nsc && (uint64_t)c + 1 >= mp4c_rd32(sc + (size_t)(e + 1) * 12)) e++;
        spc = mp4c_rd32(sc + (size_t)e * 12 + 4);
        for (k = 0; k < spc && i < ns; k++, i++)
        {
            uint32_t s = fixed_size ? fixed_size : mp4c_rd32(sz + (size_t)i * 4);
            if (off > file_size || s > file_size - off) return -1;
            if (i < max) { if (off_out) off_out[i] = off; if (size_out) size_out[i] = s; }
            off += s;
        }
    }
    return i == ns ? (int64_t)ns : -1;
}
