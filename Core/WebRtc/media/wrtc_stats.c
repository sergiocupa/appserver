//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): estatistica de recepcao (RFC 3550, apendice A). Ver o .h.

#include "media/wrtc_stats.h"
#include <string.h>

#define SEQ_MOD      (1u << 16)
#define MAX_DROPOUT  3000
#define MAX_MISORDER 100

uint32_t wrtc_us_to_ticks(uint64_t us, uint32_t clock_rate)
{
    return (uint32_t)((us / 1000000u) * clock_rate + ((us % 1000000u) * clock_rate) / 1000000u);
}

void wrtc_stats_init(WrtcStatistic* s, uint32_t ssrc, uint32_t clock_rate)
{
    memset(s, 0, sizeof *s);
    s->ssrc = ssrc;
    s->clock_rate = clock_rate ? clock_rate : 90000;
}

/* A.1 init_seq */
static void init_seq(WrtcStatistic* s, uint16_t seq)
{
    s->base_seq = seq;
    s->max_seq = seq;
    s->bad_seq = SEQ_MOD + 1;
    s->cycles = 0;
    s->received_count = 0;
    s->received_before = 0;
    s->expected_before = 0;
}

int wrtc_stats_packet(WrtcStatistic* s, uint16_t seq, uint32_t ts, uint64_t arrival_us, int retransmission)
{
    if (!s->has)
    {
        s->has = 1;
        init_seq(s, seq);
    }
    else
    {
        /* A.1 update_seq (sem a fase de probation) */
        uint16_t udelta = (uint16_t)(seq - s->max_seq);
        if (udelta < MAX_DROPOUT)
        {
            if (seq < s->max_seq) s->cycles += SEQ_MOD;      /* deu a volta */
            s->max_seq = seq;
        }
        else if (udelta <= SEQ_MOD - MAX_MISORDER)
        {
            if (seq == s->bad_seq) init_seq(s, seq);        /* dois seguidos: a fonte reiniciou */
            else
            {
                s->bad_seq = (seq + 1u) & (SEQ_MOD - 1);
                return 0;
            }
        }
        /* senao: repetido ou fora de ordem, conta e segue */
    }
    s->received_count++;
    if (retransmission) return 1;

    /* A.8: transito em unidades de timestamp; d = diferenca de transito entre dois pacotes */
    uint32_t arrival = wrtc_us_to_ticks(arrival_us, s->clock_rate);
    uint32_t transit = arrival - ts;
    if (s->has_transit)
    {
        int32_t d = (int32_t)(transit - s->transit);
        if (d < 0) d = -d;
        s->jitter16 += (uint32_t)d - ((s->jitter16 + 8) >> 4);
    }
    s->transit = transit;
    s->has_transit = 1;
    return 1;
}

void wrtc_stats_sr(WrtcStatistic* s, uint64_t ntp, uint64_t arrival_us)
{
    s->has_sr = 1;
    s->lsr = (uint32_t)(ntp >> 16);
    s->arrival_sr_us = arrival_us;
}

uint32_t wrtc_stats_jitter(const WrtcStatistic* s) { return s->jitter16 >> 4; }
uint32_t wrtc_stats_largest(const WrtcStatistic* s) { return s->cycles + s->max_seq; }

int32_t wrtc_stats_lost(const WrtcStatistic* s)
{
    if (!s->has) return 0;
    uint32_t expected_count = wrtc_stats_largest(s) - s->base_seq + 1;
    return (int32_t)(expected_count - s->received_count);
}

void wrtc_stats_block(WrtcStatistic* s, uint64_t now_us, WrtcRtcpBlock* b)
{
    memset(b, 0, sizeof *b);
    b->ssrc = s->ssrc;
    if (s->has)
    {
        /* A.3 */
        uint32_t expected_count = wrtc_stats_largest(s) - s->base_seq + 1;
        int32_t lost_count = wrtc_stats_lost(s);
        if (lost_count > 0x7FFFFF) lost_count = 0x7FFFFF;
        if (lost_count < -0x800000) lost_count = -0x800000;
        uint32_t esp_int = expected_count - s->expected_before;
        uint32_t rec_int = s->received_count - s->received_before;
        s->expected_before = expected_count;
        s->received_before = s->received_count;
        int64_t perd_int = (int64_t)esp_int - (int64_t)rec_int;
        b->fraction = (esp_int == 0 || perd_int <= 0) ? 0 : (uint8_t)((perd_int << 8) / esp_int);
        b->lost_count = lost_count;
        b->largest_seq = wrtc_stats_largest(s);
        b->jitter = wrtc_stats_jitter(s);
    }
    if (s->has_sr)
    {
        /* DLSR em 1/65536 s desde a chegada do SR */
        uint64_t d = now_us > s->arrival_sr_us ? now_us - s->arrival_sr_us : 0;
        b->lsr = s->lsr;
        b->dlsr = (uint32_t)((d * 65536u) / 1000000u);
    }
}
