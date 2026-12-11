/* Sequencer control context (PendSV).
 */
#include "composer_internal.h"
#include "rt/tempo.h"
#include "step_lane.h"
#include "step_play.h"
#include "dsp_comb2.h"
#include "mod_audio.h"

extern mod_audio_t g_mod_audio;

/* ------------------------------------------------------------ block prep --- */

block_prep_t g_block_prep;

/* Comb spare: 512 samples (2 KiB of SDRAM) per run, a full line in 16
 * runs.  W-09 measured ~600,000 cycles for 8192 samples, so one slice is
 * about 37,000 cycles, under the PendSV loop cap below (90,000). */
#define COMB_SPARE_SLICE 512u

static int comb_spare_job(void *user, uint32_t budget)
{
    (void)user;
    return dsp_comb2_spare_service(budget);
}

static int comb_spare_pending(void *user)
{
    (void)user;
    return dsp_comb2_spare_pending();
}

/* MOD: evaluate the next callback's blocks (MOD_PREP_HORIZON) per run; a
 * run after a stall may also evaluate up to MOD_PREP_CATCHUP missed ones. */
#define MOD_PREP_BLOCKS (MOD_PREP_HORIZON + MOD_PREP_CATCHUP)

static int mod_prep_job(void *user, uint32_t budget)
{
    return mod_audio_prep_run(user, budget);
}

static int mod_prep_pending(void *user)
{
    return mod_audio_prep_pending(user);
}

static uint32_t prep_clock(void)
{
    return DWT_CYCCNT;
}

/* After engine_init() (which rebinds every comb to its own line) and
 * before audio starts; load_demo runs it again on a factory reset.  The
 * prep slice is part of pendsv_dt, so the CPU guard sees it: up to ~37k
 * cycles for 16 callbacks after a written-comb switch. */
void composer_block_prep_init(void)
{
    dsp_comb2_spare_enable();
    block_prep_init(&g_block_prep, prep_clock);
    (void)block_prep_add(&g_block_prep, comb_spare_job, comb_spare_pending,
                         NULL, COMB_SPARE_SLICE);
    mod_audio_prep_enable(&g_mod_audio, 1);
    (void)block_prep_add(&g_block_prep, mod_prep_job, mod_prep_pending,
                         &g_mod_audio, MOD_PREP_BLOCKS);
}

/* -------------------------------------------------------------- control --- */

void step_lookahead_refresh(uint32_t audio)
{
    if (g_la.seq.running) (void)seq_la_reset(&g_la, audio);
}

UI_SIZE void u2_request_pat_sync(int track)
{
    (void)seq_cmd_push(CMD_STEP_REFRESH, (uint8_t)track, 2u, 0, 0.0f);
}

void composer_pendsv_kick(void)
{
#ifndef SIM_BUILD
    SystemControl->SCB_ICSR = (1u << 28);
#endif
}

void control_pendsv(void)
{
    uint32_t t0 = DWT_CYCCNT, dt;
    uint32_t processed = 0;
    int need_la_refresh = 0;
    int did_reset = 0;
    cmd_t c;

    g_control_count++;
    {   /* W-14: master-FX automation values the audio ISR left for us (no undo entry) */
        uint32_t dirty = g_fxa_dirty;

        if (dirty) {
            g_fxa_dirty &= ~dirty;
            for (int a = 0; a < 32; a++) {
                if (dirty & (1u << a))
                    (void)fx_global_control_set_scoped(
                        FX_SCOPE_CMD_GLOBAL, a, g_fxa_val[a],
                        (float)g_la.seq.bpm_milli * 0.001f);
            }
        }
    }
    {   /* Track compressor THRESH / RATIO automation (bit 2*track + which). */
        uint32_t dirty = g_fxt_dirty;

        if (dirty) {
            g_fxt_dirty &= ~dirty;
            for (int b = 0; b < 32; b++) {
                if (dirty & (1u << b))
                    (void)fx_track_control_set(
                        b >> 1, (b & 1) ? FX_PARAM_TRK_DUCK_RATIO
                                        : FX_PARAM_TRK_DUCK_THRESH,
                        g_fxt_val[b >> 1][b & 1]);
            }
        }
    }
    while (processed < 8u && cmd_pop(&g_seq_cmd, &c) == 0) {
        uint32_t audio = atomic_load_explicit(&g_la.audio,
                                              memory_order_acquire);

        switch (c.type) {
        case CMD_SEQ_START:
            seq_locate(&g_la.seq, 0u);
            seq_start(&g_la.seq);
            play_set_running(&g_play, 1);
            (void)ses_transport_start(&g_ses, g_la.seq.tick);
            step_play_stop(g_step_play, &g_la, audio);
            /* Spread the downbeat's voice allocations over the first few
             * blocks: the first callback then stays inside the CPU budget
             * instead of starting every track's first note in one block.
             * Arm before the reset so an audio preemption cannot drain the
             * first events unthrottled. */
            seq_la_start_ramp(&g_la, SEQ_LA_START_RAMP_ONS,
                              SEQ_LA_START_RAMP_BLOCKS);
            (void)seq_la_reset(&g_la, audio);
            step_play_start(g_step_play, &g_la, proj_get(),
                            seq_la_audio_block_now(&g_la));
            did_reset = 1;
            break;
        case CMD_SEQ_STOP:
            seq_stop(&g_la.seq);
            seq_locate(&g_la.seq, 0u);
            play_set_running(&g_play, 0);
            ses_transport_stop(&g_ses, g_la.seq.tick);
            step_play_stop(g_step_play, &g_la, audio);
            seq_la_cancel_ramp(&g_la);
            (void)seq_la_reset(&g_la, audio);
            break;
        case CMD_SEQ_TEMPO: {
            proj_project_t *p = proj_get();
            composer_undo_push_global(0u, "TEMPO");
            seq_set_tempo(&g_la.seq, c.value);
            if (p) p->tempo = c.value;
            break;
        }
        case CMD_TAP_TEMPO: {
            proj_project_t *p = proj_get();
            float bpm = 0.0f;
            int rc;

            if (c.a) {
                memset(g_tap_ms, 0, sizeof g_tap_ms);
                g_tap_n = 0;
                strcpy(g_status, "TAP RESET");
                g_ui_sent_sig = 0;
                break;
            }
            rc = composer_tap_tempo_step(g_tap_ms, &g_tap_n,
                                         c.pad ? (uint32_t)c.pad
                                               : hal_millis(), &bpm);
            if (rc == 1) {
                composer_undo_push_global(0u, "TEMPO");
                seq_set_tempo(&g_la.seq, bpm);
                if (p) p->tempo = bpm;
                ui_snprintf(g_status, sizeof g_status, "TAP %d BPM",
                            (int)(bpm + 0.5f));
                g_ui_sent_sig = 0;
            } else if (rc == 0) {
                strcpy(g_status, "TAP TEMPO (1)");
                g_ui_sent_sig = 0;
            }
            break;
        }
        case CMD_TEMPO_NUDGE: {
            proj_project_t *p = proj_get();
            float cur = p ? p->tempo
                          : (float)g_la.seq.bpm_milli * 0.001f;
            float next = composer_tempo_nudge(cur, c.value);

            if (fabsf(next - cur) > 0.0005f) {
                composer_undo_push_global(0u, "TEMPO NUDGE");
                seq_set_tempo(&g_la.seq, next);
                if (p) p->tempo = next;
                ui_snprintf(g_status, sizeof g_status, "TEMPO %d",
                            (int)(next + 0.5f));
                g_ui_sent_sig = 0;
            }
            break;
        }
        case CMD_MUTE_GROUP: {
            proj_project_t *p = proj_get();
            uint16_t before = 0u;
            uint16_t after;
            uint16_t changed;
            uint32_t gid;

            if (c.b == CMD_MUTE_AUDIBLE) {
                /* MIX audibility (mute/solo/momentary): sequencer only.
                 * Every track is set, so un-soloing always un-mutes. */
                /* Every LEVEL detent re-sends the mask: rebuild the
                 * lookahead only when a mute really changed, or each
                 * fader move restarts the sequencer's window (lag). */
                if (composer_seq_mute_sync(&g_la.seq, (uint16_t)c.a) > 0)
                    need_la_refresh = 1;
                break;
            }
            if (!p) break;
            for (int t = 0; t < PROJ_TRACKS; t++)
                before |= (uint16_t)((p->track[t].muted & 1u) << t);
            after = composer_mute_mask_next(before, (uint16_t)c.a, (int)c.b);
            changed = (uint16_t)(before ^ after);
            if (changed) {
                gid = ++g_u3_next_group_id;
                for (int t = 0; t < PROJ_TRACKS; t++)
                    if ((changed >> t) & 1u)
                        composer_undo_push_track(t, gid, "MUTE GROUP");
                (void)composer_mute_mask_apply(p, &g_la.seq, after);
                need_la_refresh = 1;
                ui_snprintf(g_status, sizeof g_status, "MUTE %04X",
                            (unsigned)after);
                g_ui_sent_sig = 0;
            }
            break;
        }
        case CMD_ENGINE: {
            proj_project_t *p = proj_get();
            composer_undo_push_track(c.scope, 0u, "ENGINE");
            proj_track_t *pt = (p && c.scope < PROJ_TRACKS)
                                   ? proj_track(p, (int)c.scope)
                                   : NULL;
            if (pt) {
                const engine_vtable_t *vt = engine_type((int)c.a);

                pt->engine = (uint8_t)c.a;
                pt->type = (uint8_t)c.a;
                pt->param_count = 0;
                if (vt) {
                    memset(pt->param, 0, sizeof pt->param);
                    for (int i = 0; i < (int)vt->param_count; i++) {
                        const engine_param_info_t *pi = &vt->param_info[i];
                        if (pi->id < PROJ_PARAMS)
                            pt->param[pi->id] = pi->def;
                    }
                    pt->param_count = vt->param_count;
                }
            }
            break;
        }
        case CMD_SEQ_LOCATE:
            seq_locate(&g_la.seq, ((uint32_t)c.b << 16) | c.a);
            seq_la_cancel_ramp(&g_la);
            (void)seq_la_reset(&g_la, audio);
            break;
        case CMD_PARAM_SET:
            if (c.domain == CMD_DOMAIN_FX) {
                if (c.scope < PROJ_TRACKS)
                    composer_undo_push_track(c.scope, 0u, "TRK FX");
                else
                    composer_undo_push_global(0u, "FX PARAM");
                _Static_assert(CMD_SCOPE_GLOBAL == FX_SCOPE_CMD_GLOBAL,
                               "the FX setter knows the ring's global scope");
                (void)fx_global_control_set_scoped(
                    c.scope, c.a, c.value,
                    (float)g_la.seq.bpm_milli * 0.001f);
            } else {
                if (c.scope < PROJ_TRACKS)
                    composer_undo_push_track(c.scope, 0u, "PARAM");
            }
            break;
        case CMD_FX_APPLY_ALL:
            composer_undo_push_global(0u, "FX APPLY");
            if (g_fx_project_valid) {
                (void)fx_global_control_set_values(
                    g_fx_project_values, FX_PARAM_GLOB_COUNT,
                    (float)g_la.seq.bpm_milli * 0.001f);
                g_fx_project_valid = 0;
            } else {
                (void)fx_global_control_apply_all(
                    (float)g_la.seq.bpm_milli * 0.001f);
            }
            g_fx_reload_pending = 0;
            g_fx_cmd_sent = 0;
            break;
        case CMD_FX_TRACK_APPLY:
            (void)fx_track_values_apply(g_trk_fx_project_values,
                                        FX_TRK_VALUE_COUNT);
            g_trk_fx_project_valid = 0;
            g_trk_fx_cmd_sent = 0;
            break;
        case CMD_PLAY_LAUNCH:
            if (c.b & CMD_PLAY_NOW)
                (void)play_launch_now(&g_play, c.scope, c.a);
            else
                (void)play_queue_pattern(&g_play, c.scope, c.a);
            break;
        case CMD_MOD:
            /* MOD matrix edits: the UI only ever sends these.  The apply is
             * pure model code (seq/mod/mod.c); we just record dirtiness. */
            if (c.scope < 16 && c.domain < MOD_CMD_COUNT) {
                int rc = mod_cmd_apply((int)c.scope, (int)c.domain,
                                       (int)c.index, (int)c.a, (int)c.b,
                                       c.value);
                if (rc == MOD_OK) {
                    composer_undo_push_track(c.scope, 0u, "MOD");
                    proj_mark_dirty();
                    g_ui_sent_sig = 0;
                    need_la_refresh = 1;
                }
            }
            break;
        case CMD_SES_CLIP_LAUNCH:
            (void)ses_cmd_clip_launch(&g_ses, c.scope, c.a,
                                      (c.b & CMD_SES_NOW) != 0u);
            break;
        case CMD_SES_CLIP_STOP:
            (void)ses_cmd_clip_stop(&g_ses, c.scope,
                                    (c.b & CMD_SES_NOW) != 0u);
            break;
        case CMD_SES_CLIP_DELETE:
            (void)ses_cmd_clip_delete(&g_ses, c.scope, c.a);
            break;
        case CMD_SES_CLIP_DUPLICATE: {
            int rc = ses_cmd_clip_duplicate(&g_ses,
                                            (int)(c.a >> 7), (int)(c.a & 0x7Fu),
                                            (int)(c.b >> 7), (int)(c.b & 0x7Fu));

            if (rc == SES_OK) u3_toast("PASTED", "CLIP");
            else if (rc == SES_POOL_FULL) u3_toast("POOL FULL", "CLIP");
            break;
        }
        case CMD_SES_CLIP_NEW: {
            int rc = ses_cmd_clip_new(&g_ses, c.scope, c.a,
                                      (c.b & CMD_SES_NOW) != 0u);

            if (rc == SES_POOL_FULL) u3_toast("POOL FULL", "CLIP");
            break;
        }
        case CMD_SES_CLIP_ENSURE: {
            int rc = ses_cmd_clip_ensure(&g_ses, c.scope);

            if (rc == 1) u3_toast("NEW CLIP", "GEN");
            else if (rc == 2) u3_toast("SONG START CLIP", "GEN");
            else if (rc == SES_POOL_FULL) u3_toast("POOL FULL", "CLIP");
            else if (rc == SES_ERR_FULL) u3_toast("NO FREE CLIP", "GEN");
            break;
        }
        case CMD_SES_CLIP_END_MODE:
            (void)ses_cmd_clip_end_mode(&g_ses, c.scope, c.a, c.b);
            break;
        case CMD_SES_CLIP_STEPS:
            (void)ses_cmd_clip_steps(&g_ses, c.scope, c.a, c.b);
            break;
        case CMD_SES_CLIP_ZOOM:
            (void)ses_cmd_clip_zoom(&g_ses, c.scope, c.a, c.b);
            break;
        case CMD_SES_CAPTURE:
            (void)ses_cmd_capture(&g_ses, c.a == 0xFFu ? SES_NONE : (int)c.a);
            break;
        case CMD_SES_PAT_QUEUE:
            (void)ses_cmd_pattern_queue(&g_ses, c.a,
                                        (c.b & CMD_SES_NOW) != 0u);
            break;
        case CMD_SES_PAT_DELETE:
            (void)ses_cmd_pattern_delete(&g_ses, c.a);
            break;
        case CMD_SES_PAT_DUPLICATE:
            if (ses_cmd_pattern_duplicate(&g_ses, c.a, c.b) == SES_OK)
                u3_toast("PASTED", "PATTERN");
            break;
        case CMD_SES_PAT_LEN_MODE:
            (void)ses_cmd_pattern_len_mode(&g_ses, c.a, c.b);
            break;
        case CMD_SES_PAT_ANCHOR:
            (void)ses_cmd_pattern_anchor(&g_ses, c.scope);
            break;
        case CMD_SES_SLOT_STAMP:
            (void)ses_cmd_slot_stamp(&g_ses, (int)c.a - 1, (int)c.b,
                                     c.index ? c.index : 1);
            break;
        case CMD_SES_SLOT_CLEAR:
            (void)ses_cmd_slot_clear(&g_ses, (int)c.a - 1);
            break;
        case CMD_SES_LOOP_RANGE:
            (void)ses_cmd_loop_range(&g_ses, (int)c.a - 1, (int)c.b - 1);
            break;
        case CMD_SES_PLAY_MODE:
            (void)ses_cmd_play_mode(&g_ses, c.a);
            break;
        case CMD_SES_CUE_SLOT:
            (void)ses_cmd_cue_slot(&g_ses, (int)c.a - 1);
            break;
        case CMD_SES_SWAP_QUANT:
            (void)ses_cmd_swap_quant(&g_ses, c.a);
            break;
        case CMD_SES_PAT_QUANT:
            (void)ses_cmd_pat_quant(&g_ses, c.a);
            break;
        case CMD_SES_TAIL_MODE:
            (void)ses_cmd_tail_mode(&g_ses, c.a);
            break;
        case CMD_SES_TEMPO_SYNC:
            (void)ses_cmd_tempo_sync(&g_ses, c.a);
            break;
        case CMD_SES_ARM:
            (void)ses_cmd_arm(&g_ses, (c.b & 1u) ? SES_NONE : (int)c.a);
            break;
        case CMD_SES_FOCUS:
            (void)ses_cmd_focus(&g_ses, c.scope);
            break;
        case CMD_SAMPLE_EDIT: {
            int id = sample_lib_slot_sample(c.scope);

            if (id < 0) break;
            switch (c.a) {
            case 0: (void)sample_edit_slice_equal(id, c.b); break;  /* equal */
            case 1: (void)sample_edit_slice_add(id, c.b); break;    /* add */
            case 2: (void)sample_edit_slice_clear(id); break;       /* clear */
            case 3: (void)sample_edit_normalize(id, 0.98f); break;  /* norm */
            case 4: (void)sample_edit_reverse(id); break;           /* rev */
            case 5: (void)sample_edit_slice_transient(id, 16,
                        c.b > 0u ? (float)c.b * 0.01f : 0.5f); break;
            default: break;
            }
            break;
        }
        case CMD_TRACK_MUTE:
            if (c.domain == 4)
                composer_undo_push_global(0u, "SCALE");
            else if (c.scope < PROJ_TRACKS)
                composer_undo_push_track(c.scope, 0u, "TRACK EDIT");
            if (c.domain == 4) {
                seq_scale_init(&g_la.seq.scale, (int)c.a, (int)c.b);
                need_la_refresh = 1;
            } else {
                seq_set_mute(&g_la.seq, c.scope, c.a ? 1 : 0);
                need_la_refresh = 1;
            }
            break;
        case CMD_STEP_REFRESH:
            /* Every STEP/GEN edit writes the lane grid; the lane player is
             * the track's only emitter, so it rescans the track.  Domain 3
             * (an undo restore, a STEPS or PLAYHEAD change) also restarts
             * the lookahead so the new timing plays at once. */
            if (c.domain == 3u) need_la_refresh = 1;
            step_play_touch(g_step_play, c.scope);
            (void)step_play_scan_track(g_step_play, proj_get(), c.scope);
            break;
        default:
            break;
        }
        processed++;
        if ((DWT_CYCCNT - t0) >= 500u * COMPOSER_CYCLES_PER_US) break;
    }
    if (need_la_refresh) {
        uint32_t audio = atomic_load_explicit(&g_la.audio,
                                              memory_order_acquire);
        step_lookahead_refresh(audio);
        did_reset = 1;
    }
    /* Session boundary engine: only run when transport or transitions are
     * active so stopped boot state never auto-starts session playback. */
    if (g_la.seq.running || g_ses.tr.running ||
        (g_ses.tr.started &&
         (g_ses.tr.ramp_len > 0u || g_ses.tr.xfade_frames > 0u))) {
        uint8_t was_ramping = (g_ses.tr.ramp_len > 0u);

        ses_transport_tick(&g_ses, g_la.seq.tick);
        if (was_ramping || g_ses.tr.ramp_len > 0u)
            seq_set_tempo(&g_la.seq, ses_bpm(&g_ses));
    } else if (g_ses.live.attached &&
               g_ses.live.autom_rev_seen != proj_autom_rev) {
        ses_live_sync(&g_ses);
    }
    if (!did_reset) {
        static uint32_t s_cue_prev_tick;
        static uint8_t s_cue_tick_init;

        if (atomic_load_explicit(&g_cue_ready, memory_order_acquire)) {
            int b;

            if (!s_cue_tick_init) {
                s_cue_prev_tick = g_la.seq.tick;
                s_cue_tick_init = 1;
            }
            for (b = 0; b < 8; b++) {
                uint32_t cur_tick = g_la.seq.tick;
                int swapped = 0;
                int pat_cross = -1;

                if (g_ses.tr.swap_quant == SES_QUANT_PAT)
                    pat_cross = ses_pat_boundary_crossed(&g_ses,
                                                         s_cue_prev_tick,
                                                         cur_tick);
                if (g_ses.tr.swap_quant == SES_QUANT_NOW ||
                    g_ses.tr.swap_quant == SES_QUANT_INST) {
                    swapped = proj_bg_try_swap_now();
                } else if (pat_cross >= 0) {
                    if (pat_cross)
                        swapped = proj_bg_try_swap_now();
                } else {
                    swapped = proj_bg_try_swap_block(s_cue_prev_tick, cur_tick);
                }
                if (swapped) {
                    proj_project_t *np = proj_get();
                    uint32_t audio = atomic_load_explicit(&g_la.audio,
                                                          memory_order_acquire);
                    int t;

                    g_ses.bpm = (float)g_la.seq.bpm_milli * 0.001f;
                    g_ses.tr.cue_slot = 0u;
                    g_ses.tr.tail_mode = SES_TAIL_RING;
                    seq_scale_init(&g_la.seq.scale, np->scale_root,
                                   np->scale_type);
                    play_set_project(&g_play, np);
                    for (t = 0; t < PROJ_TRACKS; t++)
                        seq_set_mute(&g_la.seq, t, np->track[t].muted);
                    if (g_cue_have_ses) {
                        ses_bank_t *sb = ses_standby(&g_ses);

                        if (sb && moth_tempo_valid(np->tempo))
                            sb->bpm = np->tempo;
                        (void)ses_deck_handoff_now(&g_ses, cur_tick);
                        ses_attach_project(&g_ses, np);
                    } else {
                        ses_bank_t *sb = ses_standby(&g_ses);

                        ses_bank_clear(sb);
                        sb->valid = 1u;
                        sb->defaults = 0u;
                        sb->bpm = moth_tempo_valid(np->tempo)
                                  ? np->tempo : 120.0f;
                        g_ses.active_deck =
                            (uint8_t)((g_ses.active_deck ^ 1u) & 1u);
                        ses_attach_project(&g_ses, np);
                        g_ses.active_deck =
                            (uint8_t)((g_ses.active_deck ^ 1u) & 1u);
                        atomic_store_explicit(&g_ses.standby_ready, 1u,
                                              memory_order_release);
                        (void)ses_deck_handoff_now(&g_ses, cur_tick);
                        ses_attach_project(&g_ses, np);
                    }
                    if (g_ses.tr.tempo_sync == SES_SYNC_SONG &&
                        g_ses.tr.ramp_len == 0u) {
                        seq_set_tempo(&g_la.seq, np->tempo);
                    }
                    step_play_stop(g_step_play, &g_la, audio);
                    seq_la_cancel_ramp(&g_la);
                    (void)seq_la_reset(&g_la, audio);
                    step_play_start(g_step_play, &g_la, np,
                                    seq_la_audio_block_now(&g_la));
                    s_cue_tick_init = 0;
                    atomic_store_explicit(&g_cue_ready, 0u,
                                          memory_order_release);
                    atomic_store_explicit(&g_cue_swapped, 1u,
                                          memory_order_release);
                    break;
                }
                s_cue_prev_tick = cur_tick;
                if (seq_la_pump_max(&g_la, SEQ_LA_BLOCKS, 1) == 0)
                    break;
            }
        } else {
            s_cue_tick_init = 0;
            (void)seq_la_pump_max(&g_la, SEQ_LA_BLOCKS, 8);
        }
    }
    if (processed) g_seq_ack += processed;
    /* Re-pend immediately if more commands remain (the 8-command cap can
     * leave commands queued while audio_cb() is held during project I/O). */
    if (cmd_ring_pending(&g_seq_cmd) != 0u)
        composer_pendsv_kick();
    /* Block prep last: bounded, and the audio ISR re-pends while a job
     * still has work (block_prep_pending). */
    (void)block_prep_run(&g_block_prep);
    dt = DWT_CYCCNT - t0;
    g_pendsv_last_cycles += dt;
    g_control_sum += dt;
    if (g_control_count >= 2048u) {   /* pump mean window */
        g_control_sum = 0;
        g_control_count = 0;
    }
}

void install_pendsv(void)
{
#ifndef SIM_BUILD
    uint32_t v;

    /* v0.3.2 owns the live SRAM vector table; keep the direct write out of
     * the app.  The handler must still be the lowest-priority exception so
     * the audio DMA IRQ and SysTick preempt it. */
    if (hal_set_exception_handler(HAL_EXC_PENDSV, control_pendsv) != 0)
        ui_snprintf(g_status, sizeof g_status, "PENDSV VECTOR ERR");
    v = SystemControl->SCB_SHPR3;
    v = (v & 0xFF00FFFFu) | (0xF0u << 16);
    SystemControl->SCB_SHPR3 = v;
    __asm volatile("dsb 0xf" ::: "memory");
    __asm volatile("isb 0xf" ::: "memory");
#endif
}

