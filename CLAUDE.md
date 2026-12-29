# AppServer

Video server in C (HTTP, WebRTC, DASH/HLS, recording, rooms), for Windows and Linux.

**Language:** answer the user in Portuguese. Everything made in the project is in English: code, comments, names, log
messages, test texts, documentation and commit titles. Only the plans (`docs/plano-*.html`) are in Portuguese. Older
comments and documentation are still in Portuguese; what you add or rewrite goes in English.

## Where things are

- `README.md`: use, installation, package for another project.
- `docs/appserver.html`: server, routes, media process, **Diagnóstico** (section 7), tests and pending items.
- `docs/mediagateway.html`: media, codecs and WebRTC, and the pending items of that part.
- `Core/HttpServer`, `Core/appserver` (and `worker/`, the media process), `Core/MediaGateway`, `Core/WebRtc`, `Core/codecs`.

## Rules

- `Libs/xplatbase` and `Libs/yason` are submodules: change them only in their own repositories, never in here.
- Do not commit or push without being asked. Plans (`docs/plano-*.html`) are temporary and stay out of the repository;
  what is left pending goes to the table of pending items of one of the two documents.
- Two processes: connections and sessions in the server; camera, file and codec in `appserver-media`. A codec error
  must not bring the server down, so code that decodes or encodes does not go into `Core/appserver/src` outside `ipc/`.
- A camera is opened only through `source_camera_open`, which shares one capture among the sessions.

## New code: log and memory

- Allocate with `memop_*` and create threads with `thread_create` (xplatbase). What goes around them is not tracked.
- Route or task that keeps memory for a while: `app_log_session_begin` / `app_log_session_end` (`appserver_log.h`).
- `INFO` is normal use, `WARN` is a failure worked around, `ERROR` is something lost or a defect.
- Every DLL that uses xplatbase is built with `XPLATBASE_USE_SHARED`: one instance for each process. The log says which
  one at startup, and `SECOND pool instance` is a defect to fix before any other memory investigation.
- A new log module, or a new message that asks for action, goes into the tables of the Diagnóstico section.

## Investigating a problem

1. `appserver.log`, beside the executable: `WARN` and `ERROR` lines, then all the lines with the same `s=`.
2. Media process down: `incidents/<id>.json`.
3. Memory: `[memory]` lines and the scan (`created at`) right after. A suspect that does not grow between scans is normal.

## Tests

- Windows: `vstest.console x64/Release/tests/unittests.dll`. Linux: `ctest --test-dir build/linux-x64`.
- End to end: `python -u test/appservertester/practical/run.py --media <folder> --only t8,t18 --camera raw`
  (uses port 1234, one at a time; `--wsl <binary>` tests Linux). `t4` needs a video in the library: run `t3,t4`.
- Known failure: `Architecture.MediaLayers` (pending item 26).
