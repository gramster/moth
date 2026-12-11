/* Screen plumbing: Big Type formatting helpers, the display health probe,
 * the legacy text screen, compressed font staging, the Big Type page build
 * and send, and the boot splash.  Moved verbatim out of main.c.
 */
#include "composer_internal.h"
#include "version.h"
#include "step_lane.h"
#include "step_lane_page.h"
#include "gen_board.h"
#include "gen_board_page.h"
#include "ui_popup.h"

/* ------------------------------------------------ Big Type formatting --- */

/* The UI runs with the FPU in single precision and the board must not pull
 * in newlib's float printf.  These helpers format into caller buffers with
 * integer arithmetic. */
UI_SIZE static void bt_fmt_f1(char *out, size_t n, float v)
{
    int32_t x = (int32_t)(v * 10.0f + (v >= 0.0f ? 0.5f : -0.5f));
    int32_t whole = x / 10;
    int32_t frac = x % 10;

    if (frac < 0) frac = -frac;
    ui_snprintf(out, n, "%s%d.%d", v < 0.0f && whole == 0 ? "-" : "",
             (int)whole, (int)frac);
}

/* Uppercase ASCII and turn '_' into a space: the Big Type fonts are caps
 * and the preset names are lower_case. */
UI_SIZE static void bt_upper_copy(char *out, size_t n, const char *in)
{
    size_t i = 0;

    if (!out || n == 0) return;
    if (!in) in = "";
    for (; in[i] && i + 1 < n; i++) {
        char c = in[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        else if (c == '_') c = ' ';
        out[i] = c;
    }
    out[i] = 0;
}

UI_SIZE void bt_takeover_fire_ghost(const char *param, const char *value,
                                   const char *neigh, float norm,
                                   int has_ghost, float ghost_01)
{
    bt_takeover_on_turn(&g_bt_takeover, hal_millis(), param, value, neigh,
                        norm);
    g_bt_takeover.has_ghost = has_ghost != 0;
    g_bt_takeover.ghost_01 = ghost_01;
    g_bt_takeover_gen++;
}

void bt_takeover_fire(const char *param,
                                                     const char *value,
                                                     const char *neigh,
                                                     float norm)
{
    bt_takeover_fire_ghost(param, value, neigh, norm, 0, 0.0f);
}

/* Screen key navigation replaces the old page cycling. */
__attribute__((unused)) static void bt_page_nav(int key)
{
    (void)key;
}

/* The live SRAM vector table has DefaultHandler at exception 14.  Install
 * the control context there and leave PendSV at the lowest priority so it
 * runs after the audio DMA ISR, never nested inside it.  On SIM_BUILD the
 * main loop calls control_pendsv() directly. */

/* ----------------------------------------------------------------- screen --- */

#if !P2_TEXT_UI

void ui_fonts_load(void);
#endif

UI_SIZE int display_ready(void)
{
    uint32_t now = hal_millis();

    if (g_display_ok && (uint32_t)(now - g_display_probe_ms) < 1000u)
        return 1;
    if ((uint32_t)(now - g_display_probe_ms) < 1000u)
        return g_display_ok;
    g_display_probe_ms = now;
    if (hal_display_check()) {
        g_display_ok = 1;
        g_display_fail = 0;
        return 1;
    }
    /* One bad REG_ID read is not a dead panel: the EVE can be busy with a
     * swap.  Keep drawing and retry next second. */
    if (++g_display_fail < 2)
        return g_display_ok;
    g_display_ok = 0;
    if ((uint32_t)(now - g_display_recover_ms) < 5000u) {
        ui_snprintf(g_status, sizeof g_status, "DISPLAY ERR");
        return 0;
    }
    g_display_recover_ms = now;
    g_display_fail = 0;
    if (hal_display_recover() == 0) {
        g_display_ok = 1;
        g_ui_sent_sig = 0;        /* the panel was reset: force a redraw */
#if !P2_TEXT_UI
        ui_fonts_load();          /* RAM_G was reset by the recovery */
#endif
        return 1;
    }
    ui_snprintf(g_status, sizeof g_status, "DISPLAY ERR");
    return 0;
}

UI_SIZE static int display_seen_after_draw(void)
{
    g_display_ok = hal_display_check();
    if (!g_display_ok)
        ui_snprintf(g_status, sizeof g_status, "DISPLAY ERR");
    return g_display_ok;
}

static char g_screen_cache[8][96] __attribute__((section(".sdram_bss"), aligned(8)));  /* UI only */
static int g_screen_cache_valid;

/* Integer one-decimal formatting: newlib's float printf is large and slow,
 * and the screen is rebuilt while audio is running. */
UI_SIZE static void fmt_one(char *out, size_t n, const char *name, float v)
{
    int32_t x = (int32_t)(v * 10.0f + (v >= 0.0f ? 0.5f : -0.5f));
    int32_t whole = x / 10;
    int32_t frac = x % 10;

    if (frac < 0) frac = -frac;
    ui_snprintf(out, n, "%s%d.%d ", name, (int)whole, (int)frac);
}

UI_SIZE void screen_draw(void)
{
    char l0[96], l1[96], l2[96], l3[96], l4[96], l5[96], l6[96], l7[96];
    const char *lines[8] = { l0, l1, l2, l3, l4, l5, l6, l7 };
    const int8_t *page = engine_page(track_type(), 0);
    /* Read-only display snapshot.  The control context owns g_la.seq; a torn
     * tempo/bar word is harmless here. */
    uint32_t bpm_milli = g_la.seq.bpm_milli;
    uint32_t bar = g_la.seq.tick / 384u;
    uint32_t beat = (g_la.seq.tick % 384u) / 96u;
    uint32_t a_mean = g_audio_frames >= 128u ?
        (uint32_t)(((uint64_t)g_audio_sum * 100u) /
                   (g_audio_frames / 128u) / AUDIO_PERIOD_CYCLES) : 0;
    uint32_t a_max = (uint32_t)(((uint64_t)g_audio_max * 100u) /
                                AUDIO_PERIOD_CYCLES);
    uint32_t pc = g_control_count ? g_control_count : 1u;
    uint32_t p_mean = (uint32_t)(((uint64_t)g_control_sum * 100u) / pc /
                                 AUDIO_PERIOD_CYCLES);
    uint32_t m_mean = g_sec_n ? (g_loop_sum / g_sec_n) /
                                COMPOSER_CYCLES_PER_US : 0u;
    int i;

    if (!display_ready()) {
        g_screen_cache_valid = 0;
        return;
    }

    ui_snprintf(l0, sizeof l0, "T%02d %s", g_track + 1,
             ui_sound_engine_chosen(g_track) ? engine_type_name(track_type())
                                             : "empty");
    ui_snprintf(l1, sizeof l1, "%s %u.%u  %u.%u", g_playing ? "PLAY" : "STOP",
             (unsigned)(bpm_milli / 1000u),
             (unsigned)((bpm_milli / 100u) % 10u),
             (unsigned)(bar + 1), (unsigned)(beat + 1));
    for (i = 0; i < 3; i++) {
        char *out = i == 0 ? l2 : i == 1 ? l3 : l4;
        int j, n = 0;

        out[0] = 0;
        for (j = 0; j < 5; j++) {
            int k = i * 5 + j;
            int id = page ? page[k] : -1;
            const engine_param_info_t *pi =
                id >= 0 ? engine_param_info(track_type(), id) : NULL;
            float v = id >= 0 ? engine_param_value(&g_engine, g_track, id) : 0;

            if (!pi) continue;
            fmt_one(out + n, 40 - (size_t)n, pi->name, v);
            n = (int)strlen(out);
            if (n > 34) break;
        }
    }
    ui_snprintf(l5, sizeof l5, "VOL %u%%  VOICES %u/%u  B %u%%",
                (unsigned)(g_master * 100.0f + 0.5f),
                (unsigned)engine_active_voices(&g_engine),
                (unsigned)g_engine.max_voices,
                (unsigned)(g_engine.voice_budget ?
                    (g_engine.budget_used * 100u) / g_engine.voice_budget : 0));

    ui_snprintf(l6, sizeof l6, "A%u/%u P%u",
             (unsigned)a_mean, (unsigned)a_max, (unsigned)p_mean);
    ui_snprintf(l7, sizeof l7, "U%u L%u X%u M%u/%u %s",
             (unsigned)hal_audio_underruns, (unsigned)g_seq_late,
             (unsigned)g_drops, (unsigned)m_mean,
             (unsigned)(g_loop_max / COMPOSER_CYCLES_PER_US), g_status);

    /* A full page is all libplay v0.3.1 offers; skip it when every line is
     * unchanged.  A per-line update is an SDK request. */
    {
        int changed = !g_screen_cache_valid;

        for (i = 0; i < 8; i++) {
            if (strcmp(lines[i], g_screen_cache[i]) != 0) {
                changed = 1;
                break;
            }
        }
        if (!changed) return;
        for (i = 0; i < 8; i++)
            ui_snprintf(g_screen_cache[i], sizeof g_screen_cache[i], "%s",
                     lines[i]);
        g_screen_cache_valid = 1;
    }

    hal_display_lines(lines, 8);
    (void)display_seen_after_draw();
}

#if !P2_TEXT_UI

/* --------------------------------------------------------- Big Type UI --- */

/* Big Type fonts are large: bt_name is 132,628 bytes and bt_hero 120,163.
 * The upload staging block must hold the larger one, and every font must
 * stay below libplay's screenshot buffer at HAL_DISPLAY_SNAP_ADDR. */
#define UI_FONT_BLOCK_BYTES UI_FONT_STAGE_BYTES  /* ui/fonts.h; test_font_packed */

/* The display list is 544 KB; it lives in SDRAM.  The font staging block is
 * 137 KB and also lives in SDRAM; the string arena is small and stays in
 * SRAM. */
static uint8_t g_ui_font_block[UI_FONT_BLOCK_BYTES]
    __attribute__((section(".sdram_bss"), aligned(16)));

/* The SDK's hal_ui_font_load() owns the RAM_G upload, readback CRC and the
 * one slow retry.  The app only fills the staging block (raw or compressed)
 * and passes the exact block length.  The block header's absolute glyph
 * pointer already matches f->ram_g_base for every font. */


int g_ui_ok;
uint32_t g_ui_sig;
uint32_t g_dl_words;
uint32_t g_dl_page;
static int g_dl_last_page = -1;
/* Main-loop only (0x4D dump): SDRAM keeps SRAM for the reverb's short lines. */
uint32_t g_dl_dump[1024] __attribute__((section(".sdram_bss"), aligned(16)));

int32_t g_font_rc[UI_FONT_COUNT];
uint32_t g_font_retries;
uint32_t g_font_failures;
uint32_t g_font_ok_mask;
uint32_t g_font_bad_mask;
char g_font_status[96];
char g_font_line1[40];
char g_font_line2[40];
char g_font_line3[48];
char g_font_line4[128];

UI_SIZE static int ui_font_range_ok(const ui_font_t *f)
{
    uint32_t end;
    uint32_t snap_end = HAL_DISPLAY_SNAP_ADDR + HAL_DISPLAY_SNAP_BYTES;

    if (!f || f->total_bytes < 148u) return 0;
    end = f->ram_g_base + (uint32_t)f->total_bytes;
    if (end > HAL_EVE_DUMP_RAMG_SIZE) return 0;
    if (f->ram_g_base < snap_end && end > HAL_DISPLAY_SNAP_ADDR) return 0;
    return 1;
}



/* Stage one font block in g_ui_font_block: 148-byte header, glyph payload,
 * then zero padding to a 4-byte boundary.  On the board the 12 text payloads
 * are raw-DEFLATE streams.  Returns the padded byte count, or 0 on error. */
UI_SIZE static uint32_t ui_font_stage(const ui_font_t *f, int packed)
{
    uint32_t total = (uint32_t)f->total_bytes;
    uint32_t glyphs = total - 148u;
    uint32_t padded = (total + 3u) & ~3u;

    if (total < 148u || 148u + glyphs > sizeof g_ui_font_block ||
        padded > sizeof g_ui_font_block)
        return 0;

    memcpy(g_ui_font_block, f->header, 148);
#ifdef UI_FONT_COMPRESSED
    if (packed >= 0 && packed < UI_FONT_COUNT) {
        const ui_font_packed_t *p = &ui_font_packed[packed];
        unsigned long out = glyphs;
        unsigned long in = p->data_bytes;
        int err;

        if (p->raw_bytes != glyphs)
            return 0;
        err = puff(g_ui_font_block + 148, &out, p->data, &in);
        if (err != 0 || out != glyphs)
            return 0;
        if (hal_upload_crc32(g_ui_font_block + 148, glyphs) != p->crc32)
            return 0;
    } else
#endif
    {
        if (!f->glyphs)
            return 0;
#ifndef UI_FONT_COMPRESSED
        (void)packed;
#endif
        memcpy(g_ui_font_block + 148, f->glyphs, glyphs);
    }
    memset(g_ui_font_block + total, 0, padded - total);
    return padded;
}

UI_SIZE static void ui_font_status_build(void)
{
    static const struct {
        int idx;
        const char *name;
    } names[] = {
        { UI_FONT_BT_8, "1" }, { UI_FONT_BT_9, "2" },
        { UI_FONT_BT_11, "3" }, { UI_FONT_BT_13, "4" },
        { UI_FONT_BT_18, "5" }, { UI_FONT_BT_22, "6" },
        { UI_FONT_BT_40, "7" }, { UI_FONT_BT_48, "8" },
        { UI_FONT_BT_64, "9" }, { UI_FONT_BT_72, "10" },
        { UI_FONT_BT_88, "11" }, { UI_FONT_LEG_11, "14" },
    };
    int n = 0;
    unsigned i;

    for (i = 0; i < 12; i++) {
        int used = ui_snprintf(g_font_status + n,
                            sizeof g_font_status - (size_t)n,
                            "%s%s:%d", n ? " " : "FONT ", names[i].name,
                            (int)g_font_rc[names[i].idx]);
        if (used < 0 || (size_t)used >= sizeof g_font_status - (size_t)n)
            break;
        n += used;
    }

    ui_snprintf(g_font_line1, sizeof g_font_line1, "1 %s  2 %s  3 %s  4 %s",
             g_font_rc[UI_FONT_BT_8] == 0 ? "OK" : "BAD",
             g_font_rc[UI_FONT_BT_9] == 0 ? "OK" : "BAD",
             g_font_rc[UI_FONT_BT_11] == 0 ? "OK" : "BAD",
             g_font_rc[UI_FONT_BT_13] == 0 ? "OK" : "BAD");
    ui_snprintf(g_font_line2, sizeof g_font_line2, "5 %s  6 %s  7 %s  8 %s",
             g_font_rc[UI_FONT_BT_18] == 0 ? "OK" : "BAD",
             g_font_rc[UI_FONT_BT_22] == 0 ? "OK" : "BAD",
             g_font_rc[UI_FONT_BT_40] == 0 ? "OK" : "BAD",
             g_font_rc[UI_FONT_BT_48] == 0 ? "OK" : "BAD");
    ui_snprintf(g_font_line3, sizeof g_font_line3, "9 %s  10 %s  11 %s  14 %s",
             g_font_rc[UI_FONT_BT_64] == 0 ? "OK" : "BAD",
             g_font_rc[UI_FONT_BT_72] == 0 ? "OK" : "BAD",
             g_font_rc[UI_FONT_BT_88] == 0 ? "OK" : "BAD",
             g_font_rc[UI_FONT_LEG_11] == 0 ? "OK" : "BAD");
    ui_snprintf(g_font_line4, sizeof g_font_line4, "retry %u fail %u",
             (unsigned)g_font_retries, (unsigned)g_font_failures);
}

void ui_fonts_load(void)
{
    int i;

    g_ui_ok = 1;
    g_font_ok_mask = 0;
    g_font_bad_mask = 0;
    memset(g_font_rc, 0xFF, sizeof g_font_rc);   /* -1 for every slot */

    _Static_assert(HAL_DISPLAY_SNAP_ADDR + HAL_DISPLAY_SNAP_BYTES <= HAL_EVE_DUMP_RAMG_SIZE,
                   "snapshot buffer outside RAM_G");
    for (i = 0; i < UI_FONT_COUNT; i++) {
        const ui_font_t *f = &ui_fonts[i];
        int j, dup = 0, rc;

        for (j = 0; j < i; j++) {
            if (ui_fonts[j].handle == f->handle) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            int first = 0;

            while (first < i && ui_fonts[first].handle != f->handle) first++;
            g_font_rc[i] = g_font_rc[first];
            if (g_font_rc[first] == 0) g_font_ok_mask |= 1u << i;
            else g_font_bad_mask |= 1u << i;
            continue;
        }
        if (!ui_font_range_ok(f) || ui_font_stage(f, i) == 0) {
            g_font_bad_mask |= 1u << i;
            continue;
        }

        /* The SDK uploads, verifies by RAM_G readback and retries once. */
        rc = hal_ui_font_load(f->handle, f->ram_g_base, g_ui_font_block,
                              (uint32_t)f->total_bytes,
                              (uint32_t)f->first_char);
        g_font_rc[i] = (int32_t)rc;
        if (rc == 0) {
            g_font_ok_mask |= 1u << i;
        } else {
            g_font_bad_mask |= 1u << i;
        }
    }
    /* These are the same counters 0x42 reports at bytes 122..125. */
    g_font_retries = hal_display_upload_retries;
    g_font_failures = hal_display_upload_failures;
    ui_font_status_build();
}



/* ------------------------------------------------- Big Type view data --- */

#define BT_STR_SLOTS 64
#define BT_STR_LEN 72
/* UI string scratch, main loop only: SDRAM (see g_dl_dump). */
static char g_bt_str[BT_STR_SLOTS][BT_STR_LEN] __attribute__((section(".sdram_bss"), aligned(16)));
static int g_bt_str_n;

UI_SIZE static char *bt_slot(void)
{
    int n = g_bt_str_n;

    if (n >= BT_STR_SLOTS) n = BT_STR_SLOTS - 1;
    else g_bt_str_n++;
    return g_bt_str[n];
}

UI_SIZE static const char *bt_str(const char *fmt, ...)
{
    char *o = bt_slot();
    va_list ap;

    va_start(ap, fmt);
    ui_vsnprintf(o, BT_STR_LEN, fmt, ap);
    va_end(ap);
    return o;
}

UI_SIZE static const char *bt_up(const char *in)
{
    char *o = bt_slot();

    bt_upper_copy(o, BT_STR_LEN, in);
    return o;
}

UI_SIZE static const char *bt_track_num(void)
{
    return bt_str("%02d", g_track + 1);
}

UI_SIZE static const char *bt_name(void)
{
    return ui_sound_engine_chosen(g_track)
        ? bt_up(engine_type_name(track_type())) : "---";
}

UI_SIZE static const char *bt_dbstr(float v)
{
    char tmp[20];

    bt_fmt_f1(tmp, sizeof tmp, v);
    return bt_str("%s", tmp);
}

UI_SIZE static void bt_build_takeover(void)
{
    const ui_theme_t *t = ui_theme_bigtype();
    int sh = g_u1_hl_knob_shift != 0;
    int hl = (int)g_u1_hl_knob;

    if (hl < 0 || hl >= 15) hl = 0;
    u1_knob_mode_slots(sh, g_u1_knob_slots);
    ui_frame_begin(&g_ui_dl, t);
    bt_header(&g_ui_dl, t, bt_track_num(), bt_name(),
              g_playing != 0, g_u1.rec_recording != 0u);
    ui_mode_knob_overlay(&g_ui_dl, t, g_u1_knob_slots, hl, 1, sh, NULL,
                         bt_str("T%02d %s", g_track + 1,
                                composer_mode_name(g_u1.mode)));
}

UI_SIZE static uint32_t bt_sig_mix(uint32_t h, uint32_t v)
{
    h ^= v;
    h *= 16777619u;
    return h;
}

UI_SIZE static uint32_t bt_ui_sig(void)
{
    uint32_t h = 2166136261u;
    u4_overlay_t ov = u4_active_overlay();
    int on_main = (ov == U4_OV_NONE);
    int on_session = on_main &&
                     (g_u1.mode == UI_MODE_SESSION ||
                      g_u1.mode == UI_MODE_SONG);
    const engine_track_t *et = &g_engine.tracks[g_track];
    int i;

    h = bt_sig_mix(h, (uint32_t)g_ui_page);
    h = bt_sig_mix(h, (uint32_t)g_track);
    h = bt_sig_mix(h, (uint32_t)g_playing);
    h = bt_sig_mix(h, (uint32_t)g_bt_takeover.active);
    h = bt_sig_mix(h, g_bt_takeover_gen);
    h = bt_sig_mix(h, (uint32_t)g_u1.mode);
    h = bt_sig_mix(h, (uint32_t)g_u1.hl_index);
    h = bt_sig_mix(h, (uint32_t)g_u1.page);
    h = bt_sig_mix(h, (uint32_t)g_u1.page_count);
    h = bt_sig_mix(h, (uint32_t)g_u1.step_first);
    h = bt_sig_mix(h, (uint32_t)g_u1.step_zoom);
    h = bt_sig_mix(h, (uint32_t)(uint8_t)g_u1.step_pitch_scroll);
    h = bt_sig_mix(h, (uint32_t)(uint8_t)g_u1.step_held_row);
    h = bt_sig_mix(h, (uint32_t)(uint8_t)g_u1.step_held_col);
    h = bt_sig_mix(h, (uint32_t)(uint8_t)g_u1.step_drum_vel_lane);
    h = bt_sig_mix(h, (uint32_t)g_u1.step_drum_mute_mask);
    h = bt_sig_mix(h, (uint32_t)g_u1.step_mono_edit);
    h = bt_sig_mix(h, (uint32_t)(uint8_t)g_u1.step_playhead_col);
    for (i = 0; i < 8; i++) {
        h = bt_sig_mix(h, (uint32_t)g_u1.step_grid_mask[i]);
        h = bt_sig_mix(h, (uint32_t)g_u1.step_lock_mask[i]);
    }
    h = bt_sig_mix(h, (uint32_t)g_u1.mix_mute_mask);
    h = bt_sig_mix(h, (uint32_t)g_u1.mix_solo_mask);
    h = bt_sig_mix(h, (uint32_t)g_u1.mix_mom_mute_mask);
    h = bt_sig_mix(h, (uint32_t)g_u1.mix_staged_mute_mask);
    h = bt_sig_mix(h, (uint32_t)((et->pan + 1.0f) * 1000.0f));
    h = bt_sig_mix(h, (uint32_t)(g_fx.trk_sends[g_track].send_a * 1000.0f));
    h = bt_sig_mix(h, (uint32_t)(g_fx.trk_sends[g_track].send_b * 1000.0f));
    h = bt_sig_mix(h, (uint32_t)(g_fx.trk_sends[g_track].send_c * 1000.0f));
    h = bt_sig_mix(h, (uint32_t)g_u1_trk_comp_amt[g_track]);
    {
        int fid = ui_knob_find_filter_param(track_type());
        if (fid >= 0) {
            h = bt_sig_mix(h, (uint32_t)(engine_param_value(&g_engine, g_track, fid) * 1000.0f));
        }
    }
    h = bt_sig_mix(h, (uint32_t)g_u1.rec_armed);
    h = bt_sig_mix(h, (uint32_t)g_u1.rec_recording);
    h = bt_sig_mix(h, (uint32_t)g_u1.rec_replace);
    h = bt_sig_mix(h, (uint32_t)g_u1.rec_quantise);
    h = bt_sig_mix(h, (uint32_t)g_u1.rec_count_in);
    h = bt_sig_mix(h, (uint32_t)g_u1.rec_count_in_remaining);
    h = bt_sig_mix(h, (uint32_t)g_u1_choice.active * 31u + (uint32_t)g_u1_choice.cursor);
    h = bt_sig_mix(h, (uint32_t)g_u1.rec_looper_active);
    h = bt_sig_mix(h, (uint32_t)g_u1.step_rec_active);
    h = bt_sig_mix(h, (uint32_t)g_u1.step_rec_cursor);
    h = bt_sig_mix(h, (uint32_t)g_bt_toast.active);
    h = bt_sig_mix(h, g_u3_toast_gen);
    h = bt_sig_mix(h, (uint32_t)g_u1.autom_lane);
    h = bt_sig_mix(h, (uint32_t)g_u1.autom_dest_idx);
    h = bt_sig_mix(h, (uint32_t)g_u1.autom_menu_open);
    h = bt_sig_mix(h, (uint32_t)g_u1.autom_menu_idx);
    h = bt_sig_mix(h, (uint32_t)(uint8_t)g_u1.autom_held_col);
    h = bt_sig_mix(h, (uint32_t)(uint8_t)g_u1.autom_held_row);
    h = bt_sig_mix(h, (uint32_t)(uint8_t)g_u1.autom_playhead_col);
    h = bt_sig_mix(h, (uint32_t)g_u1.autom_event_mask);
    h = bt_sig_mix(h, proj_autom_rev);
    h = bt_sig_mix(h, (uint32_t)g_ui_ctx.hl);
    if (on_session) {
        h = bt_sig_mix(h, (uint32_t)session_view_ui_revision());
        /* The graphic views' playheads: a new drawn position redraws. */
        h = bt_sig_mix(h, ui_session_anim_sig(&g_ui_ctx));
    }
    h = bt_sig_mix(h, (uint32_t)g_u4_lane_clip.used);
    if (g_bt_toast.active)
        h = bt_sig_mix(h, hal_millis() / 16u);
    h = bt_sig_mix(h, (uint32_t)g_u1_master_overlay);
    h = bt_sig_mix(h, (uint32_t)g_u1_project_overlay);
    if (ov == U4_OV_PROJECT) {
        /* The PROJECT page redraws on its own changes too: a question
         * opening or closing, a result line, the file list. */
        const char *st = ui_project_status();

        h = bt_sig_mix(h, (uint32_t)ui_project_phase());
        h = bt_sig_mix(h, (uint32_t)ui_project_action());
        h = bt_sig_mix(h, (uint32_t)ui_project_selected());
        h = bt_sig_mix(h, (uint32_t)ui_project_count());
        h = bt_sig_mix(h, (uint32_t)ui_project_unsaved());
        for (i = 0; st && st[i]; i++) h = bt_sig_mix(h, (uint8_t)st[i]);
    }
    h = bt_sig_mix(h, (uint32_t)g_u1_hl_knob);
    h = bt_sig_mix(h, (uint32_t)u1_shift_map_visible(hal_millis()));
    /* redraw the strip when the turned parameter's applied value lands */
    if (g_bt_takeover.active && g_u1_hl_knob >= 0)
        h = bt_sig_mix(h, (uint32_t)(u1_knob_current_norm(
                g_u1_hl_knob, g_u1_hl_knob_shift) * 4096.0f));
    h = bt_sig_mix(h, (uint32_t)g_last_note);
    if (on_main && g_u1.mode == UI_MODE_STEP && g_playing) {
        int ps = step_lane_play_step(g_track, u2_track_play_tick(g_track));

        /* Redraw when the playhead column on the pads moves, not on every
         * step of a long pattern. */
        if (ps >= g_u1.step_first && ps < g_u1.step_first + STEP_PAGE_STEPS)
            h = bt_sig_mix(h, (uint32_t)(ps - g_u1.step_first + 1));
    }
    h = bt_sig_mix(h, g_la.seq.bpm_milli);
    h = bt_sig_mix(h, (uint32_t)(g_master * 1000.0f));
    h = bt_sig_mix(h, (uint32_t)g_fx_bypass);
    h = bt_sig_mix(h, g_fx_weight);
    for (i = 0; i < 16; i++) {
        h = bt_sig_mix(h, (uint32_t)(g_engine.tracks[i].volume * 1000.0f));
        if (on_main && g_u1.mode == UI_MODE_MIX)
            h = bt_sig_mix(h, (uint32_t)engine_track_active(&g_engine, i));
    }
    {
        const int8_t *pg = engine_page(track_type(), 0);

        for (i = 0; i < ENGINE_PAGE_KNOBS; i++) {
            int id = pg ? pg[i] : -1;
            if (id >= 0)
                h = bt_sig_mix(h, (uint32_t)(engine_param_value(
                    &g_engine, g_track, id) * 1000.0f));
        }
    }
    return h;
}


UI_SIZE static void ui_capture_liquid_dl(void)
{
    uint32_t n = hal_eve_read_reg(0x302100u);  /* REG_CMD_DL */

    if (n > sizeof g_dl_dump) n = sizeof g_dl_dump;
    n &= ~3u;
    if (n == 0) return;
    if (hal_eve_dump_read(HAL_EVE_DUMP_RAMDL_BASE, g_dl_dump, n) == 0) {
        g_dl_words = n / 4u;
        g_dl_page = (uint32_t)g_ui_page;
    }
}

__attribute__((unused)) static void ui_font_status_draw(ui_dl_t *dl, const ui_theme_t *t)
{
    gfx_rect(dl, 0, 158, UI_SCREEN_W, UI_SCREEN_H, t->paper, UI_ROLE_PAPER);
    gfx_text_handle(dl, 4, 160, 26, -1, t->ink, g_font_line1, UI_ROLE_INK);
    gfx_text_handle(dl, 4, 174, 26, -1, t->ink, g_font_line2, UI_ROLE_INK);
    gfx_text_handle(dl, 4, 188, 27, -1, t->ink, g_font_line3, UI_ROLE_INK);
    gfx_text_handle(dl, 4, 204, 26, -1, t->ink, g_font_line4, UI_ROLE_INK);
}

UI_SIZE static const char *u1_choice_title(uint8_t kind)
{
    switch ((u1_choice_kind_t)kind) {
    case U1_CH_AUTOM_DEST:   return "SELECT AUTOM DEST";
    default:                 return "SELECT";
    }
}

UI_SIZE static void u1_choice_item_label(uint8_t kind, int track, int idx,
                                 char *buf, size_t cap)
{
    if (!buf || cap == 0) return;
    buf[0] = '\0';
    switch ((u1_choice_kind_t)kind) {
    case U1_CH_AUTOM_DEST: {
        int tt = (track >= 0 && track < PROJ_TRACKS)
            ? (int)g_engine.tracks[track].type : track_type();
        int kd = 0;
        uint16_t ad = 0;
        if (composer_autom_dest_at(tt, idx, &kd, &ad, NULL) == 0) {
            (void)composer_autom_dest_label(tt, kd, ad, buf, cap);
        }
        break;
    }
    default:
        break;
    }
}

UI_SIZE static void u1_choice_draw(void)
{
    char lbuf[4][24];
    const char *items[4];
    char pos[16];
    int cur;
    int n;
    int start;

    if (!g_u1_choice.active || g_u1_choice.count <= 0) return;
    n = (int)g_u1_choice.count;
    cur = (int)g_u1_choice.cursor;
    if (cur < 0) cur = 0;
    if (cur >= n) cur = n - 1;
    /* A 4-row window that always contains the picked item. */
    start = cur - 1;
    if (start > n - 4) start = n - 4;
    if (start < 0) start = 0;
    for (int s = 0; s < 4; s++) {
        int idx = start + s;
        if (idx >= 0 && idx < n) {
            u1_choice_item_label(g_u1_choice.kind,
                                 (int)g_u1_choice.target_track,
                                 idx, lbuf[s], sizeof lbuf[s]);
            items[s] = lbuf[s];
        } else {
            lbuf[s][0] = '\0';
            items[s] = NULL;
        }
    }
    ui_snprintf(pos, sizeof pos, "%02d / %02d", cur + 1, n);
    ui_mode_choice_list(&g_ui_dl, ui_theme_bigtype(),
                        u1_choice_title(g_u1_choice.kind),
                        pos, items, cur - start);
    gfx_rect(&g_ui_dl, 0, 214, UI_SCREEN_W, UI_SCREEN_H,
             ui_theme_bigtype()->paper, UI_ROLE_PAPER);
    bt_keys(&g_ui_dl, ui_theme_bigtype(), true, false,
            "A/B CANCEL", "TURN PICK", "PUSH CONFIRM",
            false, false, false, false);
}

UI_SIZE static void u1_build_page(void)
{
    const ui_theme_t *t = ui_theme_bigtype();
    int tt = track_type();
    bool playing = g_playing != 0;
    const char *hdr_ctx;
    int i;

    /* The shared header is the screen name plus the track; the page
     * is already at the top-right.  No engine, page or scale jargon here. */
    hdr_ctx = bt_str("T%02d", g_track + 1);

    {
        u4_overlay_t ov = u4_active_overlay();
        if (ov != U4_OV_NONE) {
            u4_mode_ops_t mops;
            if (u4_mode_ops(g_u1.mode, ov, &mops) && mops.draw) {
                static const char *const ov_names[] = {
                    [U4_OV_NONE]      = "",
                    [U4_OV_MASTER]    = "MASTER FX",
                    [U4_OV_PROJECT]   = "PROJECT",
                    [U4_OV_MOD]       = "MOD",
                    [U4_OV_TEXTENTRY] = "NAME",
                };
                const char *ctx = hdr_ctx;

                ui_frame_begin(&g_ui_dl, t);
                bt_header(&g_ui_dl, t,
                          (ov == U4_OV_MOD) ? "" : ov_names[ov],
                          (ov == U4_OV_MOD) ? "" : ctx, playing,
                          g_u1.rec_recording != 0u);
                u4_sync_ui_ctx(0);
                mops.draw(&g_ui_ctx);
                if (ov == U4_OV_MASTER) {
                    bt_keys(&g_ui_dl, t, true, false,
                            "ENC EDIT", "SH+ENC DEF", "MFX BYP",
                            false, false, false, false);
                }
                return;
            }
        }
    }

    switch (g_u1.mode) {
    case UI_MODE_SESSION:
    case UI_MODE_SONG:
        /* SESSION (CLIPS page 1, PATTERNS page 2) and SONG draw their own
         * header (SONG A // ..., the red length/ARM status on the right)
         * and the shared dial board. */
        u4_sync_ui_ctx(0);
        ui_frame_begin(&g_ui_dl, t);
        ui_session_draw(&g_ui_ctx);
        break;

    case UI_MODE_MIX: {
        bt_mix_view_t v;
        float vol = g_u1_trk_base_vol[g_track];
        float db = vol > 0.001f ? 20.0f * fast_log10f(vol) : -60.0f;

        memset(&v, 0, sizeof v);
        v.context = hdr_ctx;
        v.playing = playing;
        /* The channel-strip hero is the volume slider's level.  The small
         * tag follows the highlighted board cell (SEND A / SEND B / PAN),
         * and the header carries this track's MUTE/SOLO state. */
        {
            static char mix_kbuf[4][20];
            char pbuf[10];
            const char *val = bt_dbstr(db);
            const char *lbl = "VOL";
            int vol_pct = (int)(vol / MIX_LEVEL_FULL * 100.0f + 0.5f);
            int sa_pct = (int)(g_fx.trk_sends[g_track].send_a * 100.0f + 0.5f);
            int sb_pct = (int)(g_fx.trk_sends[g_track].send_b * 100.0f + 0.5f);

            composer_pan_text(g_engine.tracks[g_track].pan, pbuf,
                              sizeof pbuf);
            ui_snprintf(mix_kbuf[0], sizeof mix_kbuf[0], "VOL %d%%", vol_pct);
            ui_snprintf(mix_kbuf[1], sizeof mix_kbuf[1], "PAN %s", pbuf);
            ui_snprintf(mix_kbuf[2], sizeof mix_kbuf[2], "SNDA %d%%", sa_pct);
            ui_snprintf(mix_kbuf[3], sizeof mix_kbuf[3], "SNDB %d%%", sb_pct);
            for (i = 0; i < 4; i++) v.knob_vals[i] = mix_kbuf[i];

            switch (g_u1.hl_index) {
            case 1:
                val = bt_str("%s", pbuf);
                lbl = "PAN";
                break;
            case 2:
                val = bt_str("%d%%", sa_pct);
                lbl = "SEND A";
                break;
            case 3:
                val = bt_str("%d%%", sb_pct);
                lbl = "SEND B";
                break;
            case 0:
            default:
                val = bt_str("%d%%", vol_pct);
                lbl = "VOL";
                break;
            }
            v.level_val = bt_dbstr(db);
            v.level_lbl = "LEVEL";
            v.level_unit = "dB";
            v.hl_str = bt_str("%s %s", lbl, val);
        }
        for (i = 0; i < 16; i++) {
            float f = g_u1_trk_base_vol[i] / MIX_LEVEL_FULL;
            int h = 16 + (int)(f * 48.0f + 0.5f);

            if (h < 16) h = 16;
            if (h > 64) h = 64;
            v.bar_h[i] = (uint8_t)h;
            if (engine_track_active(&g_engine, i))
                v.sound_mask |= (uint16_t)(1u << i);
        }
        v.selected_track = g_track;
        v.mute_mask = (uint16_t)(g_u1.mix_mute_mask ^ g_u1.mix_mom_mute_mask);
        v.solo_mask = g_u1.mix_solo_mask;
        v.staged_mask = g_u1.mix_staged_mute_mask;
        v.sel_mute = (g_u1.mix_mute_mask & (1u << g_track)) != 0u;
        v.sel_solo = (g_u1.mix_solo_mask & (1u << g_track)) != 0u;
        v.state_str = v.sel_mute && v.sel_solo ? "MUTE SOLO"
                    : v.sel_mute ? "MUTE"
                    : v.sel_solo ? "SOLO" : "";
        v.show_hl = true;
        v.hl_idx = g_u1.hl_index;
        bt_render_mix(&g_ui_dl, t, &v);
        break;
    }

    case UI_MODE_STEP: {
        /* The lane page: a slim 16-step mini-bar over the 3x5 dial board.
         * The pads are the lane grid; nothing else is drawn here.  With a
         * generator engaged (source != STEP) the board becomes the GEN
         * board and the mini-bar the SOURCE band: the pads stay the grid. */
        int page = g_u1.page;
        int play_tick = playing ? (int)u2_track_play_tick(g_track) : -1;
        int pages;

        step_lane_enter(g_track, u2_active_pattern(g_track));
        gen_board_enter(g_track);
        pages = step_lane_page_count(g_track);

        if (page >= pages) page = pages - 1;
        if (page < 0) page = 0;
        g_u1.page = page;
        g_u1.page_count = pages;
        u1_step_window_sync();
        if (gen_board_active(g_track) || gen_board_carousel_open())
            gen_board_prepare(g_track, u2_active_pattern(g_track),
                              composer_is_sample_track(track_type()));
        if (gen_board_active(g_track) || gen_board_carousel_open()) {
            gen_page_view_t gv;
            int hl = (g_u1_hl_knob >= 0) ? (int)g_u1_hl_knob
                                         : (int)g_u1.hl_index;

            gen_board_view(&gv, g_track, page, (uint32_t)play_tick, playing,
                           hl);
            if (g_u1.step_held_row >= 0 && g_u1.step_held_col >= 0) {
                ui_snprintf(gv.context, sizeof gv.context,
                            "T%02d LOCK V%d S%02d", g_track + 1,
                            (int)g_u1.step_held_row + 1,
                            (int)g_u1.step_held_col + 1);
            } else {
                ui_snprintf(gv.context, sizeof gv.context, "T%02d GEN %02d %s",
                            g_track + 1, gv.source,
                            gen_board_source_abbr(gv.source));
            }
            gen_board_page_draw(&g_ui_dl, t, &gv);
        } else {
            step_page_view_t v;
            int hl = (g_u1_hl_knob >= 0) ? (int)g_u1_hl_knob
                                         : (int)g_u1.hl_index;

            step_lane_page_view(&v, g_track, g_u1.step_first,
                                (uint32_t)play_tick, playing, hl);
            if (g_u1.step_held_row >= 0 && g_u1.step_held_col >= 0) {
                v.context = bt_str("T%02d  V%d S%02d", g_track + 1,
                                   (int)g_u1.step_held_row + 1,
                                   v.first + (int)g_u1.step_held_col + 1);
            } else if (v.steps > STEP_PAGE_STEPS) {
                /* The steps on the pads: NEXT/PREV move them by one. */
                v.context = bt_str("T%02d  \xc2\xb7  S%02d-%02d/%d",
                                   g_track + 1, v.first + 1,
                                   v.first + STEP_PAGE_STEPS, v.steps);
            } else {
                v.context = bt_str("T%02d  \xc2\xb7  LANE", g_track + 1);
            }
            step_lane_page_draw(&g_ui_dl, t, &v);
        }
        break;
    }


    case UI_MODE_AUTOM: {
        const proj_pattern_t *pat = u2_active_pattern(g_track);
        const proj_lane_t *lane = pat ? proj_lane_get(
            (proj_pattern_t *)pat, (int)g_u1.autom_lane) : NULL;
        int st = composer_autom_col_ticks(&g_u1, pat);
        int kd = 0;
        uint16_t ad = 0;
        char dest_buf[24];
        const char *res_s = composer_autom_res_name(
            (lane && lane->used) ? (int)lane->res : 0);

        if (lane && lane->used) {
            kd = (int)lane->kind;
            ad = lane->addr;
        } else {
            (void)composer_autom_dest_at(tt, (int)g_u1.autom_dest_idx,
                                         &kd, &ad, NULL);
        }
        (void)composer_autom_dest_label(tt, kd, ad, dest_buf, sizeof dest_buf);

        bt_frame_page(g_u1.page + 1,
                      g_u1.page_count > 0 ? g_u1.page_count : 1);
        {
            bt_autom_view_t v;
            int bars = (pat && pat->length > 0u)
                ? (int)((pat->length + PROJ_BAR_TICKS - 1u) / PROJ_BAR_TICKS)
                : 1;

            memset(&v, 0, sizeof v);
            v.track_num = "AUTOM";
            v.context = bt_str("T%02d", g_track + 1);
            v.playing = playing;
            v.lane_str = bt_str("L%02d", (int)g_u1.autom_lane + 1);
            v.lane_lbl = "LANE";
            v.lane_sel = g_u1.hl_index == 0;
            v.vals[0] = dest_buf;
            v.vals[1] = res_s;
            /* BYPASS: ON after a live twist took this lane over; turning
             * or pushing the cell re-engages the automation. */
            v.vals[2] = (lane && lane->used)
                ? (autom_bypassed(g_track, lane->kind, lane->addr) ? "ON" : "OFF")
                : "\xe2\x80\x94";
            v.vals[3] = bt_str("%d %s", bars, bars == 1 ? "BAR" : "BARS");
            v.lbls[0] = "DEST";
            v.lbls[1] = "RES";
            v.lbls[2] = "BYPASS";
            v.lbls[3] = "LENGTH";
            v.sel = (g_u1.hl_index >= 1 && g_u1.hl_index <= 4)
                ? (int)g_u1.hl_index - 1 : -1;
            v.playhead_col = g_u1.autom_playhead_col;
            if (lane && lane->used && pat && pat->length > 0u) {
                uint32_t page_start = (uint32_t)(g_u1.page * 16 * st);

                for (int col = 0; col < 16; col++) {
                    uint32_t tk = page_start + (uint32_t)(col * st);
                    float pv;

                    if (tk >= pat->length) break;
                    pv = proj_lane_value(lane, tk);
                    if (!(pv >= 0.0f && pv <= 1.0f)) continue;
                    v.curve_h[col] = (uint8_t)composer_autom_curve_h(pv);
                }
            }
            bt_render_autom(&g_ui_dl, t, &v);
        }
        break;
    }

    default: {
        u4_mode_ops_t mops;

        if (u4_mode_ops(g_u1.mode, U4_OV_NONE, &mops) && mops.draw) {
            ui_frame_begin(&g_ui_dl, t);
            bt_header(&g_ui_dl, t, composer_mode_name(g_u1.mode), hdr_ctx,
                      playing, g_u1.rec_recording != 0u);
            u4_sync_ui_ctx(0);
            mops.draw(&g_ui_ctx);
            if (g_u1.mode == UI_MODE_SOUND) {
                bt_keys(&g_ui_dl, t, true, false,
                        "PREV", "PLAY", "NEXT",
                        false, false, false, false);
            }
            break;
        }
        break;
    }
    }
}

/* The full knob map is a Shift function (UX v2): it shows only while Shift
 * is held alone for U1_SHIFT_MAP_DELAY_MS.  Any Shift combo (a key, pad,
 * encoder or knob) cancels it for that hold, so it never hides the page the
 * combo is acting on. */
UI_SIZE int u1_shift_map_visible(uint32_t now)
{
    if (!g_shift || g_u1_shift_map_block) return 0;
    if ((uint32_t)(now - g_shift_ms) < U1_SHIFT_MAP_DELAY_MS) return 0;
    /* A board with no live dials has no map to show: never open fifteen
     * empty spaces.  This also covers Shift+knob on the MOD MATRIX page. */
    return u1_knob_board_live();
}

/* Shift held, no knob moving: the 15-knob map of the Shift layer, no hero. */
UI_SIZE static void u1_build_shift_map(void)
{
    const ui_theme_t *t = ui_theme_bigtype();

    /* No layer: Shift is a bigger step, never a remap,
     * so the map is the same picture as the page -- and on SOUND
     * it *is* the page.  The header keeps the screen name the user is on. */
    u1_knob_mode_slots(0, g_u1_knob_slots);
    ui_frame_begin(&g_ui_dl, t);
    bt_header(&g_ui_dl, t, composer_mode_name(g_u1.mode),
              bt_str("T%02d %s", g_track + 1, bt_name()),
              g_playing != 0, g_u1.rec_recording != 0u);
    ui_mode_knob_overlay(&g_ui_dl, t, g_u1_knob_slots, -1, 0, 0, NULL, NULL);
}

UI_SIZE void ui_build(void)
{
    uint32_t now = hal_millis();

    if (g_ui_page == BT_PAGE_LIQUID_FX && g_dl_last_page == BT_PAGE_LIQUID_FX)
        ui_capture_liquid_dl();
    g_dl_last_page = g_ui_page;


    bt_takeover_tick(&g_bt_takeover, now);
    (void)bt_takeover_should_draw(&g_bt_takeover, now, true);
    if (!g_bt_takeover.active && g_u1_hl_knob >= 0) {
        g_u1_hl_knob = -1;
    }
    /* One call site for the whole frame; bt_header draws the mark. */
    bt_rec_mark(g_u1.rec_armed != 0u, g_u1.rec_recording != 0u);
    /* A count-in keeps the active page; bt_header shows the beats left. */
    bt_count_in_mark((unsigned)g_u1.rec_count_in_remaining);
    g_bt_str_n = 0;
    ui_dl_init(&g_ui_dl);
    if (!g_ui_ok) return;
    if (u1_shift_map_visible(now)) {
        /* Shift held: the map, with the hero of a knob turned under Shift. */
        if (g_bt_takeover.active) bt_build_takeover();
        else u1_build_shift_map();
    } else {
        /* Everything else is in place: the page, with the small knob popup
         * over its top rows while a knob is being turned.  The popup reads
         * the same slot map the dial tile draws, so its name and unit can
         * never disagree with the board. */
        u1_build_page();
        u1_choice_draw();
    }
    ui_popup_build(&g_ui_dl, now);
    if (g_bt_toast.active) {
        if (!bt_toast_anim_eval(&g_bt_toast, now, NULL, NULL))
            g_bt_toast.active = false;
        else
            bt_toast_draw_animated(&g_ui_dl, ui_theme_bigtype(),
                                   &g_bt_toast, now);
    }
#if UI_FONT_DIAG && P2_DIAG
    if (g_ui_page == BT_PAGE_REST)
        ui_font_status_draw(&g_ui_dl, ui_theme_bigtype());
#endif
    /* Every screen ends with the same three hardware keys.  Page-specific
     * hints and key words are covered here, so nothing can invent a footer. */
    bt_footer(&g_ui_dl, ui_theme_bigtype());
    g_ui_sig = bt_ui_sig();
}

UI_SIZE uint32_t ui_frame_sig(uint32_t now)
{
    bt_takeover_tick(&g_bt_takeover, now);
    if (!g_bt_takeover.active && g_u1_hl_knob >= 0) {
        g_u1_hl_knob = -1;
    }
    if (g_bt_toast.active &&
        !bt_toast_anim_eval(&g_bt_toast, now, NULL, NULL)) {
        g_bt_toast.active = false;
        g_ui_sent_sig = 0;
    }
    return bt_ui_sig();
}

/* Chunked display-list transmitter: ui_send_start() opens the EVE frame and
 * ui_send_step() emits at most `max_cmds` per main-loop pass so keypad,
 * encoder and MIDI polling keep sub-millisecond cadence during redraws. */
static uint32_t s_ui_sending_sig;
static uint8_t s_ui_sending_active;
static uint32_t s_ui_busy_since_ms;

UI_SIZE int ui_send_active(void)
{
    return s_ui_sending_active != 0u;
}

UI_SIZE void ui_send_start(uint32_t sig)
{
    int busy;

    if (!g_display_ok || !g_ui_ok) return;
#ifdef SIM_BUILD
    busy = eve_cmd_wait_idle(500u) != 0;
#else
    busy = eve_cmdb_wait_idle(50u) != 0;
#endif
    if (busy) {
        uint32_t now = hal_millis();

        if (!s_ui_busy_since_ms) {
            s_ui_busy_since_ms = now ? now : 1u;
        } else if ((uint32_t)(now - s_ui_busy_since_ms) >= 500u) {
            s_ui_busy_since_ms = 0u;
#ifdef SIM_BUILD
            fprintf(stderr, "ui: EVE stalled, coprocessor reset\n");
#endif
            eve_cmd_engine_reset();
            hal_eve_cmd_clear_status();
            ui_backend_hal_abort();
            g_ui_sent_sig = 0u;
        }
        return;
    }
    s_ui_busy_since_ms = 0u;
#ifdef SIM_BUILD
    fprintf(stderr, "ui: frame dl_words=%u dl_bytes=%u cmds=%d page=%d\n",
            (unsigned)ui_dl_eve_entries(&g_ui_dl),
            (unsigned)(ui_dl_eve_entries(&g_ui_dl) * 4u),
            g_ui_dl.count, g_ui_ctx.page);
#endif
    ui_backend_hal_begin(&g_ui_dl);
    if (!ui_backend_hal_active()) return;
    s_ui_sending_sig = sig;
    s_ui_sending_active = 1u;
}

UI_SIZE int ui_send_step(int max_cmds)
{
    hal_eve_cmd_status_t st;

    if (!s_ui_sending_active) return 0;
    if (!g_display_ok || !g_ui_ok) {
        ui_backend_hal_abort();
        s_ui_sending_active = 0u;
        return -1;
    }
    if (!ui_backend_hal_step(&g_ui_dl, max_cmds)) {
        return 0;
    }
    s_ui_sending_active = 0u;
    hal_eve_cmd_get_status(&st);
    if (st.error) return -1;
    g_ui_sent_sig = s_ui_sending_sig;
    return 1;
}

#endif /* !P2_TEXT_UI */

/* Boot pages: draw the stage we are about to enter.  If a step ever hangs,
 * the last page on the panel names it instead of leaving a blue screen. */
/* Splash progress per boot stage (the stage names are the old diagnostic
 * ones; the splash shows a friendly label instead). */
UI_SIZE static void boot_stage_info(const char *stage, int *pct, const char **label)
{
    static const struct { const char *stage; int pct; const char *label; } k[] = {
        { "display", 15, "STARTING" },
        { "input",   30, "CONTROLS" },
        { "demo",    45, "SOUNDS" },
        { "sd",      65, "LOADING PROJECT" },
        { "audio",   90, "AUDIO" },
        { "ready",  100, "READY" },
    };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++) {
        if (strcmp(stage, k[i].stage) == 0) {
            *pct = k[i].pct;
            *label = k[i].label;
            return;
        }
    }
    *pct = 50;
    *label = "";
}

UI_SIZE void boot_screen(const char *stage)
{
    char l0[48], l1[48], l2[48], l3[48];
    /* Normal boot: the splash (fonts are loaded before the first stage).
     * Only if the fonts failed does the old diagnostic text show. */
    if (g_ui_ok && display_ready()) {
        int pct;
        const char *label;

        boot_stage_info(stage, &pct, &label);
        ui_dl_init(&g_ui_dl);
        boot_splash_draw(&g_ui_dl, ui_theme_bigtype(), pct, label,
                         "V" MOTH_VERSION);
        ui_backend_hal_render(&g_ui_dl);
        (void)display_seen_after_draw();
        return;
    }
    const char *lines[8] = { l0, l1, l2, l3,
                             g_font_line1, g_font_line2, g_font_line3,
                             g_font_line4 };

    if (!display_ready()) return;
    ui_snprintf(l0, sizeof l0, "P1 BOOT %s", stage);
    ui_snprintf(l1, sizeof l1, "build 0x%08X", (unsigned)hal_build_id);
    ui_snprintf(l2, sizeof l2, "VOL %u%%  stage 0x%02X",
             (unsigned)(g_master * 100.0f + 0.5f),
             (unsigned)hal_debug_stage);
    ui_snprintf(l3, sizeof l3, "cb %u", (unsigned)g_audio_callbacks);
    hal_display_lines(lines, 8);
    (void)display_seen_after_draw();
}
