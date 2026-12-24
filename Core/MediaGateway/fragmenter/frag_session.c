//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Implementacao de frag_session. Estado em disco (session.json via yason) + um registro
//  em memoria apenas dos jobs EM EXECUCAO (id -> GwControl), que e o unico dado que nao
//  faz sentido persistir: ao reiniciar, nao ha job em voo.

#include "frag_session.h"
#include "frag_context_internal.h"
#include "yason_build.h"
#include "gw_path.h"
#include "gw_base.h"          // GW_ALLOC/GW_FREE (memory_pool)
#include "memory_pool.h"      // memop_get_stats: balanco de memoria por sessao
#include "mem_leak_watch.h"   // varredura de alcancabilidade no fim do job
#include "thread_handler.h"   // xmutex_t
#include "atomics.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>   // atoi/atof na leitura da config
#include <time.h>
#ifdef _WIN32
#include <windows.h>   // MoveFileExA: troca do session.json
#else
#include <unistd.h>    // usleep
#endif


// O estado que era global (a raiz, as travas, os jobs) mora no contexto (frag_context_internal.h):
// uma biblioteca de midia por FragContext, e varias no mesmo processo. A API sem contexto usa o
// contexto padrao, que e o de sempre (pendencia 3.1, 16/11).
static FragContext g_default = { .root = "web/hls", .cut_mode = GW_CUT_RECODE, .prefix = "/hls" };

FragContext* frag_context_default(void) { return &g_default; }

void frag_session_set_leak_scan_in(FragContext* ctx, int on) { ctx->leak_scan = on ? 1 : 0; }

const char* frag_state_name(FragState s)
{
    switch (s)
    {
        case FRAG_IDLE:      return "idle";
        case FRAG_READY:     return "ready";
        case FRAG_RUNNING:   return "running";
        case FRAG_DONE:      return "done";
        case FRAG_CANCELLED: return "cancelled";
        default:             return "error";
    }
}

static FragState frag_state_parse(const char* n)
{
    if (!n) return FRAG_IDLE;
    if (strcmp(n, "ready") == 0)     return FRAG_READY;
    if (strcmp(n, "running") == 0)   return FRAG_RUNNING;
    if (strcmp(n, "done") == 0)      return FRAG_DONE;
    if (strcmp(n, "cancelled") == 0) return FRAG_CANCELLED;
    if (strcmp(n, "error") == 0)     return FRAG_ERROR;
    return FRAG_IDLE;
}

// Id so com [A-Za-z0-9_-]: ele vira nome de pasta e componente de URL, entao nada de
// separadores nem "..", que sairiam da raiz de sessoes.
static int id_is_safe(const char* id)
{
    if (!id || !*id) return 0;
    for (const char* p = id; *p; p++)
    {
        char c = *p;
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok) return 0;
    }
    return strlen(id) < FRAG_ID_MAX;
}

static void iso_now(char* out, size_t size)
{
    time_t t = time(0);
    struct tm tm;
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    strftime(out, size, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static void reconcile_interrupted(FragContext* ctx);
static Element* read_journal(const char* arq, const char* id);

int frag_session_init_in(FragContext* ctx, const char* root)
{
    if (root && *root)
    {
        snprintf(ctx->root, sizeof(ctx->root), "%s", root);
        gw_path_normalize(ctx->root);
    }
    if (!ctx->ready) { thread_mutex_init_inline(&ctx->lock); thread_mutex_init_inline(&ctx->edit); ctx->ready = 1; }
    if (!gw_mkdir_p(ctx->root)) return 0;
    if (root && *root) reconcile_interrupted(ctx);   // a subida de verdade informa a raiz
    return 1;
}

FragContext* frag_context_create(const char* root)
{
    if (!root || !*root) return 0;
    FragContext* ctx = (FragContext*)GW_CALLOC(1, sizeof(FragContext));
    if (!ctx) return 0;
    ctx->cut_mode = GW_CUT_RECODE;
    snprintf(ctx->prefix, sizeof(ctx->prefix), "%s", "/hls");
    ctx->created = 1;
    if (!frag_session_init_in(ctx, root))
    {
        thread_mutex_destroy_inline(&ctx->lock);
        thread_mutex_destroy_inline(&ctx->edit);
        GW_FREE(ctx);
        return 0;
    }
    return ctx;
}

int frag_context_destroy(FragContext* ctx, int timeout_ms)
{
    if (!ctx || !ctx->created) return 0;
    frag_live_free_in(ctx);                         // as transmissoes ao vivo param antes
    int n_remaining = frag_session_cancel_all_in(ctx, timeout_ms);
    if (n_remaining) return n_remaining;                        // ainda ha job usando o contexto: nao libera
    thread_mutex_destroy_inline(&ctx->lock);
    thread_mutex_destroy_inline(&ctx->edit);
    GW_FREE(ctx);
    return 0;
}

int frag_session_dir_in(FragContext* ctx, const char* id, char* out, size_t size)
{
    if (!id_is_safe(id) || !out || size == 0) return 0;
    gw_path_join(out, size, ctx->root, id);
    return 1;
}

int frag_session_source_path_in(FragContext* ctx, const char* id, char* out, size_t size)
{
    char dir[768];
    if (!frag_session_dir_in(ctx, id, dir, sizeof(dir))) return 0;
    gw_path_join(out, size, dir, "source.mp4");
    return 1;
}

static int clear_output_locked(FragContext* ctx, const char* id);
static void edit_clear_tracks(Element* root, void* user);

int frag_session_prepare_dir_in(FragContext* ctx, const char* id)
{
    char dir[768];
    if (!ctx->ready) frag_session_init_in(ctx, 0);
    if (!frag_session_dir_in(ctx, id, dir, sizeof(dir))) return FRAG_DIR_NO_FOLDER;
    thread_mutex_lock_inline(&ctx->edit);
    int rc = FRAG_DIR_OK;
    if (frag_session_running_in(ctx, id)) rc = FRAG_DIR_IN_USE;
    else if (!gw_mkdir_p(ctx->root)) rc = FRAG_DIR_NO_ROOT;
    else if (!(frag_session_exists_in(ctx, id) ? clear_output_locked(ctx, id) : gw_rmtree(dir))) rc = FRAG_DIR_IN_USE;
    else if (!gw_mkdir_p(dir)) rc = FRAG_DIR_NO_FOLDER;
    thread_mutex_unlock_inline(&ctx->edit);
    return rc;
}

static int session_file(FragContext* ctx, const char* id, char* out, size_t size)
{
    char dir[768];
    if (!frag_session_dir_in(ctx, id, dir, sizeof(dir))) return 0;
    gw_path_join(out, size, dir, "session.json");
    return 1;
}

int frag_session_exists_in(FragContext* ctx, const char* id)
{
    char f[900];
    return session_file(ctx, id, f, sizeof(f)) && gw_file_exists(f);
}

// ---- leitura / escrita do session.json ------------------------------------

static void sleep_for_ms(int ms);

Element* frag_session_read_in(FragContext* ctx, const char* id)
{
    char path[900];
    if (!session_file(ctx, id, path, sizeof(path))) return 0;

    // O arquivo e trocado inteiro a cada gravacao (session_write). No Windows, quem abre no
    // instante exato da troca recebe "acesso negado" -- o arquivo existe e esta inteiro, so nao
    // abriu. Tenta de novo por ate ~200 ms antes de desistir (RELEASE.html, item 2.1.7).
    for (int attempt = 0; attempt < 100; attempt++)
    {
        char* text = 0; int len = 0;
        if (file_read_text(path, &text, &len) && text)
        {
            Element* e = yason_parse(text, len, TREE_TYPE_JSON);
            memop_free_raw(text);
            if (e) { e->TreeType = TREE_TYPE_JSON; return e; }
        }
        if (!gw_file_exists(path)) return 0;
        sleep_for_ms(2);
    }
    return 0;
}

static void sleep_for_ms(int ms)
{
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    usleep((useconds_t)ms * 1000);
#endif
}

// Poe 'de' no lugar de 'para' de uma vez: quem le 'para' acha o arquivo velho ou o novo, inteiro.
// No Windows a troca falha enquanto alguem tem 'para' aberto para leitura; e por instantes, entao
// tenta de novo.
static int swap_file(const char* from_path, const char* to_path)
{
#ifdef _WIN32
    for (int i = 0; i < 250; i++)
    {
        if (MoveFileExA(from_path, to_path, MOVEFILE_REPLACE_EXISTING)) return 1;
        sleep_for_ms(2);
    }
#else
    if (rename(from_path, to_path) == 0) return 1;
#endif
    return 0;
}

// Grava o session.json num arquivo ao lado e so entao troca. Antes o arquivo era truncado e
// regravado no lugar: quem lia nesse meio tempo achava o arquivo vazio ou pela metade, e uma
// queda no meio deixava a sessao ilegivel (RELEASE.html, item 2.1.7). Chamar com g_edit preso.
static int session_write_file(const char* path, const char* tmp, Element* root, int keep_complete)
{
    if (!path || !tmp || !root) return 0;
    root->TreeType = TREE_TYPE_JSON;
    root->Type = NODE_TYPE_OBJECT;

    StringX* s = yb_render(root);
    if (!s) return 0;
    FILE* f = 0;
    int ok = fopen_s(&f, tmp, "wb") == 0 && f;
    if (ok) { ok = gw_fwrite(s->Content, (size_t)s->Length, f); if (gw_fclose(f) != 0) ok = 0; }
    yb_free_render(s);
    if (!ok) { remove(tmp); return 0; }
    if (swap_file(tmp, path)) return 1;
    // O candidato final INTEIRO serve de journal: o boot pode concluir a troca sem apagar
    // uma saida que ja terminou. Um candidato cortado nunca fica aqui.
    if (!keep_complete) remove(tmp);
    return 0;
}

static int session_write(FragContext* ctx, const char* id, Element* root)
{
    char path[900], tmp[920];
    if (!session_file(ctx, id, path, sizeof(path))) return 0;
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    return session_write_file(path, tmp, root, 0);
}

static int session_write_final(FragContext* ctx, const char* id, Element* root)
{
    char path[900], tmp[920], dir[768];
    if (!session_file(ctx, id, path, sizeof(path)) || !frag_session_dir_in(ctx, id, dir, sizeof(dir))) return 0;
    gw_path_join(tmp, sizeof(tmp), dir, "session.final.json");
    return session_write_file(path, tmp, root, 1);
}

// Remove o campo 'name' (se existir) para que o setter possa reescreve-lo sem duplicar.
static void drop_field(Element* root, const char* name)
{
    if (!root) return;
    for (int i = 0; i < root->Children.Count; i++)
    {
        Element* c = root->Children.Items[i];
        if (!yason_string_equals(&c->Name, name)) continue;
        yb_free(c);
        for (int j = i; j + 1 < root->Children.Count; j++) root->Children.Items[j] = root->Children.Items[j + 1];
        root->Children.Count--;
        return;
    }
}

static void touch_updated(Element* root)
{
    char now[32]; iso_now(now, sizeof(now));
    drop_field(root, "updated");
    yb_str(root, "updated", now);
}

// Le, aplica 'edit' e regrava. Assim nenhum caminho de erro deixa o arquivo pela metade.
typedef void (*FragEditFn)(Element* root, void* user);
static int session_edit_locked(FragContext* ctx, const char* id, FragEditFn edit, void* user)
{
    Element* root = frag_session_read_in(ctx, id);
    int ok = 0;
    if (root)
    {
        edit(root, user);
        touch_updated(root);
        ok = session_write(ctx, id, root);
        yb_free(root);
    }
    return ok;
}

static int session_edit(FragContext* ctx, const char* id, FragEditFn edit, void* user)
{
    if (!ctx->ready) frag_session_init_in(ctx, 0);
    thread_mutex_lock_inline(&ctx->edit);    // ler-alterar-gravar e uma operacao so
    int ok = session_edit_locked(ctx, id, edit, user);
    thread_mutex_unlock_inline(&ctx->edit);
    return ok;
}

// ---- criacao / remocao ----------------------------------------------------

// Chamar com g_edit preso, inclusive ao clonar uma sessao.
static int session_create_locked(FragContext* ctx, const char* name, char* out_id, size_t id_size)
{

    char now[32]; iso_now(now, sizeof(now));

    // Id legivel e ordenavel: sAAAAMMDD-HHMMSS (-N se colidir no mesmo segundo).
    // Formatado a parte do timestamp ISO porque o id vira nome de PASTA e segmento de
    // URL: so pode conter [A-Za-z0-9_-].
    char stamp[32];
    {
        time_t t = time(0);
        struct tm tm;
#ifdef _WIN32
        gmtime_s(&tm, &t);
#else
        gmtime_r(&t, &tm);
#endif
        strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    }

    char id[FRAG_ID_MAX];
    snprintf(id, sizeof(id), "s%s", stamp);
    char dir[768];
    for (int n = 0; ; n++)
    {
        if (!frag_session_dir_in(ctx, id, dir, sizeof(dir))) return 0;
        if (!gw_dir_exists(dir) && !gw_file_exists(dir)) break;
        if (n >= 99) return 0; // nunca sobrescreve a centesima sessao nem uma pasta orfa
        snprintf(id, sizeof(id), "s%s-%d", stamp, n + 1);
    }
    if (!gw_mkdir_p(dir)) return 0;

    Element* root = yb_root_object();
    yb_str(root, "id", id);
    yb_str(root, "name", (name && *name) ? name : id);
    yb_str(root, "created", now);
    yb_str(root, "updated", now);
    yb_str(root, "state", frag_state_name(FRAG_IDLE));
    yb_str(root, "message", "");
    yb_array(root, "tracks");
    int ok = session_write(ctx, id, root);
    yb_free(root);
    if (!ok) { gw_rmtree(dir); return 0; }
    if (out_id && id_size) snprintf(out_id, id_size, "%s", id);
    return 1;
}

int frag_session_create_in(FragContext* ctx, const char* name, char* out_id, size_t id_size)
{
    if (!ctx->ready) frag_session_init_in(ctx, 0);
    thread_mutex_lock_inline(&ctx->edit);
    int ok = session_create_locked(ctx, name, out_id, id_size);
    thread_mutex_unlock_inline(&ctx->edit);
    if (!ok && out_id && id_size) out_id[0] = '\0';
    return ok;
}

int frag_session_delete_in(FragContext* ctx, const char* id)
{
    char dir[768];
    if (!frag_session_dir_in(ctx, id, dir, sizeof(dir))) return 0;
    if (!ctx->ready) frag_session_init_in(ctx, 0);

    // Apagar a pasta debaixo de uma fragmentacao em andamento deixaria o encoder
    // gravando em arquivos orfaos; cancela e espera a saida cooperativa. A espera era de 200
    // voltas de "cede a vez" -- quase nada: a pasta saia com o job vivo (RELEASE.html, 2.1.7).
    // Agora espera de verdade, ate 30 s (o job sai no fim do quadro ou do segmento em curso);
    // se nao saiu, nao apaga.
    if (frag_session_cancel_in(ctx, id))
    {
        for (int ms = 0; ms < 30000 && frag_session_running_in(ctx, id); ms += 5) sleep_for_ms(5);
        if (frag_session_running_in(ctx, id)) return 0;
    }

    thread_mutex_lock_inline(&ctx->edit);
    int ok = !frag_session_running_in(ctx, id) && gw_rmtree(dir);
    thread_mutex_unlock_inline(&ctx->edit);
    return ok;
}

typedef struct { const char* dir; int failed; } ClearCtx;

static void clear_entry(void* user, const char* name, int is_dir)
{
    (void)is_dir;
    ClearCtx* c = (ClearCtx*)user;
    if (strcmp(name, "session.json") == 0) return;   // o estado da sessao sobrevive
    char child[900];
    gw_path_join(child, sizeof(child), c->dir, name);
    if (!gw_rmtree(child)) c->failed = 1;
}

static int clear_output_locked(FragContext* ctx, const char* id)
{
    char dir[768];
    if (!frag_session_dir_in(ctx, id, dir, sizeof(dir))) return 0;
    if (!gw_dir_exists(dir)) return gw_mkdir_p(dir);

    ClearCtx c; c.dir = dir; c.failed = 0;
    if (gw_dir_list(dir, clear_entry, &c) < 0 || c.failed) return 0;
    return !frag_session_exists_in(ctx, id) || session_edit_locked(ctx, id, edit_clear_tracks, 0);
}

int frag_session_clear_output_in(FragContext* ctx, const char* id)
{
    if (!ctx->ready) frag_session_init_in(ctx, 0);
    thread_mutex_lock_inline(&ctx->edit);
    int ok = !frag_session_running_in(ctx, id) && clear_output_locked(ctx, id);
    thread_mutex_unlock_inline(&ctx->edit);
    return ok;
}

// ---- listagem --------------------------------------------------------------

typedef struct { Element* arr; FragContext* ctx; } ListCtx;

// Copia para o item da lista um objeto do session.json, so com os campos escalares.
static void list_object(Element* it, Element* s, const char* item_name)
{
    Element* o = 0;
    for (int i = 0; i < s->Children.Count; i++)
        if (yason_string_equals(&s->Children.Items[i]->Name, item_name)) { o = s->Children.Items[i]; break; }
    if (!o || o->Type != NODE_TYPE_OBJECT) return;
    Element* m = yb_object(it, item_name);
    for (int i = 0; i < o->Children.Count; i++)
    {
        Element* f = o->Children.Items[i];
        if (f->Type == NODE_TYPE_ARRAY || f->Type == NODE_TYPE_OBJECT) continue;
        Element* d = yb__child(m, f->Name.Content, NODE_TYPE_FIELD);
        d->IsString = f->IsString;
        if (f->Value.Length > 0) yason_string_append(&d->Value, f->Value.Content);
    }
}

static void list_entry(void* user, const char* name, int is_dir)
{
    if (!is_dir) return;
    ListCtx* c = (ListCtx*)user;
    FragContext* ctx = c->ctx;
    Element* s = frag_session_read_in(ctx, name);
    if (!s) return;   // pasta sem session.json: nao e uma sessao desta ferramenta

    Element* it = yb_array_object(c->arr);
    // Copia os campos escalares do session.json (sem 'tracks', que so interessa no detalhe).
    for (int i = 0; i < s->Children.Count; i++)
    {
        Element* f = s->Children.Items[i];
        if (f->Type == NODE_TYPE_ARRAY || f->Type == NODE_TYPE_OBJECT) continue;
        Element* d = yb__child(it, f->Name.Content, NODE_TYPE_FIELD);
        d->IsString = f->IsString;
        if (f->Value.Length > 0) yason_string_append(&d->Value, f->Value.Content);
    }
    list_object(it, s, "media");     // metadados do video (biblioteca)
    list_object(it, s, "formats");   // manifestos prontos para tocar
    yb_bool(it, "running", frag_session_running_in(ctx, name));
    yb_free(s);
}

Element* frag_session_list_in(FragContext* ctx)
{
    if (!ctx->ready) frag_session_init_in(ctx, 0);
    Element* root = yb_root_object();
    ListCtx c; c.arr = yb_array(root, "sessions"); c.ctx = ctx;
    gw_dir_list(ctx->root, list_entry, &c);
    return root;
}

// ---- setters ---------------------------------------------------------------

typedef struct { FragState state; const char* message; } StateArg;
static void edit_state(Element* root, void* user)
{
    StateArg* a = (StateArg*)user;
    drop_field(root, "state");   drop_field(root, "message");
    yb_str(root, "state", frag_state_name(a->state));
    yb_str(root, "message", a->message ? a->message : "");
}
int frag_session_set_state_in(FragContext* ctx, const char* id, FragState state, const char* message)
{
    StateArg a = { state, message };
    return session_edit(ctx, id, edit_state, &a);
}

typedef struct { const char *kind, *device, *codec; int w, h; double fps, dur; } InArg;
static void edit_input(Element* root, void* user)
{
    InArg* a = (InArg*)user;
    drop_field(root, "input");
    Element* in = yb_object(root, "input");
    yb_str(in, "kind",   a->kind   ? a->kind   : "file");
    yb_str(in, "device", a->device ? a->device : "");
    yb_str(in, "codec",  a->codec  ? a->codec  : "");
    yb_int(in, "width",  a->w);
    yb_int(in, "height", a->h);
    yb_num(in, "fps",      a->fps, 3);
    yb_num(in, "duration", a->dur, 3);
}
int frag_session_set_input_in(FragContext* ctx, const char* id, const char* kind, const char* device, const char* codec,
                           int width, int height, double fps, double duration)
{
    InArg a = { kind, device, codec, width, height, fps, duration };
    return session_edit(ctx, id, edit_input, &a);
}

typedef struct { const char *proto, *codec; int w, h; double fps; int bitrate; } OutArg;
static void edit_output(Element* root, void* user)
{
    OutArg* a = (OutArg*)user;
    drop_field(root, "output");
    Element* o = yb_object(root, "output");
    yb_str(o, "protocol", a->proto ? a->proto : "");
    yb_str(o, "codec",    a->codec ? a->codec : "");
    yb_int(o, "width",   a->w);
    yb_int(o, "height",  a->h);
    yb_num(o, "fps",     a->fps, 3);
    yb_int(o, "bitrate", a->bitrate);
}
int frag_session_set_output_in(FragContext* ctx, const char* id, const char* protocol, const char* codec,
                            int width, int height, double fps, int bitrate)
{
    OutArg a = { protocol, codec, width, height, fps, bitrate };
    return session_edit(ctx, id, edit_output, &a);
}

typedef struct { const char* protocol; const char* playlist; double elapsed; } ResArg;
static void edit_result(Element* root, void* user)
{
    ResArg* a = (ResArg*)user;
    drop_field(root, "protocol"); drop_field(root, "playlist"); drop_field(root, "elapsed");
    yb_str(root, "protocol", a->protocol ? a->protocol : "");
    yb_str(root, "playlist", a->playlist ? a->playlist : "");
    yb_num(root, "elapsed", a->elapsed, 1);
}
int frag_session_set_result_in(FragContext* ctx, const char* id, const char* protocol, const char* playlist, double elapsed_sec)
{
    ResArg a = { protocol, playlist, elapsed_sec };
    return session_edit(ctx, id, edit_result, &a);
}

typedef struct { const char* key_name; const char* url; } FmtArg;
static void edit_format(Element* root, void* user)
{
    FmtArg* a = (FmtArg*)user;
    Element* f = 0;
    for (int i = 0; i < root->Children.Count; i++)
        if (yason_string_equals(&root->Children.Items[i]->Name, "formats")) { f = root->Children.Items[i]; break; }
    if (f && f->Type != NODE_TYPE_OBJECT) { drop_field(root, "formats"); f = 0; }
    if (!f) f = yb_object(root, "formats");
    drop_field(f, a->key_name);
    if (a->url && *a->url) yb_str(f, a->key_name, a->url);
}
int frag_session_set_format_in(FragContext* ctx, const char* id, const char* key, const char* url)
{
    if (!key || !*key) return 0;
    FmtArg a = { key, url };
    return session_edit(ctx, id, edit_format, &a);
}

static void edit_cut_mode(Element* root, void* user)
{
    const char* mode = (const char*)user;
    drop_field(root, "cutFiles");
    if (mode && *mode) yb_str(root, "cutFiles", mode);
}
int frag_session_set_cut_mode_in(FragContext* ctx, const char* id, const char* mode)
{
    if (mode && *mode && strcmp(mode, "recode") != 0 && strcmp(mode, "smart") != 0 && strcmp(mode, "copy") != 0
        && strcmp(mode, "showall") != 0) return 0;
    return session_edit(ctx, id, edit_cut_mode, (void*)mode);
}

// ---- biblioteca ------------------------------------------------------------

#define FNV_BASE  1469598103934665603ULL
#define FNV_PRIME 1099511628211ULL
static uint64_t fnv_add(uint64_t h, const void* p, size_t n)
{
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= FNV_PRIME; }
    return h;
}
// Campo com separador: "ab"+"c" e "a"+"bc" nao podem dar o mesmo hash.
static uint64_t fnv_field(uint64_t h, const char* s) { h = fnv_add(h, s, strlen(s)); return fnv_add(h, "", 1); }

int frag_video_id(const char* source_path, char* out, size_t size, int* by_metadata, Mp4Meta* meta)
{
    Mp4Meta local; Mp4Meta* m = meta ? meta : &local;
    if (by_metadata) *by_metadata = 0;
    if (!mp4_metadata(source_path, m)) memset(m, 0, sizeof(*m));
    uint64_t h = FNV_BASE;
    if (mp4_metadata_is_descriptive(m))
    {
        int w = 0, ht = 0; double dur = 0.0;
        mp4_video_info(source_path, &w, &ht, 0, 0, &dur);
        char extra[64]; snprintf(extra, sizeof(extra), "%lld|%dx%d", (long long)(dur * 1000.0 + 0.5), w, ht);
        h = fnv_field(h, "metadados");
        h = fnv_field(h, m->Title); h = fnv_field(h, m->Author); h = fnv_field(h, m->Album);
        h = fnv_field(h, m->Data);   h = fnv_field(h, m->Description); h = fnv_field(h, extra);
        if (by_metadata) *by_metadata = 1;
    }
    else
    {
        FILE* f = 0;
        if (fopen_s(&f, source_path, "rb") != 0) f = 0;
        if (!f) return 0;
        uint8_t* buf = (uint8_t*)GW_ALLOC(1 << 20);
        if (!buf) { fclose(f); return 0; }
        h = fnv_field(h, "conteudo");
        size_t n;
        while ((n = fread(buf, 1, 1 << 20, f)) > 0) h = fnv_add(h, buf, n);
        GW_FREE(buf);
        fclose(f);
    }
    snprintf(out, size, "%016llx", (unsigned long long)h);
    return 1;
}

// Estado de RESULTADO fora: a saida foi limpa (ou nunca existiu nesta pasta), entao o que
// dizia "pronto, manifesto tal" e mentira. Sem isto, juntar a sessao a pasta de um video ja
// preparado levava o "done" e o manifesto do video ANTERIOR (medido: a biblioteca apontava
// para a pasta de outro video).
static void clear_result(Element* root, FragState new_state)
{
    static const char* fields[] = { "protocol", "playlist", "elapsed", "tracks", "memory", "state", "message", "formats" };
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) drop_field(root, fields[i]);
    yb_array(root, "tracks");
    yb_str(root, "state", frag_state_name(new_state));
    yb_str(root, "message", "");
}

int frag_session_has_media_in(FragContext* ctx, const char* id)
{
    Element* root = frag_session_read_in(ctx, id);
    if (!root) return 0;
    Element* m = yason_find_element(root, "media");
    int has_meta = m != 0;
    yb_free(root);
    return has_meta;
}

int frag_session_fork_in(FragContext* ctx, const char* id, char* out_id, size_t id_size)
{
    char new_name[FRAG_ID_MAX] = "", dir[768];
    if (!ctx->ready) frag_session_init_in(ctx, 0);
    thread_mutex_lock_inline(&ctx->edit);
    Element* root = frag_session_read_in(ctx, id);
    int ok = root && session_create_locked(ctx, 0, new_name, sizeof(new_name));
    if (ok)
    {
        // A configuracao e a criacao do clone pertencem a MESMA transacao de edicao.
        char now_iso[32]; iso_now(now_iso, sizeof(now_iso));
        drop_field(root, "id"); drop_field(root, "name"); drop_field(root, "created"); drop_field(root, "media");
        yb_str(root, "id", new_name); yb_str(root, "name", new_name); yb_str(root, "created", now_iso);
        clear_result(root, FRAG_IDLE);
        touch_updated(root);
        ok = session_write(ctx, new_name, root);
        if (!ok && frag_session_dir_in(ctx, new_name, dir, sizeof(dir))) gw_rmtree(dir); // so o clone criado aqui
    }
    if (root) yb_free(root);
    thread_mutex_unlock_inline(&ctx->edit);
    if (out_id && id_size) snprintf(out_id, id_size, "%s", ok ? new_name : "");
    return ok;
}

static void edit_id(Element* root, void* user)
{
    drop_field(root, "id");
    yb_str(root, "id", (const char*)user);
}

int frag_session_adopt_in(FragContext* ctx, const char* id, const char* new_id)
{
    if (!id_is_safe(id) || !id_is_safe(new_id)) return 0;
    if (!ctx->ready) frag_session_init_in(ctx, 0);
    thread_mutex_lock_inline(&ctx->edit);
    // job_begin tambem toma ctx->edit antes de ctx->lock: nenhum job entra enquanto os nomes mudam.
    if (frag_session_running_in(ctx, new_id) || frag_session_running_in(ctx, id))
    { thread_mutex_unlock_inline(&ctx->edit); return -1; }
    if (strcmp(id, new_id) == 0)
    { int exists = frag_session_exists_in(ctx, id); thread_mutex_unlock_inline(&ctx->edit); return exists; }

    char from_path[768], to_path[768], stage_dir[900], backup[900], meta[1000], tmp[1020];
    frag_session_dir_in(ctx, id, from_path, sizeof(from_path)); frag_session_dir_in(ctx, new_id, to_path, sizeof(to_path));
    snprintf(stage_dir, sizeof(stage_dir), "%s/.adopt-new-%s-%s", ctx->root, id, new_id);
    snprintf(backup, sizeof(backup), "%s/.adopt-old-%s-%s", ctx->root, id, new_id);
    Element* root = frag_session_read_in(ctx, id);
    Element* old_doc = 0;
    int ok = 0, saved_backup = 0, moveu = 0, stage_created = 0;
    if (!root || !gw_dir_exists(from_path) || gw_file_exists(to_path)
        || gw_dir_exists(stage_dir) || gw_file_exists(stage_dir) || gw_dir_exists(backup) || gw_file_exists(backup)) goto end;

    old_doc = frag_session_read_in(ctx, new_id);
    Element* created = old_doc ? yason_find_element(old_doc, "created") : 0;
    if (created && created->Value.Content)
    { drop_field(root, "created"); yb_str(root, "created", created->Value.Content); }
    edit_id(root, (void*)new_id);
    clear_result(root, FRAG_READY);
    touch_updated(root);

    // Primeiro prova que os metadados novos podem ser gravados, sem tocar fonte nem saida velha.
    if (!gw_mkdir_p(stage_dir)) goto end;
    stage_created = 1;
    gw_path_join(meta, sizeof(meta), stage_dir, "session.json");
    snprintf(tmp, sizeof(tmp), "%s.tmp", meta);
    if (!session_write_file(meta, tmp, root, 0)) goto end;
    if (gw_dir_exists(to_path))
    {
        if (rename(to_path, backup) != 0) goto end;
        saved_backup = 1;
    }
    if (rename(from_path, to_path) != 0) goto rollback;
    moveu = 1;
    char dest_path[900]; gw_path_join(dest_path, sizeof(dest_path), to_path, "session.json");
    if (!swap_file(meta, dest_path)) goto rollback;
    ok = 1; // fonte + configuracao + identidade estao publicadas juntas; so agora sai a antiga
    if (saved_backup && !gw_rmtree(backup))
        fprintf(stderr, "[frag] adoption finished; old cleanup pending in %s\n", backup);
    goto end;

rollback:
    // Nunca apaga nenhum dos dois videos ao falhar. Se o SO recusar tambem o rollback,
    // as pastas ficam preservadas, com seus nomes informados para recuperacao.
    if (moveu && rename(to_path, from_path) != 0)
        fprintf(stderr, "[frag] failed to restore the session: data preserved in %s\n", to_path);
    if (saved_backup && rename(backup, to_path) != 0)
        fprintf(stderr, "[frag] failed to restore the target: data preserved in %s\n", backup);
end:
    if (root) yb_free(root);
    if (old_doc) yb_free(old_doc);
    // etapa so contem o candidato JSON criado por esta chamada; nunca dados de video.
    if (stage_created) gw_rmtree(stage_dir);
    thread_mutex_unlock_inline(&ctx->edit);
    return ok;
}

typedef struct { const Mp4Meta* meta; const char* file_name; int by_metadata; double duration; int width, height; } MediaArg;
static void edit_media(Element* root, void* user)
{
    MediaArg* a = (MediaArg*)user;
    drop_field(root, "media");
    Element* m = yb_object(root, "media");
    const Mp4Meta* x = a->meta;
    yb_str(m, "title",       x ? x->Title : "");
    yb_str(m, "author",      x ? x->Author : "");
    yb_str(m, "album",       x ? x->Album : "");
    yb_str(m, "date",        x ? x->Data : "");
    yb_str(m, "description", x ? x->Description : "");
    yb_str(m, "genre",       x ? x->Genre : "");
    yb_str(m, "fileName",    a->file_name ? a->file_name : "");
    yb_str(m, "hashFrom",    a->by_metadata ? "metadata" : "content");
    yb_num(m, "duration",    a->duration, 3);
    yb_int(m, "width",       a->width);
    yb_int(m, "height",      a->height);
}
int frag_session_set_media_in(FragContext* ctx, const char* id, const Mp4Meta* meta, const char* file_name, int by_metadata,
                           double duration, int width, int height)
{
    MediaArg a = { meta, file_name, by_metadata, duration, width, height };
    return session_edit(ctx, id, edit_media, &a);
}

typedef struct { long long live, osres; unsigned long long allocs, frees; } MemArg;
static void edit_memory(Element* root, void* user)
{
    MemArg* a = (MemArg*)user;
    drop_field(root, "memory");
    Element* m = yb_object(root, "memory");
    yb_int(m, "liveDelta",       a->live);    // (alloc-free) no fim menos no inicio
    yb_int(m, "osReservedDelta", a->osres);   // bytes reservados do SO a mais/menos
    yb_int(m, "allocs",          (long long)a->allocs);
    yb_int(m, "frees",           (long long)a->frees);
}
int frag_session_set_memory_in(FragContext* ctx, const char* id, long long live_delta, long long os_reserved_delta,
                            unsigned long long allocs, unsigned long long frees)
{
    MemArg a = { live_delta, os_reserved_delta, allocs, frees };
    return session_edit(ctx, id, edit_memory, &a);
}

typedef struct { const char* name; int w, h, bw; } TrackArg;
static void edit_add_track(Element* root, void* user)
{
    TrackArg* a = (TrackArg*)user;
    Element* arr = 0;
    for (int i = 0; i < root->Children.Count; i++)
        if (yason_string_equals(&root->Children.Items[i]->Name, "tracks")) { arr = root->Children.Items[i]; break; }
    if (!arr) arr = yb_array(root, "tracks");
    Element* t = yb_array_object(arr);
    yb_str(t, "name", a->name ? a->name : "");
    yb_int(t, "width",  a->w);
    yb_int(t, "height", a->h);
    yb_int(t, "bandwidth", a->bw);
}
int frag_session_add_track_in(FragContext* ctx, const char* id, const char* name, int width, int height, int bandwidth)
{
    TrackArg a = { name, width, height, bandwidth };
    return session_edit(ctx, id, edit_add_track, &a);
}

static void edit_clear_tracks(Element* root, void* user)
{
    (void)user;
    drop_field(root, "tracks");
    yb_array(root, "tracks");
}
int frag_session_clear_tracks_in(FragContext* ctx, const char* id) { return session_edit(ctx, id, edit_clear_tracks, 0); }

// ---- leitura da configuracao gravada ---------------------------------------

static void copy_field(Element* obj, const char* name, char* out, size_t size)
{
    if (out && size) out[0] = '\0';
    Element* e = obj ? yason_find_element(obj, name) : 0;
    if (e && e->Value.Content && out && size) snprintf(out, size, "%s", e->Value.Content);
}

static int int_field(Element* obj, const char* name)
{
    Element* e = obj ? yason_find_element(obj, name) : 0;
    return (e && e->Value.Content) ? atoi(e->Value.Content) : 0;
}

static double dbl_field(Element* obj, const char* name)
{
    Element* e = obj ? yason_find_element(obj, name) : 0;
    return (e && e->Value.Content) ? atof(e->Value.Content) : 0.0;
}

int frag_session_get_output_in(FragContext* ctx, const char* id, char* codec, size_t codec_size,
                            int* width, int* height, double* fps, int* bitrate)
{
    if (codec && codec_size) codec[0] = '\0';
    if (width) *width = 0; if (height) *height = 0;
    if (fps) *fps = 0.0;   if (bitrate) *bitrate = 0;

    Element* root = frag_session_read_in(ctx, id);
    if (!root) return 0;

    Element* o = yason_find_element(root, "output");
    copy_field(o, "codec", codec, codec_size);
    if (width)   *width   = int_field(o, "width");
    if (height)  *height  = int_field(o, "height");
    if (fps)     *fps     = dbl_field(o, "fps");
    if (bitrate) *bitrate = int_field(o, "bitrate");

    yb_free(root);
    return 1;
}

int frag_session_get_cut_mode_in(FragContext* ctx, const char* id, char* out, size_t size)
{
    if (out && size) out[0] = '\0';
    Element* root = frag_session_read_in(ctx, id);
    if (!root) return 0;
    copy_field(root, "cutFiles", out, size);
    yb_free(root);
    return 1;
}

int frag_session_get_input_in(FragContext* ctx, const char* id, char* kind, size_t kind_size,
                           char* device, size_t device_size, char* codec, size_t codec_size,
                           int* width, int* height, double* fps)
{
    if (kind && kind_size) kind[0] = '\0';
    if (device && device_size) device[0] = '\0';
    if (codec && codec_size) codec[0] = '\0';
    if (width) *width = 0; if (height) *height = 0; if (fps) *fps = 0.0;

    Element* root = frag_session_read_in(ctx, id);
    if (!root) return 0;

    Element* in = yason_find_element(root, "input");
    copy_field(in, "kind",   kind,   kind_size);
    copy_field(in, "device", device, device_size);
    copy_field(in, "codec",  codec,  codec_size);
    if (width)  *width  = int_field(in, "width");
    if (height) *height = int_field(in, "height");
    if (fps)    *fps    = dbl_field(in, "fps");

    yb_free(root);
    return 1;
}

// ---- registro de jobs ------------------------------------------------------

static FragJob* job_find(FragContext* ctx, const char* id)
{
    for (int i = 0; i < FRAG_MAX_JOBS; i++)
        if (ctx->jobs[i].in_use && strcmp(ctx->jobs[i].id, id) == 0) return &ctx->jobs[i];
    return 0;
}

GwControl* frag_session_job_begin_in(FragContext* ctx, const char* id)
{
    if (!ctx->ready) frag_session_init_in(ctx, 0);
    if (!id_is_safe(id)) return 0;
    thread_mutex_lock_inline(&ctx->edit);
    char dir[768], journal[900];
    frag_session_dir_in(ctx, id, dir, sizeof(dir));
    gw_path_join(journal, sizeof(journal), dir, "session.final.json");
    // Se o armazenamento voltou, uma nova tentativa primeiro conclui o candidato anterior.
    // Nunca sobrescreve um journal valido ainda sem poder publica-lo.
    if (gw_file_exists(journal))
    {
        Element* complete = read_journal(journal, id);
        char dest_path[900]; session_file(ctx, id, dest_path, sizeof(dest_path));
        int recovered = complete && swap_file(journal, dest_path);
        if (complete) yb_free(complete);
        if (!recovered) { thread_mutex_unlock_inline(&ctx->edit); return 0; }
    }
    int has_session = frag_session_exists_in(ctx, id);

    thread_mutex_lock_inline(&ctx->lock);
    FragJob* slot = 0;
    if (!job_find(ctx, id))
        for (int i = 0; i < FRAG_MAX_JOBS; i++) if (!ctx->jobs[i].in_use) { slot = &ctx->jobs[i]; break; }
    if (slot)
    {
        memset(slot, 0, sizeof(*slot));
        snprintf(slot->id, sizeof(slot->id), "%s", id);
        slot->in_use = 1; slot->has_session = has_session;
        memop_get_stats(&slot->mem_begin);
    }
    thread_mutex_unlock_inline(&ctx->lock);

    if (slot && has_session)
    {
        StateArg a = { FRAG_RUNNING, "" };
        if (!session_edit_locked(ctx, id, edit_state, &a))
        {
            thread_mutex_lock_inline(&ctx->lock); slot->in_use = 0; thread_mutex_unlock_inline(&ctx->lock);
            slot = 0; // nao comeca trabalho sem ter persistido RUNNING
        }
    }
    thread_mutex_unlock_inline(&ctx->edit);
    return slot ? &slot->ctl : 0;
}

void frag_session_job_memory_in(FragContext* ctx, const char* id, const FragWorkMemory* mem)
{
    thread_mutex_lock_inline(&ctx->lock);
    FragJob* j = job_find(ctx, id);
    if (j) j->mem = *mem;
    thread_mutex_unlock_inline(&ctx->lock);
}

int frag_session_job_finish_in(FragContext* ctx, const char* id, FragState final_state, const char* message,
                            const FragSessionResult* result)
{
    if (!ctx->ready || !id_is_safe(id)) return 0;
    MemPoolStats now, begin = { 0 };
    memop_get_stats(&now);
    thread_mutex_lock_inline(&ctx->edit);
    thread_mutex_lock_inline(&ctx->lock);
    FragJob* j = job_find(ctx, id);
    int had = j != 0, has_session = j ? j->has_session : 0;
    FragWorkMemory work = { 0 };
    if (j) { begin = j->mem_begin; work = j->mem; }
    thread_mutex_unlock_inline(&ctx->lock);
    int ok = had;

    if (had && has_session)
    {
        Element* root = frag_session_read_in(ctx, id);
        ok = root != 0;
        if (root)
        {
            long long live_end = (long long)now.alloc_count - (long long)now.free_count;
            long long live_begin = (long long)begin.alloc_count - (long long)begin.free_count;
            MemArg m = { live_end - live_begin,
                         (long long)now.os_reserved_bytes - (long long)begin.os_reserved_bytes,
                         now.alloc_count - begin.alloc_count, now.free_count - begin.free_count };
            if (work.Valid) { m.live = work.Live; m.osres = work.OsReserved; m.allocs = work.Allocs; m.frees = work.Frees; }
            edit_memory(root, &m);
            if (result && final_state == FRAG_DONE)
            {
                ResArg res = { result->Protocol, result->Playlist, result->Elapsed };
                edit_result(root, &res);
                for (int i = 0; i < 2; i++) if (result->FormatKey[i] && *result->FormatKey[i])
                { FmtArg f = { result->FormatKey[i], result->FormatUrl[i] }; edit_format(root, &f); }
            }
            StateArg state = { final_state, message };
            edit_state(root, &state);
            touch_updated(root);
            ok = final_state == FRAG_DONE ? session_write_final(ctx, id, root) : session_write(ctx, id, root);
            yb_free(root);
        }
        if (!ok)
        {
            // Tenta registrar o erro sobre a versao ANTERIOR: nunca mistura so metade dos
            // novos formatos/resultado com o estado anterior. Se nem isto couber no disco,
            // o journal completo (se houve) e os arquivos publicados ficam para recuperacao.
            StateArg error = { FRAG_ERROR, "failed to save the final state; files preserved for recovery" };
            session_edit_locked(ctx, id, edit_state, &error);
        }
    }
    if (had)
    {
        thread_mutex_lock_inline(&ctx->lock);
        j = job_find(ctx, id); if (j) j->in_use = 0;
        thread_mutex_unlock_inline(&ctx->lock);
    }
    thread_mutex_unlock_inline(&ctx->edit);
    if (ctx->leak_scan) mem_leak_watch_scan_now();
    return ok;
}

int frag_session_job_end_in(FragContext* ctx, const char* id, FragState final_state, const char* message)
{
    return frag_session_job_finish_in(ctx, id, final_state, message, 0);
}

// ---- sessao interrompida por queda (RELEASE.html, item 2.1.8) ----------------------------
// O estado "running" e gravado quando o job comeca e so sai quando ele termina. Se o processo cai
// no meio, o session.json fica "running" para sempre, com a saida pela metade na pasta, e a
// pagina mostra a sessao rodando sem nada rodar. Na subida, toda sessao assim que nao tem job
// vivo neste processo vira erro; a saida parcial sai e a fonte fica, para preparar de novo.

typedef struct { const char* dir; } PartialCtx;

static void remove_partial(void* user, const char* name, int is_dir)
{
    PartialCtx* c = (PartialCtx*)user; char child[900];
    if (strcmp(name, "session.json") == 0 || strncmp(name, "source.", 7) == 0) return;   // estado e fonte ficam
    gw_path_join(child, sizeof(child), c->dir, name);
    (void)is_dir;
    gw_rmtree(child);
}

static int has_publication(const char* dir)
{
    // Evidencia so decide PRESERVAR arquivos. Nunca basta para promover a sessao a DONE:
    // um manifesto pode ser de outro preparo, e um MP4 pode estar incompleto.
    static const char* names[] = { "master.m3u8", "master.mpd", "manifest-vp9.mpd", "manifest-av1.mpd",
                                  "output.mp4", "output-h264.mp4", "output-h265.mp4", "output-vp9.mp4", "output-av1.mp4" };
    char p[1000];
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    { gw_path_join(p, sizeof(p), dir, names[i]); if (gw_file_exists(p)) return 1; }
    return 0;
}

void frag_session_drop_partial_in(FragContext* ctx, const char* id)
{
    char dir[768];
    if (!frag_session_dir_in(ctx, id, dir, sizeof(dir)) || has_publication(dir)) return;
    PartialCtx c = { dir };
    gw_dir_list(dir, remove_partial, &c);
}

static Element* read_journal(const char* arq, const char* id)
{
    char* text = 0; int len = 0;
    if (!file_read_text(arq, &text, &len) || !text) return 0;
    Element* root = yason_parse(text, len, TREE_TYPE_JSON);
    memop_free_raw(text);
    if (!root) return 0;
    Element* e = yason_find_element(root, "id");
    int ok = e && e->Value.Content && strcmp(e->Value.Content, id) == 0;
    e = yason_find_element(root, "state");
    ok = ok && e && e->Value.Content && strcmp(e->Value.Content, "done") == 0;
    e = yason_find_element(root, "playlist"); ok = ok && e && e->Value.Length > 0;
    e = yason_find_element(root, "protocol"); ok = ok && e && e->Value.Length > 0;
    if (!ok) { yb_free(root); return 0; }
    return root;
}

typedef struct { FragContext* ctx; int n; } ReconcileCtx;

static void reconcile_one(void* user, const char* name, int is_dir)
{
    char dir[768], tmp[900], journal[900], new_state[32];
    FragContext* ctx = ((ReconcileCtx*)user)->ctx;
    int* n = &((ReconcileCtx*)user)->n;
    if (!is_dir || !id_is_safe(name) || !frag_session_dir_in(ctx, name, dir, sizeof(dir))) return;
    thread_mutex_lock_inline(&ctx->edit);
    if (frag_session_running_in(ctx, name)) { thread_mutex_unlock_inline(&ctx->edit); return; }
    snprintf(tmp, sizeof(tmp), "%s/session.json.tmp", dir);
    remove(tmp);
    snprintf(journal, sizeof(journal), "%s/session.final.json", dir);
    if (gw_file_exists(journal))
    {
        Element* complete = read_journal(journal, name);
        if (complete)
        {
            char dest_path[900]; session_file(ctx, name, dest_path, sizeof(dest_path));
            int ok = swap_file(journal, dest_path);
            yb_free(complete);
            if (!ok)
            {
                StateArg error = { FRAG_ERROR, "output finished; final metadata awaiting recovery" };
                session_edit_locked(ctx, name, edit_state, &error);
            }
            (*n)++;
            thread_mutex_unlock_inline(&ctx->edit);
            return; // completo ou ainda pendente: jamais limpa a saida publicada
        }
        remove(journal); // candidato incompleto nao e evidencia de sucesso
    }
    Element* root_doc = frag_session_read_in(ctx, name);
    if (!root_doc) { thread_mutex_unlock_inline(&ctx->edit); return; }
    Element* e = yason_find_element(root_doc, "state");
    snprintf(new_state, sizeof(new_state), "%s", (e && e->Value.Content) ? e->Value.Content : "");
    yb_free(root_doc);
    if (strcmp(new_state, frag_state_name(FRAG_RUNNING)) != 0)
    { thread_mutex_unlock_inline(&ctx->edit); return; }
    int is_published = has_publication(dir);
    if (!is_published)
    { PartialCtx c; c.dir = dir; gw_dir_list(dir, remove_partial, &c); }
    session_edit_locked(ctx, name, edit_clear_tracks, 0);
    StateArg error = { FRAG_ERROR, is_published
        ? "interrupted: final state not confirmed; existing files preserved for recovery"
        : "interrupted: the process stopped during preparation; partial output removed, source kept" };
    session_edit_locked(ctx, name, edit_state, &error);
    (*n)++;
    thread_mutex_unlock_inline(&ctx->edit);
}

static void reconcile_interrupted(FragContext* ctx)
{
    ReconcileCtx r = { ctx, 0 };
    gw_dir_list(ctx->root, reconcile_one, &r);
    int n = r.n;
    if (n > 0) printf("[frag] %d session(s) interrupted by a crash: recovered or marked as error\n", n);
}

// Encerramento do processo (RELEASE.html, item 2.1.9): pede o cancelamento de todo job em voo e
// espera eles sairem (cada um grava "cancelled" na propria sessao, sem publicar nada). Devolve
// quantos ainda rodavam ao fim do prazo (0 = todos sairam).
int frag_session_cancel_all_in(FragContext* ctx, int timeout_ms)
{
    int n_remaining = 0;
    if (!ctx->ready) return 0;
    thread_mutex_lock_inline(&ctx->lock);
    for (int i = 0; i < FRAG_MAX_JOBS; i++) if (ctx->jobs[i].in_use) ctx->jobs[i].ctl.Stop = 2;   // 2 = o processo esta encerrando (a mensagem da sessao diz isso)
    thread_mutex_unlock_inline(&ctx->lock);
    for (int ms = 0; ; ms += 5)
    {
        n_remaining = 0;
        thread_mutex_lock_inline(&ctx->lock);
        for (int i = 0; i < FRAG_MAX_JOBS; i++) if (ctx->jobs[i].in_use) n_remaining++;
        thread_mutex_unlock_inline(&ctx->lock);
        if (n_remaining == 0 || ms >= timeout_ms) break;
        sleep_for_ms(5);
    }
    return n_remaining;
}

int frag_session_cancel_in(FragContext* ctx, const char* id)
{
    if (!ctx->ready || !id_is_safe(id)) return 0;
    thread_mutex_lock_inline(&ctx->lock);
    FragJob* j = job_find(ctx, id);
    if (j) j->ctl.Stop = 1;
    thread_mutex_unlock_inline(&ctx->lock);
    return j != 0;
}

int frag_session_running_in(FragContext* ctx, const char* id)
{
    if (!ctx->ready || !id_is_safe(id)) return 0;
    thread_mutex_lock_inline(&ctx->lock);
    int r = job_find(ctx, id) != 0;
    thread_mutex_unlock_inline(&ctx->lock);
    return r;
}

// ---- o contexto padrao: a API de sempre (uma biblioteca por processo) ----------------------

int frag_session_init(const char* root)
{
    return frag_session_init_in(frag_context_default(), root);
}

int frag_session_dir(const char* id, char* out, size_t size)
{
    return frag_session_dir_in(frag_context_default(), id, out, size);
}

int frag_session_source_path(const char* id, char* out, size_t size)
{
    return frag_session_source_path_in(frag_context_default(), id, out, size);
}

int frag_session_prepare_dir(const char* id)
{
    return frag_session_prepare_dir_in(frag_context_default(), id);
}

int frag_session_exists(const char* id)
{
    return frag_session_exists_in(frag_context_default(), id);
}

Element* frag_session_read(const char* id)
{
    return frag_session_read_in(frag_context_default(), id);
}

int frag_session_create(const char* name, char* out_id, size_t id_size)
{
    return frag_session_create_in(frag_context_default(), name, out_id, id_size);
}

int frag_session_delete(const char* id)
{
    return frag_session_delete_in(frag_context_default(), id);
}

int frag_session_clear_output(const char* id)
{
    return frag_session_clear_output_in(frag_context_default(), id);
}

Element* frag_session_list(void)
{
    return frag_session_list_in(frag_context_default());
}

int frag_session_set_state(const char* id, FragState state, const char* message)
{
    return frag_session_set_state_in(frag_context_default(), id, state, message);
}

int frag_session_set_input(const char* id, const char* kind, const char* device, const char* codec,
                           int width, int height, double fps, double duration)
{
    return frag_session_set_input_in(frag_context_default(), id, kind, device, codec, width, height, fps, duration);
}

int frag_session_set_output(const char* id, const char* protocol, const char* codec,
                            int width, int height, double fps, int bitrate)
{
    return frag_session_set_output_in(frag_context_default(), id, protocol, codec, width, height, fps, bitrate);
}

int frag_session_set_result(const char* id, const char* protocol, const char* playlist, double elapsed_sec)
{
    return frag_session_set_result_in(frag_context_default(), id, protocol, playlist, elapsed_sec);
}

int frag_session_set_format(const char* id, const char* key, const char* url)
{
    return frag_session_set_format_in(frag_context_default(), id, key, url);
}

int frag_session_set_cut_mode(const char* id, const char* mode)
{
    return frag_session_set_cut_mode_in(frag_context_default(), id, mode);
}

int frag_session_has_media(const char* id)
{
    return frag_session_has_media_in(frag_context_default(), id);
}

int frag_session_fork(const char* id, char* out_id, size_t id_size)
{
    return frag_session_fork_in(frag_context_default(), id, out_id, id_size);
}

int frag_session_adopt(const char* id, const char* new_id)
{
    return frag_session_adopt_in(frag_context_default(), id, new_id);
}

int frag_session_set_media(const char* id, const Mp4Meta* meta, const char* file_name, int by_metadata,
                           double duration, int width, int height)
{
    return frag_session_set_media_in(frag_context_default(), id, meta, file_name, by_metadata, duration, width, height);
}

int frag_session_set_memory(const char* id, long long live_delta, long long os_reserved_delta,
                            unsigned long long allocs, unsigned long long frees)
{
    return frag_session_set_memory_in(frag_context_default(), id, live_delta, os_reserved_delta, allocs, frees);
}

int frag_session_add_track(const char* id, const char* name, int width, int height, int bandwidth)
{
    return frag_session_add_track_in(frag_context_default(), id, name, width, height, bandwidth);
}

int frag_session_get_output(const char* id, char* codec, size_t codec_size,
                            int* width, int* height, double* fps, int* bitrate)
{
    return frag_session_get_output_in(frag_context_default(), id, codec, codec_size, width, height, fps, bitrate);
}

int frag_session_get_cut_mode(const char* id, char* out, size_t size)
{
    return frag_session_get_cut_mode_in(frag_context_default(), id, out, size);
}

int frag_session_get_input(const char* id, char* kind, size_t kind_size,
                           char* device, size_t device_size, char* codec, size_t codec_size,
                           int* width, int* height, double* fps)
{
    return frag_session_get_input_in(frag_context_default(), id, kind, kind_size, device, device_size, codec, codec_size, width, height, fps);
}

void frag_session_drop_partial(const char* id) { frag_session_drop_partial_in(frag_context_default(), id); }

GwControl* frag_session_job_begin(const char* id)
{
    return frag_session_job_begin_in(frag_context_default(), id);
}

int frag_session_job_finish(const char* id, FragState final_state, const char* message,
                            const FragSessionResult* result)
{
    return frag_session_job_finish_in(frag_context_default(), id, final_state, message, result);
}

int frag_session_job_end(const char* id, FragState final_state, const char* message)
{
    return frag_session_job_end_in(frag_context_default(), id, final_state, message);
}

int frag_session_cancel_all(int timeout_ms)
{
    return frag_session_cancel_all_in(frag_context_default(), timeout_ms);
}

int frag_session_cancel(const char* id)
{
    return frag_session_cancel_in(frag_context_default(), id);
}

int frag_session_running(const char* id)
{
    return frag_session_running_in(frag_context_default(), id);
}

void frag_session_set_leak_scan(int on)
{
    frag_session_set_leak_scan_in(frag_context_default(), on);
}

int frag_session_clear_tracks(const char* id)
{
    return frag_session_clear_tracks_in(frag_context_default(), id);
}
