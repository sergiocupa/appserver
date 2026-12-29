//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  What the log says about memory by itself, in each process (server and appserver-media). One thread,
//  started with the log, that only reads counters:
//    - which xplatbase instance the process uses, and an ERROR as soon as a second one shows up (a
//      module linked to its own copy of the library: memory freed across the two corrupts the heap);
//    - GROWTH: the lowest value of each minute (work comes and goes; what never goes back is the
//      floor). A floor above the reference by more than the limit in two minutes in a row = WARN;
//    - a session that ended above the limit is measured again 10 s later; if it is still so, WARN;
//    - each of these warnings, and a WARN/ERROR of a session above the limit, asks for ONE
//      mem_leak_watch scan (Windows, at most one each 10 min), which says where the blocks were created.
//      Never with two instances: it stops the threads of one while reading the pool of the other, and
//      that already locked a server up.
//  The limit: 50,000 blocks or 256 MB, plus the same again for each session open.

#ifndef APPSERVER_MEMORY_H
#define APPSERVER_MEMORY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APP_GROWTH_BLOCKS 50000
#define APP_GROWTH_BYTES  (256ll << 20)

typedef struct AppMemoryUse
{
    int64_t Blocks;             /* live blocks of the pool */
    int64_t Bytes;              /* reserved from the system minus the pages kept free for reuse */
} AppMemoryUse;

/* Idempotent. scan = 0: warns, but never scans by itself. */
void app_memory_start(int scan);
void app_memory_stop(void);

AppMemoryUse app_memory_use(void);
int          app_memory_over(int64_t blocks, int64_t bytes, int sessions);       /* 1 = above the limit */

/* Asks for a scan because of the event 'ev' (0 = this process does not number them). */
void     app_memory_scan(uint64_t ev, const char* session);
uint64_t app_memory_scans(void);
/* The session ended above the limit: measure again in a moment, against what there was when it started. */
void     app_memory_recheck(const char* module, const char* session, AppMemoryUse before);

/* xplatbase instances of this process; 'self' (may be NULL) gets the address of the one in use:
 * "Xplatbase.dll+0x1A3F0 (0x7FFB12A4A3F0)". 1 = a single one, as it should be. */
int  app_memory_instances(char* self, size_t cap);
/* {"count":1,"self":"...","list":["<address> from <file>", ...]}; returns the length, 0 = did not fit */
int  app_memory_instances_json(char* out, size_t cap);

/* The rule of the growth, apart from the clock and from the pool. 'floor' = the lowest value of the
 * window that ended. 1 = warn now, with how much it grew; the reference then moves up to the floor. */
typedef struct AppGrowth
{
    int          started, high;
    AppMemoryUse ref;
} AppGrowth;
int  app_growth_window(AppGrowth* g, AppMemoryUse floor, int sessions, AppMemoryUse* grew);

#ifdef __cplusplus
}
#endif

#endif /* APPSERVER_MEMORY_H */
