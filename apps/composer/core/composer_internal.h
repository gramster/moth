/* Composer internal header.
 *
 * Shared by main.c and the app_*.c modules of the board app: the common
 * include list, the build switches, the shared types and the handful of
 * globals and functions that cross a translation unit.  This header is not
 * public API and is never included from engine/, seq/ or ui/.
 */
#ifndef COMPOSER_INTERNAL_H
#define COMPOSER_INTERNAL_H

#include "play_hal.h"
#include "hal_debug.h"
#include "rt/fastmath.h"
#include "rt/cpu_guard.h"
#include "rt/metro_sched.h"
#include "rt/watchdog.h"
#include "rt/block_prep.h"
#include "mk66_regs.h"
#include "hal_i2c.h"
#include "hal_keypad.h"
#include "hal_buttons_mux.h"
#include "hal_encoder.h"
#include "hal_knobs.h"
#include "hal_knobs15.h"
#include "hal_leds.h"
#include "hal_timer.h"
#include "hal_midi_uart.h"
#include "fat32.h"
#include "midi_port.h"
#include "midi_io.h"
#include "boot_splash.h"
#include "encoder_path.h"

#include "engine.h"
#include "engines/wavetable.h"
#include "engines/sample.h"
#include "osc_table.h"
#include "param_pages.h"
#include "ram.h"
#include "seq.h"
#include "lookahead.h"
#include "model.h"
#include "model/project.h"
#include "model/autom.h"
#include "model/play.h"
#include "model/session.h"
#include "model/boundary.h"
#include "model/sample_lib.h"
#include "model/sample_edit.h"
#include "model/rack.h"
#include "model/metronome.h"
#include "cmd.h"
#include "out.h"
#include "fx/fx.h"
#include "fx/fx_global.h"
#include "ui/gfx.h"
#include "ui/theme.h"
#ifdef UI_FONT_COMPRESSED
#include "ui/puff.h"
#endif
#include "ui/backend_hal.h"
#include "ui/bt/bt_common.h"
#include "ui/bt/bt_core.h"
#include "ui/bt/bt_anim.h"
#include <hal_ui.h>
#include <hal_eve_cmd.h>
#include <hal_display_upload_check.h>

#include "mapping.h"
#define COMPOSER_FRAME_WEAK_MODES 1
#include "ui_mode.h"
#include "ui_cmd.h"
#include "ui_knobs.h"
#include "ui_fxpage.h"
#include "ui_sound.h"
#include "ui_popup.h"
#include "ui_project.h"
#include "ui_sample_rack.h"
#include "ui_textentry.h"
#include "session_view.h"
#include "ui_session.h"
#include "gen_board.h"
#include "gen_board_page.h"
#include "step_play.h"
#include "ui_filter.h"
#include "ui_settings.h"
#include "frame_nav.h"

#include "ui/ui_fmt.h"
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

#ifndef P2_TEXT_UI
#define P2_TEXT_UI 0
#endif

/* One switch for the playable performance image: diagnostics off, no
 * per-sample denormal/NaN checks, only the final master-output guard. */
#ifndef PLAY
#define PLAY 0
#endif

#ifndef P2_DIAG
#define P2_DIAG 0
#endif


/* Flash budget: UI drawing and input dispatch live in this file next to the
 * audio callback, so they inherit main.c's -O3.  They run once per frame or per
 * key event, never on the audio or sequencer path, so they are marked cold:
 * GCC optimises cold functions for size.  audio_cb, apply_cmd, control_pendsv
 * and the main loop keep -O3 (the cycle budgets assume it). */
#ifndef UI_SIZE
#define UI_SIZE __attribute__((cold, optimize("Os")))
#endif


#ifndef UI_FONT_DIAG
#define UI_FONT_DIAG 0   /* font self-test overlay; 1 = diagnostics */
#endif



#if PLAY
#undef O3_INSTRUMENT
#define O3_INSTRUMENT 0
#endif

#define PROJECT_PATH "COMPOSER.SYN"
#define PROJECT_CAP  (768u * 1024u)
#if PLAY
#define BLOCK 64u
#else
#define BLOCK 32u
#endif

/* Right block, row-major panel button layout. */
#define BTN_FILL 9          /* Fill / Delete */
#define BTN_PATTERNS 10     /* Patterns / Audio / MIDI */
#define BTN_SAVE 12         /* Save / Reset */
#define BTN_COPY 13         /* Copy / Paste */
#define BTN_ENC 14          /* screen encoder push */
#define BTN_MASTER_FX 19    /* View / Master FX */
#define BTN_SHIFT 18        /* Shift */

#if defined(LIBPLAY_BOARD_RT) || defined(LIBPLAY_BOARD_PLUS)
extern uint32_t g_core_cycles_per_us;
extern uint32_t g_audio_period_cycles;
#define COMPOSER_CYCLES_PER_US g_core_cycles_per_us
#define AUDIO_PERIOD_CYCLES g_audio_period_cycles
#else
#define COMPOSER_CYCLES_PER_US 180u
#define AUDIO_PERIOD_CYCLES ((uint32_t)((128ull * 180000000ull) / 44100ull))
#endif
#define DWT_DEMCR  (*(volatile uint32_t *)0xE000EDFCu)
#define DWT_CTRL   (*(volatile uint32_t *)0xE0001000u)
#define DWT_CYCCNT (*(volatile uint32_t *)0xE0001004u)
#define FPCCR      (*(volatile uint32_t *)0xE000EF34u)

#ifdef SIM_BUILD
/* The sim runner executes this app on the PC.  DWT/SCB are board registers;
 * keep the same source but route the counters to ordinary memory.  The
 * storage is defined once in main.c so every translation unit shares it. */
extern uint32_t g_sim_dwt;
extern uint32_t g_sim_fpccr;
#undef DWT_DEMCR
#undef DWT_CTRL
#undef DWT_CYCCNT
#undef FPCCR
#define DWT_DEMCR   g_sim_dwt
#define DWT_CTRL    g_sim_dwt
#define DWT_CYCCNT  g_sim_dwt
#define FPCCR       g_sim_fpccr

typedef struct {
    volatile uint32_t SCB_ICSR;
    volatile uint32_t SCB_SHPR3;
} sim_scb_t;
extern sim_scb_t g_sim_scb;
#undef SystemControl
#define SystemControl (&g_sim_scb)
#endif

/* UI step shadows, undo and clipboard live in SDRAM: SRAM holds the reverb
 * tank.  The attribute stays on the definitions. */
#define UI_SDRAM __attribute__((section(".sdram_bss"), aligned(16)))

/* Big Type page IDs, in the same order as the Big Type design set (01..39). */
enum {
    BT_PAGE_REST = 0,
    BT_PAGE_TURN,
    BT_PAGE_TRACKS,
    BT_PAGE_KIT,
    BT_PAGE_STEP,
    BT_PAGE_MIX,
    BT_PAGE_SHATTER,
    BT_PAGE_FM_ALGO,
    BT_PAGE_FM_OP,
    BT_PAGE_WAVETABLE,
    BT_PAGE_SAMPLE_WAVE,
    BT_PAGE_SAMPLE_SLICE,
    BT_PAGE_SAMPLE_AMP,
    BT_PAGE_KIT_SLOT,
    BT_PAGE_SEQ_GEN,
    BT_PAGE_SEQ_CHANCE,
    BT_PAGE_SEQ_AUTO,
    BT_PAGE_SEQ_SONG,
    BT_PAGE_MOD,
    BT_PAGE_TEMPO,
    BT_PAGE_TRACK_FX,
    BT_PAGE_LIQUID_FX,
    BT_PAGE_SENDS,
    BT_PAGE_PROJECT,
    BT_PAGE_SAVING,
    BT_PAGE_OUTPUT,
    BT_PAGE_MIDI,
    BT_PAGE_BOOT,
    BT_PAGE_CONFIRM,
    BT_PAGE_CPU_WARN,
    BT_PAGE_SAMPLE_LOAD,
    BT_PAGE_STEP_EDIT,
    BT_PAGE_STEP_PAGE,
    BT_PAGE_PAT_LENGTH,
    BT_PAGE_RECORD,
    BT_PAGE_RECORD_ARMED,
    BT_PAGE_PRINT_CONFIRM,
    BT_PAGE_PRINT_PROGRESS,
    BT_PAGE_KIT_STEP,
    BT_PAGE_TOAST,
    BT_PAGE_COUNT
};

/* Master volume.  Applied after engine_render in the audio callback; the
 * default is deliberately quiet and the cap keeps a full-scale engine well
 * below the codec's maximum. */
#define MASTER_DEFAULT 0.25f
#define MASTER_MAX     0.80f
#define MASTER_STEP    0.02f

#define FX_TRK_VALUE_COUNT (FX_MAX_TRACKS * FX_PARAM_TRK_COUNT)

/* UX v2: the full 15-knob map shows only while Shift is held.  A Shift combo
 * (any other key, pad, the encoder or a knob) cancels it for that hold, so it
 * never hides the page the combo is acting on. */
#define U1_SHIFT_MAP_DELAY_MS 350u

/* Choice popup state (the AUTOM pickers). */
typedef enum {
    U1_CH_NONE = 0,
    U1_CH_AUTOM_DEST
} u1_choice_kind_t;

typedef struct {
    uint8_t active;
    uint8_t kind;
    int16_t count;
    int16_t cursor;
    int8_t  target_track;
} u1_choice_state_t;

/* Recording, Looper & Undo/Redo. */
typedef struct {
    uint8_t active;
    uint8_t track;
    uint8_t pitch;
    uint8_t pad;
    uint32_t start_abs_tick;
    uint32_t start_note_tick;
} u3_live_note_t;

typedef enum {
    U4_OV_NONE = 0,
    U4_OV_MASTER,
    U4_OV_PROJECT,
    /* 3 (SETTINGS) and 6 (MACRO) are retired.  The five column-18 settings
     * modes replaced the single SETTINGS screen; 7 (MACRO) and
     * 8 (old CLIPS) are retired too. */
    U4_OV_MOD = 6,      /* the MOD pin-matrix page (ui_mod.c)            */
    U4_OV_TEXTENTRY = 9,
} u4_overlay_t;

typedef struct {
    void (*enter)(ui_ctx_t *c);
    void (*pad)(ui_ctx_t *c, int row, int col, int vel, bool down);
    void (*button)(ui_ctx_t *c, int btn, bool down);
    void (*encoder)(ui_ctx_t *c, int delta);
    void (*draw)(ui_ctx_t *c);
    void (*leds)(ui_ctx_t *c, uint8_t led[8][16]);
} u4_mode_ops_t;

/* ------------------------------------------------ cross-module symbols --- */
/* Defined in main.c, used by the app_*.c modules.  Only what genuinely
 * crosses a translation unit is listed here. */

extern fat32_t g_fs;
extern cmd_ring_t g_cmd;
extern engine_t g_engine;
extern composer_ui_state_t g_u1;
extern int g_track;
extern int g_playing;
extern char g_status[40];
extern volatile uint32_t g_drops;
extern uint8_t g_proj_dirty;
/* Every project edit bumps this.  The live autosave saves when it moves and
 * leaves the card alone while it does not, so an idle instrument never
 * rewrites the project just because it is still dirty versus the named file. */
extern uint32_t g_proj_edit_gen;

static inline void proj_mark_dirty(void)
{
    g_proj_dirty = 1;
    g_proj_edit_gen++;
}
extern uint8_t g_track_armed[PROJ_TRACKS] UI_SDRAM;
extern ui_ctx_t g_ui_ctx;

extern void push_note(int track, int note, int velocity, int on);
extern void push_param(int track, int id, float value);
extern void master_set(float value);
extern void u4_clear_overlays(void);
extern void u4_sync_ui_ctx(int reset_hl);

/* app_samples.c */
extern volatile uint8_t g_sample_restore_pending;
extern const sample_lib_fs_t g_sample_fs;
extern const preset_lib_fs_t g_preset_fs;
extern void sample_restore_service(void);
/* TAPE RACK board backend (app_samples.c): install once at boot, then
 * the main loop services the sequential load queue. */
extern void u4_rack_backend_install(void);
extern void u4_rack_service(void);

/* app_sd.c */
extern seq_la_t g_la;
extern fx_t g_fx;
extern play_t g_play;
extern ses_t g_ses;
extern autom_win_t g_autom_win;
extern volatile int g_engine_hold;
extern volatile uint32_t g_seq_ack;
extern uint32_t g_seq_sent;
extern float g_fx_project_values[FX_PARAM_GLOB_COUNT];
extern volatile uint8_t g_fx_project_valid;
extern volatile uint8_t g_fx_reload_pending;
extern volatile uint8_t g_fx_cmd_sent;
extern const char *g_loop_op;
extern uint32_t g_ui_sent_sig;
extern uint8_t g_u1_project_overlay;
extern float g_u1_trk_base_vol[16];
extern char g_proj_path[32];
extern uint8_t g_project[PROJECT_CAP];
extern const char *const g_proj_swap_name[2];
extern char g_proj_swap_path[2][32];
extern uint8_t g_proj_swap_dirty[2];
extern uint8_t g_proj_swap_have[2];
extern int8_t g_proj_swap_cur;
extern uint8_t g_proj_swap_valid;
extern const ui_project_io_t s_u4_proj_io;

extern int mount_sd(void);
extern void project_v2_apply(void);
extern int save_active(void);
extern void save_service(void);
extern int save_project(void);
extern int proj_swap_apply(int is_redo);
extern int load_project(void);
extern int load_project_runtime(void);

/* Seamless project switch ("CUE") state and staging (app_sd.c). */
enum {
    CUE_IDLE = 0,
    CUE_READING,
    CUE_PARSING,
    CUE_SAMPLES,
    CUE_READY
};

typedef struct {
    uint8_t engine;
    uint16_t param_count;
    uint8_t voice_mode;
    float param[PROJ_PARAMS];
    float filter[PROJ_FILTER_PARAMS];
    uint8_t env_ext[PROJ_ENV_BYTES];
    float level;
    float pan;
} cue_track_snap_t;

extern uint8_t g_cue_file[PROJECT_CAP];
extern cue_track_snap_t g_cue_snap[PROJ_TRACKS] UI_SDRAM;
extern _Atomic uint8_t g_cue_ready;
extern _Atomic uint8_t g_cue_swapped;
extern uint8_t g_cue_have_ses;
extern int cue_begin(const char *path);
extern void cue_cancel(void);
extern int cue_state(void);
extern void cue_service(void);
extern const char *cue_path(void);
extern void cue_finish_main(void);
extern void set_boot_load(void);
extern void fx_setup(void);
extern int seq_cmd_push(uint8_t type, uint8_t scope, uint16_t a,
                        uint16_t b, float value);
extern void step_lookahead_refresh(uint32_t audio);
extern void u3_toast(const char *headline, const char *detail);
extern uint32_t u2_track_play_tick(int track);

/* app_leds.c */
extern void led_frame(void);
extern void led_frame_invalidate(void);
extern uint32_t g_led_inval_gen;
extern uint8_t g_led_dirty;
extern int g_step_page;
extern proj_project_t *g_ui_last_proj;

extern int track_type(void);
extern proj_pattern_t *u2_active_pattern(int track);
extern u4_overlay_t u4_active_overlay(void);
extern int u4_mode_ops(int mode, u4_overlay_t ov, u4_mode_ops_t *out);
extern frame_screen_t u1_frame_screen(void);
/* STEP lanes/PIANO with no generator: NEXT/PREV scroll the pads by a step. */
extern int u1_step_scrolls(void);
extern void u1_step_window_sync(void);
/* STEP PIANO view: scroll the rows by `rows` scale notes; 0 = not PIANO. */
extern int u1_piano_scroll(int rows);
extern void u1_page_key_repeat(uint32_t now);

/* app_screen.c */
extern volatile uint32_t g_audio_callbacks;
extern volatile uint32_t g_audio_frames;
extern volatile uint32_t g_audio_sum, g_audio_max;
/* Master-FX automation mailbox (W-14): the audio ISR writes the value in the
 * parameter's own units, the control context applies it. */
extern volatile float g_fxa_val[32];
extern volatile uint32_t g_fxa_dirty;
extern volatile float g_fxt_val[16][2];  /* track compressor automation */
extern volatile uint32_t g_fxt_dirty;
#if SOAK
/* Load/save progress marker in the libplay fault record (word 11), reported by
 * the stall detector after a hang: see usb_syslog.c. */
#define SOAK_STAGE(n) (*(volatile uint32_t *)(0x1FFF7FF0u + 44u) = (uint32_t)(n))
extern volatile uint32_t g_soak_st_cyc;
extern volatile uint32_t g_ph_worst[8];
extern volatile uint32_t g_eng_prof[4];
#else
#define SOAK_STAGE(n) ((void)0)
#endif
extern bt_value_takeover_t g_bt_takeover;
extern uint32_t g_bt_takeover_gen;
extern bt_toast_anim_t g_bt_toast;
extern volatile uint32_t g_control_count;
extern volatile uint32_t g_control_sum;
extern int g_display_fail;
extern int g_display_ok;
extern uint32_t g_display_probe_ms;
extern uint32_t g_display_recover_ms;
extern int g_fx_bypass;
extern volatile uint32_t g_fx_weight;
extern int g_last_note;
extern uint32_t g_loop_last, g_loop_max, g_loop_sum;
extern volatile float g_master;
extern uint32_t g_sec_n;
extern volatile uint32_t g_seq_late;
extern int g_shift;
extern uint32_t g_shift_ms;
extern int g_step_held;
extern u1_choice_state_t g_u1_choice;
extern int8_t g_u1_hl_knob;
extern uint8_t g_u1_hl_knob_shift;
extern ui_knob_slot_t g_u1_knob_slots[15];
extern int g_u1_master_overlay;
extern uint8_t g_u1_shift_map_block;
extern uint8_t g_u1_trk_comp_amt[PROJ_TRACKS];
extern uint32_t g_u3_toast_gen;
extern proj_lane_t g_u4_lane_clip;
extern ui_dl_t g_ui_dl;
extern int g_ui_page;
extern volatile uint32_t g_voices_peak;

/* screen telemetry read by main() */
extern int g_ui_ok;
extern uint32_t g_ui_sig;
extern uint32_t g_dl_words;
extern uint32_t g_dl_page;
extern uint32_t g_dl_dump[1024];
extern int32_t g_font_rc[UI_FONT_COUNT];
extern uint32_t g_font_retries;
extern uint32_t g_font_failures;
extern uint32_t g_font_ok_mask;
extern uint32_t g_font_bad_mask;
extern char g_font_status[96];
extern char g_font_line1[40];
extern char g_font_line2[40];
extern char g_font_line3[48];
extern char g_font_line4[128];

extern void bt_takeover_fire_ghost(const char *param, const char *value,
                                   const char *neigh, float norm,
                                   int has_ghost, float ghost_01);
extern void bt_takeover_fire(const char *param, const char *value,
                             const char *neigh, float norm);
extern int display_ready(void);
extern void screen_draw(void);
extern void ui_fonts_load(void);
extern int u1_shift_map_visible(uint32_t now);
extern void ui_build(void);
extern uint32_t ui_frame_sig(uint32_t now_ms);
extern void ui_send_start(uint32_t sig);
extern int ui_send_step(int max_cmds);
extern int ui_send_active(void);
extern void boot_screen(const char *stage);

extern float u1_clamp01(float x);
extern float u1_knob_current_norm(int knob, int shift);
extern void u1_knob_mode_slots(int shift, ui_knob_slot_t out[15]);
extern int u1_knob_board_live(void);

/* app_knobs.c */
extern volatile uint8_t g_metro_trigger;
extern volatile uint8_t g_metro_trigger_accent;
extern uint8_t g_pad_note[160] UI_SDRAM;
extern float g_u1_knob_pos[2][15] UI_SDRAM;
extern uint8_t g_u1_knob_caught[2][15] UI_SDRAM;
extern uint8_t g_u1_chord_pad_notes[8][16][5] UI_SDRAM;
extern uint8_t g_u1_chord_pad_n[8][16] UI_SDRAM;
extern int8_t g_u1_transpose[16] UI_SDRAM;
extern int8_t g_u1_finetune[16] UI_SDRAM;
extern composer_knob_wake_t g_u1_knob_wake[15] UI_SDRAM;
/* hal_millis() of the last key, pad, encoder or knob input (not commands). */
extern uint32_t g_user_input_ms;
extern composer_knob_wake_stats_t g_u1_wake_stats UI_SDRAM;
extern uint8_t g_u1_cue_level;
extern uint8_t g_u1_rand_amt;
extern uint8_t g_u1_rep_rate;
extern uint8_t g_u1_rep_feel;
extern float g_u1_trk_send_c[PROJ_TRACKS] UI_SDRAM;
extern uint16_t g_u2_drum_mute[16];
extern u3_live_note_t g_u3_live_notes[32] UI_SDRAM;
extern uint32_t g_u3_rng;
extern uint32_t g_u3_next_group_id;
extern uint32_t g_u3_rec_pass_id;
extern uint32_t g_u3_count_in_next_ms;
extern uint16_t g_u4_rec_touched[PROJ_TRACKS] UI_SDRAM;
extern uint32_t g_u4_rec_last_tick[PROJ_TRACKS][PROJ_LANES] UI_SDRAM;
extern uint8_t g_u4_rec_last_valid[PROJ_TRACKS][PROJ_LANES] UI_SDRAM;

extern const ui_knob_env_t s_k2_env;

extern void u1_apply_track_audibility(void);
extern void u1_apply_track_audibility_one(int track);
extern void u1_release_all_held_pads(void);
extern void u1_sync_project_state(void);
extern void u1_commit_staged_mutes(void);
extern void u1_push_fx_domain(int track, uint8_t domain, float value);
extern void u3_push_undo_pat(int track, const proj_pattern_t *before,
                             uint32_t group_id, const char *label);
extern void u3_push_undo_track(int track, uint32_t group_id, const char *label);
extern void u3_apply_undo_redo(int is_redo);
extern void u3_start_live_rec_pass(void);
extern void u3_stop_live_rec_pass(void);
extern void u3_start_transport_or_count_in(void);
extern void u3_tick_count_in(uint32_t now_ms);
extern void u3_rec_sweep_poll(void);
extern void u3_record_note_input(int tr, int note, int vel, int on);
extern void u3_record_autom(int tr, int kind, uint16_t addr, float norm_01);
extern int u1_knob_mode_turn(int knob, int delta_steps, int shift);
extern void u1_refresh_knob_catch(void);
extern void u1_apply_knob_turn(int knob, int shift, int delta_steps,
                               int fire_takeover, int is_ghost, float ghost_01);
extern void u1_encoder_takeover(int cell);
extern void knob_poll(void);

extern cmd_ring_t g_seq_cmd;
extern step_play_t *g_step_play;
extern volatile uint32_t g_pendsv_last_cycles;
extern float g_trk_fx_project_values[FX_TRK_VALUE_COUNT] UI_SDRAM;
extern volatile uint8_t g_trk_fx_project_valid;
extern volatile uint8_t g_trk_fx_cmd_sent;

/* app_fx.c */
typedef struct {
    float v[FX_PARAM_TRK_COUNT];
} u3_trkfx_blob_t;

extern int u3_fx_get(float *out, int cap);
extern int u3_fx_set(const float *v, int n, float bpm);
extern void u3_trkfx_get(int track, void *out, size_t cap);
extern void u3_trkfx_set(int track, const void *in, size_t size);
extern size_t proj_midi_get_cb(void *user, void *buf, size_t cap);
extern int proj_midi_set_cb(void *user, const void *buf, size_t len);
extern size_t proj_fx_get_cb(void *user, void *buf, size_t cap);
extern int proj_fx_set_cb(void *user, const void *buf, size_t len);
extern size_t proj_trkfx_get_cb(void *user, void *buf, size_t cap);
extern int proj_trkfx_set_cb(void *user, const void *buf, size_t len);
extern size_t proj_ui_get_cb(void *user, void *buf, size_t cap);
extern int proj_ui_set_cb(void *user, const void *buf, size_t len);
extern const ui_fxpage_sinks_t s_u11_fx_sinks;
extern const ui_sound_channel_sinks_t s_u8_channel_sinks;
extern void u8_sound_param_sink(void *user, int track, int id, float value);
extern void u8_sound_voice_sink(void *user, int track, int mode);
extern void u8_sound_engine_sink(void *user, int track, int type);
extern void u8_sound_note_sink(void *user, int track, int note, int vel, int on);
extern void u10_filter_set(void *user, int track, int id, float value);
extern float u10_filter_get(void *user, int track, int id);
extern int u4_ui_cmd_sink(void *user, int op, int a, int b, int c_flag,
                          float value);

/* control_pendsv.c */
extern void step_lookahead_refresh(uint32_t audio);
extern void u2_request_pat_sync(int track);
extern void control_pendsv(void);
extern void composer_pendsv_kick(void);
extern void composer_lane_bends_clear(void);
static inline int seq_cmd_push_raw(const cmd_t *c)
{
    if (!c) return -1;
    if (cmd_push(&g_seq_cmd, c) != 0) {
        g_drops++;
        return -1;
    }
    g_seq_sent++;
    composer_pendsv_kick();
    return 0;
}
extern void install_pendsv(void);
/* Block-prep pipeline (control_pendsv.c): work prepared ahead of the
 * audio ISR, run at the end of every control PendSV. */
extern block_prep_t g_block_prep;
extern void composer_block_prep_init(void);
extern int u1_nav_count(void);
extern int u1_core_knobs(void);

#ifdef SIM_BUILD
/* Board knob emulation state, owned by the sim build. */
extern uint16_t g_u1_sim_raw_a[15] UI_SDRAM;
extern uint8_t g_u1_sim_primed[15] UI_SDRAM;
#endif

/* app_input.c */
extern const ui_settings_sys_ops_t s_u4_settings_sys_ops;
extern void u4_settings_tempo_sink(void *user, float bpm);
extern void u4_settings_apply_prefs(void *user, int screen_brt, int led_brt);
extern void u1_choice_close(void);
extern void u1_nav_step(int dir);
extern void u1_nav_adjust(int detents, int is_push, int is_reset);
extern void select_track(int track);
extern void keypad_poll_limited(void);
extern void pad_event(const hal_event *ev);
extern void button_event(const hal_event *ev);
extern int mio_send(int port, const midi_msg_t *m);
extern void midi_io_service(void);
extern void midi_poll_all(void);

/* Input state owned by main.c, used by app_input.c. */
extern proj_pattern_t g_u3_tmp_pat UI_SDRAM;
extern uint8_t g_u1_mod_overlay UI_SDRAM;
extern int g_shift_down;
extern int g_shift_used;
extern uint8_t g_u1_key_held[2];
extern uint32_t g_u1_key_ms[2];
extern uint32_t g_u1_key_rep_ms[2];

extern void load_demo(void);
extern void composer_factory_reset(void);

extern const char *g_loop_max_op;
extern const char *g_loop_op;
extern uint32_t g_tap_ms[4] UI_SDRAM;
extern uint8_t g_tap_n;
extern volatile uint32_t g_audio_block;

#endif /* COMPOSER_INTERNAL_H */
