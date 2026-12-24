//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Channel between the server and the media process (docs/plano-isolamento-midia.html, step 1.2):
//  whole messages over a pair of anonymous pipes (Windows) or a socketpair (Linux).
//
//  Each message: a 16-byte header (magic, type, session, size) and its payload -- short control
//  data or an encoded frame. The session number travels in every message, so that one day several
//  media processes can share the sessions.
//
//  Each side has one thread that reads (it calls on_message) and one that writes. ipc_send only
//  puts a copy in the queue: it NEVER waits for the other side. A media process that stopped
//  reading fills its queue and ipc_send returns 0; the server's threads do not get stuck with it.

#ifndef APPSERVER_IPC_CHANNEL_H
#define APPSERVER_IPC_CHANNEL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef intptr_t IpcHandle;                       /* HANDLE (Windows) or descriptor (Linux) */
#define IPC_NONE          ((IpcHandle)-1)
#define IPC_HEADER_BYTES  16
#define IPC_MAX_MESSAGE   (64u << 20)             /* larger than this is not a message of ours */
#define IPC_QUEUE_BYTES   (32u << 20)             /* waiting to be written; over it ipc_send refuses */

typedef struct IpcChannel IpcChannel;

/* Both are called on the reading thread. 'data' is valid only during the call. on_closed: the other
 * side closed or died (or sent something that is not a message); once, and never for ipc_close. */
typedef void (*IpcOnMessage)(void* user, int type, uint32_t session, const uint8_t* data, uint32_t size);
typedef void (*IpcOnClosed)(void* user);

/* The two ends of a channel, each {read, write} (the same descriptor twice on Linux). None is
 * inherited by child processes unless who starts the child asks for it. 1 = ok. */
int  ipc_pair(IpcHandle a[2], IpcHandle b[2]);
void ipc_handles_close(IpcHandle h[2]);

/* Takes ownership of the handles (closed even on failure). NULL = no memory or no thread. */
IpcChannel* ipc_open(const IpcHandle h[2], IpcOnMessage on_message, IpcOnClosed on_closed, void* user);

/* Queues a copy. 1 = queued; 0 = closed, queue full or message too large. */
int  ipc_send(IpcChannel* c, int type, uint32_t session, const void* data, uint32_t size);

/* The same, with the payload in two pieces, and refused also when more than 'pending_max' bytes are
 * still waiting (0 = only the queue's own limit): for what is better lost than late. */
int  ipc_send_parts(IpcChannel* c, int type, uint32_t session, const void* head, uint32_t head_n,
                    const void* data, uint32_t n, uint32_t pending_max);

/* Waits until everything queued was written, up to timeout_ms. 1 = all written. */
int  ipc_flush(IpcChannel* c, int timeout_ms);

/* Stops both threads (even blocked in a read or a write) and frees. What is still queued is lost.
 * Never from a callback. */
void ipc_close(IpcChannel* c);

/* The header as it goes on the wire. */
void ipc_header_write(uint8_t out[IPC_HEADER_BYTES], int type, uint32_t session, uint32_t size);

#ifdef __cplusplus
}
#endif

#endif /* APPSERVER_IPC_CHANNEL_H */
