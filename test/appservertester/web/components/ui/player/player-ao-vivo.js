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

export class PlayerAoVivo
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
            opt.textContent = `${h}p (${value})` + (h === ch ? ' — da camera' : '');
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
        this.status_field.textContent = 'Abrindo a camera...';
        try
        {
            await this.save_io_config();   // a resolucao de saida vai junto (barra do player)
            const data = await fetch(`/api/live/start/${encodeURIComponent(id)}`, { cache: 'no-store' })
                               .then(r => r.json());
            if (!data.ok) throw new Error(data.error || 'falha ao iniciar');

            this._live_on = true;
            this.frag_start_btn.textContent = 'Parar';
            this.live_watch(id);

            // So entra no player quando o PRIMEIRO segmento existir: com a playlist ainda
            // vazia o hls.js consome as tentativas dele e desiste antes de a camera render.
            this.status_field.textContent = 'Camera aberta. Aguardando o primeiro segmento...';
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
            this.status_field.textContent = 'Falha ao transmitir: ' + error.message;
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
        if (this.frag_start_btn) this.frag_start_btn.textContent = 'Transmitir';
        try { await fetch(`/api/live/stop/${encodeURIComponent(id)}`, { cache: 'no-store' }); } catch {}
        this.status_field.textContent = 'Transmissao encerrada.';
    }

    // Playlist ao vivo: janela deslizante, entao o player tem de seguir a borda
    // (liveDurationInfinity) em vez de tratar como VOD com duracao fixa.
    open_live(playlist)
    {
        if (this.hls) { this.hls.destroy(); this.hls = null; }
        if (!window.Hls?.isSupported())
        {
            this.status_field.textContent = 'Ao vivo precisa do hls.js (coloque web/lib/hls.min.js).';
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
                if (s.error) { this.status_field.textContent = 'Falha na transmissao: ' + s.error; await this.live_stop(); return; }
                if (!s.live)  { await this.live_stop(); return; }
                this.status_field.textContent =
                    `Ao vivo: ${s.width}x${s.height} @ ${s.fps} fps — ${s.segments} segmentos na janela` +
                    (s.encoder ? ` — ${s.encoder}` : '');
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
        // Camera: o botao liga/desliga a transmissao ao vivo (nao ha arquivo a preparar).
        if (this.is_camera()) { await this.on_live_toggle(); return; }

        const plan = this._plan;
        if (!plan || !this.session_id()) return;

        // Arquivo recortado sem recodificar: guarda mais video do que exibe. A pessoa escolhe
        // o que vai para a saida; a escolha fica no campo "Arquivo cortado" e e gravada na sessao.
        if (plan.hidden && Number(plan.hidden.seconds) > 0)
        {
            const escolha = await this.confirm_cut_choice(plan);
            if (!escolha) return;                                   // cancelou: nada e iniciado
            if (escolha === 'all') this.out_cut.value = 'showall';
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
        this.status_field.textContent = 'Iniciando a fragmentacao...';
        this.start_fragmentation(plan);
    }

    // Popup do arquivo recortado. Duas linhas na mesma escala: o que esta gravado e, embaixo, o
    // que o arquivo manda exibir (o comeco listrado e o trecho escondido). Devolve 'obey',
    // 'all' ou null (cancelou).
    confirm_cut_choice(plan)
    {
        const caixa = this.cut_dialog;
        if (!caixa) return Promise.resolve('obey');
        const q = (seletor) => this.shadowRoot.querySelector(seletor);
        const seg = (s) => `${Number(s).toFixed(3).replace('.', ',')} s`;

        const escondido = Number(plan.hidden.seconds) || 0;
        const gravado   = Number(plan.hidden.recorded) || (Number(plan.duration) || 0) + escondido;
        const exibido   = Math.max(0, gravado - escondido);
        const quadros   = Number(plan.hidden.frames) || 0;
        // largura do trecho escondido na escala da linha; nunca tao fino que nao se veja
        const parte = gravado > 0 ? Math.min(90, Math.max(2, escondido / gravado * 100)) : 2;

        q('#cut-text').textContent =
            `O arquivo guarda ${seg(gravado)} de vídeo, mas manda começar a exibição ${seg(escondido)} depois do início` +
            (quadros > 0 ? ` (${quadros} quadros).` : '.') +
            ' Esse começo foi cortado por quem editou o vídeo; ele continua no arquivo porque os quadros seguintes dependem dele.';
        q('#cut-recorded-value').textContent = seg(gravado);
        q('#cut-shown-value').textContent    = seg(exibido);
        q('#cut-hidden-value').textContent   = `escondido: ${seg(escondido)}`;
        q('#cut-hidden-seg').style.width = `${parte}%`;
        q('#cut-shown-seg').style.width  = `${100 - parte}%`;
        q('#cut-note').textContent =
            `Obedecer: a saída tem ${seg(exibido)} e começa onde o arquivo manda. ` +
            `Ignorar: a saída tem ${seg(gravado)} e mostra também o trecho escondido.`;

        return new Promise((resolve) =>
        {
            const obedecer = q('#cut-obey'), tudo = q('#cut-all'), cancelar = q('#cut-cancel');
            const fecha = (resposta) =>
            {
                obedecer.removeEventListener('click', ao_obedecer);
                tudo.removeEventListener('click', ao_tudo);
                cancelar.removeEventListener('click', ao_cancelar);
                caixa.removeEventListener('keydown', ao_tecla);
                caixa.hidden = true;
                resolve(resposta);
            };
            const ao_obedecer = () => fecha('obey');
            const ao_tudo     = () => fecha('all');
            const ao_cancelar = () => fecha(null);
            const ao_tecla    = (e) => { if (e.key === 'Escape') fecha(null); };
            obedecer.addEventListener('click', ao_obedecer);
            tudo.addEventListener('click', ao_tudo);
            cancelar.addEventListener('click', ao_cancelar);
            caixa.addEventListener('keydown', ao_tecla);
            caixa.hidden = false;
            obedecer.focus();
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
                ? `(da camera: ${this.codec_name(st.codec)}, sem reencode)`
                : '(padrao: H.264)';
            this.out_fps.options[0].textContent     = '(da camera)';
            this.out_bitrate.options[0].textContent = '(automatico)';
            this.out_resolution.options[0].textContent = '(barra do player)';
            return;
        }

        const src  = this._plan ? (this._plan.source || {}) : null;
        const auto = this.protocol_select && this.protocol_select.value === 'auto';
        const codec_name = (c) => ({ h264: 'H.264', hevc: 'H.265', h265: 'H.265', vp9: 'VP9', av1: 'AV1' })[(c || '').toLowerCase()] || (c || '?');
        const fps = src ? parseFloat(src.fps) : 0;

        this.out_codec.options[0].textContent = !auto ? '(do formato)'
            : src ? `(do arquivo: ${codec_name(src.vcodec)})` : '(do arquivo)';
        // Resolucao em branco e SEMPRE a escada adaptativa (varias resolucoes), inclusive
        // no formato "do arquivo" -- ali o que vem do arquivo e o codec.
        this.out_resolution.options[0].textContent = '(adaptativa)';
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
            own.textContent = `${value} (do arquivo)`;
        }
        this.out_fps.options[0].textContent = src && fps > 0
            ? `(do arquivo: ${Number(fps.toFixed(2))})` : '(da entrada)';
        this.out_bitrate.options[0].textContent = src && src.vbitrate
            ? `(do arquivo: ${this.format_bitrate(src.vbitrate)})` : '(automatico)';
    }

    set_uploading(value)
    {
        this._uploading = value;
        this.update_source_button();
    }
}
