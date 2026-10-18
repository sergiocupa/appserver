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

import { PlayerControlOptions } from './player-opcoes.js';

export class PlayerRecuperacao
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
    rede_viva()
    {
        const f = this._frag_carga;
        if (f && f.stats && f.stats.loaded > (this._frag_bytes || 0))
        {
            this._frag_bytes = f.stats.loaded;
            this._rede_viva = Date.now();
        }
        return Date.now() - (this._rede_viva || 0) < 4000;
    }

    // Rede lenta com um segmento de qualidade alta em carga. O hls.js so abandona um download
    // lento DURANTE a reproducao; parado e sem dado nenhum, ele espera o segmento inteiro
    // (medido: 30 s a 100 KB/s para um segmento de 1080p). Aqui a taxa do proprio download
    // escolhe a qualidade que cabe nela e a carga recomeca dali. Uma vez por espera.
    rebaixar_qualidade()
    {
        const f = this._frag_carga, st = f && f.stats;
        if (!this.hls || !st || !st.loading || !(st.loaded > 0)) return;
        const dt = (performance.now() - st.loading.start) / 1000;
        if (!(dt >= 1)) return;
        const bps = st.loaded * 8 / dt;
        const niveis = this.hls.levels || [];
        let alvo = 0;
        for (let i = 0; i < niveis.length; i++) if (niveis[i].bitrate <= bps * 0.7) alvo = i;   // niveis em ordem crescente
        const atual = (typeof f.level === 'number') ? f.level : this.hls.loadLevel;
        this._rebaixou = true;
        if (alvo >= atual) return;   // a qualidade em carga ja cabe: e so esperar
        console.warn(`[player] rede lenta (${Math.round(bps / 1000)} kbps): qualidade ${niveis[atual] ? niveis[atual].height : '?'}p -> ${niveis[alvo].height}p`);
        try { this.hls.bandwidthEstimate = bps; } catch {}
        this.hls.stopLoad();
        this.hls.nextLoadLevel = alvo;
        this.hls.startLoad(this.video.currentTime);
    }

    // Segundos ja baixados a partir da posicao atual (0 se a posicao esta num buraco).
    buffer_a_frente()
    {
        // DASH com o audio em faixa propria: enquanto o video nao recebeu dados, o 'buffered' do
        // elemento lista so o audio (medido a 100 KB/s: 4,9 s "prontos" e o aviso sumia 3,5 s
        // antes do primeiro quadro). Vale a faixa MAIS ATRASADA.
        if (this._dash && this._dashActive)
        {
            try
            {
                const frente = ['video', 'audio'].filter(tipo => !!this._dash.getCurrentTrackFor(tipo))
                                                 .map(tipo => this._dash.getBufferLength(tipo) || 0);
                if (frente.length) return Math.min(...frente);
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
        this._tentativas = 0;
        this._quer_tocar = false;
        this._esperando  = false;   // em espera de buffer minimo: o video esta pausado POR NOS
        // Intencao de tocar: liga quando o video toca de fato; so a pausa/parada do usuario e
        // o FIM real desligam. Um erro fatal de rede encerra o fluxo de midia e o navegador
        // dispara 'ended' no meio do video (medido: pausado em 180 s de 230 s) -- sem isto a
        // recuperacao baixava o trecho e o video ficava parado esperando o play.
        this.video.addEventListener('playing', () =>
        {
            this._quer_tocar = true;
            if (!this._tentativas) { this._pos_retomar = 0; this._kbps_retomar = 0; }   // voltou a tocar: o guardado ja serviu
        });
        this.video.addEventListener('ended', () =>
        {
            // Fim REAL pela duracao do manifesto: a do elemento de video pode ter sido truncada
            // no ponto em que o fluxo foi encerrado pelo erro.
            const d = this.duracao_total();
            if (!(d > 0) || this.video.currentTime >= d - 1) this._quer_tocar = false;
        });
        // Vigia: o 'waiting' nem sempre chega (salto para trecho nao baixado com o servidor
        // fora: 20 s parado sem aviso, medido). Querendo tocar, sem dado e o tempo parado por
        // mais de 1,5 s: entra na espera de buffer.
        let ultimo_t = -1, parado_desde = 0;
        this._buf_vigia = setInterval(() =>
        {
            const v = this.video;
            const t = v.currentTime, andou = t !== ultimo_t;
            ultimo_t = t;
            if (this._esperando) { parado_desde = 0; return; }   // a espera tem o proprio relogio
            // Logo depois de retomar o primeiro play() pode se perder na reacomodacao do
            // player no ponto do salto: insiste por alguns segundos enquanto houver dado.
            if (this._retomar_ate > Date.now() && this._quer_tocar && v.paused && v.readyState >= 3) v.play().catch(() => {});
            // Tocando de novo (a rede voltou com o video ja em reproducao: nenhum 'playing'
            // chega para esconder o aviso).
            if (andou && !v.paused && this.buffering_box && !this.buffering_box.hidden
                && !this.buffering_box.classList.contains('is-failed')) this.buffering_esconder();
            const travado = this._fonte && this._quer_tocar && !andou && v.readyState < 3;
            if (!travado) { parado_desde = 0; return; }
            if (!parado_desde) parado_desde = Date.now();
            else if (Date.now() - parado_desde > 1500 && this.buffering_box && this.buffering_box.hidden) this.esperar_buffer();
        }, 1000);
        const travou = () =>
        {
            if (this.video.paused || this.video.ended) return;
            clearTimeout(this._buf_atraso);
            // atraso curto: um 'waiting' de 100 ms (troca de segmento) nao pisca a tela nem pausa
            this._buf_atraso = setTimeout(() => { if (this.video.readyState < 3) this.esperar_buffer(); }, 400);
        };
        // Durante a espera o video esta pausado por nos: 'pause'/'seeked' nao escondem o aviso.
        // Nem durante a recuperacao: reabrir a fonte desmonta a midia ('pause', 'emptied') e o
        // aviso sumia por ~4 s no meio do "Reconectando" (medido). Ali so esconde quem toca.
        const esconder = (ev) =>
        {
            if (this._esperando) return;
            if (this._tentativas > 0 && ev && ev.type !== 'playing' && ev.type !== 'canplaythrough') return;
            this.buffering_esconder();
        };
        this.video.addEventListener('waiting', travou);
        this.video.addEventListener('stalled', travou);
        ['playing', 'pause', 'seeked', 'ended', 'emptied', 'canplaythrough'].forEach(ev => this.video.addEventListener(ev, esconder));

        this._on_offline = () =>
        {
            if (this._fonte) this.buffering_mostrar('Sem conexão com a rede. A reprodução continua assim que ela voltar…');
        };
        this._on_online = () =>
        {
            if (!this._fonte) return;
            this.buffering_mostrar('Conexão restabelecida. Retomando…');
            this._tentativas = 0;
            this.retomar_carga();
        };
        window.addEventListener('offline', this._on_offline);
        window.addEventListener('online', this._on_online);
        if (this.buffering_retry) this.buffering_retry.addEventListener('click', () => { this._tentativas = 0; this.reabrir_fonte('pedido do usuario'); });
    }

    // Abertura de um video: o aviso entra logo, sem esperar o vigia notar a tela parada (ele
    // leva ~2 s -- medido: 2 s de tela preta sem aviso). 400 ms de folga para a rede rapida
    // nao piscar o aviso; some sozinho quando a imagem aparece ('playing').
    aviso_de_abertura()
    {
        clearTimeout(this._buf_atraso);
        this._buf_atraso = setTimeout(() =>
        {
            if (this._fonte && this._quer_tocar && this.video.readyState < 3) this.buffering_mostrar();
        }, 400);
    }

    // Travou ou acabou de se recuperar com a intencao de tocar: pausa e espera o buffer minimo.
    // Sem a intencao (video parado pelo usuario), so mostra o aviso.
    esperar_buffer(texto)
    {
        if (this._fonte && this._quer_tocar && !this._esperando)
        {
            this._esperando = true;
            this._rebaixou = false;
            this._espera_inicio = Date.now();
            if (!this.video.paused) this.video.pause();
        }
        this.buffering_mostrar(texto);
    }

    // Buffer suficiente: volta a tocar.
    concluir_espera()
    {
        this._esperando = false;
        this._retomar_ate = Date.now() + 8000;
        this.video.play().catch(() => {});
        this.buffering_esconder();
    }

    // Mostra o aviso. 'texto' e a mensagem do momento (falha, nova tentativa, rede de volta);
    // sem ele, o relogio abaixo escolhe: progresso do buffer, ha quanto tempo sem resposta.
    buffering_mostrar(texto)
    {
        if (!this.buffering_box) return;
        this.buffering_box.classList.remove('is-failed');
        if (this.buffering_retry) this.buffering_retry.hidden = true;
        this._buf_msg = texto || null;
        if (this.buffering_box.hidden) this._buf_desde = Date.now();   // "ha N s" conta do primeiro aviso
        this.buffering_box.hidden = false;

        const tique = () =>
        {
            if (this.buffering_box.classList.contains('is-failed')) return;
            const s = Math.round((Date.now() - this._buf_desde) / 1000);
            const frente = this.buffer_a_frente(), minimo = this.buffer_minimo();
            const viva = this.rede_viva();
            if (this._esperando)
            {
                if (!this._quer_tocar) { this._esperando = false; this.buffering_esconder(); return; }   // o usuario parou
                const d = this.duracao_total();
                const ate_o_fim = d > 0 && this.video.currentTime + frente >= d - 0.5;
                // 30 s de espera com pelo menos 1 s: rede lenta demais para o minimo -- toca o que tem
                const cansou = Date.now() - this._espera_inicio > 30000 && frente >= 1;
                // folga de 50 ms: um segmento "de 4 s" tem 3,999 s (arredondamento dos quadros), e
                // sem ela a tela mostrava "4,0 s de 4 s" e esperava o segmento seguinte (medido: +6 s)
                if (frente >= minimo - 0.05 || ate_o_fim || cansou) { this.concluir_espera(); return; }
                // (vale tambem com um resto de buffer: depois de uma queda sobraram 3,1 s e o hls.js
                // foi buscar o segmento seguinte em 1080p -- 25 s parado a 100 KB/s, medido)
                if (!this._rebaixou && frente < minimo - 0.05 && viva && Date.now() - this._espera_inicio > 4000) this.rebaixar_qualidade();
            }
            // PRIMEIRA carga (o video ainda nao tocou, entao nao ha "espera" em curso). Se o
            // hls.js comeca por uma qualidade pesada demais para a rede -- estimativa de banda
            // otimista, ou o primeiro pedaco veio do cache -- ele baixa o segmento inteiro antes
            // de mostrar qualquer coisa (medido: 20,7 s ate a primeira imagem a 100 KB/s com o
            // primeiro segmento em 1080p). Mesma saida da espera: a taxa do download escolhe.
            else if (this.hls && !this._rebaixou && frente < 0.05 && viva && s >= 4) this.rebaixar_qualidade();
            let txt;
            if (navigator.onLine === false)
                txt = s >= 3 ? `Sem conexão com a rede há ${s} s. Aguardando a rede voltar…` : 'Sem conexão com a rede…';
            else if (this._esperando && frente > 0.05)
                txt = `Carregando… ${frente.toFixed(1).replace('.', ',')} s de ${minimo} s`;
            else if (this._buf_msg)
                txt = this._buf_msg;
            else if (s >= 6 && viva)
                txt = `Rede lenta. Carregando há ${s} s…`;
            else if (s >= 6)
                txt = `Sem resposta da rede há ${s} s. Tentando reconectar…`;
            else
                txt = 'Carregando…';
            this.buffering_text.textContent = txt;
            // Sem dado nenhum E sem bytes chegando: pede a carga de novo a cada 5 s.
            if (s >= 6 && frente < 0.05 && !viva && navigator.onLine !== false && Date.now() - (this._buf_pediu || 0) > 5000)
            {
                this._buf_pediu = Date.now();
                this.retomar_carga();
            }
        };
        tique();
        clearInterval(this._buf_relogio);
        this._buf_relogio = setInterval(tique, 500);
    }

    buffering_esconder()
    {
        clearTimeout(this._buf_atraso);
        clearInterval(this._buf_relogio);
        this._buf_msg = null;
        if (this.buffering_box && !this.buffering_box.classList.contains('is-failed')) this.buffering_box.hidden = true;
    }

    buffering_falhou(texto)
    {
        clearTimeout(this._buf_atraso);
        clearInterval(this._buf_relogio);
        this._esperando = false;
        if (!this.buffering_box) return;
        this.buffering_box.classList.add('is-failed');
        this.buffering_text.textContent = texto;
        if (this.buffering_retry) this.buffering_retry.hidden = false;
        this.buffering_box.hidden = false;
    }

    // Chegou segmento: se estava se recuperando, zera as tentativas e passa a esperar o buffer
    // minimo (que retoma a reproducao quando era para estar tocando).
    segmento_chegou()
    {
        const recuperando = this._tentativas > 0 || (this.buffering_box && !this.buffering_box.hidden);
        this._tentativas = 0;
        this._rede_viva = Date.now();
        if (!recuperando) return;
        if (this.buffering_box) this.buffering_box.classList.remove('is-failed');
        if (this._quer_tocar) this.esperar_buffer();
        else this.buffering_esconder();
    }

    // Duracao do conteudo pelo manifesto (HLS: a playlist da variante; DASH: o MPD).
    duracao_total()
    {
        try
        {
            if (this.hls && this.hls.levels && this.hls.levels.length)
            {
                const nivel = this.hls.levels[this.hls.currentLevel >= 0 ? this.hls.currentLevel : 0];
                if (nivel && nivel.details && nivel.details.totalduration > 0) return nivel.details.totalduration;
            }
            if (this._dash) { const d = this._dash.duration(); if (d > 0) return d; }
        }
        catch {}
        return this.video.duration;
    }

    // Pede ao player que volte a baixar a partir da posicao atual (depois de rede caida).
    retomar_carga()
    {
        try
        {
            if (this.hls) this.hls.startLoad(this.video.currentTime || -1);
            if (this._dash && this.video.paused === false) this.video.play().catch(() => {});
        }
        catch {}
    }

    // Espera crescente: 1, 2, 4, 8, 10, 10 s... ate RECUPERACAO_MAX tentativas.
    agendar_recuperacao(motivo, acao)
    {
        const MAX = 8;
        this._tentativas = (this._tentativas || 0) + 1;
        if (this._tentativas > MAX)
        {
            this.buffering_falhou(`Não foi possível continuar a reprodução (${motivo}).`);
            return;
        }
        const espera = Math.min(1000 * Math.pow(2, this._tentativas - 1), 10000);
        this.buffering_mostrar(`${motivo}. Nova tentativa em ${Math.round(espera / 1000)} s (${this._tentativas}/${MAX})…`);
        clearTimeout(this._rec_timer);
        this._rec_timer = setTimeout(() =>
        {
            // Sem rede, nao adianta tentar: o 'online' retoma sozinho.
            if (navigator.onLine === false) { this.buffering_mostrar(); return; }
            this.buffering_mostrar(`Reconectando (${this._tentativas}/${MAX})…`);
            acao();
        }, espera);
    }

    // Reabre a fonte atual na mesma posicao (erro que o proprio player nao recupera).
    reabrir_fonte(motivo)
    {
        if (!this._fonte) return;
        console.warn('[player] reabrindo a fonte:', motivo);
        const { protocol, url } = this._fonte;
        // A posicao e guardada ANTES: o open_* destroi o player antigo e, com a midia
        // desanexada, o currentTime ja e 0 quando ele tenta preservar.
        // E vale ate a reproducao voltar: se a reabertura tambem falha (rede ainda fora), a
        // midia ja esta zerada na tentativa seguinte (medido no DASH: depois de 28 s sem rede
        // o video recomecava do zero em vez de voltar aos 47 s).
        const pos = Math.max(this.video.currentTime || 0, this._pos_retomar || 0);
        this._pos_retomar = pos;
        if (protocol === 'dash')
        {
            // Taxa medida ate a queda (fica guardada entre as tentativas, como a posicao).
            let kbps = 0;
            try { kbps = this._dash ? (this._dash.getAverageThroughput('video') || 0) : 0; } catch {}
            if (kbps > 0) this._kbps_retomar = kbps;
            this.open_dash(url, pos, this._tentativas > 0 ? { kbps: this._kbps_retomar || 0 } : null);
        }
        else this.open_hls(url, pos);
    }

    hls_erro(data)
    {
        if (!data) return;
        if (!data.fatal)
        {
            // Nao fatal: o hls.js tenta sozinho. So o buffer parado merece aviso na tela.
            if (data.details === window.Hls.ErrorDetails.BUFFER_STALLED_ERROR && !this.video.paused) this.buffering_mostrar();
            return;
        }
        console.warn('[player] erro fatal no HLS:', data.type, data.details);
        const T = window.Hls.ErrorTypes;
        if (data.type === T.NETWORK_ERROR)
        {
            this.agendar_recuperacao('Falha de rede', () => { if (this.hls) this.hls.startLoad(this.video.currentTime || -1); });
        }
        else if (data.type === T.MEDIA_ERROR)
        {
            // Erro de decodificacao: recover; repetido em seguida, troca o codec de audio e tenta de novo.
            const agora = Date.now();
            if (this._ultimo_media_erro && agora - this._ultimo_media_erro < 3000) { try { this.hls.swapAudioCodec(); } catch {} }
            this._ultimo_media_erro = agora;
            this.agendar_recuperacao('Erro ao decodificar', () => { if (this.hls) this.hls.recoverMediaError(); });
        }
        else
        {
            this.agendar_recuperacao('Erro no player', () => this.reabrir_fonte(data.details));
        }
    }

    // Rede que caiu de repente + salto: o dash.js abandona o segmento pesado que cobre a
    // posicao do salto e, por estar "em busca", NAO o pede de novo na qualidade menor -- segue
    // para o seguinte, e a reproducao comeca ate um segmento adiante (medido: salto para 205 s
    // comecou em 208 s; o pedido foi segmento 51 em 1080p, abandono, segmento 52 em 480p).
    // Aqui o mesmo ponto e pedido outra vez: a qualidade ja foi rebaixada pelo abandono.
    dash_abandonou(e)
    {
        const r = e && e.request;
        if (!this._dash || !r || r.mediaType !== 'video' || r.type !== 'MediaSegment') return;
        const t = this.video.currentTime;
        if (!(t >= r.startTime - 0.05 && t < r.startTime + r.duration)) return;   // nao e o da posicao atual
        let frente = 0;
        try { frente = this._dash.getBufferLength('video') || 0; } catch {}
        if (frente > 0.1) return;                                                 // ja ha imagem ali
        // No maximo uma vez por qualidade: na menor o dash.js nao abandona mais.
        if (this._reseek_seg !== r.index) { this._reseek_seg = r.index; this._reseek_n = 0; }
        if (++this._reseek_n > 6) return;
        console.warn(`[player] segmento ${r.index} abandonado na posicao do salto: pedindo de novo em ${t.toFixed(2)} s`);
        clearTimeout(this._dash_reseek);
        this._dash_reseek = setTimeout(() =>
        {
            // +10 ms: buscar EXATAMENTE a posicao atual e ignorado pelo dash.js (medido)
            if (this._dash && Math.abs(this.video.currentTime - t) < 0.5) { try { this._dash.seek(t + 0.01); } catch {} }
        }, 0);
    }

    dash_erro(e)
    {
        const erro = (e && e.error) || e || {};
        console.warn('[player] erro no DASH:', erro.code, erro.message);
        // O dash.js desistiu de baixar, mas o que ja esta no buffer continua tocando. Reabrir
        // agora jogaria esse trecho fora (medido: a imagem sumia com 16 s ainda prontos), entao
        // a reabertura espera o buffer acabar.
        clearTimeout(this._dash_adia);
        const tenta = () =>
        {
            if (!this._dash) return;
            if (!this.video.paused && this.buffer_a_frente() > 1.5) { this._dash_adia = setTimeout(tenta, 500); return; }
            this.agendar_recuperacao(navigator.onLine === false ? 'Sem conexão' : 'Falha ao carregar o vídeo', () => this.reabrir_fonte(`dash ${erro.code}`));
        };
        tenta();
    }

    disconnectedCallback()
    {
        if (this._on_offline) window.removeEventListener('offline', this._on_offline);
        if (this._on_online)  window.removeEventListener('online', this._on_online);
        clearTimeout(this._rec_timer); clearTimeout(this._dash_adia); clearInterval(this._buf_relogio); clearTimeout(this._buf_atraso); clearInterval(this._buf_vigia);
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
