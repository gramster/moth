/* Controls: track audibility, undo/redo recording helpers, the k2/u9 sinks,
 * the 15-knob map and knob_poll.  Moved verbatim out of main.c.
 */
#include "composer_internal.h"
#include "usb_syslog.h"
#include "gen_board.h"
#include "step_lane.h"
#include "ui_mod.h"

/* Count-in clicks: the pure scheduler owns the count so the exact number
 * (bars*ts_num) and the bar accents are host-tested (rt/metro_sched). */
static metro_countin_t g_u3_countin;

/* ------------------------------------------------------------- controls --- */

int track_type(void)
{
    return g_engine.tracks[g_track].type;
}

UI_SIZE float u1_clamp01(float x)
{
    if (x < 0.0f) return 0.0f;
    if (x > 1.0f) return 1.0f;
    return x;
}

UI_SIZE float u1_knob_current_norm(int knob, int shift);
UI_SIZE void u1_refresh_knob_catch(void);

/* Push one track's volume (and an all-notes-off when it is silent). */
UI_SIZE static void u1_push_track_audible(int t, int audible)
{
    cmd_t c;

    memset(&c, 0, sizeof c);
    c.type = CMD_PARAM_SET;
    c.scope = (uint8_t)t;
    c.domain = 1;
    c.value = audible ? g_u1_trk_base_vol[t] : 0.0f;
    if (cmd_push(&g_cmd, &c) != 0) g_drops++;
    if (!audible) {
        memset(&c, 0, sizeof c);
        c.type = CMD_PARAM_SET;
        c.scope = (uint8_t)t;
        c.domain = CMD_DOMAIN_ALL_OFF;
        if (cmd_push(&g_cmd, &c) != 0) g_drops++;
    }
}

UI_SIZE static int u1_track_audible(int t)
{
    if (!g_track_armed[t]) return 0;
    return composer_mix_track_audible(g_u1.mix_mute_mask, g_u1.mix_solo_mask,
                                      g_u1.mix_mom_mute_mask, t);
}

/* Push the volumes of the tracks in `tracks` (bit per track), then the
 * sequencer mutes and the project's mute/solo flags for all 16. */
UI_SIZE static void u1_apply_audibility_mask(uint16_t tracks)
{
    uint16_t mute_mask = 0;

    for (int t = 0; t < 16; t++) {
        int audible = u1_track_audible(t);

        if (!audible) mute_mask |= (uint16_t)(1u << t);
        if (tracks & (1u << t)) u1_push_track_audible(t, audible);
    }
    /* Sequencer mutes follow the effective audibility.  AUDIBLE mode, not
     * SET: SET would write solo-silenced tracks into the project's muted
     * flags (and push undo for them), and on un-solo the control side would
     * see no change and leave those tracks silent. */
    if (ui_cmd_mute_group(mute_mask, CMD_MUTE_AUDIBLE) != 0) g_drops++;

    /* MIX owns the per-track mute/solo state; the existing P2TR prefix
     * already carries muted + soloed, so this is the whole persistence
     * write (no chunk size or version change).  This is the only writer:
     * the AUDIBLE mute command above touches the sequencer, not the project,
     * so a solo never leaks into the saved mutes. */
    {
        proj_project_t *p = proj_get();

        if (p) {
            for (int t = 0; t < PROJ_TRACKS; t++) {
                p->track[t].muted =
                    (uint8_t)((g_u1.mix_mute_mask >> t) & 1u);
                p->track[t].soloed =
                    (uint8_t)((g_u1.mix_solo_mask >> t) & 1u);
            }
        }
    }
}

UI_SIZE void u1_apply_track_audibility(void)
{
    u1_apply_audibility_mask(0xFFFFu);
}

/* One track's audibility changed (its preset gate): push only its volume.
 * NEW and LOAD gate all 16 tracks while the audio is held; a full push per
 * track filled the 256-entry command ring and dropped the last, correct
 * volumes, so the previous project's mix levels stayed. */
UI_SIZE void u1_apply_track_audibility_one(int track)
{
    if (track < 0 || track >= 16) return;
    u1_apply_audibility_mask((uint16_t)(1u << track));
}

UI_SIZE void u1_release_all_held_pads(void)
{
    for (int r = 0; r < 8; r++) {
        for (int c = 0; c < 16; c++) {
            if (g_u1.held_main_pads[r][c]) {
                int id = r * 20 + c;
                if (g_u1_chord_pad_n[r][c]) {
                    for (int n = 0; n < (int)g_u1_chord_pad_n[r][c]; n++)
                        push_note(g_track, g_u1_chord_pad_notes[r][c][n], 0, 0);
                    g_u1_chord_pad_n[r][c] = 0;
                } else if (g_pad_note[id]) {
                    push_note(g_track, g_pad_note[id], 0, 0);
                    g_pad_note[id] = 0;
                }
                g_u1.held_main_pads[r][c] = 0;
            }
        }
    }
    g_u1.autom_held_row = -1;
    g_u1.autom_held_col = -1;
}

UI_SIZE void u1_sync_project_state(void)
{
    proj_project_t *p = proj_get();

    composer_ui_state_init(&g_u1);
    memset(&g_ui_ctx, 0, sizeof g_ui_ctx);
    g_ui_last_proj = p;
    g_u1.track = g_track;
    g_u1.track_type = track_type();
    if (p) {
        p->tempo = (float)g_la.seq.bpm_milli * 0.001f;
        g_u1.rec_count_in = p->count_in <= 2u ? p->count_in : 2u;
        g_u1.rec_quantise = p->rec_quantise < REC_QUANT_COUNT
            ? p->rec_quantise : 0u;
    }
    for (int t = 0; t < 16; t++) {
        /* The mix level is the project's, never the engine volume: an
         * unassigned, muted or solo-silenced track has its engine volume
         * gated to 0, and reading that back zeroed every MIX level after
         * NEW (then autosave kept the zeros).  u1_apply_track_audibility()
         * pushes this level to the engine afterwards. */
        proj_track_t *pt = proj_track(p, t);
        float v = pt ? pt->level : PROJ_LEVEL_DEFAULT;
        int tv;

        if (!(v >= 0.0f)) v = 0.0f;              /* also catches NaN */
        tv = (int)(v / MIX_LEVEL_FULL * 127.0f + 0.5f);

        g_u1_trk_base_vol[t] = v;
        if (tv < 0) tv = 0;
        if (tv > 127) tv = 127;
        g_u1.track_vol[t] = (uint8_t)tv;
        g_u1_transpose[t] = 0;
        g_u1_finetune[t] = 0;
        g_u1_trk_comp_amt[t] = 0;
        g_u2_drum_mute[t] = 0;

        if (pt) {
            if (pt->muted) g_u1.mix_mute_mask |= (uint16_t)(1u << t);
            if (pt->soloed) g_u1.mix_solo_mask |= (uint16_t)(1u << t);
            pt->type = g_engine.tracks[t].type;
            pt->engine = g_engine.tracks[t].type;
            /* A track with no stored sound takes the one the engine is
             * playing (the demo/factory patch), so the screen, a save and
             * the sound agree.  Without this SOUND filled in the table
             * defaults on entry while the engine kept the patch. */
            if (pt->param_count == 0u) {
                const engine_vtable_t *vt = engine_type(g_engine.tracks[t].type);
                int n = vt ? (int)vt->param_count : 0;

                if (n > PROJ_PARAMS) n = PROJ_PARAMS;
                for (int i = 0; i < n; i++)
                    pt->param[i] = g_engine.tracks[t].params_target[i];
                pt->param_count = (uint16_t)n;
            }
            pt->level = v;      /* its own level (NaN/negative -> 0) */
            pt->pan = g_engine.tracks[t].pan;
            pt->send_a = g_fx.trk_sends[t].send_a;
            pt->send_b = g_fx.trk_sends[t].send_b;
            pt->send_c = 0.0f;
        }
    }
    step_lane_invalidate();
    if (g_u1.mode == UI_MODE_STEP)
        step_lane_publish(&g_u1, g_track, -1);
    for (int s = 0; s < 2; s++) {
        for (int k = 0; k < 15; k++) {
            g_u1_knob_pos[s][k] = u1_knob_current_norm(k, s);
            g_u1_knob_caught[s][k] = 1;
        }
    }
}

UI_SIZE void u1_commit_staged_mutes(void)
{
    if (g_u1.mix_staged_mute_mask == 0) return;
    g_u1.mix_mute_mask ^= g_u1.mix_staged_mute_mask;
    g_u1.mix_staged_mute_mask = 0;
    u1_apply_track_audibility();
    g_ui_sent_sig = 0;
}

UI_SIZE void u1_push_fx_domain(int track, uint8_t domain, float value)
{
    cmd_t c;

    memset(&c, 0, sizeof c);
    c.type = CMD_PARAM_SET;
    c.scope = (uint8_t)track;
    c.domain = domain;
    c.value = value;
    if (domain == CMD_DOMAIN_TRACK_COMP) {
        (void)seq_cmd_push_raw(&c);
    } else if (cmd_push(&g_cmd, &c) != 0) {
        g_drops++;
    }
}

UI_SIZE void u3_toast(const char *headline, const char *detail)
{
    bt_toast_anim_trigger(&g_bt_toast, hal_millis(), 900u, headline, detail);
    g_u3_toast_gen++;
    g_ui_sent_sig = 0;
}

UI_SIZE void u3_push_undo_pat(int track, const proj_pattern_t *before,
                              uint32_t group_id, const char *label)
{
    proj_track_t *pt = proj_track(proj_get(), track);

    if (!pt || !before) return;
    composer_undo_push(track, (int)pt->active, before, group_id, label);
}

UI_SIZE void u3_push_undo_track(int track, uint32_t group_id, const char *label)
{
    const proj_pattern_t *pat = u2_active_pattern(track);

    if (pat) u3_push_undo_pat(track, pat, group_id, label);
}

UI_SIZE void u3_apply_undo_redo(int is_redo)
{
    int tr = g_track;
    char lbl[24];
    int ok;

    lbl[0] = '\0';
    /* A session CLEAR (CLIPS/PATTERNS/SONG) is a command, not a project
     * edit; restore it first when it is the newest undoable action. */
    if ((!is_redo && ses_undo_can_undo(&g_ses)) ||
        (is_redo && ses_undo_can_redo(&g_ses))) {
        if (ses_undo_apply(&g_ses, is_redo) == SES_OK) {
            if (is_redo) {
                if (composer_redo_count() > 0)
                    (void)composer_redo_apply(proj_get(), &tr, lbl, sizeof lbl);
            } else {
                if (composer_undo_count() > 0)
                    (void)composer_undo_apply(proj_get(), &tr, lbl, sizeof lbl);
            }
            u3_toast(is_redo ? "REDO" : "UNDO", "SESSION CLEAR");
            ui_snprintf(g_status, sizeof g_status, "%s SESSION",
                        is_redo ? "REDO" : "UNDO");
            g_ui_sent_sig = 0;
            return;
        }
    }
    if ((!is_redo && composer_undo_count() == 0) ||
        (is_redo && composer_redo_count() == 0)) {
        if (proj_swap_apply(is_redo) == 0) {
            u3_toast(is_redo ? "REDO: PROJECT" : "UNDO: PROJECT",
                     g_proj_path);
            ui_snprintf(g_status, sizeof g_status, "%s PROJECT",
                        is_redo ? "REDO" : "UNDO");
            g_ui_sent_sig = 0;
            return;
        }
    }
    ok = is_redo
        ? composer_redo_apply(proj_get(), &tr, lbl, sizeof lbl)
        : composer_undo_apply(proj_get(), &tr, lbl, sizeof lbl);
    if (!ok) {
        u3_toast(is_redo ? "NOTHING TO REDO" : "NOTHING TO UNDO", "");
        ui_snprintf(g_status, sizeof g_status, "%s EMPTY",
                 is_redo ? "REDO" : "UNDO");
        return;
    }
    engine_flush_params(&g_engine);
    /* Re-sync MIX UI shadows (level, mute, solo) and audibility from the
     * restored project state without pushing a new undo entry. */
    {
        proj_project_t *p = proj_get();

        if (p) {
            for (int t = 0; t < PROJ_TRACKS; t++) {
                float vol = p->track[t].level;
                float n = vol / MIX_LEVEL_FULL;
                int tv = (int)(n * 127.0f + 0.5f);
                int audible;

                if (tv < 0) tv = 0;
                if (tv > 127) tv = 127;
                g_u1_trk_base_vol[t] = vol;
                g_u1.track_vol[t] = (uint8_t)tv;
                if (p->track[t].muted) g_u1.mix_mute_mask |= (uint16_t)(1u << t);
                else g_u1.mix_mute_mask &= (uint16_t)~(1u << t);
                if (p->track[t].soloed) g_u1.mix_solo_mask |= (uint16_t)(1u << t);
                else g_u1.mix_solo_mask &= (uint16_t)~(1u << t);
                /* u1_track_audible() also keeps an unassigned track
                 * (no engine chosen yet) silent. */
                audible = u1_track_audible(t);
                engine_set_volume(&g_engine, t, audible ? vol : 0.0f);
                seq_set_mute(&g_la.seq, t, audible ? 0 : 1);
            }
        }
    }
    {
        cmd_t c;

        memset(&c, 0, sizeof c);
        c.type = CMD_STEP_REFRESH;
        c.scope = (uint8_t)((tr >= 0 && tr < 16) ? tr : 0);
        c.domain = 3u;
        (void)seq_cmd_push_raw(&c);
    }
    if (tr >= 0 && tr < 16) {
        /* The lane view is rebuilt from the restored pattern. */
        step_lane_invalidate();
        if (tr == g_track && g_u1.mode == UI_MODE_STEP) {
            step_lane_enter(g_track, u2_active_pattern(g_track));
            step_lane_publish(&g_u1, g_track, -1);
        }
    }
    led_frame_invalidate();
    {
        char detail[40];
        ui_snprintf(detail, sizeof detail, "T%02u · %.16s",
                 (unsigned)((tr & 15) + 1), lbl);
        u3_toast(is_redo ? "REDO" : "UNDO", detail);
        ui_snprintf(g_status, sizeof g_status, "%s %.16s",
                 is_redo ? "REDO" : "UNDO", lbl);
    }
}

UI_SIZE static void u3_close_live_notes(void)
{
    uint32_t now_tick = g_la.seq.tick;

    for (int i = 0; i < 32; i++) {
        if (!g_u3_live_notes[i].active) continue;
        int tr = (int)g_u3_live_notes[i].track;
        proj_pattern_t *pat = u2_active_pattern(tr);
        if (pat) {
            uint32_t dur = (now_tick > g_u3_live_notes[i].start_abs_tick)
                ? (now_tick - g_u3_live_notes[i].start_abs_tick)
                : (uint32_t)PROJ_STEP_TICKS;
            (void)composer_rec_live_note_off(pat,
                                             g_u3_live_notes[i].start_note_tick,
                                             g_u3_live_notes[i].pitch, dur);
            u2_request_pat_sync(tr);
        }
        g_u3_live_notes[i].active = 0;
    }
}

UI_SIZE static int pattern_has_lane_steps(const proj_pattern_t *pat)
{
    int steps;

    if (!pat) return 0;
    steps = (int)pat->lanes.steps;
    if (steps > SEQ_LANE_MAX_STEPS) steps = SEQ_LANE_MAX_STEPS;
    for (int s = 0; s < steps; s++) {
        for (int l = 0; l < SEQ_LANE_COUNT; l++) {
            const seq_lane_step_t *lc = seq_lane_cell_const(&pat->lanes, l, s);
            if (lc && (lc->flags & SEQ_LANE_FLAG_ON)) return 1;
        }
    }
    return 0;
}

UI_SIZE void u3_start_live_rec_pass(void)
{
    proj_pattern_t *pat = u2_active_pattern(g_track);

    memset(g_u3_live_notes, 0, sizeof g_u3_live_notes);
    g_u3_rec_pass_id = ++g_u3_next_group_id;
    if (g_u3_rec_pass_id == 0u) g_u3_rec_pass_id = ++g_u3_next_group_id;

    g_u1.rec_armed = 1;
    g_u1.rec_recording = 1;
    g_u1.step_rec_active = 0;
    g_u1.rec_count_in_remaining = 0;
    metro_countin_reset(&g_u3_countin);
    g_u1.rec_last_tick_valid = 0;
    memset(g_u4_rec_touched, 0, sizeof g_u4_rec_touched);
    memset(g_u4_rec_last_valid, 0, sizeof g_u4_rec_last_valid);

    if (pat && !proj_pattern_has_lanes(pat) &&
        !pattern_has_lane_steps(pat) && !gen_board_active(g_track)) {
        u3_push_undo_track(g_track, g_u3_rec_pass_id, "LOOPER");
        g_u1.rec_looper_active = 1u;
        g_u1.rec_looper_start_tick = g_la.seq.tick;
        (void)proj_pattern_set_length(pat, 16u * PROJ_BAR_TICKS);
    } else if (pat) {
        if (pat->length == 0u) {
            uint32_t lticks = seq_lane_zoom_ticks(pat->lanes.zoom);
            uint32_t steps = (uint32_t)step_lane_steps(g_track);
            uint32_t len = (lticks > 0u && steps > 0u)
                ? (lticks * steps) : (uint32_t)PROJ_BAR_TICKS;
            (void)proj_pattern_set_length(pat, len);
        }
        g_u1.rec_looper_active = 0u;
        g_u1.rec_last_tick = pat->length > 0u
            ? (g_la.seq.tick % pat->length) : 0u;
        g_u1.rec_last_tick_valid = 1u;
    }
    g_ui_sent_sig = 0;
}

UI_SIZE void u3_stop_live_rec_pass(void)
{
    u3_close_live_notes();
    if (g_u1.rec_looper_active) {
        proj_pattern_t *pat = u2_active_pattern(g_track);
        if (pat) {
            uint32_t nl = composer_rec_looper_finish(&g_u1, pat, g_la.seq.tick);
            unsigned bars = (unsigned)(nl / PROJ_BAR_TICKS) & 31u;
            char detail[40];

            u2_request_pat_sync(g_track);
            step_lane_invalidate();
            if (g_u1.mode == UI_MODE_STEP)
                step_lane_publish(&g_u1, g_track, -1);
            ui_snprintf(detail, sizeof detail, "T%02u · %u BAR%s",
                     (unsigned)((g_track & 15) + 1),
                     bars, bars == 1u ? "" : "S");
            u3_toast("LOOPER SET", detail);
        }
        g_u1.rec_looper_active = 0u;
    }
    for (int tr = 0; tr < PROJ_TRACKS; tr++) {
        uint16_t mask = g_u4_rec_touched[tr];
        proj_pattern_t *pat;
        if (!mask) continue;
        pat = u2_active_pattern(tr);
        if (!pat) continue;
        for (int l = 0; l < PROJ_LANES; l++) {
            if ((mask >> l) & 1u) {
                (void)proj_lane_thin(proj_lane_get(pat, l), 0.01f);
            }
        }
        if (tr == g_track && g_u1.mode == UI_MODE_AUTOM) {
            composer_autom_sync_view(&g_u1, pat, g_la.seq.tick);
        }
    }
    memset(g_u4_rec_touched, 0, sizeof g_u4_rec_touched);
    memset(g_u4_rec_last_valid, 0, sizeof g_u4_rec_last_valid);
    g_u1.rec_recording = 0u;
    g_u1.rec_last_tick_valid = 0u;
    /* Recorded notes join the lane grid. */
    step_lane_invalidate();
    g_ui_sent_sig = 0;
}

UI_SIZE void u3_start_transport_or_count_in(void)
{
    if (g_u1.rec_armed && !g_u1.step_rec_active && g_u1.rec_count_in > 0u) {
        proj_project_t *p = proj_get();
        uint32_t beats_bar = (p && p->ts_num > 0u) ? (uint32_t)p->ts_num : 4u;
        uint32_t bpm = g_la.seq.bpm_milli / 1000u;
        uint32_t beat_ms = bpm >= 20u ? (60000u / bpm) : 500u;
        uint32_t clicks;
        int accent = 0;

        clicks = metro_countin_start(&g_u3_countin, g_u1.rec_count_in,
                                     (uint8_t)beats_bar, &accent);
        g_u1.rec_count_in_remaining = (uint8_t)clicks;
        g_u3_count_in_next_ms = hal_millis() + beat_ms;
        g_playing = 0;
        g_u1.playing = 0;
        g_u1.rec_recording = 0;
        g_metro_trigger = 1;
        g_metro_trigger_accent = (uint8_t)accent;
        ui_snprintf(g_status, sizeof g_status, "COUNT-IN %u",
                 (unsigned)g_u1.rec_count_in_remaining);
        g_ui_sent_sig = 0;
        return;
    }
    metro_countin_reset(&g_u3_countin);
    g_u1.rec_count_in_remaining = 0u;
    if (seq_cmd_push(CMD_SEQ_START, 0, 0, 0, 0.0f) == 0) {
        g_playing = 1;
        g_u1.playing = 1;
        if (g_u1.rec_armed) {
            u3_start_live_rec_pass();
        }
    }
    g_ui_sent_sig = 0;
}

UI_SIZE void u3_tick_count_in(uint32_t now_ms)
{
    uint32_t bpm, beat_ms;
    int accent = 0;
    int ret;

    /* A cancelled arm (REC/PLAY clears the remaining count) or a transport
     * that another path already started drops the count-in. */
    if (g_playing || !g_u1.rec_armed ||
        (g_u1.rec_count_in_remaining == 0u &&
         !metro_countin_active(&g_u3_countin))) {
        metro_countin_reset(&g_u3_countin);
        return;
    }
    if ((int32_t)(now_ms - g_u3_count_in_next_ms) < 0) return;
    bpm = g_la.seq.bpm_milli / 1000u;
    beat_ms = bpm >= 20u ? (60000u / bpm) : 500u;
    ret = metro_countin_tick(&g_u3_countin, &accent);
    if (ret < 0) return;
    if (ret == 1) {
        /* remaining counts the clicks still to come after this beat; the
         * status line counts the beat being clicked too (4,3,2,1). */
        g_u1.rec_count_in_remaining =
            (uint8_t)(g_u3_countin.remaining + 1u);
        g_metro_trigger = 1;
        g_metro_trigger_accent = (uint8_t)accent;
        g_u3_count_in_next_ms = now_ms + beat_ms;
        ui_snprintf(g_status, sizeof g_status, "COUNT-IN %u",
                 (unsigned)g_u1.rec_count_in_remaining);
        g_ui_sent_sig = 0;
        return;
    }
    /* The last count-in beat has clicked; recording starts one beat later,
     * on the downbeat. */
    g_u1.rec_count_in_remaining = 0u;
    if (seq_cmd_push(CMD_SEQ_START, 0, 0, 0, 0.0f) == 0) {
        g_playing = 1;
        g_u1.playing = 1;
        u3_start_live_rec_pass();
    }
}

UI_SIZE void u3_rec_sweep_poll(void)
{
    proj_pattern_t *pat;
    uint32_t cur, prev;
    int has_in_win = 0;

    if (!g_playing || !g_u1.rec_recording || !g_u1.rec_replace ||
        g_u1.rec_looper_active) {
        return;
    }
    pat = u2_active_pattern(g_track);
    if (!pat || pat->length == 0u) return;
    cur = g_la.seq.tick % pat->length;
    if (!g_u1.rec_last_tick_valid) {
        g_u1.rec_last_tick = cur;
        g_u1.rec_last_tick_valid = 1u;
        return;
    }
    prev = g_u1.rec_last_tick;
    if (cur == prev) return;

    {
        uint32_t lticks = seq_lane_zoom_ticks(pat->lanes.zoom);
        int steps = (int)pat->lanes.steps;

        if (lticks == 0u) lticks = (uint32_t)PROJ_STEP_TICKS;
        if (steps > SEQ_LANE_MAX_STEPS) steps = SEQ_LANE_MAX_STEPS;
        for (int s = 0; s < steps && !has_in_win; s++) {
            uint32_t nt = ((uint32_t)s * lticks) % pat->length;

            if (!(cur > prev ? (nt >= prev && nt < cur)
                             : (nt >= prev || nt < cur)))
                continue;
            for (int l = 0; l < SEQ_LANE_COUNT; l++) {
                const seq_lane_step_t *lc =
                    seq_lane_cell_const(&pat->lanes, l, s);
                if (lc && (lc->flags & SEQ_LANE_FLAG_ON)) {
                    has_in_win = 1;
                    break;
                }
            }
        }
    }
    if (has_in_win) {
        u3_push_undo_track(g_track, g_u3_rec_pass_id, "REC PASS");
        composer_rec_replace_sweep(pat, prev, cur, pat->length);
        step_lane_invalidate();
        if (g_u1.mode == UI_MODE_STEP)
            step_lane_publish(&g_u1, g_track, -1);
        u2_request_pat_sync(g_track);
        g_ui_sent_sig = 0;
    }
    g_u1.rec_last_tick = cur;
}

UI_SIZE void u3_record_note_input(int tr, int note, int vel, int on)
{
    proj_pattern_t *pat;

    if (tr < 0 || tr >= 16 || note < 0 || note > 127) return;
    if (gen_board_active(tr)) return;
    pat = u2_active_pattern(tr);
    if (!pat) return;

    if (g_u1.rec_recording && g_playing) {
        uint32_t pat_len = pat->length > 0u ? pat->length : 384u;
        uint32_t rel_tick;

        if (tr != g_track) return;
        rel_tick = g_u1.rec_looper_active
            ? (g_la.seq.tick >= g_u1.rec_looper_start_tick
               ? g_la.seq.tick - g_u1.rec_looper_start_tick : 0u)
            : (g_la.seq.tick % pat_len);

        if (on) {
            uint32_t qtick = rel_tick;
            u3_push_undo_track(tr, g_u3_rec_pass_id, "REC PASS");
            if (composer_rec_live_note_on(&g_u1, pat, rel_tick,
                                          (uint8_t)note,
                                          (uint8_t)(vel > 0 ? vel : 100),
                                          &qtick) == 0) {
                for (int i = 0; i < 32; i++) {
                    if (!g_u3_live_notes[i].active) {
                        g_u3_live_notes[i].active = 1u;
                        g_u3_live_notes[i].track = (uint8_t)tr;
                        g_u3_live_notes[i].pitch = (uint8_t)note;
                        g_u3_live_notes[i].start_abs_tick = g_la.seq.tick;
                        g_u3_live_notes[i].start_note_tick = qtick;
                        break;
                    }
                }
                step_lane_invalidate();
                if (g_u1.mode == UI_MODE_STEP)
                    step_lane_publish(&g_u1, tr, -1);
                u2_request_pat_sync(tr);
                g_ui_sent_sig = 0;
            }
        } else {
            for (int i = 0; i < 32; i++) {
                if (g_u3_live_notes[i].active &&
                    (int)g_u3_live_notes[i].track == tr &&
                    (int)g_u3_live_notes[i].pitch == note) {
                    uint32_t dur = (g_la.seq.tick > g_u3_live_notes[i].start_abs_tick)
                        ? (g_la.seq.tick - g_u3_live_notes[i].start_abs_tick)
                        : (uint32_t)PROJ_STEP_TICKS;
                    (void)composer_rec_live_note_off(pat,
                                                     g_u3_live_notes[i].start_note_tick,
                                                     (uint8_t)note, dur);
                    g_u3_live_notes[i].active = 0u;
                    u2_request_pat_sync(tr);
                    g_ui_sent_sig = 0;
                    break;
                }
            }
        }
    }
}

UI_SIZE static int k2_get_bpm_milli(void)
{
    return (int)g_la.seq.bpm_milli;
}

UI_SIZE static float k2_get_eng_param(int track, int id)
{
    return (track >= 0 && track < 16)
        ? engine_param_value(&g_engine, track, id) : 0.0f;
}

UI_SIZE static float k2_get_fx_send(int track, int which)
{
    if (track < 0 || track >= 16) return 0.0f;
    if (which == 0) return g_fx.trk_sends[track].send_a;
    if (which == 1) return g_fx.trk_sends[track].send_b;
    if (which == 2) return g_engine.tracks[track].pan;
    return 0.0f;
}

UI_SIZE static void k2_set_master(float vol)
{
    master_set(vol);
}

UI_SIZE static void k2_set_eng_param(int track, int id, float val)
{
    if (track < 0 || track >= 16) return;
    proj_mark_dirty();
    push_param(track, id, val);
    if (id >= 0 && id < 16) {
        const engine_vtable_t *vt = engine_type(g_engine.tracks[track].type);
        if (vt && id < (int)vt->param_count) {
            const engine_param_info_t *pi = &vt->param_info[id];
            float span = pi->max - pi->min;
            float norm = (span > 0.0f) ? u1_clamp01((val - pi->min) / span) : 0.0f;
            midi_io_send_cc(track, 16 + id, (int)(norm * 127.0f + 0.5f));
        }
    }
}

UI_SIZE static void k2_set_mix(int track, uint8_t domain, float val)
{
    if (track < 0 || track >= 16) return;
    proj_mark_dirty();
    u1_push_fx_domain(track, domain, val);
    if (domain == 1)
        midi_io_send_cc(track, 7, (int)(u1_clamp01(val / MIX_LEVEL_FULL) * 127.0f + 0.5f));
    else if (domain == 2)
        midi_io_send_cc(track, 10, (int)(u1_clamp01((val + 1.0f) * 0.5f) * 127.0f + 0.5f));
    else if (domain == 3)
        midi_io_send_cc(track, 91, (int)(u1_clamp01(val) * 127.0f + 0.5f));
    else if (domain == 4)
        midi_io_send_cc(track, 93, (int)(u1_clamp01(val) * 127.0f + 0.5f));
}

UI_SIZE static void k2_mark_dirty(void)
{
    proj_mark_dirty();
}

UI_SIZE static void k2_apply_audibility(void)
{
    u1_apply_track_audibility();
}

UI_SIZE static int k2_seq_cmd(uint8_t type, uint8_t scope, uint8_t domain,
                      uint16_t a, uint16_t b, float value)
{
    cmd_t c;

    memset(&c, 0, sizeof c);
    c.type = type;
    c.scope = scope;
    c.domain = domain;
    c.a = a;
    c.b = b;
    c.value = value;
    return seq_cmd_push_raw(&c);
}

UI_SIZE static void k2_push_undo_track(int track, uint32_t gid, const char *label)
{
    u3_push_undo_track(track, gid, label);
}

UI_SIZE static void k2_push_undo_pat(int track, proj_pattern_t *pat,
                             uint32_t gid, const char *label)
{
    u3_push_undo_pat(track, pat, gid, label);
}

UI_SIZE static void k2_sync_pattern(int track)
{
    u2_request_pat_sync(track);
}

UI_SIZE static void k2_live_shape(int track)
{
    ses_live_adopt_shape(&g_ses, track);
}

UI_SIZE void u3_record_autom(int tr, int kind, uint16_t addr, float norm_01)
{
    static uint32_t s_full_ms;
    proj_pattern_t *pat;
    proj_lane_t *lane;
    uint32_t rel_tick, win_start;
    int lane_idx;
    int is_new = 0;

    if (tr < 0 || tr >= PROJ_TRACKS || kind < 0) return;
    if (!g_playing) return;         /* stopped: no automation to take over */
    if (!g_u1.rec_recording) {
        /* Not recording: a twist of an automated parameter bypasses its
         * lane, so the knob wins until BYPASS on the AUTOM page re-engages
         * the automation.  Keyed by destination, not lane slot. */
        int rc = 0;

        pat = u2_active_pattern(tr);
        lane = pat ? proj_lane_find(pat, kind, addr) : NULL;
        if (lane && lane->used && (lane->count > 0u || lane->has_default) &&
            !lane->mute)
            rc = autom_bypass_set(tr, lane->kind, lane->addr, 1);
        if (rc > 0) {
            u3_toast("AUTOM BYPASS", "AUTOM PAGE: RE-ENABLE");
            g_ui_sent_sig = 0;
        } else if (rc < 0) {
            uint32_t now = hal_millis();

            if (s_full_ms == 0u || (uint32_t)(now - s_full_ms) >= 800u) {
                s_full_ms = now ? now : 1u;
                u3_toast("AUTOM BYPASS FULL", "16 DESTINATIONS");
                g_ui_sent_sig = 0;
            }
        }
        return;
    }

    pat = u2_active_pattern(tr);
    if (!pat || pat->length == 0u) return;

    lane = proj_lane_find(pat, kind, addr);
    if (lane && lane->lock) return;

    if (!lane) {
        int added = proj_lane_add(pat, kind, addr);
        if (added < 0) {
            uint32_t now = hal_millis();
            if (s_full_ms == 0u || (uint32_t)(now - s_full_ms) >= 800u) {
                s_full_ms = now ? now : 1u;
                u3_toast("AUTOM FULL", "ALL SLOTS USED");
            }
            ui_snprintf(g_status, sizeof g_status, "AUTOM SLOTS FULL");
            g_ui_sent_sig = 0;
            return;
        }
        is_new = 1;
        lane = proj_lane_get(pat, added);
    }
    if (!lane || lane->lock) return;
    lane_idx = (int)(lane - &pat->lane[0]);
    if (lane_idx < 0 || lane_idx >= PROJ_LANES) return;

    u3_push_undo_track(tr, g_u3_rec_pass_id, "REC AUTOM");
    /* A touch lands on the lane's RES grid: RES is how fine the recorded
     * steps can be. */
    {
        uint32_t g = proj_lane_res_ticks(lane);

        rel_tick = g_la.seq.tick % pat->length;
        rel_tick -= rel_tick % (g ? g : 1u);
    }
    win_start = g_u4_rec_last_valid[tr][lane_idx]
        ? g_u4_rec_last_tick[tr][lane_idx] : rel_tick;
    if (autom_touch(lane, rel_tick, u1_clamp01(norm_01), win_start) == 0) {
        /* Recording into a lane takes over its playback again: the events
         * just written must be audible even if the lane was bypassed. */
        (void)autom_bypass_set(tr, lane->kind, lane->addr, 0);
        pat->used = 1;
        g_u4_rec_last_tick[tr][lane_idx] = rel_tick;
        g_u4_rec_last_valid[tr][lane_idx] = 1u;
        g_u4_rec_touched[tr] |= (uint16_t)(1u << lane_idx);
        if (tr == g_track) {
            g_u1.autom_lane = (uint8_t)lane_idx;
            g_u1.autom_dest_idx = (uint8_t)composer_autom_find_dest_idx(
                track_type(), kind, addr);
            if (g_u1.mode == UI_MODE_AUTOM) {
                composer_autom_sync_view(&g_u1, pat, g_la.seq.tick);
            }
        }
        if (is_new) {
            char lbuf[24];
            char detail[40];

            composer_autom_dest_label((int)g_engine.tracks[tr].type,
                                      kind, addr, lbuf, sizeof lbuf);
            ui_snprintf(detail, sizeof detail, "L%02d %s",
                        lane_idx + 1, lbuf);
            u3_toast("REC AUTOM", detail);
            ui_snprintf(g_status, sizeof g_status, "REC %s", detail);
        }
        g_ui_sent_sig = 0;
    }
}

const ui_knob_env_t s_k2_env = {
    .st = &g_u1,
    .master_vol = &g_master,
    .master_max = MASTER_MAX,
    .master_default = MASTER_DEFAULT,
    .cue_level = &g_u1_cue_level,
    .rand_amt = &g_u1_rand_amt,
    .rep_rate = &g_u1_rep_rate,
    .rep_feel = &g_u1_rep_feel,
    .transpose = g_u1_transpose,
    .finetune = g_u1_finetune,
    .trk_base_vol = g_u1_trk_base_vol,
    .trk_comp_amt = g_u1_trk_comp_amt,
    .trk_send_c = g_u1_trk_send_c,
    .rng_state = &g_u3_rng,
    .get_bpm_milli = k2_get_bpm_milli,
    .get_eng_param = k2_get_eng_param,
    .get_fx_send = k2_get_fx_send,
    .set_master = k2_set_master,
    .set_eng_param = k2_set_eng_param,
    .set_mix = k2_set_mix,
    .apply_audibility = k2_apply_audibility,
    .seq_cmd = k2_seq_cmd,
    .push_undo_track = k2_push_undo_track,
    .push_undo_pat = k2_push_undo_pat,
    .sync_pattern = k2_sync_pattern,
    .live_shape = k2_live_shape,
    .mark_dirty = k2_mark_dirty,
    .record_autom = u3_record_autom
};

/* "Blank" is not a list of screens -- it is "this screen's ui_*_knob_map
 * does not exist".  A screen with a real map always uses it (MASTER FX was once
 * listed here and its effect boards could not be edited).  The weak symbols
 * are the single source of truth; u1_knob_blank_name() is then only the name
 * the takeover shows. */
typedef struct {
    int (*map)(ui_ctx_t *c, int shift, ui_knob_slot_t out[15]);
    int (*turn)(ui_ctx_t *c, int knob, int delta_steps, int shift);
    const char *name;
} u1_knob_screen_t;

UI_SIZE static int u1_map_sound(ui_ctx_t *c, int sh, ui_knob_slot_t out[15])
{
    (void)sh;
    ui_sound_knob_map(c, out);
    return 0;
}

UI_SIZE static u1_knob_screen_t u1_knob_screen(void)
{
    u1_knob_screen_t sc = { NULL, NULL, NULL };

    switch (u4_active_overlay()) {
    case U4_OV_MASTER:
        sc.map = ui_fxpage_knob_map;
        sc.turn = ui_fxpage_knob;
        sc.name = "MASTER FX";
        return sc;
    case U4_OV_PROJECT:
        sc.map = ui_project_knob_map;
        sc.turn = ui_project_knob;
        sc.name = "PROJECT";
        return sc;
    case U4_OV_MOD:
        sc.map = ui_mod_knob_map;
        sc.turn = ui_mod_knob;
        sc.name = "MOD";
        return sc;
    case U4_OV_TEXTENTRY:
        sc.name = "TEXT ENTRY";
        return sc;
    default:
        break;
    }
    switch (g_u1.mode) {
    case UI_MODE_STEP:
        sc.map = ui_step_knob_map;
        sc.turn = ui_step_knob;
        sc.name = "STEP";
        return sc;
    case UI_MODE_AUTOM:
        sc.map = ui_autom_knob_map;
        sc.turn = ui_autom_knob;
        sc.name = "AUTOM";
        return sc;
    case UI_MODE_MIX:
        sc.map = ui_mix_knob_map;
        sc.turn = ui_mix_knob;
        sc.name = "MIX";
        return sc;
    case UI_MODE_SESSION:
    case UI_MODE_SONG:
        sc.map = ui_session_knob_map;
        sc.turn = ui_session_knob;
        sc.name = composer_mode_name(g_u1.mode);
        return sc;
    case UI_MODE_FILTER:
        sc.map = ui_filter_knob_map;
        sc.turn = ui_filter_knob;
        sc.name = "FILTER";
        return sc;
    /* The five settings pages own their dial board, K0/K5 included. */
    case UI_MODE_MIDI:
        sc.map = ui_midi_knob_map;
        sc.turn = ui_midi_knob;
        sc.name = "MIDI";
        return sc;
    case UI_MODE_SYNC:
        sc.map = ui_sync_knob_map;
        sc.turn = ui_sync_knob;
        sc.name = "SYNC";
        return sc;
    case UI_MODE_RECSETUP:
        sc.map = ui_recsetup_knob_map;
        sc.turn = ui_recsetup_knob;
        sc.name = "REC SET";
        return sc;
    case UI_MODE_DISPLAY:
        sc.map = ui_display_knob_map;
        sc.turn = ui_display_knob;
        sc.name = "DISPLAY";
        return sc;
    case UI_MODE_SYSTEM:
        sc.map = ui_system_knob_map;
        sc.turn = ui_system_knob;
        sc.name = "SYSTEM";
        return sc;
    default:
        sc.map = u1_map_sound;
        sc.turn = ui_sound_knob;
        sc.name = "SOUND";
        return sc;
    }
}

/* The screen name for the takeover, only when the screen really has no map. */
UI_SIZE static const char *u1_knob_blank_name(void)
{
    u1_knob_screen_t sc = u1_knob_screen();

    return sc.map ? NULL : sc.name;
}

/* A screen with no knob map: K0/K5 only, everything else blank. */
UI_SIZE static void u1_knob_blank_slots(int sh, ui_knob_slot_t out[15])
{
    ui_knob_slot_init15(out);
    ui_frame_knob_fill(&g_ui_ctx, sh, out);
}

UI_SIZE static int u1_knob_slots_live(const ui_knob_slot_t out[15])
{
    for (int k = 0; k < 15; k++)
        if (out[k].mapped) return 1;
    return 0;
}

UI_SIZE int u1_core_knobs(void)
{
    /* The FM and WT core pages, the FM envelope page, the FILTER page, the
     * STEP lane board, the AUTOM page, the MIX strip and the FX section free
     * K0 (VOL) and K5 (TEMPO) for the screen -- all fifteen knobs are part
     * of the board.  AUTOM has only four live cells (LANE, DEST, RES,
     * LENGTH); the rest stay blank instead of falling back to VOL/TEMPO.
     * MIX needs K0/K1/K2 for SEND A/SEND B/PAN (Row 1 Col 1..3) and its
     * other twelve cells must stay blank, so the frame's fixed pair cannot
     * be drawn there.  Every other screen, overlay and SOUND bank keeps the
     * frame's fixed pair. */
    if (u4_active_overlay() == U4_OV_MASTER) return 1;
    if (u4_active_overlay() == U4_OV_MOD) return 1;
    return u4_active_overlay() == U4_OV_NONE &&
           ((g_u1.mode == UI_MODE_SOUND &&
             (ui_sound_core_page(&g_ui_ctx) ||
              ui_sound_env_page(&g_ui_ctx))) ||
            g_u1.mode == UI_MODE_FILTER ||
            g_u1.mode == UI_MODE_AUTOM ||
            g_u1.mode == UI_MODE_SESSION ||
            g_u1.mode == UI_MODE_MIDI ||
            g_u1.mode == UI_MODE_SYNC ||
            g_u1.mode == UI_MODE_RECSETUP ||
            g_u1.mode == UI_MODE_DISPLAY ||
            g_u1.mode == UI_MODE_SYSTEM ||
            g_u1.mode == UI_MODE_SONG ||
            g_u1.mode == UI_MODE_MIX ||
            g_u1.mode == UI_MODE_STEP);
}

/* The SOUND START page is the engine/instrument carousel: it has no knob
 * board of its own, so the frame's fixed VOL/TEMPO pair is withdrawn there
 * too and the knobs are inert (the sparse-board convention). */
UI_SIZE static int u1_sound_carousel(void)
{
    return g_u1.mode == UI_MODE_SOUND && g_ui_ctx.page <= 0 &&
           u4_active_overlay() == U4_OV_NONE;
}

UI_SIZE void u1_knob_mode_slots(int shift, ui_knob_slot_t out[15])
{
    int sh = shift ? 1 : 0;

    ui_knobs_attach(&s_k2_env);
    u4_sync_ui_ctx(0);
    g_ui_ctx.mode = g_u1.mode;
    g_ui_ctx.shift = sh;

    {
        u1_knob_screen_t sc = u1_knob_screen();

        /* Blank is derived, never listed: no map -> blank slots. */
        if (sc.map) sc.map(&g_ui_ctx, sh, out);
        else u1_knob_blank_slots(sh, out);
    }

    /* K0/K5 are the frame's VOL/TEMPO everywhere except the FM core page,
     * where the board owns all 15 knobs, and the SOUND carousel, which owns
     * none. */
    if (!u1_core_knobs() && !u1_sound_carousel())
        ui_frame_knob_fill(&g_ui_ctx, sh, out);
    for (int k = 0; k < 15; k++) {
        if (out[k].mapped && !g_u1_knob_caught[sh][k]) {
            out[k].has_ghost = 1u;
            out[k].ghost_norm = u1_clamp01(g_u1_knob_pos[sh][k]);
        }
    }
}

/* A screen may have a map function and still own no dials at all (the MOD
 * MATRIX page, the SOUND carousel, SONG page 1).  Those boards are blank:
 * a turn must stay silent and Shift must not open an empty knob map. */
UI_SIZE int u1_knob_board_live(void)
{
    ui_knob_slot_t slots[15];

    u1_knob_mode_slots(0, slots);
    return u1_knob_slots_live(slots);
}

/* UX v2: turning a knob edits in place and the page highlight jumps to that
 * parameter.  SOUND lists every engine parameter, so the row (and its page)
 * can follow the knob; the encoder then continues on the same parameter. */
UI_SIZE static void u1_sound_hl_follow(int knob, int sh)
{
    (void)sh;
    /* The board shows the parameter; the turned knob is its own highlight and
     * the bank never moves.  K0/K5 join
     * in on the FM core page, where they are board knobs. */
    if (knob >= 0 && knob < 15 &&
        ((knob != 0 && knob != 5) || u1_core_knobs()))
        g_ui_ctx.hl = (int8_t)knob;
}


UI_SIZE static void u1_knob_hl_follow(int knob, int sh)
{
    int field;

    u1_knob_mode_slots(sh, g_u1_knob_slots);
    field = g_u1_knob_slots[knob].field;
    if (field >= 0 && field < u1_nav_count()) {
        g_u1.hl_index = field;
    }
}

UI_SIZE int u1_knob_mode_turn(int knob, int delta_steps, int shift)
{
    int sh = shift ? 1 : 0;
    int did = 0;

    if (knob < 0 || knob >= 15 || delta_steps == 0) return 0;
    {
        u1_knob_screen_t sc;

        ui_knobs_attach(&s_k2_env);
        u4_sync_ui_ctx(0);
        g_ui_ctx.mode = g_u1.mode;
        g_ui_ctx.shift = sh;
        sc = u1_knob_screen();
        if (ui_knob_is_fixed(knob) && !u1_core_knobs()) {
            int screen_owns = 0;
            if (u1_sound_carousel()) return 0;
            if (g_u1.mode == UI_MODE_SOUND && g_ui_ctx.page > 0 && sc.map) {
                ui_knob_slot_t tmp[15];
                sc.map(&g_ui_ctx, sh, tmp);
                screen_owns = tmp[knob].mapped ? 1 : 0;
            }
            if (!screen_owns)
                return ui_frame_knob_turn(&g_ui_ctx, knob, delta_steps, sh);
        }
        /* A screen with a map dispatches to it; a screen without one edits
         * nothing (blank is derived from the map symbol, never listed). */
        if (!sc.map || !sc.turn) return 0;
        did = sc.turn(&g_ui_ctx, knob, delta_steps, sh);
    }
    if (did < 0) return -1;
    if (did && u4_active_overlay() == U4_OV_NONE) {
        if (g_u1.mode == UI_MODE_SOUND) u1_sound_hl_follow(knob, sh);
        else u1_knob_hl_follow(knob, sh);
    }
    return did;
}

UI_SIZE float u1_knob_current_norm(int knob, int shift)
{
    if (knob < 0 || knob >= 15) return 0.5f;
    u1_knob_mode_slots(shift, g_u1_knob_slots);
    return g_u1_knob_slots[knob].mapped
        ? u1_clamp01(g_u1_knob_slots[knob].norm) : 0.5f;
}

UI_SIZE void u1_refresh_knob_catch(void)
{
    for (int s = 0; s < 2; s++) {
        for (int k = 0; k < 15; k++)
            g_u1_knob_caught[s][k] = 1;
    }
}

UI_SIZE void u1_apply_knob_turn(int knob, int shift, int delta_steps,
                               int fire_takeover, int is_ghost, float ghost_01)
{
    int sh = shift ? 1 : 0;
    const ui_knob_slot_t *sl;
    char ctx[24];

    if (knob < 0 || knob >= 15) return;
    /* A knob turned under Shift is a Shift combo: it cancels the full-screen
     * knob map for this hold, exactly like Shift+encoder and Shift+button.
     * The page keeps its value popup, so the map can never alternate with
     * the page while a knob is moving (the MASTER FX ducker flicker). */
    if (sh) g_u1_shift_map_block = 1;
    /* A modal SOUND Rule E list owns the turn: the knob moves the list's
     * pick (ui_sound_knob) and no takeover overlay is drawn over the list,
     * so the list's own redraw is the only thing on screen. */
    if (fire_takeover && g_u1.mode == UI_MODE_SOUND &&
        ui_sound_choice_open())
        fire_takeover = 0;
    if (!is_ghost && delta_steps != 0) {
        int did = u1_knob_mode_turn(knob, delta_steps, sh);
        if (did < 0) return;
        if (did) g_ui_sent_sig = 0;
    }
    u1_knob_mode_slots(sh, g_u1_knob_slots);
    /* No live dials on this screen: the turn edits nothing and arms no
     * takeover (an all-blank Shift map is worse than no feedback). */
    if (!u1_knob_slots_live(g_u1_knob_slots)) return;
    sl = &g_u1_knob_slots[knob];

    if (!sl->mapped) {
        const char *blank = u1_knob_blank_name();

        if (!fire_takeover) return;
        g_u1_hl_knob = (int8_t)knob;
        g_u1_hl_knob_shift = (uint8_t)sh;
        if (blank) {
            /* Say which screen this is instead of "UNMAPPED" with no
             * place attached. */
            bt_takeover_fire_ghost(blank, "\xe2\x80\x94", "NO KNOBS",
                                   0.0f, 0, 0.0f);
            ui_snprintf(g_status, sizeof g_status, "%s", blank);
        } else {
            bt_takeover_fire_ghost("-", "\xe2\x80\x94", "UNMAPPED",
                                   0.0f, 0, 0.0f);
            ui_snprintf(g_status, sizeof g_status, "%s \xe2\x80\x94",
                        sl->label[0] ? sl->label : "-");
        }
        return;
    }

    if (is_ghost) {
        ui_snprintf(ctx, sizeof ctx, "PICKUP %d%%",
                 (int)(u1_clamp01(ghost_01) * 100.0f + 0.5f));
    } else {
        ui_snprintf(ctx, sizeof ctx, "T%02d %s", g_track + 1,
                 composer_mode_name(g_u1.mode));
    }

    if (fire_takeover) {
        g_u1_hl_knob = (int8_t)knob;
        g_u1_hl_knob_shift = (uint8_t)sh;
        bt_takeover_fire_ghost(sl->label, sl->value, ctx, sl->norm,
                               is_ghost, ghost_01);
        ui_snprintf(g_status, sizeof g_status, "%s %s", sl->label, sl->value);
    }
}

/* The clicky screen encoder edits the highlighted cell of the SOUND board.
 * The 15 knobs arm the takeover on every turn (u1_apply_knob_turn);
 * the encoder goes through the mode's own handler, so the frame arms the same
 * state here after a cell edit.  The popup reads the label and value from the
 * same slot map the knobs read at draw time, so it always shows the edited
 * value and its unit.  Shift is a bigger step, never a layer. */
UI_SIZE void u1_encoder_takeover(int cell)
{
    const ui_knob_slot_t *sl;
    char ctx[24];

    if (cell < 0 || cell >= 15) return;
    u1_knob_mode_slots(0, g_u1_knob_slots);
    sl = &g_u1_knob_slots[cell];
    if (!sl->mapped) return;
    ui_snprintf(ctx, sizeof ctx, "T%02d %s", g_track + 1,
                composer_mode_name(g_u1.mode));
    g_u1_hl_knob = (int8_t)cell;
    g_u1_hl_knob_shift = 0;
    bt_takeover_fire_ghost(sl->label, sl->value, ctx, sl->norm, 0, 0.0f);
    ui_snprintf(g_status, sizeof g_status, "%s %s", sl->label, sl->value);
}

#ifdef SIM_BUILD
extern int sim_knob_get(int knob);
#include "sim_harness.h"
#endif

/* A single detent has to stay put for this long before it counts as a real
 * move; a reversing detent inside the same window is ADC chatter.  The awake
 * reversal rule uses the same window, so a reversal behaves the same before
 * and after the knob wakes. */
#define U1_KNOB_REV_MS 60u

/* A resting knob's first click waits this long for a second click the same
 * way.  One lone step is what ADC noise looks like (a resting knob turned
 * itself); two clicks the same way are a turn. */
#define U1_KNOB_PAIR_MS 1500u

/* Live endless-encoder wake filter:
 * - Asleep: a single step is held; a second step the same way within
 *   1500 ms wakes the knob and both are applied (no swallowed first
 *   click).  >= 2 steps in one call wake at once.  A lone step with no
 *   partner is dropped as noise, and a +1/-1 pair within 60 ms is chatter.
 * - Awake (1200 ms hold): same-direction or >= 2 steps pass at once; a single-
 *   step reversal within 60 ms is rejected as chatter, otherwise accepted. */
UI_SIZE static int u1_knob_wake_live(composer_knob_wake_t *w, uint32_t now_ms,
                                     int raw_delta)
{
    int dir, mag, sum;

    if (!w) return 0;
    w->woke = 0u;

    dir = raw_delta > 0 ? 1 : (raw_delta < 0 ? -1 : 0);
    mag = raw_delta > 0 ? raw_delta : -raw_delta;

    if (w->awake &&
        (uint32_t)(now_ms - w->last_active_ms) >=
            (uint32_t)COMPOSER_KNOB_HOLD_MS) {
        w->awake = 0;
        w->last_dir = 0;
    }
    if (w->awake) {
        if (!dir) return 0;
        if (dir == w->last_dir || mag >= 2 ||
            (uint32_t)(now_ms - w->last_active_ms) >= U1_KNOB_REV_MS) {
            w->last_dir = (int8_t)dir;
            w->last_active_ms = now_ms;
            w->pending_dir = 0;
            w->pending_steps = 0;
            w->rev_seen = 0;
            return raw_delta;
        }
        return 0;
    }

    if (!dir) {
        /* A lone step that never got a partner is noise: forget it. */
        if (w->pending_steps > 0 &&
            (uint32_t)(now_ms - w->first_step_ms) >
                (uint32_t)U1_KNOB_PAIR_MS) {
            w->pending_dir = 0;
            w->pending_steps = 0;
        }
        return 0;
    }

    if (w->pending_steps > 0 && w->pending_dir == dir &&
        (uint32_t)(now_ms - w->first_step_ms) <= (uint32_t)U1_KNOB_PAIR_MS) {
        /* The second click the same way: a real turn.  Apply both, so the
         * first click is not lost, and stay awake for the rest. */
        sum = (int)w->pending_steps + mag;
        w->awake = 1;
        w->woke = 1u;
        w->last_dir = (int8_t)dir;
        w->last_active_ms = now_ms;
        w->pending_dir = 0;
        w->pending_steps = 0;
        w->rev_seen = 0;
        return dir * sum;
    }

    if (mag >= 2) {
        w->awake = 1;
        w->woke = 1u;
        w->last_dir = (int8_t)dir;
        w->last_active_ms = now_ms;
        w->pending_dir = 0;
        w->pending_steps = 0;
        w->rev_seen = 0;
        return raw_delta;
    }

    if (w->pending_steps > 0 && w->pending_dir != dir &&
        (uint32_t)(now_ms - w->last_active_ms) <= U1_KNOB_REV_MS) {
        /* A quick opposite detent is the other half of a noise wobble:
         * reject the pair instead of turning it into a move. */
        w->pending_dir = 0;
        w->pending_steps = 0;
        return 0;
    }

    /* A first click (or a stale/reversed one replaced): hold it until its
     * partner arrives. */
    w->pending_dir = (int8_t)dir;
    w->first_step_ms = now_ms;
    w->last_active_ms = now_ms;
    w->pending_steps = (uint8_t)mag;
    return 0;
}

#if !defined(__arm__)
/* Host tests only: drive the exact filter the knob poll path uses.  Kept out
 * of the board image. */
int u1_knob_wake_live_test(composer_knob_wake_t *w, uint32_t now_ms,
                           int raw_delta);

int u1_knob_wake_live_test(composer_knob_wake_t *w, uint32_t now_ms,
                           int raw_delta)
{
    return u1_knob_wake_live(w, now_ms, raw_delta);
}
#endif

/* Content-aware detent shaper:
 * - Short discrete lists (2..4, 5..12, 13..32 items), choice popups, and
 *   UI_CELL_ACTION triggers divide raw encoder detents so one twist doesn't
 *   fly past 8 items.
 * - Small-span integer continuous params (3..24 steps) run 1:1.
 * - Wide continuous sweeps (0..100%, Hz, ms, etc.) keep velocity acceleration. */
UI_SIZE static int u1_knob_shape_delta(int knob, int sh,
                                       const ui_knob_slot_t *sl, int delta)
{
    static int8_t s_knob_sub[15];
    static uint32_t s_knob_ctx[15];
    u4_overlay_t ov;
    uint32_t ctx_key;
    int is_action, is_choice, is_menu_mode, is_disc;
    int items = 0;
    int div = 1, max_step = 100;

    if (knob < 0 || knob >= 15 || !sl || delta == 0) return 0;

    ov = u4_active_overlay();
    ctx_key = ((uint32_t)ov << 20) | ((uint32_t)g_u1.mode << 12) |
              ((uint32_t)g_u1.page << 4) | ((uint32_t)g_track & 0xFu) |
              ((uint32_t)sh << 28);
    if (s_knob_ctx[knob] != ctx_key) {
        s_knob_sub[knob] = 0;
        s_knob_ctx[knob] = ctx_key;
    }

    is_action = (sl->kind == UI_CELL_ACTION);
    is_choice = (ov == U4_OV_NONE && g_u1.mode == UI_MODE_SOUND &&
                 ui_sound_choice_open());
    is_menu_mode = (ov == U4_OV_PROJECT ||
                    (ov == U4_OV_NONE &&
                     (g_u1.mode == UI_MODE_SESSION ||
                      g_u1.mode == UI_MODE_SONG ||
                      g_u1.mode == UI_MODE_MIDI ||
                      g_u1.mode == UI_MODE_SYNC ||
                      g_u1.mode == UI_MODE_RECSETUP ||
                      g_u1.mode == UI_MODE_DISPLAY ||
                      g_u1.mode == UI_MODE_SYSTEM)));
    is_disc = is_choice || (sl->kind == UI_CELL_DISCRETE) ||
              (ov == U4_OV_NONE &&
               ((g_u1.mode == UI_MODE_SOUND &&
                 ui_sound_knob_discrete(&g_ui_ctx, knob)) ||
                (g_u1.mode == UI_MODE_STEP && ui_step_knob_disc(knob, sh)))) ||
              (is_menu_mode &&
               !(sl->max > sl->min && (sl->max - sl->min) > 32.0f));

    if (sl->max > sl->min) {
        float st = sl->step > 0.0f ? sl->step : 1.0f;
        float span = (sl->max - sl->min) / st;

        items = (span < 1000.0f) ? ((int)(span + 0.5f) + 1) : 1000;
    }

    if (is_action) {
        div = 4;
        max_step = 1;
    } else if (is_disc) {
        if (items == 0) {
            div = 3; max_step = 2;
        } else if (items <= 4) {
            div = 4; max_step = 1;
        } else if (items <= 12) {
            div = 3; max_step = 2;
        } else if (items <= 32) {
            div = 2; max_step = 2;
        } else {
            int m = delta < 0 ? -delta : delta;

            s_knob_sub[knob] = 0;
            return (m >= 4) ? ((delta * 3) / 2) : delta;
        }
    } else {
        s_knob_sub[knob] = 0;
        if (items > 2 && items <= 24) return delta;
        {
            int m = delta < 0 ? -delta : delta;
            int sgn = delta < 0 ? -1 : 1;

            if (m == 2) return sgn * 3;
            if (m == 3) return sgn * 6;
            if (m >= 4) return delta * 3;
            return delta;
        }
    }

    if ((s_knob_sub[knob] > 0 && delta < 0) ||
        (s_knob_sub[knob] < 0 && delta > 0)) {
        s_knob_sub[knob] = 0;
    }
    {
        int acc = (int)s_knob_sub[knob] + delta;
        int steps = acc / div;

        s_knob_sub[knob] = (int8_t)(acc - steps * div);
        if (steps > max_step) steps = max_step;
        if (steps < -max_step) steps = -max_step;
        return steps;
    }
}

/* The HAL owns the 15-knob scan.  The app only maps the printed knob index
 * to its slot and consumes the filtered step; u1_knob_wake_live() gates
 * every knob against ADC noise. */
UI_SIZE void knob_poll(void)
{
    int i;
    int sh = g_shift ? 1 : 0;
    uint32_t now = hal_millis();

    for (i = 0; i < 15; i++) {
        int slot = hal_knobs15_slot(i);
        int raw_delta = 0;
        int accepted;

        if (slot < 0) continue;
#ifdef SIM_BUILD
        {
            uint16_t raw_val = (uint16_t)sim_knob_get(i);

            if (!g_u1_sim_primed[i]) {
                g_u1_sim_raw_a[i] = raw_val;
                g_u1_sim_primed[i] = 1;
                (void)hal_knobs15_take_delta(slot);
                continue;
            }
            if (raw_val != g_u1_sim_raw_a[i]) {
                int diff = (int)raw_val - (int)g_u1_sim_raw_a[i];

                g_u1_sim_raw_a[i] = raw_val;
                raw_delta = diff >= 0 ? (diff + 20) / 40 : (diff - 20) / 40;
                if (raw_delta == 0) raw_delta = diff > 0 ? 1 : -1;
            }
            raw_delta += sim_harness_take_delta(i);
        }
#else
        raw_delta = hal_knobs15_take_delta(slot);
#if SOAK
        raw_delta += soak_knob_take(i);
#endif
#endif
        accepted = u1_knob_wake_live(&g_u1_knob_wake[i], now, raw_delta);
        if (g_u1_knob_wake[i].woke != 0u)
            composer_knob_wake_record(&g_u1_wake_stats, i);
        if (accepted == 0) continue;

        /* The STEP page's SOURCE carousel has no knobs; an overlay drawn
         * over it (MASTER FX, MOD, PROJECT) owns them. */
        if (u4_active_overlay() == U4_OV_NONE &&
            g_u1.mode == UI_MODE_STEP && gen_board_carousel_open())
            continue;
        u1_knob_mode_slots(sh, g_u1_knob_slots);
        if (!g_u1_knob_slots[i].mapped) {
            /* A knob with nothing on this page edits nothing and shows
             * nothing: its "UNMAPPED" bar popped up empty on its own
             * whenever a resting knob's single noise step was accepted.
             * Shift+turn still counts as a combo, so the Shift map stays
             * closed. */
            if (sh) g_u1_shift_map_block = 1;
            continue;
        }
        g_user_input_ms = now;     /* the autosave quiet window */
        accepted = u1_knob_shape_delta(i, sh, &g_u1_knob_slots[i], accepted);
        if (accepted == 0) continue;
        g_u1_knob_caught[sh][i] = 1;
        u1_apply_knob_turn(i, sh, accepted, 1, 0, g_u1_knob_pos[sh][i]);
        g_u1_knob_pos[sh][i] = g_u1_knob_slots[i].mapped
            ? u1_clamp01(g_u1_knob_slots[i].norm) : 0.5f;
    }
}
