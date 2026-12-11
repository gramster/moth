/* Input: overlay dispatch, the scale/choice/track-settings menus, the keypad,
 * pad, button, encoder and MIDI poll paths.  Moved verbatim out of main.c.
 *
 * seq_cmd_push and audio_priority_init stay in main.c.
 */
#include "composer_internal.h"
#include "usb_syslog.h"
#include "step_lane.h"
#include "ui_mod.h"
#include "fw_update.h"
#include "boot_splash.h"

UI_SIZE u4_overlay_t u4_active_overlay(void)
{
    if (ui_textentry_active()) return U4_OV_TEXTENTRY;
    if (g_u1_project_overlay && ui_project_draw) return U4_OV_PROJECT;
    if (g_u1_master_overlay) return U4_OV_MASTER;
    if (g_u1_mod_overlay) return U4_OV_MOD;
    return U4_OV_NONE;
}

/* Encoder fine-tune state: hold encoder + turn works on any dial board;
 * quick click on a continuous cell (SOUND / FX level 2) toggles fine latch. */
static uint8_t s_enc_down;
static uint8_t s_enc_turned;
static uint8_t s_enc_deferred;
static uint8_t s_enc_fine_latch;
static void u1_page_move(int dir);
/* STEP: the step each pad's press landed on, plus 1 (0 = no STEP press);
 * its release goes there too. */
static int16_t s_pad_step[8][16];

UI_SIZE void u4_clear_overlays(void)
{
    s_enc_fine_latch = 0;
    g_u1.page = 0;
    g_u1.step_first = 0;
    g_u1_master_overlay = 0;
    g_u1_project_overlay = 0;
    g_u1_mod_overlay = 0;
    ui_textentry_close();
}

typedef struct {
    int            id;
    u4_mode_ops_t  ops;
} u4_mode_entry_t;

/* STEP pad gesture: tap places/erases, hold (350 ms) selects for Step Lock,
 * a second pad on the same lane paints.  Main context only. */
static step_lane_gesture_t g_u2_step_gesture;

UI_SIZE static int u1_enc_active_cell(void)
{
    if (g_u1_hl_knob >= 0 && g_u1_hl_knob < 15) return g_u1_hl_knob;
    return g_ui_ctx.hl;
}

UI_SIZE static int u1_enc_can_fine(void)
{
    u4_overlay_t ov = u4_active_overlay();

    if (ov == U4_OV_NONE) {
        if (g_u1.mode == UI_MODE_SOUND)
            return ui_sound_encoder_takeover_cell(&g_ui_ctx, u1_enc_active_cell());
        if (g_u1.mode == UI_MODE_FILTER) return 1;
        return 0;
    }
    if (ov == U4_OV_MASTER) return ui_fxpage_level() == 2;
    if (ov == U4_OV_MOD) return ui_mod_page() == UI_MOD_PAGE_KNOBS;
    return 0;
}

UI_SIZE static int u1_enc_can_latch_fine(void)
{
    u4_overlay_t ov = u4_active_overlay();

    if (ov == U4_OV_NONE && g_u1.mode == UI_MODE_SOUND) {
        int cell = u1_enc_active_cell();
        return ui_sound_encoder_takeover_cell(&g_ui_ctx, cell) &&
               !ui_sound_cell_is_choice(&g_ui_ctx, cell);
    }
    if (ov == U4_OV_MASTER && ui_fxpage_level() == 2) return 1;
    return 0;
}

UI_SIZE static void u1_step_undo(void *user, const proj_pattern_t *pat)
{
    (void)user;
    if (pat) u3_push_undo_pat(g_track, pat, 0u, "STEP LANE");
}

#define U4_OP_ENT(id_, pfx_) { (id_), { pfx_##_enter, pfx_##_pad, \
    pfx_##_button, pfx_##_encoder, pfx_##_draw, pfx_##_leds } }

UI_SIZE static int u4_lookup_ops(const u4_mode_entry_t *tab, size_t n, int id,
                                 u4_mode_ops_t *out)
{
    for (size_t i = 0; i < n; i++) {
        if (tab[i].id == id && tab[i].ops.draw) {
            *out = tab[i].ops;
            return 1;
        }
    }
    return 0;
}

/* FILTER keeps SOUND's playable keyboard on pad rows 2..7 (same notes,
 * same lights); rows 0..1, SOUND's preset slots, stay dark and inert. */
UI_SIZE static void u4_filter_pad(ui_ctx_t *c, int row, int col, int vel,
                                  bool down)
{
    if (row < 2) ui_filter_pad(c, row, col, vel, down);
    else if (ui_sound_pad) ui_sound_pad(c, row, col, vel, down);
}

UI_SIZE static void u4_filter_leds(ui_ctx_t *c, uint8_t led[8][16])
{
    if (!led) return;
    if (ui_sound_leds) ui_sound_leds(c, led);
    else memset(led, 0, 8u * 16u);
    memset(led, 0, 2u * 16u);
}

UI_SIZE int u4_mode_ops(int mode, u4_overlay_t ov, u4_mode_ops_t *out)
{
    static const u4_mode_entry_t ov_tab[] = {
        U4_OP_ENT(U4_OV_MASTER, ui_fxpage),
        U4_OP_ENT(U4_OV_PROJECT, ui_project),
        U4_OP_ENT(U4_OV_MOD, ui_mod),
        { U4_OV_TEXTENTRY, { NULL, ui_textentry_pad, ui_textentry_button,
                             ui_textentry_encoder, ui_textentry_draw,
                             ui_textentry_leds } },
    };
    static const u4_mode_entry_t mode_tab[] = {
        U4_OP_ENT(UI_MODE_SESSION, ui_session),
        U4_OP_ENT(UI_MODE_SONG, ui_session),
        U4_OP_ENT(UI_MODE_SOUND, ui_sound),
        { UI_MODE_FILTER, { ui_filter_enter, u4_filter_pad,
                            ui_filter_button, ui_filter_encoder,
                            ui_filter_draw, u4_filter_leds } },
        /* The five settings pages (col 18 R1..R5). */
        U4_OP_ENT(UI_MODE_MIDI, ui_midi),
        U4_OP_ENT(UI_MODE_SYNC, ui_sync),
        U4_OP_ENT(UI_MODE_RECSETUP, ui_recsetup),
        U4_OP_ENT(UI_MODE_DISPLAY, ui_display),
        U4_OP_ENT(UI_MODE_SYSTEM, ui_system),
    };

    if (!out) return 0;
    memset(out, 0, sizeof *out);
    if (u4_lookup_ops(ov_tab, sizeof ov_tab / sizeof ov_tab[0], (int)ov, out))
        return 1;
    return u4_lookup_ops(mode_tab, sizeof mode_tab / sizeof mode_tab[0],
                         mode, out);
}

UI_SIZE frame_screen_t u1_frame_screen(void)
{
    return frame_screen_from(g_u1.mode, (int)u4_active_overlay());
}

UI_SIZE void u4_sync_ui_ctx(int reset_hl)
{
    proj_project_t *p = proj_get();
    uint32_t beat_ticks = (p && p->ts_den > 0u)
        ? ((uint32_t)PROJ_BAR_TICKS / (uint32_t)p->ts_den) : (uint32_t)PROJ_PPQN;
    uint32_t bar_ticks = (p && p->ts_num > 0u)
        ? (uint32_t)p->ts_num * beat_ticks : (uint32_t)PROJ_BAR_TICKS;

    g_ui_ctx.p = p;
    g_ui_ctx.play = &g_play;
    g_ui_ctx.ses = &g_ses;
    g_ui_ctx.mode = g_u1.mode;
    g_ui_ctx.track = g_track;
    g_ui_ctx.focus_track = -1;
    g_ui_ctx.shift = g_shift;
    g_ui_ctx.playing = g_playing;
    g_ui_ctx.blink = g_u1.blink_phase;
    g_ui_ctx.bar = (int)(g_la.seq.tick / (bar_ticks > 0u ? bar_ticks : PROJ_BAR_TICKS)) + 1;
    if (u1_frame_screen() == FRAME_SCREEN_MOD)
        g_u1.page = 0;
    g_ui_ctx.page = g_u1.page;
    g_ui_ctx.step_first = g_u1.step_first;
    if (g_u1.mode == UI_MODE_STEP)
        g_ui_ctx.step_pages = step_lane_page_count(g_track);
    else if (g_u1.mode == UI_MODE_AUTOM)
        g_ui_ctx.step_pages =
            composer_autom_page_count(&g_u1, u2_active_pattern(g_track));
    else
        g_ui_ctx.step_pages = 0;
    {
        int fpc = frame_page_count(u1_frame_screen(), &g_ui_ctx);

        if (fpc > 0) {
            g_u1.page_count = fpc;
            /* A screen that lost pages (a shorter engine) must not be left
             * on a page it no longer has. */
            if (g_u1.page >= fpc) g_u1.page = fpc - 1;
            g_ui_ctx.page = g_u1.page;
        }
    }
    bt_frame_page(g_u1.page + 1,
                  g_u1.page_count > 0 ? g_u1.page_count : 1);
    g_ui_ctx.theme = ui_theme_bigtype();
    g_ui_ctx.dl = &g_ui_dl;
    if (reset_hl) g_ui_ctx.hl = 0;
}

UI_SIZE static void u4_sync_rec_settings(void)
{
    proj_project_t *p = proj_get();

    if (!p) return;
    g_u1.rec_count_in = p->count_in <= 2u ? p->count_in : 2u;
    g_u1.rec_quantise = p->rec_quantise < REC_QUANT_COUNT
        ? p->rec_quantise : 0u;
}

UI_SIZE static void u4_after_mops(void)
{
    g_u1.page = g_ui_ctx.page;
    /* A mode page may ask for another track (the MIDI map's pad grid): the
     * frame selects it here so every one of the 16 tracks is reachable. */
    if (g_ui_ctx.focus_track >= 0) {
        int tr = (int)g_ui_ctx.focus_track;

        g_ui_ctx.focus_track = -1;
        select_track(tr);
        g_ui_ctx.track = g_track;
    }
    /* Count-in and input quantise are settings rows now.  The transport
     * reads the composer state, so keep it in step with the project copy
     * after any overlay edit. */
    u4_sync_rec_settings();
}

UI_SIZE static void u4_dispatch_mode_button(int mb, bool down)
{
    u4_overlay_t ov = u4_active_overlay();
    u4_mode_ops_t mops;

    if (down && ov == U4_OV_NONE && g_u1.mode == UI_MODE_SOUND &&
        mb == UI_BTN_PAGE_DOWN) {
        int pc;
        int pg;

        u4_sync_ui_ctx(0);
        pc = ui_sound_page_count(&g_ui_ctx);
        pg = g_ui_ctx.page;
        if (pg + 1 >= pc) {
            if (!ui_sound_preset_chosen(g_track)) return;
            g_u1_mod_overlay = 1;
            u4_sync_ui_ctx(1);
            ui_mod_enter(&g_ui_ctx);
            ui_snprintf(g_status, sizeof g_status, "MOD");
            g_ui_sent_sig = 0;
            return;
        }
    }
    if (down && ov == U4_OV_MOD && mb == UI_BTN_PAGE_UP &&
        ui_mod_page() == UI_MOD_PAGE_MATRIX) {
        int pc;
        int last_pg;

        g_u1_mod_overlay = 0;
        u4_sync_ui_ctx(0);
        pc = ui_sound_page_count(&g_ui_ctx);
        last_pg = pc > 0 ? pc - 1 : 0;
        g_ui_ctx.page = last_pg;
        g_ui_ctx.hl = ui_sound_first_cell(&g_ui_ctx, last_pg - 1);
        u4_after_mops();
        ui_snprintf(g_status, sizeof g_status, "SOUND");
        g_ui_sent_sig = 0;
        return;
    }
    if (u4_mode_ops(g_u1.mode, ov, &mops) && mops.button) {
        u4_sync_ui_ctx(0);
        mops.button(&g_ui_ctx, mb, down);
        u4_after_mops();
        g_ui_sent_sig = 0;
    }
}

UI_SIZE static void u1_push_scale(int root, int stype)
{
    cmd_t c;
    int st = composer_scale_apply(proj_get(), root, stype);

    if (st < 0) return;
    memset(&c, 0, sizeof c);
    c.type = CMD_TRACK_MUTE;
    c.domain = 4;
    c.a = (uint16_t)(((root % 12) + 12) % 12);
    c.b = (uint16_t)st;
    (void)seq_cmd_push_raw(&c);
    g_ui_sent_sig = 0;
}

UI_SIZE int u1_nav_count(void)
{
    return composer_nav_row_count(&g_u1, track_type());
}

UI_SIZE void u1_choice_close(void)
{
    if (g_u1_choice.active) {
        g_u1_choice.active = 0;
        g_ui_sent_sig = 0;
    }
}

UI_SIZE static void u1_choice_open(u1_choice_kind_t kind, int count, int cur, int track)
{
    if (count < 1) return;
    cur %= count;
    if (cur < 0) cur += count;
    g_u1_choice.active = 1;
    g_u1_choice.kind = (uint8_t)kind;
    g_u1_choice.count = (int16_t)count;
    g_u1_choice.cursor = (int16_t)cur;
    g_u1_choice.target_track = (int8_t)track;
    g_ui_sent_sig = 0;
}

UI_SIZE static void u1_choice_apply(uint8_t kind, int tr, int val)
{
    proj_project_t *p = proj_get();
    proj_track_t *pt = (tr >= 0 && tr < PROJ_TRACKS) ? proj_track(p, tr) : NULL;
    proj_pattern_t *pat = (tr >= 0 && tr < PROJ_TRACKS) ? u2_active_pattern(tr) : NULL;

    switch ((u1_choice_kind_t)kind) {
    case U1_CH_AUTOM_DEST: {
        int kd = 0;
        uint16_t ad = 0;
        proj_lane_t *lane = pat ? proj_lane_get(pat, (int)g_u1.autom_lane) : NULL;
        (void)pt;
        g_u1.autom_dest_idx = (uint8_t)val;
        if (composer_autom_dest_at(track_type(), val, &kd, &ad, NULL) == 0 &&
            lane && lane->used) {
            u3_push_undo_pat(g_track, pat, 0u, "AUTOM DEST");
            lane->kind = (uint8_t)kd;
            lane->addr = ad;
            proj_autom_rev++;
        }
        if (pat) composer_autom_sync_view(&g_u1, pat, g_la.seq.tick);
        break;
    }
    default:
        break;
    }
    g_ui_sent_sig = 0;
}

/* STEP cursor: plain A/B and plain encoder detents walk the step column
 * inside the page; Shift walks the lane (the rows).  A pad hold selects a
 * step directly. */
UI_SIZE static void u1_step_cursor(int col_dir, int lane_dir)
{
    int lane = 0, step = 0;
    int maxs = step_lane_cols(g_track) - 1;     /* view columns (ZOOM) */
    int page_first = g_u1.step_first;
    int page_last = page_first + STEP_PAGE_STEPS - 1;

    if (page_first > maxs) page_first = maxs;
    if (page_last > maxs) page_last = maxs;
    if (page_last < page_first) page_last = page_first;
    if (!step_lane_selected_col(g_track, &lane, &step)) {
        lane = 0;
        step = page_first;
    } else {
        if (col_dir != 0) {
            step += col_dir;
            if (step > page_last) step = page_first;
            if (step < page_first) step = page_last;
        }
        if (lane_dir != 0) {
            lane = (lane + lane_dir + STEP_LANES) % STEP_LANES;
        }
    }
    (void)step_lane_select_col(g_track, lane, step);
    step_lane_publish(&g_u1, g_track, -1);
    if (step_lane_selected(g_track, &lane, &step))
        ui_snprintf(g_status, sizeof g_status, "LOCK V%d S%02d", lane + 1,
                    step + 1);
    g_ui_sent_sig = 0;
}

UI_SIZE void u1_nav_step(int dir)
{
    int n = u1_nav_count();
    int idx;
    u1_choice_close();

    if (g_u1.mode == UI_MODE_STEP) {
        g_u1_hl_knob = -1;
        g_bt_takeover.active = false;
        idx = g_u1.hl_index;
        u1_knob_mode_slots(0, g_u1_knob_slots);
        for (int tries = 0; tries < 15; tries++) {
            idx = (idx + dir + 15) % 15;
            if (g_u1_knob_slots[idx].mapped) break;
        }
        g_u1.hl_index = idx;
        g_ui_sent_sig = 0;
        return;
    }

    idx = g_u1.hl_index;

    g_u1_hl_knob = -1;
    g_bt_takeover.active = false;
    if (n <= 0) n = 1;
    idx += dir;
    if (idx < 0) idx = n - 1;
    if (idx >= n) idx = 0;
    g_u1.hl_index = idx;
    g_ui_sent_sig = 0;
}

UI_SIZE static void u1_reset_knob_default(int knob, int shift)
{
    int sh = shift ? 1 : 0;
    const ui_knob_slot_t *sl;

    if (knob < 0 || knob >= 15) return;
    if (knob == 0 && u1_core_knobs()) {
        if (sh) g_u1_cue_level = 80;
        else master_set(MASTER_DEFAULT);
    } else if (knob == 5 && u1_core_knobs()) {
        if (sh) {
            cmd_t c;
            memset(&c, 0, sizeof c);
            c.type = CMD_TRACK_MUTE;
            c.scope = (uint8_t)g_track;
            c.domain = 3;
            c.value = 0.50f;
            (void)seq_cmd_push_raw(&c);
        } else {
            (void)seq_cmd_push(CMD_SEQ_TEMPO, 0, 0, 0, 120.0f);
        }
    } else {
        float cur;
        int steps;
        u1_knob_mode_slots(sh, g_u1_knob_slots);
        sl = &g_u1_knob_slots[knob];
        if (sl->mapped) {
            cur = u1_clamp01(sl->norm);
            steps = (int)((0.5f - cur) * 50.0f + (0.5f >= cur ? 0.5f : -0.5f));
            if (steps != 0) {
                (void)u1_knob_mode_turn(knob, steps, sh);
            }
        }
    }
    u1_knob_mode_slots(sh, g_u1_knob_slots);
    g_u1_knob_caught[sh][knob] = 1;
    g_u1_knob_pos[sh][knob] = g_u1_knob_slots[knob].mapped
        ? u1_clamp01(g_u1_knob_slots[knob].norm) : 0.5f;
    u1_apply_knob_turn(knob, sh, 0, 1, 0, g_u1_knob_pos[sh][knob]);
}

UI_SIZE void u1_nav_adjust(int detents, int is_push, int is_reset)
{
    int mult = g_shift ? 10 : 1;
    int step = detents * mult;
    float fine = (float)detents * (g_shift ? 0.05f : 0.005f);
    u4_mode_ops_t mops;

    if (g_u1_choice.active) {
        if (is_reset) {
            u1_choice_close();
            return;
        } else if (detents != 0) {
            int n = (int)g_u1_choice.count;
            int cur = ((int)g_u1_choice.cursor + detents * mult) % n;
            if (cur < 0) cur += n;
            g_u1_choice.cursor = (int16_t)cur;
            g_ui_sent_sig = 0;
            return;
        } else if (is_push) {
            uint8_t kind = g_u1_choice.kind;
            int tr = (int)g_u1_choice.target_track;
            int chosen = (int)g_u1_choice.cursor;
            u1_choice_close();
            u1_choice_apply(kind, tr, chosen);
            return;
        }
    }

    if (g_u1_hl_knob >= 0 && g_u1_hl_knob < 15) {
        int k = g_u1_hl_knob;
        int s = g_u1_hl_knob_shift ? 1 : 0;
        if (is_reset) {
            u1_reset_knob_default(k, s);
            return;
        }
        if (detents != 0) {
            int is_fine = (s_enc_down || s_enc_fine_latch) ? 1 : 0;
            int steps = is_fine ? detents : (detents * (g_shift ? 4 : 1));
            if (s_enc_down) s_enc_turned = 1;
            g_u1_knob_caught[s][k] = 1;
            g_ui_ctx.fine = is_fine;
            u1_apply_knob_turn(k, s, steps, 1, 0, 0.0f);
            g_ui_ctx.fine = 0;
            /* The clicky encoder shows the same overlay a printed knob
             * would: Shift on the encoder is coarse, not the Shift layer. */
            if (g_u1.mode == UI_MODE_SOUND &&
                u4_active_overlay() == U4_OV_NONE &&
                ui_sound_encoder_takeover_cell(&g_ui_ctx, k))
                u1_encoder_takeover(k);
            g_u1_knob_pos[s][k] = u1_knob_current_norm(k, s);
        }
        return;
    }

    if (!is_push && !is_reset && detents != 0 &&
        u4_mode_ops(g_u1.mode, u4_active_overlay(), &mops) && mops.encoder) {
        if (s_enc_down) s_enc_turned = 1;
        u4_sync_ui_ctx(0);
        g_ui_ctx.fine = (s_enc_down || s_enc_fine_latch) ? 1 : 0;
        mops.encoder(&g_ui_ctx, detents);
        g_ui_ctx.fine = 0;
        u4_after_mops();
        /* The MOD board's values live on the dial tiles and in the top
         * popup; arm the same takeover a printed knob would so the encoder
         * shows the edited cell, its real unit and its label. */
        if (u4_active_overlay() == U4_OV_MOD && g_ui_ctx.hl >= 0 &&
            g_ui_ctx.hl < 15)
            u1_encoder_takeover(g_ui_ctx.hl);
        /* FX PARAMS (page 2 = level 2): the encoder edits the highlighted
         * tile, so it shows the same popup as the printed knob. */
        if (u4_active_overlay() == U4_OV_MASTER && g_ui_ctx.page == 2 &&
            g_ui_ctx.hl >= 0 && g_ui_ctx.hl < 15)
            u1_encoder_takeover(g_ui_ctx.hl);
        if (g_u1.mode == UI_MODE_SOUND &&
            u4_active_overlay() == U4_OV_NONE &&
            ui_sound_encoder_takeover_cell(&g_ui_ctx, g_ui_ctx.hl))
            u1_encoder_takeover(g_ui_ctx.hl);
        g_ui_sent_sig = 0;
        return;
    }

    if (g_u1.mode == UI_MODE_STEP) {
        /* Encoder: detents walk the step column (Shift: the lane), push
         * toggles Step Lock / Brush, the long push clears the selection.
         * With the SOURCE carousel open, the same clicky encoder slides the
         * white focus frame and its push commits (playing arms, Shift or a
         * stopped transport switches at once); playback never interrupts. */
        if (is_reset) {
            if (gen_board_carousel_open()) {
                gen_board_carousel_toggle(g_track);
                ui_snprintf(g_status, sizeof g_status, "SOURCE");
                g_ui_sent_sig = 0;
                return;
            }
            step_lane_clear_selection(g_track);
            step_lane_publish(&g_u1, g_track, -1);
            ui_snprintf(g_status, sizeof g_status, "BRUSH");
            g_ui_sent_sig = 0;
            return;
        }
        if (gen_board_carousel_open()) {
            proj_pattern_t *pat = u2_active_pattern(g_track);
            int is_sample = composer_is_sample_track(track_type());

            if (detents != 0) {
                int f = gen_board_carousel_turn(detents);

                /* The thing changing is the generator choice: the same
                 * popup names it, with no physical knob behind the turn. */
                g_u1_hl_knob = -1;
                bt_takeover_fire("SOURCE", gen_board_source_name(f), "GEN",
                                 (float)f / (float)(GEN_SOURCES - 1));
                ui_snprintf(g_status, sizeof g_status, "SRC %02d %s", f + 1,
                            gen_board_source_name(f));
                g_ui_sent_sig = 0;
                return;
            }
            if (is_push) {
                int rc = gen_board_carousel_click(g_track, g_playing, g_shift,
                                                 pat, is_sample, u1_step_undo,
                                                 NULL);
                /* A generator needs a clip to write into: a track with none
                 * (e.g. the song moved past its clip) gets a new one, and
                 * the generator fills it once it exists (owner, 2026-12-02). */
                if (gen_board_active(g_track) || gen_board_armed(g_track) > 0)
                    (void)seq_cmd_push(CMD_SES_CLIP_ENSURE, (uint8_t)g_track,
                                       0, 0, 0.0f);
                if (rc == 1)
                    ui_snprintf(g_status, sizeof g_status, "ARMED %s",
                                gen_board_source_name(gen_board_armed(g_track)));
                else if (rc == 2) {
                    ui_snprintf(g_status, sizeof g_status, "SOURCE %s",
                                gen_board_source_name(
                                    gen_board_source(g_track)));
                    if (pat) u2_request_pat_sync(g_track);
                    gen_board_prepare(g_track, pat, is_sample);
                }
                step_lane_publish(&g_u1, g_track, -1);
                g_ui_sent_sig = 0;
                return;
            }
        }
        if (detents != 0) {
            int hl = (g_u1.hl_index >= 0 && g_u1.hl_index < 15)
                ? g_u1.hl_index : 0;

            (void)u1_knob_mode_turn(hl, detents, g_shift ? 1 : 0);
            u1_encoder_takeover(hl);
            g_ui_sent_sig = 0;
            return;
        }
        if (is_push) {
            if (step_lane_selected(g_track, NULL, NULL)) {
                step_lane_clear_selection(g_track);
                ui_snprintf(g_status, sizeof g_status, "BRUSH");
            } else {
                u1_step_cursor(0, 0);
            }
            step_lane_publish(&g_u1, g_track, -1);
            g_ui_sent_sig = 0;
        }
        return;
    }

    if (g_u1.mode == UI_MODE_AUTOM) {
        proj_pattern_t *pat = u2_active_pattern(g_track);
        proj_lane_t *lane = pat ? proj_lane_get(pat, (int)g_u1.autom_lane) : NULL;
        int hl = g_u1.hl_index;
        ui_push_action_t pact = (is_push || is_reset)
            ? ui_mode_push_action((ui_param_kind_t)composer_nav_item_kind(
                  &g_u1, track_type(), hl), is_reset)
            : UI_PUSH_NONE;

        if (!pat) return;
        if (hl == 0) {
            /* LANE: turn picks the lane.  There is no lane menu: CLEAR,
             * COPY and PASTE are the VIEW and COPY buttons. */
            if (pact == UI_PUSH_RESET_DEFAULT) {
                g_u1.autom_lane = 0;
            } else if (detents != 0) {
                int l = ((int)g_u1.autom_lane + detents + PROJ_LANES * 4) % PROJ_LANES;
                g_u1.autom_lane = (uint8_t)l;
            }
        } else if (hl == 1) {
            int cnt = composer_autom_dest_count(track_type());
            if (pact == UI_PUSH_OPEN_CHOICE && !detents && cnt > 0) {
                u1_choice_open(U1_CH_AUTOM_DEST, cnt,
                               (int)g_u1.autom_dest_idx, g_track);
                return;
            }
            if (cnt > 0 && (detents != 0 || pact == UI_PUSH_RESET_DEFAULT)) {
                int d = (pact == UI_PUSH_RESET_DEFAULT) ? 0
                      : (((int)g_u1.autom_dest_idx + step + cnt * 4) % cnt);
                u1_choice_apply(U1_CH_AUTOM_DEST, g_track, d);
                return;
            }
        } else if (hl == 2) {
            /* RES: how fine this lane's steps are; the pads follow it. */
            if (detents != 0 || pact == UI_PUSH_RESET_DEFAULT) {
                if (!lane || !lane->used)
                    lane = composer_autom_ensure_lane(&g_u1, pat);
                if (lane) {
                    u3_push_undo_pat(g_track, pat, 0u, "AUTOM RES");
                    if (pact == UI_PUSH_RESET_DEFAULT) {
                        lane->res = PROJ_LANE_RES_DEFAULT;
                        (void)proj_lane_res_fit(lane, pat->length);
                        proj_autom_rev++;
                    } else {
                        (void)composer_autom_res_step(lane, pat->length,
                                                      detents > 0 ? 1 : -1);
                    }
                    g_u1.page = 0;
                }
            }
        } else if (hl == 3) {
            /* BYPASS: push or turn left re-engages the lane; turn right
             * bypasses it by hand. */
            if (lane && lane->used &&
                (detents != 0 || pact == UI_PUSH_TOGGLE_BOOL ||
                 pact == UI_PUSH_RESET_DEFAULT)) {
                int on = detents > 0 ? 1
                       : (detents < 0 || pact == UI_PUSH_RESET_DEFAULT) ? 0
                       : !autom_bypassed(g_track, lane->kind, lane->addr);
                int rc = autom_bypass_set(g_track, lane->kind, lane->addr,
                                          on);

                if (rc < 0) {
                    ui_snprintf(g_status, sizeof g_status,
                                "AUTOM BYPASS FULL");
                } else {
                    ui_snprintf(g_status, sizeof g_status, "AUTOM %s",
                                on ? "BYPASSED" : "RE-ENABLED");
                }
            }
        } else if (hl == 4) {
            if (pat &&
                (detents != 0 || pact == UI_PUSH_RESET_DEFAULT)) {
                int nl = (pact == UI_PUSH_RESET_DEFAULT)
                    ? 16 * (int)PROJ_STEP_TICKS
                    : composer_autom_length_move((int)pat->length, step);

                if ((uint32_t)nl != pat->length) {
                    u3_push_undo_pat(g_track, pat, 0u, "PAT LENGTH");
                    (void)proj_pattern_set_length(pat, (uint32_t)nl);
                    composer_autom_sync_view(&g_u1, pat, g_la.seq.tick);
                    u2_request_pat_sync(g_track);
                }
            }
        }
        composer_autom_sync_view(&g_u1, pat, g_la.seq.tick);
        g_ui_sent_sig = 0;
        return;
    }

    if (g_u1.mode == UI_MODE_MIX) {
        /* The MIX board exposes VOL, PAN, SEND A, SEND B (hl 0..3). */
        int hl = g_u1.hl_index < 0 ? 0 : (g_u1.hl_index > 3 ? 3 : g_u1.hl_index);
        ui_push_action_t pact = (is_push || is_reset)
            ? ui_mode_push_action((ui_param_kind_t)composer_nav_item_kind(
                  &g_u1, track_type(), hl), is_reset)
            : UI_PUSH_NONE;
        float delta = fine;

        if (detents == 0 && pact == UI_PUSH_NONE) return;
        if (pact == UI_PUSH_RESET_DEFAULT) delta = 0.0f;

        if (hl == 0) {
            float n = (pact == UI_PUSH_RESET_DEFAULT)
                ? PROJ_LEVEL_DEFAULT / MIX_LEVEL_FULL
                : u1_clamp01(g_u1_trk_base_vol[g_track] / MIX_LEVEL_FULL + delta);
            float vol = n * MIX_LEVEL_FULL;
            int tv = (int)(n * 127.0f + 0.5f);
            if (tv < 0) tv = 0;
            if (tv > 127) tv = 127;
            composer_undo_push_track(g_track, 0u, "LEVEL");
            proj_mark_dirty();
            g_u1_trk_base_vol[g_track] = vol;
            g_u1.track_vol[g_track] = (uint8_t)tv;
            proj_get()->track[g_track].level = vol;
            u1_apply_track_audibility();
            u3_record_autom(g_track, PROJ_DEST_LEVEL, 0, n);
        } else if (hl == 1) {
            float pan = (g_engine.tracks[g_track].pan + 1.0f) * 0.5f;
            pan = (pact == UI_PUSH_RESET_DEFAULT) ? 0.5f
                : u1_clamp01(pan + delta);
            composer_undo_push_track(g_track, 0u, "PAN");
            proj_mark_dirty();
            proj_get()->track[g_track].pan = pan * 2.0f - 1.0f;
            u1_push_fx_domain(g_track, CMD_DOMAIN_PAN, pan * 2.0f - 1.0f);
            u3_record_autom(g_track, PROJ_DEST_PAN, 0, pan);
        } else if (hl == 2) {
            float sa = (pact == UI_PUSH_RESET_DEFAULT)
                ? ((g_track < 4) ? 0.20f : 0.0f)
                : u1_clamp01(g_fx.trk_sends[g_track].send_a + delta);
            composer_undo_push_track(g_track, 0u, "SEND A");
            proj_mark_dirty();
            proj_get()->track[g_track].send_a = sa;
            u1_push_fx_domain(g_track, CMD_DOMAIN_SEND_A, sa);
            u3_record_autom(g_track, PROJ_DEST_SEND_A, 0, sa);
        } else {
            float sb = (pact == UI_PUSH_RESET_DEFAULT)
                ? ((g_track < 2) ? 0.14f : 0.0f)
                : u1_clamp01(g_fx.trk_sends[g_track].send_b + delta);
            composer_undo_push_track(g_track, 0u, "SEND B");
            proj_mark_dirty();
            proj_get()->track[g_track].send_b = sb;
            u1_push_fx_domain(g_track, CMD_DOMAIN_SEND_B, sb);
            u3_record_autom(g_track, PROJ_DEST_SEND_B, 0, sb);
        }
        g_u1.hl_index = (int8_t)hl;
        u1_encoder_takeover(hl);
        g_ui_sent_sig = 0;
    }
}

UI_SIZE void select_track(int track)
{
    if (track < 0 || track > 15) return;
    u1_release_all_held_pads();
    memset(&g_u2_step_gesture, 0, sizeof g_u2_step_gesture);
    u1_choice_close();
    g_track = track;
    g_u1.track = track;
    ui_mod_set_track(track);     /* the MOD page follows the selected track */
    g_u1.track_type = track_type();
    g_u1_hl_knob = -1;
    s_enc_fine_latch = 0;
    g_step_page = 0;
    g_step_held = -1;
    g_u1.step_held_row = -1;
    g_u1.step_held_col = -1;
    g_u1.step_drum_vel_lane = -1;
    g_u1.step_drum_mute_mask = g_u2_drum_mute[track];
    g_u1.autom_held_row = -1;
    g_u1.autom_held_col = -1;
    g_u1.autom_menu_open = 0;
    {
        const proj_pattern_t *tpat = u2_active_pattern(track);
        if (tpat && tpat->length > 0u) g_u1.step_rec_cursor %= tpat->length;
        else g_u1.step_rec_cursor = 0u;
    }
    step_lane_invalidate();
    if (g_u1.mode == UI_MODE_STEP) step_lane_publish(&g_u1, g_track, -1);
    composer_autom_sync_view(&g_u1, u2_active_pattern(track), g_la.seq.tick);
    if (u4_active_overlay() == U4_OV_MASTER) {
        u4_sync_ui_ctx(0);
        ui_fxpage_follow_track(&g_ui_ctx, track);
    }
    if (u4_active_overlay() == U4_OV_NONE && g_u1.mode == UI_MODE_SOUND) {
        u4_sync_ui_ctx(1);
        ui_sound_enter(&g_ui_ctx);
        g_u1.page = g_ui_ctx.page;
    }
    u1_refresh_knob_catch();
    g_ui_sent_sig = 0;
    ui_snprintf(g_status, sizeof g_status, "TRACK %d %s", track + 1,
             ui_sound_engine_chosen(track) ? engine_type_name(track_type())
                                           : "EMPTY");
}

UI_SIZE void u4_settings_tempo_sink(void *user, float bpm)
{
    (void)user;
    (void)seq_cmd_push(CMD_SEQ_TEMPO, 0, 0, 0, bpm);
}

UI_SIZE void u4_settings_apply_prefs(void *user, int screen_brt, int led_brt)
{
    (void)user;
    ui_backend_hal_set_brightness(screen_brt);
    hal_leds_brightness((uint8_t)((led_brt * 255 + 50) / 100));
    led_frame_invalidate();
}

UI_SIZE static void u4_settings_set_scale(void *user, int root, int stype)
{
    (void)user;
    u1_push_scale(root, stype);
}

UI_SIZE static int32_t u4_settings_sd_free_kb(void *user)
{
    uint32_t max_c, c_kb, fat_secs, samples = 4u;
    uint32_t total_cl = 0u, free_cl = 0u;

    (void)user;
    if (!hal_sd_ready() || g_fs.max_cluster < 2u || g_fs.cluster_size < 1024u)
        return -1;
    max_c = g_fs.max_cluster - 1u;
    c_kb = g_fs.cluster_size / 1024u;
    fat_secs = g_fs.fat_sz;
    if (fat_secs < samples) samples = fat_secs;
    g_fs.sector_valid = 0;
    for (uint32_t s = 0u; s < samples; s++) {
        uint32_t si = (samples == fat_secs) ? s : (s * fat_secs) / samples;

        if (hal_sd_read_block(g_fs.fat_lba + si, g_fs.sector) != 0) break;
        for (uint32_t i = 0u; i < 128u; i++) {
            uint32_t cl = si * 128u + i;
            uint32_t v;

            if (cl < 2u || cl > g_fs.max_cluster) continue;
            v = g_fs.sector[i * 4u] | g_fs.sector[i * 4u + 1u] |
                g_fs.sector[i * 4u + 2u] | (g_fs.sector[i * 4u + 3u] & 0x0Fu);
            total_cl++;
            if (v == 0u) free_cl++;
        }
    }
    if (total_cl == 0u) return 0;
    {
        uint32_t ratio = (free_cl << 10) / total_cl;
        uint32_t kb = ((max_c * c_kb) >> 10) * ratio;

        return kb > 2147483647u ? 2147483647 : (int32_t)kb;
    }
}

UI_SIZE static void u4_settings_sample_mem(void *user, uint32_t *used_kb,
                                           uint32_t *total_kb)
{
    (void)user;
    if (used_kb) *used_kb = sample_pool_bytes_used() / 1024u;
    if (total_kb) *total_kb = sample_pool_bytes_total() / 1024u;
}

UI_SIZE static uint32_t u4_settings_build_id(void *user)
{
    (void)user;
    return hal_build_id;
}

UI_SIZE static void u4_settings_factory_reset(void *user)
{
    (void)user;
    composer_factory_reset();
    u3_toast("FACTORY RESET", "DEFAULTS RESTORED");
    ui_snprintf(g_status, sizeof g_status, "FACTORY RESET");
    g_ui_sent_sig = 0;
}

static uint32_t u4_settings_loop_max_ms(void *user)
{
    (void)user;
    return g_loop_max / (COMPOSER_CYCLES_PER_US * 1000u);
}

static const char *u4_settings_loop_op(void *user)
{
    (void)user;
    return g_loop_max_op;
}

UI_SIZE static void u4_fw_progress(int pct, void *user)
{
    const char *sub = (const char *)user;
    char lbl[32];

    if (!display_ready()) return;
    ui_snprintf(lbl, sizeof lbl, "READING PPF  %d%%", pct);
    ui_dl_init(&g_ui_dl);
    boot_splash_draw(&g_ui_dl, ui_theme_bigtype(), pct, lbl, sub ? sub : "");
    ui_backend_hal_render(&g_ui_dl);
}

UI_SIZE static int u4_settings_fw_scan(void *user, char names[][24],
                                       char paths[][32], int cap,
                                       const char **dir_out)
{
    fw_file_entry_t entries[FW_MAX_FILES];
    int lim = cap < FW_MAX_FILES ? cap : FW_MAX_FILES;
    int n, i;

    (void)user;
    n = fw_update_scan(entries, lim, dir_out);
    if (n <= 0) return n;
    for (i = 0; i < n; i++) {
        uint32_t kb = (entries[i].size + 512u) / 1024u;
        if (kb >= 1024u) {
            uint32_t mb10 = (kb * 10u + 512u) / 1024u;
            ui_snprintf(names[i], 24u, "%s %u.%uM",
                        entries[i].name, (unsigned)(mb10 / 10u),
                        (unsigned)(mb10 % 10u));
        } else {
            ui_snprintf(names[i], 24u, "%s %uK",
                        entries[i].name, (unsigned)kb);
        }
        ui_snprintf(paths[i], 32u, "%s", entries[i].path);
    }
    return n;
}

UI_SIZE static int u4_settings_fw_stage(void *user, const char *path,
                                        char *summary, size_t sum_cap,
                                        char *err_out, size_t err_cap)
{
    hal_fw_image_info_t info;
    hal_fw_err_t err;

    (void)user;
    err = fw_update_stage_file(path, &info, u4_fw_progress, (void *)path);
    g_ui_sent_sig = 0;
    if (err != HAL_FW_OK) {
        if (err_out && err_cap > 0u)
            ui_snprintf(err_out, err_cap, "ERR: %s", hal_fw_err_str(err));
        return -1;
    }
    if (summary && sum_cap > 0u) {
        uint32_t kb = (info.image_bytes + 512u) / 1024u;
        if (info.kind == HAL_FW_KIND_LIBPLAY_CRC) {
            ui_snprintf(summary, sum_cap, "LIBPLAY  ID %08X  %u KB",
                        (unsigned)info.app_id, (unsigned)kb);
        } else {
            ui_snprintf(summary, sum_cap, "PLAY IMAGE  %u KB",
                        (unsigned)kb);
        }
    }
    return 0;
}

UI_SIZE static int u4_settings_fw_flash(void *user)
{
    (void)user;
    if (g_playing) {
        (void)seq_cmd_push(CMD_SEQ_STOP, 0, 0, 0, 0.0f);
        g_playing = 0;
        g_u1.playing = 0;
    }
    hal_leds_clear();
    hal_leds_show();
    if (display_ready()) {
        ui_dl_init(&g_ui_dl);
        boot_splash_draw(&g_ui_dl, ui_theme_bigtype(), 100,
                         "FLASHING FIRMWARE", "DO NOT POWER OFF");
        ui_backend_hal_render(&g_ui_dl);
        {
            uint32_t t0 = hal_millis();
            while ((uint32_t)(hal_millis() - t0) < 40u) { }
        }
    }
    g_ui_sent_sig = 0;
    return fw_update_flash_staged();
}

const ui_settings_sys_ops_t s_u4_settings_sys_ops = {
    .apply_prefs = u4_settings_apply_prefs,
    .set_scale = u4_settings_set_scale,
    .sd_free_kb = u4_settings_sd_free_kb,
    .sample_mem = u4_settings_sample_mem,
    .build_id = u4_settings_build_id,
    .loop_max_ms = u4_settings_loop_max_ms,
    .loop_op = u4_settings_loop_op,
    .factory_reset = u4_settings_factory_reset,
    .fw_scan = u4_settings_fw_scan,
    .fw_stage = u4_settings_fw_stage,
    .fw_flash = u4_settings_fw_flash
};

/* libplay v0.3.2 owns the TCA8418 INT and bounds hal_keypad_poll() to
 * 1 ms.  The old app-side INT gate and 32-error disable are gone. */
UI_SIZE void keypad_poll_limited(void)
{
    (void)hal_keypad_poll();
}

UI_SIZE static void u1_live_rec_action(void);

/* MIX mute/solo, one body for the pad rows and the two screen keys.  The
 * mask is the UI truth; u1_apply_track_audibility() mirrors it to the
 * project (muted/soloed), the sequencer and the audio path (gain ramp +
 * normal-release all-notes-off for the track that just became inaudible). */
UI_SIZE static void u1_mix_toggle_mute(int track)
{
    char val[8], ctx[12];

    if (track < 0 || track >= PROJ_TRACKS) return;
    composer_undo_push_track(track, 0u, "MUTE");
    g_u1.mix_mute_mask ^= (uint16_t)(1u << track);
    u1_apply_track_audibility();
    ui_snprintf(val, sizeof val, "%s",
                (g_u1.mix_mute_mask & (1u << track)) ? "ON" : "OFF");
    ui_snprintf(ctx, sizeof ctx, "T%02d", track + 1);
    bt_takeover_fire("MUTE", val, ctx,
                     (g_u1.mix_mute_mask & (1u << track)) ? 1.0f : 0.0f);
    ui_snprintf(g_status, sizeof g_status, "MUTE T%02d %s", track + 1, val);
    proj_mark_dirty();
    g_ui_sent_sig = 0;
}

UI_SIZE static void u1_mix_toggle_solo(int track)
{
    char val[8], ctx[12];

    if (track < 0 || track >= PROJ_TRACKS) return;
    composer_undo_push_track(track, 0u, "SOLO");
    g_u1.mix_solo_mask ^= (uint16_t)(1u << track);
    u1_apply_track_audibility();
    ui_snprintf(val, sizeof val, "%s",
                (g_u1.mix_solo_mask & (1u << track)) ? "ON" : "OFF");
    ui_snprintf(ctx, sizeof ctx, "T%02d", track + 1);
    bt_takeover_fire("SOLO", val, ctx,
                     (g_u1.mix_solo_mask & (1u << track)) ? 1.0f : 0.0f);
    ui_snprintf(g_status, sizeof g_status, "SOLO T%02d %s", track + 1, val);
    proj_mark_dirty();
    g_ui_sent_sig = 0;
}

UI_SIZE void pad_event(const hal_event *ev)
{
    int down = ev->value != 0;
    int row = ev->id / 20;
    int col = ev->id % 20;
    int tr = composer_track_select(col, row);
    ui_side_slot_t side_slot;

    /* A pad press ends the value takeover at once (any key, pad or button
     * dismisses it; the knob scan re-arms it on the next turn), so a
     * full-page FM overlay can never mask what the pad just changed. */
    if (down && g_bt_takeover.active) {
        g_u1_hl_knob = -1;
        g_bt_takeover.active = false;
        g_ui_sent_sig = 0;
    }

    /* A modal page owns the 8x16 grid before any mode-specific pad map.
     * Side columns (tracks/tools/modes) keep their global meaning.  MOD
     * also owns the two physical track-selector columns 16/17. */
    {
        u4_overlay_t ov = u4_active_overlay();
        int mode_cols = col < PROJ_TRACKS;
        u4_mode_ops_t mops;

        if (mode_cols && ov != U4_OV_NONE &&
            u4_mode_ops(g_u1.mode, ov, &mops) && mops.pad) {
            u4_sync_ui_ctx(0);
            mops.pad(&g_ui_ctx, row, col, (int)ev->value, down != 0);
            u4_after_mops();
            g_ui_sent_sig = 0;
            return;
        }
    }

    if (tr >= 0) {
        /* The SESSION pages own their T01-T16 columns: PATTERNS assigns the
         * anchor in ANCHOR mode, CLIPS/SONG focus a track. */
        if (down && u4_active_overlay() == U4_OV_NONE &&
            (g_u1.mode == UI_MODE_SESSION || g_u1.mode == UI_MODE_SONG)) {
            u4_mode_ops_t mops;

            u4_sync_ui_ctx(0);
            g_ui_ctx.focus_track = -1;
            if (u4_mode_ops(g_u1.mode, U4_OV_NONE, &mops) && mops.pad)
                mops.pad(&g_ui_ctx, row, col, (int)ev->value, true);
            if (g_ui_ctx.focus_track >= 0)
                select_track((int)g_ui_ctx.focus_track);
            u4_after_mops();
            g_ui_ctx.focus_track = -1;
            g_ui_sent_sig = 0;
            return;
        }
        if (down) {
            u1_choice_close();
            select_track(tr);
            g_ui_sent_sig = 0;
        }
        return;
    }
    if (composer_side_slot(col, row, &side_slot) == 0) {
        if (!down) return;
        u1_release_all_held_pads();
        u1_choice_close();
        g_u1_hl_knob = -1;
        g_bt_takeover.active = false;
        if (side_slot.kind == UI_COL_DEST_REC) {
            /* REC (18/R0) is the only record control. */
            u1_live_rec_action();
            g_ui_sent_sig = 0;
            return;
        }
        /* A page or mode pad is navigation, not a disarm: an armed REC stays
         * armed so the player can arm first and then walk to the screen they
         * will record on.  Only the REC pad changes the arm.  Leaving STEP
         * ends step entry but keeps the live-rec arm. */
        if (!(side_slot.kind == UI_COL_DEST_MODE &&
              side_slot.mode == UI_MODE_STEP) &&
            g_u1.step_rec_active) {
            g_u1.step_rec_active = 0;
        }
        if (side_slot.kind == UI_COL_DEST_OV_MOD) {
            /* The MOD pad (19/R3) opens and closes the pin-matrix overlay.
             * It is the section's one entry point now that SOUND's page-down
             * is the other; a second tap returns to the underlying screen. */
            int was = u4_active_overlay() == U4_OV_MOD;

            u4_clear_overlays();
            if (!was) {
                g_u1_mod_overlay = 1;
                u4_sync_ui_ctx(1);
                ui_mod_enter(&g_ui_ctx);
                ui_snprintf(g_status, sizeof g_status, "MOD");
            } else {
                ui_snprintf(g_status, sizeof g_status, "%s",
                            composer_mode_name(g_u1.mode));
            }
            g_ui_sent_sig = 0;
            return;
        }
        if (side_slot.kind == UI_COL_DEST_OV_FX) {
            /* The FX pad (18/R6) is the section's pad entry point: it opens
             * and closes the same ui_fxpage overlay as the View button. */
            int open = g_u1_master_overlay;

            u4_clear_overlays();
            if (composer_fx_pad_toggle(&open)) {
                g_u1_master_overlay = 1;
                u4_sync_ui_ctx(1);
                ui_fxpage_enter(&g_ui_ctx);
                ui_snprintf(g_status, sizeof g_status, "FX");
            } else {
                g_u1_master_overlay = 0;
                ui_snprintf(g_status, sizeof g_status, "%s",
                            composer_mode_name(g_u1.mode));
            }
            g_ui_sent_sig = 0;
            return;
        }
        {
            int mode = (int)side_slot.mode;
            u4_clear_overlays();
            if (mode >= 0 && mode < UI_MODE_COUNT) {
                u4_mode_ops_t mops;

                composer_mode_enter(&g_u1, mode);
                g_u1.hl_index = 0;
                g_u1.step_held_row = -1;
                g_u1.step_held_col = -1;
                g_u1.autom_held_row = -1;
                g_u1.autom_held_col = -1;
                g_u1.autom_menu_open = 0;
                if (mode == UI_MODE_STEP) {
                    step_lane_invalidate();
                    step_lane_publish(&g_u1, g_track, -1);
                } else if (mode == UI_MODE_AUTOM) {
                    composer_autom_sync_view(&g_u1, u2_active_pattern(g_track), g_la.seq.tick);
                } else if (u4_mode_ops(mode, U4_OV_NONE, &mops) && mops.enter) {
                    u4_sync_ui_ctx(1);
                    mops.enter(&g_ui_ctx);
                    u4_after_mops();
                }
                ui_snprintf(g_status, sizeof g_status, "%s",
                         composer_mode_name(mode));
            }
            g_ui_sent_sig = 0;
            return;
        }
    }

    if (col < 0 || col > 15 || row < 0 || row > 7) return;

    {
        u4_overlay_t ov = u4_active_overlay();
        if (ov != U4_OV_NONE) {
            u4_mode_ops_t mops;
            if (u4_mode_ops(g_u1.mode, ov, &mops) && mops.pad) {
                u4_sync_ui_ctx(0);
                mops.pad(&g_ui_ctx, row, col, (int)ev->value, down != 0);
                u4_after_mops();
                g_ui_sent_sig = 0;
            }
            return;
        }
    }

    if (g_u1.mode == UI_MODE_STEP) {
        /* The pads are the lane grid and nothing else.  A tap places a step
         * with the brush defaults (or erases it); a hold selects the step for
         * the knobs (Step Lock); Shift+tap selects at once; a drag paints
         * across the same lane.  There is no pitch grid, no audition note and
         * no hold-column velocity view.
         *
         * With a generator engaged the tap means USER_LOCK instead: the cell
         * is protected from every generation pass, and the pad lights
         * brighter.  A second tap releases it. */
        proj_pattern_t *pat = u2_active_pattern(g_track);
        int is_sample = composer_is_sample_track(track_type());
        int abs_step = g_u1.step_first + col;
        int rc;

        if (!pat) return;
        if (gen_board_carousel_open() || gen_board_active(g_track)) {
            /* Generator modes and the SOURCE carousel are read-only on the
             * step pads: switch to STEP source to manually edit the grid. */
            if (!down) g_u1.held_main_pads[row][col] = 0;
            s_pad_step[row][col] = 0;
            return;
        }
        g_u1.held_main_pads[row][col] = (uint8_t)(down ? 1 : 0);
        /* A release belongs to the step its press landed on, even when
         * NEXT/PREV scrolled the pads in between. */
        if (down) {
            s_pad_step[row][col] = (int16_t)(abs_step + 1);
        } else {
            if (s_pad_step[row][col] == 0) return;  /* pressed elsewhere */
            abs_step = s_pad_step[row][col] - 1;
            s_pad_step[row][col] = 0;
        }
        step_lane_enter(g_track, pat);
        if (step_lane_view(g_track, composer_is_drum_track(track_type()))
            == STEP_VIEW_PIANO)
            rc = step_roll_pad(&g_u2_step_gesture, g_track, pat, row,
                               abs_step, down != 0, hal_millis(), g_shift,
                               is_sample, u1_step_undo, NULL);
        else
            rc = step_lane_pad(&g_u2_step_gesture, g_track, pat, row,
                               abs_step, down != 0, hal_millis(), g_shift,
                               is_sample, u1_step_undo, NULL);
        /* Placing/removing a note or changing a glide link edits the
         * pattern: mark it so AUTOSAVE and the UNSAVED warning see it. */
        if (rc == 1 || rc == 2 ||
            (rc >= STEP_PAD_LINKED && rc <= STEP_PAD_RELINKED))
            proj_mark_dirty();
        if (rc >= STEP_PAD_LINKED) {
            static const char *const k_link_msg[][2] = {
                { "LINKED", "GLIDE ON" },        /* STEP_PAD_LINKED    */
                { "UNLINKED", "GLIDE OFF" },     /* STEP_PAD_UNLINKED  */
                { "RELINKED", "NEW SOURCE" },    /* STEP_PAD_RELINKED  */
                { "CAN'T LINK", "NOT NEXT NOTE" },
                { "CAN'T LINK", "SAME STEP" },
                { "STEP FULL", "8 LANES USED" },
                { "CAN'T LINK", "NO GLIDE ON SAMPLE" },
            };
            int m = rc - STEP_PAD_LINKED;

            if (m >= 0 && m < (int)(sizeof k_link_msg / sizeof k_link_msg[0]))
                u3_toast(k_link_msg[m][0], k_link_msg[m][1]);
            if (rc <= STEP_PAD_RELINKED) u2_request_pat_sync(g_track);
        }
        {
            /* In PIANO the row is a pitch: name the lane the note went to
             * (the selected one), or leave the voice out. */
            int vl = row, vs;
            int piano = step_lane_view(g_track,
                                       composer_is_drum_track(track_type()))
                        == STEP_VIEW_PIANO;

            if (piano && !(rc == 3 && step_lane_selected(g_track, &vl, &vs)))
                vl = -1;
            if (rc == 1 || rc == 2) {
                u2_request_pat_sync(g_track);
                if (piano) {
                    /* The row is a pitch: say which one went in (or out). */
                    char nn[8], det[16];

                    step_lane_format(nn, sizeof nn, STEP_PARAM_NOTE,
                                     step_roll_row_note(g_track, row),
                                     is_sample);
                    ui_snprintf(det, sizeof det, "%s S%02d",
                                rc == 1 ? "ADDED" : "REMOVED", abs_step * step_lane_view_k(g_track) + 1);
                    u3_toast(nn, det);
                }
                if (vl >= 0)
                    ui_snprintf(g_status, sizeof g_status, "%s V%d S%02d",
                                rc == 1 ? "STEP" : "REST", vl + 1, abs_step * step_lane_view_k(g_track) + 1);
                else
                    ui_snprintf(g_status, sizeof g_status, "%s S%02d",
                                rc == 1 ? "STEP" : "REST", abs_step * step_lane_view_k(g_track) + 1);
            } else if (rc == 3) {
                ui_snprintf(g_status, sizeof g_status, "LOCK V%d S%02d",
                            (vl >= 0 ? vl : row) + 1, abs_step * step_lane_view_k(g_track) + 1);
            }
        }
        step_lane_publish(&g_u1, g_track, -1);
        g_ui_sent_sig = 0;
        return;
    }
    {
        u4_mode_ops_t mops;
        if (u4_mode_ops(g_u1.mode, u4_active_overlay(), &mops) && mops.pad) {
            u4_sync_ui_ctx(0);
            mops.pad(&g_ui_ctx, row, col, (int)ev->value, down != 0);
            u4_after_mops();
            g_ui_sent_sig = 0;
            return;
        }
    }

    if (g_u1.mode == UI_MODE_AUTOM) {
        proj_pattern_t *pat = u2_active_pattern(g_track);
        if (!pat) return;
        if (!down) {
            if (col == (int)g_u1.autom_held_col) {
                g_u1.autom_held_col = -1;
                g_u1.autom_held_row = -1;
                composer_autom_sync_view(&g_u1, pat, g_la.seq.tick);
                g_ui_sent_sig = 0;
            }
            return;
        }
        if (g_u1.autom_held_col >= 0 && g_u1.autom_held_col != col) {
            int n;
            g_u3_tmp_pat = *pat;
            n = composer_autom_draw_ramp(&g_u1, pat,
                                         (int)g_u1.autom_held_col,
                                         (int)g_u1.autom_held_row,
                                         col, row);
            if (n > 0) {
                u3_push_undo_pat(g_track, &g_u3_tmp_pat, 0u, "AUTOM RAMP");
                ui_snprintf(g_status, sizeof g_status, "RAMP %d", n);
            }
        } else {
            int rc;
            g_u3_tmp_pat = *pat;
            rc = composer_autom_tap_pad(&g_u1, pat, col, row, 0);
            if (rc == 1 || rc == 2) {
                u3_push_undo_pat(g_track, &g_u3_tmp_pat, 0u,
                                 rc == 2 ? "DEL AUTOM" : "AUTOM STEP");
            }
            if (rc == 1) {
                g_u1.autom_held_col = (int8_t)col;
                g_u1.autom_held_row = (int8_t)row;
            } else if (rc == 2) {
                g_u1.autom_held_col = -1;
                g_u1.autom_held_row = -1;
            }
        }
        composer_autom_sync_view(&g_u1, pat, g_la.seq.tick);
        g_ui_sent_sig = 0;
        return;
    }

    if (g_u1.mode == UI_MODE_MIX) {
        uint16_t bit = (uint16_t)(1u << col);
        if (row == 3) {
            if (down) g_u1.mix_mom_mute_mask |= bit;
            else g_u1.mix_mom_mute_mask &= (uint16_t)~bit;
            u1_apply_track_audibility();
            g_ui_sent_sig = 0;
            return;
        }
        if (!down) return;
        if (row == 0) {
            if (g_shift) {
                g_shift_used = 1;
                g_u1.mix_staged_mute_mask ^= bit;
                ui_snprintf(g_status, sizeof g_status, "STAGED T%02d", col + 1);
            } else {
                u1_mix_toggle_mute(col);
            }
        } else if (row == 1) {
            u1_mix_toggle_solo(col);
        } else if (row == 2) {
            int sel = composer_mix_select_pad_track(row, col);
            if (sel >= 0) {
                select_track(sel);
                ui_snprintf(g_status, sizeof g_status, "SELECT T%02d", sel + 1);
            }
        } else if (row >= 4 && row <= 7) {
            float lvl = composer_mix_fader_level_for_row(row);
            int tv = (int)(lvl * 127.0f + 0.5f);
            char lv[24], ctx[16];

            select_track(col);
            composer_undo_push_track(col, 0u, "LEVEL");
            g_u1_trk_base_vol[col] = lvl * MIX_LEVEL_FULL;
            /* Store what the sound plays, as the MIX VOL knob does. */
            proj_get()->track[col].level = g_u1_trk_base_vol[col];
            g_u1.track_vol[col] = (uint8_t)(tv < 0 ? 0 : (tv > 127 ? 127 : tv));
            g_u1.hl_index = 0;
            u1_apply_track_audibility();
            /* The fader is the volume slider: the popup carries the level in
             * dB and percent, the same string the MIX hero can show. */
            composer_level_text(g_u1_trk_base_vol[col], lv, sizeof lv);
            ui_snprintf(ctx, sizeof ctx, "T%02d FADER", col + 1);
            bt_takeover_fire("LEVEL", lv, ctx, lvl);
            ui_snprintf(g_status, sizeof g_status, "LEVEL T%02d %s",
                        col + 1, lv);
            proj_mark_dirty();
        }
        g_ui_sent_sig = 0;
    }
}


#if P2_DIAG
/* Diagnostic image only: hold Shift 1.5 s toggles FX bypass. */
UI_SIZE static void fx_bypass_toggle(void)
{
    g_fx_bypass = !g_fx_bypass;
    ui_snprintf(g_status, sizeof g_status, "FX %s",
             g_fx_bypass ? "BYPASS" : "ON");
}
#endif

/* LIVE REC (the REC pad at 18/R0): the one body.  Plain PLAY is only the
 * transport; Shift+PLAY has no record alias. */
UI_SIZE static void u1_live_rec_action(void)
{
    composer_rec_press_t press =
        composer_rec_pad_toggle(&g_u1, g_playing);

    switch (press) {
    case COMPOSER_REC_PRESS_CANCEL_COUNT_IN:
        ui_snprintf(g_status, sizeof g_status, "REC OFF");
        break;
    case COMPOSER_REC_PRESS_ARMED:
        if (g_playing) {
            u3_start_live_rec_pass();
            ui_snprintf(g_status, sizeof g_status, "REC LIVE");
        } else {
            ui_snprintf(g_status, sizeof g_status, "REC ARMED");
        }
        break;
    case COMPOSER_REC_PRESS_DISARMED:
        if (g_playing) u3_stop_live_rec_pass();
        ui_snprintf(g_status, sizeof g_status, "REC OFF");
        break;
    default:
        break;
    }
    g_ui_sent_sig = 0;
}

UI_SIZE int u1_step_scrolls(void)
{
    return g_u1.mode == UI_MODE_STEP &&
           u1_frame_screen() == FRAME_SCREEN_STEP &&
           !gen_board_active(g_track) && !gen_board_carousel_open();
}

/* The generator board pages in 16s and shares the pads: keep the window on
 * its page while it is up.  The SOURCE carousel alone keeps the scroll. */
UI_SIZE void u1_step_window_sync(void)
{
    int paged = g_u1.mode == UI_MODE_STEP && gen_board_active(g_track);
    int lane = -1, step = -1;

    g_u1.step_paged = (uint8_t)paged;
    if (!paged) return;
    g_u1.step_first = (int16_t)(g_u1.page * STEP_PAGE_STEPS);
    if (step_lane_selected_col(g_track, &lane, &step) &&
        (step < g_u1.step_first ||
         step >= g_u1.step_first + STEP_PAGE_STEPS))
        step_lane_clear_selection(g_track);
}

/* Held PREV/NEXT on STEP keep scrolling (0 PREV, 1 NEXT). */
static uint8_t s_pg_held[2];
static uint32_t s_pg_ms[2], s_pg_rep_ms[2];

UI_SIZE static void u1_page_key_down(int k)
{
    if (!u1_step_scrolls()) return;
    s_pg_held[k] = 1;
    s_pg_ms[k] = s_pg_rep_ms[k] = hal_millis();
}

/* Called from the main loop: after 400 ms a held key repeats, every 80 ms,
 * then every 30 ms after 1.5 s (a 256-step pattern in a few seconds). */
UI_SIZE void u1_page_key_repeat(uint32_t now)
{
    for (int k = 0; k < 2; k++) {
        uint32_t held, gap;

        if (!s_pg_held[k]) continue;
        if (!u1_step_scrolls() || g_shift) {
            s_pg_held[k] = 0;
            continue;
        }
        held = now - s_pg_ms[k];
        gap = held >= 1500u ? 30u : 80u;
        if (held >= 400u && now - s_pg_rep_ms[k] >= gap) {
            s_pg_rep_ms[k] = now;
            u1_page_move(k ? 1 : -1);
        }
    }
}

UI_SIZE static void u1_page_move(int dir)
{
    frame_screen_t fs = u1_frame_screen();

    if (u1_step_scrolls()) {
        /* STEP lanes / PIANO: NEXT/PREV move the pads one step, so any two
         * notes can be on the pads together (to link them). */
        int first = step_lane_clamp_first(g_track, g_u1.step_first + dir);
        int lane = -1, step = -1;

        if (first == g_u1.step_first) return;
        s_enc_fine_latch = 0;
        g_u1.step_first = (int16_t)first;
        g_u1.page = first / STEP_PAGE_STEPS;
        /* A selection that scrolled off the pads would leave the knobs
         * editing an invisible step: drop it. */
        if (step_lane_selected_col(g_track, &lane, &step) &&
            (step < first || step >= first + STEP_PAGE_STEPS))
            step_lane_clear_selection(g_track);
        step_lane_publish(&g_u1, g_track, -1);
        led_frame_invalidate();
        g_ui_sent_sig = 0;
        return;
    }
    u4_sync_ui_ctx(0);
    if (frame_page_step(fs, &g_ui_ctx, dir)) {
        s_enc_fine_latch = 0;
        g_u1.page = g_ui_ctx.page;
        if (fs == FRAME_SCREEN_STEP) {
            int lane = -1, step = -1;

            u1_step_window_sync();
            /* A selection that is not on the new pads would leave the knobs
             * editing an invisible step: drop it. */
            if (step_lane_selected_col(g_track, &lane, &step) &&
                (step < g_u1.step_first ||
                 step >= g_u1.step_first + STEP_PAGE_STEPS))
                step_lane_clear_selection(g_track);
            step_lane_publish(&g_u1, g_track, -1);
        } else if (fs == FRAME_SCREEN_AUTOM) {
            composer_autom_sync_view(&g_u1, u2_active_pattern(g_track),
                                     g_la.seq.tick);
        }
        g_ui_sent_sig = 0;
        return;
    }
    /* No screen sees PAGE_UP/PAGE_DOWN: a screen with 0 pages ignores it. */
}


/* ---------------------------------------------------- right-hand buttons --- */

/* PIANO view on STEP (any source): scroll the pitch rows by `rows` scale
 * notes, refresh the pads and name the range.  0 = not in the PIANO view. */
UI_SIZE int u1_piano_scroll(int rows)
{
    char range[12];

    if (u4_active_overlay() != U4_OV_NONE || g_u1.mode != UI_MODE_STEP ||
        gen_board_carousel_open() ||
        step_lane_view(g_track, composer_is_drum_track(track_type()))
            != STEP_VIEW_PIANO)
        return 0;
    step_roll_scroll(g_track, rows);
    step_lane_publish(&g_u1, g_track, -1);
    led_frame_invalidate();
    step_roll_range(g_track, range, sizeof range);
    u3_toast("PIANO", range);
    g_ui_sent_sig = 0;
    return 1;
}

/* CLEAR (the View button): one page action, always undoable where the page
 * has an edit stack.  STEP/GEN drop the active pattern's notes and lane grid
 * (GEN user locks included); AUTOM clears the selected lane; CLIPS, PATTERNS
 * and SONG delete the focused item through the session command sink.  The
 * other pages are inert, and the MOD page removes its focused pin through
 * ui_mod_clear(). */
UI_SIZE static int u1_clear_page(const u4_mode_ops_t *mops, int has_mops)
{
    /* The MOD overlay owns CLEAR before any underlying page is considered:
     * the mode under it (SOUND) is not what the user is looking at. */
    if (u4_active_overlay() == U4_OV_MOD) {
        if (!ui_mod_clear(&g_ui_ctx)) return 0;
        u3_toast("CLEARED", "MOD");
        ui_snprintf(g_status, sizeof g_status, "CLEARED MOD");
        g_ui_sent_sig = 0;
        return 1;
    }
    if (u4_active_overlay() == U4_OV_MASTER) {
        u4_sync_ui_ctx(0);
        if (ui_fxpage_active_board() > UI_FX_BOARD_NONE)
            composer_undo_push_track(g_track, 0u, "CLEAR INSERT");
        if (!ui_fxpage_clear(&g_ui_ctx)) return 0;
        u4_after_mops();
        u3_toast("CLEARED", "INSERT");
        ui_snprintf(g_status, sizeof g_status, "CLEARED INSERT");
        g_ui_sent_sig = 0;
        return 1;
    }
    if (u4_active_overlay() != U4_OV_NONE) return 0;
    switch (g_u1.mode) {
    case UI_MODE_STEP: {
        proj_pattern_t *pat = u2_active_pattern(g_track);

        if (!pat) return 0;
        u3_push_undo_pat(g_track, pat, 0u, "CLEAR");
        g_u1.rec_looper_active = 0u;
        memset(g_u3_live_notes, 0, sizeof g_u3_live_notes);
        proj_pattern_clear_steps(pat);
        proj_mark_dirty();
        u2_request_pat_sync(g_track);
        step_lane_invalidate();
        step_lane_enter(g_track, pat);
        step_lane_publish(&g_u1, g_track, -1);
        led_frame_invalidate();
        u3_toast("CLEARED", "STEP");
        ui_snprintf(g_status, sizeof g_status, "CLEARED STEP");
        g_ui_sent_sig = 0;
        return 1;
    }
    case UI_MODE_AUTOM: {
        proj_pattern_t *pat = u2_active_pattern(g_track);
        proj_lane_t *lane = pat ? proj_lane_get(pat, (int)g_u1.autom_lane)
                                : NULL;

        if (!lane) return 0;
        u3_push_undo_pat(g_track, pat, 0u, "CLEAR");
        (void)proj_lane_clear(lane);
        composer_autom_sync_view(&g_u1, pat, g_la.seq.tick);
        led_frame_invalidate();
        u3_toast("CLEARED", "AUTOM");
        ui_snprintf(g_status, sizeof g_status, "CLEARED AUTOM");
        g_ui_sent_sig = 0;
        return 1;
    }
    case UI_MODE_SESSION:
    case UI_MODE_SONG:
        if (!has_mops || !mops || !mops->button) return 0;
        /* The session bank owns its commands; a global undo step keeps the
         * one-button stack ordered around the delete. */
        composer_undo_push_global(0u, "CLEAR");
        ses_undo_arm();
        u4_sync_ui_ctx(0);
        mops->button(&g_ui_ctx, UI_BTN_CLEAR, true);
        u4_after_mops();
        u3_toast("CLEARED", composer_mode_name(g_u1.mode));
        ui_snprintf(g_status, sizeof g_status, "CLEARED");
        g_ui_sent_sig = 0;
        return 1;
    default:
        break;
    }
    return 0;
}

UI_SIZE void button_event(const hal_event *ev)
{
    int down = ev->value != 0;

    /* Any key or button press ends the value takeover at once: the user
     * has moved on, and while the takeover holds a full-page FM overlay
     * on screen it must never mask the navigation the key asks for.  The
     * knob scan re-arms it on the next real knob movement. */
    if (down && g_bt_takeover.active) {
        g_u1_hl_knob = -1;
        g_bt_takeover.active = false;
        g_ui_sent_sig = 0;
    }

    if (down && ev->id == BTN_SAVE) g_loop_op = "SAVE";
    else if (down && ev->id == BTN_PATTERNS) g_loop_op = "PATTERN";
    else if (down && ev->id == BTN_COPY) g_loop_op = "COPY";
    u4_mode_ops_t mops;
    u4_overlay_t ov = u4_active_overlay();
    int has_mops = u4_mode_ops(g_u1.mode, ov, &mops);

    if (ev->id != BTN_SHIFT && g_shift) g_shift_used = 1;
    if (ev->id == BTN_ENC) {
        if (down) {
            s_enc_down = 1;
            s_enc_turned = 0;
            u4_sync_ui_ctx(0);
            if (!g_shift && u1_enc_can_fine()) {
                /* Defer click action until release so hold+scroll fine-tunes
                 * without triggering a reset or menu first. */
                s_enc_deferred = 1;
                return;
            }
            s_enc_deferred = 0;
        } else {
            int was_turned = s_enc_turned;
            int was_deferred = s_enc_deferred;
            s_enc_down = 0;
            s_enc_turned = 0;
            s_enc_deferred = 0;
            if (was_deferred) {
                if (was_turned) return;
                u4_sync_ui_ctx(0);
                if (u1_enc_can_latch_fine()) {
                    s_enc_fine_latch = (uint8_t)!s_enc_fine_latch;
                    u3_toast(s_enc_fine_latch ? "FINE ON" : "FINE OFF",
                             "ENCODER");
                    ui_snprintf(g_status, sizeof g_status, "%s",
                                s_enc_fine_latch ? "FINE ON" : "FINE OFF");
                    g_ui_sent_sig = 0;
                    return;
                }
                if (has_mops && mops.button) {
                    mops.button(&g_ui_ctx, UI_BTN_ENC, true);
                    mops.button(&g_ui_ctx, UI_BTN_ENC, false);
                    u4_after_mops();
                    g_ui_sent_sig = 0;
                }
                return;
            }
        }
        if (has_mops && mops.button) {
            u4_sync_ui_ctx(0);
            mops.button(&g_ui_ctx, UI_BTN_ENC, down != 0);
            u4_after_mops();
            g_ui_sent_sig = 0;
        } else if (down) {
            if (g_shift) {
                u1_nav_adjust(0, 0, 1);
            } else {
                u1_nav_adjust(0, 1, 0);
            }
        }
        return;
    }
    if (ev->id == BTN_SHIFT) {
        if (down) {
            g_shift = 1;
            g_shift_down = 1;
            g_shift_used = 0;
            g_shift_ms = hal_millis();
            g_u1_shift_map_block = 0;
            u1_refresh_knob_catch();
        } else if (g_shift_down) {
            uint32_t held = hal_millis() - g_shift_ms;

            g_shift_down = 0;
            g_shift = 0;
            u1_commit_staged_mutes();
            u1_refresh_knob_catch();
            (void)held;
#if P2_DIAG
            /* Diagnostic image: hold R6/Shift 1.5 s toggles FX bypass. */
            if (held >= 1500u && !g_shift_used)
                fx_bypass_toggle();
#endif
        }
        if (has_mops && mops.button) {
            u4_sync_ui_ctx(0);
            mops.button(&g_ui_ctx, UI_BTN_SHIFT, down != 0);
            u4_after_mops();
            g_ui_sent_sig = 0;
        }
        return;
    }
    if (down && ev->id == BTN_PATTERNS) {
        /* RANDOMIZE (plain) / MUTATE (Shift).  The randomize module owns the page
         * implementation; session pages ignore it.  No FX init and no
         * "opens LAUNCH" special case any more. */
        if (u4_active_overlay() == U4_OV_MASTER && has_mops && mops.button) {
            u4_sync_ui_ctx(0);
            mops.button(&g_ui_ctx, UI_BTN_PATTERNS, true);
            u4_after_mops();
            g_ui_sent_sig = 0;
            return;
        }
        if (u4_active_overlay() != U4_OV_NONE) return;
        if (g_u1.mode == UI_MODE_SESSION || g_u1.mode == UI_MODE_SONG)
            return;
        if (g_shift) g_shift_used = 1;
        u4_sync_ui_ctx(0);
        ui_randomize_page(&g_ui_ctx, g_shift ? 1 : 0);
        u4_after_mops();
        ui_snprintf(g_status, sizeof g_status, "%s",
                    g_shift ? "MUTATE" : "RANDOMIZE");
        g_ui_sent_sig = 0;
        return;
    }
    if (ev->id == BTN_COPY && has_mops && mops.button) {
        int is_paste = g_shift ? 1 : 0;

        u4_sync_ui_ctx(0);
        mops.button(&g_ui_ctx, is_paste ? UI_BTN_PASTE : UI_BTN_COPY, down != 0);
        u4_after_mops();
        if (down) {
            if (g_u1.mode == UI_MODE_SESSION) {
                const char *what = (g_ui_ctx.page == 1) ? "PATTERN" : "CLIP";
                if (!is_paste) u3_toast("COPIED", what);
            } else if (g_u1.mode == UI_MODE_SONG) {
                u3_toast(is_paste ? "PASTED" : "COPIED", "SONG SLOT");
            } else if (g_u1.mode == UI_MODE_SOUND &&
                       u4_active_overlay() == U4_OV_NONE) {
                u3_toast(is_paste ? "PASTED" : "COPIED", "SOUND");
            }
        }
        g_ui_sent_sig = 0;
        return;
    }
    if (down && ev->id == BTN_COPY) {
        if (g_u1.mode == UI_MODE_STEP &&
            !gen_board_active(g_track) && !gen_board_carousel_open()) {
            proj_pattern_t *pat = u2_active_pattern(g_track);
            int is_sample = composer_is_sample_track(track_type());

            if (pat) {
                step_lane_enter(g_track, pat);
                if (!g_shift) {
                    int kind = step_lane_copy(g_track, g_u1.step_first);

                    u3_toast("COPIED", kind == 1 ? "STEP" : "STEP PAGE");
                    ui_snprintf(g_status, sizeof g_status, "COPIED %s",
                                kind == 1 ? "STEP" : "PAGE");
                } else {
                    int rc = step_lane_paste(g_track, pat, g_u1.step_first, is_sample,
                                             u1_step_undo, NULL);

                    if (rc > 0) {
                        proj_mark_dirty();
                        u2_request_pat_sync(g_track);
                        step_lane_publish(&g_u1, g_track, -1);
                        led_frame_invalidate();
                        u3_toast("PASTED", rc == 1 ? "STEP" : "STEP PAGE");
                        ui_snprintf(g_status, sizeof g_status, "PASTED %s",
                                    rc == 1 ? "STEP" : "PAGE");
                    } else if (rc == -1) {
                        u3_toast("SELECT STEP", "TO PASTE");
                    }
                }
                g_ui_sent_sig = 0;
            }
            return;
        }
        if (g_u1.mode == UI_MODE_AUTOM) {
            proj_pattern_t *pat = u2_active_pattern(g_track);
            if (pat) {
                proj_lane_t *lane = proj_lane_get(pat, (int)g_u1.autom_lane);
                if (!g_shift && lane && lane->used && lane->count > 0u) {
                    if (composer_autom_lane_copy(lane, &g_u4_lane_clip) == 0) {
                        u3_toast("COPIED", "AUTOM LANE");
                    }
                } else if (g_u4_lane_clip.used) {
                    proj_lane_t *dst = composer_autom_ensure_lane(&g_u1, pat);
                    if (dst) {
                        u3_push_undo_pat(g_track, pat, 0u, "PASTE LANE");
                        (void)composer_autom_lane_paste(dst, &g_u4_lane_clip);
                        (void)proj_lane_res_fit(dst, pat->length);
                        pat->used = 1;
                        composer_autom_sync_view(&g_u1, pat, g_la.seq.tick);
                        u3_toast("PASTED", "AUTOM LANE");
                    }
                }
                g_ui_sent_sig = 0;
            }
            return;
        }
        return;
    }
    if (ev->id == BTN_MASTER_FX && g_shift) {
        /* Shift+VIEW is never CLEAR (plain VIEW is): it switches the current
         * track's STEP pads between LANES and PIANO, on every page and with
         * any STEP source, generators included. */
        int v;

        if (!down) return;
        g_shift_used = 1;
        v = step_lane_toggle_view(g_track,
                                  composer_is_drum_track(track_type()));
        memset(&g_u2_step_gesture, 0, sizeof g_u2_step_gesture);
        if (g_u1.mode == UI_MODE_STEP) step_lane_publish(&g_u1, g_track, -1);
        led_frame_invalidate();
        u3_toast("STEP VIEW", v == STEP_VIEW_PIANO ? "PIANO" : "LANES");
        g_ui_sent_sig = 0;
        return;
    }
    if (down && ev->id == BTN_MASTER_FX) {
        /* VIEW is CLEAR on every page; it no longer opens FX or SETTINGS
         * (FX is the 18/R6 pad, the five settings pages are 18/R1..R5). */
        (void)u1_clear_page(&mops, has_mops);
        return;
    }
    if (ev->id == BTN_SAVE) {
        if (down && g_shift) {
            g_shift_used = 1;
            if (ui_project_draw) {
                int open = !g_u1_project_overlay;
                u4_clear_overlays();
                if (open) {
                    g_u1_project_overlay = 1;
                    if (ui_project_enter) {
                        u4_sync_ui_ctx(1);
                        ui_project_enter(&g_ui_ctx);
                    }
                }
                ui_snprintf(g_status, sizeof g_status, "%s",
                         open ? "PROJECTS" : composer_mode_name(g_u1.mode));
                g_ui_sent_sig = 0;
            } else {
                (void)load_project_runtime();
            }
            return;
        }
        if (down && ov != U4_OV_PROJECT) {
            if (save_project() == 0)
                u3_toast("SAVED", g_proj_path);
        }
        if (has_mops && mops.button && !g_shift) {
            u4_sync_ui_ctx(0);
            mops.button(&g_ui_ctx, UI_BTN_SAVE, down != 0);
            u4_after_mops();
            g_ui_sent_sig = 0;
        }
        return;
    }
    if (ev->id == BTN_FILL) {
        /* FILL is UNDO; Shift+FILL is REDO.  A modal overlay keeps its own
         * FILL meaning (cancel / delete), but the main pages do not get a
         * held performance fill any more. */
        if (u4_active_overlay() != U4_OV_NONE) {
            if (has_mops && mops.button)
                u4_dispatch_mode_button(UI_BTN_FILL, down != 0);
            return;
        }
        if (!down) return;
        if (g_shift) g_shift_used = 1;
        u3_apply_undo_redo(g_shift ? 1 : 0);
        return;
    }

    if (ev->id == 8 || ev->id == 11) {
        int ki = (ev->id == 8) ? 0 : 1;
        if (down) s_enc_fine_latch = 0;
        g_u1_key_held[ki] = (uint8_t)down;
        /* Keep the key timing fresh for the repeat path. */
        g_u1_key_ms[ki] = hal_millis();
        g_u1_key_rep_ms[ki] = hal_millis();
        if (has_mops && mops.button && ov == U4_OV_MASTER) {
            /* FX section: A = BACK, B = NEXT.  SHIFT is the fine knob
             * resolution modifier here, so it must not steal A/B. */
            u4_dispatch_mode_button(ev->id == 8 ? UI_BTN_A : UI_BTN_B,
                                    down != 0);
            return;
        }
        /* PIANO view: Shift+A / Shift+B scroll the pitch rows up / down by
         * one scale note; holding them keeps scrolling (main.c repeat). */
        if (down && g_shift && u1_piano_scroll(ev->id == 8 ? 1 : -1)) {
            g_shift_used = 1;
            return;
        }
        /* A/B always move the highlight.  Where the page is a carousel
         * (STEP source, SOUND engine) they scroll it, exactly like the
         * encoder.  They never page: PREV/NEXT do that. */
        if (down && ov == U4_OV_NONE &&
            ((g_u1.mode == UI_MODE_STEP && gen_board_carousel_open()) ||
             (g_u1.mode == UI_MODE_SOUND &&
              (u4_sync_ui_ctx(0), g_ui_ctx.page == 0)))) {
            u1_nav_adjust(ev->id == 8 ? -1 : 1, 0, 0);
            g_ui_sent_sig = 0;
            return;
        }
        if (has_mops && mops.button) {
            int mb = (ev->id == 8) ? UI_BTN_A : UI_BTN_B;
            u4_dispatch_mode_button(mb, down != 0);
            return;
        }
        if (!down) return;
        g_u1_key_ms[ki] = hal_millis();
        g_u1_key_rep_ms[ki] = g_u1_key_ms[ki];
        u1_nav_step(ev->id == 8 ? -1 : 1);
        return;
    }

    /* Any PREV/NEXT edge ends a held-key scroll; a STEP press restarts it. */
    if (ev->id == 15 || ev->id == 17)
        s_pg_held[ev->id == 17] = 0;

    /* A PROJECT question (LOAD? / DELETE? / NEW PROJECT? / OVERWRITE?) is
     * answered with NEXT = yes and PREV = no (owner's choice); the page
     * gets them as PAGE_DOWN / PAGE_UP while the question is open. */
#if SOAK
    if (down && (ev->id == 17 || ev->id == 15) && ov == U4_OV_PROJECT) {
        char line[64];

        ui_snprintf(line, sizeof line, "PROJ %s phase=%d act=%d unsaved=%d",
                    ev->id == 17 ? "NEXT" : "PREV", (int)ui_project_phase(),
                    ui_project_action(), ui_project_unsaved());
        usb_syslog_emit(line);
    }
#endif
    if ((ev->id == 17 || ev->id == 15) && ov == U4_OV_PROJECT &&
        ui_project_phase() == UI_PROJECT_PHASE_CONFIRM) {
        if (down && has_mops && mops.button)
            u4_dispatch_mode_button(ev->id == 17 ? UI_BTN_PAGE_DOWN
                                                 : UI_BTN_PAGE_UP, true);
        return;
    }

    if (ev->id == 17) {
        static int s_mod_next;
        /* NEXT is always next page.  MOD has two pages: NEXT opens the KNOBS
         * board.  Latch the release too, so leaving the overlay on a page
         * key never leaks the release into the underlying screen. */
        if (ov == U4_OV_MOD || s_mod_next) {
            if (down) {
                s_mod_next = 1;
                u4_dispatch_mode_button(UI_BTN_PAGE_DOWN, true);
            } else {
                s_mod_next = 0;
                u4_dispatch_mode_button(UI_BTN_PAGE_DOWN, false);
            }
            return;
        }
        if (down) {
            u1_page_move(1);
            u1_page_key_down(1);
        }
        return;
    }

    {
        static int s_mod_prev;
        if (ev->id == 15 && (ov == U4_OV_MOD || s_mod_prev)) {
            /* PREV is BACK (KNOBS -> MATRIX); on MATRIX it is the existing
             * way back to SOUND.  The latch consumes the release after the
             * overlay closes. */
            if (down) {
                s_mod_prev = 1;
                u4_dispatch_mode_button(UI_BTN_PAGE_UP, true);
            } else {
                s_mod_prev = 0;
                u4_dispatch_mode_button(UI_BTN_PAGE_UP, false);
            }
            return;
        }
    }

    if (!down) return;
    if (ev->id == 16) {
        g_u1.rec_count_in_remaining = 0u;
        if (g_playing) {
            if (g_u1.rec_recording) u3_stop_live_rec_pass();
            (void)seq_cmd_push(CMD_SEQ_STOP, 0, 0, 0, 0.0f);
            g_playing = 0;
            g_u1.playing = 0;
            g_u1.rec_recording = 0;
            /* A playing generator stays selected on stop, steps and all
             * (owner, 2026-12-02: stop no longer returns it to STEP). */
        } else {
            g_u1.step_rec_active = 0;
            u3_start_transport_or_count_in();
        }
        if (has_mops && mops.button) {
            u4_sync_ui_ctx(0);
            mops.button(&g_ui_ctx, UI_BTN_PLAY, true);
            u4_after_mops();
        }
        g_ui_sent_sig = 0;
        return;
    }
    if (ev->id == 15) {
        if (ov == U4_OV_MASTER && g_shift) {
            /* FX section: Shift+PREV steps back out to the carousel. */
            if (down) {
                u4_sync_ui_ctx(0);
                ui_fxpage_back(&g_ui_ctx);
                u4_after_mops();
                g_ui_sent_sig = 0;
            }
            return;
        }
        /* Shift+PREV goes HOME (the carousel) and stays there; it never
         * toggles.  Plain PREV stays PAGE PREV on every page. */
        if (g_u1.mode == UI_MODE_STEP && g_shift &&
            u4_active_overlay() == U4_OV_NONE) {
            if (down) {
                if (!gen_board_carousel_open())
                    (void)gen_board_carousel_toggle(g_track);
                ui_snprintf(g_status, sizeof g_status, "SOURCE SELECT");
                g_ui_sent_sig = 0;
            }
            return;
        }
        if (g_u1.mode == UI_MODE_SOUND && g_shift &&
            u4_active_overlay() == U4_OV_NONE) {
            if (down) {
                if (g_playing) {
                    u3_toast("STOP TO CHANGE", "ENGINE");
                    ui_snprintf(g_status, sizeof g_status,
                                "STOP TO CHANGE ENGINE");
                    g_ui_sent_sig = 0;
                    return;
                }
                u4_sync_ui_ctx(0);
                if (g_ui_ctx.page != 0) {
                    ui_sound_leave_choice(&g_ui_ctx);
                    g_u1.page = 0;
                    g_ui_ctx.page = 0;
                    g_ui_sent_sig = 0;
                }
                ui_snprintf(g_status, sizeof g_status, "ENGINE SELECT");
            }
            return;
        }
        if (g_shift && down) {
            /* Any other page: home is its first page. */
            int guard;

            for (guard = 0; guard < 16; guard++) {
                int before = g_u1.page;

                u1_page_move(-1);
                if (g_u1.page == before) break;
            }
            return;
        }
        u1_page_move(-1);
        u1_page_key_down(0);
        return;
    }
}

/* Microseconds for MIDI clock timing, from the cycle counter (wraps at 2^32 us). */
static uint32_t mio_now_us(void)
{
    static uint32_t last_cyc, rem, us;
    uint32_t c = hal_cpu_cycles();

    rem += c - last_cyc;
    last_cyc = c;
    us += rem / COMPOSER_CYCLES_PER_US;
    rem %= COMPOSER_CYCLES_PER_US;
    return us;
}

int mio_send(int port, const midi_msg_t *m)
{
    return midi_send(port == MIDI_IO_PORT_USB ? MIDI_PORT_USB : MIDI_PORT_DIN, m);
}

/* MIDI sync service, once per main-loop pass after midi_poll_all(). */
void midi_io_service(void)
{
    uint32_t now = mio_now_us();
    uint32_t tick = seq_la_block_tick(&g_la, g_audio_block);
    uint32_t spp = 0;
    float bpm;

    switch (midi_io_take_transport(&spp)) {
    case MIDI_IO_XPORT_START:
        if (g_playing) (void)seq_cmd_push(CMD_SEQ_STOP, 0, 0, 0, 0.0f);
        (void)seq_cmd_push(CMD_SEQ_START, 0, 0, 0, 0.0f);
        g_playing = 1;
        g_u1.playing = 1;
        g_ui_sent_sig = 0;
        break;
    case MIDI_IO_XPORT_CONTINUE:
        if (!g_playing) {
            (void)seq_cmd_push(CMD_SEQ_START, 0, 0, 0, 0.0f);
            (void)seq_cmd_push(CMD_SEQ_LOCATE, 0, (int)(spp & 0xFFFFu),
                               (int)(spp >> 16), 0.0f);
            g_playing = 1;
            g_u1.playing = 1;
            g_ui_sent_sig = 0;
        }
        break;
    case MIDI_IO_XPORT_STOP:
        if (g_playing) {
            (void)seq_cmd_push(CMD_SEQ_STOP, 0, 0, 0, 0.0f);
            g_playing = 0;
            g_u1.playing = 0;
            g_ui_sent_sig = 0;
        }
        break;
    default:
        break;
    }
    if (midi_io_ext_tempo(now, tick, &bpm))
        (void)seq_cmd_push(CMD_SEQ_TEMPO, 0, 0, 0, bpm);
    midi_io_poll(now, tick, g_playing);
}

void midi_poll_all(void)
{
    enum midi_port p;

    for (p = MIDI_PORT_USB; p <= MIDI_PORT_DIN; p++) {
        midi_msg_t m;
        for (int n = 0; n < 32 && midi_poll(p, &m); n++) {
            int on, vel;

            if (m.type == MIDI_MSG_SYSEX) {
                if (p == MIDI_PORT_USB)
                    usb_syslog_handle_sysex(m.sysex, m.sysex_len);
                continue;
            }
            if (midi_io_feed_in(p == MIDI_PORT_USB ? MIDI_IO_PORT_USB
                                                   : MIDI_IO_PORT_DIN,
                                &m, mio_now_us()))
                continue;               /* clock / transport */
            if (m.channel > 15) continue;
            if (m.type == MIDI_MSG_CC) {
                if (m.data1 >= 102 && m.data1 < 118) {
                    hal_event bev;
                    memset(&bev, 0, sizeof bev);
                    bev.type = HAL_EV_BUTTON;
                    bev.id = (uint8_t)(m.data1 - 102);
                    bev.value = (int16_t)(m.data2 >= 64 ? 1 : 0);
                    button_event(&bev);
                    continue;
                }
                const midi_io_settings_t *ms = midi_io_settings();
                float norm = (float)m.data2 / 127.0f;
                int routed = 0;
                for (int pass = 0; pass < 2; pass++) {
                    for (int t = 0; t < PROJ_TRACKS && t < MIDI_IO_TRACKS; t++) {
                        if (pass == 0) {
                            if (ms->in_ch[t] != (uint8_t)(m.channel + 1u))
                                continue;
                            routed = 1;
                        } else {
                            if (routed || t != (int)m.channel) continue;
                        }
                        if (m.data1 >= 16 && m.data1 < 32) {
                            int id = (int)m.data1 - 16;
                            const engine_vtable_t *vt =
                                engine_type(g_engine.tracks[t].type);
                            if (vt && id < (int)vt->param_count) {
                                const engine_param_info_t *pi =
                                    &vt->param_info[id];
                                float v = pi->min + (pi->max - pi->min) * norm;
                                if (pi->kind == ENGINE_PARAM_DISCRETE)
                                    v = (float)(int)(v + 0.5f);
                                push_param(t, id, v);
                            }
                        } else if (m.data1 == 7) {
                            float vol = norm * MIX_LEVEL_FULL;
                            g_u1_trk_base_vol[t] = vol;
                            g_u1.track_vol[t] = m.data2;
                            u1_push_fx_domain(t, 1, vol);
                        } else if (m.data1 == 10) {
                            u1_push_fx_domain(t, 2, norm * 2.0f - 1.0f);
                        } else if (m.data1 == 91) {
                            u1_push_fx_domain(t, 3, norm);
                        } else if (m.data1 == 93) {
                            u1_push_fx_domain(t, 4, norm);
                        }
                    }
                }
                g_ui_sent_sig = 0;
                continue;
            }
            if (m.type == MIDI_MSG_NOTE_ON && m.data2 > 0) {
                on = 1;
                vel = (int)m.data2;
            } else if (m.type == MIDI_MSG_NOTE_OFF ||
                       (m.type == MIDI_MSG_NOTE_ON && m.data2 == 0)) {
                on = 0;
                vel = 0;
            } else {
                continue;
            }

            if (g_u1.rec_recording || (g_u1.step_rec_active && !g_playing)) {
                push_note(g_track, m.data1, vel, on);
                u3_record_note_input(g_track, (int)m.data1, vel, on);
            } else {
                const midi_io_settings_t *ms = midi_io_settings();
                int routed = 0;
                for (int t = 0; t < PROJ_TRACKS && t < MIDI_IO_TRACKS; t++) {
                    if (ms->in_ch[t] == (uint8_t)(m.channel + 1u)) {
                        push_note(t, m.data1, vel, on);
                        routed = 1;
                    }
                }
                if (!routed)
                    push_note((int)m.channel, m.data1, vel, on);
            }
        }
    }
}
