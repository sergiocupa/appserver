//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Implementacao de gw_path para Windows (Win32) e Linux (POSIX).

#include "gw_path.h"
#include "gw_base.h"     // GW_ALLOC/GW_FREE (memory_pool da xplatbase)
#include "atomics.h"     // cota de teste e trava da tabela de arquivos com falha (gravacao conferida)
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

#ifdef _WIN32
  #include <windows.h>
  #include <winioctl.h>   // FSCTL_SET_SPARSE
  #include <io.h>         // _get_osfhandle
#else
  #include <sys/stat.h>
  #include <sys/types.h>
  #include <dirent.h>
  #include <unistd.h>
#endif

char* gw_path_join(char* out, size_t size, const char* base, const char* leaf)
{
    if (!out || size == 0) return out;
    if (!base || !*base) { snprintf(out, size, "%s", leaf ? leaf : ""); return out; }
    if (!leaf || !*leaf) { snprintf(out, size, "%s", base); return out; }

    size_t n = strlen(base);
    int    has_sep = (base[n - 1] == '/' || base[n - 1] == '\\');
    while (*leaf == '/' || *leaf == '\\') leaf++;   // evita "a//b"
    snprintf(out, size, has_sep ? "%s%s" : "%s/%s", base, leaf);
    return out;
}

void gw_path_normalize(char* path)
{
    if (!path) return;
    for (char* p = path; *p; p++) if (*p == '\\') *p = '/';
}

int gw_file_exists(const char* path)
{
#ifdef _WIN32
    DWORD a = GetFileAttributesA(path);
    return (a != INVALID_FILE_ATTRIBUTES) && !(a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

int gw_dir_exists(const char* path)
{
#ifdef _WIN32
    DWORD a = GetFileAttributesA(path);
    return (a != INVALID_FILE_ATTRIBUTES) && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static int gw_mkdir_one(const char* path)
{
#ifdef _WIN32
    if (CreateDirectoryA(path, 0)) return 1;
    return GetLastError() == ERROR_ALREADY_EXISTS;
#else
    if (mkdir(path, 0775) == 0) return 1;
    return gw_dir_exists(path);
#endif
}

int gw_mkdir_p(const char* path)
{
    if (!path || !*path) return 0;
    if (gw_dir_exists(path)) return 1;

    char buf[1024];
    snprintf(buf, sizeof(buf), "%s", path);
    gw_path_normalize(buf);

    // Pula a raiz ("/" ou "C:/") para nao tentar cria-la.
    char* p = buf;
    if (p[0] == '/') p++;
    else if (p[0] && p[1] == ':') p += (p[2] == '/') ? 3 : 2;

    for (; *p; p++)
    {
        if (*p != '/') continue;
        *p = '\0';
        if (buf[0] && !gw_mkdir_one(buf)) { *p = '/'; return 0; }
        *p = '/';
    }
    return gw_mkdir_one(buf);
}

int gw_rmtree(const char* path)
{
    if (!path || !*path) return 0;

#ifdef _WIN32
    DWORD attr = GetFileAttributesA(path);
    if (attr == INVALID_FILE_ATTRIBUTES) return 1;   // ja nao existe

    if (!(attr & FILE_ATTRIBUTE_DIRECTORY))
    {
        // Somente-leitura impede o DeleteFile; o mp4 recem-gravado tambem pode estar
        // com lock transitorio (antivirus), por isso o atributo e limpo antes.
        SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);
        return DeleteFileA(path) != 0;
    }

    char pat[1024];
    snprintf(pat, sizeof(pat), "%s/*", path);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    int ok = 1;
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
            char child[1024];
            gw_path_join(child, sizeof(child), path, fd.cFileName);
            if (!gw_rmtree(child)) ok = 0;
        }
        while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);
    if (!RemoveDirectoryA(path)) ok = 0;
    return ok;
#else
    struct stat st;
    if (lstat(path, &st) != 0) return 1;             // ja nao existe
    if (!S_ISDIR(st.st_mode)) return unlink(path) == 0;

    DIR* d = opendir(path);
    int ok = 1;
    if (d)
    {
        struct dirent* e;
        while ((e = readdir(d)) != 0)
        {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            char child[1024];
            gw_path_join(child, sizeof(child), path, e->d_name);
            if (!gw_rmtree(child)) ok = 0;
        }
        closedir(d);
    }
    if (rmdir(path) != 0) ok = 0;
    return ok;
#endif
}

int gw_dir_list(const char* dir, GwDirEntryFn cb, void* user)
{
    if (!dir || !*dir) return -1;
    int count = 0;

#ifdef _WIN32
    char pat[1024];
    snprintf(pat, sizeof(pat), "%s/*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    do
    {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
        count++;
        if (cb) cb(user, fd.cFileName, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
    }
    while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR* d = opendir(dir);
    if (!d) return -1;
    struct dirent* e;
    while ((e = readdir(d)) != 0)
    {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        count++;
        if (cb)
        {
            char child[1024];
            gw_path_join(child, sizeof(child), dir, e->d_name);
            cb(user, e->d_name, gw_dir_exists(child));
        }
    }
    closedir(d);
#endif
    return count;
}

// ---- arquivo grande --------------------------------------------------------

FILE* gw_fopen_rb(const char* path)
{
#ifdef _WIN32
    FILE* f = 0;
    if (fopen_s(&f, path, "rb") != 0) return 0;
    return f;
#else
    return fopen(path, "rb");
#endif
}

int gw_fseek64(FILE* f, int64_t off, int origin)
{
#ifdef _WIN32
    return _fseeki64(f, off, origin);
#else
    return fseeko(f, (off_t)off, origin);
#endif
}

int64_t gw_ftell64(FILE* f)
{
#ifdef _WIN32
    return _ftelli64(f);
#else
    return (int64_t)ftello(f);
#endif
}

int gw_arquivo_esparso(FILE* f)
{
    if (!f) return 0;
#ifdef _WIN32
    {
        DWORD ret = 0;
        HANDLE h = (HANDLE)_get_osfhandle(_fileno(f));
        return h != INVALID_HANDLE_VALUE && DeviceIoControl(h, FSCTL_SET_SPARSE, 0, 0, 0, 0, &ret, 0) ? 1 : 0;
    }
#else
    return 1;
#endif
}

// ---- gravacao conferida ------------------------------------------------------------------

static xatomic_int64 g_cota = -1;      // bytes que ainda podem ser gravados; -1 = sem limite (so o teste muda)
static xatomic_int   g_trava = 0;      // protege a tabela abaixo (disputa rara: so ha escrita nela quando algo falha)
#define GW_MARCADOS 256
static FILE* g_marcados[GW_MARCADOS];  // arquivos com gravacao que falhou, ate o gw_fclose deles
static int   g_transbordo;             // mais falhas simultaneas do que cabem: todo gw_fclose passa a falhar

static void trava(void)    { int e = 0; while (!atomic_cas_inline(&g_trava, &e, 1)) e = 0; }
static void destrava(void) { atomic_set_inline(&g_trava, 0); }

static void marca(FILE* f)
{
    int i;
    trava();
    for (i = 0; i < GW_MARCADOS; i++) if (g_marcados[i] == f) break;
    if (i == GW_MARCADOS) for (i = 0; i < GW_MARCADOS && g_marcados[i]; i++) {}
    if (i < GW_MARCADOS) g_marcados[i] = f; else g_transbordo = 1;
    destrava();
}

static int desmarca(FILE* f)
{
    int i, achou = 0;
    trava();
    for (i = 0; i < GW_MARCADOS; i++) if (g_marcados[i] == f) { g_marcados[i] = 0; achou = 1; }
    if (g_transbordo) achou = 1;
    destrava();
    return achou;
}

static xatomic_int64 g_gravados = 0;   // bytes que ja passaram por gw_fwrite (so para o teste medir)
static xatomic_int   g_disparou = 0;   // a cota de teste ja cortou alguma gravacao

void gw_falha_de_gravacao_apos(long long bytes) { atomic_set_inline(&g_disparou, 0); atomic_set64_inline(&g_cota, bytes < 0 ? -1 : (int64_t)bytes); }
int  gw_falha_de_gravacao_aconteceu(void)      { return atomic_get_inline(&g_disparou); }
long long gw_bytes_gravados(void)              { return (long long)atomic_get64_inline(&g_gravados); }

// Quantos dos n bytes a cota de teste deixa gravar (n, sem cota).
static size_t cabe_na_cota(size_t n)
{
    int64_t c = atomic_get64_inline(&g_cota);
    while (c >= 0)
    {
        int64_t novo = c > (int64_t)n ? c - (int64_t)n : 0;
        if (atomic_cas64_inline(&g_cota, &c, novo)) return c > (int64_t)n ? n : (size_t)c;
    }
    return n;
}

int gw_fwrite(const void* p, size_t n, FILE* f)
{
    size_t pode, w;
    if (!f) return 0;
    if (n == 0) return 1;
    pode = cabe_na_cota(n);
    if (pode < n) atomic_set_inline(&g_disparou, 1);
    w = pode ? fwrite(p, 1, pode, f) : 0;
    atomic_add64_inline(&g_gravados, (int64_t)w);
    if (w != n) { marca(f); return 0; }
    return 1;
}

int gw_fprintf(FILE* f, const char* fmt, ...)
{
    char pilha[1024], *buf = pilha; int n, ok; va_list ap;
    if (!f) return 0;
    va_start(ap, fmt); n = vsnprintf(pilha, sizeof(pilha), fmt, ap); va_end(ap);
    if (n < 0) { marca(f); return 0; }
    if ((size_t)n >= sizeof(pilha))
    {
        buf = (char*)GW_ALLOC((size_t)n + 1);
        if (!buf) { marca(f); return 0; }
        va_start(ap, fmt); vsnprintf(buf, (size_t)n + 1, fmt, ap); va_end(ap);
    }
    ok = gw_fwrite(buf, (size_t)n, f);
    if (buf != pilha) GW_FREE(buf);
    return ok;
}

int gw_fclose(FILE* f)
{
    int falhou;
    if (!f) return -1;
    falhou = desmarca(f) || ferror(f) != 0;   // desmarca ANTES: depois do fclose o endereco pode voltar noutro fopen
    if (fclose(f) != 0) falhou = 1;
    return falhou ? -1 : 0;
}
