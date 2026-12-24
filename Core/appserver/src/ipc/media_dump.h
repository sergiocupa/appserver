//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  What the media process was doing when it failed (docs/plano-isolamento-midia.html, step 7.3).
//
//  In the process: media_dump_install catches the crash and writes, before the process ends,
//      <dir>/pid-<pid>.txt    the cause, the thread and its stack (module+offset, and names when known)
//      <dir>/pid-<pid>.dmp    minidump (Windows)
//  In the server: media_dump_of looks at a process that is alive but stuck, from outside:
//      Windows   <dir>/pid-<pid>.dmp, with the stacks of all threads
//      Linux     asks the process for <dir>/pid-<pid>.txt, with the stacks of all threads
//  On Linux the core file is the system's business (ulimit -c, kernel.core_pattern): the signal goes on
//  to the default action after the text is written.
//  Not caught: heap corruption found by Windows and __fastfail (they end the process without telling
//  it), a stack overflow outside the main thread on Linux, and someone killing the process.

#ifndef APPSERVER_MEDIA_DUMP_H
#define APPSERVER_MEDIA_DUMP_H

int media_dump_install(const char* dir);

/* 1 = the file is there. Waits up to timeout_ms on Linux. 'process': HANDLE on Windows, else unused. */
int media_dump_of(void* process, long pid, const char* dir, int timeout_ms);

#endif /* APPSERVER_MEDIA_DUMP_H */
