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


import { PlayerControlOptions } from './player-options.js';
import { PlayerTransport } from './player-transport.js';
import { PlayerLive } from './player-live.js';
import { PlayerInput } from './player-input.js';
import { PlayerSessions } from './player-sessions.js';
import { PlayerLibrary } from './player-library.js';
import { PlayerBar } from './player-bar.js';
import { PlayerVolume } from './player-volume.js';
import { PlayerFullscreen } from './player-fullscreen.js';
import { PlayerTracks } from './player-tracks.js';
import { PlayerRecovery } from './player-recovery.js';

export { PlayerControlOptions };   // continua exportado daqui, como antes da divisao

// O <video-player> e dividido por assunto (RELEASE.html, item 2.3.2): este arquivo tem o nucleo
// (construtor, montagem, eventos do <video>), e cada assunto -- transporte, ao vivo, entrada,
// sessoes, biblioteca, barra, volume, tela cheia, faixas, recuperacao -- fica num player-*.js,
// como uma classe so de metodos, instalada no prototipo logo abaixo da classe. Antes era um
// arquivo so de 2.991 linhas.

export class VideoPlayer extends HTMLElement
{
    VIDEO_URL_DEMO = "https://samplelib.com/lib/preview/mp4/sample-5s.mp4"; // 5 segundos, H.264 MP4

    video = null;
    object_url = null;
    hls = null;

    constructor()
    {
        super();
        this.attachShadow({ mode: 'open' });
    }


    async connectedCallback()
    {
        const html_url = new URL('./video-player.html', import.meta.url);
        const css_url  = new URL('./video-player.css', import.meta.url);
        // no-store: garante HTML/CSS sempre frescos (evita ver versao antiga em cache apos editar).
        const html     = await fetch(html_url, { cache: 'no-store' }).then(r => r.text());
        const css      = await fetch(css_url,  { cache: 'no-store' }).then(r => r.text());

        this.shadowRoot.innerHTML = `<style>${css}</style>${html}`;

        this.video                 = this.shadowRoot.querySelector('#player');
        this.source_button         = this.shadowRoot.querySelector('#player-open-file');
        this.frag_start_btn        = this.shadowRoot.querySelector('#frag-start');
        this.frag_hint             = this.shadowRoot.querySelector('#frag-hint');
        this.file_input            = this.shadowRoot.querySelector('#player-file');
        this.status_field           = this.shadowRoot.querySelector('#processing-status');
        this.frag_time              = this.shadowRoot.querySelector('#frag-time');
        this.mute_btn               = this.shadowRoot.querySelector('#mute');
        this.volume_slider          = this.shadowRoot.querySelector('#volume');
        this.player_shell           = this.shadowRoot.querySelector('#player-shell');
        this.fullscreen_btn         = this.shadowRoot.querySelector('#fullscreen');
        this.buffering_box          = this.shadowRoot.querySelector('#buffering');
        this.buffering_text         = this.shadowRoot.querySelector('#buffering-text');
        this.buffering_retry        = this.shadowRoot.querySelector('#buffering-retry');
        this.frag_head              = this.shadowRoot.querySelector('#frag-head');
        this.frag_head_pct          = this.shadowRoot.querySelector('#frag-head-pct');
        this.frag_head_fill         = this.shadowRoot.querySelector('#frag-head-fill');
        this.frag_head_elapsed    = this.shadowRoot.querySelector('#frag-head-elapsed');
        this.frag_head_total        = this.shadowRoot.querySelector('#frag-head-total');
        this.session_select         = this.shadowRoot.querySelector('#session-select');
        this.session_new_btn        = this.shadowRoot.querySelector('#session-new');
        this.library_list           = this.shadowRoot.querySelector('#library-list');
        this.library_empty          = this.shadowRoot.querySelector('#library-empty');
        this.library_refresh_btn    = this.shadowRoot.querySelector('#library-refresh');
        this.session_name_field     = this.shadowRoot.querySelector('#session-name');
        this.session_delete_btn     = this.shadowRoot.querySelector('#session-delete');
        this.session_cancel_btn     = this.shadowRoot.querySelector('#session-cancel');
        this.session_info           = this.shadowRoot.querySelector('#session-info');
        this.in_device              = this.shadowRoot.querySelector('#in-device');
        this.in_codec               = this.shadowRoot.querySelector('#in-codec');
        this.in_resolution          = this.shadowRoot.querySelector('#in-resolution');
        this.in_fps                 = this.shadowRoot.querySelector('#in-fps');
        this.in_note                = this.shadowRoot.querySelector('#in-note');
        this.out_codec              = this.shadowRoot.querySelector('#out-codec');
        this.out_resolution         = this.shadowRoot.querySelector('#out-resolution');
        this.out_fps                = this.shadowRoot.querySelector('#out-fps');
        this.out_bitrate            = this.shadowRoot.querySelector('#out-bitrate');
        this.out_cut                = this.shadowRoot.querySelector('#out-cut');
        this.cut_dialog             = this.shadowRoot.querySelector('#cut-dialog');
        this.out_note               = this.shadowRoot.querySelector('#out-note');
        this.resolution_select      = this.shadowRoot.querySelector('#hls-resolution');
        this.progress_wrap          = this.shadowRoot.querySelector('#hls-progress');
        this.progress_bar           = this.shadowRoot.querySelector('#progress-bar');
        this.progress_fill          = this.shadowRoot.querySelector('#progress-fill');
        this.progress_ticks         = this.shadowRoot.querySelector('#progress-ticks');
        this.progress_tooltip       = this.shadowRoot.querySelector('#progress-tooltip');
        this.fragment_counter       = this.shadowRoot.querySelector('#fragment-counter');
        this.seek_row               = this.shadowRoot.querySelector('#player-seek');
        this.seek_bar               = this.shadowRoot.querySelector('#seek-bar');
        this.seek_fill              = this.shadowRoot.querySelector('#seek-fill');
        this.seek_handle            = this.shadowRoot.querySelector('#seek-handle');
        this.seek_current           = this.shadowRoot.querySelector('#seek-current');
        this.seek_total             = this.shadowRoot.querySelector('#seek-total');
        this.stats_panel            = this.shadowRoot.querySelector('#video-stats');
        this.stage_el               = this.shadowRoot.querySelector('.stage');
        this.track_progress         = this.shadowRoot.querySelector('#track-progress');
        this.protocol_select        = this.shadowRoot.querySelector('#protocol');
        this.convert_link           = this.shadowRoot.querySelector('#convert-link');
        this.webrtc_group           = this.shadowRoot.querySelector('#webrtc-group');
        this.webrtc_rx_mode         = this.shadowRoot.querySelector('#webrtc-rx-mode');
        this.webrtc_rx_codec        = this.shadowRoot.querySelector('#webrtc-rx-codec');
        this.webrtc_datachannel     = this.shadowRoot.querySelector('#webrtc-datachannel');
        this.webrtc_status_badge    = this.shadowRoot.querySelector('#webrtc-status-badge');
        this.webrtc_note            = this.shadowRoot.querySelector('#webrtc-note');
        this.stop                  = this.shadowRoot.querySelector('#stop');
        this.back                  = this.shadowRoot.querySelector('#back');
        this.back_step             = this.shadowRoot.querySelector('#back-step');
        this.play                  = this.shadowRoot.querySelector('#play');
        this.forward_step          = this.shadowRoot.querySelector('#forward-step');
        this.forward               = this.shadowRoot.querySelector('#forward');

        this.source_field_img      = this.shadowRoot.querySelector('#player-source-img');
        this.stop_img              = this.shadowRoot.querySelector('#stop-img');
        this.back_img              = this.shadowRoot.querySelector('#back-img');
        this.back_step_img         = this.shadowRoot.querySelector('#back-step-img');
        this.play_img              = this.shadowRoot.querySelector('#play-img');
        this.forward_step_img      = this.shadowRoot.querySelector('#forward-step-img');
        this.forward_img           = this.shadowRoot.querySelector('#forward-img');
        this.source_field_img.src  = new URL('./resources/images/open-file.svg', import.meta.url);
        this.stop_img.src          = new URL('./resources/images/stop.svg', import.meta.url);
        this.back_img.src          = new URL('./resources/images/back.svg', import.meta.url);
        this.back_step_img.src     = new URL('./resources/images/back-step.svg', import.meta.url);
        this.play_img.src          = new URL('./resources/images/play.svg', import.meta.url);
        this.forward_step_img.src  = new URL('./resources/images/forward-step.svg', import.meta.url);
        this.forward_img.src       = new URL('./resources/images/forward.svg', import.meta.url);


        this.video.addEventListener('ended', () => this.on_video_ended());
        this.play.addEventListener('click', () => this.on_play());
        this.stop.addEventListener('click', () => this.on_stop());
        this.back.addEventListener('click', () => this.on_back());
        this.forward.addEventListener('click', () => this.on_forward());
        this.back_step.addEventListener('click', () => this.on_back_step());
        this.forward_step.addEventListener('click', () => this.on_forward_step());
        this.source_button.addEventListener('click', () => this.on_open_file());
        this.file_input.addEventListener('change', () => this.on_file_selected());
        this.frag_start_btn.addEventListener('click', () => this.on_frag_start());
        this.resolution_select.addEventListener('change', () => this.on_resolution_changed());
        this.session_new_btn.addEventListener('click', () => this.on_session_new());
        if (this.library_refresh_btn) this.library_refresh_btn.addEventListener('click', () => this.refresh_sessions());
        this.session_delete_btn.addEventListener('click', () => this.on_session_delete());
        this.session_cancel_btn.addEventListener('click', () => this.on_session_cancel());
        this.session_select.addEventListener('change', () => this.on_session_changed());
        this.refresh_sessions();

        this.in_device.addEventListener('change', () => this.on_input_device_changed());
        this.in_codec.addEventListener('change', () => this.populate_input_resolutions());
        this.in_resolution.addEventListener('change', () => this.populate_input_fps());
        [this.out_codec, this.out_resolution, this.out_fps, this.out_bitrate, this.protocol_select]
            .forEach(el => el && el.addEventListener('change', () => this.update_output_note()));
        this.refresh_devices();
        this.video.addEventListener('timeupdate', () => { this.update_progress_fill(); this.update_seek(); });
        this.video.addEventListener('loadedmetadata', () =>
        {
            // Quadro passa a usar a proporcao real do video (sem tarjas): a barra
            // sobreposta cola no rodape da imagem.
            if (this.stage_el && this.video.videoWidth > 0) this.stage_el.classList.add('has-video');
            this.update_progress_fill();
            this.update_seek();
        });
        this.video.addEventListener('durationchange', () => this.update_seek());

        // Barra do player: clique ou arraste (pointer) para navegar.
        this.seek_bar.addEventListener('pointerdown', (e) =>
        {
            this._seeking = true;
            try { this.seek_bar.setPointerCapture(e.pointerId); } catch {}
            this.seek_to_event(e);
        });
        this.seek_bar.addEventListener('pointermove', (e) => { if (this._seeking) this.seek_to_event(e); });
        const end_seek = (e) =>
        {
            this._seeking = false;
            try { this.seek_bar.releasePointerCapture(e.pointerId); } catch {}
        };
        this.seek_bar.addEventListener('pointerup', end_seek);
        this.seek_bar.addEventListener('pointercancel', end_seek);

        this.progress_bar.addEventListener('mousemove', (e) => this.on_progress_hover(e));
        this.progress_bar.addEventListener('mouseleave', () => { this.progress_tooltip.hidden = true; });
        this.progress_bar.addEventListener('click', (e) => this.on_progress_click(e));

        window.addEventListener('keydown', (e) =>
        {
            // Nao sequestra a tecla enquanto o foco esta num campo: o 'f' de um nome de
            // arquivo digitado no formulario nao pode jogar a pagina em tela cheia.
            if (this.isTyping(e)) return;

            if (e.code === 'Space')
            {
                e.preventDefault();
                this.on_play();
            }
            else if (e.key === 'f' || e.key === 'F')
            {
                e.preventDefault();
                this.fullscreen_toggle();
            }
            else if (e.key === 'm' || e.key === 'M')
            {
                e.preventDefault();
                this.mute_toggle();
            }
            else if (e.key === 'ArrowLeft' || e.key === 'ArrowRight')
            {
                e.preventDefault();
                if (e.key === 'ArrowLeft') this.on_back(); else this.on_forward();
            }
            else if (e.key === ',' || e.key === '.')
            {
                e.preventDefault();
                if (e.key === ',') this.on_back_step(); else this.on_forward_step();
            }
            else if (e.key === 'ArrowUp' || e.key === 'ArrowDown')
            {
                e.preventDefault();
                this.volume_step(e.key === 'ArrowUp' ? 0.05 : -0.05);
            }
        });

        if (this.mute_btn)      this.mute_btn.addEventListener('click', () => this.mute_toggle());
        if (this.volume_slider) this.volume_slider.addEventListener('input',
                                    () => this.volume_apply(this.volume_slider.value / 100, false));

        // O estado vem do ELEMENTO, nao do controle: volume mudado por outro caminho
        // (teclado do sistema, script, restauracao) tem de chegar na barra do mesmo jeito.
        this.video.addEventListener('volumechange', () => this.volume_sync());

        this.volume_restore();

        // Duplo clique no video: o gesto que todo player tem.
        this.video.addEventListener('dblclick', (e) => { e.preventDefault(); this.fullscreen_toggle(); });
        if (this.fullscreen_btn) this.fullscreen_btn.addEventListener('click', () => this.fullscreen_toggle());
        this.buffering_init();

        // O estado tem de vir do EVENTO, e nao do clique: o Esc e o botao do proprio
        // navegador saem de tela cheia sem passar por aqui, e o icone ficaria mentindo.
        this._on_fs_change = () => this.fullscreen_sync();
        document.addEventListener('fullscreenchange', this._on_fs_change);
        document.addEventListener('webkitfullscreenchange', this._on_fs_change);

        this.video.addEventListener('play',  () => this.update_player_control(PlayerControlOptions.PLAY));
        // Pausa NOSSA (espera de buffer minimo): o botao continua em "tocando" -- e a intencao.
        this.video.addEventListener('pause', () => { if (!this._waiting) this.update_player_control(PlayerControlOptions.PAUSE); });
        this.video.addEventListener('ended', () => this.update_player_control(PlayerControlOptions.STOP));

        // FLUXO DO VIDEO: clique fora fecha o painel; clique no video alterna (reabre).
        this._on_doc_click = (event) => this.on_document_click(event);
        document.addEventListener('click', this._on_doc_click);
        //...
    }

    on_document_click(event)
    {
        if (!this.stats_panel) return;
        const path = event.composedPath();
        if (path.includes(this.stats_panel)) return;            // dentro do painel: mantem
        if (this.seek_row && path.includes(this.seek_row)) return; // barra do player: nao alterna

        if (path.includes(this.video) || path.includes(this.stage_el))
        {
            // Clique no video: alterna a visibilidade do painel.
            this.stats_dismissed = !this.stats_panel.hidden;
            this.stats_panel.hidden = !this.stats_panel.hidden;
            return;
        }
        if (!this.stats_panel.hidden)                           // clique fora: fecha
        {
            this.stats_panel.hidden = true;
            this.stats_dismissed = true;
        }
    }


    on_play()
    {
        // Em espera de buffer o video esta pausado por nos: o play do usuario toca ja.
        if (this._waiting) { this._waiting = false; this.buffering_hide(); }
        if (this.video.paused)
        {
            if (!this.video.src)
            {
                this.video.src = this.VIDEO_URL_DEMO;
                this.video.load();
            }

            this.video.play().then(() => this.update_player_control(PlayerControlOptions.PLAY)).catch(err =>
            {
                console.warn('Failed to play:', err);
            });
        }
        else
        {
            this._wants_play = false;   // pausa do usuario: a recuperacao nao retoma sozinha
            this.video.pause();
            this.update_player_control(PlayerControlOptions.PAUSE);
        }
    }

}

// Os metodos de cada assunto vao para o prototipo do VideoPlayer. Nome repetido entre dois
// modulos (ou com o nucleo) e erro: um apagaria o outro em silencio.
for (const mixin of [PlayerTransport, PlayerLive, PlayerInput, PlayerSessions, PlayerLibrary, PlayerBar, PlayerVolume, PlayerFullscreen, PlayerTracks, PlayerRecovery])
{
    for (const name of Object.getOwnPropertyNames(mixin.prototype))
    {
        if (name === 'constructor') continue;
        if (Object.prototype.hasOwnProperty.call(VideoPlayer.prototype, name))
            throw new Error('video-player: method repeated across modules: ' + name);
        Object.defineProperty(VideoPlayer.prototype, name, Object.getOwnPropertyDescriptor(mixin.prototype, name));
    }
}


customElements.define('video-player', VideoPlayer);