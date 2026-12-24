//  MIT License – Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  First use (docs/plano-primeiro-uso-appserver.html): four starting actions. This screen only
//  shows what the server answers (/api/start: mode, effective configuration, state, next action)
//  and runs that action; the decisions are the server's.
//
//  Link of a session: ?session=<id>. Opening the link only READS the state (GET /api/start/state);
//  work starts only from an explicit action (Open file, Prepare video, Try again).
//
//  Playing goes through StreamPlayer (web/components/stream/stream-player.js): this screen says the
//  source as a URL (file:<id>, camera:<dev>, browser:, room:<id>) and the server picks the protocol.

import { StreamPlayer } from '../../stream/stream-player.js';

const CSS = `
:host { display: block; font-family: "Segoe UI", system-ui, sans-serif; color: #1d2b3a; }
.box { border: 1px solid #d5dde8; border-radius: 10px; padding: 16px; margin: 12px 0; background: #fff; }
h2 { margin: 0 0 12px; font-size: 1.15rem; }
.actions { display: flex; flex-wrap: wrap; gap: 8px; }
button { font: inherit; padding: 8px 14px; border-radius: 6px; border: 1px solid #9fb0c6; background: #f3f6fa; cursor: pointer; }
button.main { background: #1f5fae; border-color: #1f5fae; color: #fff; }
button:disabled { opacity: .5; cursor: default; }
.state { margin-top: 12px; }
.msg { font-weight: 600; }
.detail { color: #6a7685; font-size: .85rem; }
.bar { height: 8px; background: #e4e9f0; border-radius: 4px; overflow: hidden; margin: 8px 0; }
.bar i { display: block; height: 100%; width: 0; background: #1f5fae; transition: width .3s; }
.eff { font-size: .85rem; color: #46566a; margin-top: 6px; }
video { width: 100%; max-height: 60vh; background: #000; margin-top: 10px; border-radius: 6px; }
.link { font-size: .85rem; margin-top: 6px; word-break: break-all; }
pre { background: #f3f6fa; border: 1px solid #d5dde8; border-radius: 6px; padding: 8px; font-size: .8rem; white-space: pre-wrap; word-break: break-all; margin: 6px 0; }
table.kv td { padding: 2px 10px 2px 0; font-size: .85rem; vertical-align: top; }
table.kv td:first-child { color: #6a7685; }
[hidden] { display: none !important; }
`;

const HTML = `
<div class="box">
  <h2>Try a video</h2>
  <div class="actions">
    <button id="open" class="main">Open file</button>
    <button id="camera" class="main">Use camera</button>
    <button id="rtc" class="main">Connect RTC client</button>
    <button id="room" class="main">Create room</button>
  </div>
  <input id="file" type="file" accept="video/mp4,.mp4" hidden>
  <div class="state" id="state" hidden>
    <div class="msg" id="msg"></div>
    <div class="detail" id="detail" hidden></div>
    <div class="bar" id="bar" hidden><i></i></div>
    <div class="actions" id="next"></div>
    <div class="eff" id="eff" hidden></div>
    <div class="link" id="link" hidden></div>
  </div>
  <video id="video" controls hidden></video>
  <div class="state" id="cam" hidden>
    <div class="actions">
      <label><input type="radio" name="src" value="server" checked> Server camera</label>
      <select id="cam-dev"></select>
      <label><input type="radio" name="src" value="browser"> This browser's camera</label>
      <label><input type="checkbox" id="cam-rec"> Record</label>
    </div>
    <div class="msg" id="cam-msg"></div>
    <div class="actions">
      <button id="cam-start" class="main">Start</button>
      <button id="cam-stop" hidden>Stop</button>
    </div>
    <div class="eff" id="cam-eff" hidden></div>
    <video id="cam-video" autoplay playsinline muted hidden></video>
  </div>
  <div class="state" id="rtcbox" hidden>
    <div class="actions">
      <label><input type="radio" name="rsrc" value="file" checked> Library video</label>
      <select id="rtc-video"></select>
      <label><input type="radio" name="rsrc" value="camera"> Server camera</label>
      <button id="rtc-apply">Use this source</button>
      <button id="rtc-refresh">Refresh</button>
    </div>
    <div class="msg" id="rtc-msg"></div>
    <table class="kv" id="rtc-kv"></table>
    <pre id="rtc-cmd" hidden></pre>
    <div class="detail" id="rtc-help" hidden></div>
  </div>
  <div class="state" id="roombox" hidden>
    <div class="actions" id="room-new">
      <input id="room-name" placeholder="Room name" maxlength="80">
      <button id="room-create" class="main">Create</button>
      <details><summary>Advanced</summary><label><input type="checkbox" id="room-lobby"> Waiting room (I let each viewer in)</label></details>
    </div>
    <div class="msg" id="room-msg"></div>
    <div id="room-org" hidden>
      <div class="link">Viewer link: <a id="room-link" target="_blank"></a> <button id="room-copy">Copy</button></div>
      <div class="detail" id="room-links"></div>
      <div class="actions">
        <button id="room-pub" class="main">Publish camera</button>
        <button id="room-unpub" hidden>Stop publishing</button>
        <button id="room-end">End room</button>
      </div>
      <div class="eff" id="room-eff"></div>
      <div id="room-wait"></div>
    </div>
    <video id="room-video" autoplay playsinline muted hidden></video>
  </div>
</div>
`;

export class StartBox extends HTMLElement
{
    constructor()
    {
        super();
        this.attachShadow({ mode: 'open' });
        this.state = null;
        this.events = null;
    }

    connectedCallback()
    {
        this.shadowRoot.innerHTML = `<style>${CSS}</style>${HTML}`;
        const $ = (id) => this.shadowRoot.getElementById(id);
        this.el = { open: $('open'), file: $('file'), state: $('state'), msg: $('msg'), detail: $('detail'),
                    bar: $('bar'), next: $('next'), eff: $('eff'), link: $('link'), video: $('video') };
        this.el.open.addEventListener('click', () => this.el.file.click());
        this.el.file.addEventListener('change', () =>
        {
            const f = this.el.file.files && this.el.file.files[0];
            this.el.file.value = '';
            if (f) this.open_file(f);
        });
        const id = new URLSearchParams(location.search).get('session');
        if (id) this.call('GET', `/api/start/state/${encodeURIComponent(id)}`);

        this.cam = { box: $('cam'), dev: $('cam-dev'), rec: $('cam-rec'), msg: $('cam-msg'), start: $('cam-start'),
                     stop: $('cam-stop'), eff: $('cam-eff'), video: $('cam-video') };
        $('camera').addEventListener('click', () => this.camera_open());
        this.cam.start.addEventListener('click', () => this.camera_start());
        this.cam.stop.addEventListener('click', () => this.camera_stop());
        this.cam.dev.addEventListener('change', () => this.camera_open(this.cam.dev.value));
        this.rtc = { box: $('rtcbox'), video: $('rtc-video'), msg: $('rtc-msg'), kv: $('rtc-kv'), cmd: $('rtc-cmd'), help: $('rtc-help') };
        $('rtc').addEventListener('click', () => this.rtc_open());
        $('rtc-apply').addEventListener('click', () => this.rtc_apply());
        $('rtc-refresh').addEventListener('click', () => this.rtc_show());
        this.room = { box: $('roombox'), name: $('room-name'), lobby: $('room-lobby'), msg: $('room-msg'), org: $('room-org'),
                      link: $('room-link'), links: $('room-links'), pub: $('room-pub'), unpub: $('room-unpub'), eff: $('room-eff'),
                      wait: $('room-wait'), video: $('room-video'), neu: $('room-new') };
        $('room').addEventListener('click', () => { this.room.box.hidden = false; this.room.name.focus(); });
        $('room-create').addEventListener('click', () => this.room_create());
        $('room-copy').addEventListener('click', () => navigator.clipboard && navigator.clipboard.writeText(this.room.link.href));
        this.room.pub.addEventListener('click', () => this.room_publish());
        this.room.unpub.addEventListener('click', () => this.room_unpublish());
        $('room-end').addEventListener('click', () => this.room_end());
        const viewing = new URLSearchParams(location.search).get('room');
        if (viewing) this.room_view(viewing);
        // Leaving the page closes the session: the server frees the camera without waiting for a timeout.
        window.addEventListener('pagehide', () =>
        {
            for (const p of [this.camPlayer, this.filePlayer, this.viewPlayer]) if (p) p.close();
        });
    }

    // ---- Connect RTC client (RTC direct) --------------------------------------------------------
    // The server says everything the native client needs (GET /api/start/direct): address, port,
    // fingerprint, the source new sessions get, the state and the ready command line. Choosing a
    // source is POST /api/start/direct; the server validates it before it is set.

    async rtc_open()
    {
        const r = this.rtc;
        r.box.hidden = false;
        r.video.innerHTML = '';
        try
        {
            // library entries (the server checks that the chosen one has an H.264 source.mp4)
            const lib = await fetch('/api/session/list', { cache: 'no-store' }).then(x => x.ok ? x.json() : null).catch(() => null);
            for (const v of (lib && lib.sessions) || [])
            {
                if (!v.id) continue;
                const o = document.createElement('option');
                o.value = v.id; o.textContent = v.name && v.name !== v.id ? `${v.name} (${v.id})` : v.id;
                r.video.appendChild(o);
            }
        }
        catch { }
        await this.rtc_show();
    }

    async rtc_apply()
    {
        const camera = this.shadowRoot.querySelector('input[name=rsrc]:checked').value === 'camera';
        const body = camera ? { source: 'camera', device: (this.camplan && this.camplan.device && this.camplan.device.id) || '' }
                            : { source: 'file', video: this.rtc.video.value || '' };
        await this.rtc_show(body);
    }

    async rtc_show(body)
    {
        const r = this.rtc;
        r.msg.textContent = body ? 'Checking the source on the server...' : 'Reading the RTC direct service...';
        let d;
        try
        {
            const x = await fetch('/api/start/direct', body ? { method: 'POST', cache: 'no-store',
                headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) } : { cache: 'no-store' });
            d = await x.json();
        }
        catch { d = { state: 'failed', message: 'The server did not answer.' }; }
        this.direct = d;
        r.msg.textContent = d.message || d.state;
        const rows = [];
        if (d.port) rows.push(['State', d.state + (d.next && d.next !== 'connect' ? ` (next: ${d.next})` : '')]);
        if (d.connect) rows.push(['Server', d.connect.server]);
        if (d.addresses && d.addresses.length) rows.push(['From other machines', d.addresses.map(a => `${a}:${d.port}`).join(', ')]);
        if (d.port) rows.push(['Security', d.tls ? `TLS 1.3, fingerprint ${d.fingerprint}` : 'plain TCP (no TLS)']);
        if (d.source) rows.push(['Source of new sessions', d.source === 'camera' ? 'server camera' : (d.video || '(none)')]);
        if (d.effective) rows.push(['Effective', `${d.effective.protocol} · ${d.effective.codec}`]);
        if (d.port) rows.push(['Connected clients', `${d.sessions}` + (d.cameraSessions ? ` (${d.cameraSessions} on the camera)` : '')]);
        r.kv.innerHTML = '';
        for (const [k, v] of rows)
        {
            const tr = document.createElement('tr');
            const a = document.createElement('td'), b = document.createElement('td');
            a.textContent = k; b.textContent = v;
            tr.append(a, b); r.kv.appendChild(tr);
        }
        r.cmd.hidden = !d.connect;
        if (d.connect) r.cmd.textContent = d.connect.command;
        r.help.hidden = !d.connect;
        if (d.connect) r.help.textContent = `In a connected client, "${d.connect.switchVideo}" switches the video and "${d.connect.switchCamera}" switches to the server camera.`;
        if (d.source) this.shadowRoot.querySelector(`input[name=rsrc][value=${d.source}]`).checked = true;
        if (d.video) r.video.value = d.video;
    }

    // ---- Create room ---------------------------------------------------------------------------
    // The server creates the room and gives the organizer the publish credential and the viewer
    // link (POST /api/start/room); GET /api/start/room/<id>[/<participant>] says, for anyone, whether
    // there is a broadcast and the next step. Signalling goes through the existing room routes.

    async rooms_api(route, body)
    {
        const x = await fetch('/api/rooms/' + route, body === undefined ? { cache: 'no-store' } : { method: 'POST', cache: 'no-store', body });
        return x.json().catch(() => ({}));
    }

    // One room connection (publish or subscribe): the signalling is StreamPlayer's.
    async room_connect(form, setup)
    {
        if (!this.signal) this.signal = new StreamPlayer();
        return this.signal.roomConnection(form, setup);
    }

    async room_create()
    {
        const r = this.room;
        r.msg.textContent = 'Creating the room...';
        const d = await fetch('/api/start/room', { method: 'POST', cache: 'no-store', headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ name: r.name.value.trim(), lobby: r.lobby.checked }) }).then(x => x.json()).catch(() => ({ message: 'The server did not answer.' }));
        r.msg.textContent = d.message || d.state;
        if (!d.ok) return;
        this.myroom = d;                                   // the credential stays in this page only
        r.neu.hidden = true;
        r.org.hidden = false;
        r.link.href = r.link.textContent = d.viewerLink;
        r.links.textContent = (d.viewerLinks || []).length > 1 ? 'Other addresses: ' + d.viewerLinks.filter(l => l !== d.viewerLink).join('  ') : '';
        r.msg.textContent = `Room "${d.name}": ${d.message}`;
        const body = `room=${d.id}&participant=${d.organizer.participant}&token=${d.organizer.token}`;
        await this.rooms_api('join', body);
        clearInterval(this.roomTimer);
        this.roomTimer = setInterval(() => this.room_org_tick(), 1500);
        this.room_org_tick();
    }

    async room_org_tick()
    {
        const d = this.myroom, r = this.room;
        if (!d) return;
        const s = await fetch(`/api/start/room/${d.id}`, { cache: 'no-store' }).then(x => x.json()).catch(() => null);
        if (!s || !s.ok) { r.eff.textContent = s ? s.message : 'The server did not answer.'; return; }
        r.eff.textContent = `${s.live ? 'Broadcasting' : 'Not broadcasting'} · ${s.viewers} viewer(s)` + (s.lobby ? ` · ${s.waitingCount} waiting` : '') + ` · ${d.effective.protocol}`;
        r.wait.innerHTML = '';
        for (const p of s.waiting || [])
        {
            const row = document.createElement('div');
            row.className = 'actions';
            const t = document.createElement('span'); t.textContent = p + ' is waiting';
            const ok = document.createElement('button'); ok.textContent = 'Let in'; ok.onclick = () => this.room_decide('admit', p);
            const no = document.createElement('button'); no.textContent = 'Refuse'; no.onclick = () => this.room_decide('reject', p);
            row.append(t, ok, no); r.wait.appendChild(row);
        }
    }

    async room_decide(action, participant)
    {
        const d = this.myroom;
        await fetch(`/api/start/room/${d.id}/${action}`, { method: 'POST', cache: 'no-store', headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ token: d.organizer.token, participant }) });
        this.room_org_tick();
    }

    async room_publish()
    {
        const d = this.myroom, r = this.room;
        r.pub.disabled = true;
        r.msg.textContent = 'Opening the camera...';
        try
        {
            let local;
            try { local = await navigator.mediaDevices.getUserMedia({ video: { width: { ideal: 1280 }, height: { ideal: 720 }, frameRate: { ideal: 30 } }, audio: true }); }
            catch (e)
            {
                const denied = e && (e.name === 'NotAllowedError' || e.name === 'SecurityError');
                throw new Error(denied ? 'Camera access was refused. Allow it in the browser (icon in the address bar) and try again.' : 'This browser found no camera.');
            }
            r.msg.textContent = 'Connecting...';
            const pc = await this.room_connect(`room=${d.id}&participant=${d.organizer.participant}&type=publish`, (pc) =>
            {
                const tv = pc.addTransceiver(local.getVideoTracks()[0], { direction: 'sendonly' });
                const caps = RTCRtpSender.getCapabilities('video').codecs;
                const h264 = caps.filter(k => k.mimeType === 'video/H264' && /packetization-mode=1/.test(k.sdpFmtpLine || ''));
                if (tv.setCodecPreferences && h264.length) tv.setCodecPreferences([...h264, ...caps.filter(k => k.mimeType !== 'video/H264')]);
                const mic = local.getAudioTracks()[0];
                if (mic) pc.addTransceiver(mic, { direction: 'sendonly' });
            });
            this.pub = { pc, local };
            r.video.srcObject = local; r.video.hidden = false; r.video.play().catch(() => {});
            r.unpub.hidden = false; r.pub.hidden = true;
            r.msg.textContent = 'Publishing. Share the viewer link.';
        }
        catch (e) { r.msg.textContent = e.message; }
        r.pub.disabled = false;
    }

    room_unpublish()
    {
        const r = this.room;
        if (this.pub)
        {
            this.rooms_api('close/' + this.pub.pc.serverId, '');
            this.pub.pc.close();
            this.pub.local.getTracks().forEach(t => t.stop());
            this.pub = null;
        }
        r.video.hidden = true; r.unpub.hidden = true; r.pub.hidden = false;
        r.msg.textContent = 'Not publishing. The room is still open.';
    }

    async room_end()
    {
        const d = this.myroom, r = this.room;
        this.room_unpublish();
        clearInterval(this.roomTimer);
        await fetch(`/api/start/room/${d.id}/end`, { method: 'POST', cache: 'no-store', headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ token: d.organizer.token }) });
        this.myroom = null;
        r.org.hidden = true; r.neu.hidden = false;
        r.msg.textContent = 'Room ended.';
    }

    // Viewer: ?room=<id>. StreamPlayer follows the server's next step (join, wait, watch).
    room_view(id)
    {
        const r = this.room;
        r.box.hidden = false; r.neu.hidden = true;
        const p = new StreamPlayer();
        this.viewPlayer = p;
        p.addEventListener('state', (e) =>
        {
            r.msg.textContent = e.detail.message || e.detail.state;
            r.video.hidden = e.detail.state !== 'playing';
        });
        p.addEventListener('ended', () => { r.video.hidden = true; });
        p.addEventListener('error', (e) => { r.msg.textContent = e.detail.message; });
        p.open('room:' + id, r.video);
    }

    viewer_stop()
    {
        if (this.viewPlayer) { this.viewPlayer.close(); this.viewPlayer = null; }
        this.room.video.hidden = true;
    }

    // ---- Use camera ----------------------------------------------------------------------------
    // The server lists the cameras and picks one (POST /api/start/camera); its answer carries the
    // session request ready to send. This screen only negotiates (offer, candidates) and shows.

    source() { return this.shadowRoot.querySelector('input[name=src]:checked').value; }

    async camera_open(device)
    {
        const c = this.cam;
        c.box.hidden = false;
        c.msg.textContent = 'Looking for cameras on the server...';
        let r;
        try
        {
            const x = await fetch('/api/start/camera', { method: 'POST', cache: 'no-store',
                headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ device: device || '' }) });
            r = await x.json();
        }
        catch { r = { state: 'failed', message: 'The server did not answer.', devices: [] }; }
        this.camplan = r;
        c.dev.innerHTML = '';
        for (const d of r.devices || [])
        {
            const o = document.createElement('option');
            o.value = d.id; o.textContent = d.name + (d.usable ? '' : ' (unsupported format)');
            o.disabled = !d.usable;
            if (r.device && r.device.id === d.id) o.selected = true;
            c.dev.appendChild(o);
        }
        c.dev.disabled = !(r.devices && r.devices.length);
        const a = r.announced;
        c.msg.textContent = r.message || '';
        c.eff.hidden = !a;
        if (a) c.eff.textContent = `${r.device.name} · announces up to ${a.width}x${a.height} @ ${a.fps} fps`;
        // No server camera: the browser's camera is still an option.
        if (r.state !== 'ready') this.shadowRoot.querySelector('input[value=browser]').checked = true;
    }

    async camera_start()
    {
        const c = this.cam, plan = this.camplan || {};
        await this.camera_stop(true);
        const browser = this.source() === 'browser';
        if (!browser && plan.state !== 'ready') { c.msg.textContent = plan.message || 'No server camera.'; return; }
        c.start.disabled = true;
        c.msg.textContent = 'Connecting...';
        const p = new StreamPlayer();
        this.camPlayer = p;
        let eff = null;
        p.addEventListener('state', (e) => { if (this.camPlayer === p) c.msg.textContent = e.detail.message || e.detail.state; });
        p.addEventListener('effective', (e) => { eff = e.detail; });
        p.addEventListener('error', (e) => { if (this.camPlayer === p) c.msg.textContent = e.detail.message; });
        const url = browser ? 'browser:' : 'camera:' + (plan.device ? plan.device.id : '');
        await p.open(url, c.video, { record: browser && c.rec.checked });
        if (this.camPlayer === p && p.plan && p.plan.ok && p._pc)
        {
            c.video.hidden = false;
            c.stop.hidden = false;
            if (!browser) c.msg.textContent = 'Showing the server camera.';
            const show = async () =>
            {
                if (this.camPlayer !== p) return;
                const s = await p.stats();
                const e = eff || {};
                const w = s.width || e.width, h = s.height || e.height, f = s.fps ? Math.round(s.fps) : e.fps;
                c.eff.textContent = (browser ? '' : `${plan.device ? plan.device.name + ' · ' : ''}`) + `${w}x${h} @ ${f} fps · H.264` +
                                    (e.encoder ? ` (${e.encoder})` : '') + (s.frames != null ? ` · ${s.frames} frames` : '');
                c.eff.hidden = false;
            };
            show();
            this.camTimer = setInterval(show, 2000);
        }
        else if (this.camPlayer === p) { await this.camera_stop(true); }
        c.start.disabled = false;
    }

    async camera_stop(quiet)
    {
        const c = this.cam, p = this.camPlayer;
        this.camPlayer = null;
        clearInterval(this.camTimer);
        if (p) await p.close();
        c.video.srcObject = null;
        c.video.hidden = true;
        c.stop.hidden = true;
        if (!quiet) c.msg.textContent = 'Stopped. The camera was released.';
    }

    // ---- server calls --------------------------------------------------------------------------

    async open_file(file)
    {
        this.stop_follow();
        this.stop_play();
        this.show({ state: 'uploading', message: `Sending ${file.name}...`, next: '' });
        await this.call('POST', '/api/start/file', file,
            { 'Content-Type': 'application/octet-stream', 'X-File-Name': encodeURIComponent(file.name) });
    }

    async call(method, url, body, headers)
    {
        let st;
        try
        {
            const r = await fetch(url, { method, body, headers, cache: 'no-store' });
            const text = await r.text();
            st = JSON.parse(text);
        }
        catch (e)
        {
            st = { state: 'failed', message: 'The server did not answer. Check that it is running and try again.', next: 'retry', detail: String(e) };
        }
        this.show(st);
    }

    // ---- state ---------------------------------------------------------------------------------

    show(st)
    {
        this.state = st;
        const el = this.el;
        el.state.hidden = false;
        el.msg.textContent = st.message || st.state;
        el.detail.hidden = !st.detail;
        el.detail.textContent = st.detail ? `Server: ${st.detail}` : '';
        el.bar.hidden = st.state !== 'preparing' && st.state !== 'uploading';
        if (st.state === 'uploading') el.bar.firstChild.style.width = '0';

        if (st.id)
        {
            const u = new URL(location.href);
            u.searchParams.set('session', st.id);
            history.replaceState(null, '', u);
            el.link.hidden = false;
            el.link.textContent = `Link of this session: ${u.href}`;
        }

        const e = st.effective;
        el.eff.hidden = !e;
        if (e)
        {
            const res = e.width && e.height ? `${e.width}x${e.height}` : 'source resolution';
            const fps = e.fps > 0 ? ` @ ${Number(e.fps).toFixed(2).replace(/\.?0+$/, '')} fps` : '';
            el.eff.textContent = `${(e.protocol || '').toUpperCase()} ${(e.codec || '').toUpperCase()} · ${res}${fps}` +
                                 (e.duration > 0 ? ` · ${e.duration.toFixed(1)} s` : '') + (st.reused ? ' · reused, no new work' : '');
        }

        el.next.innerHTML = '';
        const button = (label, fn) =>
        {
            const b = document.createElement('button');
            b.className = 'main'; b.textContent = label;
            b.addEventListener('click', fn);
            el.next.appendChild(b);
        };
        const id = st.id ? encodeURIComponent(st.id) : '';
        switch (st.next)
        {
            case 'select-file': button('Select file', () => el.file.click()); break;
            case 'prepare':     button('Prepare video', () => this.call('POST', `/api/start/prepare/${id}`)); break;
            case 'retry':       button('Try again', () => id ? this.call('POST', `/api/start/prepare/${id}`) : el.file.click()); break;
            // the disk is nearly full: the message says what to free; then the same action again
            case 'free-space':  button('Try again', () => id ? this.call('POST', `/api/start/prepare/${id}`) : el.file.click()); break;
            case 'play':        button('Play', () => this.play()); break;
            case 'wait':
                if (st.state === 'preparing')
                    button('Cancel', () => fetch(`/api/session/cancel/${id}`, { cache: 'no-store' }));
                break;
        }

        if (st.state === 'preparing' && st.progress) this.follow(st.progress, st.id);
        else this.stop_follow();
    }

    // Progress of the preparation: the same SSE the advanced screen uses (same job). At the end the
    // state is read again: the server says what comes next.
    follow(url, id)
    {
        if (this.events && this.events_url === url) return;
        this.stop_follow();
        this.events_url = url;
        const es = new EventSource(url);
        this.events = es;
        let pct_track = 0, total = 0, done = 0;
        es.onmessage = (m) =>
        {
            let ev; try { ev = JSON.parse(m.data); } catch { return; }
            // Per-track progress ("name") adds up over the tracks; a global one is used as it is.
            if (ev.type === 'start') total = ev.total || 0;
            else if (ev.type === 'track-done') { done++; pct_track = 0; }
            else if (ev.type === 'progress' && typeof ev.percent === 'number') pct_track = ev.percent;
            if (ev.type === 'progress' || ev.type === 'track-done' || ev.type === 'start')
            {
                const pct = Math.min(100, total > 0 && (ev.name || ev.type !== 'progress')
                                          ? Math.round((done * 100 + pct_track) / total) : pct_track);
                this.el.bar.firstChild.style.width = `${pct}%`;
                this.el.msg.textContent = `Preparing the video... ${pct}%`;
            }
            if (ev.type === 'done' || ev.type === 'error')
            {
                this.stop_follow();
                setTimeout(() => this.call('GET', `/api/start/state/${encodeURIComponent(id)}`), 300);
            }
        };
        // Connection lost (server stopped, network): read the state instead of guessing.
        es.onerror = () =>
        {
            if (es.readyState === EventSource.CLOSED)
            {
                this.stop_follow();
                this.call('GET', `/api/start/state/${encodeURIComponent(id)}`);
            }
        };
    }

    stop_follow()
    {
        if (this.events) { this.events.close(); this.events = null; this.events_url = null; }
    }

    // The file is ready: StreamPlayer asks the server how to play it (DASH for a recorded video).
    play()
    {
        this.stop_play();
        const v = this.el.video, st = this.state;
        v.hidden = false;
        const p = new StreamPlayer();
        this.filePlayer = p;
        p.addEventListener('error', (e) => { this.el.msg.textContent = e.detail.message; });
        p.addEventListener('state', (e) => { if (e.detail.state === 'playing') this.el.msg.textContent = e.detail.message; });
        p.open('file:' + st.id, v);
    }

    stop_play()
    {
        if (this.filePlayer) { this.filePlayer.close(); this.filePlayer = null; }
        this.el.video.hidden = true;
    }
}

customElements.define('start-box', StartBox);
