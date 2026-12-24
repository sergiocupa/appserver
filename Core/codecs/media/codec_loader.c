//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Carga e descarga de codecs em tempo de execucao. Ver codec_loader.h.
//
//  A parte delicada nao e carregar: e DESCARREGAR. Fechar o modulo com um encoder aberto
//  derruba o processo na proxima chamada -- foi exatamente assim que o executor de testes
//  morria antes de o xplatbase fixar o proprio modulo (ver prep-xplatbase/PLANO.md).
//  Por isso aqui ha contagem de uso: cada encoder/decoder aberto segura o modulo de onde
//  veio, e so solta quando e fechado. Descarregar um modulo em uso e recusado.

#ifndef _WIN32
  #ifndef _GNU_SOURCE
    #define _GNU_SOURCE   /* dladdr/Dl_info: precisa vir ANTES dos includes */
  #endif
#endif

#include "codec_loader.h"
#include "codec_lock.h"
#include "memory_pool.h"
#include <string.h>
#include <stdio.h>

#ifdef _WIN32
  #include <windows.h>
  typedef HMODULE ModHandle;
  #define PLUGIN_PREFIX "codec_"
  #define PLUGIN_SUFFIX  ".dll"
  // Without the window the system shows for a damaged file: nobody would be there to close it.
  static ModHandle mod_open(const char* p)
  {
      DWORD before = 0;
      SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &before);
      ModHandle m = LoadLibraryA(p);
      DWORD e = GetLastError();
      SetThreadErrorMode(before, NULL);
      SetLastError(e);
      return m;
  }
  static void mod_error(char* out, int n)
  {
      DWORD e = GetLastError();
      snprintf(out, (size_t)n, "%s (system error %lu)",
               e == ERROR_MOD_NOT_FOUND ? "a library it needs is missing" :
               e == ERROR_BAD_EXE_FORMAT ? "the file is damaged or is for another kind of machine" :
               e == ERROR_SHARING_VIOLATION ? "the file is still being copied" : "the system refused it", (unsigned long)e);
  }
  static void*  mod_symbol(ModHandle m, const char* s) { return (void*)GetProcAddress(m, s); }
  static void   mod_close(ModHandle m)                  { FreeLibrary(m); }
#else
  #include <dlfcn.h>
  #include <dirent.h>
  #include <unistd.h>
  #include <limits.h>
  typedef void* ModHandle;
  #define PLUGIN_PREFIX "libcodec_"
  #define PLUGIN_SUFFIX  ".so"
  static ModHandle mod_open(const char* p)              { return dlopen(p, RTLD_NOW | RTLD_LOCAL); }
  static void mod_error(char* out, int n)
  {
      const char* e = dlerror();
      snprintf(out, (size_t)n, "%s", e ? e : "the system refused it");
  }
  static void*  mod_symbol(ModHandle m, const char* s) { return dlsym(m, s); }
  static void   mod_close(ModHandle m)                  { dlclose(m); }
#endif

#define MAX_MODULOS 16
#define MAX_BLOCKED 16

typedef struct
{
    ModHandle                 Handle;
    const CodecPluginSet*  Set;
    int                    Uses;        // encoders/decoders abertos que vieram daqui
    char                   Path[512];
}
LoadedModule;

static LoadedModule g_mods[MAX_MODULOS];
static int             g_nmods;
static CodecLock       g_mtx = CODEC_LOCK_INIT;    // the lists below: short sections

// The load itself (folder scan, LoadLibrary/dlopen, registration). Whoever asks for a codec while
// another thread is loading it WAITS: going ahead would find no codec, and the first session of a
// server failed when the page listed the devices at the same time. Taken before g_mtx, never inside.
static CodecLock       g_load = CODEC_LOCK_INIT;

// O nucleo (codec_registry.c) e quem monta a lista final.
void codec_registry_add(const CodecPluginSet* cs);
void codec_registry_remove(const CodecPluginSet* cs);

static void lock_list(void)   { codec_lock(&g_mtx); }
static void unlock_list(void) { codec_unlock(&g_mtx); }

// ---- who is inside ----------------------------------------------------------
// Whoever walks the registry or opens a codec is "inside" (codec_enter/codec_leave) until the use is
// counted. A module only leaves with nobody inside: that is what makes the removal safe while other
// threads open codecs. Those who arrive during it wait a moment.

#ifdef _MSC_VER
  #define PER_THREAD __declspec(thread)
#else
  #define PER_THREAD __thread
#endif

static PER_THREAD int      t_inside;
static PER_THREAD uint32_t t_owner;
static int g_inside;            // threads, not calls
static int g_removing;

static void nap(void)
{
#ifdef _WIN32
    Sleep(1);
#else
    usleep(1000);
#endif
}

void codec_enter(void)
{
    if (t_inside++) return;
    for (;;)
    {
        lock_list();
        int ok = !g_removing;
        if (ok) g_inside++;
        unlock_list();
        if (ok) return;
        nap();
    }
}

void codec_leave(void)
{
    if (--t_inside) return;
    lock_list();
    g_inside--;
    unlock_list();
}

void     codec_use_owner(uint32_t owner) { t_owner = owner; }
uint32_t codec_use_owner_now(void)       { return t_owner; }

// ---- contagem de uso -------------------------------------------------------
// Quem abre um encoder/decoder chama codec_use_begin; o Close original e trocado por um
// desvio que devolve a contagem. Assim o modulo nao sai debaixo de quem esta usando.

typedef struct Use
{
    struct Use*            Next;
    void*                  Obj;      // MediaEncoder*, MediaDecoder* ou DecoderInstance*
    const CodecPluginSet*  Set;
    uint32_t               Owner;    // codec_use_owner de quem abriu
    void (*CloseEnc)(MediaEncoder*);
    void (*CloseDec)(MediaDecoder*);
}
Use;

static Use* g_uses;

static LoadedModule* mod_of_set(const CodecPluginSet* cs)
{
    for (int i = 0; i < g_nmods; i++)
        if (g_mods[i].Set == cs) return &g_mods[i];
    return 0;   // conjunto embutido no binario: nao ha o que segurar
}

// 1 = guardado. Sem memoria para guardar, o modulo fica preso para sempre: nao sai, mas tambem
// nao sai debaixo de ninguem.
static int use_add(const CodecPluginSet* cs, void* obj, void (*enc)(MediaEncoder*), void (*dec)(MediaDecoder*))
{
    int held = 0;
    Use* u = (Use*)memop_alloc_raw(sizeof *u);
    lock_list();
    LoadedModule* m = mod_of_set(cs);
    if (m)
    {
        m->Uses++;
        if (u)
        {
            u->Obj = obj; u->Set = cs; u->Owner = t_owner; u->CloseEnc = enc; u->CloseDec = dec;
            u->Next = g_uses;
            g_uses = u;
            u = 0;
            held = 1;
        }
    }
    unlock_list();
    if (u) memop_free_raw(u);
    return held;
}

// Tira da lista, mas o modulo continua contado: quem fecha ainda vai rodar codigo dele.
static Use* use_take(void* obj)
{
    Use* u = 0;
    lock_list();
    for (Use** p = &g_uses; *p; p = &(*p)->Next) if ((*p)->Obj == obj) { u = *p; *p = u->Next; break; }
    unlock_list();
    return u;
}

static void use_drop(Use* u)
{
    lock_list();
    { LoadedModule* m = mod_of_set(u->Set); if (m && m->Uses > 0) m->Uses--; }
    unlock_list();
    memop_free_raw(u);
}

void codec_use_begin(const CodecPluginSet* cs, void* obj)
{
    if (cs && obj) use_add(cs, obj, 0, 0);
}

void codec_use_end(void* obj)
{
    Use* u = use_take(obj);
    if (u) use_drop(u);
}

static void close_enc(MediaEncoder* e)
{
    Use* u = use_take(e);
    if (!u) return;
    u->CloseEnc(e);
    use_drop(u);
}

static void close_dec(MediaDecoder* d)
{
    Use* u = use_take(d);
    if (!u) return;
    u->CloseDec(d);
    use_drop(u);
}

// Chamadas pelo nucleo logo depois de abrir. Se o backend veio de um modulo carregado,
// segura o modulo e desvia o Close; se veio embutido, nao faz nada.
void codec_use_track_encoder(const CodecPluginSet* cs, MediaEncoder* e)
{
    if (cs && e && use_add(cs, e, e->Close, 0)) e->Close = close_enc;
}

void codec_use_track_decoder(const CodecPluginSet* cs, MediaDecoder* d)
{
    if (cs && d && use_add(cs, d, 0, d->Close)) d->Close = close_dec;
}

// ---- removidos -------------------------------------------------------------
// Pelo nome do modulo ("codec_h265"): vale antes de carregar, e continua valendo depois de sair.

static char g_blocked[MAX_BLOCKED][32];
static int  g_nblocked;

static int blocked_now(const char* module)   // with the list locked
{
    for (int i = 0; i < g_nblocked; i++) if (strcmp(g_blocked[i], module) == 0) return i + 1;
    return 0;
}

int codec_plugin_blocked(const char* module)
{
    if (!module) return 0;
    lock_list();
    int r = blocked_now(module) != 0;
    unlock_list();
    return r;
}

int codec_plugin_block(const char* module, int on)
{
    int ok = 1;
    if (!module || !module[0] || strlen(module) >= sizeof g_blocked[0]) return 0;
    lock_list();
    int at = blocked_now(module);
    if (on && !at)
    {
        ok = g_nblocked < MAX_BLOCKED;
        if (ok) snprintf(g_blocked[g_nblocked++], sizeof g_blocked[0], "%s", module);
    }
    if (!on && at) memmove(g_blocked[at - 1], g_blocked[--g_nblocked], sizeof g_blocked[0]);
    unlock_list();
    return ok;
}

int codec_set_blocked(const CodecPluginSet* cs) { return cs && codec_plugin_blocked(cs->Module); }

int codec_plugin_users(const char* module, uint32_t* owners, int max)
{
    int n = 0;
    lock_list();
    for (Use* u = g_uses; u; u = u->Next)
    {
        int known = !u->Set->Module || strcmp(u->Set->Module, module) != 0;
        for (int i = 0; i < n && i < max && !known; i++) known = owners[i] == u->Owner;
        if (known) continue;
        if (n < max) owners[n] = u->Owner;
        n++;
    }
    unlock_list();
    return n < max ? n : max;
}

// ---- carga -----------------------------------------------------------------

static int already_loaded(const char* path)
{
    for (int i = 0; i < g_nmods; i++)
#ifdef _WIN32
        if (_stricmp(g_mods[i].Path, path) == 0) return 1;
#else
        if (strcmp(g_mods[i].Path, path) == 0) return 1;
#endif
    return 0;
}

// "…/codec_h265_plugin.dll", "…/libcodec_h265.so" -> "codec_h265"
static void module_of_path(const char* path, char* out, int cap)
{
    const char* f = path;
    for (const char* p = path; *p; p++) if (*p == '/' || *p == '\\') f = p + 1;
    if (strncmp(f, "lib", 3) == 0) f += 3;
    snprintf(out, (size_t)cap, "%s", f);
    char* e = strrchr(out, '.');
    if (e) *e = '\0';
    e = strstr(out, "_plugin");
    if (e) *e = '\0';
}

// Por que cada arquivo que esta na pasta nao entrou, para dizer a quem pediu o codec.
typedef struct { char Module[32]; char Why[160]; } Failure;
static Failure g_failed[MAX_MODULOS];
static int     g_nfailed;

static void note_failure(const char* path, const char* why)   // why = 0: entrou
{
    char m[32];
    module_of_path(path, m, (int)sizeof m);
    lock_list();
    int i = 0;
    while (i < g_nfailed && strcmp(g_failed[i].Module, m) != 0) i++;
    if (why && i < MAX_MODULOS)
    {
        if (i == g_nfailed) g_nfailed++;
        snprintf(g_failed[i].Module, sizeof g_failed[i].Module, "%s", m);
        snprintf(g_failed[i].Why, sizeof g_failed[i].Why, "%s", why);
    }
    if (!why && i < g_nfailed) g_failed[i] = g_failed[--g_nfailed];
    unlock_list();
}

static int load_file(const char* path)   // with g_load held
{
    char name[32], why[160];
    ModHandle m;
    CodecPluginEntry entry_fn;
    const CodecPluginSet* cs;

    if (!path || !*path) return -1;
    if (g_nmods >= MAX_MODULOS) return -1;
    if (already_loaded(path))  return 0;
    module_of_path(path, name, (int)sizeof name);
    if (codec_plugin_blocked(name)) return -1;

    m = mod_open(path);
    if (!m) { mod_error(why, (int)sizeof why); note_failure(path, why); return -1; }

    entry_fn = (CodecPluginEntry)mod_symbol(m, CODEC_PLUGIN_ENTRY_NAME);
    if (!entry_fn) { mod_close(m); note_failure(path, "it is not a codec plugin"); return -1; }

    cs = entry_fn();
    // ABI diferente: o descritor mudou de forma e ler este modulo seria ler lixo.
    if (!cs || cs->Abi != CODEC_PLUGIN_ABI || cs->Count <= 0) { mod_close(m); note_failure(path, "it was made for another version of the server"); return -1; }
    note_failure(path, 0);

    lock_list();
    {
        LoadedModule* mc = &g_mods[g_nmods++];
        mc->Handle = m;
        mc->Set    = cs;
        mc->Uses   = 0;
        snprintf(mc->Path, sizeof(mc->Path), "%s", path);
    }
    unlock_list();

    codec_registry_add(cs);
    return 1;
}

int codec_plugin_load_file(const char* path)
{
    codec_lock(&g_load);
    int r = load_file(path);
    codec_unlock(&g_load);
    return r;
}

// A pasta padrao de busca e a DESTE modulo, nao a do executavel. Faz diferenca: quando o
// nucleo esta dentro de uma DLL (o unittests.dll, carregado pelo vstest.console.exe), a
// pasta do executavel e a do Visual Studio, e nao a do binario que acabou de ser gerado.
static void this_module_folder(char* out, int out_cap)
{
    out[0] = '\0';
#ifdef _WIN32
    {
        HMODULE h = 0;
        char buf[512];
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)(void*)&this_module_folder, &h) && h)
        {
            DWORD n = GetModuleFileNameA(h, buf, (DWORD)sizeof(buf));
            if (n > 0 && n < sizeof(buf))
            {
                char* slash = strrchr(buf, '\\');
                if (slash) { *slash = '\0'; snprintf(out, (size_t)out_cap, "%s", buf); }
            }
        }
    }
#else
    {
        Dl_info info;
        if (dladdr((void*)&this_module_folder, &info) && info.dli_fname)
        {
            char buf[512];
            char* slash;
            snprintf(buf, sizeof(buf), "%s", info.dli_fname);
            slash = strrchr(buf, '/');
            if (slash) { *slash = '\0'; snprintf(out, (size_t)out_cap, "%s", buf); }
            else        snprintf(out, (size_t)out_cap, "%s", ".");
        }
    }
#endif
}

// Nome de arquivo a partir do nome do codec: "H.264" -> "h264", "Opus" -> "opus".
// E so normalizacao do que o media_codec_name ja devolve -- o nucleo continua sem uma
// tabela de codecs propria.
static void name_fragment(MediaCodec codec, char* out, int out_cap)
{
    const char* n = media_codec_name(codec);
    int k = 0;
    out[0] = '\0';
    // O VP8 mora no modulo da libvpx, o do VP9 (codec_vp9_plugin): "vp" acha os dois. A unica
    // excecao a regra do nome -- um modulo so para o decoder de VP8 traria a libvpx duas vezes.
    if (codec == MEDIA_CODEC_VP8) { snprintf(out, (size_t)out_cap, "vp"); return; }
    for (; n && *n && k < out_cap - 1; n++)
    {
        if (*n >= 'A' && *n <= 'Z') out[k++] = (char)(*n - 'A' + 'a');
        else if ((*n >= 'a' && *n <= 'z') || (*n >= '0' && *n <= '9')) out[k++] = *n;
        /* pontos e separadores caem fora: "H.264" vira "h264" */
    }
    out[k] = '\0';
}

static char g_folder[512];      // "" = the one of this module

void codec_plugins_folder(const char* folder)
{
    codec_lock(&g_load);
    snprintf(g_folder, sizeof g_folder, "%s", folder ? folder : "");
    codec_unlock(&g_load);
}

static void plugin_folder(char* out, int cap)   // with g_load held
{
    if (g_folder[0]) snprintf(out, (size_t)cap, "%s", g_folder);
    else             this_module_folder(out, cap);
}

// Each plugin file of the folder whose name goes on with 'frag' ("" = all).
static int each_file(const char* dir, const char* frag, int (*fn)(const char* path, void* user), void* user)
{
    int n = 0;
    char path[1100];
    if (!dir[0]) return 0;
#ifdef _WIN32
    WIN32_FIND_DATAA fd;
    snprintf(path, sizeof path, "%s\\%s%s*%s", dir, PLUGIN_PREFIX, frag, PLUGIN_SUFFIX);
    HANDLE h = FindFirstFileA(path, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        snprintf(path, sizeof path, "%s\\%s", dir, fd.cFileName);
        n += fn(path, user) == 1;
    }
    while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR* d = opendir(dir);
    struct dirent* e;
    char prefix[64];
    if (!d) return 0;
    snprintf(prefix, sizeof prefix, "%s%s", PLUGIN_PREFIX, frag);
    size_t lp = strlen(prefix), ls = strlen(PLUGIN_SUFFIX);
    while ((e = readdir(d)) != 0)
    {
        size_t ln = strlen(e->d_name);
        if (ln < lp + ls || strncmp(e->d_name, prefix, lp) != 0) continue;
        if (strcmp(e->d_name + ln - ls, PLUGIN_SUFFIX) != 0) continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        n += fn(path, user) == 1;
    }
    closedir(d);
#endif
    return n;
}

static int load_one(const char* path, void* user) { (void)user; return load_file(path); }

static int serves(MediaCodec codec)
{
    int r = 0;
    lock_list();
    for (int i = 0; i < g_nmods && !r; i++)
        for (int k = 0; k < g_mods[i].Set->Count && !r; k++) r = g_mods[i].Set->Items[k].Codec == codec;
    unlock_list();
    return r;
}

// Carrega o modulo que atende ESSE codec, se houver um na pasta. E a carga sob demanda:
// quem abre um encoder nao precisa carregar nada antes, e nada alem do necessario entra.
// Enquanto nao houver um, cada pedido procura de novo: o arquivo pode ter sido copiado agora.
int codec_plugin_load_for(MediaCodec codec)
{
    char dir[512], frag[32];
    int n = 0;
    if (codec <= MEDIA_CODEC_NONE || serves(codec)) return 0;
    codec_lock(&g_load);
    if (!serves(codec))             // another thread may have just brought it
    {
        name_fragment(codec, frag, (int)sizeof(frag));
        plugin_folder(dir, (int)sizeof(dir));
        if (frag[0]) n = each_file(dir, frag, load_one, 0);
    }
    codec_unlock(&g_load);
    return n;
}

int codec_plugins_load(const char* folder)
{
    char dir[512];
    codec_lock(&g_load);
    if (folder && *folder) snprintf(dir, sizeof(dir), "%s", folder);
    else                   plugin_folder(dir, (int)sizeof(dir));
    int n = each_file(dir, "", load_one, 0);
    codec_unlock(&g_load);
    return n;
}

int codec_plugin_load(const char* module)
{
    char dir[512];
    if (!module || strncmp(module, "codec_", 6) != 0) return 0;
    codec_lock(&g_load);
    plugin_folder(dir, (int)sizeof(dir));
    int n = each_file(dir, module + 6, load_one, 0);
    codec_unlock(&g_load);
    return n;
}

// ---- o que ha e o que falta ------------------------------------------------

const char* media_codec_missing(MediaCodec codec)
{
    static PER_THREAD char t_why[320];
    char frag[32], start[48];
    t_why[0] = '\0';
    if (codec <= MEDIA_CODEC_NONE) return t_why;
    codec_enter();
    codec_plugin_ensure(codec);
    name_fragment(codec, frag, (int)sizeof frag);
    int n = snprintf(start, sizeof start, "codec_%s", frag);
    lock_list();
    for (int i = 0; i < g_nblocked && !t_why[0]; i++)
        if (strncmp(g_blocked[i], start, (size_t)n) == 0)
            snprintf(t_why, sizeof t_why, "the %s codec was removed from the server", media_codec_name(codec));
    unlock_list();
    if (!t_why[0] && !serves(codec))
    {
        lock_list();
        for (int i = 0; i < g_nfailed && !t_why[0]; i++)
            if (strncmp(g_failed[i].Module, start, (size_t)n) == 0)
                snprintf(t_why, sizeof t_why, "the %s codec is installed but did not load: %s", media_codec_name(codec), g_failed[i].Why);
        unlock_list();
        if (!t_why[0]) snprintf(t_why, sizeof t_why, "the %s codec is not installed on the server", media_codec_name(codec));
    }
    codec_leave();
    return t_why;
}

typedef struct { CodecModuleInfo* out; int max, n; } Listing;

static CodecModuleInfo* listed(Listing* l, const char* module)
{
    for (int i = 0; i < l->n; i++) if (strcmp(l->out[i].Name, module) == 0) return &l->out[i];
    if (l->n >= l->max) return 0;
    CodecModuleInfo* o = &l->out[l->n++];
    memset(o, 0, sizeof *o);
    snprintf(o->Name, sizeof o->Name, "%s", module);
    return o;
}

static int list_file(const char* path, void* user)
{
    char m[32];
    module_of_path(path, m, (int)sizeof m);
    CodecModuleInfo* o = listed((Listing*)user, m);
    if (o) o->Installed = 1;
    return 0;
}

int codec_plugins_list(CodecModuleInfo* out, int max)
{
    Listing l = { out, max, 0 };
    char dir[512];
    codec_lock(&g_load);
    plugin_folder(dir, (int)sizeof dir);
    each_file(dir, "", list_file, &l);
    lock_list();
    for (int i = 0; i < g_nmods; i++)
    {
        CodecModuleInfo* o = listed(&l, g_mods[i].Set->Module ? g_mods[i].Set->Module : "?");
        if (o) { o->Loaded = 1; o->Uses = g_mods[i].Uses; }
    }
    for (int i = 0; i < g_nblocked; i++)
    {
        CodecModuleInfo* o = listed(&l, g_blocked[i]);
        if (o) o->Blocked = 1;
    }
    for (int i = 0; i < l.n; i++)
        for (int k = 0; k < g_nfailed; k++)
            if (!out[i].Loaded && out[i].Installed && strcmp(g_failed[k].Module, out[i].Name) == 0) snprintf(out[i].Error, sizeof out[i].Error, "%s", g_failed[k].Why);
    unlock_list();
    codec_unlock(&g_load);
    return l.n;
}

// ---- descarga --------------------------------------------------------------

// With nobody inside. The order matters: whoever is inside may be waiting for g_load.
#define QUIET_MS    100
#define QUIET_TRIES 20
static CodecLock g_unload = CODEC_LOCK_INIT;

static int quiet_begin(void)
{
    for (int t = 0; t < QUIET_TRIES; t++)
    {
        for (int ms = 0; ms < QUIET_MS; ms++)
        {
            lock_list();
            g_removing = 1;                 // no one else comes in
            int alone = g_inside == 0;
            unlock_list();
            if (alone) return 1;
            nap();
        }
        lock_list();
        g_removing = 0;                     // a slow opening: lets the others work for a moment
        unlock_list();
        nap(); nap(); nap();
    }
    return 0;
}

static void quiet_end(void)
{
    lock_list();
    g_removing = 0;
    unlock_list();
}

static int unload_at(int i)   // with g_load held and nobody inside
{
    LoadedModule* mc = &g_mods[i];
    ModHandle h = mc->Handle;

    lock_list();
    int uses = mc->Uses;
    unlock_list();
    if (uses > 0) return -1;

    codec_registry_remove(mc->Set);

    lock_list();
    for (int k = i; k < g_nmods - 1; k++) g_mods[k] = g_mods[k + 1];
    g_nmods--;
    memset(&g_mods[g_nmods], 0, sizeof(g_mods[g_nmods]));
    unlock_list();

    mod_close(h);
    return 1;
}

static int unload_named(const char* module)   // 0 = todos
{
    int r = 0, n = 0;
    codec_lock(&g_unload);
    if (t_inside || !quiet_begin()) { codec_unlock(&g_unload); return module ? -1 : 0; }
    codec_lock(&g_load);
    for (int i = g_nmods - 1; i >= 0; i--)
    {
        if (module && (!g_mods[i].Set->Module || strcmp(g_mods[i].Set->Module, module) != 0)) continue;
        r = unload_at(i);
        n += r == 1;
        if (module) break;
    }
    codec_unlock(&g_load);
    quiet_end();
    codec_unlock(&g_unload);
    return module ? r : n;
}

int codec_plugin_unload(const char* module)
{
    int found = 0, uses = 0;
    if (!module) return 0;
    lock_list();
    for (int i = 0; i < g_nmods; i++)
        if (g_mods[i].Set->Module && strcmp(g_mods[i].Set->Module, module) == 0) { found = 1; uses = g_mods[i].Uses; }
    unlock_list();
    if (!found)   return 0;
    if (uses > 0) return -1;                // without making anybody wait
    return unload_named(module);
}

int codec_plugins_unload_all(void) { return unload_named(0); }

// Quem pergunta ao CARREGADOR quer saber o que ESTA carregado agora -- nao dispara carga
// nenhuma. A resolucao acontece em quem ABRE um codec (codec_plugin_ensure), que e o unico
// momento em que se sabe do que o processo precisa.
static void ensure_loaded(void) { }

int codec_plugins_count(void) { ensure_loaded(); return g_nmods; }

const char* codec_plugin_module_name(int index)
{
    ensure_loaded();
    if (index < 0 || index >= g_nmods || !g_mods[index].Set) return "";
    return g_mods[index].Set->Module ? g_mods[index].Set->Module : "";
}

int codec_plugin_module_uses(int index)
{
    ensure_loaded();
    if (index < 0 || index >= g_nmods) return 0;
    return g_mods[index].Uses;
}
