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

//  video-player: volume.
//  Metodos do <video-player>, separados por assunto (RELEASE.html, item 2.3.2). Nao e uma classe
//  para instanciar: o video-player.js instala estes metodos no prototipo do VideoPlayer, e
//  'this' e o proprio player. O corpo e o mesmo de antes da divisao.

export class PlayerVolume
{
    // ================================================================
    //  Volume
    // ================================================================
    //
    //  O <video> nao tem o atributo controls, entao nada disso vem de graca: mudo, barra,
    //  teclas e a memoria entre visitas sao daqui.
    //
    //  Guardar em localStorage vale a pena porque a alternativa e o video voltar a tocar
    //  no volume cheio toda vez que a pagina recarrega. O acesso vai em try/catch: em aba
    //  anonima, com dados do site bloqueados, o proprio LEITOR lanca excecao -- nao basta
    //  tratar o valor ausente.

    volume_apply(v, also_unmute)
    {
        const vol = Math.min(1, Math.max(0, v));
        this.video.volume = vol;
        // Mexer na barra e um pedido de som: sair do mudo junto e o que se espera.
        if (also_unmute !== false && vol > 0) this.video.muted = false;
        if (vol === 0) this.video.muted = true;
        this.volume_save();
        // Sincroniza AQUI, e nao so pelo volumechange: o evento e assincrono e, se o
        // elemento de video for recriado, o ouvinte fica preso no antigo. Chamar direto
        // garante que a barra e o icone acompanham sempre.
        this.volume_sync();
    }

    volume_step(d)
    {
        const base = this.video.muted ? 0 : this.video.volume;
        this.volume_apply(base + d);
    }

    mute_toggle()
    {
        // Sair do mudo com o volume em zero nao devolveria som nenhum: restaura o ultimo
        // valor audivel, ou meio volume se nunca houve um.
        if (this.video.muted)
        {
            this.video.muted = false;
            if (this.video.volume === 0) this.video.volume = this._vol_previous || 0.5;
        }
        else
        {
            if (this.video.volume > 0) this._vol_previous = this.video.volume;
            this.video.muted = true;
        }
        this.volume_save();
        this.volume_sync();
    }

    volume_sync()
    {
        const muted = this.video.muted || this.video.volume === 0;
        const vol  = muted ? 0 : this.video.volume;

        if (this.volume_slider)
        {
            this.volume_slider.value = Math.round(vol * 100);
            this.volume_slider.style.setProperty('--vol-pct', Math.round(vol * 100) + '%');
        }
        if (this.mute_btn)
        {
            const level = muted ? 'muted' : (vol < 0.5 ? 'low' : 'high');
            this.mute_btn.dataset.level = level;
            this.mute_btn.setAttribute('aria-pressed', muted ? 'true' : 'false');
            this.mute_btn.setAttribute('aria-label', muted ? 'Unmute' : 'Muted');
            this.mute_btn.title = muted ? 'Unmute (M)' : 'Mute (M)';
        }
    }

    volume_save()
    {
        try
        {
            localStorage.setItem('vp.volume', String(this.video.volume));
            localStorage.setItem('vp.muted',  this.video.muted ? '1' : '0');
        }
        catch { /* sem armazenamento: o volume vale so para esta visita */ }
    }

    volume_restore()
    {
        let vol = 1, muted = false;
        try
        {
            const v = localStorage.getItem('vp.volume');
            const m = localStorage.getItem('vp.muted');
            if (v !== null && isFinite(parseFloat(v))) vol = Math.min(1, Math.max(0, parseFloat(v)));
            if (m !== null) muted = (m === '1');
        }
        catch { /* idem */ }

        this.video.volume = vol;
        this.video.muted  = muted;
        this._vol_previous = vol > 0 ? vol : 0.5;
        this.volume_sync();
    }
}
