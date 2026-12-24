//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Fec (etapa 6.5): FEC de paridade do RFC 8627 (L colunas, D linhas) -- formato do
//  reparo, recuperacao por linha e por coluna (rajada), decodificacao iterativa do 2-D, matriz
//  de perdas aleatorias e em rajada com sementes fixas, sobrecarga, e recuperacao passando pela
//  recepcao de verdade sem NACK.

#include "cases.h"
#include "media/fec/wrtc_fec.h"
#include "media/wrtc_receiver.h"
#include "media/wrtc_format.h"
#include "rtp/wrtc_rtp.h"
#include "base/wrtc_bytes.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define SSRC 0x5EC0DE01u
#define SFEC 0x5EC0DEFEu
#define NMAX 4000

typedef struct Pac { uint8_t d[WRTC_FEC_PACKET_MAX]; int n, in; } Pac;   /* em: pacote de midia depois do qual o reparo saiu */

static uint32_t g_s = 1;
static uint32_t draws(void) { g_s = g_s * 1103515245u + 12345u; return g_s >> 8; }

/* Pacote de midia de tamanho variado, com extensao as vezes e preenchimento as vezes. */
static int media(uint8_t* buf, uint16_t seq, int i)
{
    WrtcRtp r;
    uint8_t payload[1300], tcc[2];
    memset(&r, 0, sizeof r);
    size_t n = 50 + (draws() % 1100);
    for (size_t k = 0; k < n; k++) payload[k] = (uint8_t)(k * 7 + (size_t)i * 13);
    r.pt = 100;
    r.seq = seq;
    r.ts = 90000u + (uint32_t)(i / 3) * 3000u;
    r.ssrc = SSRC;
    r.marker = (uint8_t)(i % 3 == 2);
    r.payload = payload;
    r.n_payload = n;
    if (i & 1) { wrtc_put_be16(tcc, (uint16_t)i); wrtc_rtp_put_ext(&r, 3, tcc, 2); }
    if (i % 7 == 0) r.n_padding = 4;
    return wrtc_rtp_write(&r, buf, WRTC_FEC_PACKET_MAX);
}

/* Gera 'n' pacotes e os reparos com (L, D). Devolve quantos reparos. */
static int generate(Pac* m, int n, Pac* rep, int max_rep, uint8_t L, uint8_t D)
{
    WrtcFecConfig c;
    memset(&c, 0, sizeof c);
    c.ssrc_protected = SSRC; c.ssrc_fec = SFEC; c.pt_fec = 115; c.L = L; c.D = D;
    WrtcFecGenerator* g = wrtc_fec_generator_create(&c);
    if (!g) return -1;
    int nr = 0;
    for (int i = 0; i < n; i++)
    {
        m[i].n = media(m[i].d, (uint16_t)(65000 + i), i);
        wrtc_fec_generator_put(g, m[i].d, (size_t)m[i].n);
        int k;
        while (nr < max_rep && (k = wrtc_fec_generator_next(g, rep[nr].d, sizeof rep[nr].d)) > 0) { rep[nr].in = i; rep[nr++].n = k; }
    }
    wrtc_fec_generator_destroy(g);
    return nr;
}

/* Entrega ao receptor os pacotes de midia que nao estao em 'perdido' e os reparos, intercalados
 * como na rede: cada reparo logo depois do pacote de midia em que o gerador o produziu (as
 * colunas so no fim do bloco). Devolve quantos perdidos foram recuperados identicos;
 * *errados = recuperados diferentes do original. */
static int g_when[NMAX];                /* indice do pacote de midia em que cada perdido foi recuperado */

static int receive(const Pac* m, int n, const Pac* rep, int nr, const uint8_t* lost, int* wrong, int* recovered_total)
{
    for (int i = 0; i < n; i++) g_when[i] = -1;
    WrtcFecReceiver* r = wrtc_fec_receiver_create(SSRC, SFEC, 256);
    if (!r) return -1;
    uint8_t* ok = (uint8_t*)calloc((size_t)n, 1);
    int go = 0, good = 0;
    *wrong = 0;
    *recovered_total = 0;
    for (int i = 0; i < n; i++)
    {
        if (!lost[i]) wrtc_fec_receiver_media(r, m[i].d, (size_t)m[i].n);
        /* os reparos que o gerador produziu ate este pacote */
        while (go < nr && rep[go].in <= i)
        {
            wrtc_fec_receiver_repair(r, rep[go].d, (size_t)rep[go].n);
            go++;
        }
        uint8_t b[WRTC_FEC_PACKET_MAX];
        int k;
        while ((k = wrtc_fec_receiver_recovered(r, b, sizeof b)) > 0)
        {
            int j = (uint16_t)(wrtc_be16(b + 2) - 65000);
            (*recovered_total)++;
            if (j < 0 || j >= n || !lost[j] || ok[j]) continue;
            if (k == m[j].n && memcmp(b, m[j].d, (size_t)k) == 0) { ok[j] = 1; good++; g_when[j] = i; }
            else (*wrong)++;
        }
    }
    free(ok);
    wrtc_fec_receiver_destroy(r);
    return good;
}

static Pac* g_m;
static Pac* g_rep;
static uint8_t* g_lost;

static int prepare(void)
{
    if (!g_m) g_m = (Pac*)malloc(sizeof(Pac) * NMAX);
    if (!g_rep) g_rep = (Pac*)malloc(sizeof(Pac) * NMAX);
    if (!g_lost) g_lost = (uint8_t*)malloc(NMAX);
    return g_m && g_rep && g_lost;
}

void test_fec_format_of_rfc8627(TestResult* r)
{
    /* 4 pacotes com L = 4, D = 0: um reparo, com cabecalho RTP (V=2, CC=1, CSRC = SSRC
     * protegido, PT e SSRC do reparo), cabecalho FEC (R=0, F=1, SN base, L=4, D=0) e cada campo
     * igual ao XOR calculado aqui (2 primeiros bytes, tamanho - 12, timestamp, carga com zeros ate
     * a maior); com D = 3: linhas com D=1 e, no fim do bloco de 12, 4 colunas com D=3 */
    t_start(r);
    T_ASSERT(r, prepare(), "memory");
    g_s = 7;
    int nr = generate(g_m, 4, g_rep, 16, 4, 0);
    T_ASSERT(r, nr == 1, "4 packets with L = 4: %d repair(s), expected 1", nr);
    const uint8_t* p = g_rep[0].d;
    const uint8_t* f = p + 16;
    T_ASSERT(r, p[0] == 0x81 && (p[1] & 0x7F) == 115 && wrtc_be32(p + 8) == SFEC && wrtc_be32(p + 12) == SSRC, "repair RTP header");
    T_ASSERT(r, (f[0] >> 6) == 1 && wrtc_be16(f + 8) == 65000 && f[10] == 4 && f[11] == 0, "cabecalho FEC: R F = %d, SN %u, L %u, D %u", f[0] >> 6, wrtc_be16(f + 8), f[10], f[11]);
    uint8_t x[8 + WRTC_FEC_PACKET_MAX];
    memset(x, 0, sizeof x);
    size_t largest = 0;
    for (int i = 0; i < 4; i++)
    {
        const uint8_t* m = g_m[i].d;
        size_t n = (size_t)g_m[i].n;
        x[0] ^= m[0]; x[1] ^= m[1];
        x[2] ^= (uint8_t)((n - 12) >> 8); x[3] ^= (uint8_t)(n - 12);
        for (int k = 0; k < 4; k++) x[4 + k] ^= m[4 + k];
        for (size_t k = 12; k < n; k++) x[8 + k - 12] ^= m[k];
        if (n - 12 > largest) largest = n - 12;
    }
    T_ASSERT(r, (f[0] & 0x3F) == (x[0] & 0x3F) && f[1] == x[1] && memcmp(f + 2, x + 2, 6) == 0, "recoverable FEC header fields differ from the XOR");
    T_ASSERT(r, g_rep[0].n == (int)(28 + largest) && memcmp(f + 12, x + 8, largest) == 0, "repair payload: %d bytes, expected %zu and equal to the XOR", g_rep[0].n - 28, largest);
    nr = generate(g_m, 12, g_rep, 32, 4, 3);
    int lines = 0, columns = 0, order_ok = 1;
    for (int i = 0; i < nr; i++)
    {
        const uint8_t* ff = g_rep[i].d + 16;
        if (ff[11] == 1) { lines++; if (columns) order_ok = 0; }
        else if (ff[11] == 3 && ff[10] == 4) columns++;
    }
    T_ASSERT(r, lines == 3 && columns == 4 && order_ok, "4 x 3 block: %d rows (D=1) and %d columns (D=3), columns after rows %d", lines, columns, order_ok);
    WrtcFecConfig c;
    memset(&c, 0, sizeof c);
    c.ssrc_fec = 1; c.L = 4; c.D = 1;
    T_ASSERT(r, wrtc_fec_generator_create(&c) == NULL, "D = 1 is not a configuration (it only appears in the header)");
}

void test_fec_one_per_line(TestResult* r)
{
    /* L = 10 so linhas, 1000 pacotes, 1 perdido em cada linha (posicao sorteada): todos
     * recuperados identicos (tamanhos diferentes, extensao, preenchimento, marcador) */
    t_start(r);
    T_ASSERT(r, prepare(), "memory");
    g_s = 11;
    int n = 1000, nr = generate(g_m, n, g_rep, NMAX, 10, 0);
    memset(g_lost, 0, (size_t)n);
    int lost_count = 0;
    for (int l = 0; l < n / 10; l++) { g_lost[l * 10 + (int)(draws() % 10)] = 1; lost_count++; }
    int wrong, total;
    int good = receive(g_m, n, g_rep, nr, g_lost, &wrong, &total);
    T_ASSERT(r, nr == 100, "repairs %d, expected 100 (+10%%)", nr);
    T_ASSERT(r, good == lost_count && wrong == 0, "recovered %d of %d (wrong %d)", good, lost_count, wrong);
}

void test_fec_burst_per_column(TestResult* r)
{
    /* L = 10, D = 5 (sobrecarga de 15 reparos por 50, +30%): uma rajada de 10 pacotes seguidos
     * por bloco (uma linha inteira) e recuperada pelas colunas; uma de 11 tambem, pela iteracao (as
     * colunas recuperam 9, e as duas linhas recuperam os 2 da coluna que perdeu dois). Com 12 o
     * 2-D chega ao limite: sobram 2 a 4 por rajada -- o teste confere ao menos 8 de 12 e nenhum
     * recuperado errado */
    t_start(r);
    T_ASSERT(r, prepare(), "memory");
    g_s = 13;
    int n = 1000, nr = generate(g_m, n, g_rep, NMAX, 10, 5);
    T_ASSERT(r, nr == 300, "repairs %d, expected 300 (+30%%)", nr);
    for (int tam = 10; tam <= 12; tam++)
    {
        memset(g_lost, 0, (size_t)n);
        int lost_count = 0;
        for (int b = 0; b < n / 50; b++)
        {
            int ini = b * 50 + (int)(draws() % (unsigned)(50 - tam));
            for (int k = 0; k < tam; k++) { g_lost[ini + k] = 1; lost_count++; }
        }
        int wrong, total;
        int good = receive(g_m, n, g_rep, nr, g_lost, &wrong, &total);
        if (tam <= 11) T_ASSERT(r, good == lost_count && wrong == 0, "burst of %d: recovered %d of %d (wrong %d)", tam, good, lost_count, wrong);
        else T_ASSERT(r, good >= 8 * (n / 50) && wrong == 0, "burst of 12: recovered %d of %d (expected at least 8 per burst, wrong %d)", good, lost_count, wrong);
        int tarde = 0;
        for (int j = 0; j < n && tam <= 11; j++) if (g_lost[j] && g_when[j] > (j / 50) * 50 + 49) tarde++;
        T_ASSERT(r, tarde == 0, "burst of %d: %d recovered only after the end of the block (the 2-D iteration must solve right away)", tam, tarde);
    }
}

/* Perda de Gilbert-Elliott: estado bom (perda pb) e ruim (perda pr), troca com p e q. */
static void losses(uint8_t* v, int n, double rate, int burst)
{
    int bad = 0;
    for (int i = 0; i < n; i++)
    {
        double u = (draws() % 1000000) / 1000000.0;
        if (!burst) { v[i] = u < rate; continue; }
        double pr = 0.5, p = rate / (pr - rate + 1e-9) * 0.25, q = 0.25;   /* media ~ taxa, rajadas de ~4 */
        double t = (draws() % 1000000) / 1000000.0;
        if (bad) { if (t < q) bad = 0; } else if (t < p) bad = 1;
        v[i] = bad ? u < pr : 0;
    }
}

void test_fec_matriz_of_losses(TestResult* r)
{
    /* 4000 pacotes, perda aleatoria e em rajada (1, 5, 10, 20%), com L=10 so linhas e com
     * L=10 x D=5: o que sobra perdido depois do FEC, e nenhum recuperado errado. Com perda ate 5%
     * aleatoria o 1-D tem de recuperar a maior parte; o 2-D tem de ser melhor que o 1-D em rajada */
    static const double RATE[] = { 0.01, 0.05, 0.10, 0.20 };
    char line[700];
    size_t pos = 0;
    t_start(r);
    T_ASSERT(r, prepare(), "memory");
    int n = NMAX;
    double rest[2][2][4];
    for (int mode = 0; mode < 2; mode++)
    {
        g_s = 17;
        int nr = generate(g_m, n, g_rep, NMAX, 10, mode ? 5 : 0);
        for (int raj = 0; raj < 2; raj++)
            for (int t = 0; t < 4; t++)
            {
                g_s = 1000u + (uint32_t)(raj * 10 + t);
                losses(g_lost, n, RATE[t], raj);
                int lost_count = 0;
                for (int i = 0; i < n; i++) lost_count += g_lost[i];
                int wrong, total;
                int good = receive(g_m, n, g_rep, nr, g_lost, &wrong, &total);
                T_ASSERT(r, wrong == 0, "%s %s %.0f%%: %d wrong recovered", mode ? "2-D" : "1-D", raj ? "rajada" : "aleatoria", RATE[t] * 100, wrong);
                rest[mode][raj][t] = lost_count ? 100.0 * (lost_count - good) / n : 0;
                pos += (size_t)snprintf(line + pos, sizeof line - pos, "%s%s %s %.0f%%: %.2f%% (of %.2f%%)", pos ? "; " : "",
                                        mode ? "2-D" : "1-D", raj ? "raj" : "ale", RATE[t] * 100, rest[mode][raj][t], 100.0 * lost_count / n);
            }
    }
    printf("loss left after FEC: %s\n", line);
    T_ASSERT(r, rest[0][0][0] < 0.2 && rest[0][0][1] < 2.0, "1-D with 1%% and 5%% random loss should recover almost everything: %s", line);
    T_ASSERT(r, rest[1][1][1] < rest[0][1][1] && rest[1][1][2] < rest[0][1][2], "2-D should leave less than 1-D in bursts: %s", line);
}

void test_fec_without_repair_e_corrupted(TestResult* r)
{
    /* sem reparos nada e recuperado; reparos de outro SSRC sao ignorados; 20 000 reparos
     * corrompidos (cabecalho e carga sorteados) nao quebram e nunca produzem um pacote igual ao
     * perdido de verdade por acaso -- e o que sai tem cabecalho RTP valido do SSRC protegido */
    t_start(r);
    T_ASSERT(r, prepare(), "memory");
    g_s = 19;
    int n = 200, nr = generate(g_m, n, g_rep, NMAX, 10, 0);
    memset(g_lost, 0, (size_t)n);
    for (int i = 0; i < n; i += 10) g_lost[i] = 1;
    int wrong, total;
    T_ASSERT(r, receive(g_m, n, g_rep, 0, g_lost, &wrong, &total) == 0 && total == 0, "without repairs there is nothing to recover");
    WrtcFecReceiver* rx = wrtc_fec_receiver_create(SSRC, SFEC, 256);
    T_ASSERT(r, rx != NULL, "create");
    for (int i = 0; i < n; i++) if (!g_lost[i]) wrtc_fec_receiver_media(rx, g_m[i].d, (size_t)g_m[i].n);
    uint8_t c[WRTC_FEC_PACKET_MAX + 64];
    /* reparo valido, mas de outro fluxo protegido (CSRC) ou de outro fluxo de reparo (SSRC) */
    memcpy(c, g_rep[0].d, (size_t)g_rep[0].n);
    wrtc_put_be32(c + 12, SSRC ^ 1);
    wrtc_fec_receiver_repair(rx, c, (size_t)g_rep[0].n);
    memcpy(c, g_rep[0].d, (size_t)g_rep[0].n);
    wrtc_put_be32(c + 8, SFEC ^ 1);
    wrtc_fec_receiver_repair(rx, c, (size_t)g_rep[0].n);
    T_ASSERT(r, wrtc_fec_receiver_counters(rx)->ignored == 2 && wrtc_fec_receiver_recovered(rx, c, sizeof c) == 0,
             "a repair of another stream should be ignored (ignored %lld)", wrtc_fec_receiver_counters(rx)->ignored);
    {
        /* o reparo da primeira linha (falta so o pacote 0), com o tamanho recuperado trocado por
         * um maior que a carga de reparo: inconsistente, nada sai */
        long long before = wrtc_fec_receiver_counters(rx)->malformed;
        memcpy(c, g_rep[0].d, (size_t)g_rep[0].n);
        uint16_t others = 0;                                  /* XOR dos tamanhos que chegaram (1 a 9) */
        for (int i = 1; i < 10; i++) others ^= (uint16_t)(g_m[i].n - 12);
        wrtc_put_be16(c + 16 + 2, (uint16_t)((g_rep[0].n - 28 + 1) ^ others));   /* recupera um tamanho 1 maior que a carga */
        wrtc_fec_receiver_repair(rx, c, (size_t)g_rep[0].n);
        int left = wrtc_fec_receiver_recovered(rx, c, sizeof c);
        T_ASSERT(r, left == 0 && wrtc_fec_receiver_counters(rx)->malformed == before + 1,
                 "a repair larger than the payload should be refused (came out %d)", left);
    }
    int leftCount = 0, invalid = 0;
    for (int i = 0; i < 20000; i++)
    {
        int k = (int)(draws() % (unsigned)nr);
        memcpy(c, g_rep[k].d, (size_t)g_rep[k].n);
        int cn = g_rep[k].n;
        int swaps = 1 + (int)(draws() % 4);
        for (int t = 0; t < swaps; t++) c[16 + draws() % (unsigned)(cn - 16)] ^= (uint8_t)(1 + draws() % 255);
        if (draws() % 5 == 0) cn = (int)(draws() % (unsigned)cn);
        wrtc_fec_receiver_repair(rx, c, (size_t)cn);
        uint8_t b[WRTC_FEC_PACKET_MAX];
        int q;
        while ((q = wrtc_fec_receiver_recovered(rx, b, sizeof b)) > 0)
        {
            leftCount++;
            if (q < 12 || (b[0] >> 6) != 2 || wrtc_be32(b + 8) != SSRC) invalid++;
        }
    }
    const WrtcFecCounters* ct = wrtc_fec_receiver_counters(rx);
    long long malformed = ct->malformed;
    wrtc_fec_receiver_destroy(rx);
    T_ASSERT(r, invalid == 0, "%d recovered packet(s) without a valid RTP header of the protected SSRC", invalid);
    T_ASSERT(r, malformed > 0, "cut repairs should count as malformed");
    (void)leftCount;
}

void test_fec_by_reception_without_nack(TestResult* r)
{
    /* fluxo sem NACK (audio: cada pacote e um quadro), 600 pacotes com 1 perdido por linha de 10:
     * com o FEC entre a rede e a recepcao chegam os 600, na ordem; sem ele, 540 */
    t_start(r);
    T_ASSERT(r, prepare(), "memory");
    g_s = 23;
    int n = 600, nr = generate(g_m, n, g_rep, NMAX, 10, 0);
    memset(g_lost, 0, (size_t)n);
    for (int l = 0; l < n / 10; l++) g_lost[l * 10 + 4] = 1;
    int frames[2] = { 0, 0 };
    for (int with = 0; with < 2; with++)
    {
        WrtcReceiverConfig rc;
        memset(&rc, 0, sizeof rc);
        rc.format = WRTC_FMT_OPUS;
        rc.ssrc = SSRC; rc.pt = 100; rc.clock_rate = 90000;
        WrtcReceiver* rec = wrtc_receiver_create(&rc);
        WrtcFecReceiver* fx = wrtc_fec_receiver_create(SSRC, SFEC, 256);
        T_ASSERT(r, rec && fx, "create");
        uint64_t now = 1000000;
        int go = 0;
        for (int i = 0; i < n; i++)
        {
            now += 1000;
            if (!g_lost[i]) { wrtc_receiver_rtp(rec, g_m[i].d, (size_t)g_m[i].n, now); if (with) wrtc_fec_receiver_media(fx, g_m[i].d, (size_t)g_m[i].n); }
            while (with && go < nr && (uint16_t)(wrtc_be16(g_rep[go].d + 24) - 65000) + 9 <= i) { wrtc_fec_receiver_repair(fx, g_rep[go].d, (size_t)g_rep[go].n); go++; }
            uint8_t b[WRTC_FEC_PACKET_MAX];
            int k;
            while (with && (k = wrtc_fec_receiver_recovered(fx, b, sizeof b)) > 0) wrtc_receiver_rtp(rec, b, (size_t)k, now);
            WrtcFrame q;
            while (wrtc_receiver_frame(rec, now, &q) == 1) frames[with]++;
        }
        now += 2000000;
        WrtcFrame q;
        while (wrtc_receiver_frame(rec, now, &q) == 1) frames[with]++;
        wrtc_fec_receiver_destroy(fx);
        wrtc_receiver_destroy(rec);
    }
    T_ASSERT(r, frames[1] == n && frames[0] == n - n / 10, "frames: %d with FEC (expected %d), %d without (expected %d)", frames[1], n, frames[0], n - n / 10);
}

/* Poe no reparo um bloco de extensao de 1 byte (RFC 8285) com um elemento de 4 bytes, como o CRC
 * do modo verificado da sessao direta: +12 bytes depois do CSRC. */
static void put_extension(Pac* p)
{
    static const uint8_t block[12] = { 0xBE, 0xDE, 0x00, 0x02, 0x53, 0xA1, 0xB2, 0xC3, 0xD4, 0x00, 0x00, 0x00 };
    memmove(p->d + 28, p->d + 16, (size_t)p->n - 16);
    memcpy(p->d + 16, block, sizeof block);
    p->d[0] |= 0x10;
    p->n += 12;
}

void test_fec_repair_with_extension(TestResult* r)
{
    /* o reparo pode chegar com extensao no cabecalho (o CRC do modo verificado da sessao direta):
     * o receptor pula a extensao. Todo reparo ganha um bloco com um elemento de 4 bytes; com 1
     * perda por linha (L=10), as 20 voltam identicas. Extensao que passa do fim do pacote e
     * recusada como malformada */
    t_start(r);
    T_ASSERT(r, prepare(), "memory");
    g_s = 21;
    int n = 200;
    int nr = generate(g_m, n, g_rep, NMAX, 10, 0);
    T_ASSERT(r, nr == 20, "repairs generated: %d (expected 20)", nr);
    for (int i = 0; i < nr; i++) put_extension(&g_rep[i]);
    memset(g_lost, 0, (size_t)n);
    for (int i = 3; i < n; i += 10) g_lost[i] = 1;
    int wrong = 0, total = 0;
    int good = receive(g_m, n, g_rep, nr, g_lost, &wrong, &total);
    T_ASSERT(r, good == 20 && wrong == 0, "with extension in the repair: %d of 20 recovered, %d wrong", good, wrong);
    WrtcFecReceiver* rx = wrtc_fec_receiver_create(SSRC, SFEC, 64);
    T_ASSERT(r, rx != NULL, "receiver");
    Pac p = g_rep[0];
    wrtc_put_be16(p.d + 18, 0x4000);                          /* bloco de 64 KB num pacote pequeno */
    int k = wrtc_fec_receiver_repair(rx, p.d, (size_t)p.n);
    long long mal = wrtc_fec_receiver_counters(rx)->malformed;
    wrtc_fec_receiver_destroy(rx);
    T_ASSERT(r, k == WRTC_ERROR_FORMAT && mal == 1, "extension past the end: %d, malformed %lld", k, mal);
}
