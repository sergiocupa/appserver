//  MIT License – Modified for Mandatory Attribution
//
//  Copyright(c) 2025 Sergio Paludo
//
//  github.com/sergiocupa
//
//  Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files,
//  to use, copy, modify, merge, publish, distribute, and sublicense the software, including for commercial purposes, provided that:
//
//     01. The original author’s credit is retained in all copies of the source code;
//     02. The original author’s credit is included in any code generated, derived, or distributed from this software, including templates, libraries, or code - generating scripts.
//
//  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED.

//  video-player: camera ao vivo.
//  Metodos do <video-player>, separados por assunto (RELEASE.html, item 2.3.2). Nao e uma classe
//  para instanciar: o video-player.js instala estes metodos no prototipo do VideoPlayer, e
//  'this' e o proprio player. O corpo e o mesmo de antes da divisao.

import { StreamPlayer } from '../../stream/stream-player.js';

export class PlayerLive
{
    // ---- camera ao vivo -----------------------------------------------------
    // A resolucao de SAIDA do ao vivo sai da barra do player: e' uma escolha de
    // reproducao, nao de configuracao -- trocar reabre camera e encoder.

    codec_name(slug)
    {
        return ({ h264: 'H.264', hevc: 'H.265', h265: 'H.265', vp9: 'VP9', av1: 'AV1' })[(slug || '').toLowerCase()]
               || (slug || '').toUpperCase();
    }

    // "LARGURAxALTURA" do modo de captura escolhido na ENTRADA.
    input_resolution_value()
    {
        const st  = this.current_input_stream();
        const res = st ? (st.resolutions || [])[parseInt(this.in_resolution.value, 10)] : null;
        return res ? `${res.width}x${res.height}` : '';
    }

    populate_live_resolutions()
    {
        const st  = this.current_input_stream();
        const i   = parseInt(this.in_resolution.value, 10);
        const res = st ? (st.resolutions || [])[i] : null;
        const cw = res ? res.width : 1280, ch = res ? res.height : 720;

        const previous = this.resolution_select.value;
        this.resolution_select.replaceChildren();
        [ch, 1080, 720, 480, 360, 240, 144].forEach((h) =>
        {
            if (h > ch) return;                                   // nao aumenta o que a camera da
            const w = h === ch ? cw : Math.round(cw * h / ch / 2) * 2;
            const value = `${w}x${h}`;
            if ([...this.resolution_select.options].some(o => o.value === value)) return;
            const opt = document.createElement('option');
            opt.value = value;
            opt.textContent = `${h}p (${value})` + (h === ch ? ' · from the camera' : '');
            this.resolution_select.appendChild(opt);
        });
        this.resolution_select.disabled = false;
        const values = [...this.resolution_select.options].map(o => o.value);
        this.resolution_select.value = values.includes(previous) ? previous : `${cw}x${ch}`;
    }

    // Liga/desliga a transmissao. O mesmo botao, como no arquivo.
    async on_live_toggle()
    {
        const id = this.session_id();
        if (!id) return;

        if (this._live_on) { await this.live_stop(); return; }

        this.set_uploading(true);
        this.status_field.hidden = false;
        this.status_field.textContent = 'Opening the camera...';
        try
        {
            await this.save_io_config();   // a resolucao de saida vai junto (barra do player)
            const data = await fetch(`/api/live/start/${encodeURIComponent(id)}`, { cache: 'no-store' })
                               .then(r => r.json());
            if (!data.ok) throw new Error(data.error || 'failed to start');

            this._live_on = true;
            this.frag_start_btn.textContent = 'Stop';
            this.live_watch(id);

            // So entra no player quando o PRIMEIRO segmento existir: com a playlist ainda
            // vazia o hls.js consome as tentativas dele e desiste antes de a camera render.
            this.status_field.textContent = 'Camera open. Waiting for the first segment...';
            for (let i = 0; i < 30 && this._live_on; i++)
            {
                const s = await fetch(`/api/live/status/${encodeURIComponent(id)}`, { cache: 'no-store' }).then(r => r.json());
                if (s.segments > 0) break;
                if (s.error) throw new Error(s.error);
                await new Promise(done => setTimeout(done, 500));
            }
            if (this._live_on) this.open_live(data.playlist);
        }
        catch (error)
        {
            this.status_field.textContent = 'Failed to stream: ' + error.message;
            this._live_on = false;
        }
        finally { this.set_uploading(false); }
    }

    async live_stop()
    {
        const id = this.session_id();
        this._live_on = false;
        if (this._live_timer) { clearInterval(this._live_timer); this._live_timer = null; }
        if (this.hls) { this.hls.destroy(); this.hls = null; }
        if (this.frag_start_btn) this.frag_start_btn.textContent = 'Stream';
        try { await fetch(`/api/live/stop/${encodeURIComponent(id)}`, { cache: 'no-store' }); } catch {}
        this.status_field.textContent = 'Stream ended.';
    }

    // Playlist ao vivo: janela deslizante, entao o player tem de seguir a borda
    // (liveDurationInfinity) em vez de tratar como VOD com duracao fixa.
    open_live(playlist)
    {
        if (this.hls) { this.hls.destroy(); this.hls = null; }
        if (!window.Hls?.isSupported())
        {
            this.status_field.textContent = 'Live needs hls.js (put web/lib/hls.min.js).';
            return;
        }
        // Ao vivo: entrar perto da BORDA (nao no inicio da janela) e acelerar de leve para
        // recuperar atraso -- sem isso, uma pausa do navegador (aba oculta) deixa a
        // reproducao dezenas de segundos atras e ela nunca mais alcanca.
        this.hls = new window.Hls({
            liveDurationInfinity: true,
            lowLatencyMode: false,
            liveSyncDurationCount: 2,
            maxLiveSyncPlaybackRate: 1.5
        });
        this.hls.loadSource(`${playlist}?v=${Date.now()}`);
        this.hls.attachMedia(this.video);
        this.video.play().catch(() => {});
    }

    // Enquanto transmite, mostra quem esta codificando e quanto ha na janela.
    live_watch(id)
    {
        if (this._live_timer) clearInterval(this._live_timer);
        this._live_timer = setInterval(async () =>
        {
            if (!this._live_on) return;
            try
            {
                const s = await fetch(`/api/live/status/${encodeURIComponent(id)}`, { cache: 'no-store' }).then(r => r.json());
                if (s.error) { this.status_field.textContent = 'Stream failure: ' + s.error; await this.live_stop(); return; }
                if (!s.live)  { await this.live_stop(); return; }
                this.status_field.textContent =
                    `Live: ${s.width}x${s.height} @ ${s.fps} fps — ${s.segments} segments in the window` +
                    (s.encoder ? ` — ${s.encoder}` : '') + (s.notice ? ` — ${s.notice}` : '');
                this.update_track_stats(s.width, s.height, 0);
            }
            catch { /* uma falha de status nao derruba a transmissao */ }
        }, 2000);
    }

    // Formato "do arquivo" nao e um protocolo: o container sai do codec. VP9/AV1 so
    // existem em WebM (DASH); o resto vai em HLS.
    effective_protocol()
    {
        const p = this.protocol_select ? this.protocol_select.value : 'hls';
        if (p !== 'auto') return p;
        const c = this.out_codec.value;
        return c === 'vp9' ? 'dash' : c === 'av1' ? 'dash-av1' : 'hls';
    }

    async on_frag_start()
    {
        // WebRTC Continuo: inicia sessao persistente bidirecional
        if (this.protocol_select && this.protocol_select.value === 'webrtc')
        {
            await this.on_webrtc_toggle();
            return;
        }

        // Camera: o botao liga/desliga a transmissao ao vivo (nao ha arquivo a preparar).
        if (this.is_camera()) { await this.on_live_toggle(); return; }

        const plan = this._plan;
        if (!plan || !this.session_id()) return;

        // Arquivo recortado sem recodificar: guarda mais video do que exibe. A pessoa escolhe
        // o que vai para a saida; a escolha fica no campo "Arquivo cortado" e e gravada na sessao.
        if (plan.hidden && Number(plan.hidden.seconds) > 0)
        {
            const choice = await this.confirm_cut_choice(plan);
            if (!choice) return;                                   // cancelou: nada e iniciado
            if (choice === 'all') this.out_cut.value = 'showall';
            else if (this.out_cut.value === 'showall') this.out_cut.value = '';   // obedecer: volta ao padrao
        }

        // Formato "Arquivo unico" nao fragmenta: transcodifica (ou remuxa, no mesmo codec)
        // o video inteiro num arquivo so. Mesmo botao, mesma SAIDA.
        if (this.protocol_select && this.protocol_select.value === 'file')
        {
            await this.save_io_config();
            this.on_convert();
            return;
        }

        this.set_uploading(true);
        this._protocol = this.effective_protocol();
        await this.save_io_config();   // a fragmentacao le a SAIDA gravada na sessao
        this.manifest = plan;
        this._allReady = false;
        this._hlsMaster = false;
        this._dashActive = false;
        this.status_field.hidden = false;
        this.status_field.textContent = 'Starting the fragmentation...';
        this.start_fragmentation(plan);
    }

    // Popup do arquivo recortado. Duas linhas na mesma escala: o que esta gravado e, embaixo, o
    // que o arquivo manda exibir (o comeco listrado e o trecho escondido). Devolve 'obey',
    // 'all' ou null (cancelou).
    confirm_cut_choice(plan)
    {
        const box = this.cut_dialog;
        if (!box) return Promise.resolve('obey');
        const q = (selector) => this.shadowRoot.querySelector(selector);
        const seg = (s) => `${Number(s).toFixed(3).replace('.', ',')} s`;

        const hidden_ = Number(plan.hidden.seconds) || 0;
        const recordedLen   = Number(plan.hidden.recorded) || (Number(plan.duration) || 0) + hidden_;
        const shownLen   = Math.max(0, recordedLen - hidden_);
        const frames   = Number(plan.hidden.frames) || 0;
        // largura do trecho escondido na escala da linha; nunca tao fino que nao se veja
        const part = recordedLen > 0 ? Math.min(90, Math.max(2, hidden_ / recordedLen * 100)) : 2;

        q('#cut-text').textContent =
            `The file keeps ${seg(recordedLen)} of video, but says to start the display ${seg(hidden_)} after the start` +
            (frames > 0 ? ` (${frames} frames).` : '.') +
            ' This beginning was cut by whoever edited the video; it stays in the file because the following frames depend on it.';
        q('#cut-recorded-value').textContent = seg(recordedLen);
        q('#cut-shown-value').textContent    = seg(shownLen);
        q('#cut-hidden-value').textContent   = `hidden: ${seg(hidden_)}`;
        q('#cut-hidden-seg').style.width = `${part}%`;
        q('#cut-shown-seg').style.width  = `${100 - part}%`;
        q('#cut-note').textContent =
            `Obey: the output has ${seg(shownLen)} and starts where the file says. ` +
            `Ignore: the output has ${seg(recordedLen)} and also shows the hidden part.`;

        return new Promise((resolve) =>
        {
            const obey = q('#cut-obey'), allBtn = q('#cut-all'), cancel = q('#cut-cancel');
            const close = (reply) =>
            {
                obey.removeEventListener('click', on_obey);
                allBtn.removeEventListener('click', on_all);
                cancel.removeEventListener('click', on_cancel);
                box.removeEventListener('keydown', on_key);
                box.hidden = true;
                resolve(reply);
            };
            const on_obey = () => close('obey');
            const on_all     = () => close('all');
            const on_cancel = () => close(null);
            const on_key    = (e) => { if (e.key === 'Escape') close(null); };
            obey.addEventListener('click', on_obey);
            allBtn.addEventListener('click', on_all);
            cancel.addEventListener('click', on_cancel);
            box.addEventListener('keydown', on_key);
            box.hidden = false;
            obey.focus();
        });
    }

    // SAIDA mostra os dados do arquivo nas opcoes "em branco", para ver o que sera herdado.
    update_output_labels()
    {
        // Camera: o "em branco" segue o MODO escolhido na ENTRADA. Modo comprimido sai como
        // veio (sem reencode); modo cru nao existe em HLS, entao o padrao e H.264.
        if (this.is_camera())
        {
            const st = this.current_input_stream();
            this.out_codec.options[0].textContent = (st && st.codec)
                ? `(from the camera: ${this.codec_name(st.codec)}, no reencode)`
                : '(default: H.264)';
            this.out_fps.options[0].textContent     = '(from the camera)';
            this.out_bitrate.options[0].textContent = '(automatic)';
            this.out_resolution.options[0].textContent = '(player bar)';
            return;
        }

        const src  = this._plan ? (this._plan.source || {}) : null;
        const auto = this.protocol_select && this.protocol_select.value === 'auto';
        const codec_name = (c) => ({ h264: 'H.264', hevc: 'H.265', h265: 'H.265', vp9: 'VP9', av1: 'AV1' })[(c || '').toLowerCase()] || (c || '?');
        const fps = src ? parseFloat(src.fps) : 0;

        this.out_codec.options[0].textContent = !auto ? '(from the format)'
            : src ? `(from the file: ${codec_name(src.vcodec)})` : '(from the file)';
        // Resolucao em branco e SEMPRE a escada adaptativa (varias resolucoes), inclusive
        // no formato "do arquivo" -- ali o que vem do arquivo e o codec.
        this.out_resolution.options[0].textContent = '(adaptive)';
        // A resolucao do proprio arquivo entra na lista: e ela que da pista unica sem conversao.
        if (src && this._plan.width > 0)
        {
            const value = `${this._plan.width}x${this._plan.height}`;
            let own = [...this.out_resolution.options].find(o => o.value === value);
            if (!own)
            {
                own = document.createElement('option');
                own.value = value;
                this.out_resolution.add(own, this.out_resolution.options[1]);
            }
            own.textContent = `${value} (from the file)`;
        }
        this.out_fps.options[0].textContent = src && fps > 0
            ? `(from the file: ${Number(fps.toFixed(2))})` : '(from the input)';
        this.out_bitrate.options[0].textContent = src && src.vbitrate
            ? `(from the file: ${this.format_bitrate(src.vbitrate)})` : '(automatic)';
    }

    async on_webrtc_toggle()
    {
        const id = this.session_id();
        if (this._webrtc_active)
        {
            await this.webrtc_stop();
            return;
        }
        if (!id)
        {
            this.status_field.hidden = false;
            this.status_field.textContent = 'Choose a session (its file is the source).';
            return;
        }

        this._webrtc_active = true;
        if (this.webrtc_status_badge) { this.webrtc_status_badge.textContent = 'Connecting…'; this.webrtc_status_badge.className = 'badge'; }
        if (this.frag_start_btn) this.frag_start_btn.textContent = 'End Session';
        this.status_field.hidden = false;
        this.status_field.textContent = 'Opening the WebRTC connection to the server...';

        try
        {
            const mode = this.webrtc_rx_mode ? this.webrtc_rx_mode.value : 'server-source';
            const dc   = this.webrtc_datachannel ? this.webrtc_datachannel.value : 'enabled';
            const rec = this.shadowRoot.querySelector('#webrtc-record-mode')?.value || 'mp4';
            await this._init_webrtc_connection(id, mode, dc, rec);
            if (this.webrtc_status_badge) { this.webrtc_status_badge.textContent = 'Session Active'; this.webrtc_status_badge.className = 'badge concluida'; }
            this.update_output_note();
        }
        catch (err)
        {
            await this.webrtc_stop();
            if (this.webrtc_status_badge) { this.webrtc_status_badge.textContent = 'Error'; this.webrtc_status_badge.className = 'badge cancelada'; }
            this.status_field.textContent = 'Failed to start WebRTC: ' + err.message;
            this.update_output_note();
        }
    }

    // Uma conexao com o servidor (/api/realtime, fase 8 de docs/webrtc.html). O navegador oferece; o
    // servidor responde e manda a midia (arquivo, ao vivo, composicao) ou recebe a camera e grava.
    async _init_webrtc_connection(id, mode, dc_mode, rec)
    {
        const api = async (route, body) => {
            const o = { method: body === undefined ? 'GET' : 'POST', cache: 'no-store' };
            if (body !== undefined) o.body = body;
            const x = await fetch('/api/realtime/' + route, o);
            return { status: x.status, j: await x.json().catch(() => null) };
        };
        this._webrtc_api = api;
        let body;
        if (mode === 'server-source') body = `video=${encodeURIComponent(id)}`;
        else if (mode === 'server-live') body = `video=${encodeURIComponent(id)}&mode=live`;
        else if (mode === 'server-composition') body = `video=${encodeURIComponent(id)}&video2=${encodeURIComponent(id)}&mode=live`;
        else
        {
            const name = `${id}-camera-${Date.now()}`.replace(/[^A-Za-z0-9_-]/g, '_').slice(0, 63);
            body = `record=${name}` + (rec === 'hls-2s' ? '&format=hls&segment=2000' : rec === 'parts-2s' ? '&format=mp4&part=2000' : '&format=mp4');
            this._webrtc_recording = name;
        }
        // The signalling (session, offer, candidates, channel) is StreamPlayer's: one implementation
        // for every page (web/components/stream/stream-player.js).
        this._webrtc_mode = mode;
        this._webrtc_objects = 0;
        this._webrtc_subtitle = '';
        const player = new StreamPlayer();
        this._webrtc_player = player;
        player.addEventListener('object', (e) =>
        {
            this._webrtc_objects++;
            const o = e.detail.data;
            if (o && o.meta && o.type === 'subtitle') this._webrtc_subtitle = o.text || '';
        });
        const r = await player.realtimeSession(body, this.video, { send: mode === 'camera', channel: dc_mode === 'enabled' });
        const s = { j: r.session };
        this._webrtc_id = s.j.id;
        this._webrtc_session = s.j;
        this.pc = r.pc;
        this._localStream = r.local;
        this.video.autoplay = true;
        this.video.playsInline = true;
        const desc = { 'server-source': 'file without reencoding', 'server-live': 'live, ' + (s.j.encoder || 'encoder'), 'server-composition': 'composition ' + (s.j.width || '?') + 'x' + (s.j.height || '?'), 'camera': 'camera → recording ' + (this._webrtc_recording || '') };
        this.status_field.textContent = `WebRTC with the server: ${desc[mode]}.`;
        this._start_webrtc_stats_monitor();
    }

    // Metricas reais: as da conexao (getStats) e as do servidor (/api/realtime/state/<id>). Nada e
    // suposto: o que nao veio fica '—'. O ultimo retrato fica em this._webrtc_metricas (o teste de tela le).
    _start_webrtc_stats_monitor()
    {
        if (this._webrtc_stats_timer) clearInterval(this._webrtc_stats_timer);
        let before = null;
        const show = (v, f) => (v === null || v === undefined || Number.isNaN(v)) ? '—' : f(v);
        this._webrtc_stats_timer = setInterval(async () => {
            if (!this._webrtc_active || !this.pc) return;
            try
            {
                const stats = await this.pc.getStats();
                const m = { codec: null, width: null, height: null, fps: null, kbps: null, rttMs: null, lossPct: null, frames: null, packets: null, lost: null, direction: this._webrtc_mode === 'camera' ? 'sending' : 'reception' };
                const codecs = {};
                stats.forEach(r => { if (r.type === 'codec') codecs[r.id] = r; });
                let bytes = null, now = null;
                stats.forEach(r => {
                    const rtp = m.direction === 'sending' ? (r.type === 'outbound-rtp' && r.kind === 'video') : (r.type === 'inbound-rtp' && r.kind === 'video');
                    if (rtp)
                    {
                        const c = codecs[r.codecId];
                        m.codec = c ? c.mimeType.replace('video/', '') : null;
                        m.width = r.frameWidth ?? null; m.height = r.frameHeight ?? null;
                        m.fps = r.framesPerSecond ?? null;
                        m.frames = m.direction === 'sending' ? (r.framesSent ?? null) : (r.framesDecoded ?? null);
                        bytes = m.direction === 'sending' ? r.bytesSent : r.bytesReceived;
                        now = r.timestamp;
                        if (m.direction === 'reception')
                        {
                            m.packets = r.packetsReceived ?? null; m.lost = r.packetsLost ?? null;
                            if (m.packets !== null && m.lost !== null) m.lossPct = m.packets + m.lost > 0 ? 100 * m.lost / (m.packets + m.lost) : 0;
                        }
                    }
                    if (m.direction === 'sending' && r.type === 'remote-inbound-rtp' && r.kind === 'video')
                    {
                        if (r.roundTripTime !== undefined) m.rttMs = r.roundTripTime * 1000;
                        if (r.fractionLost !== undefined) m.lossPct = r.fractionLost * 100;
                    }
                    if (r.type === 'candidate-pair' && r.nominated && r.state === 'succeeded' && r.currentRoundTripTime !== undefined && m.rttMs === null)
                        m.rttMs = r.currentRoundTripTime * 1000;
                });
                if (bytes !== null && before && now > before.t) m.kbps = (bytes - before.b) * 8 / (now - before.t);   // timestamp em ms
                if (bytes !== null) before = { b: bytes, t: now };
                const srv = (await this._webrtc_api('state/' + this._webrtc_id)).j;
                m.server = srv || null;
                this._webrtc_metrics = m;
                const hud = this.shadowRoot.querySelector('#webrtc-metrics-text');
                if (hud) hud.textContent =
                    `${show(m.codec, x => x)} · ${m.width ? m.width + 'x' + m.height : '—'} · ${show(m.fps, x => x.toFixed(0) + ' qps')} · ` +
                    `${show(m.kbps, x => x.toFixed(0) + ' kbit/s')} · RTT ${show(m.rttMs, x => x.toFixed(1) + ' ms')} · loss ${show(m.lossPct, x => x.toFixed(1) + '%')}` +
                    (m.direction === 'sending' ? ' (sending)' : '');
                const st = this.shadowRoot.querySelector('#webrtc-server-text');
                if (st && srv)
                {
                    const v = srv.video || {}, g = srv.recording;
                    st.textContent = g
                        ? `Server: ${g.recorded ?? '—'} frames recorded (${g.format}${g.parts > 1 ? ', ' + g.parts + ' parts' : ''}), ${g.audioRecorded ?? 0} audio packets, ${g.keyframeRequests ?? 0} keyframe requests`
                        : `Server: ${v.frames ?? '—'} frames sent, ${v.keyframes ?? '—'} keys, ${v.keyframeRequests ?? 0} keyframe requests` +
                          (srv.audio ? `, ${srv.audio.sent} audio packets` : '') + (this._webrtc_objects ? `, ${this._webrtc_objects} objects over the channel` : '') +
                          (this._webrtc_subtitle ? ` · subtitle: ${this._webrtc_subtitle}` : '');
                }
            }
            catch (e) {}
        }, 1000);
    }

    async webrtc_stop()
    {
        this._webrtc_active = false;
        if (this._webrtc_stats_timer) { clearInterval(this._webrtc_stats_timer); this._webrtc_stats_timer = null; }
        if (this.video && this.video.srcObject)
        {
            try { this.video.srcObject.getTracks().forEach(t => t.stop()); } catch {}
            this.video.srcObject = null;
        }
        if (this._localStream)
        {
            try { this._localStream.getTracks().forEach(t => t.stop()); } catch {}
            this._localStream = null;
        }
        if (this.dc) { try { this.dc.close(); } catch {} this.dc = null; }
        if (this.pc) { try { this.pc.close(); } catch {} this.pc = null; }
        if (this._webrtc_id && this._webrtc_api) { try { await this._webrtc_api('close/' + this._webrtc_id, ''); } catch {} }
        this._webrtc_id = 0;
        if (this.webrtc_status_badge) { this.webrtc_status_badge.textContent = 'Ended'; this.webrtc_status_badge.className = 'badge'; }
        if (this.frag_start_btn) this.frag_start_btn.textContent = 'Start WebRTC';
        this.status_field.hidden = false;
        this.status_field.textContent = 'WebRTC session ended.' + (this._webrtc_recording ? ` Recording: ${this._webrtc_recording}.` : '');
        this._webrtc_recording = null;
        this.update_output_note();
    }

    set_uploading(value)
    {
        this._uploading = value;
        this.update_source_button();
    }
}
