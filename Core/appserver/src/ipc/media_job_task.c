//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  A task of the media work: preparing a file (DASH, HLS, one file), reading what a file is, listing
//  the devices, live HLS from a camera, listing and removing codecs. The state of the library session is the
//  server's; here only the video file and the output are touched.

#include "media_job.h"
#include "appserver_log.h"
#include "device_enum.h"
#include "enc_select.h"
#include "codec_plugin.h"
#include "gw_base.h"
#include "gw_path.h"
#include "memory_pool.h"
#include <stdio.h>
#include <string.h>

typedef struct TaskJob
{
    MediaJob  job;
    int       type;
    GwControl ctl;
    union { FragWork work; MediaProbeParams probe; int32_t backends; FragLiveWork live; MediaCodecAsk codecs; } p;
} TaskJob;

/* What says something the server needs is not dropped because the queue is full for a moment. */
static void tell(TaskJob* k, int type, const void* d, uint32_t n)
{
    for (int i = 0; i < 500 && !job_send(&k->job, type, d, n, NULL, 0, 0); i++) xsleep_ms(10);
}

/* Test hook: a file that ends in this text brings the process down when it is read ("probe") or
 * prepared ("prepare"), as one that hits a bug would. */
static void trap(const char* path, const char* when)
{
    char end[65] = "", want[48];
    if (!app_test_hooks()) return;
    FILE* f = gw_fopen_rb(path);
    if (!f) return;
    if (fseek(f, -64, SEEK_END) == 0) end[fread(end, 1, 64, f)] = '\0';
    fclose(f);
    snprintf(want, sizeof want, "appserver-test-crash-%s", when);
    size_t n = strlen(want);
    if (memcmp(end + 64 - n, want, n)) return;
    app_log(APPLOG_WARN, "test", NULL, path, "failure provoked by the file (test hook)");
    xsleep_ms(100);
    volatile int* volatile p = NULL;
    *p = 1;
}

static void text(char* out, size_t cap, int* has, const char* s)
{
    *has = s != NULL;
    snprintf(out, cap, "%s", s ? s : "");
}

static void on_event(void* user, const GwEvent* ev)
{
    TaskJob* k = (TaskJob*)user;
    if (ev->Kind == GW_EV_MEM) return;
    MediaTaskEvent e;
    memset(&e, 0, sizeof e);
    e.Kind = ev->Kind;
    e.TrackIndex = ev->TrackIndex; e.Width = ev->Width; e.Height = ev->Height; e.Bandwidth = ev->Bandwidth; e.Total = ev->Total;
    e.Progress = ev->Progress; e.Duration = ev->Duration; e.Pts = ev->Pts;
    text(e.Name, sizeof e.Name, &e.HasName, ev->Name);
    text(e.Playlist, sizeof e.Playlist, &e.HasPlaylist, ev->Playlist);
    text(e.Message, sizeof e.Message, &e.HasMessage, ev->Message);
    if (ev->Kind == GW_EV_PROGRESS) job_send(&k->job, LINK_TASK_EVENT, &e, sizeof e, NULL, 0, 0);
    else tell(k, LINK_TASK_EVENT, &e, sizeof e);
}

static void on_info(void* user, const FragWorkInfo* i) { tell((TaskJob*)user, LINK_TASK_INFO, i, sizeof *i); }

/* The task messages go in one piece. */
static void tell_with(TaskJob* k, int type, const void* head, uint32_t hn, const uint8_t* d, int n)
{
    uint8_t* b = (uint8_t*)GW_ALLOC(hn + (size_t)n);
    if (!b) return;
    memcpy(b, head, hn);
    memcpy(b + hn, d, (size_t)n);
    tell(k, type, b, hn + (uint32_t)n);
    GW_FREE(b);
}

static void on_live_init(void* user, const uint8_t* d, int n, int w, int h, int bitrate)
{
    MediaLiveInit i = { w, h, bitrate };
    tell_with((TaskJob*)user, LINK_TASK_LIVE_INIT, &i, sizeof i, d, n);
}

static void on_live_segment(void* user, const uint8_t* d, int n, double duration_s)
{
    MediaLiveSegment s = { duration_s };
    tell_with((TaskJob*)user, LINK_TASK_LIVE_SEGMENT, &s, sizeof s, d, n);
}

static int live(TaskJob* k)
{
    LiveStoreRelay relay = { on_live_init, on_live_segment, k };
    GwFeedback fb = { on_event, k };
    LiveStore* out = live_store_create_relay(&relay);
    int rc = out ? frag_live_work_run(&k->p.live, out, &fb, &k->ctl) : -1;
    live_store_free(&out);
    return rc;
}

static void probe(TaskJob* k)
{
    MediaProbed* o = (MediaProbed*)GW_CALLOC(1, sizeof *o);
    if (!o) return;
    trap(k->p.probe.Path, "probe");
    o->Ok = frag_plan(k->p.probe.Path, &o->Plan);
    for (int i = 0; i < o->Plan.TrackCount && i < FRAG_MAX_TRACKS; i++)
    {
        snprintf(o->Names[i], sizeof o->Names[i], "%s", o->Plan.Tracks[i].Name ? o->Plan.Tracks[i].Name : "");
        o->Plan.Tracks[i].Name = NULL;          /* an address of this process means nothing in the other */
    }
    if (o->Ok && k->p.probe.WithId) o->HasId = frag_video_id(k->p.probe.Path, o->Id, sizeof o->Id, &o->ByMetadata, &o->Meta);
    tell(k, LINK_TASK_PROBED, o, sizeof *o);
    GW_FREE(o);
}

static void backends(TaskJob* k, int decoder, int (*list)(MediaCodec, EncBackendInfo*, int))
{
    static const MediaCodec codecs[] = { MEDIA_CODEC_H264, MEDIA_CODEC_H265, MEDIA_CODEC_VP9, MEDIA_CODEC_AV1 };
    for (int c = 0; c < 4; c++)
    {
        EncBackendInfo b[16];
        int n = list(codecs[c], b, 16);
        for (int i = 0; i < n && i < 16; i++)
        {
            MediaBackend o;
            memset(&o, 0, sizeof o);
            o.Decoder = decoder;
            o.Codec = codecs[c];
            o.Tier = b[i].Tier; o.Os = b[i].Os; o.Arch = b[i].Arch; o.Available = b[i].Available;
            snprintf(o.Name, sizeof o.Name, "%s", b[i].Name ? b[i].Name : "");
            snprintf(o.Detail, sizeof o.Detail, "%s", b[i].Detail);
            snprintf(o.Why, sizeof o.Why, "%s", b[i].Why ? b[i].Why : "");
            tell(k, LINK_TASK_BACKEND, &o, sizeof o);
        }
    }
}

static int devices(TaskJob* k)
{
    while (app_fault("devices-hang")) xsleep_ms(50);        /* test hook: a driver that does not answer */
    DevList* l = device_list_new();
    int n = l ? device_enum_video(l) : -1;
    for (int i = 0; i < n && i < l->Count; i++) tell(k, LINK_TASK_DEVICE, &l->Items[i], sizeof l->Items[i]);
    device_list_free(l);
    if (k->p.backends) { backends(k, 0, media_encoder_list); backends(k, 1, media_decoder_list); }
    return n;
}

static int codecs(TaskJob* k)
{
    CodecModuleInfo m[16];
    MediaCodecAsk* a = &k->p.codecs;
    int rc = 0;
    a->Module[sizeof a->Module - 1] = '\0';
    if (a->Action == MEDIA_CODECS_LOAD) { if (a->Module[0]) codec_plugin_load(a->Module); else codec_plugins_load(NULL); }
    if (a->Action == MEDIA_CODECS_UNLOAD) rc = codec_plugin_unload(a->Module);
    int n = codec_plugins_list(m, 16);
    for (int i = 0; i < n; i++)
    {
        MediaCodecModule o;
        memset(&o, 0, sizeof o);
        o.Info = m[i];
        o.Users = codec_plugin_users(m[i].Name, o.User, MEDIA_CODEC_USERS);
        tell(k, LINK_TASK_CODEC, &o, sizeof o);
    }
    return rc;
}

static xthread_result_t WINAPI task_thread(void* arg)
{
    TaskJob* k = (TaskJob*)arg;
    codec_use_owner(k->job.id);
    MediaTaskEnd end;
    MemPoolStats a, b;
    memset(&end, 0, sizeof end);
    memop_get_stats(&a);
    if (k->type == LINK_PREPARE)
    {
        GwFeedback fb = { on_event, k };
        trap(k->p.work.Source, "prepare");
        end.Rc = frag_work_run(&k->p.work, on_info, k, &fb, &k->ctl);
    }
    else if (k->type == LINK_PROBE) probe(k);
    else if (k->type == LINK_LIVE) end.Rc = live(k);
    else if (k->type == LINK_CODECS) end.Rc = codecs(k);
    else end.Rc = devices(k);
    memop_get_stats(&b);
    end.Memory.Valid = 1;
    end.Memory.Live = ((long long)b.alloc_count - (long long)b.free_count) - ((long long)a.alloc_count - (long long)a.free_count);
    end.Memory.OsReserved = (long long)b.os_reserved_bytes - (long long)a.os_reserved_bytes;
    end.Memory.Allocs = b.alloc_count - a.alloc_count;
    end.Memory.Frees = b.free_count - a.free_count;
    tell(k, LINK_TASK_END, &end, sizeof end);
    atomic_set_inline(&k->job.done, 1);
    return 0;
}

static void task_command(MediaJob* j, int type, const uint8_t* data, uint32_t n)
{
    (void)data; (void)n;
    if (type == LINK_CLOSE) ((TaskJob*)j)->ctl.Stop = 1;
}

static void task_release(MediaJob* j) { GW_FREE(j); }

MediaJob* media_task_job_start(uint32_t id, int type, const uint8_t* data, uint32_t n, MediaJobsSend send, void* user)
{
    uint32_t want = type == LINK_PREPARE ? sizeof(FragWork) : type == LINK_PROBE ? sizeof(MediaProbeParams) : type == LINK_LIVE ? sizeof(FragLiveWork) :
                    type == LINK_CODECS ? sizeof(MediaCodecAsk) : sizeof(int32_t);
    TaskJob* k = n == want ? (TaskJob*)GW_CALLOC(1, sizeof *k) : NULL;
    if (!k) return NULL;
    memcpy(&k->p, data, n);
    k->type = type;
    k->job.id = id;
    k->job.send = send;
    k->job.user = user;
    k->job.command = task_command;
    k->job.release = task_release;
    int st = 0;
    k->job.thr = thread_create(task_thread, k, &st);
    if (k->job.thr) return &k->job;
    GW_FREE(k);
    return NULL;
}
