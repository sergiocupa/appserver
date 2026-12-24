//  Sessoes em disco (RELEASE.html, item 2.1.7).
//
//  O session.json e lido, alterado e regravado a cada mudanca de estado, de formato, de
//  resultado. Com duas alteracoes ao mesmo tempo (o job gravando o progresso e a tela pedindo
//  outra coisa) nenhum campo pode se perder, e quem le no meio de uma gravacao nunca pode ver o
//  arquivo vazio ou pela metade.

#include "tests.h"
#include "frag_session.h"
#include "yason_build.h"   // yb_free: o Element lido e de quem leu
#include "gw_path.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
typedef HANDLE Fio;
#define FIO_FN(name) static DWORD WINAPI name(LPVOID arg)
static Fio  fio_init(LPTHREAD_START_ROUTINE fn, void* arg) { return CreateThread(0, 0, fn, arg, 0, 0); }
static void fio_wait(Fio f) { WaitForSingleObject(f, INFINITE); CloseHandle(f); }
#else
#include <pthread.h>
typedef pthread_t Fio;
#define FIO_FN(name) static void* name(void* arg)
static Fio  fio_init(void* (*fn)(void*), void* arg) { pthread_t t; pthread_create(&t, 0, fn, arg); return t; }
static void fio_wait(Fio f) { pthread_join(f, 0); }
#endif

#define ROOT_SESSION t_tmp("sessions")   /* por processo no CTest (ctest_core.h) */
#define WRAPS 60

typedef struct { const char* id; char prefix; int failures; volatile int stop; int readCount, bad; } Work;

FIO_FN(record_formats)
{
    Work* w = (Work*)arg; int i; char key[16], url[64];
    for (i = 0; i < WRAPS; i++)
    {
        snprintf(key, sizeof(key), "%c%02d", w->prefix, i);
        snprintf(url, sizeof(url), "/hls/%s/%s.mp4", w->id, key);
        if (frag_session_set_format(w->id, key, url) != 1) w->failures++;
    }
    return 0;
}

static int session_new(char* id, size_t tam)
{
    gw_rmtree(ROOT_SESSION);
    return frag_session_init(ROOT_SESSION) == 1 && frag_session_create("test session", id, tam) == 1;
}

// ---- Session.ConcurrentEditsKeepEveryField -------------------------------------------------
// Duas threads gravam, cada uma, 60 formatos diferentes na mesma sessao. No fim os 120 tem de
// estar la: leitura-alteracao-gravacao sem trava perde o que a outra gravou no meio.
void test_concurrent_edits_keep_every_field(TestResult* r)
{
    char id[80], dir[600], arq[700]; Work a, b; Fio fa, fb; Element* base_folder; char* txt = 0; long n = 0; FILE* f; int i, missing = 0; char first[24] = "";

    t_start(r);
    T_ASSERT(r, session_new(id, sizeof(id)), "did not create the session");
    memset(&a, 0, sizeof(a)); memset(&b, 0, sizeof(b));
    a.id = id; a.prefix = 'a'; b.id = id; b.prefix = 'b';
    fa = fio_init(record_formats, &a); fb = fio_init(record_formats, &b);
    fio_wait(fa); fio_wait(fb);
    T_ASSERT(r, a.failures == 0 && b.failures == 0, "%d format writes failed", a.failures + b.failures);

    frag_session_dir(id, dir, sizeof(dir));
    snprintf(arq, sizeof(arq), "%s/session.json", dir);
    base_folder = frag_session_read(id);
    T_ASSERT(r, base_folder != 0, "session.json became unreadable after the concurrent writes");
    yb_free(base_folder);
    f = fopen(arq, "rb");
    T_ASSERT(r, f != 0, "no session.json");
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    txt = (char*)malloc((size_t)n + 1);
    n = (long)fread(txt, 1, (size_t)n, f); fclose(f); txt[n] = 0;
    for (i = 0; i < WRAPS * 2; i++)
    {
        char key[24]; snprintf(key, sizeof(key), "\"%c%02d\"", i < WRAPS ? 'a' : 'b', i % WRAPS);
        if (!strstr(txt, key)) { if (!missing) snprintf(first, sizeof(first), "%s", key); missing++; }
    }
    free(txt);
    frag_session_delete(id);
    T_ASSERT(r, missing == 0, "%d of %d formats written by two threads at the same time were lost (the first: %s)", missing, WRAPS * 2, first);
}

FIO_FN(read_without_stop)
{
    Work* w = (Work*)arg;
    while (!w->stop)
    {
        Element* e = frag_session_read(w->id);
        w->readCount++;
        if (!e) w->bad++; else yb_free(e);
    }
    return 0;
}

// ---- Session.CrashedJobComesBackAsError (RELEASE.html, item 2.1.8) -----------------------
// O processo cai no meio de um preparo: o session.json fica "running" e a pasta com a saida pela
// metade. Na subida seguinte (frag_session_init com a raiz) nada roda nesta sessao, entao ela tem
// de virar erro, sem a saida parcial e com a fonte preservada; e sessao que nao estava rodando
// fica como estava.
static void create_file(const char* dir, const char* name)
{
    char p[800]; FILE* f; snprintf(p, sizeof(p), "%s/%s", dir, name);
    f = fopen(p, "wb"); if (f) { fputs("x", f); fclose(f); }
}
static int has_file(const char* dir, const char* name) { char p[800]; snprintf(p, sizeof(p), "%s/%s", dir, name); return gw_file_exists(p); }

void test_crashed_job_comes_back_as_error(TestResult* r)
{
    char dropped[80], ready[80], dcaiu[600], dpronta[600], state[32] = "", msg[256] = "";
    Element* base_folder;

    t_start(r);
    T_ASSERT(r, session_new(dropped, sizeof(dropped)), "did not create the session");
    T_ASSERT(r, frag_session_create("ready", ready, sizeof(ready)) == 1, "did not create the second session");
    frag_session_dir(dropped, dcaiu, sizeof(dcaiu)); frag_session_dir(ready, dpronta, sizeof(dpronta));

    // a que caiu: fonte, saida pela metade, gravacao de session.json interrompida, estado "running" sem job
    create_file(dcaiu, "source.mp4"); create_file(dcaiu, "180p-0.m4s"); create_file(dcaiu, "180p.m3u8"); create_file(dcaiu, "init-180p.mp4");
    create_file(dcaiu, "session.json.tmp");
    T_ASSERT(r, frag_session_set_state(dropped, FRAG_RUNNING, "") == 1, "did not mark the session as running");
    // a pronta: terminou antes, tem saida
    create_file(dpronta, "source.mp4"); create_file(dpronta, "master.m3u8");
    T_ASSERT(r, frag_session_set_state(ready, FRAG_DONE, "") == 1, "did not mark the second session as done");

    // "reinicio": o servidor sobe de novo sobre a mesma raiz
    T_ASSERT(r, frag_session_init(ROOT_SESSION) == 1, "the startup failed");

    base_folder = frag_session_read(dropped);
    T_ASSERT(r, base_folder != 0, "the crashed session became unreadable");
    {
        Element* e = yason_find_element(base_folder, "state");
        if (e && e->Value.Content) snprintf(state, sizeof(state), "%s", e->Value.Content);
        e = yason_find_element(base_folder, "message");
        if (e && e->Value.Content) snprintf(msg, sizeof(msg), "%s", e->Value.Content);
    }
    yb_free(base_folder);
    T_ASSERT(r, strcmp(state, "running") != 0, "after restarting, the session that crashed during preparation is still \"running\" with nothing running");
    T_ASSERT(r, strcmp(state, "error") == 0 && strstr(msg, "interrupted") != 0, "the crashed session should be marked as error, saying it was interrupted (was \"%s\": \"%s\")", state, msg);
    T_ASSERT(r, !has_file(dcaiu, "180p-0.m4s") && !has_file(dcaiu, "180p.m3u8") && !has_file(dcaiu, "init-180p.mp4"), "the half-done output is still in the folder");
    T_ASSERT(r, !has_file(dcaiu, "session.json.tmp"), "the interrupted session.json write is still in the folder");
    T_ASSERT(r, has_file(dcaiu, "source.mp4"), "the source was deleted together with the partial output: the user would have to send the video again");
    T_ASSERT(r, has_file(dpronta, "master.m3u8") && has_file(dpronta, "source.mp4"), "the session that was not running lost files at startup");
    frag_session_delete(dropped); frag_session_delete(ready);
}

// ---- Session.ReadDuringWriteSeesTheWholeFile -------------------------------------------
// Uma thread le o session.json sem parar enquanto outra o regrava 300 vezes. Toda leitura tem
// de achar um arquivo inteiro (o de antes ou o de depois): gravar por cima, truncando primeiro,
// deixa uma janela em que o arquivo esta vazio ou pela metade.
void test_read_during_write_sees_the_whole_file(TestResult* r)
{
    char id[80]; Work reader; Fio fl; int i, failures = 0;

    t_start(r);
    T_ASSERT(r, session_new(id, sizeof(id)), "did not create the session");
    memset(&reader, 0, sizeof(reader)); reader.id = id;
    fl = fio_init(read_without_stop, &reader);
    for (i = 0; i < 300; i++)
        if (frag_session_set_state(id, (i & 1) ? FRAG_RUNNING : FRAG_IDLE, (i & 1) ? "a slightly longer state message" : "") != 1) failures++;
    reader.stop = 1;
    fio_wait(fl);
    frag_session_delete(id);
    T_ASSERT(r, failures == 0, "%d of 300 writes failed with a reader at the same time", failures);
    T_ASSERT(r, reader.readCount > 0, "the reader never got to read");
    T_ASSERT(r, reader.bad == 0, "%d of %d reads made during the writes found session.json empty or half written", reader.bad, reader.readCount);
}

// ---- Persistencia: erros reais do estado nao podem virar sucesso ----------------------------
static int field_equal(Element* root, const char* name, const char* value)
{
    Element* e = root ? yason_find_element(root, name) : 0;
    return e && e->Value.Content && strcmp(e->Value.Content, value) == 0;
}

static int file_has(const char* dir, const char* name, const char* text)
{
    char p[800], b[128] = ""; snprintf(p, sizeof(p), "%s/%s", dir, name);
    FILE* f = fopen(p, "rb"); if (!f) return 0;
    size_t n = fread(b, 1, sizeof(b) - 1, f); fclose(f); b[n] = 0;
    return strcmp(b, text) == 0;
}

static void file_text(const char* dir, const char* name, const char* text)
{
    char p[800]; snprintf(p, sizeof(p), "%s/%s", dir, name);
    FILE* f = fopen(p, "wb"); if (f) { fputs(text, f); fclose(f); }
}

void test_start_requires_persisted_state(TestResult* r)
{
    char id[80], dir[600], block[800]; int started, free_slot, started_after, finished = 0;
    t_start(r);
    T_ASSERT(r, session_new(id, sizeof(id)), "did not create the session");
    frag_session_dir(id, dir, sizeof(dir));
    snprintf(block, sizeof(block), "%s/session.json.tmp", dir);
    T_ASSERT(r, gw_mkdir_p(block), "did not create the state write lock");
    started = frag_session_job_begin(id) != 0;
    free_slot = !frag_session_running(id);
    gw_rmtree(block);
    if (started) frag_session_job_end(id, FRAG_ERROR, "test cleanup");
    started_after = frag_session_job_begin(id) != 0;
    if (started_after) finished = frag_session_job_end(id, FRAG_CANCELLED, "test");
    frag_session_delete(id);
    T_ASSERT(r, !started && free_slot, "the job started even though RUNNING could not be persisted, or left a slot stuck");
    T_ASSERT(r, started_after && finished, "the start failure left the session or the slot unusable");
}

void test_atomic_end_and_in_partial_result_on_failure(TestResult* r)
{
    char id[80], dir[600], block[800]; int failed, free_slot, without_partial, preserved, ok;
    Element* e;
    FragSessionResult res = { "hls", "/hls/test/master.m3u8", 1.2,
                              { "hls", "dash" }, { "/hls/test/master.m3u8", "/hls/test/master.mpd" } };
    t_start(r);
    T_ASSERT(r, session_new(id, sizeof(id)), "did not create the session");
    frag_session_dir(id, dir, sizeof(dir));
    T_ASSERT(r, frag_session_set_format(id, "previous", "/previous.mpd"), "did not prepare the previous format");
    create_file(dir, "source.mp4"); create_file(dir, "master.m3u8"); create_file(dir, "master.mpd");
    T_ASSERT(r, frag_session_job_begin(id) != 0, "did not start the job");
    snprintf(block, sizeof(block), "%s/session.final.json", dir);
    T_ASSERT(r, gw_mkdir_p(block), "did not create the final write lock");
    failed = !frag_session_job_finish(id, FRAG_DONE, "", &res);
    free_slot = !frag_session_running(id);
    e = frag_session_read(id);
    Element* formats = e ? yason_find_element(e, "formats") : 0;
    without_partial = field_equal(e, "state", "error") && field_equal(formats, "previous", "/previous.mpd")
                   && !yason_find_element(e, "playlist") && !yason_find_element(formats, "hls") && !yason_find_element(formats, "dash");
    if (e) yb_free(e);
    gw_rmtree(block);
    frag_session_init(ROOT_SESSION);
    preserved = has_file(dir, "source.mp4") && has_file(dir, "master.m3u8") && has_file(dir, "master.mpd");
    ok = frag_session_job_begin(id) != 0 && frag_session_job_finish(id, FRAG_DONE, "", &res);
    e = frag_session_read(id); formats = e ? yason_find_element(e, "formats") : 0;
    ok = ok && field_equal(e, "state", "done") && field_equal(e, "playlist", res.Playlist)
         && field_equal(formats, "hls", res.FormatUrl[0]) && field_equal(formats, "dash", res.FormatUrl[1]);
    if (e) yb_free(e);
    frag_session_delete(id);
    T_ASSERT(r, failed && free_slot, "the final write failed but the job reported success or kept the slot");
    T_ASSERT(r, without_partial, "the failure published only part of the new metadata or lost the previous format");
    T_ASSERT(r, preserved, "the restart deleted the source or the complete output after a metadata failure");
    T_ASSERT(r, ok, "the next attempt did not publish state, result and formats together");
}

void test_journal_recovers_without_faking_success(TestResult* r)
{
    char id[80], dir[600], text[1600]; Element* e; int recovered, preserved, error;
    t_start(r);
    T_ASSERT(r, session_new(id, sizeof(id)), "did not create the session");
    frag_session_dir(id, dir, sizeof(dir));
    create_file(dir, "source.mp4"); create_file(dir, "master.m3u8");
    T_ASSERT(r, frag_session_set_state(id, FRAG_RUNNING, ""), "did not mark the interruption");
    snprintf(text, sizeof(text), "{\"id\":\"%s\",\"state\":\"done\",\"protocol\":\"hls\",\"playlist\":\"/hls/%s/master.m3u8\",\"formats\":{\"hls\":\"/hls/%s/master.m3u8\"}}", id, id, id);
    file_text(dir, "session.final.json", text);
    frag_session_init(ROOT_SESSION);
    e = frag_session_read(id);
    recovered = field_equal(e, "state", "done") && yason_find_element(e, "formats") && !has_file(dir, "session.final.json");
    if (e) yb_free(e);
    preserved = has_file(dir, "source.mp4") && has_file(dir, "master.m3u8");
    // Sem candidato completo, manifesto existente (inclusive stale) so autoriza preservar.
    frag_session_set_state(id, FRAG_RUNNING, "");
    file_text(dir, "session.final.json", "{\"state\":\"done\"");
    frag_session_init(ROOT_SESSION);
    e = frag_session_read(id); error = field_equal(e, "state", "error"); if (e) yb_free(e);
    preserved = preserved && has_file(dir, "source.mp4") && has_file(dir, "master.m3u8");
    frag_session_delete(id);
    T_ASSERT(r, recovered, "the complete journal did not recover the final metadata");
    T_ASSERT(r, error && preserved, "a manifest without a valid journal became success or lost files");
}

void test_failed_clone_does_not_publish_incomplete_session(TestResult* r)
{
    char id[80], probe[80], clone[80] = "not_changed"; long long bytes; int rc, equal_count; Element* e;
    t_start(r);
    T_ASSERT(r, session_new(id, sizeof(id)), "did not create the session");
    T_ASSERT(r, frag_session_set_input(id, "file", "configuration-that-must-be-cloned-without-being-lost-when-the-second-write-fails-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", "h264", 640, 360, 24, 2), "did not write the configuration");
    bytes = gw_bytes_written();
    T_ASSERT(r, frag_session_create(0, probe, sizeof(probe)), "did not create the initial size reference");
    bytes = gw_bytes_written() - bytes;
    frag_session_delete(probe);
    Element* list = frag_session_list(); Element* arr = yason_find_element(list, "sessions");
    int before = arr ? (int)arr->Children.Count : -1; yb_free(list);
    // A primeira gravacao (sessao vazia) cabe; a copia da configuracao, maior, nao.
    gw_write_failure_after(bytes + 32);
    rc = frag_session_fork(id, clone, sizeof(clone));
    gw_write_failure_after(-1);
    list = frag_session_list(); arr = yason_find_element(list, "sessions");
    equal_count = arr && (int)arr->Children.Count == before; yb_free(list);
    e = frag_session_read(id); int source_whole = e && yason_find_element(e, "input"); if (e) yb_free(e);
    if (rc && clone[0]) frag_session_delete(clone);
    frag_session_delete(id);
    T_ASSERT(r, !rc && !clone[0] && equal_count, "fork reported success or left an empty clone after losing the configuration");
    T_ASSERT(r, source_whole, "the cloning failure changed the original session");
}

void test_failed_adoption_keeps_both_videos(TestResult* r)
{
    char from[80], to[80], dde[600], dpara[600]; int rc, intact, changed; Element* e;
    t_start(r);
    T_ASSERT(r, session_new(from, sizeof(from)), "did not create the origin");
    T_ASSERT(r, frag_session_create("destination", to, sizeof(to)), "did not create the target");
    frag_session_dir(from, dde, sizeof(dde)); frag_session_dir(to, dpara, sizeof(dpara));
    file_text(dde, "source.mp4", "new source"); file_text(dpara, "source.mp4", "old source");
    file_text(dpara, "master.m3u8", "old output");
    frag_session_set_output(from, "hls", "h265", 640, 360, 24, 300000);
    frag_session_set_state(to, FRAG_DONE, ""); frag_session_set_format(to, "hls", "/antiga.m3u8");
    gw_write_failure_after(0);
    rc = frag_session_adopt(from, to);
    gw_write_failure_after(-1);
    intact = frag_session_exists(from) && frag_session_exists(to) && file_has(dde, "source.mp4", "new source")
               && file_has(dpara, "source.mp4", "old source") && file_has(dpara, "master.m3u8", "old output");
    e = frag_session_read(to); intact = intact && field_equal(e, "state", "done") && field_equal(e, "id", to); if (e) yb_free(e);
    changed = !rc && intact && frag_session_adopt(from, to) == 1;
    e = frag_session_read(to); Element* o = e ? yason_find_element(e, "output") : 0;
    changed = changed && !frag_session_exists(from) && file_has(dpara, "source.mp4", "new source")
            && !has_file(dpara, "master.m3u8") && field_equal(e, "id", to) && field_equal(e, "state", "ready") && field_equal(o, "codec", "h265");
    if (e) yb_free(e);
    frag_session_delete(from); frag_session_delete(to);
    T_ASSERT(r, rc == 0 && intact, "the metadata failure deleted/moved data from one of the sessions or returned success");
    T_ASSERT(r, changed, "the next attempt did not transfer source, identity and configuration without an old result");
}

void test_failed_final_swap_recovers_journal(TestResult* r)
{
    t_start(r);
#ifdef _WIN32
    char id[80], dir[600], arq[800]; Element* e; int rc, candidate, recovered;
    FragSessionResult res = { "hls", "/final/master.m3u8", 0.5, { "hls", 0 }, { "/final/master.m3u8", 0 } };
    T_ASSERT(r, session_new(id, sizeof(id)), "did not create the session");
    frag_session_dir(id, dir, sizeof(dir));
    create_file(dir, "source.mp4"); create_file(dir, "master.m3u8");
    T_ASSERT(r, frag_session_job_begin(id) != 0, "did not start the job");
    snprintf(arq, sizeof(arq), "%s/session.json", dir);
    // Permite ler os metadados, mas nega a remocao/troca do arquivo atual. O candidato
    // inteiro cabe no disco: a falha real esta apenas na publicacao atomica dele.
    HANDLE lock = CreateFileA(arq, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
    if (lock == INVALID_HANDLE_VALUE)
    { frag_session_job_end(id, FRAG_ERROR, "test cleanup"); frag_session_delete(id); T_ASSERT(r, 0, "did not block the file switch"); }
    rc = frag_session_job_finish(id, FRAG_DONE, "", &res);
    candidate = has_file(dir, "session.final.json") && !frag_session_running(id);
    CloseHandle(lock);
    frag_session_init(ROOT_SESSION);
    e = frag_session_read(id);
    recovered = field_equal(e, "state", "done") && field_equal(e, "playlist", res.Playlist)
                && !has_file(dir, "session.final.json") && has_file(dir, "source.mp4") && has_file(dir, "master.m3u8");
    if (e) yb_free(e);
    frag_session_delete(id);
    T_ASSERT(r, !rc && candidate, "the atomic switch failed but did not keep the complete candidate or returned success");
    T_ASSERT(r, recovered, "did not recover the journal after releasing the file, or deleted the finished output");
#else
    T_SKIP(r, "the share-denial for file switching is Windows specific; journal recovery is covered in the portable test");
#endif
}
