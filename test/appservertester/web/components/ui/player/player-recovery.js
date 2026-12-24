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

//  video-player: carregando, sem rede e recuperacao de erro.
//  Metodos do <video-player>, separados por assunto (RELEASE.html, item 2.3.2). Nao e uma classe
//  para instanciar: o video-player.js instala estes metodos no prototipo do VideoPlayer, e
//  'this' e o proprio player. O corpo e o mesmo de antes da divisao.

import { PlayerControlOptions } from './player-options.js';

export class PlayerRecovery
{
    // ---- carregando / sem rede / recuperacao de erro ---------------------------
    // O player travava em silencio: sem listener de erro no hls.js/dash.js e sem indicador
    // de buffering. Agora: travou, aparece "Carregando…"; parado por muito tempo ou sem rede,
    // o texto diz isso e o carregamento e retomado; erro fatal e recuperado com espera
    // crescente, e so depois de 8 tentativas aparece "Tentar de novo".
    //
    // BUFFER MINIMO: depois de travar (ou de se recuperar), o player NAO volta a tocar no
    // primeiro quadro que chega -- numa rede lenta isso da um instante de video e trava de
    // novo, em ciclo. Ele pausa por conta propria e so retoma com buffer_minimo() segundos a
    // frente (ou com o fim do video ja baixado), mostrando "Carregando… X s de Y s".

    // Segundos de buffer exigidos para retomar: VOD 4 s; ao vivo 1 s (mais que isso vira atraso).
    buffer_minimo() { return this._live_on ? 1 : 4; }

    // Chegaram bytes nos ultimos 4 s? Separa REDE LENTA (carregando, so devagar) de rede sem
    // resposta. hls.js 1.x nao tem evento de progresso: le o contador do segmento em carga; o
    // dash.js avisa por evento. Pedir a carga de novo com a rede lenta reiniciava um download
    // que estava andando (medido a 100 KB/s: 27 s ate o primeiro dado).
    network_alive()
    {
        const f = this._frag_load;
        if (f && f.stats && f.stats.loaded > (this._frag_bytes || 0))
        {
            this._frag_bytes = f.stats.loaded;
            this._network_alive = Date.now();
        }
        return Date.now() - (this._network_alive || 0) < 4000;
    }

    // Rede lenta com um segmento de qualidade alta em carga. O hls.js so abandona um download
    // lento DURANTE a reproducao; parado e sem dado nenhum, ele espera o segmento inteiro
    // (medido: 30 s a 100 KB/s para um segmento de 1080p). Aqui a taxa do proprio download
    // escolhe a qualidade que cabe nela e a carga recomeca dali. Uma vez por espera.
    downgrade_quality()
    {
        const f = this._frag_load, st = f && f.stats;
        if (!this.hls || !st || !st.loading || !(st.loaded > 0)) return;
        const dt = (performance.now() - st.loading.start) / 1000;
        if (!(dt >= 1)) return;
        const bps = st.loaded * 8 / dt;
        const levels = this.hls.levels || [];
        let target = 0;
        for (let i = 0; i < levels.length; i++) if (levels[i].bitrate <= bps * 0.7) target = i;   // niveis em ordem crescente
        const current = (typeof f.level === 'number') ? f.level : this.hls.loadLevel;
        this._downgraded = true;
        if (target >= current) return;   // a qualidade em carga ja cabe: e so esperar
        console.warn(`[player] slow network (${Math.round(bps / 1000)} kbps): quality ${levels[current] ? levels[current].height : '?'}p -> ${levels[target].height}p`);
        try { this.hls.bandwidthEstimate = bps; } catch {}
        this.hls.stopLoad();
        this.hls.nextLoadLevel = target;
        this.hls.startLoad(this.video.currentTime);
    }

    // Segundos ja baixados a partir da posicao atual (0 se a posicao esta num buraco).
    buffer_ahead()
    {
        // DASH com o audio em faixa propria: enquanto o video nao recebeu dados, o 'buffered' do
        // elemento lista so o audio (medido a 100 KB/s: 4,9 s "prontos" e o aviso sumia 3,5 s
        // antes do primeiro quadro). Vale a faixa MAIS ATRASADA.
        if (this._dash && this._dashActive)
        {
            try
            {
                const ahead = ['video', 'audio'].filter(type => !!this._dash.getCurrentTrackFor(type))
                                                 .map(type => this._dash.getBufferLength(type) || 0);
                if (ahead.length) return Math.min(...ahead);
            }
            catch {}
        }
        const v = this.video, t = v.currentTime, b = v.buffered;
        for (let i = 0; i < b.length; i++)
            if (b.start(i) <= t + 0.3 && b.end(i) > t) return b.end(i) - t;
        return 0;
    }

    buffering_init()
    {
        this._attempts = 0;
        this._wants_play = false;
        this._waiting  = false;   // em espera de buffer minimo: o video esta pausado POR NOS
        // Intencao de tocar: liga quando o video toca de fato; so a pausa/parada do usuario e
        // o FIM real desligam. Um erro fatal de rede encerra o fluxo de midia e o navegador
        // dispara 'ended' no meio do video (medido: pausado em 180 s de 230 s) -- sem isto a
        // recuperacao baixava o trecho e o video ficava parado esperando o play.
        this.video.addEventListener('playing', () =>
        {
            this._wants_play = true;
            if (!this._attempts) { this._pos_resume = 0; this._kbps_resume = 0; }   // voltou a tocar: o guardado ja serviu
        });
        this.video.addEventListener('ended', () =>
        {
            // Fim REAL pela duracao do manifesto: a do elemento de video pode ter sido truncada
            // no ponto em que o fluxo foi encerrado pelo erro.
            const d = this.total_duration();
            if (!(d > 0) || this.video.currentTime >= d - 1) this._wants_play = false;
        });
        // Vigia: o 'waiting' nem sempre chega (salto para trecho nao baixado com o servidor
        // fora: 20 s parado sem aviso, medido). Querendo tocar, sem dado e o tempo parado por
        // mais de 1,5 s: entra na espera de buffer.
        let last_t = -1, stopped_since = 0;
        this._buf_watch = setInterval(() =>
        {
            const v = this.video;
            const t = v.currentTime, moved = t !== last_t;
            last_t = t;
            if (this._waiting) { stopped_since = 0; return; }   // a espera tem o proprio relogio
            // Logo depois de retomar o primeiro play() pode se perder na reacomodacao do
            // player no ponto do salto: insiste por alguns segundos enquanto houver dado.
            if (this._resume_until > Date.now() && this._wants_play && v.paused && v.readyState >= 3) v.play().catch(() => {});
            // Tocando de novo (a rede voltou com o video ja em reproducao: nenhum 'playing'
            // chega para esconder o aviso).
            if (moved && !v.paused && this.buffering_box && !this.buffering_box.hidden
                && !this.buffering_box.classList.contains('is-failed')) this.buffering_hide();
            const stuck = this._source && this._wants_play && !moved && v.readyState < 3;
            if (!stuck) { stopped_since = 0; return; }
            if (!stopped_since) stopped_since = Date.now();
            else if (Date.now() - stopped_since > 1500 && this.buffering_box && this.buffering_box.hidden) this.wait_buffer();
        }, 1000);
        const hung = () =>
        {
            if (this.video.paused || this.video.ended) return;
            clearTimeout(this._buf_delay);
            // atraso curto: um 'waiting' de 100 ms (troca de segmento) nao pisca a tela nem pausa
            this._buf_delay = setTimeout(() => { if (this.video.readyState < 3) this.wait_buffer(); }, 400);
        };
        // Durante a espera o video esta pausado por nos: 'pause'/'seeked' nao escondem o aviso.
        // Nem durante a recuperacao: reabrir a fonte desmonta a midia ('pause', 'emptied') e o
        // aviso sumia por ~4 s no meio do "Reconectando" (medido). Ali so esconde quem toca.
        const hide = (ev) =>
        {
            if (this._waiting) return;
            if (this._attempts > 0 && ev && ev.type !== 'playing' && ev.type !== 'canplaythrough') return;
            this.buffering_hide();
        };
        this.video.addEventListener('waiting', hung);
        this.video.addEventListener('stalled', hung);
        ['playing', 'pause', 'seeked', 'ended', 'emptied', 'canplaythrough'].forEach(ev => this.video.addEventListener(ev, hide));

        this._on_offline = () =>
        {
            if (this._source) this.buffering_show('No network connection. Playback resumes as soon as it comes back…');
        };
        this._on_online = () =>
        {
            if (!this._source) return;
            this.buffering_show('Connection restored. Resuming…');
            this._attempts = 0;
            this.resume_load();
        };
        window.addEventListener('offline', this._on_offline);
        window.addEventListener('online', this._on_online);
        if (this.buffering_retry) this.buffering_retry.addEventListener('click', () => { this._attempts = 0; this.reopen_source('user request'); });
    }

    // Abertura de um video: o aviso entra logo, sem esperar o vigia notar a tela parada (ele
    // leva ~2 s -- medido: 2 s de tela preta sem aviso). 400 ms de folga para a rede rapida
    // nao piscar o aviso; some sozinho quando a imagem aparece ('playing').
    opening_notice()
    {
        clearTimeout(this._buf_delay);
        this._buf_delay = setTimeout(() =>
        {
            if (this._source && this._wants_play && this.video.readyState < 3) this.buffering_show();
        }, 400);
    }

    // Travou ou acabou de se recuperar com a intencao de tocar: pausa e espera o buffer minimo.
    // Sem a intencao (video parado pelo usuario), so mostra o aviso.
    wait_buffer(text)
    {
        if (this._source && this._wants_play && !this._waiting)
        {
            this._waiting = true;
            this._downgraded = false;
            this._wait_start = Date.now();
            if (!this.video.paused) this.video.pause();
        }
        this.buffering_show(text);
    }

    // Buffer suficiente: volta a tocar.
    finish_wait()
    {
        this._waiting = false;
        this._resume_until = Date.now() + 8000;
        this.video.play().catch(() => {});
        this.buffering_hide();
    }

    // Mostra o aviso. 'texto' e a mensagem do momento (falha, nova tentativa, rede de volta);
    // sem ele, o relogio abaixo escolhe: progresso do buffer, ha quanto tempo sem resposta.
    buffering_show(text)
    {
        if (!this.buffering_box) return;
        this.buffering_box.classList.remove('is-failed');
        if (this.buffering_retry) this.buffering_retry.hidden = true;
        this._buf_msg = text || null;
        if (this.buffering_box.hidden) this._buf_since = Date.now();   // "ha N s" conta do primeiro aviso
        this.buffering_box.hidden = false;

        const tick = () =>
        {
            if (this.buffering_box.classList.contains('is-failed')) return;
            const s = Math.round((Date.now() - this._buf_since) / 1000);
            const ahead = this.buffer_ahead(), minimo = this.buffer_minimo();
            const alive_ = this.network_alive();
            if (this._waiting)
            {
                if (!this._wants_play) { this._waiting = false; this.buffering_hide(); return; }   // o usuario parou
                const d = this.total_duration();
                const to_the_end = d > 0 && this.video.currentTime + ahead >= d - 0.5;
                // 30 s de espera com pelo menos 1 s: rede lenta demais para o minimo -- toca o que tem
                const gaveUp = Date.now() - this._wait_start > 30000 && ahead >= 1;
                // folga de 50 ms: um segmento "de 4 s" tem 3,999 s (arredondamento dos quadros), e
                // sem ela a tela mostrava "4,0 s de 4 s" e esperava o segmento seguinte (medido: +6 s)
                if (ahead >= minimo - 0.05 || to_the_end || gaveUp) { this.finish_wait(); return; }
                // (vale tambem com um resto de buffer: depois de uma queda sobraram 3,1 s e o hls.js
                // foi buscar o segmento seguinte em 1080p -- 25 s parado a 100 KB/s, medido)
                if (!this._downgraded && ahead < minimo - 0.05 && alive_ && Date.now() - this._wait_start > 4000) this.downgrade_quality();
            }
            // PRIMEIRA carga (o video ainda nao tocou, entao nao ha "espera" em curso). Se o
            // hls.js comeca por uma qualidade pesada demais para a rede -- estimativa de banda
            // otimista, ou o primeiro pedaco veio do cache -- ele baixa o segmento inteiro antes
            // de mostrar qualquer coisa (medido: 20,7 s ate a primeira imagem a 100 KB/s com o
            // primeiro segmento em 1080p). Mesma saida da espera: a taxa do download escolhe.
            else if (this.hls && !this._downgraded && ahead < 0.05 && alive_ && s >= 4) this.downgrade_quality();
            let txt;
            if (navigator.onLine === false)
                txt = s >= 3 ? `No network connection for ${s} s. Waiting for the network to come back…` : 'No network connection…';
            else if (this._waiting && ahead > 0.05)
                txt = `Loading… ${ahead.toFixed(1).replace('.', ',')} s de ${minimo} s`;
            else if (this._buf_msg)
                txt = this._buf_msg;
            else if (s >= 6 && alive_)
                txt = `Slow network. Loading for ${s} s…`;
            else if (s >= 6)
                txt = `No network response for ${s} s. Trying to reconnect…`;
            else
                txt = 'Loading…';
            this.buffering_text.textContent = txt;
            // Sem dado nenhum E sem bytes chegando: pede a carga de novo a cada 5 s.
            if (s >= 6 && ahead < 0.05 && !alive_ && navigator.onLine !== false && Date.now() - (this._buf_asked || 0) > 5000)
            {
                this._buf_asked = Date.now();
                this.resume_load();
            }
        };
        tick();
        clearInterval(this._buf_clock);
        this._buf_clock = setInterval(tick, 500);
    }

    buffering_hide()
    {
        clearTimeout(this._buf_delay);
        clearInterval(this._buf_clock);
        this._buf_msg = null;
        if (this.buffering_box && !this.buffering_box.classList.contains('is-failed')) this.buffering_box.hidden = true;
    }

    buffering_failed(text)
    {
        clearTimeout(this._buf_delay);
        clearInterval(this._buf_clock);
        this._waiting = false;
        if (!this.buffering_box) return;
        this.buffering_box.classList.add('is-failed');
        this.buffering_text.textContent = text;
        if (this.buffering_retry) this.buffering_retry.hidden = false;
        this.buffering_box.hidden = false;
    }

    // Chegou segmento: se estava se recuperando, zera as tentativas e passa a esperar o buffer
    // minimo (que retoma a reproducao quando era para estar tocando).
    segment_arrived()
    {
        const recovering = this._attempts > 0 || (this.buffering_box && !this.buffering_box.hidden);
        this._attempts = 0;
        this._network_alive = Date.now();
        if (!recovering) return;
        if (this.buffering_box) this.buffering_box.classList.remove('is-failed');
        if (this._wants_play) this.wait_buffer();
        else this.buffering_hide();
    }

    // Duracao do conteudo pelo manifesto (HLS: a playlist da variante; DASH: o MPD).
    total_duration()
    {
        try
        {
            if (this.hls && this.hls.levels && this.hls.levels.length)
            {
                const level = this.hls.levels[this.hls.currentLevel >= 0 ? this.hls.currentLevel : 0];
                if (level && level.details && level.details.totalduration > 0) return level.details.totalduration;
            }
            if (this._dash) { const d = this._dash.duration(); if (d > 0) return d; }
        }
        catch {}
        return this.video.duration;
    }

    // Pede ao player que volte a baixar a partir da posicao atual (depois de rede caida).
    resume_load()
    {
        try
        {
            if (this.hls) this.hls.startLoad(this.video.currentTime || -1);
            if (this._dash && this.video.paused === false) this.video.play().catch(() => {});
        }
        catch {}
    }

    // Espera crescente: 1, 2, 4, 8, 10, 10 s... ate RECUPERACAO_MAX tentativas.
    schedule_recovery(reason, action)
    {
        const MAX = 8;
        this._attempts = (this._attempts || 0) + 1;
        if (this._attempts > MAX)
        {
            this.buffering_failed(`Could not continue playback (${reason}).`);
            return;
        }
        const wait = Math.min(1000 * Math.pow(2, this._attempts - 1), 10000);
        this.buffering_show(`${reason}. New attempt in ${Math.round(wait / 1000)} s (${this._attempts}/${MAX})…`);
        clearTimeout(this._rec_timer);
        this._rec_timer = setTimeout(() =>
        {
            // Sem rede, nao adianta tentar: o 'online' retoma sozinho.
            if (navigator.onLine === false) { this.buffering_show(); return; }
            this.buffering_show(`Reconnecting (${this._attempts}/${MAX})…`);
            action();
        }, wait);
    }

    // Reabre a fonte atual na mesma posicao (erro que o proprio player nao recupera).
    reopen_source(reason)
    {
        if (!this._source) return;
        console.warn('[player] reopening the source:', reason);
        const { protocol, url } = this._source;
        // A posicao e guardada ANTES: o open_* destroi o player antigo e, com a midia
        // desanexada, o currentTime ja e 0 quando ele tenta preservar.
        // E vale ate a reproducao voltar: se a reabertura tambem falha (rede ainda fora), a
        // midia ja esta zerada na tentativa seguinte (medido no DASH: depois de 28 s sem rede
        // o video recomecava do zero em vez de voltar aos 47 s).
        const pos = Math.max(this.video.currentTime || 0, this._pos_resume || 0);
        this._pos_resume = pos;
        if (protocol === 'dash')
        {
            // Taxa medida ate a queda (fica guardada entre as tentativas, como a posicao).
            let kbps = 0;
            try { kbps = this._dash ? (this._dash.getAverageThroughput('video') || 0) : 0; } catch {}
            if (kbps > 0) this._kbps_resume = kbps;
            this.open_dash(url, pos, this._attempts > 0 ? { kbps: this._kbps_resume || 0 } : null);
        }
        else this.open_hls(url, pos);
    }

    hls_error(data)
    {
        if (!data) return;
        if (!data.fatal)
        {
            // Nao fatal: o hls.js tenta sozinho. So o buffer parado merece aviso na tela.
            if (data.details === window.Hls.ErrorDetails.BUFFER_STALLED_ERROR && !this.video.paused) this.buffering_show();
            return;
        }
        console.warn('[player] fatal HLS error:', data.type, data.details);
        const T = window.Hls.ErrorTypes;
        if (data.type === T.NETWORK_ERROR)
        {
            this.schedule_recovery('Network failure', () => { if (this.hls) this.hls.startLoad(this.video.currentTime || -1); });
        }
        else if (data.type === T.MEDIA_ERROR)
        {
            // Erro de decodificacao: recover; repetido em seguida, troca o codec de audio e tenta de novo.
            const now = Date.now();
            if (this._last_media_error && now - this._last_media_error < 3000) { try { this.hls.swapAudioCodec(); } catch {} }
            this._last_media_error = now;
            this.schedule_recovery('Decoding error', () => { if (this.hls) this.hls.recoverMediaError(); });
        }
        else
        {
            this.schedule_recovery('Player error', () => this.reopen_source(data.details));
        }
    }

    // Rede que caiu de repente + salto: o dash.js abandona o segmento pesado que cobre a
    // posicao do salto e, por estar "em busca", NAO o pede de novo na qualidade menor -- segue
    // para o seguinte, e a reproducao comeca ate um segmento adiante (medido: salto para 205 s
    // comecou em 208 s; o pedido foi segmento 51 em 1080p, abandono, segmento 52 em 480p).
    // Aqui o mesmo ponto e pedido outra vez: a qualidade ja foi rebaixada pelo abandono.
    dash_abandoned(e)
    {
        const r = e && e.request;
        if (!this._dash || !r || r.mediaType !== 'video' || r.type !== 'MediaSegment') return;
        const t = this.video.currentTime;
        if (!(t >= r.startTime - 0.05 && t < r.startTime + r.duration)) return;   // nao e o da posicao atual
        let ahead = 0;
        try { ahead = this._dash.getBufferLength('video') || 0; } catch {}
        if (ahead > 0.1) return;                                                 // ja ha imagem ali
        // No maximo uma vez por qualidade: na menor o dash.js nao abandona mais.
        if (this._reseek_seg !== r.index) { this._reseek_seg = r.index; this._reseek_n = 0; }
        if (++this._reseek_n > 6) return;
        console.warn(`[player] segment ${r.index} abandoned at the seek position: asking again in ${t.toFixed(2)} s`);
        clearTimeout(this._dash_reseek);
        this._dash_reseek = setTimeout(() =>
        {
            // +10 ms: buscar EXATAMENTE a posicao atual e ignorado pelo dash.js (medido)
            if (this._dash && Math.abs(this.video.currentTime - t) < 0.5) { try { this._dash.seek(t + 0.01); } catch {} }
        }, 0);
    }

    dash_error(e)
    {
        const error = (e && e.error) || e || {};
        console.warn('[player] DASH error:', error.code, error.message);
        // O dash.js desistiu de baixar, mas o que ja esta no buffer continua tocando. Reabrir
        // agora jogaria esse trecho fora (medido: a imagem sumia com 16 s ainda prontos), entao
        // a reabertura espera o buffer acabar.
        clearTimeout(this._dash_defer);
        const tries = () =>
        {
            if (!this._dash) return;
            if (!this.video.paused && this.buffer_ahead() > 1.5) { this._dash_defer = setTimeout(tries, 500); return; }
            this.schedule_recovery(navigator.onLine === false ? 'No connection' : 'Failed to load the video', () => this.reopen_source(`dash ${error.code}`));
        };
        tries();
    }

    disconnectedCallback()
    {
        if (this._on_offline) window.removeEventListener('offline', this._on_offline);
        if (this._on_online)  window.removeEventListener('online', this._on_online);
        clearTimeout(this._rec_timer); clearTimeout(this._dash_defer); clearInterval(this._buf_clock); clearTimeout(this._buf_delay); clearInterval(this._buf_watch);
        if (this._on_fs_change)
        {
            document.removeEventListener('fullscreenchange', this._on_fs_change);
            document.removeEventListener('webkitfullscreenchange', this._on_fs_change);
        }
        if (this._on_doc_click)
        {
            document.removeEventListener('click', this._on_doc_click);
            this._on_doc_click = null;
        }
        if (this._dash) { try { this._dash.destroy(); } catch {} this._dash = null; }
        if (this.object_url)
        {
            URL.revokeObjectURL(this.object_url);
            this.object_url = null;
        }
    }


    setVideoSource(url)
    {
        if (this.sourceElement && this.videoElement)
        {
            this.sourceElement.src = url;
            this.videoElement.load();
            this.videoElement.play();
        }
    }


    on_video_ended()
    {
        console.log('Video has ended.');

    }


    update_player_control(option)
    {
        if (option == PlayerControlOptions.STOP || option == PlayerControlOptions.NONE)
        {
            this.play_img.src = new URL('./resources/images/play.svg', import.meta.url);
            this.play_img.alt = 'Play';
        }
        else if (option == PlayerControlOptions.PLAY)
        {
            this.play_img.src = new URL('./resources/images/pause.svg', import.meta.url);
            this.play_img.alt = 'Pause';
        }
    }
}
