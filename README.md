# AppServer

An HTTP and video server in C, for Windows and Linux. One function call starts a complete server:
web pages, REST routes, login, video files in the browser, live video with low delay and
broadcast rooms.

![A video file opened and playing in the browser](docs/images/playing.png)

- **Video files:** send an MP4 or point to one; the server prepares it once and any browser plays it (DASH).
- **Live video:** the server's camera, or a file with low delay, through WebRTC.
- **Rooms:** one browser broadcasts, the others watch from a link. The server forwards the video without re-encoding it.
- **Your own routes:** a C function becomes a REST route next to the ready ones.
- **Isolated media work:** reading files, cameras and codecs run in a second process. If it fails, the server stays up and starts it again.

**Contents:** [Default API](#default-api) · [Installation](#installation) · [Visual Studio](#using-it-in-visual-studio) ·
[In another project](#using-it-in-another-project) · [Only the executable](#using-only-the-executable) · [How it works](#how-it-works) ·
[Own libraries](#own-libraries-and-dependencies) · [Licenses](#licenses)

---

## Default API

### In C

The whole server, with every default (port 8080):

```c
AppServerInfo* server = appstart_server_create(NULL, NULL);
/* ... http://127.0.0.1:8080 ... */
appstart_server_stop(server, 30000);
```

With your settings and your own route:

```c
#include "appserver_start.h"
#include <stdio.h>

static Element* hello(Message* message)
{
    message->Response = message_response_create_text(HTTP_STATUS_OK, "hello from my controller");
    return 0;
}

int main(void)
{
    AppStartConfig cfg = appstart_config_default();
    cfg.Server.Port = 9000;
    cfg.Server.EnableHealthMonitor = true;          // GET /api/health, from this machine only

    FunctionBindList* bind = bind_list_create();
    app_add_receiver(bind, "hello", hello, true);   // GET /api/hello

    AppServerInfo* server = appstart_server_create(&cfg, bind);
    if (!server) return 1;                          // the log says why

    printf("http://127.0.0.1:9000 - press Enter to stop\n");
    getchar();

    appstart_server_stop(server, 30000);
    bind_list_release(bind);
    return 0;
}
```

A route of yours with the name of a ready one replaces it.

| Setting | Default |
|---|---|
| `cfg.Server.Port` | `8080` |
| `cfg.Server.WebContentPath` | `web` folder next to the executable, created if missing |
| `cfg.Media.LibraryPath` | `hls` inside the web folder: the prepared videos |
| `cfg.Users.PublicAccess` | `1`: no login needed. `0` asks for login |
| `cfg.Realtime` | WebRTC and rooms on; native RTC clients on port `5440` |

### Over HTTP

| Route | What it does |
|---|---|
| `POST /api/stream` | Opens a video from a URL and says how to play it |
| `GET /api/stream/<id>` | State of that stream |
| `POST /api/stream/<id>/close` | Closes it |
| `POST /api/start/file` | Upload: the body is the MP4, the `X-File-Name` header is its name |
| `GET /api/start/state/<id>` | State of a video being prepared |
| `POST /api/start/room` | Creates a room; returns the viewer link |
| `GET /api/media/devices` | The server's cameras and encoders |
| `GET /api/media/disk` | Free space and size of the video library |
| `GET /api/media/incidents` | Failures of the media process, from this machine only |
| `GET /api/media/codecs` | Codec modules and the sessions that use each one, from this machine only |
| `POST /api/auth/setup` | Creates the administrator, from this machine only |

The source is always a URL:

| URL | Source | How it reaches the browser |
|---|---|---|
| `file:C:/videos/a.mp4` | A file on the server | DASH, or WebRTC with `"latency":"low"` |
| `camera:` | The server's camera | WebRTC |
| `browser:` | The camera of the browser itself, sent to the server | WebRTC |
| `room:<id>` | A room | WebRTC |

`rtsp://` and `http://` sources are not supported yet; the answer says `unsupported`.

Opening a file (the examples use `bash`; in PowerShell call `curl.exe` and put the JSON in a file with `-d "@body.json"`):

```bash
curl -X POST http://127.0.0.1:8080/api/stream -d '{"url":"file:C:/videos/a.mp4"}'
```

The answer, shortened:

```json
{
  "stream": { "id": "st-853df553fd67", "protocol": "dash" },
  "state": "preparing",
  "next": "wait",
  "message": "Preparing the video."
}
```

Ask again with `GET /api/stream/<id>` until `state` is `ready`; `connect.manifest` then has the address to play:

```json
{
  "state": "ready",
  "next": "play",
  "connect": { "kind": "dash", "manifest": "/hls/d3280ff311388fb0/master.mpd" }
}
```

Every answer has `state`, `message` and `next`, the action to take now. In a page, the `StreamPlayer` class
([stream-player.js](test/appservertester/web/components/stream/stream-player.js)) does all of this:

```js
const p = new StreamPlayer();
p.addEventListener('state', e => console.log(e.detail.state, e.detail.message));
await p.open('file:C:/videos/a.mp4', document.querySelector('video'));
```

All the options and routes are in [docs/appserver.html](docs/appserver.html) (in Portuguese).

---

## Installation

There is no installer or package to download yet: you build it once. On Windows, one command then gathers the files for
your own project: see [Using it in another project](#using-it-in-another-project).

### Windows x64

You need Visual Studio 2026 (toolset `v145`) with the C++ desktop workload, which includes CMake and Ninja, and an
internet connection the first time. In the *x64 Native Tools Command Prompt*:

```bat
git clone --recursive https://github.com/sergiocupa/appserver.git
cd appserver
Core\WebRtc\third_party\boringssl\build_windows.bat
Core\codecs\build-codecs.bat Release
msbuild appserver.sln /t:Build /p:Configuration=Release /p:Platform=x64 /m
```

The two scripts run only once per clone: the first downloads and builds BoringSSL, the second builds the codecs.
The result is in `x64\Release`.

### Linux x64

```bash
sudo apt install build-essential cmake ninja-build nasm pkg-config \
                 libopenh264-dev libde265-dev libjpeg-dev \
                 gcc-aarch64-linux-gnu g++-aarch64-linux-gnu qemu-user-static
git clone --recursive https://github.com/sergiocupa/appserver.git
cd appserver
bash Core/WebRtc/third_party/boringssl/build_linux.sh
cmake -S . -B build/linux-x64 -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/linux-x64
```

The `aarch64` and `qemu` packages are there because the BoringSSL script also builds the ARM64 version.
`libjpeg-dev` is optional: without it, cameras that only send MJPEG are not accepted.

---

## Using it in Visual Studio

This section is for working inside the repository. For a solution of your own, go to the
[next section](#using-it-in-another-project).

The simplest way is to start from the example project, which already has the include folders, libraries and copied DLLs:

1. Open `appserver.sln` and choose **Release | x64**.
2. Set **minimal_server** as the startup project and press **F5**. It opens on port 8080.
3. For your own project, copy `test/minimal_server/minimal_server.vcxproj` to a new folder at the same level, for
   example `test/my_server/my_server.vcxproj`. In the copy, replace `minimal_server` with `my_server` and change the
   `ProjectGuid`.
4. Put the C example above in `my_server.c`, in the same folder.
5. In the solution, use **Add > Existing Project**, choose the copy and build. The executable goes to `x64\Release`,
   next to the DLLs it needs.

Keep the project inside the repository folder: its paths start at the solution (`$(SolutionDir)`).

| What the project uses | Where |
|---|---|
| Main header | `Core/appserver/include/appserver_start.h` |
| HTTP headers | `Core/HttpServer/include` |
| Referenced projects | `appserver`, `HttpServer`, `MediaGateway`, `WebRtc`, `wrtc_client` |
| Build order only | `appserver-media`, `yason` |
| Preprocessor | `XPLATBASE_USE_SHARED` |

---

## Using it in another project

For a Visual Studio project of your own, in any folder, with the server already compiled.

**1. Make the package.** After the [installation](#windows-x64) steps, in the repository folder:

```powershell
powershell -ExecutionPolicy Bypass -File package.ps1
```

It builds the server and creates `dist\appserver-x64`:

| Item | Content |
|---|---|
| `include`, `lib` | Headers and libraries |
| `bin` | `Xplatbase.dll`, `appserver-media.exe` and the codec modules |
| `appserver.props` | Sets up your project |
| `licenses`, `package.txt` | License texts; codecs and compiler version of the package |

H.264 and audio (AAC and Opus) are included. Any other codec has to be asked for:

| Option | Result |
|---|---|
| `-Codecs h265,av1` | Adds these codecs. Available: `h265`, `vp9`, `av1` |
| `-Codecs all` | Every codec |
| `-NoAudio` | Without AAC and Opus: videos have no sound |
| `-Output C:\libs\appserver` | Another destination folder |
| `-NoBuild` | Only gathers what is already built |

**2. Copy the folder** to your project, for example to `libs\appserver-x64`.

**3. Import the property sheet.** In Visual Studio, open **View > Other Windows > Property Manager**, right-click your
project, choose **Add Existing Property Sheet** and pick `appserver.props`. Or add this line to the `.vcxproj`, right
after the import of `Microsoft.Cpp.props`:

```xml
<Import Project="libs\appserver-x64\appserver.props" />
```

It sets the include folders, the libraries and the preprocessor, and copies `bin` next to your executable on each build.

**4. Choose the x64 platform**, use the [C example](#in-c) as a start and build.

Good to know:

- **Compiler:** build your project with the same Visual C++ version as the package (`package.txt` says which). After
  updating Visual Studio, make the package again.
- **Debug:** works, but the libraries are Release, so your project uses the Release C runtime and `_DEBUG` is not defined.
- **C++:** the text of `message_response_create_text` is a `char*`, so a literal needs a cast: `(char*)"hello"`.
- **Adding a codec later:** copy its files from the [table below](#using-only-the-executable) to `bin`, or next to the executable
  of a server that is already running. Nothing has to be recompiled or restarted: see [Codecs while the server runs](#codecs-while-the-server-runs).
- **Xplatbase:** keep a single `Xplatbase.dll`, and do not link the static version of the library: the server and the
  codecs have to share the same one.
- **Distributing:** take everything that is next to your executable and the `licenses` folder, and read [Licenses](#licenses).

---

## Using only the executable

`minimal_server.exe` is already a complete server: you can use the default API without writing C.
Copy these files from `x64\Release` to a folder:

| File | Needed for |
|---|---|
| `minimal_server.exe` | The server |
| `appserver-media.exe` | The media process. Without it, everything runs in one process |
| `Xplatbase.dll` | Always |
| `codec_h264_plugin.dll`, `openh264.dll` | H.264 |
| `codec_aac_plugin.dll`, `codec_opus_plugin.dll` | Audio |
| `codec_vp9_plugin.dll`, `codec_av1_plugin.dll` | VP9 and AV1 |
| `codec_h265_plugin.dll`, `libde265.dll` | H.265, optional. See [Licenses](#licenses) before distributing it |

### Codecs while the server runs

H.264, AAC and Opus are the default codecs: the server loads them at the start. The others are loaded by the first request that needs them.

- **Add:** copy the files of the codec next to the executable. The next request that needs it loads it, with no restart.
  Until then, that request fails and says that the codec is not installed.
- **Remove:** ask the server first, because a codec in use cannot be unloaded.

```bat
curl http://127.0.0.1:8080/api/media/codecs
curl -X POST "http://127.0.0.1:8080/api/media/codecs/unload?name=vp9"
curl -X POST "http://127.0.0.1:8080/api/media/codecs/unload?name=vp9&force=1"
curl -X POST "http://127.0.0.1:8080/api/media/codecs/load?name=vp9"
```

Without `force`, a codec in use is refused with `409` and the list of sessions. With `force=1`, those sessions are ended
and the codec is unloaded; its files can then be replaced or deleted. If a session does not close within 10 seconds, only
the media process restarts, and the sessions of other codecs resume. A removed codec stays out until `load` or a restart
of the server. These routes answer this machine only.

### Running it

The computer also needs the
[Microsoft Visual C++ Redistributable (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist).

Then:

```bat
minimal_server.exe
```

or, with another port and another folder of pages:

```bat
minimal_server.exe 9000 C:\my-site
```

- **Your pages** go in the `web` folder next to the executable.
- **The demonstration page** of the images here is in `test/appservertester/web`: copy its content to `web` and open
  `http://127.0.0.1:8080/index.html`.
- **Login:** access is open by default. To ask for login, set the environment variable `MINIMAL_LOGIN=1` before starting.
- **To stop:** `Ctrl+C`.

The server listens on every network interface, and there is no HTTPS. With open access, anyone on your network can use
it, including opening video files and the camera of that computer. Do not expose it to the internet like this.

![The start page](docs/images/home.png)

---

## How it works

```mermaid
flowchart LR
    B[Browser] <-->|HTTP, WebRTC| S
    N[Native client] <-->|RTC, port 5440| S
    subgraph S[Server process]
        H[HTTP, login, routes]
        R[Sessions, rooms, WebRTC]
    end
    subgraph M["Media process (appserver-media)"]
        F[Files and cameras]
        C[Codecs, DASH, recording]
    end
    S <-->|messages and frames| M
    C --> L[(Video library)]
    L --> H
```

- **Server process:** answers HTTP and keeps the sessions, the rooms and the connections with the browsers.
- **Media process:** opens files and cameras, decodes, encodes and records.
- **When the media process fails:** the server notices, starts it again and resumes the live sessions on the same
  connection; a video being prepared starts over. The cause goes to the log and to the `incidents` folder.
- **Video files:** converted once to H.264 in DASH and kept in the library. Opening the same file again reuses the result.
- **Encoders:** on Windows the server tries the dedicated GPU, then the integrated one, then the CPU. On Linux it uses the CPU.

In a room the server only forwards the video. Host on the left, viewer on the right:

![A room: the host broadcasting and a viewer watching](docs/images/room.png)

| Folder | Content |
|---|---|
| `Core/HttpServer` | HTTP server, routes, static files, server-sent events, log |
| `Core/appserver` | Ready-made routes, login, sessions, rooms and the media process |
| `Core/MediaGateway` | File reading, cameras, conversion, DASH/HLS, MP4 recording |
| `Core/WebRtc` | WebRTC and the native RTC client |
| `Core/codecs` | Codec modules and their third-party sources |
| `test` | Example servers and tests |

### Diagnostics

Everything goes to `appserver.log`, next to the executable, including what happens in the media process:

```
2026-12-28 23:45:37.298 WARN  [memory] #149 memory keeps above where it was: +80233 blocks +24.0MB in the last 180s, with 0 session(s) open | mem live=80241 reserved=28.0MB
```

Time, level, module, `s=` session and `r=` resource when there are, `#` event number, message and, in warnings and errors, the memory pool.

| To find out | Look at |
|---|---|
| What needs attention | `WARN` and `ERROR` lines. `APPSERVER_LOG_LEVEL=debug` shows more |
| Why the media process failed | `incidents/<id>.json`: cause, stack and the sessions affected |
| A memory leak | The `[memory]` warning and the scan after it, which says where the blocks were created (Windows). On by default, in both processes |
| Two copies of Xplatbase in one process | `SECOND pool instance`: a module was not built with `XPLATBASE_USE_SHARED` |

New code that keeps memory for a while should call `app_log_session_begin` and `app_log_session_end`
(`appserver_log.h`), so that the log can say whose memory did not come back. Every module, message and limit is in
[docs/appserver.html](docs/appserver.html#diag) (in Portuguese).

---

## Own libraries and dependencies

Libraries by the same author, included as Git submodules in `Libs`:

| Library | Role here |
|---|---|
| [xplatbase](https://github.com/sergiocupa/xplatbase) | The base of everything: memory, threads, task pool and the differences between Windows and Linux |
| [yason](https://github.com/sergiocupa/yason) | Reads and writes JSON: requests, answers and configuration |

```mermaid
flowchart TD
    A[Your program] --> AS[appserver]
    AS --> HS[HttpServer]
    AS --> MG[MediaGateway]
    AS --> WR[WebRtc]
    MG --> CO[codecs]
    HS --> Y[yason]
    HS --> X[xplatbase]
    MG --> Y
    MG --> X
    WR --> X
    Y --> X
```

Third-party components:

| Component | Used for |
|---|---|
| OpenH264 | H.264 |
| x265, libde265 | H.265: encoding, decoding |
| libvpx | VP9 |
| SVT-AV1, dav1d | AV1: encoding, decoding |
| Opus, FDK-AAC | Audio |
| libyuv | Color and size conversion |
| BoringSSL | WebRTC encryption |
| dash.js, hls.js | Players of the demonstration page |

---

## Licenses

**The code of this project** is under the [MIT License – Modified for Mandatory Attribution](LICENSE):
free to use, change and distribute, also commercially, as long as the author's credit stays in the source code and in
what is generated or derived from it.

**Third-party code keeps its own licenses.** The full texts are in [THIRD-PARTY-NOTICES](THIRD-PARTY-NOTICES), and must
go with any copy you distribute. Points to check first:

- **x265 is GPL version 2 or later**, and it is inside `codec_h265_plugin.dll`. Distributing the program with that
  module brings the obligations of the GPL. If you do not want them, leave the module out: H.264, VP9 and AV1 keep working.
- **libde265 is LGPL version 3 or later.**
- **FDK-AAC and SVT-AV1** have their own patent terms.
- **H.264, H.265 and AAC** are covered by patents in some countries, apart from the license of the code.

This is a summary, not legal advice.

The video in the images was generated by code for this README; it has no third-party material.
