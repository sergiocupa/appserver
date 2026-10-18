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

//  video-player: biblioteca: videos ja preparados.
//  Metodos do <video-player>, separados por assunto (RELEASE.html, item 2.3.2). Nao e uma classe
//  para instanciar: o video-player.js instala estes metodos no prototipo do VideoPlayer, e
//  'this' e o proprio player. O corpo e o mesmo de antes da divisao.

export class PlayerBiblioteca
{
    // ---- biblioteca: videos ja preparados -----------------------------------

    media_title(item)
    {
        const m = item && item.media;
        return m ? (m.title || m.fileName || '') : '';
    }

    // Formatos prontos de um video: o que a sessao registrou em "formats". O mesmo video pode
    // ter HLS e DASH sobre os MESMOS segmentos (fMP4/CMAF), alem do DASH em VP9 ou AV1.
    // Sessao antiga, sem a lista: so o ultimo formato preparado.
    library_formats(item)
    {
        const ROTULOS = { 'hls': ['HLS', 'hls'], 'dash': ['DASH', 'dash'], 'dash-vp9': ['DASH VP9', 'dash'],
                          'dash-av1': ['DASH AV1', 'dash'], 'mp4': ['MP4', 'mp4'] };
        const f = (item && item.formats && Object.keys(item.formats).length) ? item.formats
                : (item && item.playlist ? { [item.protocol || 'hls']: item.playlist } : {});
        return Object.keys(ROTULOS).filter(k => f[k])
                     .map(k => ({ key: k, label: ROTULOS[k][0], protocol: ROTULOS[k][1], url: f[k] }));
    }

    render_library(list)
    {
        if (!this.library_list) return;
        const prontos = (list || []).filter(i => i.state === 'done' && i.playlist);
        prontos.sort((a, b) => (b.updated || '').localeCompare(a.updated || ''));
        this.library_list.replaceChildren();
        if (this.library_empty) this.library_empty.hidden = prontos.length > 0;

        for (const item of prontos)
        {
            const m = item.media || {};
            const li = document.createElement('li');
            li.className = 'library-item' + (item.id === this._library_playing ? ' is-current' : '');
            li.dataset.sessionId = item.id;

            const info = document.createElement('div');
            info.className = 'library-info';
            const titulo = document.createElement('div');
            titulo.className = 'library-title';
            titulo.textContent = this.media_title(item) || item.id;
            titulo.title = `${titulo.textContent}\npasta: ${item.id} (hash por ${m.hashFrom === 'metadata' ? 'metadados' : 'conteúdo'})`;
            const sub = document.createElement('div');
            sub.className = 'library-sub';
            const partes = [];
            if (m.author) partes.push(m.author);
            if (Number(m.duration) > 0) partes.push(this.format_time(Number(m.duration)));
            if (Number(m.height) > 0) partes.push(`${m.height}p`);
            if (m.date) partes.push(m.date);
            sub.textContent = partes.join(' · ');
            info.append(titulo, sub);

            // Um botao por formato pronto: o mesmo video abre em HLS ou em DASH.
            const acoes = document.createElement('div');
            acoes.className = 'library-actions';
            for (const fmt of this.library_formats(item))
            {
                const btn = document.createElement('button');
                const atual = item.id === this._library_playing && fmt.key === this._library_format;
                btn.className = 'btn' + (atual ? ' is-current' : '');
                btn.type = 'button';
                btn.disabled = this._session_deleting === item.id;
                btn.textContent = fmt.label;
                btn.title = `Assistir em ${fmt.label}`;
                btn.addEventListener('click', () => this.play_from_library(item, fmt));
                acoes.append(btn);
            }

            const excluir = document.createElement('button');
            excluir.className = 'btn library-delete';
            excluir.type = 'button';
            excluir.textContent = this._session_deleting === item.id ? 'Excluindo…' : 'Excluir';
            excluir.disabled = !!this._session_deleting;
            excluir.title = 'Excluir o vídeo e todos os arquivos da pasta';
            excluir.setAttribute('aria-label', `Excluir vídeo ${titulo.textContent}`);
            excluir.addEventListener('click', () => this.on_session_delete(item.id, excluir));
            acoes.append(excluir);

            li.append(info, acoes);
            this.library_list.append(li);
        }
    }

    // Abre um video ja preparado sem fragmentar de novo: o manifesto gravado na sessao.
    // As pistas (troca de resolucao) vem do proprio manifesto, como no fim da fragmentacao.
    play_from_library(item, fmt)
    {
        fmt = fmt || this.library_formats(item)[0];
        if (!fmt) return;
        if (this.session_select && this.session_select.value !== item.id)
        {
            this.session_select.value = item.id;
            this.on_session_changed();
        }
        this.reset_for_new_session();
        this._library_playing = item.id;
        this._library_format  = fmt.key;
        this.render_library(this._sessions);
        const titulo = this.media_title(item) || item.id;
        this.status_field.hidden = false;
        this.video.pause();
        try { this.video.currentTime = 0; } catch {}

        if (fmt.protocol === 'mp4')
        {
            if (this.hls) { this.hls.destroy(); this.hls = null; }
            if (this._dash) { try { this._dash.destroy(); } catch {} this._dash = null; this._dashActive = false; }
            this.video.src = `${fmt.url}?v=${Date.now()}`;
            this.video.play().catch(() => {});
            this.status_field.textContent = `Reproduzindo "${titulo}" (MP4).`;
            return;
        }

        this._allReady = true;
        const pistas = (lista) =>
        {
            const tracks = lista.map(l => ({ name: `${l.height}p`, width: l.width, height: l.height, ready: true }))
                                .sort((a, b) => b.height - a.height);
            this.manifest = { protocol: fmt.protocol, playlist: fmt.url, tracks };
            this.populate_resolutions(tracks);
        };

        if (fmt.protocol === 'dash')
        {
            if (!this.open_dash(fmt.url, 0)) return;
            this._dash.on(window.dashjs.MediaPlayer.events.STREAM_INITIALIZED, () =>
                pistas(this._dash.getBitrateInfoListFor('video') || []));
        }
        else
        {
            if (!this.open_hls(fmt.url, 0)) return;
            if (this.hls) this.hls.on(window.Hls.Events.MANIFEST_PARSED, (_e, data) => pistas(data.levels || []));
        }
        // Quem clicou em assistir QUER tocar, mesmo antes do primeiro quadro. Sem isto a primeira
        // carga ficava de fora de tudo o que depende da intencao: nem aviso de carregamento,
        // nem espera de buffer, nem o rebaixamento de qualidade em rede lenta (medido: pagina
        // recem-aberta, 20 s de tela parada sem aviso nenhum).
        this._quer_tocar = true;
        this.aviso_de_abertura();
        this.status_field.textContent = `Reproduzindo "${titulo}" (${fmt.label}).`;
    }

    // Recarrega a lista SO depois que o job realmente encerrou no servidor.
    async refresh_sessions_settled(id)
    {
        for (let i = 0; i < 20 && id; i++)
        {
            try
            {
                const response = await fetch(`/api/session/get/${encodeURIComponent(id)}`, { cache: 'no-store' });
                const data = await response.json();
                if (data.running === false || data.running === 'false') break;
            }
            catch { break; }
            await new Promise(done => setTimeout(done, 400));
        }
        return this.refresh_sessions();
    }

    current_session()
    {
        const id = this.session_id();
        return (this._sessions || []).find(i => i.id === id) || null;
    }

    set_session_info(text, state)
    {
        if (!this.session_info) return;
        this.session_info.innerHTML = '';
        this.session_info.append(text);
        if (state)
        {
            const chip = document.createElement('span');
            chip.className = `session-state state-${state}`;
            chip.textContent = state;
            this.session_info.appendChild(chip);
        }
    }

    on_session_changed()
    {
        const item = this.current_session();
        const has  = !!this.session_id();

        // Sem sessao nao ha onde gravar: o envio de video fica bloqueado.
        this.update_source_button();
        this.session_delete_btn.disabled = !has || !!this._session_deleting;

        if (!item)
        {
            this.set_session_info(has ? 'Sessao selecionada.' : 'Nenhuma sessao. Crie uma para comecar.');
            return;
        }

        const running = item.running === true || item.running === 'true';
        this.session_cancel_btn.hidden = !running;
        const created = item.created ? ` - criada em ${item.created}` : '';
        this.set_session_info(`${item.id}${created}`, item.state || 'idle');
        if (this._devices_for !== item.id) { this._devices_for = item.id; this.refresh_devices(); }
        // So ao TROCAR de sessao: esta funcao tambem roda a cada atualizacao da lista, e repor
        // os campos ai apagaria o que a pessoa acabou de escolher.
        if (this._io_for !== item.id) { this._io_for = item.id; this.restore_io_config(item.id); }
    }

    // Poe nos campos da SAIDA o que a sessao tem gravado. Sem isto a tela abria sempre em
    // branco: a escolha estava no session.json e valia na preparacao, mas nao aparecia.
    async restore_io_config(id)
    {
        try
        {
            const response = await fetch(`/api/session/get/${encodeURIComponent(id)}`, { cache: 'no-store' });
            if (!response.ok) return;
            const sessao = await response.json();
            if (this.session_id() !== id) return;   // trocou de sessao enquanto a resposta vinha

            const saida = sessao.output || {};
            // so muda o campo se o valor gravado e uma das opcoes dele
            const poe = (campo, valor) =>
            {
                if (!campo) return;
                const alvo = valor === undefined || valor === null ? '' : String(valor);
                if ([...campo.options].some(opcao => opcao.value === alvo)) campo.value = alvo;
            };
            const largura = Number(saida.width) || 0, altura = Number(saida.height) || 0;
            poe(this.out_codec,      saida.codec || '');
            poe(this.out_resolution, largura > 0 && altura > 0 ? `${largura}x${altura}` : '');
            poe(this.out_fps,        Number(saida.fps) > 0 ? String(Number(saida.fps)) : '');
            poe(this.out_bitrate,    Number(saida.bitrate) > 0 ? String(Number(saida.bitrate)) : '');
            poe(this.out_cut,        sessao.cutFiles || '');
            this.update_output_note();
        }
        catch (error) { /* os campos ficam como estao */ }
    }

    async on_session_new()
    {
        const name = this.session_name_field ? this.session_name_field.value.trim() : '';

        this.session_new_btn.disabled = true;
        try
        {
            const response = await fetch('/api/session/create',
            {
                method: 'POST',
                headers: { 'Content-Type': 'application/json' },
                body: JSON.stringify({ name: name })
            });
            const data = await response.json();
            if (!data.id) throw new Error(data.error || 'resposta sem id');
            if (this.session_name_field) this.session_name_field.value = '';
            await this.refresh_sessions(data.id);
            this.reset_for_new_session();
        }
        catch (error)
        {
            this.set_session_info('Falha ao criar sessao: ' + error.message);
        }
        finally
        {
            this.session_new_btn.disabled = false;
        }
    }

    async on_session_delete(id = this.session_id(), botao = this.session_delete_btn)
    {
        if (!id || this._session_deleting) return;

        // O id vem da LINHA clicada, sem trocar a sessao selecionada. A confirmacao vale
        // so para o mesmo botao: armar uma linha nao autoriza excluir outra sessao.
        if (this._delete_armed !== id || this._delete_button !== botao)
        {
            if (this._delete_button)
            {
                this._delete_button.textContent = 'Excluir';
                this._delete_button.classList.remove('is-armed');
                if (this._delete_label) this._delete_button.setAttribute('aria-label', this._delete_label);
            }
            clearTimeout(this._delete_timer);
            this._delete_armed = id;
            this._delete_button = botao;
            const rotulo = botao.getAttribute('aria-label');
            this._delete_label = rotulo;
            if (rotulo) botao.setAttribute('aria-label', `Confirmar exclusão: ${rotulo}`);
            botao.textContent = 'Confirmar?';
            botao.classList.add('is-armed');
            this._delete_timer = setTimeout(() =>
            {
                this._delete_armed = null;
                this._delete_button = null;
                botao.textContent = 'Excluir';
                botao.classList.remove('is-armed');
                if (rotulo) botao.setAttribute('aria-label', rotulo);
                this._delete_label = null;
            }, 4000);
            return;
        }

        clearTimeout(this._delete_timer);
        this._delete_armed = null;
        this._delete_button = null;
        if (this._delete_label) botao.setAttribute('aria-label', this._delete_label);
        this._delete_label = null;
        botao.classList.remove('is-armed');
        this._session_deleting = id;
        this.session_delete_btn.disabled = true;
        this.render_library(this._sessions);
        try
        {
            // Solta a midia ANTES de apagar os segmentos e impede a recuperacao de
            // buscar arquivos ja removidos. Excluir outra linha preserva o que toca.
            const em_reproducao = this._library_playing || this.session_id();
            if (em_reproducao === id)
            {
                this._quer_tocar = false;
                this._retomar_ate = 0;
                this.reset_for_new_session();
                this.video.pause();
                if (this.hls) { this.hls.destroy(); this.hls = null; }
                if (this._dash) { try { this._dash.destroy(); } catch {} this._dash = null; }
                this.video.removeAttribute('src');
                this.video.load();
                if (this.object_url) { URL.revokeObjectURL(this.object_url); this.object_url = null; }
                this._library_playing = null;
                this._library_format = null;
            }
            const response = await fetch(`/api/session/delete/${encodeURIComponent(id)}`,
                                         { method: 'POST', cache: 'no-store' });
            const data = await response.json();
            if (!response.ok || !data.ok) throw new Error(data.error || 'falha ao remover');
            await this.refresh_sessions();
        }
        catch (error)
        {
            this.set_session_info('Falha ao excluir: ' + error.message);
        }
        finally
        {
            this._session_deleting = null;
            this.session_delete_btn.disabled = !this.session_id();
            this.session_delete_btn.textContent = 'Excluir';
            this.render_library(this._sessions);
        }
    }

    async on_session_cancel()
    {
        const id = this.session_id();
        if (!id) return;

        this.session_cancel_btn.disabled = true;
        this.status_field.hidden = false;
        this.status_field.textContent = 'Cancelando... (a saida nao sera publicada)';
        try
        {
            await fetch(`/api/session/cancel/${encodeURIComponent(id)}`, { cache: 'no-store' });
        }
        catch (error)
        {
            this.status_field.textContent = 'Falha ao cancelar: ' + error.message;
        }
        finally
        {
            this.session_cancel_btn.disabled = false;
        }
    }

    // Zera o que pertence a sessao anterior. Sem isto, trocar de sessao deixava na tela o
    // plano de pistas, o progresso e o player da sessao antiga.
    reset_for_new_session()
    {
        clearTimeout(this._rec_timer);
        this._tentativas = 0;
        this._pos_retomar = 0; this._kbps_retomar = 0;
        clearTimeout(this._dash_adia);
        this._fonte = null;
        this._esperando = false;
        if (this.buffering_box) { this.buffering_box.classList.remove('is-failed'); }
        this.buffering_esconder();
        if (this._live_on) this.live_stop();   // a transmissao pertence a sessao que saiu
        if (this.event_source) { this.event_source.close(); this.event_source = null; }
        this.manifest      = null;
        this._plan         = null;
        this._file_name    = null;
        this._allReady     = false;
        this._hlsMaster    = false;
        this._dashActive   = false;
        this.status_field.hidden = true;
        this.status_field.textContent = '';
        if (this.frag_time)     this.frag_time.hidden = true;
        this.frag_head_parar();
        if (this.frag_head)     this.frag_head.hidden = true;
        if (this.progress_wrap) this.progress_wrap.hidden = true;
        if (this.track_progress) this.track_progress.innerHTML = '';
        if (this.convert_link)  this.convert_link.hidden = true;
        if (this.session_cancel_btn) this.session_cancel_btn.hidden = true;
        if (this.resolution_select)
        {
            this.resolution_select.innerHTML = '<option value="">Envie um video...</option>';
            this.resolution_select.disabled = true;
        }
        this.update_output_note();
        this.update_source_button();
    }

    async on_file_selected()
    {
        const file = this.file_input.files?.[0];
        if (!file) return;
        this._file_name = file.name;
        this.on_input_device_changed();   // mostra o nome do arquivo na nota da entrada

        // Preview imediato do VIDEO SELECIONADO (nao a fonte de teste fixa). Quando a
        // fragmentacao terminar, open_hls troca para o HLS adaptativo.
        if (this.object_url) URL.revokeObjectURL(this.object_url);
        this.object_url = URL.createObjectURL(file);
        this.video.src = this.object_url;
        this.video.load();

        const folder = this.session_id();
        if (!folder)
        {
            this.status_field.hidden = false;
            this.status_field.textContent = 'Crie ou selecione uma sessao antes de enviar o video.';
            return;
        }

        this.status_field.hidden = false;
        this.status_field.textContent = 'Enviando o arquivo e lendo os metadados...';
        this._plan = null;   // plano do arquivo anterior nao vale mais
        this.set_uploading(true);
        await this.save_io_config();   // a fragmentacao le a config da sessao

        // Passo 1: upload + probe. Retorna o plano de pistas (sem fragmentar).
        try
        {
            const response = await fetch('/api/video/prepare',
            {
                method: 'POST',
                headers: { 'Content-Type': 'application/octet-stream', 'X-Hls-Folder': folder,
                           'X-File-Name': encodeURIComponent(file.name) },
                body: file
            });
            const text = await response.text();
            // O servidor sempre responde 200; erros vem como texto puro (nao-JSON).
            const trimmed = text.trimStart();
            if (!trimmed.startsWith('{')) throw new Error(text || `HTTP ${response.status}`);
            const plan = JSON.parse(trimmed);

            // Para aqui: selecionar o arquivo NAO fragmenta. O plano fica guardado e o
            // botao Fragmentar dispara o passo 2 com a SAIDA que estiver escolhida entao.
            this._plan = plan;
            // A sessao passou a morar na pasta do hash do video (ou se juntou a do mesmo video,
            // ja preparado antes): a lista e a selecao seguem o id definitivo.
            if (plan.folder && plan.folder !== folder) await this.refresh_sessions(plan.folder);
            this.stats_dismissed = false;
            if (this.convert_link) this.convert_link.hidden = true;
            this.update_stats(plan);

            // SAIDA volta para "do arquivo" com os dados do arquivo recem-lido.
            if (this.protocol_select) this.protocol_select.value = 'auto';
            [this.out_codec, this.out_resolution, this.out_fps, this.out_bitrate].forEach(el => el.value = '');

            // ENTRADA: o servidor agora lista o arquivo da sessao com codec/resolucao/fps
            // lidos do proprio MP4; os campos mostram esses dados, desativados.
            await this.refresh_devices();
            this.set_uploading(false);
            this.update_output_note();
            this.status_field.textContent = 'Arquivo enviado e metadados lidos. Ajuste a SAIDA, se quiser, e clique em Fragmentar.';
        }
        catch (error)
        {
            this.status_field.textContent = `Falha ao preparar HLS: ${error.message}`;
            this.set_uploading(false);
            console.error(error);
        }
    }

    start_fragmentation(plan)
    {
        if (this.event_source) this.event_source.close();
        this.reset_track_progress(plan.tracks ? plan.tracks.length : 0);   // checklist montado pelos eventos SSE

        // HLS (H.264) ou DASH (VP9/AV1) conforme o formato escolhido. O codec vai no
        // caminho do endpoint DASH (EventSource nao permite header).
        let stream_url = plan.stream;
        if (this._protocol.indexOf('dash') === 0 && plan.dashStream)
        {
            const codec = this._protocol === 'dash-av1' ? 'av1' : 'vp9';
            stream_url = plan.dashStream + '/' + codec;
        }
        const source = new EventSource(stream_url);
        this.event_source = source;

        source.onmessage = (message) =>
        {
            let ev;
            try { ev = JSON.parse(message.data); }
            catch { return; }

            if (ev.type === 'start')
            {
                this.reset_track_progress(ev.total || 0);
                this.frag_head_iniciar();
                if (this.frag_time) { this.frag_time.hidden = true; this.frag_time.textContent = ''; }
                if (this.session_cancel_btn) this.session_cancel_btn.hidden = false;
                this.refresh_sessions();   // o chip sai de "idle" para "running"
            }
            else if (ev.type === 'track-start')
            {
                this.ensure_track_row(ev.name, `${ev.height}p`);   // cria a linha sob demanda
                this.set_track_status(ev.name, 'active');
                // Quem codifica esta pista (hardware/GPU/SIMD/threads): vem do seletor do servidor.
                if (ev.encoder) this.set_track_encoder(ev.name, ev.encoder);
                this.status_field.textContent = `Fragmentando ${ev.height}p (${ev.width}x${ev.height})...`;
                // FLUXO DO VIDEO acompanha a resolucao que esta sendo fragmentada agora.
                this.update_track_stats(ev.width, ev.height, ev.bandwidth);
            }
            else if (ev.type === 'track-done')
            {
                // this.manifest so e setado no 'done'; no fluxo faseado o track-done vem antes.
                const track = this.manifest?.tracks?.find(t => t.name === ev.name);
                if (track) { track.segments = ev.segments; track.playlist = ev.playlist; track.ready = true; }
                // enche a barra da pista concluida em 100% e marca "pronto"
                if (this._track_rows && this._track_rows[ev.name])
                {
                    this.frag_head_pista_pronta();
                    const row = this._track_rows[ev.name];
                    const bar = row.querySelector('.track-limit i'); if (bar) bar.style.width = '100%';
                }
                this.set_track_status(ev.name, 'done');

                const value = this.resolution_select.value;
                if (value !== 'auto' && this.manifest?.tracks)
                {
                    const chosen = this.manifest.tracks[Number(value)];
                    if (chosen && chosen.name === ev.name) this.render_progress(chosen);
                }
            }
            else if (ev.type === 'progress')
            {
                const proto = this._protocol === 'dash' ? 'DASH/VP9'
                            : this._protocol === 'dash-av1' ? 'DASH/AV1' : 'HLS';
                this.status_field.hidden = false;
                const applyRow = (row) =>
                {
                    if (!row || row.classList.contains('is-done')) return;
                    const bar = row.querySelector('.track-limit i');
                    const meta = row.querySelector('.track-meta');
                    if (bar)  bar.style.width = ev.percent + '%';
                    if (meta) meta.textContent = ev.percent + '%';
                };
                if (ev.name)
                {
                    // Progresso POR PISTA (faseado): aplica so na linha da rendition.
                    this.status_field.textContent = `Fragmentando (${proto})… ${ev.name} ${ev.percent}%`;
                    if (this._track_rows) applyRow(this._track_rows[ev.name]);
                    this.frag_head_progresso_pista(ev.percent);
                }
                else
                {
                    // Progresso GLOBAL (per-frame): aplica em todas as linhas ativas.
                    this.status_field.textContent = `Fragmentando (${proto})… ${ev.percent}%`;
                    if (this._track_rows) for (const name in this._track_rows) applyRow(this._track_rows[name]);
                    this.frag_head_progresso(ev.percent);
                }
            }
            else if (ev.type === 'done')
            {
                // Terminou de verdade: some o botao de cancelar e a lista recarrega para
                // refletir o novo estado ("done") gravado no session.json.
                if (this.session_cancel_btn) this.session_cancel_btn.hidden = true;
                this.frag_head_concluir(ev.elapsed);
                this.refresh_sessions_settled(this.session_id());
                this.manifest = ev;
                // ev.tracks sao objetos novos; remarca ready/playlist (o master vira o caminho normal,
                // mas isso mantem o fallback por pista coerente caso o master nao suba).
                (ev.tracks || []).forEach(t => { t.ready = true; this.set_track_status(t.name, 'done'); });
                this._allReady = true;                 // agora, e so agora, libera a selecao de qualidade
                const started = (ev.protocol === 'dash') ? this.open_dash(ev.playlist)
                                                          : this.open_hls(ev.playlist);
                if (started) { this._quer_tocar = true; this.aviso_de_abertura(); }   // acabou de preparar para assistir (ver play_from_library)
                this.populate_resolutions(ev.tracks);  // habilita o combo (Auto + resolucoes)
                const proto = ev.protocol === 'dash' ? 'DASH/VP9' : 'HLS/H.264';
                // Tempo total da fragmentacao (do servidor): "2m 03s" ou "45.2s".
                const tempo = (typeof ev.elapsed === 'number')
                    ? (ev.elapsed >= 60
                        ? `${Math.floor(ev.elapsed / 60)}m ${String(Math.round(ev.elapsed % 60)).padStart(2, '0')}s`
                        : `${ev.elapsed.toFixed(1)}s`)
                    : null;
                // So sobrescreve com "Pronto" se a reproducao iniciou; senao mantem o
                // erro que open_dash/open_hls escreveu (ex.: dash.js/hls.js nao carregou).
                if (started)
                    this.status_field.textContent =
                        `Pronto (${proto}) — ${ev.tracks.length} pistas fragmentadas${tempo ? ` em ${tempo}` : ''}. Qualidade liberada (Auto/adaptativo).`;
                // Tempo total num elemento PROPRIO (persiste; nao e sobrescrito por
                // troca de resolucao/variante como o status_field).
                if (tempo && this.frag_time)
                {
                    this.frag_time.textContent = `Fragmentacao concluida em ${tempo} (${ev.tracks.length} pistas).`;
                    this.frag_time.hidden = false;
                }
                this.set_uploading(false);
                source.close();
                this.event_source = null;
            }
            else if (ev.type === 'cancelled')
            {
                this.status_field.textContent = 'Fragmentacao interrompida. A saida NAO foi publicada.';
                this.frag_head_interromper('cancelado');
                this.set_uploading(false);
                if (this.session_cancel_btn) this.session_cancel_btn.hidden = true;
                source.close();
                this.event_source = null;
                this.refresh_sessions_settled(this.session_id());
            }
            else if (ev.type === 'error')
            {
                this.status_field.textContent = `Falha na fragmentacao: ${ev.message}`;
                this.frag_head_interromper('falhou');
                this.set_uploading(false);
                if (this.session_cancel_btn) this.session_cancel_btn.hidden = true;
                source.close();
                this.event_source = null;
                this.refresh_sessions_settled(this.session_id());
            }
        };

        source.onerror = () =>
        {
            // EventSource tenta reconectar sozinho; se ainda nao terminou, avisa.
            if (this.event_source)
            {
                this.status_field.textContent = 'Conexao SSE perdida durante a fragmentacao.';
                this.set_uploading(false);
                source.close();
                this.event_source = null;
            }
        };
    }

    // 'inicio' (s): posicao de partida. Sem ele, mantem a posicao atual -- lida ANTES de
    // destruir o player anterior (com a midia desanexada o currentTime ja e 0).
    open_hls(playlist, inicio)
    {
        const preserve = (typeof inicio === 'number') ? inicio : (this.video.currentTime || 0);
        if (this.hls) { this.hls.destroy(); this.hls = null; }
        // O dash.js de um video anterior tambem sai: preso ao mesmo <video>, ele disputava a
        // posicao com o hls.js (medido: abrir HLS depois de DASH partia da duracao do DASH).
        clearTimeout(this._dash_adia);
        if (this._dash) { try { this._dash.destroy(); } catch {} this._dash = null; }
        this._dashActive = false;
        const url = `${playlist}?v=${Date.now()}`;
        const restore = () =>
        {
            if (preserve > 0) { try { this.video.currentTime = preserve; } catch {} }
            this.video.removeEventListener('loadedmetadata', restore);
        };

        // PREFERIR hls.js quando suportado (Chrome/Chromium/Edge/Firefox): so ele expoe a
        // API de troca MANUAL de nivel (currentLevel). O HLS NATIVO (canPlayType) fica como
        // fallback (Safari), onde a qualidade e controlada pelo browser e nao ha como fixar
        // a pista por JS. ORDEM IMPORTA: alguns Chromium reportam canPlayY('mpegurl')="maybe",
        // entao checar nativo primeiro roubava o caminho do hls.js -> this.hls=null -> a troca
        // de resolucao caia no ramo "ainda sendo fragmentada".
        if (window.Hls?.isSupported())
        {
            this._hlsMaster = true;
            this.video.addEventListener('loadedmetadata', restore);
            // startPosition: o hls.js faz o proprio salto inicial depois do loadedmetadata e
            // desfazia a posicao restaurada (medido: "Tentar de novo" voltava ao inicio).
            this.hls = new window.Hls({ startLevel: -1, startPosition: preserve > 0 ? preserve : -1 });
            // Garantia: o salto feito antes de haver dado pode ser revertido pelo navegador
            // (medido com a pagina oculta: voltava a 0). Com o 1o segmento no buffer, reaplica.
            if (preserve > 0)
                this.hls.once(window.Hls.Events.FRAG_BUFFERED, () =>
                {
                    if (Math.abs(this.video.currentTime - preserve) > 1) { try { this.video.currentTime = preserve; } catch {} }
                });
            this._fonte = { protocol: 'hls', url: playlist };
            this._rebaixou = false;   // fonte nova: o rebaixamento da primeira carga pode agir uma vez
            this.hls.on(window.Hls.Events.ERROR, (_e, data) => this.hls_erro(data));
            this.hls.on(window.Hls.Events.FRAG_LOADED, () => this.segmento_chegou());
            // Segmento em carga: o contador de bytes dele diz se a rede esta viva (ver rede_viva).
            // So o video: o audio e uma faixa a parte e o 'level' dele e o indice da faixa de audio
            // (0), o que fazia o rebaixar_qualidade achar que a carga ja estava na menor qualidade.
            this.hls.on(window.Hls.Events.FRAG_LOADING, (_e, d) => { if (d.frag.type !== 'main') return; this._frag_carga = d.frag; this._frag_bytes = 0; });
            this.hls.loadSource(url);
            this.hls.attachMedia(this.video);
            // Confirma na tela qual variante HLS esta de fato tocando.
            this.hls.on(window.Hls.Events.LEVEL_SWITCHED, (_e, data) =>
            {
                const level = this.hls.levels[data.level];
                if (level)
                {
                    this.status_field.textContent =
                        `Reproduzindo variante ${level.height}p (${level.width}x${level.height}, nivel HLS ${data.level}).`;
                    this.update_track_stats(level.width, level.height, level.bitrate);
                    this.set_codec_stats('H264', 'AAC');   // saida do HLS (ffmpeg): H.264/AAC
                }
            });
            this.video.play().catch(() => {});
            return true;
        }

        if (this.video.canPlayType('application/vnd.apple.mpegurl'))
        {
            // HLS nativo (Safari): a troca de nivel e controlada pelo proprio browser.
            this._hlsMaster = true;
            this.video.addEventListener('loadedmetadata', restore);
            this.video.src = url;
            this.video.play().catch(() => {});
            return true;
        }

        // Sem HLS/MSE: nao lanca excecao silenciosa. As pistas existem no server, mas a
        // troca de resolucao depende do hls.js — deixa isso EVIDENTE na tela.
        this._hlsMaster = false;
        this.status_field.hidden = false;
        this.status_field.textContent =
            'HLS indisponivel: o hls.js nao carregou (offline/CDN bloqueado?). As pistas foram geradas no servidor, mas a troca de resolucao precisa do hls.js — coloque web/lib/hls.min.js.';
        return false;
    }

    // DASH/VP9 via dash.js. Mantem a posicao e reflete a variante no painel.
    // 'retomada' (so na recuperacao de erro): { kbps } com a taxa medida antes da queda.
    open_dash(url, inicio, retomada)
    {
        const preserve = (typeof inicio === 'number') ? inicio : (this.video.currentTime || 0);
        if (this.hls) { this.hls.destroy(); this.hls = null; }
        this._hlsMaster = false;
        clearTimeout(this._dash_adia);   // reabertura adiada do player anterior
        clearTimeout(this._dash_reseek);
        if (this._dash) { try { this._dash.destroy(); } catch {} this._dash = null; }

        if (!window.dashjs || !window.dashjs.MediaPlayer)
        {
            this._dashActive = false;
            this.status_field.hidden = false;
            this.status_field.textContent =
                'DASH indisponivel: o dash.js nao carregou (offline/CDN bloqueado?). Coloque web/lib/dash.all.min.js.';
            return false;
        }

        const events = window.dashjs.MediaPlayer.events;
        this._dash = window.dashjs.MediaPlayer().create();
        this._dashActive = true;
        this._fonte = { protocol: 'dash', url };
        // Rede instavel: mais tentativas por segmento antes de o dash.js desistir (o padrao
        // desiste rapido e para em silencio).
        try
        {
            this._dash.updateSettings({ streaming: {
                retryAttempts:  { MPD: 5, MediaSegment: 6, InitializationSegment: 6 },
                retryIntervals: { MPD: 1000, MediaSegment: 1000, InitializationSegment: 1000 } } });
        }
        catch {}
        // Voltando de uma queda: o dash.js recomecaria pela qualidade padrao e tocaria sozinho.
        // A 100 KB/s isso custou 11 s ate a primeira imagem (segmento de 1080p) e o video saia
        // tocando com menos que o buffer minimo. Comeca pela qualidade que cabia na rede e
        // quem da o play e a espera de buffer (concluir_espera).
        if (retomada && retomada.kbps > 0)
        {
            try { this._dash.updateSettings({ streaming: { abr: { initialBitrate: { video: Math.max(200, Math.round(retomada.kbps * 0.7)) } } } }); }
            catch {}
        }
        const tocar_ja = !(retomada && this._quer_tocar);
        this._dash.on(events.ERROR, (e) => this.dash_erro(e));
        // O dash.js dispara este evento tambem quando o download FALHA (com 'error'): so conta o que chegou.
        this._dash.on(events.FRAGMENT_LOADING_COMPLETED, (e) => { if (!e || !e.error) this.segmento_chegou(); });
        // Bytes chegando no meio de um download: e o que separa "rede lenta" de "sem resposta".
        // O evento publico (FRAGMENT_LOADING_PROGRESS) nao dispara no dash.js 4.7 (medido: 0
        // eventos em 22 s de download lento); o 'loadingProgress' interno dispara.
        this._dash.on(events.FRAGMENT_LOADING_PROGRESS, () => { this._rede_viva = Date.now(); });
        this._dash.on('loadingProgress', () => { this._rede_viva = Date.now(); });
        this._dash.on(events.FRAGMENT_LOADING_ABANDONED, (e) => this.dash_abandonou(e));
        // A URL pode trazer uma ancora de MPD (#t=segundos): copia de arquivo cortado, em que o
        // comeco dos segmentos e o trecho que a origem esconde. O parametro anti-cache entra
        // antes da ancora, senao ela deixava de ser ancora.
        const [mpd_base, mpd_ancora] = url.split('#');
        const mpd_url = `${mpd_base}?v=${Date.now()}${mpd_ancora ? '#' + mpd_ancora : ''}`;
        this._dash.initialize(this.video, mpd_url, tocar_ja, preserve > 0 ? preserve : undefined);

        this._dash.on(events.STREAM_INITIALIZED, () =>
        {
            if (preserve > 0) { try { this.video.currentTime = preserve; } catch {} }
        });
        // Confirma qual representation esta tocando (reflete no FLUXO DO VIDEO). Os codecs saem
        // do manifesto: o DASH pode ser H.264 (mesmos segmentos do HLS), VP9 ou AV1, e o audio
        // e AAC numa faixa propria.
        const codecs = () =>
        {
            const de = (tipo) => { try { const t = this._dash.getCurrentTrackFor(tipo); return t ? String(t.codec || '') : ''; } catch { return ''; } };
            const v = de('video'), a = de('audio');
            return [ /avc[13]/.test(v) ? 'H264' : /av01/.test(v) ? 'AV1' : /vp0?9/.test(v) ? 'VP9' : 'video',
                     /mp4a/.test(a) ? 'AAC' : /opus/i.test(a) ? 'Opus' : 'sem áudio' ];
        };
        this._dash.on(events.QUALITY_CHANGE_RENDERED, (e) =>
        {
            if (e.mediaType !== 'video') return;
            const [vlabel, alabel] = codecs();
            const list = this._dash.getBitrateInfoListFor('video') || [];
            const info = list[e.newQuality];
            if (info)
            {
                this.status_field.textContent = `Reproduzindo variante ${info.height}p (DASH, ${vlabel}).`;
                this.update_track_stats(info.width, info.height, info.bitrate);
            }
            // codec REAL de saida (so dispara quando o DASH renderiza de fato)
            this.set_codec_stats(vlabel, alabel);
        });
        return true;
    }

    populate_resolutions(tracks)
    {
        const previous = this.resolution_select.value;
        this.resolution_select.replaceChildren();

        // "Auto" (adaptativo) como nos players tradicionais: o ABR do HLS escolhe.
        const auto = document.createElement('option');
        auto.value = 'auto';
        auto.textContent = 'Auto (adaptativo)';
        this.resolution_select.append(auto);

        tracks.forEach((track, index) =>
        {
            const option = document.createElement('option');
            option.value = String(index);
            option.textContent = `${track.height}p (${track.width}x${track.height})`;
            this.resolution_select.append(option);
        });
        // So habilita quando TODAS as pistas estiverem fragmentadas (this._allReady).
        this.resolution_select.disabled = tracks.length === 0 || !this._allReady;

        // Mantem a escolha anterior se ainda existir; senao cai em Auto (padrao dos players).
        const values = Array.from(this.resolution_select.options).map(o => o.value);
        this.resolution_select.value = values.includes(previous) ? previous : 'auto';
        this.on_resolution_changed();
    }

    async on_resolution_changed()
    {
        // Camera: a barra do player escolhe a resolucao de SAIDA. Com a transmissao no ar,
        // trocar exige reabrir camera e encoder -- entao para e sobe de novo.
        if (this.is_camera())
        {
            this.update_output_note();
            if (this._live_on)
            {
                await this.live_stop();
                await this.on_live_toggle();
            }
            return;
        }

        const value = this.resolution_select.value;
        this.status_field.hidden = false;

        // AUTO = ABR adaptativo (igual ao "Auto" do YouTube). So faz sentido no master
        // (todas as variantes); durante a fragmentacao por pista, fica pendente.
        if (value === 'auto')
        {
            if (this._dashActive && this._dash)
            {
                this._dash.updateSettings({ streaming: { abr: { autoSwitchBitrate: { video: true } } } });
                this.status_field.textContent = 'Qualidade automatica (DASH/ABR).';
            }
            else if (this._hlsMaster && this.hls)
            {
                this.hls.currentLevel = -1;
                this.status_field.textContent = 'Qualidade automatica (adaptativa).';
            }
            else
            {
                this.status_field.textContent = 'Auto (adaptativo) fica disponivel quando a fragmentacao terminar.';
            }
            const any_track = this.manifest?.tracks?.[0];
            if (any_track) this.render_progress(any_track); // contagem de fragmentos e igual entre variantes
            return;
        }

        const index = Number(value);
        const track = this.manifest?.tracks?.[index];
        if (!track) return;

        if (this._dashActive && this._dash)
        {
            // Pin manual no DASH (dash.js): desliga o ABR e forca a representation por HEIGHT.
            // dash.js indexa a qualidade em ordem ASCENDENTE (menor->maior); o combo/tracks
            // vem em ordem descendente, entao NUNCA usar o indice cru do combo (invertia).
            this._dash.updateSettings({ streaming: { abr: { autoSwitchBitrate: { video: false } } } });
            const pin = () =>
            {
                const list = this._dash.getBitrateInfoListFor('video') || [];
                let qi = list.findIndex(b => b.height === track.height);
                if (qi < 0)
                {
                    // Lista ainda nao pronta: deriva o indice do dash.js ordenando as pistas por altura.
                    const asc = [...(this.manifest?.tracks || [])].sort((a, b) => a.height - b.height);
                    qi = asc.findIndex(t => t.height === track.height);
                }
                if (qi >= 0) this._dash.setQualityFor('video', qi, true);
                return qi >= 0 && list.length > 0;
            };
            // Aplica agora; se a lista de bitrate ainda nao estava pronta, reaplica em 300ms.
            if (!pin()) setTimeout(pin, 300);
            this.status_field.textContent = `Qualidade fixada em ${track.height}p (DASH, VP9).`;
        }
        else if (this._hlsMaster && this.hls?.levels?.length)
        {
            // Master ativo: pin manual. Mapeia pelo height (o hls.js ORDENA os niveis por
            // bitrate ASC -> 0=144p..5=1080p; a ordem do master/combo difere, entao nunca usar
            // o indice cru do combo).
            const level = this.hls.levels.findIndex(l => l.height === track.height);
            this.hls.currentLevel = level >= 0 ? level : index;
            // currentLevel recarrega do currentTime PRA FRENTE, mas o quadro EXIBIDO so
            // re-decoda quando o playback entra na regiao recarregada. Com o buffer inteiro
            // cheio (arquivos locais servidos na hora) ou com o video pausado, a troca "nao
            // aparece na tela". Um nudge minimo de currentTime forca o re-decode imediato no
            // ponto atual, ja na nova resolucao (confirmado: videoWidth muda na hora).
            const t = this.video.currentTime, dur = this.video.duration || 0;
            const nt = (dur > 0 && t + 0.05 >= dur) ? Math.max(0, t - 0.05) : t + 0.05;
            try { this.video.currentTime = nt; } catch {}
            this.status_field.textContent = `Qualidade fixada em ${track.height}p (HLS).`;
        }
        else if (track.ready && track.playlist)
        {
            // Variante ja fragmentada: limpa o buffer e passa a baixar ESTA pista agora,
            // com o player rodando (mantendo a posicao). Exatamente o que voce descreveu.
            this.play_variant(track);
        }
        else
        {
            // Ainda fragmentando esta pista: quando o track-done dela chegar, a troca
            // acontece sozinha (ver handler de 'track-done').
            this.status_field.textContent =
                `${track.height}p ainda esta sendo fragmentada — assim que ficar pronta, a troca acontece automaticamente.`;
        }

        // FLUXO DO VIDEO acompanha a resolucao selecionada no combo.
        this.update_track_stats(track.width, track.height, track.bandwidth);
        this.render_progress(track);
    }

    // Codec do arquivo enviado, no vocabulario do servidor (h264/h265/vp9/av1).
    source_codec_slug()
    {
        const c = ((this._plan && this._plan.source ? this._plan.source.vcodec : '') || 'h264').toLowerCase();
        return c === 'hevc' ? 'h265' : c;
    }

    // Converte o video enviado para um ARQUIVO unico no codec escolhido (server /convert).
    on_convert()
    {
        const folder = (this._plan && this._plan.folder) || this.session_id();
        if (!folder) return;
        // Codec da SAIDA; em branco = o do proprio arquivo, e ai o servidor so remuxa.
        const codec = this.out_codec.value || this.source_codec_slug();

        if (this.convert_source) this.convert_source.close();
        this.set_uploading(true);
        this.convert_link.hidden = true;
        this.status_field.hidden = false;
        this.status_field.textContent = `Convertendo para ${codec.toUpperCase()}… (pode demorar, VP9/AV1 sao lentos)`;

        const source = new EventSource(`/api/video/convert/${encodeURIComponent(folder)}/${encodeURIComponent(codec)}`);
        this.convert_source = source;

        source.onmessage = (message) =>
        {
            let ev;
            try { ev = JSON.parse(message.data); } catch { return; }

            if (ev.type === 'start')
            {
                this.status_field.textContent = `Convertendo para ${(ev.codec || codec).toUpperCase()} (.${ev.ext})…`;
            }
            else if (ev.type === 'done')
            {
                this.status_field.textContent = `Conversao concluida: ${ev.file}`;
                this.convert_link.hidden = false;
                this.convert_link.href = ev.file;
                this.convert_link.textContent = `Baixar ${(ev.codec || codec).toUpperCase()}`;
                this.set_uploading(false);
                source.close();
                this.convert_source = null;
            }
            else if (ev.type === 'cancelled')
            {
                this.status_field.textContent = 'Fragmentacao interrompida. A saida NAO foi publicada.';
                this.set_uploading(false);
                if (this.session_cancel_btn) this.session_cancel_btn.hidden = true;
                source.close();
                this.event_source = null;
                this.refresh_sessions_settled(this.session_id());
            }
            else if (ev.type === 'error')
            {
                this.status_field.textContent = `Falha na conversao: ${ev.message}`;
                this.set_uploading(false);
                source.close();
                this.convert_source = null;
            }
        };

        source.onerror = () =>
        {
            if (this.convert_source)
            {
                this.status_field.textContent = 'Conexao SSE perdida durante a conversao.';
                this.set_uploading(false);
                source.close();
                this.convert_source = null;
            }
        };
    }

    // Toca UMA variante ja fragmentada (playlist.m3u8 da pista) com o player rodando,
    // mantendo a posicao. Usado para trocar de resolucao ANTES do master estar pronto.
    play_variant(track)
    {
        if (!track || !track.playlist) return;
        const time = this.video.currentTime || 0;
        const was_playing = !this.video.paused;

        if (this.hls) { this.hls.destroy(); this.hls = null; }
        this._hlsMaster = false;
        const url = `${track.playlist}?v=${Date.now()}`;

        const resume = () =>
        {
            try { this.video.currentTime = time; } catch {}
            if (was_playing) this.video.play().catch(() => {});
            this.video.removeEventListener('loadedmetadata', resume);
        };
        this.video.addEventListener('loadedmetadata', resume);

        if (this.video.canPlayType('application/vnd.apple.mpegurl'))
        {
            this.video.src = url;
        }
        else if (window.Hls?.isSupported())
        {
            this.hls = new window.Hls();
            this.hls.loadSource(url);
            this.hls.attachMedia(this.video);
        }
        this.status_field.hidden = false;
        this.status_field.textContent = `Reproduzindo ${track.height}p (HLS).`;
    }

    // Numero de fragmentos da pista (real quando ja fragmentada, estimado a partir da duracao).
    segment_count(track)
    {
        if (track && track.segments) return track.segments.length;
        const dur = this.manifest?.duration || 0;
        const seg = this.manifest?.segmentDuration || 1;
        return Math.max(1, Math.ceil(dur / seg));
    }

    // Barra de progresso: marcacoes nos limites dos fragmentos + contador no fim.
    render_progress(track)
    {
        if (!this.manifest) return;
        this.progress_wrap.hidden = false;

        const count = this.segment_count(track);
        const duration = this.manifest.duration || 0;
        const seg = this.manifest.segmentDuration || 1;

        this.progress_ticks.replaceChildren();
        for (let i = 1; i < count; i++)
        {
            const tick = document.createElement('span');
            tick.className = 'progress-tick';
            tick.style.left = `${Math.min(100, (i * seg / duration) * 100)}%`;
            this.progress_ticks.append(tick);
        }

        this.fragment_counter.textContent = `${count} fragmentos`;
        this.update_progress_fill();
    }

    update_progress_fill()
    {
        const duration = this.manifest?.duration || this.video.duration || 0;
        if (!duration || !Number.isFinite(duration)) return;
        const ratio = Math.max(0, Math.min(1, (this.video.currentTime || 0) / duration));
        this.progress_fill.style.width = `${ratio * 100}%`;
    }

    // Ao passar o mouse, indica qual fragmento pertence aquela posicao.
    on_progress_hover(event)
    {
        if (!this.manifest) return;
        const rect = this.progress_bar.getBoundingClientRect();
        const ratio = Math.max(0, Math.min(1, (event.clientX - rect.left) / rect.width));
        const duration = this.manifest.duration || 0;
        const seg = this.manifest.segmentDuration || 1;
        const count = this.segment_count(this.manifest.tracks[Number(this.resolution_select.value)]);
        const time = ratio * duration;
        const index = Math.max(0, Math.min(count - 1, Math.floor(time / seg)));
        const start = index * seg;
        const end = Math.min((index + 1) * seg, duration);

        this.progress_tooltip.hidden = false;
        this.progress_tooltip.textContent =
            `Fragmento ${index + 1}/${count} · ${this.format_time(start)}–${this.format_time(end)}`;
        this.progress_tooltip.style.left = `${ratio * 100}%`;
    }

    on_progress_click(event)
    {
        const duration = this.manifest?.duration || this.video.duration || 0;
        if (!duration) return;
        const rect = this.progress_bar.getBoundingClientRect();
        const ratio = Math.max(0, Math.min(1, (event.clientX - rect.left) / rect.width));
        this.video.currentTime = ratio * duration;
    }

    format_time(seconds)
    {
        const value = Math.max(0, Math.round(seconds));
        return `${Math.floor(value / 60)}:${String(value % 60).padStart(2, '0')}`;
    }
}
