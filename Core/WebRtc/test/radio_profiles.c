//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Perfis de rede de radio (ver radio_profiles.h).

#include "radio_profiles.h"
#include <string.h>

static ProfileRadio g_profiles[7];
static int g_n;

static ProxyUdpLink netLink(uint32_t rate_kbps, uint32_t rtt_ms, uint32_t variation_ms)
{
    ProxyUdpLink e;
    memset(&e, 0, sizeof e);
    e.rate_bps = rate_kbps * 1000u;
    e.delay_us = rtt_ms * 500u;                              /* metade em cada sentido */
    e.variation_us = variation_ms * 1000u;
    return e;
}

static void of_step(ProfileRadio* f, uint32_t ms, ProxyUdpLink e)
{
    if (f->n == PROFILE_MAX_PASSOS) return;
    f->passos[f->n].length_ms = ms;
    f->passos[f->n].ida = e;
    f->passos[f->n].run_loop = e;
    f->n++;
    f->length_ms += ms;
}

static ProxyUdpLink crash(ProxyUdpLink e) { e.isBlocked = 1; return e; }

static ProxyUdpLink rajadas(ProxyUdpLink e, uint32_t p_ppm, uint32_t r_ppm)
{
    e.ge_p_ppm = p_ppm;
    e.ge_r_ppm = r_ppm;
    return e;
}

static ProfileRadio* fresh(const char* name, const char* description)
{
    ProfileRadio* f = &g_profiles[g_n++];
    memset(f, 0, sizeof *f);
    f->name = name;
    f->description = description;
    return f;
}

static void build(void)
{
    if (g_n) return;
    ProfileRadio* f = fresh("drops", "5 Mbit/s, RTT 60 ms; drops of 1, 5, 15 and 40 s with 10 s normal in between");
    ProxyUdpLink n = netLink(5000, 60, 2);
    of_step(f, 10000, n); of_step(f, 1000, crash(n)); of_step(f, 10000, n); of_step(f, 5000, crash(n)); of_step(f, 10000, n);
    of_step(f, 15000, crash(n)); of_step(f, 10000, n); of_step(f, 40000, crash(n)); of_step(f, 15000, n);
    f = fresh("short_drops", "5 Mbit/s, RTT 60 ms; drops of 1 and 4 s");
    of_step(f, 5000, n); of_step(f, 1000, crash(n)); of_step(f, 8000, n); of_step(f, 4000, crash(n)); of_step(f, 8000, n);
    f = fresh("bursts", "3 Mbit/s, RTT 100 ms, Gilbert-Elliott p=1.5% r=25% (loss ~5.7% in bursts of ~4)");
    of_step(f, 30000, rajadas(netLink(3000, 100, 5), 15000, 250000));
    f = fresh("bandwidth", "RTT 80 ms; 5 Mbit/s 10 s, 300 kbit/s 15 s, 5 Mbit/s 15 s");
    of_step(f, 10000, netLink(5000, 80, 2)); of_step(f, 15000, netLink(300, 80, 2)); of_step(f, 15000, netLink(5000, 80, 2));
    f = fresh("rtt", "3 Mbit/s; RTT 50, 200, 500 and 50 ms, 10 s each");
    of_step(f, 10000, netLink(3000, 50, 2)); of_step(f, 10000, netLink(3000, 200, 10)); of_step(f, 10000, netLink(3000, 500, 25));
    of_step(f, 10000, netLink(3000, 50, 2));
    f = fresh("radio", "RTT 150 ms +-20, light bursts; 2 Mbit/s, 500 kbit/s, 1 s drop, 2 Mbit/s");
    ProxyUdpLink r = rajadas(netLink(2000, 150, 20), 5000, 300000);
    of_step(f, 10000, r);
    ProxyUdpLink b = r;
    b.rate_bps = 500000u;
    of_step(f, 10000, b); of_step(f, 1000, crash(r)); of_step(f, 14000, r);
    f = fresh("minimum", "150 kbit/s, RTT 200 ms: the session cannot drop");
    of_step(f, 30000, netLink(150, 200, 5));
}

const ProfileRadio* profile_radio(const char* name)
{
    build();
    for (int i = 0; name && i < g_n; i++) if (!strcmp(g_profiles[i].name, name)) return &g_profiles[i];
    return NULL;
}

const ProfileRadio* profiles_radio(int* n)
{
    build();
    if (n) *n = g_n;
    return g_profiles;
}

int profile_radio_apply(ProxyUdp* p, const ProfileRadio* f)
{
    if (!p || !f) return WRTC_ERROR_ARGUMENT;
    return proxy_udp_program(p, f->passos, f->n, 0);
}
