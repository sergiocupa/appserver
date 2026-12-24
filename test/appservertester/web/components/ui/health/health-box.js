//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Painel de saude do servidor, no canto superior direito.
//
//  Le GET /api/health em intervalo. Nao usa EventSource: o painel quer UM numero por
//  segundo, e segurar uma conexao aberta por aba so para isso sai caro. SSE nesta casa e
//  para job longo com progresso.
//
//  Os tres numeros sao do PROCESSO servidor, nao da maquina -- ver health_monitor.h.

const BASE = import.meta.url.replace(/\/[^\/]*$/, '');

const INTERVAL_MS   = 1000;
const INTERVAL_ERROR = 5000;   // servidor fora do ar: espaca as tentativas
const HISTORY      = 30;     // amostras guardadas para a tendencia de blocos vivos

function bytes_human(n)
{
    if (!n && n !== 0) return '--';
    const u = ['B', 'KB', 'MB', 'GB', 'TB'];
    let i = 0, v = Number(n);
    while (v >= 1024 && i < u.length - 1) { v /= 1024; i++; }
    return (v < 10 && i > 0 ? v.toFixed(1) : Math.round(v)) + ' ' + u[i];
}

//  O log do mem_leak_watch e TSV e cada linha traz a pilha inteira da alocacao. As tres
//  primeiras molduras sao sempre o alocador (span_create <- memop_refill <- memop_alloc_raw)
//  e se repetem em todas as linhas -- mostrar isso cru enche a tela sem informar nada.
//  O que interessa e a primeira moldura FORA do xplatbase: e ali que esta o codigo que
//  alocou e nao liberou.
function frames_(site)
{
    // "func+0x12 (caminho:linha) <- func2+0x34 (caminho:linha) <- ..."
    return site.split('<-').map(x => x.trim()).filter(Boolean).map(x =>
    {
        const m = x.match(/^(.+?)\+0x[0-9a-f]+\s*\((.*):(\d+)\)$/i);
        if (!m) return { name: x.replace(/\+0x[0-9a-f]+$/i, ''), file: '', line: '' };
        const path = m[2];
        return {
            name: m[1],
            file: path.split(/[\\/]/).pop(),
            line: m[3],
            xplat: /submodules[\\/]xplatbase/i.test(path)
        };
    });
}

function escapeHtml(t)
{
    return String(t).replace(/[&<>"]/g, c => ({ '&':'&amp;', '<':'&lt;', '>':'&gt;', '"':'&quot;' }[c]));
}

function format_report(txt)
{
    const lines = txt.split('\n').filter(l => l.trim() && !l.startsWith('ts_ms'));
    if (!lines.length) return '<div class="empty">The scan found no candidate.</div>';

    const parts = [];
    for (const l of lines)
    {
        const c = l.split('\t');
        if (c.length < 8) continue;

        const [, level, , , tam, used, age] = c;
        const fr = frames_(c[7]);

        // primeira moldura fora do xplatbase; se nao houver, a primeira depois do alocador
        let target = fr.find(f => f.file && !f.xplat);
        if (!target) target = fr[3] || fr[fr.length - 1];

        const rest = fr.filter(f => f !== target && f.file && !f.xplat)
                        .slice(0, 2).map(f => f.name).join(' <- ');

        parts.push(
            `<div class="item ${level === 'CRITICAL' ? 'crit' : ''}">` +
              `<div class="origin">${escapeHtml(target ? target.name : '(no symbol)')}` +
                (target && target.file ? `<span class="fname">${escapeHtml(target.file)}:${escapeHtml(target.line)}</span>` : '') +
              `</div>` +
              (rest ? `<div class="stack">${escapeHtml(rest)}</div>` : '') +
              `<div class="nums">${escapeHtml(tam)} B &middot; ${escapeHtml(used)} in use &middot; ${escapeHtml(age)} ms</div>` +
            `</div>`);
    }
    return `<div class="summary">${parts.length} ${parts.length === 1 ? "candidate" : "candidates"}</div>` + parts.join('');
}


export class HealthBox extends HTMLElement
{
    #timer   = null;
    #alive   = [];      // historico de blocos vivos
    #peak    = 64 * 1024 * 1024;   // escala da barra de memoria, cresce conforme observado
    #stopped  = false;

    constructor()
    {
        super();
        this.attachShadow({ mode: 'open' });
    }

    async connectedCallback()
    {
        const [html, css] = await Promise.all([
            fetch(`${BASE}/health-box.html`).then(r => r.text()),
            fetch(`${BASE}/health-box.css`).then(r => r.text())
        ]);
        this.shadowRoot.innerHTML = `<style>${css}</style>${html}`;

        const $ = id => this.shadowRoot.getElementById(id);
        this.el = {
            panel: $('panel'), top: $('top'), arrow: $('arrow'), led: $('led'),
            cpuB: $('cpu-bar'), cpuV: $('cpu-value'),
            gpuB: $('gpu-bar'), gpuV: $('gpu-value'),
            memB: $('mem-bar'), memV: $('mem-value'),
            alive: $('alive'), tend: $('tend'), reserved: $('reserved'),
            gpuVideo: $('gpu-video'), gpuVideoLine: $('gpu-video-line'),
            btnScan: $('btn-scan'), scanNotice: $('scan-notice'), log: $('log'),
            leakReason: $('leak-reason'), media: $('media'), mediaLine: $('media-line')
        };

        this.el.top.addEventListener('click', () => this.#toggle());
        this.el.btnScan.addEventListener('click', () => this.#scan());

        this.#cycle();
    }

    disconnectedCallback()
    {
        this.#stopped = true;
        if (this.#timer) { clearTimeout(this.#timer); this.#timer = null; }
    }

    #toggle()
    {
        const closedState = this.el.panel.classList.toggle('closedState');
        this.el.arrow.innerHTML = closedState ? '&#9660;' : '&#9650;';
    }

    async #cycle()
    {
        if (this.#stopped) return;

        let next_ = INTERVAL_MS;
        try
        {
            const r = await fetch('/api/health', { cache: 'no-store' });
            if (!r.ok) throw new Error(`HTTP ${r.status}`);
            this.#paint(await r.json());
            this.el.led.classList.remove('off');
        }
        catch (e)
        {
            this.el.led.classList.add('off');
            this.el.cpuV.textContent = this.el.gpuV.textContent = this.el.memV.textContent = '--';
            next_ = INTERVAL_ERROR;
        }

        this.#timer = setTimeout(() => this.#cycle(), next_);
    }

    #bar(el, pct)
    {
        const p = Math.max(0, Math.min(100, pct));
        el.style.width = p + '%';
        el.classList.toggle('medium', p >= 60 && p < 85);
        el.classList.toggle('high',  p >= 85);
    }

    #paint(d)
    {
        /* ---- CPU ---- */
        this.#bar(this.el.cpuB, d.cpu.percent);
        this.el.cpuV.textContent = d.cpu.percent.toFixed(1) + '%';
        this.el.cpuV.title = `${d.cpu.cores} logical cores`;

        /* ---- GPU ---- */
        if (d.gpu.available)
        {
            this.#bar(this.el.gpuB, d.gpu.percent);
            this.el.gpuV.textContent = d.gpu.percent.toFixed(1) + '%';
            this.el.gpuV.classList.remove('nd');
            this.el.gpuVideoLine.style.display = '';
            this.el.gpuVideo.textContent =
                d.gpu.videoPercent.toFixed(1) + '%' +
                (d.gpu.memoryBytes ? ' / ' + bytes_human(d.gpu.memoryBytes) : '');
        }
        else
        {
            this.#bar(this.el.gpuB, 0);
            this.el.gpuV.textContent = 'n/d';
            this.el.gpuV.classList.add('nd');
            this.el.gpuV.title = 'no GPU source on this platform';
            this.el.gpuVideoLine.style.display = 'none';
        }

        /* ---- Memoria ----
           Nao ha "100%" natural para o RSS de um processo, entao a barra e relativa ao
           MAIOR valor ja visto nesta sessao de painel. Serve para enxergar crescimento,
           que e o que interessa; nao e fracao da RAM da maquina. */
        const rss = Number(d.memory.rssBytes);
        if (rss > this.#peak) this.#peak = rss;
        this.#bar(this.el.memB, (rss / this.#peak) * 100);
        this.el.memV.textContent = bytes_human(rss);
        this.el.memV.title = `observed peak: ${bytes_human(this.#peak)}`;

        /* ---- blocos vivos e tendencia ----
           O numero absoluto conta o processo inteiro e nao diz muito sozinho. O que acusa
           acumulo e a INCLINACAO: subir de forma sustentada com o servidor ocioso. */
        const alive = Number(d.memory.poolLiveBlocks);
        this.el.alive.textContent = alive.toLocaleString('pt-BR');

        this.#alive.push(alive);
        if (this.#alive.length > HISTORY) this.#alive.shift();

        if (this.#alive.length >= 5)
        {
            const delta = alive - this.#alive[0];
            const signal = delta > 0 ? '+' : '';
            this.el.tend.textContent = `(${signal}${delta.toLocaleString('pt-BR')} em ${this.#alive.length}s)`;
            this.el.tend.classList.toggle('up',  delta > 0);
            this.el.tend.classList.toggle('falls', delta < 0);
        }

        this.el.reserved.textContent = bytes_human(d.memory.poolReservedBytes);

        /* ---- media process: its state and how many times it fell ---- */
        const m = d.media;
        this.el.mediaLine.style.display = m ? '' : 'none';
        if (m)
        {
            const i = m.lastIncident;
            this.el.media.textContent = m.mode === 'single' ? 'inside the server'
                : `${m.state}, ${bytes_human(m.rssBytes)}` + (m.failures ? `, ${m.failures} restart(s)` : '');
            this.el.mediaLine.title = i ? `last incident ${i.id}: ${i.cause}; ${i.back} of ${i.sessions} session(s) back` : '';
        }

        /* ---- alarme de vazamento ----
           Vem pronto do servidor: e a leitura barata dos contadores do pool, sem suspender
           thread nenhuma. O botao pisca so para chamar atencao; pagar pela varredura
           detalhada continua sendo escolha de quem esta olhando. */
        this.#alarm(d.leak);

        /* ---- varredura ---- */
        if (!d.leakWatch.available)
        {
            this.el.btnScan.disabled = true;
            this.el.scanNotice.textContent = 'Windows only';
        }
    }

    #alarm(k)
    {
        const b = this.el.btnScan, m = this.el.leakReason;
        b.classList.remove('alarm', 'watch');
        m.classList.remove('alarm', 'watch', 'ok');

        if (!k)
        {
            m.textContent = '';
            return;
        }

        // Janela ainda enchendo: nao ha o que afirmar, e melhor dizer isso do que
        // mostrar um "ok" que ninguem mediu.
        if (k.level === 0 && k.windowSec < 60)
        {
            m.classList.add('ok');
            m.textContent = `measuring the memory floor (${k.windowSec}s de 60s)`;
            return;
        }

        const porMin = Number(k.floorPerMin).toLocaleString('pt-BR');

        if (k.level === 2)
        {
            b.classList.add('alarm');
            m.classList.add('alarm');
            m.textContent = `memory floor rising ${porMin} blocks/min -- memory went in and did not come back`;
            b.title = 'The cheap alarm detected accumulation. Click for the detailed scan.';
        }
        else if (k.level === 1)
        {
            b.classList.add('watch');
            m.classList.add('watch');
            m.textContent = `memory floor rising ${porMin} blocks/min -- watching`;
        }
        else
        {
            m.classList.add('ok');
            m.textContent = `stable floor (${porMin} blocks/min at ${k.windowSec}s)`;
        }
    }

    //  Pede confirmacao de proposito. A varredura suspende as threads uma a uma, o que a
    //  Microsoft documenta como arriscado fora de um depurador. Medido aqui: num processo
    //  saudavel ela volta em ~0,4 s e o servidor continua atendendo; num processo com DUAS
    //  instancias do xplatbase (ver health_controller.c) ela travou o servidor de vez.
    async #scan()
    {
        const ok = confirm(
            'The scan suspends the server threads one by one to walk the pool.\n\n' +
            'In a healthy process it returns in less than a second. If there is more than one\n' +
            'xplatbase instance in the process, it has already hung the server under test.\n\n' +
            'Continue?');
        if (!ok) return;

        this.el.btnScan.disabled = true;
        this.el.scanNotice.textContent = 'scanning...';
        this.el.log.textContent = '';
        try
        {
            const r = await fetch('/api/health/leak-scan', { method: 'POST' });
            const d = await r.json();

            if (d.ran)
            {
                this.el.log.innerHTML = format_report(d.log);
                this.el.panel.classList.add('wide');
            }
            else
            {
                this.el.log.textContent =
                      'The scan ran, but no text came from mem_leak_watch.log.\n'
                    + 'It sits NEXT TO THE EXECUTABLE (x64/Debug), not in the working directory.';
            }
            this.el.scanNotice.textContent = d.ran ? `${bytes_human(d.bytes)} of log` : '';
        }
        catch (e)
        {
            this.el.scanNotice.textContent = 'failed';
        }
        this.el.btnScan.disabled = false;
    }
}

customElements.define('health-box', HealthBox);
