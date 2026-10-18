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

//  video-player: entrada e saida (upload, plano, preparo).
//  Metodos do <video-player>, separados por assunto (RELEASE.html, item 2.3.2). Nao e uma classe
//  para instanciar: o video-player.js instala estes metodos no prototipo do VideoPlayer, e
//  'this' e o proprio player. O corpo e o mesmo de antes da divisao.

export class PlayerEntrada
{
    // ---- Entrada / Saida ----------------------------------------------------
    // A arvore da entrada vem inteira de /api/media/devices (device -> stream ->
    // resolucao -> fps). As opcoes NAO sao independentes: trocar o codec troca as
    // resolucoes possiveis, e trocar a resolucao troca os fps. Por isso cada combo
    // repopula o seguinte, em vez de listas fixas.

    async refresh_devices()
    {
        const session = this.session_id();
        const url = session ? `/api/media/devices/${encodeURIComponent(session)}` : '/api/media/devices';
        try
        {
            const data = await fetch(url, { cache: 'no-store' }).then(r => r.json());
            this._devices = data.devices || [];
            this._captureAvailable = data.captureAvailable !== false;
        }
        catch (error)
        {
            this._devices = [];
            this.in_note.textContent = 'Falha ao listar dispositivos: ' + error.message;
            return;
        }

        // "Arquivo" existe SEMPRE: o servidor so lista o arquivo depois do envio (source.mp4
        // da sessao); antes disso a opcao e local, e serve para liberar o botao de abrir.
        if (!this._devices.some(d => d.kind === 'file'))
            this._devices.unshift({ id: '', name: 'selecionar arquivo...', kind: 'file', streams: [] });

        const previous = this.in_device.value;
        this.in_device.innerHTML = '';

        this._devices.forEach((d, i) =>
        {
            const opt = document.createElement('option');
            opt.value = String(i);
            opt.textContent = (d.kind === 'file' ? 'Arquivo: ' : 'Camera: ') + d.name;
            this.in_device.appendChild(opt);
        });
        if (!this._devices.some(d => d.kind !== 'file'))
        {
            const opt = document.createElement('option');
            opt.value = '';
            opt.disabled = true;
            opt.textContent = this._captureAvailable ? 'Nenhuma camera encontrada' : 'Captura indisponivel neste sistema';
            this.in_device.appendChild(opt);
        }
        this.in_device.value = [...this.in_device.options].some(o => o.value === previous && !o.disabled) ? previous : '0';

        this.on_input_device_changed();
    }

    current_device()
    {
        const i = parseInt(this.in_device.value, 10);
        return (this._devices || [])[i] || null;
    }

    on_input_device_changed()
    {
        const dev = this.current_device();
        const streams = dev ? (dev.streams || []) : [];

        this.in_codec.innerHTML = '';
        streams.forEach((st, i) =>
        {
            const opt = document.createElement('option');
            opt.value = String(i);
            opt.textContent = st.label + (st.supported ? '' : ' (nao suportado)');
            opt.disabled = !st.supported;
            this.in_codec.appendChild(opt);
        });

        const first = streams.findIndex(st => st.supported);
        if (first >= 0) this.in_codec.value = String(first);

        // Arquivo nao tem escolha: resolucao/fps/codec sao os do proprio video.
        // Camera tambem nao: o formato de captura fica com o servidor; o que o usuario
        // escolhe e' a SAIDA (codec/fps/bitrate) e a resolucao na barra do player.
        const is_file = dev && dev.kind === 'file';
        this.in_codec.disabled = is_file || streams.length <= 1;
        const file_name = this._file_name ? ` Selecionado: ${this._file_name}.` : '';
        this.in_note.textContent = !dev ? ''
            : is_file ? 'Arquivo: clique no botao ao lado da fonte para abrir. Resolucao, FPS e codec vem do proprio video.' + file_name
                      : 'Camera: formato de captura definido pelo servidor. A resolucao de SAIDA fica na barra do player.';
        this.update_source_button();

        this.populate_input_resolutions();
    }

    current_input_stream()
    {
        const dev = this.current_device();
        if (!dev) return null;
        const i = parseInt(this.in_codec.value, 10);
        return (dev.streams || [])[i] || null;
    }

    populate_input_resolutions()
    {
        const st = this.current_input_stream();
        const list = st ? (st.resolutions || []) : [];
        this.in_resolution.innerHTML = '';
        list.forEach((r, i) =>
        {
            const opt = document.createElement('option');
            opt.value = String(i);
            opt.textContent = `${r.width}x${r.height}`;
            this.in_resolution.appendChild(opt);
        });
        const dev = this.current_device();
        this.in_resolution.disabled = (dev && dev.kind === 'file') || list.length <= 1;
        this.populate_input_fps();
    }

    populate_input_fps()
    {
        const st = this.current_input_stream();
        const i  = parseInt(this.in_resolution.value, 10);
        const res = st ? (st.resolutions || [])[i] : null;
        const list = res ? (res.fps || []) : [];

        this.in_fps.innerHTML = '';
        list.forEach((f) =>
        {
            const opt = document.createElement('option');
            opt.value = String(f);
            opt.textContent = Number(f).toFixed(Number(f) % 1 ? 2 : 0);
            this.in_fps.appendChild(opt);
        });
        const dev = this.current_device();
        this.in_fps.disabled = (dev && dev.kind === 'file') || list.length <= 1;
        if (this.is_camera()) this.populate_live_resolutions();   // barra do player = resolucao de saida
        this.update_output_note();
    }

    // Reflete a politica de bypass: nada escolhido = sem conversao.
    update_output_note()
    {
        if (!this.out_note) return;
        this.update_output_labels();
        const nada = !this.out_codec.value && !this.out_resolution.value &&
                     !this.out_fps.value && !this.out_bitrate.value;
        const auto = this.protocol_select && this.protocol_select.value === 'auto';
        const hevc = this._plan && /^(hevc|h265)$/i.test((this._plan.source || {}).vcodec || '');
        // Camera: ao vivo em HLS, pista unica, resolucao pela barra do player. Sobra para a
        // SAIDA o que faz sentido em tempo real: codec, FPS e bitrate.
        if (this.is_camera())
        {
            this.out_resolution.disabled = true;
            this.out_codec.disabled = false; this.out_fps.disabled = false; this.out_bitrate.disabled = false;
            if (this.protocol_select) this.protocol_select.disabled = true;
            if (this.frag_start_btn) this.frag_start_btn.textContent = this._live_on ? 'Parar' : 'Transmitir';

            const st = this.current_input_stream();
            const encoded = !!(st && st.codec);

            // Modo COMPRIMIDO: o codec de saida e' o da camera e ponto -- trocar obrigaria a
            // decodificar e recodificar justamente o que ja vem pronto. Modo CRU e' o unico
            // que precisa de escolha (o cru nao existe em HLS).
            this.out_codec.disabled = encoded;
            if (encoded) this.out_codec.value = '';

            const mexeu = !!this.out_fps.value || !!this.out_bitrate.value;
            const escala = !!this.resolution_select.value &&
                           this.resolution_select.value !== this.input_resolution_value();
            this.out_note.textContent = !encoded
                ? `Modo cru da camera (${(st && st.label) || '?'}): sera codificado em ${this.out_codec.value ? this.out_codec.options[this.out_codec.selectedIndex].textContent : 'H.264'}. HLS em memoria, nada e gravado.`
                : mexeu || escala
                    ? `Conversao ativa (${escala ? 'resolucao menor que a da camera' : 'FPS/bitrate alterados'}): o gateway decodifica e recodifica em ${this.codec_name(st.codec)}.`
                    : `Modo comprimido (${this.codec_name(st.codec)}): o bitstream da camera vai direto, sem passar pelo gateway.`;
            if (this.frag_hint)
                this.frag_hint.textContent = this._live_on
                    ? 'Transmitindo. "Parar" encerra e libera a memoria.'
                    : `Pronto para transmitir em ${this.resolution_select.value || '...'}.`;
            return;
        }
        if (this.protocol_select) this.protocol_select.disabled = false;

        // Arquivo unico: nao ha escada nem segmentos; resolucao/FPS/bitrate nao se aplicam
        // (o servidor transcodifica o video inteiro no codec escolhido, ou so remuxa).
        const to_file = this.protocol_select && this.protocol_select.value === 'file';
        [this.out_resolution, this.out_fps, this.out_bitrate].forEach(el => { el.disabled = to_file; });
        if (this.frag_start_btn) this.frag_start_btn.textContent = to_file ? 'Converter' : 'Fragmentar';

        const one_track = !!this.out_resolution.value;
        if (to_file)
            this.out_note.textContent = this.out_codec.value
                ? `Arquivo unico no codec ${this.out_codec.options[this.out_codec.selectedIndex].textContent}: o video inteiro e reencodado, sem HLS/DASH.`
                : 'Arquivo unico no codec do proprio arquivo: so remuxa, sem reencode.';
        else if (auto)
            this.out_note.textContent = hevc
                ? 'Do arquivo: H.265 nao tem saida HLS (so avc1); sera convertido para H.264.'
                : one_track
                    ? 'Resolucao fixa = pista unica. Igual a do arquivo e sem outras mudancas: sem conversao (bypass), o caminho mais rapido.'
                    : 'Do arquivo: mantem o codec do arquivo (sem conversao de codec) e gera a escada de resolucoes.';
        else
            this.out_note.textContent = nada
                ? 'Formato fixo: escada adaptativa de resolucoes no codec do formato.'
                : 'Conversao ativa. Campos em branco herdam a entrada.';
        if (this.frag_hint)
            this.frag_hint.textContent = !this._plan ? 'Selecione um arquivo na ENTRADA.'
                : `Pronto: ${this._file_name || 'arquivo'} (${to_file ? 'arquivo unico' : this.effective_protocol().startsWith('dash') ? 'DASH' : 'HLS'}).`;
    }

    // Grava Entrada/Saida na sessao. A fragmentacao le dali -- assim a escolha sobrevive
    // a um reload da pagina e fica registrada no session.json junto do resultado.
    async save_io_config()
    {
        const id = this.session_id();
        if (!id) return;

        const dev = this.current_device();
        const st  = this.current_input_stream();
        const ri  = parseInt(this.in_resolution.value, 10);
        const res = st ? (st.resolutions || [])[ri] : null;

        // Na camera a resolucao de saida vem da barra do player; no arquivo, da SAIDA.
        const wh = ((this.is_camera() ? this.resolution_select.value : this.out_resolution.value) || '').split('x');

        const body = {
            input: {
                kind:   dev ? dev.kind : 'file',
                device: dev ? dev.id : '',
                // Comprimido: o slug do codec. Cru: o pixfmt (o servidor abre a camera
                // exatamente nesse modo, e e' o que decide reencodar ou nao).
                codec:  st ? (st.codec || st.pixfmt || st.label) : '',
                width:  res ? res.width : 0,
                height: res ? res.height : 0,
                fps:    parseFloat(this.in_fps.value || '0') || 0
            },
            output: {
                protocol: this.protocol_select ? this.protocol_select.value : '',
                codec:    this.out_codec.value || '',
                width:    wh.length === 2 ? parseInt(wh[0], 10) : 0,
                height:   wh.length === 2 ? parseInt(wh[1], 10) : 0,
                fps:      parseFloat(this.out_fps.value || '0') || 0,
                bitrate:  parseInt(this.out_bitrate.value || '0', 10) || 0
            },
            // video recortado sem recodificar: recode | smart | copy; vazio = o do servidor
            cutFiles: this.out_cut ? this.out_cut.value : ''
        };

        try
        {
            await fetch(`/api/session/config/${encodeURIComponent(id)}`,
            {
                method: 'POST',
                headers: { 'Content-Type': 'application/json' },
                body: JSON.stringify(body)
            });
        }
        catch (error) { /* a fragmentacao ainda funciona com os defaults */ }
    }
}
