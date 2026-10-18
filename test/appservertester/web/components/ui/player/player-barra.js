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

//  video-player: barra do player e estatisticas do fluxo.
//  Metodos do <video-player>, separados por assunto (RELEASE.html, item 2.3.2). Nao e uma classe
//  para instanciar: o video-player.js instala estes metodos no prototipo do VideoPlayer, e
//  'this' e o proprio player. O corpo e o mesmo de antes da divisao.

export class PlayerBarra
{
    // ---- Barra do player (seek de reproducao) ----------------------------

    update_seek()
    {
        const duration = this.manifest?.duration || this.video.duration || 0;
        const ok = !!duration && Number.isFinite(duration);
        if (this.seek_row) this.seek_row.hidden = !ok;
        if (!ok) return;

        const current = this.video.currentTime || 0;
        const ratio = Math.max(0, Math.min(1, current / duration));
        this.seek_fill.style.width = `${ratio * 100}%`;
        this.seek_handle.style.left = `${ratio * 100}%`;
        this.seek_current.textContent = this.format_time(current);
        this.seek_total.textContent = this.format_time(duration);
    }

    seek_to_event(event)
    {
        const duration = this.manifest?.duration || this.video.duration || 0;
        if (!duration || !Number.isFinite(duration)) return;
        const rect = this.seek_bar.getBoundingClientRect();
        const ratio = Math.max(0, Math.min(1, (event.clientX - rect.left) / rect.width));
        this.video.currentTime = ratio * duration;
        this.update_seek();
    }

    // ---- Estatisticas do fluxo (codec, resolucao, audio) do protocolo ----

    update_stats(plan)
    {
        const source = plan?.source || {};
        const set = (id, value) =>
        {
            const el = this.shadowRoot.getElementById(id);
            if (el) el.textContent = (value === undefined || value === null || value === '') ? '—' : value;
        };

        set('stat-vcodec',     source.vcodec ? source.vcodec.toUpperCase() : '—');
        set('stat-resolution', (plan?.width && plan?.height) ? `${plan.width}×${plan.height}` : '—');
        set('stat-fps',        this.format_fps(source.fps));
        set('stat-vbitrate',   this.format_bitrate(source.vbitrate));
        set('stat-pixfmt',     source.pixfmt || '—');
        set('stat-acodec',     source.acodec ? source.acodec.toUpperCase() : 'sem áudio');
        set('stat-achannels',  source.achannels ? this.format_channels(source.achannels) : '—');
        set('stat-asample',    source.asamplerate ? this.format_samplerate(source.asamplerate) : '—');
        set('stat-duration',   plan?.duration ? this.format_time(plan.duration) : '—');

        // So reexibe se o usuario nao tiver fechado o painel (clique fora).
        if (this.stats_panel && !this.stats_dismissed) this.stats_panel.hidden = false;
    }

    // Atualiza apenas os campos que mudam por resolucao/fragmento (resolucao e
    // bitrate). Codec/pixel/fps/audio vem da fonte e sao estaveis. Nao mexe na
    // visibilidade — se o painel estiver aberto, os numeros trocam ao vivo.
    update_track_stats(width, height, bitrate)
    {
        const set = (id, value) =>
        {
            const el = this.shadowRoot.getElementById(id);
            if (el) el.textContent = value;
        };
        if (width && height) set('stat-resolution', `${width}×${height}`);
        const formatted = this.format_bitrate(bitrate);
        if (formatted !== '—') set('stat-vbitrate', formatted);
    }

    // Atualiza o codec exibido no painel para o que esta REALMENTE em reproducao (saida),
    // nao o da fonte. So e chamado quando o HLS/DASH renderiza de fato uma variante.
    set_codec_stats(vcodec, acodec)
    {
        const set = (id, val) => { const el = this.shadowRoot.getElementById(id); if (el && val) el.textContent = val; };
        set('stat-vcodec', vcodec);
        set('stat-acodec', acodec);
    }

    // ---- Feedback da fragmentacao por pista (checklist) -------------------
    // Uma linha por resolucao: aguardando -> fragmentando… -> pronto ✓. A selecao
    // de qualidade so e liberada quando TODAS ficam prontas (ver evento 'done').
}
