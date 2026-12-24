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

//  video-player: cabecalho das faixas: progresso, decorrido, estimativa.
//  Metodos do <video-player>, separados por assunto (RELEASE.html, item 2.3.2). Nao e uma classe
//  para instanciar: o video-player.js instala estes metodos no prototipo do VideoPlayer, e
//  'this' e o proprio player. O corpo e o mesmo de antes da divisao.

export class PlayerFaixas
{
    // ================================================================
    //  Cabecalho das faixas: progresso geral, decorrido e estimativa
    // ================================================================
    //
    //  O DECORRIDO e cronometrado aqui, no cliente, e nao vem do servidor: o servidor so
    //  manda 'elapsed' no fim. Para o numero andar de segundo em segundo enquanto o job
    //  roda, o relogio tem de ser local.
    //
    //  O TOTAL ESTIMADO e uma projecao do ritmo ate agora (decorrido / fracao concluida).
    //  E so isso mesmo: no comeco ela oscila muito, entao a estimativa so aparece depois
    //  de 5% e de 3 segundos. Antes disso mostra "estimando...", que e honesto, em vez de
    //  um numero que muda de minuto para segundo na cara de quem esta olhando.
    //
    //  No fim o cabecalho troca a estimativa pelo tempo MEDIDO que o servidor informou.

    frag_head_mmss(seg)
    {
        if (!isFinite(seg) || seg < 0) return '--:--';
        // Arredonda o TOTAL antes de dividir, e nao cada parte: assim 185.6 s vira
        // 3:06 igual ao "3m 06s" que a linha de conclusao ja mostrava. Truncando os
        // segundos, os dois textos discordavam em 1 s para o mesmo valor.
        const t = Math.round(seg);
        const m = Math.floor(t / 60);
        const s = t % 60;
        return `${m}:${String(s).padStart(2, '0')}`;
    }

    frag_head_iniciar()
    {
        if (!this.frag_head) return;
        this.frag_head_parar();

        this._frag_t0       = performance.now();
        this._frag_pct      = 0;
        this._frag_prontas  = 0;

        this.frag_head.hidden = false;
        this.frag_head.classList.remove('concluido');
        this.frag_head_pct.textContent       = '0%';
        this.frag_head_fill.style.width      = '0%';
        this.frag_head_decorrido.textContent = '0:00';
        this.frag_head_total.textContent     = 'estimando...';

        this._frag_timer = setInterval(() => this.frag_head_tick(), 500);
    }

    frag_head_parar()
    {
        if (this._frag_timer) { clearInterval(this._frag_timer); this._frag_timer = null; }
    }

    frag_head_decorrido_seg()
    {
        return this._frag_t0 ? (performance.now() - this._frag_t0) / 1000 : 0;
    }

    frag_head_tick()
    {
        if (!this.frag_head || this.frag_head.hidden) return;
        const dec = this.frag_head_decorrido_seg();
        this.frag_head_decorrido.textContent = this.frag_head_mmss(dec);

        if (this._frag_pct >= 5 && dec >= 3)
        {
            const total = dec / (this._frag_pct / 100);
            this.frag_head_total.textContent = '~' + this.frag_head_mmss(total);
        }
    }

    // pct: 0..100 geral. Chamado pelos eventos de progresso e de pista concluida.
    frag_head_progresso(pct)
    {
        if (!this.frag_head || this.frag_head.hidden) return;
        // Nunca anda para tras: com progresso por pista o percentual da pista reinicia a
        // cada nova, e o geral voltaria visualmente sem que nada tenha se perdido.
        this._frag_pct = Math.max(this._frag_pct || 0, Math.min(100, Math.max(0, pct)));
        this.frag_head_pct.textContent  = Math.round(this._frag_pct) + '%';
        this.frag_head_fill.style.width = this._frag_pct + '%';
        this.frag_head_tick();
    }

    // Progresso geral a partir do progresso de UMA pista, quando o servidor manda por pista.
    frag_head_progresso_pista(pctPista)
    {
        const total = this._readyTotal || 1;
        const feito = (this._frag_prontas || 0) + Math.min(1, Math.max(0, pctPista / 100));
        this.frag_head_progresso((feito / total) * 100);
    }

    frag_head_pista_pronta()
    {
        this._frag_prontas = (this._frag_prontas || 0) + 1;
        const total = this._readyTotal || 1;
        this.frag_head_progresso((this._frag_prontas / total) * 100);
    }

    // segServidor: o 'elapsed' medido pelo servidor. Sem ele, cai no relogio local.
    frag_head_concluir(segServidor)
    {
        if (!this.frag_head) return;
        this.frag_head_parar();

        const seg = (typeof segServidor === 'number' && segServidor > 0)
                  ? segServidor : this.frag_head_decorrido_seg();

        this.frag_head.classList.add('concluido');
        this.frag_head.hidden = false;
        this.frag_head_pct.textContent       = '100%';
        this.frag_head_fill.style.width      = '100%';
        this.frag_head_decorrido.textContent = this.frag_head_mmss(seg);
        this.frag_head_total.textContent     = 'total';
        this._frag_pct = 100;
    }

    frag_head_interromper(rotulo)
    {
        if (!this.frag_head) return;
        this.frag_head_parar();
        this.frag_head_total.textContent = rotulo || 'interrompido';
    }

    reset_track_progress(total)
    {
        if (this.track_progress) this.track_progress.replaceChildren();
        this._track_rows = {};
        this._readyTotal = total || 0;
        this._readyCount = 0;
    }

    // Cria a linha da pista sob demanda (o checklist se monta pelos eventos SSE:
    // 1 pista no HLS passthrough, N no DASH). Assim casa com o que o server emite.
    ensure_track_row(name, label)
    {
        if (!this.track_progress || (this._track_rows && this._track_rows[name])) return;
        if (!this._track_rows) this._track_rows = {};
        const row = document.createElement('div');
        row.className = 'virtual-track is-pending';
        row.innerHTML =
            `<span class="track-name">${label}</span>` +
            `<span class="track-limit"><i></i></span>` +
            `<span class="track-meta">aguardando</span>` +
            `<span class="track-encoder" hidden></span>`;
        this.track_progress.append(row);
        this._track_rows[name] = row;
    }

    set_track_status(name, status)
    {
        const row = this._track_rows && this._track_rows[name];
        if (!row) return;
        row.classList.remove('is-pending', 'is-active', 'is-done');
        const meta = row.querySelector('.track-meta');
        if (status === 'active')     { row.classList.add('is-active'); if (meta) meta.textContent = 'fragmentando…'; }
        else if (status === 'done')  { row.classList.add('is-done');   if (meta) meta.textContent = 'pronto ✓'; }
        else                         { row.classList.add('is-pending');if (meta) meta.textContent = 'aguardando'; }
        this._readyCount = Object.values(this._track_rows).filter(r => r.classList.contains('is-done')).length;
    }

    // Mostra QUEM codificou a pista: "mf-hw [hardware] NVIDIA H.264 Encoder MFT",
    // "x265 [threads] ...". O degrau entre colchetes vira data-tier, para destacar quando
    // a GPU foi usada -- e deixar visivel quando nao foi.
    set_track_encoder(name, text)
    {
        const row = this._track_rows && this._track_rows[name];
        const el = row && row.querySelector('.track-encoder');
        if (!el) return;
        const a = text.indexOf('['), b = text.indexOf(']', a + 1);
        el.dataset.tier = (a >= 0 && b > a) ? text.slice(a + 1, b) : '';
        el.textContent = `encoder: ${text}`;
        el.hidden = false;
    }

    format_fps(raw)
    {
        if (!raw) return '—';
        const parts = String(raw).split('/');
        if (parts.length === 2)
        {
            const num = parseFloat(parts[0]), den = parseFloat(parts[1]);
            if (den > 0) return `${(num / den).toFixed(2).replace(/\.?0+$/, '')} fps`;
        }
        const value = parseFloat(raw);
        return Number.isFinite(value) ? `${value} fps` : '—';
    }

    format_bitrate(bps)
    {
        const value = Number(bps) || 0;
        if (value <= 0) return '—';
        return value >= 1e6 ? `${(value / 1e6).toFixed(1)} Mb/s` : `${Math.round(value / 1000)} kb/s`;
    }

    format_channels(count)
    {
        const n = Number(count) || 0;
        if (n === 1) return 'Mono';
        if (n === 2) return 'Estéreo';
        return `${n} canais`;
    }

    format_samplerate(hz)
    {
        const value = Number(hz) || 0;
        if (value <= 0) return '—';
        const khz = value / 1000;
        return `${Number.isInteger(khz) ? khz : khz.toFixed(1)} kHz`;
    }
}
