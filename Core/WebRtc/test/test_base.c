//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Base (etapa 1.1): bytes com limite, CRC, contadores que dao a volta, relogios,
//  temporizadores, enderecos, UDP e TCP.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "base/wrtc_bytes.h"
#include "base/wrtc_crc.h"
#include "base/wrtc_seq.h"
#include "base/wrtc_time.h"
#include "base/wrtc_timer.h"
#include "base/wrtc_udp.h"
#include "base/wrtc_tcp.h"
#include "base/wrtc_log.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

/* ------------------------------------------------------------------ CRC */

void test_base_crc32_vectors(TestResult* r)
{
    t_start(r);
    const char* s = "123456789";
    T_ASSERT(r, wrtc_crc32(0, s, 9) == 0xCBF43926u, "CRC32(\"123456789\") = %08X, expected CBF43926", wrtc_crc32(0, s, 9));
    T_ASSERT(r, wrtc_crc32(0, s, 0) == 0, "CRC32 of empty should be 0");
    uint32_t enc = wrtc_crc32(wrtc_crc32(0, s, 4), s + 4, 5);
    T_ASSERT(r, enc == 0xCBF43926u, "chained CRC32 (4+5 bytes) = %08X", enc);
}

void test_base_crc32c_vectors(TestResult* r)
{
    uint8_t b[32];
    t_start(r);
    T_ASSERT(r, wrtc_crc32c(0, "123456789", 9) == 0xE3069283u, "CRC32c(\"123456789\") = %08X, expected E3069283", wrtc_crc32c(0, "123456789", 9));
    /* RFC 3720, apendice B.4 */
    memset(b, 0, 32);
    T_ASSERT(r, wrtc_crc32c(0, b, 32) == 0x8A9136AAu, "CRC32c 32 zeros = %08X (RFC 3720: 8A9136AA)", wrtc_crc32c(0, b, 32));
    memset(b, 0xFF, 32);
    T_ASSERT(r, wrtc_crc32c(0, b, 32) == 0x62A8AB43u, "CRC32c 32 x FF = %08X (RFC 3720: 62A8AB43)", wrtc_crc32c(0, b, 32));
    for (int i = 0; i < 32; i++) b[i] = (uint8_t)i;
    T_ASSERT(r, wrtc_crc32c(0, b, 32) == 0x46DD794Eu, "CRC32c 00..1F = %08X (RFC 3720: 46DD794E)", wrtc_crc32c(0, b, 32));
    for (int i = 0; i < 32; i++) b[i] = (uint8_t)(31 - i);
    T_ASSERT(r, wrtc_crc32c(0, b, 32) == 0x113FDB5Cu, "CRC32c 1F..00 = %08X (RFC 3720: 113FDB5C)", wrtc_crc32c(0, b, 32));
}

/* CRC32c bit a bit, direto da definicao (polinomio refletido 0x82F63B78): a referencia independente. */
static uint32_t crc32c_bit(uint32_t crc, const uint8_t* p, size_t n)
{
    crc = ~crc;
    while (n--)
    {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
    }
    return ~crc;
}

void test_base_crc32c_paths(TestResult* r)
{
    /* a do processador (quando ha) e a da tabela dao o mesmo que a definicao: tamanhos de 0 a 300 e
     * grandes, comecando em cada alinhamento de 8, e encadeadas cortando em qualquer ponto */
    static uint8_t b[70000 + 8];
    t_start(r);
    uint32_t x = 0x9E3779B9u;
    for (size_t i = 0; i < sizeof b; i++) { x = x * 1103515245u + 12345u; b[i] = (uint8_t)(x >> 16); }
    static const size_t LARGE[] = { 1199, 1200, 1500, 4096, 65535, 70000 };
    int errors = 0, cases = 0;
    for (int al = 0; al < 8; al++)
    {
        for (size_t n = 0; n <= 300 + 6; n++)
        {
            size_t t = n <= 300 ? n : LARGE[n - 301];
            uint32_t ref = crc32c_bit(0, b + al, t);
            cases++;
            if (wrtc_crc32c(0, b + al, t) != ref || wrtc_crc32c_table(0, b + al, t) != ref) { errors++; continue; }
            size_t cut = t ? (size_t)(x = x * 1103515245u + 12345u) % (t + 1) : 0;
            if (wrtc_crc32c(wrtc_crc32c(0, b + al, cut), b + al + cut, t - cut) != ref) errors++;
        }
    }
    T_ASSERT(r, !errors, "%d of %d results differ from the definition (by CPU: %d)", errors, cases, wrtc_crc32c_by_hardware());
    if (getenv("WRTC_TEST_VERBOSE"))
    {
        /* vazao das duas (16 MB cada) */
        double mbs[2];
        for (int k = 0; k < 2; k++)
        {
            uint64_t t0 = wrtc_now_us();
            uint32_t c = 0;
            for (int i = 0; i < 256; i++) c = k ? wrtc_crc32c_table(c, b, 65536) : wrtc_crc32c(c, b, 65536);
            uint64_t us = wrtc_now_us() - t0;
            mbs[k] = us ? 16.0 * 1e6 / (double)us : 0;
            if (c == 0x12345678u) printf(" ");               /* nao deixa o compilador tirar a conta */
        }
        printf("  CRC32c by the processor: %s; %.0f MB/s (table: %.0f MB/s)\n", wrtc_crc32c_by_hardware() ? "sim" : "no", mbs[0], mbs[1]);
    }
}

/* ------------------------------------------------------------------ bytes */

void test_base_reader_never_passes_of_end(TestResult* r)
{
    static const uint8_t d[5] = { 0x01, 0x02, 0x03, 0x04, 0x05 };
    WrtcReader l;
    t_start(r);
    wrtc_reader_init(&l, d, sizeof d);
    T_ASSERT(r, wrtc_read_u32(&l) == 0x01020304u && l.error == WRTC_OK, "u32 at the start");
    T_ASSERT(r, wrtc_reader_remaining(&l) == 1, "1 byte should remain");
    T_ASSERT(r, wrtc_read_u16(&l) == 0 && l.error == WRTC_ERROR_SHORT, "u16 with 1 byte left had to fail");
    T_ASSERT(r, l.pos == 4, "a failed read cannot advance (pos=%zu)", l.pos);
    T_ASSERT(r, wrtc_read_u8(&l) == 0, "after the error everything returns 0 (byte 0x05 exists, but the error is sticky)");
    T_ASSERT(r, wrtc_reader_remaining(&l) == 0 && wrtc_read_ref(&l, 1) == NULL && wrtc_reader_skip(&l, 0) != WRTC_OK, "error state");

    wrtc_reader_init(&l, d, sizeof d);
    T_ASSERT(r, wrtc_read_ref(&l, 5) == d && l.error == WRTC_OK && wrtc_reader_remaining(&l) == 0, "reading exactly to the end is valid");
    wrtc_reader_init(&l, d, sizeof d);
    T_ASSERT(r, wrtc_read_ref(&l, (size_t)-1) == NULL && l.error, "huge size (arithmetic overflow) must fail");
    wrtc_reader_init(&l, NULL, 100);
    T_ASSERT(r, wrtc_read_u8(&l) == 0 && l.error, "a null buffer with a size cannot be read");
}

void test_base_writer_never_passes_of_end(TestResult* r)
{
    uint8_t b[8];
    WrtcWriter e;
    t_start(r);
    memset(b, 0xEE, sizeof b);
    wrtc_writer_init(&e, b, 7);                      /* o byte 7 e sentinela */
    wrtc_write_u32(&e, 0xA1B2C3D4u);
    wrtc_write_u16(&e, 0x1122);
    T_ASSERT(r, e.error == WRTC_OK && e.pos == 6, "6 bytes fit in 7");
    wrtc_write_u16(&e, 0x3344);
    T_ASSERT(r, e.error == WRTC_ERROR_SHORT && e.pos == 6, "u16 with 1 free byte had to fail without advancing");
    T_ASSERT(r, b[6] == 0xEE && b[7] == 0xEE, "a failed write cannot touch memory");
    wrtc_writer_init(&e, b, 7);
    wrtc_write_u32(&e, 0);
    wrtc_write_u16_at(&e, 1, 0xBEEF);
    T_ASSERT(r, e.error == WRTC_OK && b[1] == 0xBE && b[2] == 0xEF, "rewrite of an already written field");
    wrtc_write_u32_at(&e, 2, 1);
    T_ASSERT(r, e.error == WRTC_ERROR_SHORT, "a rewrite past what was written must fail");
}

void test_base_big_endian_there_e_return(TestResult* r)
{
    static const uint8_t expected[24] = { 0x7F, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xDE, 0xAD, 0xBE, 0xEF,
                                          0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08 };
    uint8_t b[24];
    WrtcWriter e;
    WrtcReader l;
    t_start(r);
    wrtc_writer_init(&e, b, sizeof b);
    wrtc_write_u8(&e, 0x7F);
    wrtc_write_u16(&e, 0x1234);
    wrtc_write_u24(&e, 0x56789A);
    wrtc_write_u32(&e, 0xDEADBEEFu);
    wrtc_write_u48(&e, 0x0123456789ABULL);
    wrtc_write_u64(&e, 0x0102030405060708ULL);
    T_ASSERT(r, e.error == WRTC_OK && e.pos == 24, "24-byte write");
    T_ASSERT(r, memcmp(b, expected, 24) == 0, "network order bytes differ from expected");
    wrtc_reader_init(&l, b, sizeof b);
    T_ASSERT(r, wrtc_read_u8(&l) == 0x7F && wrtc_read_u16(&l) == 0x1234 && wrtc_read_u24(&l) == 0x56789A &&
                wrtc_read_u32(&l) == 0xDEADBEEFu && wrtc_read_u48(&l) == 0x0123456789ABULL &&
                wrtc_read_u64(&l) == 0x0102030405060708ULL && l.error == WRTC_OK, "read back");
}

/* ------------------------------------------------------------------ contadores com volta */

void test_base_sequence_da_a_return(TestResult* r)
{
    WrtcUnwrap d;
    t_start(r);
    wrtc_unwrap_init(&d);
    T_ASSERT(r, wrtc_unwrap16(&d, 65534) == 65534, "first value");
    T_ASSERT(r, wrtc_unwrap16(&d, 65535) == 65535, "65535");
    T_ASSERT(r, wrtc_unwrap16(&d, 0) == 65536, "0 after 65535 should become 65536");
    T_ASSERT(r, wrtc_unwrap16(&d, 1) == 65537, "1 -> 65537");
    T_ASSERT(r, wrtc_unwrap16(&d, 65535) == 65535, "a late one from before the wrap goes back to the right place");
    T_ASSERT(r, wrtc_unwrap16(&d, 2) == 65538, "after the late one, counting continues");
    int64_t v = 65538;
    for (int i = 0; i < 300000; i++) { v += 7; int64_t got = wrtc_unwrap16(&d, (uint16_t)v); if (got != v) { T_ASSERT(r, 0, "wrap number %d: %lld != %lld", i, (long long)got, (long long)v); } }

    wrtc_unwrap_init(&d);
    T_ASSERT(r, wrtc_unwrap16(&d, 5) == 5, "start at 5");
    T_ASSERT(r, wrtc_unwrap16(&d, 65530) == -6, "a packet before the first is negative, does not jump 65 thousand");

    T_ASSERT(r, wrtc_seq16_before(65535, 0) && !wrtc_seq16_before(0, 65535), "65535 comes before 0");
    T_ASSERT(r, wrtc_seq16_before(100, 101) && !wrtc_seq16_before(101, 101), "simple order");
}

void test_base_timestamp_da_a_return(TestResult* r)
{
    WrtcUnwrap d;
    t_start(r);
    wrtc_unwrap_init(&d);
    T_ASSERT(r, wrtc_unwrap32(&d, 0xFFFFFF00u) == 0xFFFFFF00LL, "start near the end");
    T_ASSERT(r, wrtc_unwrap32(&d, 0x00000100u) == 0x100000100LL, "32-bit timestamp wrap");
    /* 14 h de video a 90 kHz em passos de 1 quadro a 30 fps: nunca regride */
    wrtc_unwrap_init(&d);
    int64_t t = 0;
    for (int i = 0; i < 14 * 3600 * 30; i++)
    {
        t += 3000;
        if (wrtc_unwrap32(&d, (uint32_t)t) != t) { T_ASSERT(r, 0, "went backwards at frame %d (t=%lld)", i, (long long)t); }
    }
    T_ASSERT(r, t > 0xFFFFFFFFLL, "the test must pass the wrap (t=%lld)", (long long)t);
    T_ASSERT(r, wrtc_seq32_before(0xFFFFFFF0u, 0x10u), "0xFFFFFFF0 comes before 0x10");
}

/* ------------------------------------------------------------------ relogios */

void test_base_relogios_consistent(TestResult* r)
{
    t_start(r);
    uint64_t a = wrtc_now_us(), b;
    for (int i = 0; i < 1000; i++) { b = wrtc_now_us(); T_ASSERT(r, b >= a, "monotonic clock went back %llu -> %llu", (unsigned long long)a, (unsigned long long)b); a = b; }
    uint64_t t0 = wrtc_now_us();
    wrtc_sleep_ms(20);
    uint64_t dt = wrtc_now_us() - t0;
    T_ASSERT(r, dt >= 15000 && dt < 2000000, "dormir 20 ms mediu %llu us", (unsigned long long)dt);

    int64_t unix_s = (int64_t)(wrtc_unix_us() / 1000000ULL);
    int64_t the_value = (int64_t)time(NULL);
    T_ASSERT(r, unix_s - the_value <= 2 && the_value - unix_s <= 2, "wall clock %lld x time() %lld", (long long)unix_s, (long long)the_value);

    uint64_t ntp = wrtc_ntp_now();
    int64_t ntp_s = (int64_t)(ntp >> 32);
    T_ASSERT(r, ntp_s - (the_value + (int64_t)WRTC_NTP_UNIX_DELTA) <= 2 && (the_value + (int64_t)WRTC_NTP_UNIX_DELTA) - ntp_s <= 2, "NTP = Unix + 2208988800 s");
    static const uint64_t cases[] = { 0ULL, 1ULL, 999999ULL, 1760000000123456ULL, 2085978495999999ULL };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
    {
        uint64_t u = cases[i] + 0ULL;
        uint64_t run_loop = wrtc_unix_us_from_ntp(wrtc_ntp_from_unix_us(u));
        T_ASSERT(r, run_loop == u, "NTP round trip lost precision: %llu -> %llu", (unsigned long long)u, (unsigned long long)run_loop);
    }
}

/* ------------------------------------------------------------------ temporizadores */

typedef struct { int order[16]; int n; WrtcTimers* t; } Registry;
typedef struct { Registry* reg; int label; } Mark;

static void mark(void* ctx, uint64_t now)
{
    Mark* m = (Mark*)ctx; (void)now;
    if (m->reg->n < 16) m->reg->order[m->reg->n++] = m->label;
}

static Mark g_reschedule;
static void reschedule_to_now(void* ctx, uint64_t now)
{
    Mark* m = (Mark*)ctx;
    mark(ctx, now);
    wrtc_timer_schedule(m->reg->t, now, mark, &g_reschedule);   /* mesmo prazo: fica para a proxima chamada */
}

void test_base_timers_in_order(TestResult* r)
{
    Registry reg;
    Mark m[6];
    t_start(r);
    memset(&reg, 0, sizeof reg);
    WrtcTimers* t = wrtc_timers_create();
    T_ASSERT(r, t != NULL, "cria");
    reg.t = t;
    static const uint64_t deadlines[5] = { 50, 10, 30, 10, 20 };
    uint32_t ids[5];
    for (int i = 0; i < 5; i++) { m[i].reg = &reg; m[i].label = i; ids[i] = wrtc_timer_schedule(t, deadlines[i], mark, &m[i]); }
    T_ASSERT(r, wrtc_timers_next(t) == 10, "next deadline should be 10");
    T_ASSERT(r, wrtc_timer_cancel(t, ids[2]) == 1, "cancel the one with deadline 30");
    T_ASSERT(r, wrtc_timer_cancel(t, ids[2]) == 0 && wrtc_timer_cancel(t, 0) == 0 && wrtc_timer_cancel(t, 9999) == 0, "cancelling one that is not pending returns 0");
    T_ASSERT(r, wrtc_timers_trigger(t, 25) == 3, "up to 25 fire 3");
    T_ASSERT(r, reg.n == 3 && reg.order[0] == 1 && reg.order[1] == 3 && reg.order[2] == 4, "expected order 1,3,4 (equal deadlines in scheduling order); got %d,%d,%d", reg.order[0], reg.order[1], reg.order[2]);
    T_ASSERT(r, wrtc_timers_pending(t) == 1 && wrtc_timers_next(t) == 50, "the 50 one remains");

    /* callback que se reagenda para "agora" nao prende a chamada */
    m[5].reg = &reg; m[5].label = 9;
    g_reschedule.reg = &reg; g_reschedule.label = 10;
    wrtc_timer_schedule(t, 60, reschedule_to_now, &m[5]);
    T_ASSERT(r, wrtc_timers_trigger(t, 100) == 2, "fires the 50 and the 60 ones (the rescheduled one stays for later)");
    T_ASSERT(r, wrtc_timers_trigger(t, 100) == 1 && reg.order[reg.n - 1] == 10, "the rescheduled one fires on the next call");
    T_ASSERT(r, wrtc_timers_next(t) == UINT64_MAX, "empty queue");

    /* 2000 prazos aleatorios saem em ordem nao decrescente */
    srand(12345);
    for (int i = 0; i < 2000; i++) wrtc_timer_schedule(t, (uint64_t)(rand() % 100000), mark, &m[0]);
    uint64_t ant = 0;
    while (wrtc_timers_pending(t))
    {
        uint64_t p = wrtc_timers_next(t);
        T_ASSERT(r, p >= ant, "deadline %llu came out after %llu", (unsigned long long)p, (unsigned long long)ant);
        ant = p;
        wrtc_timers_trigger(t, p);
    }
    for (int i = 0; i < 5; i++) wrtc_timer_schedule(t, 1000 + (uint64_t)i, mark, &m[0]);
    wrtc_timers_destroy(t);      /* destruir com pendentes libera tudo (o executor confere) */
}

/* ------------------------------------------------------------------ enderecos e UDP */

void test_base_address_text(TestResult* r)
{
    WrtcAddress a, b;
    char s[WRTC_ADDRESS_TEXT_MAX];
    t_start(r);
    T_ASSERT(r, wrtc_address_from_text(&a, "192.168.0.10", 5000) == WRTC_OK && a.family == 4, "IPv4");
    T_ASSERT(r, wrtc_address_text(&a, s, sizeof s) == WRTC_OK && strcmp(s, "192.168.0.10:5000") == 0, "IPv4 text: %s", s);
    T_ASSERT(r, wrtc_address_from_text(&b, "::1", 3478) == WRTC_OK && b.family == 6, "IPv6");
    T_ASSERT(r, wrtc_address_text(&b, s, sizeof s) == WRTC_OK && strcmp(s, "[::1]:3478") == 0, "IPv6 text: %s", s);
    T_ASSERT(r, wrtc_address_from_text(&b, "2001:db8::abcd:12", 1) == WRTC_OK && wrtc_address_ip_text(&b, s, sizeof s) == WRTC_OK && strcmp(s, "2001:db8::abcd:12") == 0, "IPv6 comprimido: %s", s);
    T_ASSERT(r, wrtc_address_from_text(&b, "300.1.1.1", 1) == WRTC_ERROR_FORMAT && b.family == 0, "300.1.1.1 is invalid");
    T_ASSERT(r, wrtc_address_from_text(&b, "abc", 1) == WRTC_ERROR_FORMAT, "arbitrary text is invalid");
    wrtc_address_from_text(&b, "192.168.0.10", 5001);
    T_ASSERT(r, wrtc_address_same_ip(&a, &b) && !wrtc_address_equal(&a, &b), "same IP, different port");
    b.port = 5000;
    T_ASSERT(r, wrtc_address_equal(&a, &b), "equal");
}

static void switch_udp(TestResult* r, int family)
{
    WrtcAddress la, lb, ea, eb, origin;
    uint8_t env[1200], rec[1500], large[1400];
    int error = 0;
    wrtc_address_loopback(&la, family, 0);
    WrtcUdp* a = wrtc_udp_open(&la, &error);
    if (!a && family == 6) T_SKIP(r, "IPv6 unavailable on this machine (opening ::1 failed: %d)", error);
    T_ASSERT(r, a != NULL, "open socket A (%d)", error);
    WrtcUdp* b = wrtc_udp_open(&la, &error);
    T_ASSERT(r, b != NULL, "open socket B (%d)", error);
    T_ASSERT(r, wrtc_udp_local(a, &ea) == WRTC_OK && ea.port != 0 && wrtc_udp_local(b, &eb) == WRTC_OK && eb.port != 0, "portas efemeras");
    lb = eb;
    for (int i = 0; i < (int)sizeof env; i++) env[i] = (uint8_t)(i * 7 + family);
    T_ASSERT(r, wrtc_udp_receive(b, rec, sizeof rec, &origin, 0) == 0, "nothing arrived yet: must return 0 without waiting");
    T_ASSERT(r, wrtc_udp_send(a, env, sizeof env, &lb) == (int)sizeof env, "send 1200 B");
    int n = wrtc_udp_receive(b, rec, sizeof rec, &origin, 2000);
    T_ASSERT(r, n == (int)sizeof env && memcmp(env, rec, sizeof env) == 0, "received %d B differs from sent", n);
    T_ASSERT(r, wrtc_address_equal(&origin, &ea), "datagram source should be socket A");
    /* datagrama maior que o buffer: erro, nunca corte silencioso */
    memset(large, 0x5A, sizeof large);
    wrtc_udp_send(a, large, sizeof large, &lb);
    n = wrtc_udp_receive(b, rec, 100, &origin, 2000);
    T_ASSERT(r, n == WRTC_ERROR_SHORT, "1400 B datagram into a 100 buffer should give WRTC_ERROR_SHORT, gave %d", n);
    wrtc_udp_close(a);
    wrtc_udp_close(b);
}

void test_base_udp_ipv4_local(TestResult* r) { t_start(r); switch_udp(r, 4); }
void test_base_udp_ipv6_local(TestResult* r) { t_start(r); switch_udp(r, 6); }

typedef struct Captures { int n, level; char module[16], text[64]; } Captures;
static void captures(WrtcLogLevel level, const char* module, const char* text, void* u)
{
    Captures* c = (Captures*)u;
    c->n++;
    c->level = (int)level;
    snprintf(c->module, sizeof c->module, "%s", module);
    snprintf(c->text, sizeof c->text, "%s", text);
}

void test_base_log(TestResult* r)
{
    /* desligado por padrao; ate o nivel pedido vai para a funcao, com o modulo e o texto formatado;
     * acima dele nada e chamado (nem formatado); NADA desliga de novo */
    Captures c;
    memset(&c, 0, sizeof c);
    t_start(r);
    int before = wrtc_log_active(WRTC_LOG_ERROR);
    wrtc_log_define(WRTC_LOG_WARNING, captures, &c);
    wrtc_log(WRTC_LOG_ERROR, "test", "x=%d", 5);
    int error_ok = c.n == 1 && c.level == WRTC_LOG_ERROR && !strcmp(c.module, "test") && !strcmp(c.text, "x=5");
    wrtc_log(WRTC_LOG_WARNING, "test", "%s", "warning");
    wrtc_log(WRTC_LOG_INFO, "test", "%s", "info");
    wrtc_log(WRTC_LOG_DEBUG, "test", "%s", "depura");
    int filter = c.n == 2 && !strcmp(c.text, "warning") && wrtc_log_active(WRTC_LOG_WARNING) && !wrtc_log_active(WRTC_LOG_INFO) && !wrtc_log_active(WRTC_LOG_NONE);
    wrtc_log_define(WRTC_LOG_NONE, NULL, NULL);
    wrtc_log(WRTC_LOG_ERROR, "test", "%s", "nothing");
    int off = c.n == 2 && !wrtc_log_active(WRTC_LOG_ERROR);
    T_ASSERT(r, !before, "the log should start off");
    T_ASSERT(r, error_ok && filter && off, "error %d ('%s' '%s'), level filter %d (%d calls), off %d", error_ok, c.module, c.text, filter, c.n, off);
}

void test_base_udp_wait_several(TestResult* r)
{
    /* poll em 3 sockets: sem nada, o prazo vence (perto dos 30 ms pedidos); com datagrama no do
     * meio, so ele fica pronto; com dois, os dois */
    WrtcAddress l, e[3];
    WrtcUdp* u[3];
    uint8_t ready[3], buf[16];
    int error = 0;
    t_start(r);
    wrtc_address_loopback(&l, 4, 0);
    for (int i = 0; i < 3; i++) { u[i] = wrtc_udp_open(&l, &error); if (u[i]) wrtc_udp_local(u[i], &e[i]); }
    T_ASSERT(r, u[0] && u[1] && u[2], "open");
    uint64_t t0 = wrtc_now_us();
    int empty = wrtc_udp_wait(u, 3, 30, ready);
    uint64_t waited = wrtc_now_us() - t0;
    wrtc_udp_send(u[0], "x", 1, &e[1]);
    int one = wrtc_udp_wait(u, 3, 2000, ready);
    int only_o_middle = ready[0] == 0 && ready[1] == 1 && ready[2] == 0;
    WrtcAddress o;
    wrtc_udp_receive(u[1], buf, sizeof buf, &o, 0);
    wrtc_udp_send(u[1], "y", 1, &e[0]);
    wrtc_udp_send(u[1], "z", 1, &e[2]);
    wrtc_sleep_ms(20);
    int two = wrtc_udp_wait(u, 3, 2000, ready);
    int the_two = ready[0] == 1 && ready[1] == 0 && ready[2] == 1;
    int none = wrtc_udp_wait(NULL, 0, 5, NULL);
    /* A15 (pendencia 4.1): sem sockets e sem prazo dormiria para sempre -- e argumento invalido,
     * nos dois caminhos; e lista nula com n > 0, tambem */
    uint64_t t1 = wrtc_now_us();
    int without_deadline = wrtc_udp_wait(NULL, 0, -1, NULL), without_deadline_network = wrtc_network_wait(NULL, 0, -1, NULL);
    int list_null = wrtc_udp_wait(NULL, 2, 5, ready), ready_null = wrtc_udp_wait(u, 3, 5, NULL);
    uint64_t voltou = wrtc_now_us() - t1;
    for (int i = 0; i < 3; i++) wrtc_udp_close(u[i]);
    T_ASSERT(r, without_deadline == WRTC_ERROR_ARGUMENT && without_deadline_network == WRTC_ERROR_ARGUMENT && voltou < 1000000,
             "no sockets and wait -1: %d and %d after %llu us (should refuse immediately)", without_deadline, without_deadline_network, (unsigned long long)voltou);
    T_ASSERT(r, list_null == WRTC_ERROR_ARGUMENT && ready_null == WRTC_ERROR_ARGUMENT, "null list %d, null ready %d", list_null, ready_null);
    T_ASSERT(r, empty == 0 && waited >= 25000 && waited < 1000000, "no datagram: %d ready after %llu us (30 ms requested)", empty, (unsigned long long)waited);
    T_ASSERT(r, one == 1 && only_o_middle && two == 2 && the_two && none == 0, "ready: %d (only the middle one %d), then %d (both %d); no sockets %d", one, only_o_middle, two, the_two, none);
}

void test_base_addresses_local(TestResult* r)
{
    /* as interfaces: com loopback aparece o 127.0.0.1; sem, nenhum loopback; nada de link-local
     * IPv6 (fe80::), e a porta vem 0 */
    WrtcAddress v[32];
    t_start(r);
    int with = wrtc_network_addresses(v, 32, 1), has_lo = 0, bad = 0;
    for (int i = 0; i < with; i++)
    {
        if (v[i].family == 4 && v[i].ip[0] == 127) has_lo = 1;
        if ((v[i].family == 6 && v[i].ip[0] == 0xFE && (v[i].ip[1] & 0xC0) == 0x80) || v[i].port || (v[i].family != 4 && v[i].family != 6)) bad++;
    }
    int silence = wrtc_network_addresses(v, 32, 0), lo_without = 0;
    for (int i = 0; i < silence; i++)
    {
        static const uint8_t ONE6[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
        if ((v[i].family == 4 && v[i].ip[0] == 127) || (v[i].family == 6 && !memcmp(v[i].ip, ONE6, 16))) lo_without++;
    }
    int arg = wrtc_network_addresses(NULL, 4, 1);
    T_ASSERT(r, with >= 1 && has_lo && !bad, "with loopback: %d addresses, 127.0.0.1 %d, %d unexpected", with, has_lo, bad);
    /* 8.4: com poucas vagas, o 127.0.0.1 e o ::1 (se a maquina tem IPv6 no loopback) ficam -- antes os
     * outros enderecos da interface de loopback, na ordem do sistema, podiam cortar o 127.0.0.1 */
    static const uint8_t ONE6L[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
    WrtcAddress l6;
    wrtc_address_loopback(&l6, 6, 0);
    int error6 = 0;
    WrtcUdp* u6 = wrtc_udp_open(&l6, &error6);
    int has6 = u6 != NULL;
    if (u6) wrtc_udp_close(u6);
    WrtcAddress w[2];
    int poucos = wrtc_network_addresses(w, has6 ? 2 : 1, 1), v4 = 0, v6 = 0;
    for (int i = 0; i < poucos; i++)
    {
        if (w[i].family == 4 && w[i].ip[0] == 127 && w[i].ip[3] == 1) v4 = 1;
        if (w[i].family == 6 && !memcmp(w[i].ip, ONE6L, 16)) v6 = 1;
    }
    char list[600] = "";
    for (int i = 0, m = 0; i < with && m < (int)sizeof list - 60; i++)
    {
        char t[64];
        wrtc_address_text(&v[i], t, sizeof t);
        m += snprintf(list + m, sizeof list - (size_t)m, "%s%s", i ? " " : "", t);
    }
    printf("Base.InterfaceAddresses: %s (IPv6 on loopback: %d)\n", list, has6);
    T_ASSERT(r, v4 && (v6 || !has6), "with %d slots: 127.0.0.1 %d, ::1 %d (the machine has ::1: %d); all: %s", has6 ? 2 : 1, v4, v6, has6, list);
    T_ASSERT(r, silence >= 0 && silence < with && !lo_without && arg == WRTC_ERROR_ARGUMENT, "without loopback: %d addresses, %d loopback; no vector %d", silence, lo_without, arg);
}

void test_base_udp_port_unreachable_not_kill(TestResult* r)
{
    WrtcAddress l, closed, eb, origin;
    uint8_t buf[64];
    int error = 0;
    t_start(r);
    wrtc_address_loopback(&l, 4, 0);
    WrtcUdp* x = wrtc_udp_open(&l, &error);
    T_ASSERT(r, x != NULL, "open");
    wrtc_udp_local(x, &closed);
    wrtc_udp_close(x);                                   /* esta porta agora esta fechada */
    WrtcUdp* a = wrtc_udp_open(&l, &error);
    WrtcUdp* b = wrtc_udp_open(&l, &error);
    T_ASSERT(r, a && b, "open A and B");
    wrtc_udp_local(b, &eb);
    /* A manda para a porta fechada (volta um ICMP), depois B manda para A: A tem de receber normal */
    wrtc_udp_send(a, "x", 1, &closed);
    wrtc_sleep_ms(50);
    WrtcAddress ea;
    wrtc_udp_local(a, &ea);
    wrtc_udp_send(b, "hey", 3, &ea);
    int n = wrtc_udp_receive(a, buf, sizeof buf, &origin, 2000);
    T_ASSERT(r, n == 3 && memcmp(buf, "hey", 3) == 0, "after an ICMP port unreachable, the socket must keep receiving (gave %d)", n);
    wrtc_udp_close(a);
    wrtc_udp_close(b);
}

/* ------------------------------------------------------------------ TCP (etapa 6.2) */

/* Espera e aceita uma conexao (ate 'ms'). */
static WrtcTcp* accept_in(WrtcTcp* listener, int ms)
{
    uint64_t end = wrtc_now_us() + (uint64_t)ms * 1000u;
    while (wrtc_now_us() < end)
    {
        intptr_t fd = wrtc_tcp_descriptor(listener);
        uint8_t ready = 0;
        wrtc_network_wait(&fd, 1, 50, &ready);
        int error = 0;
        WrtcTcp* t = wrtc_tcp_accept(listener, NULL, &error);
        if (t) return t;
    }
    return NULL;
}

/* Manda 'n' bytes de 'de' para 'para', lendo do outro lado ao mesmo tempo (nenhum dos dois
 * bloqueia): devolve quantos chegaram. */
static size_t passes(WrtcTcp* from, WrtcTcp* to, const uint8_t* d, size_t n, uint8_t* rec)
{
    size_t env = 0, arrived = 0;
    uint64_t end = wrtc_now_us() + 10000000u;
    while (arrived < n && wrtc_now_us() < end)
    {
        if (env < n)
        {
            size_t chunk_at = n - env < 65536 ? n - env : 65536;
            int k = wrtc_tcp_send(from, d + env, chunk_at);
            if (k < 0) return arrived;
            env += (size_t)k;
        }
        int k = wrtc_tcp_receive(to, rec + arrived, n - arrived);
        if (k < 0) return arrived;
        arrived += (size_t)k;
        if (!k)
        {
            intptr_t fd = wrtc_tcp_descriptor(to);
            uint8_t ready = 0;
            wrtc_network_wait(&fd, 1, 5, &ready);
        }
    }
    return arrived;
}

static void tcp_there_e_return(TestResult* r, int family)
{
    WrtcAddress lo, ee, cl_local, sv_remote;
    int error = 0;
    const size_t N = 256 * 1024;
    wrtc_address_loopback(&lo, family, 0);
    WrtcTcp* listener = wrtc_tcp_listen(&lo, 4, &error);
    if (!listener && family == 6) T_SKIP(r, "IPv6 unavailable on this machine (listening on ::1 failed: %d)", error);
    T_ASSERT(r, listener != NULL, "escutar (%d)", error);
    T_ASSERT(r, wrtc_tcp_local(listener, &ee) == WRTC_OK && ee.port != 0, "ephemeral listening port");
    int ninguem = 0;
    T_ASSERT(r, wrtc_tcp_accept(listener, NULL, &ninguem) == NULL && ninguem == WRTC_OK, "no pending connection: NULL without error and without waiting");
    WrtcTcp* cl = wrtc_tcp_connect(&ee, 2000, &error);
    T_ASSERT(r, cl != NULL, "connect (%d)", error);
    WrtcTcp* sv = accept_in(listener, 2000);
    T_ASSERT(r, sv != NULL, "aceitar");
    T_ASSERT(r, wrtc_tcp_local(cl, &cl_local) == WRTC_OK && wrtc_tcp_remote(sv, &sv_remote) == WRTC_OK && wrtc_address_equal(&cl_local, &sv_remote),
             "the remote seen by the server should be the client's local");
    uint8_t* ida = (uint8_t*)malloc(N);
    uint8_t* rec = (uint8_t*)malloc(N);
    T_ASSERT(r, ida && rec, "memory");
    for (size_t i = 0; i < N; i++) ida[i] = (uint8_t)(i * 31 + i / 251 + (size_t)family);
    size_t a = passes(cl, sv, ida, N, rec);
    int equal_there = a == N && memcmp(ida, rec, N) == 0;
    for (size_t i = 0; i < N; i++) ida[i] = (uint8_t)~ida[i];
    memset(rec, 0, N);
    size_t b = passes(sv, cl, ida, N, rec);
    int equal_return = b == N && memcmp(ida, rec, N) == 0;
    free(ida);
    free(rec);
    T_ASSERT(r, equal_there, "forward: %zu of %zu identical bytes arrived", a, N);
    T_ASSERT(r, equal_return, "back: %zu of %zu identical bytes arrived", b, N);
    uint8_t x;
    T_ASSERT(r, wrtc_tcp_receive(cl, &x, 1) == 0, "nothing more to read: 0 without waiting");
    wrtc_tcp_close(cl);
    wrtc_tcp_close(sv);
    wrtc_tcp_close(listener);
}

void test_base_tcp_ipv4_local(TestResult* r) { t_start(r); tcp_there_e_return(r, 4); }
void test_base_tcp_ipv6_local(TestResult* r) { t_start(r); tcp_there_e_return(r, 6); }

void test_base_tcp_closing_e_refuses(TestResult* r)
{
    /* o outro lado fecha: a leitura acaba em WRTC_ERROR_CLOSED e o envio passa a falhar; porta
     * sem ninguem escutando: a conexao falha (nao fica pendurada); espera sem nada e sem prazo e
     * argumento invalido (nao dorme para sempre) */
    WrtcAddress lo, ee;
    int error = 0;
    uint8_t buf[64];
    t_start(r);
    memset(buf, 0, sizeof buf);
    wrtc_address_loopback(&lo, 4, 0);
    WrtcTcp* listener = wrtc_tcp_listen(&lo, 4, &error);
    T_ASSERT(r, listener && wrtc_tcp_local(listener, &ee) == WRTC_OK, "escutar");
    WrtcTcp* cl = wrtc_tcp_connect(&ee, 2000, &error);
    WrtcTcp* sv = cl ? accept_in(listener, 2000) : NULL;
    T_ASSERT(r, cl && sv, "connect and accept");
    T_ASSERT(r, wrtc_tcp_send(sv, "end", 3) == 3, "send before closing");
    wrtc_tcp_close(sv);
    int lidos = 0, end = 0;
    uint64_t deadline = wrtc_now_us() + 2000000u;
    while (!end && wrtc_now_us() < deadline)
    {
        int k = wrtc_tcp_receive(cl, buf, sizeof buf);
        if (k > 0) lidos += k;
        else if (k == WRTC_ERROR_CLOSED) end = 1;
        else if (k < 0) break;
        else { intptr_t fd = wrtc_tcp_descriptor(cl); uint8_t p = 0; wrtc_network_wait(&fd, 1, 20, &p); }
    }
    T_ASSERT(r, lidos == 3 && end, "expected to read the 3 bytes and then the end (read %d, end %d)", lidos, end);
    int failed = 0;
    for (int i = 0; i < 50 && !failed; i++)
    {
        int k = wrtc_tcp_send(cl, buf, sizeof buf);
        if (k < 0) failed = k;
        else wrtc_sleep_ms(10);
    }
    T_ASSERT(r, failed == WRTC_ERROR_CLOSED || failed == WRTC_ERROR, "sending to a closed peer should fail (gave %d)", failed);
    wrtc_tcp_close(cl);
    WrtcAddress dead = ee;
    wrtc_tcp_close(listener);                                   /* a porta fica sem ninguem */
    uint64_t t0 = wrtc_now_us();
    WrtcTcp* nothing = wrtc_tcp_connect(&dead, 3000, &error);
    uint64_t took = wrtc_now_us() - t0;
    if (nothing) wrtc_tcp_close(nothing);
    T_ASSERT(r, !nothing, "connecting to a closed port should fail");
    T_ASSERT(r, took < 2500000u, "the refusal should come back before the deadline (took %llu ms)", (unsigned long long)(took / 1000));
    uint8_t p;
    T_ASSERT(r, wrtc_network_wait(NULL, 0, -1, &p) == WRTC_ERROR_ARGUMENT, "waiting on nothing and without deadline is an invalid argument");
    T_ASSERT(r, wrtc_network_wait(NULL, 0, 0, &p) == 0, "waiting on nothing with deadline 0 returns 0");
}

void test_base_tcp_buffer_full_not_block(TestResult* r)
{
    /* quem le parou: o envio aceita ate encher os buffers do sistema e depois devolve 0 na hora;
     * quando o outro lado le, o resto passa, e tudo chega na ordem */
    WrtcAddress lo, ee;
    int error = 0;
    t_start(r);
    wrtc_address_loopback(&lo, 4, 0);
    WrtcTcp* listener = wrtc_tcp_listen(&lo, 4, &error);
    T_ASSERT(r, listener && wrtc_tcp_local(listener, &ee) == WRTC_OK, "escutar");
    WrtcTcp* cl = wrtc_tcp_connect(&ee, 2000, &error);
    WrtcTcp* sv = cl ? accept_in(listener, 2000) : NULL;
    T_ASSERT(r, cl && sv, "connect and accept");
    const size_t N = 64u * 1024u * 1024u;
    uint8_t* d = (uint8_t*)malloc(N);
    uint8_t* rec = (uint8_t*)malloc(N);
    T_ASSERT(r, d && rec, "memory");
    for (size_t i = 0; i < N; i++) d[i] = (uint8_t)(i ^ (i >> 9));
    size_t env = 0;
    uint64_t pior = 0;
    int filled = 0;
    while (env < N && !filled)
    {
        uint64_t t0 = wrtc_now_us();
        int k = wrtc_tcp_send(cl, d + env, 65536);
        uint64_t dt = wrtc_now_us() - t0;
        if (dt > pior) pior = dt;
        if (k < 0) break;
        if (k == 0) filled = 1;
        env += (size_t)k;
    }
    size_t accepted = env;
    int full_ok = filled && env > 0 && env < N;
    size_t arrived = 0;
    uint64_t deadline = wrtc_now_us() + 20000000u;
    while (arrived < N && wrtc_now_us() < deadline)
    {
        if (env < N)
        {
            int k = wrtc_tcp_send(cl, d + env, N - env < 65536 ? N - env : 65536);
            if (k < 0) break;
            env += (size_t)k;
        }
        int k = wrtc_tcp_receive(sv, rec + arrived, N - arrived);
        if (k < 0) break;
        arrived += (size_t)k;
    }
    int equal = arrived == N && memcmp(d, rec, N) == 0;
    free(d);
    free(rec);
    wrtc_tcp_close(cl);
    wrtc_tcp_close(sv);
    wrtc_tcp_close(listener);
    T_ASSERT(r, full_ok, "sending should fill up and return 0 before 64 MB (accepted %zu, filled %d)", accepted, filled);
    T_ASSERT(r, pior < 100000u, "a send took %llu ms: it cannot block", (unsigned long long)(pior / 1000));
    T_ASSERT(r, equal, "%zu of %zu bytes arrived (identical and in order)", arrived, N);
}

/* 11/11: a escolha dos enderecos locais (candidatos host) quando ha mais que o limite. Doze
 * interfaces na ordem em que o Windows desta maquina as lista: virtuais primeiro, a rede de
 * verdade (com gateway) no meio, o loopback no fim. Com o limite de 8, a de verdade vem primeiro
 * e os dois loopbacks entram (pedidos); sem pedir, nenhum loopback. */
static void interface_of(WrtcNetworkInterface* x, const char* ip, int loopback, int gateway, int virt)
{
    memset(x, 0, sizeof *x);
    wrtc_address_from_text(&x->e, ip, 0);
    x->loopback = loopback; x->gateway = gateway; x->virtual_ = virt;
}

void test_base_network_choose_interfaces(TestResult* r)
{
    t_start(r);
    WrtcNetworkInterface t[12];
    interface_of(&t[0], "10.81.236.3", 0, 0, 0);
    interface_of(&t[1], "172.26.96.1", 0, 0, 1);
    interface_of(&t[2], "172.28.112.1", 0, 0, 1);
    interface_of(&t[3], "192.168.16.1", 0, 0, 1);
    interface_of(&t[4], "10.99.5.9", 0, 0, 0);
    interface_of(&t[5], "10.99.5.10", 0, 0, 0);
    interface_of(&t[6], "172.17.0.1", 0, 0, 1);
    interface_of(&t[7], "2001:db8::9", 0, 0, 1);
    interface_of(&t[8], "192.168.1.7", 0, 1, 0);
    interface_of(&t[9], "2001:db8::7", 0, 1, 0);
    interface_of(&t[10], "::1", 1, 0, 0);
    interface_of(&t[11], "127.0.0.1", 1, 0, 0);
    WrtcAddress v[8];
    char a[64], b[64], u1[64], u2[64];
    int n = wrtc_network_choose(t, 12, v, 8, 1);
    T_ASSERT(r, n == 8, "chose %d (limit 8)", n);
    wrtc_address_text(&v[0], a, sizeof a); wrtc_address_text(&v[1], b, sizeof b);
    wrtc_address_text(&v[6], u1, sizeof u1); wrtc_address_text(&v[7], u2, sizeof u2);
    T_ASSERT(r, strstr(a, "192.168.1.7") && strstr(b, "2001:db8::7"), "the network with a gateway comes first (IPv4, then IPv6): %s, %s", a, b);
    T_ASSERT(r, (strstr(u1, "::1") && strstr(u2, "127.0.0.1")) || (strstr(u1, "127.0.0.1") && strstr(u2, "::1")), "both loopbacks go at the end: %s, %s", u1, u2);
    for (int i = 2; i < 5; i++)
    {
        char x[64];
        wrtc_address_text(&v[i], x, sizeof x);
        T_ASSERT(r, strstr(x, "10.81.236.3") || strstr(x, "10.99.5."), "without gateway and non-virtual before virtual (position %d: %s)", i, x);
    }
    {
        char x[64];
        wrtc_address_text(&v[5], x, sizeof x);
        T_ASSERT(r, strstr(x, "172.26.96.1") != NULL, "after them, the first virtual IPv4 in system order (position 5: %s)", x);
    }
    n = wrtc_network_choose(t, 12, v, 8, 0);
    T_ASSERT(r, n == 8, "without loopback: %d", n);
    for (int i = 0; i < n; i++)
    {
        char x[64];
        wrtc_address_text(&v[i], x, sizeof x);
        T_ASSERT(r, !strstr(x, "127.0.0.1") && strcmp(x, "[::1]:0") && !strstr(x, "[::1]"), "loopback without asking: %s", x);
    }
    T_ASSERT(r, wrtc_network_choose(t, 3, v, 8, 1) == 3, "below the limit: all of them");
    T_ASSERT(r, wrtc_network_choose(t, 12, v, 0, 1) == WRTC_ERROR_ARGUMENT, "limit 0 is an invalid argument");
    /* a maquina de verdade: os enderecos saem e nenhum passa do limite */
    n = wrtc_network_addresses(v, 8, 1);
    T_ASSERT(r, n > 0 && n <= 8, "addresses of this machine: %d", n);
}
