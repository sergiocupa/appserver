//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Utilitarios dos testes do WebRtc (ver test_util.h).

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "test_util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WEBRTC_ROOT
#error "WEBRTC_ROOT (WebRtc folder) must come from the build"
#endif

int wrtc_test_turn_external(WrtcAddress* server, char* user, size_t cap_u, char* password, size_t cap_s)
{
    char ip[64], u[128], s[128];
    unsigned port = 0;
    const char* v = getenv("WRTC_TURN_EXTERNAL");
    if (!v || sscanf(v, "%63[^:]:%u %127s %127s", ip, &port, u, s) != 4 || !port || port > 65535) return 0;
    if (strlen(u) >= cap_u || strlen(s) >= cap_s) return 0;
    if (wrtc_address_from_text(server, ip, (uint16_t)port) != 0) return 0;
    strcpy(user, u);
    strcpy(password, s);
    return 1;
}

char* wrtc_test_read_data(const char* relative, size_t* n)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/test/data/%s", WEBRTC_ROOT, relative);
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long t = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* b = (char*)malloc((size_t)t + 1);
    if (b && fread(b, 1, (size_t)t, f) == (size_t)t) { b[t] = '\0'; if (n) *n = (size_t)t; }
    else { free(b); b = NULL; }
    fclose(f);
    return b;
}

/* ================================================================== dados gerados (7.2) */

static char g_nav[400];
static int  g_nav_state = 0;

/* Le o manifesto e confere os arquivos. 1 se tudo confere; 0 com o motivo. */
static int check_manifesto(char* reason, size_t cap)
{
    char path[1024], line[1400];
    snprintf(path, sizeof path, "%s/test/data/generated/manifest.txt", WEBRTC_ROOT);
    FILE* f = fopen(path, "r");
    if (!f) { snprintf(reason, cap, "no test/data/generated/manifest.txt"); return 0; }
    int files = 0, ok = 1;
    while (ok && fgets(line, sizeof line, f))
    {
        char rel[512];
        long long tam = 0;
        /* situacao do navegador por plataforma: a pasta de dados e a mesma no Windows e no WSL */
#ifdef _WIN32
        static const char NAV[] = "browser-windows ";
#else
        static const char NAV[] = "browser-linux ";
#endif
        if (strncmp(line, NAV, sizeof NAV - 1) == 0)
        {
            const char* rest = line + sizeof NAV - 1;
            g_nav_state = strncmp(rest, "ok ", 3) == 0 ? 1 : strncmp(rest, "warning ", 8) == 0 ? 0 : -1;
            const char* text = strchr(rest, ' ');
            snprintf(g_nav, sizeof g_nav, "%.390s", text ? text + 1 : rest);
            g_nav[strcspn(g_nav, "\r\n")] = '\0';
        }
        else if (sscanf(line, "file %511s %lld", rel, &tam) == 2)
        {
            snprintf(path, sizeof path, "%s/test/data/%s", WEBRTC_ROOT, rel);
            FILE* d = fopen(path, "rb");
            long long t = -1;
            if (d) { fseek(d, 0, SEEK_END); t = (long long)ftell(d); fclose(d); }
            if (t != tam) { snprintf(reason, cap, "test/data/%.300s %s", rel, t < 0 ? "missing" : "size changed"); ok = 0; }
            files++;
        }
    }
    fclose(f);
    if (ok && !files) { snprintf(reason, cap, "manifest without files"); ok = 0; }
    /* the other platform may have written it from scratch (shared folder): running the script adds our line */
    if (ok && !g_nav[0]) { snprintf(reason, cap, "manifest without the browser status on this platform"); ok = 0; }
    return ok;
}

int wrtc_test_data_ready(char* reason, size_t cap)
{
    static int done = 0, ready = 0;
    static char stored[512];
    if (!done)
    {
        done = 1;
        ready = check_manifesto(stored, sizeof stored);
        if (!ready)
        {
            char command[1400];
#ifdef _WIN32
            const char* py = "python";
#else
            const char* py = "python3";
#endif
            printf("test data: %s; running test/tools/prepare_data.py\n", stored);
            fflush(stdout);
            snprintf(command, sizeof command, "%s \"%s/test/tools/prepare_data.py\"", py, WEBRTC_ROOT);
            int rc = system(command);
            ready = rc == 0 && check_manifesto(stored, sizeof stored);
            if (!ready)
            {
                char c[1024];
                snprintf(c, sizeof c, "%s/test/data/generated/failure.txt", WEBRTC_ROOT);
                FILE* f = fopen(c, "r");
                if (f && fgets(stored, sizeof stored, f)) stored[strcspn(stored, "\r\n")] = '\0';
                else snprintf(stored, sizeof stored, "prepare_data.py exited with %d (Python on PATH?)", rc);
                if (f) fclose(f);
            }
        }
    }
    if (!ready) snprintf(reason, cap, "%s", stored);
    return ready;
}

int wrtc_test_browser(char* reason, size_t cap)
{
    char m[512];
    if (!wrtc_test_data_ready(m, sizeof m)) { snprintf(reason, cap, "%s", m); return -1; }
    snprintf(reason, cap, "%s", g_nav[0] ? g_nav : "browser status missing from the manifest");
    return g_nav[0] ? g_nav_state : -1;
}

size_t wrtc_test_hex(const char* s, uint8_t* output, size_t cap)
{
    size_t n = 0;
    while (s[0] && s[1] && n < cap)
    {
        unsigned v = 0;
        for (int i = 0; i < 2; i++)
        {
            char c = s[i];
            v = v * 16 + (unsigned)(c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0');
        }
        output[n++] = (uint8_t)v;
        s += 2;
    }
    return n;
}
