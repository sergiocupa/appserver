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

export class PlayerTracks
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

    frag_head_start()
    {
        if (!this.frag_head) return;
        this.frag_head_stop();

        this._frag_t0       = performance.now();
        this._frag_pct      = 0;
        this._frag_ready  = 0;

        this.frag_head.hidden = false;
        this.frag_head.classList.remove('finished');
        this.frag_head_pct.textContent       = '0%';
        this.frag_head_fill.style.width      = '0%';
        this.frag_head_elapsed.textContent = '0:00';
        this.frag_head_total.textContent     = 'estimating...';

        this._frag_timer = setInterval(() => this.frag_head_tick(), 500);
    }

    frag_head_stop()
    {
        if (this._frag_timer) { clearInterval(this._frag_timer); this._frag_timer = null; }
    }

    frag_head_elapsed_sec()
    {
        return this._frag_t0 ? (performance.now() - this._frag_t0) / 1000 : 0;
    }

    frag_head_tick()
    {
        if (!this.frag_head || this.frag_head.hidden) return;
        const dec = this.frag_head_elapsed_sec();
        this.frag_head_elapsed.textContent = this.frag_head_mmss(dec);

        if (this._frag_pct >= 5 && dec >= 3)
        {
            const total = dec / (this._frag_pct / 100);
            this.frag_head_total.textContent = '~' + this.frag_head_mmss(total);
        }
    }

    // pct: 0..100 geral. Chamado pelos eventos de progresso e de pista concluida.
    frag_head_progress(pct)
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
    frag_head_track_progress(pctTrack)
    {
        const total = this._readyTotal || 1;
        const feito = (this._frag_ready || 0) + Math.min(1, Math.max(0, pctTrack / 100));
        this.frag_head_progress((feito / total) * 100);
    }

    frag_head_track_ready()
    {
        this._frag_ready = (this._frag_ready || 0) + 1;
        const total = this._readyTotal || 1;
        this.frag_head_progress((this._frag_ready / total) * 100);
    }

    // segServidor: o 'elapsed' medido pelo servidor. Sem ele, cai no relogio local.
    frag_head_finish(segServer)
    {
        if (!this.frag_head) return;
        this.frag_head_stop();

        const seg = (typeof segServer === 'number' && segServer > 0)
                  ? segServer : this.frag_head_elapsed_sec();

        this.frag_head.classList.add('finished');
        this.frag_head.hidden = false;
        this.frag_head_pct.textContent       = '100%';
        this.frag_head_fill.style.width      = '100%';
        this.frag_head_elapsed.textContent = this.frag_head_mmss(seg);
        this.frag_head_total.textContent     = 'total';
        this._frag_pct = 100;
    }

    frag_head_interrupt(label)
    {
        if (!this.frag_head) return;
        this.frag_head_stop();
        this.frag_head_total.textContent = label || 'interrupted';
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
            `<span class="track-meta">waiting</span>` +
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
        if (status === 'active')     { row.classList.add('is-active'); if (meta) meta.textContent = 'fragmenting…'; }
        else if (status === 'done')  { row.classList.add('is-done');   if (meta) meta.textContent = 'ready ✓'; }
        else                         { row.classList.add('is-pending');if (meta) meta.textContent = 'waiting'; }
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
        if (n === 2) return 'Stereo';
        return `${n} channels`;
    }

    format_samplerate(hz)
    {
        const value = Number(hz) || 0;
        if (value <= 0) return '—';
        const khz = value / 1000;
        return `${Number.isInteger(khz) ? khz : khz.toFixed(1)} kHz`;
    }
}
