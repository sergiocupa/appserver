//  MIT License – Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  StreamPlayer (docs/plano-primeiro-uso-appserver.html, step 8.4): the page says WHICH source, as a
//  URL, and the server decides HOW it travels (POST /api/stream). This class follows the plan the
//  server returns -- DASH, WebRTC from the server, WebRTC to the server, or a room subscription --
//  and gives the same events and methods in every case. No page talks to /api/realtime, /api/rooms
//  or to a DASH manifest directly: that lives only here.
//
//    const p = new StreamPlayer();
//    p.addEventListener('state', e => console.log(e.detail.state, e.detail.message));
//    await p.open('camera:', videoElement);          // file:<id|path>, camera:[device], browser:, room:<id>
//    p.close();
//
//  open(url, video, { latency: 'any'|'low', record: false, local: MediaStream, overlay: true,
//                     width, height, fps, bitrate })   // live sources; omitted = automatic
//    overlay (default true): draws the AI boxes ({boxes:[{x,y,w,h,label,score}]}, normalized 0..1)
//    that come with the video on a canvas over it (11.2).
//  Events (CustomEvent, data in e.detail):
//    state       {state, next, message}       every change the server reports or this class sees
//    effective   {protocol, codec, width, height, fps, ...}   what was really used
//    object      {data, at}                   an object that came with the media (AI results, subtitles)
//    ai          {frame, capture, result}     an AI result tied to the frame it analysed (11.2)
//    recovering  {attempt, reason}            the connection dropped; reconnecting by itself
//    ended       {reason}                     the source ended (a room broadcast, the stream closed)
//    error       {message, state}             gave up; message in plain language
//  Methods: open, close, stats (one snapshot of the connection), plan (the last plan, read-only).
//
//  Lower level, for the advanced pages: realtimeSession(body, video, opts) and roomConnection(form,
//  setup) do the signalling of one connection; they are used by open() too.

const sleep = ms => new Promise(z => setTimeout(z, ms));

function h264First(kind)
{
    const caps = (kind === 'send' ? RTCRtpSender : RTCRtpReceiver).getCapabilities('video').codecs;
    const h = caps.filter(c => c.mimeType === 'video/H264' && /packetization-mode=1/.test(c.sdpFmtpLine || ''));
    return h.length ? [...h, ...caps.filter(c => c.mimeType !== 'video/H264')] : null;
}

async function waitConnected(pc, ms)
{
    const end = performance.now() + ms;
    while (pc.connectionState !== 'connected' && pc.connectionState !== 'failed' && pc.connectionState !== 'closed' && performance.now() < end)
        await sleep(100);
    return pc.connectionState === 'connected';
}

export class StreamPlayer extends EventTarget
{
    constructor(opts = {})
    {
        super();
        this.api = opts.api || '/api';
        this.maxAttempts = opts.maxAttempts ?? 5;
        this._plan = null;
        this._closed = true;
        this._parts = [];          // what close() releases: functions
        this._pc = null;
        this._dash = null;
        this._video = null;
        this._timer = null;
    }

    get plan() { return this._plan; }

    _object(data)
    {
        this._emit('object', { data, at: performance.now() });
        const ai = data && (data.type === 'ai' ? data : data.ai);
        if (ai && ai.result)
        {
            this._emit('ai', { frame: ai.frame, capture: ai.capture, result: ai.result });
            this._drawAi(ai.result);
        }
    }

    // The AI boxes over the video: a canvas the size of the picture, cleared when results stop.
    _drawAi(result)
    {
        if (this._opts && this._opts.overlay === false) return;
        const v = this._video;
        if (!v || !v.parentNode) return;
        let c = this._canvas;
        if (!c)
        {
            c = this._canvas = document.createElement('canvas');
            c.style.cssText = 'position:absolute;pointer-events:none;';
            const parent = v.parentNode;
            if (getComputedStyle(parent).position === 'static') parent.style.position = 'relative';
            parent.appendChild(c);
            this._parts.push(() => { c.remove(); this._canvas = null; });
        }
        // where the picture is inside the element (object-fit: contain)
        const ew = v.clientWidth, eh = v.clientHeight, vw = v.videoWidth || ew, vh = v.videoHeight || eh;
        const k = Math.min(ew / vw, eh / vh), pw = vw * k, ph = vh * k;
        c.style.left = (v.offsetLeft + (ew - pw) / 2) + 'px';
        c.style.top = (v.offsetTop + (eh - ph) / 2) + 'px';
        c.width = Math.round(pw); c.height = Math.round(ph);
        const g = c.getContext('2d');
        g.clearRect(0, 0, c.width, c.height);
        g.lineWidth = 2; g.font = '13px system-ui'; g.strokeStyle = '#3fb950'; g.fillStyle = '#3fb950';
        for (const b of (result.boxes || []))
        {
            const x = b.x * c.width, y = b.y * c.height;
            g.strokeRect(x, y, b.w * c.width, b.h * c.height);
            const label = (b.label || '') + (b.score != null ? ' ' + Math.round(b.score * 100) + '%' : '');
            if (label) g.fillText(label, x + 3, Math.max(12, y - 4));
        }
        clearTimeout(this._aiClear);
        this._aiClear = setTimeout(() => g.clearRect(0, 0, c.width, c.height), 2000);
    }

    _emit(type, detail) { this.dispatchEvent(new CustomEvent(type, { detail })); }
    _state(state, next, message) { this._emit('state', { state, next, message }); }

    async _json(url, body, method)
    {
        const o = { method: method || (body === undefined ? 'GET' : 'POST'), cache: 'no-store' };
        if (body !== undefined)
        {
            if (typeof body === 'string') o.body = body;
            else { o.body = JSON.stringify(body); o.headers = { 'Content-Type': 'application/json' }; }
        }
        const x = await fetch(url, o);
        const j = await x.json().catch(() => ({}));
        j._status = x.status;
        return j;
    }

    // ---- open / close ------------------------------------------------------------------------

    async open(url, video, opts = {})
    {
        await this.close();
        this._closed = false;
        this._video = video;
        this._opts = opts;
        this._url = url;
        this._state('opening', 'wait', 'Asking the server how to play this source...');
        const plan = await this._json(`${this.api}/stream`, { url, client: 'browser', latency: opts.latency || 'any', record: !!opts.record,
            width: opts.width, height: opts.height, fps: opts.fps, bitrate: opts.bitrate })
            .catch(() => ({ ok: false, state: 'failed', message: 'The server did not answer.' }));
        this._plan = plan;
        if (!plan.ok || !plan.stream)
        {
            this._state(plan.state || 'failed', plan.next || 'retry', plan.message || 'The server refused this source.');
            this._emit('error', { message: plan.message || 'The server refused this source.', state: plan.state });
            this._closed = true;
            return plan;
        }
        this._emit('effective', { ...plan.effective, reason: plan.stream.reason });
        this._state(plan.state, plan.next, plan.message);
        await this._connect(1);
        return plan;
    }

    async close()
    {
        const was = !this._closed;
        this._closed = true;
        if (this._timer) { clearInterval(this._timer); this._timer = null; }
        const parts = this._parts;
        this._parts = [];
        for (const f of parts.reverse()) { try { await f(); } catch { } }
        this._pc = null;
        this._dash = null;
        if (was && this._plan && this._plan.stream)
            fetch(`${this.api}/stream/${this._plan.stream.id}/close`, { method: 'POST', cache: 'no-store' }).catch(() => {});
    }

    // ---- by kind -----------------------------------------------------------------------------

    async _connect(attempt)
    {
        const kind = this._plan.connect && this._plan.connect.kind;
        try
        {
            if (kind === 'dash') await this._dashPlay();
            else if (kind === 'webrtc-receive') await this._realtime(false);
            else if (kind === 'webrtc-send') await this._realtime(true);
            else if (kind === 'room-subscribe') await this._room();
            else if (kind === 'rtc-direct') throw new Error('This source is for a native client (RTC direct); a page cannot play it.');
            else throw new Error('The server did not say how to connect.');
        }
        catch (e)
        {
            if (this._closed) return;
            if (attempt < this.maxAttempts && !/native client|did not say|refused|denied|found no camera/.test(e.message))
                return this._recover(attempt, e.message);
            this._state('failed', 'retry', e.message);
            this._emit('error', { message: e.message, state: 'failed' });
        }
    }

    // Drops what is open and connects again, waiting more each time.
    async _recover(attempt, reason)
    {
        this._emit('recovering', { attempt, reason });
        this._state('recovering', 'wait', `Connection lost (${reason}). Reconnecting (${attempt}/${this.maxAttempts})...`);
        const keep = this._plan;
        const parts = this._parts;
        this._parts = [];
        for (const f of parts.reverse()) { try { await f(); } catch { } }
        await sleep(Math.min(8000, 500 * 2 ** (attempt - 1)));
        if (this._closed) return;
        // the plan read again: the server may say the source is gone, or a new way to connect
        const fresh = await this._json(`${this.api}/stream/${keep.stream.id}`).catch(() => null);
        if (fresh && fresh.ok) this._plan = fresh;
        else if (fresh && fresh._status === 404)
        {
            this._state('failed', 'open', fresh.message || 'The stream is gone.');
            this._emit('error', { message: fresh.message || 'The stream is gone.', state: 'gone' });
            return;
        }
        return this._connect(attempt + 1);
    }

    _watch(pc, attempt)
    {
        let since = 0;
        const t = setInterval(() =>
        {
            if (this._closed || this._pc !== pc) { clearInterval(t); return; }
            const bad = pc.connectionState === 'failed' || pc.connectionState === 'disconnected';
            if (!bad) { since = 0; return; }
            if (!since) since = performance.now();
            if (pc.connectionState === 'failed' || performance.now() - since > 4000)
            {
                clearInterval(t);
                this._recover(attempt || 1, pc.connectionState);
            }
        }, 1000);
        this._parts.push(() => clearInterval(t));
    }

    // DASH: waits for the preparation (the plan says), then plays with dash.js.
    async _dashPlay()
    {
        let plan = this._plan;
        while (!this._closed && (!plan.connect.manifest || plan.state !== 'ready'))
        {
            if (['failed', 'cancelled', 'no-source', 'not-found', 'invalid'].includes(plan.state))
                throw new Error(plan.message || 'The video cannot be prepared.');
            if (plan.restarts && plan.restarts !== this._restarts)
            {
                this._restarts = plan.restarts;
                this._emit('recovering', { attempt: plan.restarts, reason: 'the preparation failed; the server started it again', server: true });
            }
            this._state(plan.state, plan.next, plan.message);
            await sleep(1000);
            const p = await this._json(`${this.api}/stream/${plan.stream.id}`).catch(() => null);
            if (p && p.ok) { plan = this._plan = p; }
        }
        if (this._closed) return;
        if (!window.dashjs || !window.dashjs.MediaPlayer) throw new Error('dash.js did not load: put web/lib/dash.all.min.js.');
        const d = window.dashjs.MediaPlayer().create();
        d.initialize(this._video, plan.connect.manifest, true);
        this._dash = d;
        this._parts.push(() => { d.destroy(); if (this._video) this._video.removeAttribute('src'); });
        d.on && d.on(window.dashjs.MediaPlayer.events.ERROR, (e) => this._emit('error', { message: 'DASH: ' + ((e && e.error && e.error.message) || 'playback error'), state: 'failed' }));
        this._emit('effective', { ...plan.effective, reason: plan.stream.reason });
        this._state('playing', 'none', 'Playing (DASH).');
    }

    // One session with /api/realtime: the browser offers, the server answers.
    //   send = false: the server sends (file, camera); send = true: this browser sends its camera.
    async realtimeSession(body, video, opts = {})
    {
        const base = opts.signal || `${this.api}/realtime`;
        const api = (route, b) => this._json(`${base}/${route}`, b === undefined ? undefined : b);
        let local = null, own = false;
        if (opts.send)
        {
            local = opts.local;
            if (!local)
            {
                try { local = await navigator.mediaDevices.getUserMedia({ video: { width: { ideal: 1280 }, height: { ideal: 720 }, frameRate: { ideal: 30 } }, audio: true }); }
                catch (e)
                {
                    const denied = e && (e.name === 'NotAllowedError' || e.name === 'SecurityError');
                    throw new Error(denied ? 'Camera access was denied. Allow it in the browser (icon in the address bar) and try again.'
                                           : 'This browser found no camera. Connect one or use the server camera.');
                }
                own = true;
            }
        }
        const s = await api('session', body);
        if (!s.ok)
        {
            if (own) local.getTracks().forEach(t => t.stop());
            throw new Error('The server refused the session: ' + (s.error || s._status));
        }
        const pc = new RTCPeerConnection();
        this._parts.push(() => { pc.close(); return fetch(`${base}/close/${s.id}`, { method: 'POST', cache: 'no-store', body: '' }); });
        if (own) this._parts.push(() => local.getTracks().forEach(t => t.stop()));
        pc.onicecandidate = (e) => api('candidate/' + s.id, e.candidate ? e.candidate.candidate : '');
        if (opts.send)
        {
            const tv = pc.addTransceiver(local.getVideoTracks()[0], { direction: 'sendonly' });
            const pref = h264First('send');
            if (tv.setCodecPreferences && pref) tv.setCodecPreferences(pref);
            if (/(^|&)record=/.test(body))
            {
                // a recording begins another file at each change of resolution: with little network, fewer frames instead
                const q = tv.sender.getParameters();
                q.degradationPreference = 'maintain-resolution';
                await tv.sender.setParameters(q).catch(() => {});
            }
            const mic = local.getAudioTracks()[0];
            if (mic) pc.addTransceiver(mic, { direction: 'sendonly' });
            if (video) { video.srcObject = local; video.muted = true; video.play().catch(() => {}); }
        }
        else
        {
            pc.addTransceiver('video', { direction: 'recvonly' });
            if (opts.audio !== false) pc.addTransceiver('audio', { direction: 'recvonly' });
            const stream = new MediaStream();
            pc.ontrack = (e) => { stream.addTrack(e.track); if (video) { video.srcObject = stream; video.play().catch(() => {}); } };
        }
        if (opts.channel !== false)
        {
            const dc = pc.createDataChannel(opts.channelName || 'channel-screen');
            dc.onmessage = (e) => { let data = e.data; try { data = JSON.parse(e.data); } catch { } this._object(data); };
        }
        const of = await pc.createOffer();
        await pc.setLocalDescription(of);
        const a = await api('offer/' + s.id, of.sdp);
        if (!a.ok) throw new Error('The server refused the connection: ' + (a.error || a.code || a._status));
        await pc.setRemoteDescription({ type: 'answer', sdp: a.sdp });
        if (!await waitConnected(pc, 15000)) throw new Error('The connection did not open. Check the network and try again.');
        return { pc, session: s, local };
    }

    async _realtime(send)
    {
        const c = this._plan.connect;
        const r = await this.realtimeSession(c.body, this._video, { send, local: this._opts.local, signal: c.signal });
        this._pc = r.pc;
        this._session = r.session;
        this._watch(r.pc);
        // 10.3: the server says when it is recovering its side (camera reopened, encoder changed)
        const base = (this._plan.connect.signal || `${this.api}/realtime`);
        let was = false;
        const t = setInterval(async () =>
        {
            if (this._closed) return;
            const s = await this._json(`${base}/state/${r.session.id}`).catch(() => null);
            if (!s) return;
            if (s.recovering && !was) { this._emit('recovering', { attempt: 0, reason: s.recoverReason, server: true }); this._state('recovering', 'wait', 'The server is recovering: ' + s.recoverReason); }
            if (!s.recovering && was) this._state(send ? 'sending' : 'playing', 'none', 'Recovered' + (s.softwareEncoder ? ' (software encoder).' : '.'));
            was = !!s.recovering;
        }, 2000);
        this._parts.push(() => clearInterval(t));
        const s = r.session;
        if (send)
        {
            const st = r.local.getVideoTracks()[0].getSettings();
            this._emit('effective', { ...this._plan.effective, width: st.width, height: st.height, fps: Math.round(st.frameRate || 0), direction: 'send' });
            this._state('sending', 'none', this._opts.record ? 'Sending and recording.' : 'Sending to the server (not recorded).');
        }
        else
        {
            this._emit('effective', { ...this._plan.effective, width: s.width || this._plan.effective.width, height: s.height || this._plan.effective.height,
                                      fps: s.fps || this._plan.effective.fps, device: s.device, encoder: s.encoder, direction: 'receive' });
            this._state('playing', 'none', 'Playing (WebRTC).');
        }
    }

    // One connection of a room (publish or subscribe): offer, answer, candidates.
    async roomConnection(form, setup, signal)
    {
        const base = signal || `${this.api}/rooms`;
        const api = (route, b) => this._json(`${base}/${route}`, b);
        const c = await api('connection', form);
        if (!c.ok) throw new Error(c.error || 'The server refused the connection.');
        const pc = new RTCPeerConnection();
        setup(pc);
        pc.onicecandidate = (e) => api('candidate/' + c.id, e.candidate ? e.candidate.candidate : '');
        const of = await pc.createOffer();
        await pc.setLocalDescription(of);
        const a = await api('offer/' + c.id, of.sdp);
        if (!a.ok) { pc.close(); throw new Error('The server refused the offer: ' + (a.error || '')); }
        await pc.setRemoteDescription({ type: 'answer', sdp: a.sdp });
        const seen = new Set(), end = performance.now() + 15000;
        while (pc.connectionState !== 'connected' && pc.connectionState !== 'failed' && performance.now() < end)
        {
            const k = await api('candidates/' + c.id);
            for (const x of k.candidates || []) if (!seen.has(x)) { seen.add(x); await pc.addIceCandidate({ candidate: x, sdpMLineIndex: 0 }).catch(() => {}); }
            await sleep(150);
        }
        if (pc.connectionState !== 'connected') { pc.close(); api('close/' + c.id, ''); throw new Error('The connection did not open. Check the network and try again.'); }
        pc.serverId = c.id;
        pc.closeOnServer = () => api('close/' + c.id, '');
        return pc;
    }

    // Room viewer: the server says the next step (join, wait, watch); this follows it, and comes
    // back to waiting when the broadcast ends.
    async _room()
    {
        const c = this._plan.connect;
        let me = sessionStorage.getItem('room-viewer');
        if (!me) { me = 'viewer-' + Math.random().toString(16).slice(2, 10); sessionStorage.setItem('room-viewer', me); }
        this.participant = me;
        let pc = null, busy = false, last = '';
        const stop = () => { if (pc) { pc.closeOnServer(); pc.close(); pc = null; this._pc = null; } };
        this._parts.push(stop);
        const tick = async () =>
        {
            if (busy || this._closed) return;
            busy = true;
            try
            {
                const s = await this._json(`${c.state}/${me}`).catch(() => null);
                if (!s) { this._state('recovering', 'wait', 'The server did not answer.'); return; }
                const msg = (s.name ? `Room "${s.name}": ` : '') + (s.message || '');
                if (msg !== last) { last = msg; this._state(s.state, s.next, msg); }
                if (s.next === 'gone') { stop(); this._emit('ended', { reason: s.message }); clearInterval(this._timer); this._timer = null; return; }
                if (s.next === 'join') await this._json(`${c.signal}/join`, `room=${c.room}&participant=${me}`);
                if (s.next === 'watch' && pc && pc.connectionState !== 'connected') stop();
                if (s.next === 'watch' && !pc)
                {
                    const stream = new MediaStream();
                    pc = await this.roomConnection(`room=${c.room}&participant=${me}&type=subscribe&from=${s.publisher}`, (p) =>
                    {
                        p.addTransceiver('video', { direction: 'recvonly' });
                        p.addTransceiver('audio', { direction: 'recvonly' });
                        p.ontrack = (e) => { stream.addTrack(e.track); if (this._video) { this._video.srcObject = stream; this._video.play().catch(() => {}); } };
                    }, c.signal).catch((e) => { this._state('recovering', 'wait', e.message); return null; });
                    this._pc = pc;
                    if (pc) this._state('playing', 'none', msg);
                }
                if (s.next === 'wait' && pc) { stop(); this._emit('ended', { reason: s.message }); }
            }
            finally { busy = false; }
        };
        this._timer = setInterval(tick, 1500);
        await tick();
    }

    // ---- stats -------------------------------------------------------------------------------

    // One snapshot: frames, resolution, fps, bitrate and round trip of the open connection (or the
    // DASH quality). Null fields: not reported.
    async stats()
    {
        const m = { protocol: this._plan && this._plan.stream ? this._plan.stream.protocol : null, frames: null, width: null, height: null, fps: null, bytes: null, rttMs: null, lost: null };
        if (this._pc)
        {
            const st = await this._pc.getStats().catch(() => null);
            st && st.forEach(r =>
            {
                if ((r.type === 'inbound-rtp' || r.type === 'outbound-rtp') && r.kind === 'video')
                {
                    m.frames = r.framesDecoded ?? r.framesSent ?? m.frames;
                    m.width = r.frameWidth ?? m.width; m.height = r.frameHeight ?? m.height;
                    m.fps = r.framesPerSecond ?? m.fps;
                    m.bytes = r.bytesReceived ?? r.bytesSent ?? m.bytes;
                    m.lost = r.packetsLost ?? m.lost;
                }
                if (r.type === 'candidate-pair' && r.state === 'succeeded' && r.currentRoundTripTime !== undefined) m.rttMs = Math.round(r.currentRoundTripTime * 1000);
            });
        }
        else if (this._video)
        {
            const q = this._video.getVideoPlaybackQuality ? this._video.getVideoPlaybackQuality() : null;
            m.frames = q ? q.totalVideoFrames : null;
            m.width = this._video.videoWidth || null; m.height = this._video.videoHeight || null;
        }
        return m;
    }
}

export default StreamPlayer;
