/* Moth composer: the playable firmware.
 *
 * Contexts:
 *   - audio: 32-frame engine renders, the sequencer pump/drain, the command
 *     rings and the master gain;
 *   - main: pads, knobs, buttons, encoder, screen, LEDs, USB/MIDI and SD.
 *
 * The sequencer tail runs in the audio callback, the path proven on the
 * board.  A PendSV control context hung an early build at audio start.
 *
 * The only libplay calls in this repository live in this app.
 */
#include "composer_internal.h"
#include "usb_syslog.h"
#include "mod_view.h"
#include "boot_order.h"
#include "step_lane.h"
#include "step_play.h"
#include "main_sched.h"
#include "mod_audio.h"
#include "engine/engines/fm.h"
#include "autom_apply.h"
#if defined(COMPOSER_INPUT_SURVEY)
/* Temporary physical-control survey. Hardware access remains in libplay. */
static uint32_t survey_last_event_ms;
static uint32_t survey_next_status_ms;
static uint32_t survey_keypad_start_ms;
char g_survey_status[48];
char g_survey_error[48];
char g_survey_event[48];
char g_survey_knob[48];
char g_survey_mux[48];

static void survey_toast(const char *kind, unsigned id, unsigned value)
{
    char *target = kind[0] == 'K' || kind[0] == 'E' ?
                   g_survey_knob : g_survey_event;
    ui_snprintf(target, 48u, "%s %u VALUE %u", kind, id, value);
    survey_last_event_ms = hal_millis();
}
#endif
uint32_t g_core_cycles_per_us;
uint32_t g_audio_period_cycles;

#ifdef SIM_BUILD
#include "sim_harness.h"
/* Shared with every app_*.c through composer_internal.h. */
uint32_t g_sim_dwt;
uint32_t g_sim_fpccr;

/* The sim backend owns the EVE; these board probes are no-ops. */
int hal_display_check(void) { return 1; }
int hal_display_recover(void) { return 0; }
#endif

static int cpu_meters_init(void)
{
    g_core_cycles_per_us = hal_cpu_cycles_per_us();
    if (g_core_cycles_per_us == 0u) return -1;
    g_audio_period_cycles = (uint32_t)((128ull *
        g_core_cycles_per_us * 1000000ull) / 44100ull);
    hal_cpu_cycle_counter_start();
    hal_cpu_fp_lazy_enable();
    return 0;
}

/* ------------------------------------------------------------ SRAM_L --- */

/* Speed condition: the engine render path runs from SRAM_L.  The link
 * script puts .ramfunc at 0x1FFF0800 (below libplay's boot record), so the
 * startup cannot copy it itself; do it here, before engine_init() and
 * before the first engine call.  Copied in 1 KiB chunks with the chunk
 * index in hal_debug_sub, exactly as the board bench proved. */
extern uint32_t __ramfunc_start[], __ramfunc_end[], __ramfunc_load[];
extern uint32_t __ramfunc_hi_start[], __ramfunc_hi_end[], __ramfunc_hi_load[];

#ifndef SIM_BUILD
ENGINE_RAMFUNC __attribute__((noclone)) static uint32_t sram_probe(uint32_t x)
{
    return x * 3u + 1u;
}
#endif /* !SIM_BUILD */

#ifndef SIM_BUILD
static int ramfunc_copy(void)
{
    size_t total = (size_t)((uintptr_t)__ramfunc_end - (uintptr_t)__ramfunc_start);
    uint8_t *dst = (uint8_t *)__ramfunc_start;
    const uint8_t *src = (const uint8_t *)__ramfunc_load;
    size_t off = 0;
    uint32_t bad = 0;
    size_t i;

    hal_debug_stage = 0x60;
    hal_debug_sub = 0;
    hal_debug_stage = 0x61;
    while (off < total) {
        size_t n = total - off;

        if (n > 1024u) n = 1024u;
        hal_debug_sub = (uint8_t)(off >> 10);
        memcpy(dst + off, src + off, n);
        off += n;
    }
    __asm volatile("dsb 0xf" ::: "memory");
    __asm volatile("isb 0xf" ::: "memory");
    hal_debug_stage = 0x62;
    hal_debug_sub = 0;

    for (i = 0; i < total / 4u; i++)
        if (((const uint32_t *)dst)[i] != ((const uint32_t *)src)[i]) bad++;
    hal_debug_sd[0] = bad;
    if (bad) {
        hal_debug_stage = 0xE2;
        return -1;
    }
    hal_debug_stage = 0x63;
    {
        volatile uint32_t probe_in = 7u;

        if (sram_probe(probe_in) != 22u) {
            hal_debug_stage = 0xE3;
            return -1;
        }
    }
    return 0;
}
#endif /* !SIM_BUILD */

/* sub_prepare and its helpers live above the boot record.  Copy and verify
 * exactly like .ramfunc; the debug word is hal_debug_sd[1]. */
#ifndef SIM_BUILD
static int ramfunc_hi_copy(void)
{
    size_t total = (size_t)((uintptr_t)__ramfunc_hi_end - (uintptr_t)__ramfunc_hi_start);
    uint8_t *dst = (uint8_t *)__ramfunc_hi_start;
    const uint8_t *src = (const uint8_t *)__ramfunc_hi_load;
    size_t off = 0;
    uint32_t bad = 0;
    size_t i;

    hal_debug_stage = 0x64;
    hal_debug_sub = 0;
    while (off < total) {
        size_t n = total - off;

        if (n > 1024u) n = 1024u;
        hal_debug_sub = (uint8_t)(off >> 10);
        memcpy(dst + off, src + off, n);
        off += n;
    }
    __asm volatile("dsb 0xf" ::: "memory");
    __asm volatile("isb 0xf" ::: "memory");
    hal_debug_stage = 0x65;
    hal_debug_sub = 0;

    for (i = 0; i < total / 4u; i++)
        if (((const uint32_t *)dst)[i] != ((const uint32_t *)src)[i]) bad++;
    hal_debug_sd[1] = bad;
    if (bad) {
        hal_debug_stage = 0xE4;
        return -1;
    }
    return 0;
}
#endif /* !SIM_BUILD */

/* ---- SDRAM pools ------------------------------------------------------- */

/* Audio bring-up telemetry: an early board image proved the DMA ran while nothing
 * played, so the next read must say how often audio started and how the amp
 * line was driven, and how many sequencer events reached the engine. */
static uint32_t g_boot_order_error;

#ifndef SIM_BUILD
/* Moth's linker script gives sequencer and sample state two NOLOAD windows. libplay's
 * startup clear covers .sdram_bss only, so without this the project window
 * and the 12 MB sample pool start as whatever SDRAM held at power-up:
 * lane cells, page grants, the undo slots and the sample bank were read
 * before anything defaulted them.  In-order word stores. */
extern uint32_t _sproject_bss[], _eproject_bss[];
extern uint32_t _ssample_bss[], _esample_bss[];

static void sdram_pool_zero(void)
{
    volatile uint32_t *p;

    for (p = _sproject_bss; (uintptr_t)p < (uintptr_t)_eproject_bss; p++) *p = 0u;
    for (p = _ssample_bss; (uintptr_t)p < (uintptr_t)_esample_bss; p++) *p = 0u;
    __asm volatile("dsb 0xf\n isb 0xf" ::: "memory");
}
#else
static void sdram_pool_zero(void) { }
#endif

/* One place that starts audio and one that drives the amp, so the debug
 * block can prove how many times each happened. */
static void composer_audio_start(hal_audio_cb cb)
{
    hal_audio_start(cb);
}

static void composer_audio_amp(int on)
{
    hal_audio_amp(on);
}


/* Hot audio state lives in SRAM_U (.bss, zeroed by startup): the render path
 * touches every voice every block, and a board benchmark measured SDRAM voice state at
 * about 2.3x the SRAM cost.  The large, cold structures stay in SDRAM.
 * g_la is now compact enough (int16 tables / lock snapshots) to join it:
 * only seq_la_audio_block() and seq_la_drain() touch it from audio. */
engine_t g_engine __attribute__((aligned(16)));
seq_la_t g_la __attribute__((section(".sdram_bss"), aligned(16)));
static seq_out_state_t g_out_state __attribute__((aligned(16)));

void composer_lane_bends_clear(void)
{
    seq_out_lane_bends_clear(&g_out_state);
}
/* Block-rate MOD application state: once per 32-frame block. */
mod_audio_t g_mod_audio __attribute__((aligned(16)));
static uint32_t mod_cycles_now(void) { return hal_cpu_cycles(); }
step_play_t *g_step_play;
uint8_t g_track_armed[PROJ_TRACKS] UI_SDRAM;

/* The lookahead tick hook runs in the control context for every produced
 * block; pass the live project so a loaded/set-swapped project is rebound
 * without any extra command. */
static void step_play_hook(void *user, seq_la_t *la, uint32_t block,
                           uint32_t tick)
{
    (void)user;
    step_play_run(g_step_play, la, proj_get(), block, tick);
}
/* FX state is small and hot: SRAM.  Reverb/delay lines are ~436 KB: SDRAM. */
fx_t g_fx __attribute__((aligned(16)));

/* The session engine (model/session.c) and its boundary hooks.  The handoff
 * hook only sets the lock-free CUT request; the audio thread applies the
 * 5 ms fade and flush at a block boundary. */
extern ses_t g_ses;
static void ses_hook_tail_cut(void *user, uint32_t frames)
{
    (void)user;
    fx_tail_request(&g_fx.tail, frames);
}
static const ses_hooks_t s_ses_hooks = {
    NULL,               /* bind: the clip -> note binding lands separately */
    ses_hook_tail_cut,
    NULL
};
static fx_lines_t g_fx_lines __attribute__((section(".sdram_bss"), aligned(16)));
int g_fx_bypass;
static volatile int g_diag_force_tap;
volatile uint32_t g_fx_weight;
/* Runtime project load: the audio callback must not read the half-swapped
 * engine/sequencer state.  Set before project_file_load(), clear after. */
volatile int g_engine_hold;
uint8_t g_project[PROJECT_CAP] __attribute__((section(".sdram_bss"), aligned(16)));

fat32_t g_fs __attribute__((section(".sdram_bss"), aligned(16)));
cmd_ring_t g_cmd;
/* The control ring is written only by PendSV and read only by PendSV. */
cmd_ring_t g_seq_cmd __attribute__((section(".sdram_bss"), aligned(16)));
volatile uint32_t g_seq_ack;
uint32_t g_seq_sent;
volatile uint32_t g_audio_block;
volatile uint32_t g_audio_frames;
/* Automation window: SRAM (fast, small) evaluated once per audio block.
 * Launch state: SDRAM, control context only. */
autom_win_t g_autom_win;
play_t g_play __attribute__((section(".sdram_bss"), aligned(16)));
/* Project master-FX staging (audio-owned values are applied by cmd). */
float g_fx_project_values[FX_PARAM_GLOB_COUNT] __attribute__((section(".sdram_bss"), aligned(8)));
volatile uint8_t g_fx_project_valid;
float g_trk_fx_project_values[FX_TRK_VALUE_COUNT]
    __attribute__((section(".sdram_bss"), aligned(8)));
volatile uint8_t g_trk_fx_project_valid;
volatile uint8_t g_trk_fx_cmd_sent;
volatile uint8_t g_fx_reload_pending;
volatile uint8_t g_fx_cmd_sent;
/* Metronome: audio-owned click state + main-loop trigger flags. */
static metro_t g_metro;
volatile uint8_t g_metro_trigger;
volatile uint8_t g_metro_trigger_accent;
static volatile uint8_t g_metro_on;
static metro_play_t g_metro_play;
volatile uint32_t g_control_count;
volatile uint32_t g_seq_late;
volatile uint32_t g_drops;
volatile uint32_t g_audio_sum, g_audio_max;
volatile float g_fxa_val[32];
volatile uint32_t g_fxa_dirty;
volatile float g_fxt_val[FX_MAX_TRACKS][2];
volatile uint32_t g_fxt_dirty;
#if SOAK
volatile uint32_t g_soak_st_cyc;
#endif
volatile uint32_t g_control_sum;
volatile uint32_t g_pendsv_last_cycles;
volatile uint32_t g_voices_peak;

uint32_t g_sec_n;
uint32_t g_loop_last, g_loop_max, g_loop_sum;
const char *g_loop_op = "IDLE";
const char *g_loop_max_op = "IDLE";

static volatile uint32_t g_guard_count;
#if P2_DIAG
static volatile int g_overload;
#endif

/* The full voice/FX model may use 85 % of one sample period at
 * 180 MHz / 44.1 kHz: 3469 cycles/sample of the 4081 available.  A board
 * test at 95 % overloaded the callback, so the ceiling stays at the tested
 * 85 %.  The measured CPU guard below is still the real deadline
 * protection; this is only the ceiling its estimator may recover to. */
#ifndef P1_VOICE_BUDGET
#define P1_VOICE_BUDGET ((AUDIO_PERIOD_CYCLES * 85u) / (128u * 100u))
#endif
/* Hard runtime cap: never more than 20 voices at once, regardless of the
 * budget.  At 26 voices JAZZTRONIC's worst callback reached 126 %, so the
 * extra voices were not free; this is the release-safe ceiling. */
#ifndef P1_MAX_VOICES
#define P1_MAX_VOICES   20
#endif

/* The static FX weights are worst-case board measurements.  On JAZZTRONIC
 * the table reserved 36 % of the period while the FX actually used 14 %.
 * rt/cpu_guard.h reserves a third of the table (CPU_GUARD_FX_DIV) and lets
 * the measured ratio and the guard account for the rest.
 *
 * P1_CPU_GUARD=0 removes the adaptive cuts for a test image: the voice
 * budget stays at P1_VOICE_BUDGET and the engine is allowed to use it.  The
 * default image keeps the guard. */
#ifndef P1_CPU_GUARD
#define P1_CPU_GUARD 1
#endif

/* The master default is 25 % for safety: 16 tracks with factory presets
 * keep headroom before the final hard clip. */
#define P2_MASTER_MAKEUP 2.0f

/* Adaptive CPU guard.  The budget weights come from a board benchmark (an -O3, SRAM_L
 * build); the composer image's real per-voice cost differs, so the weighted budget
 * alone can admit more voices than the CPU renders.  The guard measures the
 * callback and trades voices for deadline safety:
 *   - a smoothed callback load over GUARD_HIGH cuts the budget by 1/8;
 *   - three consecutive callbacks over GUARD_OVER also cut, so a short
 *     burst that the EMA has not caught yet still protects the deadline;
 *   - one callback over GUARD_PANIC cuts immediately;
 *   - after a cut the budget holds for GUARD_HOLD callbacks, then climbs
 *     by 1/16 every GUARD_STEP callbacks while the smoothed load is under
 *     GUARD_LOW, up to P1_VOICE_BUDGET.
 * New voices are refused or stolen under the lower budget, so the overload
 * drains within a few notes instead of starving PendSV and the main loop. */
/* The policy and its thresholds live in rt/cpu_guard.h so the host test can
 * drive every branch; this file only feeds it cycles and applies the budget. */
static volatile uint32_t g_budget;
static cpu_guard_t g_cpu_guard;
static volatile uint32_t g_cpu_load_pct;   /* telemetry: smoothed load */
static volatile uint32_t g_cpu_warn_flag;  /* main loop shows the status */
static uint32_t g_cpu_warn_ms;
#ifndef SIM_BUILD
static watchdog_t g_audio_watchdog;
static uint32_t g_audio_wdt_resets;
static uint32_t g_ctrl_watchdog_ms;
#endif

int g_track;
int g_ui_page;
uint32_t g_ui_sent_sig;
int g_shift;
int g_shift_down;
int g_shift_used;
uint32_t g_shift_ms;
int g_playing;
uint8_t g_pad_note[160] UI_SDRAM;
char g_status[40];


bt_value_takeover_t g_bt_takeover;
uint32_t g_bt_takeover_gen;
int g_last_note = -1;

int track_type(void);
proj_pattern_t *u2_active_pattern(int track);

/* STEP page cursor state. */
int g_step_page;
int g_step_held;

/* UI state: large buffers in SDRAM, zero extra fast RAM usage. */
composer_ui_state_t g_u1 UI_SDRAM;
float g_u1_knob_pos[2][15] UI_SDRAM;
uint8_t g_u1_knob_caught[2][15] UI_SDRAM;
float g_u1_trk_base_vol[16] UI_SDRAM;
uint8_t g_u1_chord_pad_notes[8][16][5] UI_SDRAM;
uint8_t g_u1_chord_pad_n[8][16] UI_SDRAM;
#ifdef SIM_BUILD
uint16_t g_u1_sim_raw_a[15] UI_SDRAM;
uint8_t g_u1_sim_primed[15] UI_SDRAM;
#endif
int8_t g_u1_transpose[16] UI_SDRAM;
int8_t g_u1_finetune[16] UI_SDRAM;
int g_u1_master_overlay;
uint8_t g_u1_project_overlay;
uint8_t g_u1_mod_overlay UI_SDRAM;
uint8_t g_proj_dirty;
uint32_t g_proj_edit_gen;
char g_proj_path[32] UI_SDRAM;   /* main() sets PROJECT_PATH: NOLOAD */
/* Project-operation undo: one snapshot of the whole session before the
 * last NEW/LOAD.  Two slots let undo and redo swap without a 500 KB entry in
 * the 32-step edit ring. */
const char *const g_proj_swap_name[2] = {
    "UNDO_A.UND", "UNDO_B.UND"
};
char g_proj_swap_path[2][32] UI_SDRAM;
uint8_t g_proj_swap_dirty[2];
uint8_t g_proj_swap_have[2];
int8_t g_proj_swap_cur = -1;
uint8_t g_proj_swap_valid;
uint8_t g_u1_key_held[2];
uint32_t g_u1_key_ms[2];
uint32_t g_u1_key_rep_ms[2];
int8_t g_u1_hl_knob = -1;
uint8_t g_u1_hl_knob_shift;
composer_knob_wake_t g_u1_knob_wake[15] UI_SDRAM;
uint32_t g_user_input_ms;
composer_knob_wake_stats_t g_u1_wake_stats UI_SDRAM;
uint8_t g_u1_shift_map_block UI_SDRAM;
ui_knob_slot_t g_u1_knob_slots[15] UI_SDRAM;
uint8_t g_u1_cue_level;
uint8_t g_u1_rand_amt;
uint8_t g_u1_rep_rate;
uint8_t g_u1_rep_feel;
uint32_t g_tap_ms[4] UI_SDRAM;
uint8_t g_tap_n;

/* STEP mode state (SDRAM, zero fast-RAM growth). */
u1_choice_state_t g_u1_choice UI_SDRAM;
uint8_t g_u1_trk_comp_amt[PROJ_TRACKS] UI_SDRAM;
/* Display mirror of each track's send C level (the audio value lives in
 * g_fx.trk_sends[].send_c, set via CMD_DOMAIN_SEND_C). */
float g_u1_trk_send_c[PROJ_TRACKS] UI_SDRAM;
uint16_t g_u2_drum_mute[16];

/* Recording, Looper & Undo/Redo state (SDRAM, zero fast-RAM growth). */
bt_toast_anim_t g_bt_toast UI_SDRAM;
u3_live_note_t g_u3_live_notes[32] UI_SDRAM;
proj_pattern_t g_u3_tmp_pat UI_SDRAM;
uint32_t g_u3_toast_gen;
uint32_t g_u3_rng;
uint32_t g_u3_next_group_id;
uint32_t g_u3_rec_pass_id;
uint32_t g_u3_count_in_next_ms;

/* AUTOM state & shared mode dispatch (SDRAM, 0 B fast RAM). */
proj_lane_t g_u4_lane_clip UI_SDRAM;
uint16_t g_u4_rec_touched[PROJ_TRACKS] UI_SDRAM;
uint32_t g_u4_rec_last_tick[PROJ_TRACKS][PROJ_LANES] UI_SDRAM;
uint8_t g_u4_rec_last_valid[PROJ_TRACKS][PROJ_LANES] UI_SDRAM;
ui_ctx_t g_ui_ctx UI_SDRAM;
ui_dl_t g_ui_dl UI_SDRAM;
proj_project_t *g_ui_last_proj;

/* The transport tick the STEP view draws its playhead from, 0 when the
 * transport is stopped, so every track starts from the same place.  The
 * lane view maps it onto the track's own steps and zoom. */
UI_SIZE uint32_t u2_track_play_tick(int track)
{
    (void)track;
    return g_playing ? g_la.seq.tick : 0u;
}

proj_pattern_t *u2_active_pattern(int track)
{
    proj_project_t *p = proj_get();
    proj_track_t *pt = proj_track(p, track);

    if (!pt) return NULL;
    return proj_pattern(p, track, (int)pt->active);
}


/* The EVE can stop answering after a long session.  A dead display must not
 * hold the main loop in the command-list waits; probe it and skip pages. */
int g_display_ok = 1;
uint32_t g_display_probe_ms;
int g_display_fail;
uint32_t g_display_recover_ms;


volatile float g_master = MASTER_DEFAULT;
static float g_master_gain = MASTER_DEFAULT;   /* audio context only */

volatile uint32_t g_audio_callbacks;

#ifndef SIM_BUILD
#define APP_RAMFUNC_HI __attribute__((section(".ramfunc_hi")))
#else
#define APP_RAMFUNC_HI
#endif

APP_RAMFUNC_HI static void audio_cb(float *left, float *right, size_t frames);

int seq_cmd_push(uint8_t type, uint8_t scope, uint16_t a,
                        uint16_t b, float value);

/* ------------------------------------------------------------- commands --- */


APP_RAMFUNC_HI __attribute__((optimize("Os"))) static void apply_cmd(const cmd_t *c)
{
    switch (c->type) {
    case CMD_NOTE_ON:
#ifdef MOD_DEST_COUNT
        mod_note_on(c->scope & 15u);
#endif
#ifdef SIM_BUILD
        sim_harness_note(c->scope, c->a, (int)c->value, 1);
#endif
        (void)engine_note_on(&g_engine, c->scope, c->a,
                             c->value * (1.0f / 127.0f));
        fx_duck_notify_note_on(&g_fx, c->scope, 0u);
        break;
    case CMD_NOTE_OFF:
#ifdef MOD_DEST_COUNT
        mod_note_off(c->scope & 15u);
#endif
#ifdef SIM_BUILD
        sim_harness_note(c->scope, c->a, 0, 0);
#endif
        engine_note_off(&g_engine, c->scope, c->a);
        break;
    case CMD_PARAM_SET:
        if (c->domain == 1) {
            engine_set_volume(&g_engine, c->scope, c->value);
        } else if (c->domain == 2) {
            engine_set_pan(&g_engine, c->scope, c->value);
            if (c->scope < FX_MAX_TRACKS)
                g_fx.trk_sends[c->scope].pan = c->value;
        } else if (c->domain == 3) {
            if (c->scope < FX_MAX_TRACKS)
                g_fx.trk_sends[c->scope].send_a = c->value;
        } else if (c->domain == 4) {
            if (c->scope < FX_MAX_TRACKS)
                g_fx.trk_sends[c->scope].send_b = c->value;
        } else if (c->domain == CMD_DOMAIN_SEND_POST) {
            if (c->scope < FX_MAX_TRACKS)
                g_fx.trk_sends[c->scope].post_fader = c->value >= 0.5f ? 1u : 0u;
        } else if (c->domain == CMD_DOMAIN_ALL_OFF) {
            engine_track_all_notes_off(&g_engine, c->scope);
        } else if (c->domain == CMD_DOMAIN_FILTER) {
            engine_filter_param(&g_engine, c->scope, c->a, c->value);
        } else if (c->domain == CMD_DOMAIN_FX ||
                   c->domain == CMD_DOMAIN_TRACK_COMP) {
            /* Prepared in the control context; a stray command is
             * ignored in the audio ISR. */
        } else {
            engine_param(&g_engine, c->scope, c->a, c->value);
        }
        break;
    case CMD_ENGINE:
#if SOAK
        {
            uint32_t st0 = hal_cpu_cycles();

            engine_set_type(&g_engine, c->scope, c->a);
            g_soak_st_cyc = hal_cpu_cycles() - st0;       /* W-09: what the switch costs */
        }
#else
        engine_set_type(&g_engine, c->scope, c->a);
#endif
        break;
    case CMD_VOICE_MODE:
        /* MONO only caps the live track; POLY restores the base
         * polyphony stored in the engine track. */
        engine_set_polyphony(&g_engine, c->scope,
                             c->a ? 1 :
                             engine_polyphony_base(&g_engine, c->scope));
        break;
    case CMD_TRACK_SNAPSHOT:
        if (c->scope < PROJ_TRACKS) {
            int t = c->scope;
            const cue_track_snap_t *sn = &g_cue_snap[t];
            int i;

            if (g_engine.tracks[t].type != sn->engine)
                engine_set_type(&g_engine, t, sn->engine);
            for (i = 0; i < (int)sn->param_count && i < PROJ_PARAMS; i++)
                engine_param(&g_engine, t, i, sn->param[i]);
            engine_filter_apply(&g_engine, t, sn->filter);
            if (sn->engine == (uint8_t)engine_type_find("fm")) {
                if (fm_env_import(t, sn->env_ext, PROJ_ENV_BYTES) != 0)
                    fm_env_reset(t);
            } else if (sn->engine == (uint8_t)engine_type_find("wavetable")) {
                if (wt_env_import(t, sn->env_ext, PROJ_ENV_BYTES) != 0)
                    wt_env_reset(t);
            } else if (sn->engine == (uint8_t)engine_type_find("sample")) {
                if (smp_env_import(t, sn->env_ext, PROJ_ENV_BYTES) != 0)
                    smp_env_reset(t);
            }
            engine_set_volume(&g_engine, t, sn->level);
            engine_set_pan(&g_engine, t, sn->pan);
            engine_set_polyphony(&g_engine, t,
                                 sn->voice_mode ? 1 :
                                 engine_polyphony_base(&g_engine, t));
            engine_flush_params(&g_engine);
        }
        break;
    default:
        break;
    }
}

UI_SIZE void push_note(int track, int note, int velocity, int on)
{
    cmd_t c;

    if (note < 0 || note > 127) return;
    if (on && track >= 0 && track < PROJ_TRACKS && !g_track_armed[track]) return;
    if (on) g_last_note = note;
    memset(&c, 0, sizeof c);
    c.type = on ? CMD_NOTE_ON : CMD_NOTE_OFF;
    c.scope = (uint8_t)track;
    c.a = (uint16_t)note;
    c.value = (float)(on ? velocity : 0);
    if (cmd_push(&g_cmd, &c) != 0) g_drops++;
}

UI_SIZE void push_param(int track, int id, float value)
{
    cmd_t c;

    memset(&c, 0, sizeof c);
    c.type = CMD_PARAM_SET;
    c.scope = (uint8_t)track;
    c.a = (uint16_t)id;
    c.value = value;
    if (cmd_push(&g_cmd, &c) != 0) g_drops++;
    /* Selecting a sample on SOUND / TAPE RACK sets the STEP brush for new
     * steps without altering already-placed steps on the grid. */
    if (id == SMP_PARAM_SAMPLE && track >= 0 && track < 16 &&
        composer_is_sample_track(g_engine.tracks[track].type)) {
        step_lane_set_sample_brush(track, (int)(value + 0.5f) + 1);
    }
}

/* Master FX page edits: CMD_PARAM_SET(domain FX, scope global) -> the
 * control context prepares the shadow; the audio syncs at block start. */
/* Project save/load -> the SOUND bank and the MIDI settings.  The
 * model stays UI-independent; main installs these adapters at boot. */
UI_SIZE static int proj_preset_get_cb(void *user, int track, int slot,
                              proj_preset_t *out)
{
    (void)user;
    return ui_sound_bank_get(track, slot, out);
}

UI_SIZE static int proj_preset_set_cb(void *user, int track, int slot,
                              const proj_preset_t *in)
{
    (void)user;
    return ui_sound_bank_set(track, slot, in);
}


/* ---------------------------------------------------------------- fx ----- */

/* Automation playback adapter: the shared core (autom_apply.h) turns a lane
 * destination into the same parameter writes the UI uses.  Runs once per
 * 32-frame audio block from the audio context, fed by the SRAM window (no
 * SDRAM lane walk).  Master-FX and compressor writes go to the control
 * context through g_fxa_* / g_fxt_*. */
APP_RAMFUNC_HI static void autom_apply(void *user, int track, int kind, uint16_t addr,
                        float value)
{
    static const autom_apply_ctx_t cx = {
        &g_engine, &g_fx, g_fxa_val, &g_fxa_dirty, g_fxt_val, &g_fxt_dirty,
        &g_out_state
    };
    int cc = 0;
    int r;

    (void)user;
    r = autom_apply_core(&cx, track, kind, addr, value, &cc);
    if (r == AUTOM_APPLY_MIDI_CC) {
        midi_io_send_cc(track, (int)addr, cc);
    } else if (r == AUTOM_APPLY_CONTROL) {
#ifndef SIM_BUILD
        hal_pendsv_request();
#endif
    }
}

#if SOAK
volatile uint32_t g_ph_worst[8];    /* dt, pre, render, gain, master, tail, bus, mod */
static uint32_t s_ph_t, s_ph_acc[8], s_ph_bus, s_ph_mod;
static void ph_bus_add(uint32_t c);
#endif

static __attribute__((noinline)) const float *fx_bus_process_track(
    fx_t *fx, int track, const float *bus, uint32_t frames)
{
    static float s_fx_work[FX_BLOCK_FRAMES];
    static const float s_zero_sc[FX_BLOCK_FRAMES];

    for (uint32_t i = 0; i < frames; i++) {
        s_fx_work[i] = bus[i];
    }
    if (fx->trk_ins[track].type != FX_INS_OFF) {
        fx_insert_process_track(&fx->trk_ins[track], s_fx_work, frames);
    }
    if (fx->trk_comp[track].enabled) {
        fx_track_comp_t *comp = &fx->trk_comp[track];
        const float *sc = NULL;

        if (comp->mode == FX_COMP_MODE_COMP &&
            comp->sc_source == FX_COMP_SC_TRACK) {
            sc = engine_render_bus((int)comp->sc_track_idx);
            if (!sc) sc = s_zero_sc;
        }
        fx_track_duck_process_sc(comp, s_fx_work, sc, frames);
    }
    return s_fx_work;
}

/* Called by engine_render for each used track bus, after the track filter and
 * before the dry mix.  Inserts and ducker run into s_fx_work so the shared
 * bus stays unmodified for external sidechains and pre-FX sends. */
static FX_RAMFUNC_HI void fx_bus_mix(void *user, int track, const float *bus,
                                  float *left, float *right, uint32_t frames,
                                  float gl, float gr, float dl, float dr)
{
    fx_t *fx = user;
    const float *pre = bus;
    const float *out = bus;
#if SOAK
    uint32_t ph_b = hal_cpu_cycles();
#endif

    if (!fx || track < 0 || track >= FX_MAX_TRACKS) return;
    if (frames > FX_BLOCK_FRAMES) frames = FX_BLOCK_FRAMES;

    if (!g_fx_bypass &&
        (fx->trk_ins[track].type != FX_INS_OFF ||
         fx->trk_comp[track].enabled)) {
        out = fx_bus_process_track(fx, track, bus, frames);
    }
    /* Bypass passes NULL fx: dry mix only, no sends. */
    fx_sends_mix_track(g_fx_bypass ? NULL : fx, track, out, pre,
                       left, right, frames, gl, gr, dl, dr);
#if SOAK
    ph_bus_add(hal_cpu_cycles() - ph_b);
#endif
}

UI_SIZE void fx_setup(void)
{
    int t;

    fx_init(&g_fx);
    fx_global_init();
    /* Keep the control-side track values in step with the audio
     * state that fx_init() just reset. */
    fx_track_control_init();
    fx_attach_lines(&g_fx, &g_fx_lines);
    for (t = 0; t < FX_MAX_TRACKS; t++) {
        g_fx.trk_sends[t].send_a = 0.0f;
        g_fx.trk_sends[t].send_b = 0.0f;
        g_fx.trk_sends[t].send_c = 0.0f;
        g_fx.trk_sends[t].pan = g_engine.tracks[t].pan;
        g_fx.trk_sends[t].pre_comp_a = 0;
        g_fx.trk_sends[t].pre_comp_b = 0;
    }
    g_fx_bypass = 0;
    engine_set_bus_mix(&g_engine, fx_bus_mix, &g_fx);
}


/* ---------------------------------------------------------------- audio --- */

/* Callback drain: expand and apply one event at a time.  The old path copied
 * up to 64 events into a 4.9 KB stack array and left everything beyond 64
 * for the next block (seq_late). */
typedef struct {
    engine_t *engine;
    seq_out_state_t *state;
} drain_ctx_t;

APP_RAMFUNC_HI static void drain_apply(void *user, const seq_event_t *ev)
{
    drain_ctx_t *d = user;

    if (!d || !ev) return;
    if (ev->track >= 16) {
        seq_apply_event_state(d->engine, ev, d->state);
        return;
    }
    midi_io_audio_note(ev);             /* MIDI out: lock-free queue only */
#ifdef SIM_BUILD
    if (ev->flags & (SEQ_EVF_ON | SEQ_EVF_OFF))
        sim_harness_note(ev->track, ev->note, ev->velocity,
                         (ev->flags & SEQ_EVF_ON) ? 1 : 0);
#endif
    if (ev->flags & SEQ_EVF_ON) {
        if (composer_is_drum_track((int)d->engine->tracks[ev->track].type)) {
            int lane = composer_keys_drum_lane_for_note((int)ev->note);
            if (lane >= 0 && ((g_u2_drum_mute[ev->track] >> lane) & 1u)) {
                return;
            }
        }
        fx_duck_notify_note_on(&g_fx, ev->track, ev->sample_offset);
    }
    seq_apply_event_state(d->engine, ev, d->state);
}

static void audio_fpu_init(void)
{
    static uint8_t s_fpu_inited;
    if (s_fpu_inited) return;
    s_fpu_inited = 1u;
#ifdef SIM_BUILD
#else
    uint32_t fpscr;

    __asm volatile ("vmrs %0, fpscr" : "=r" (fpscr));
    fpscr |= (1u << 24) | (1u << 25);      /* FZ | DN */
    __asm volatile ("vmsr fpscr, %0" :: "r" (fpscr));
    __asm volatile ("vmrs %0, fpscr" : "=r" (fpscr));
#endif
}

#if SOAK
/* Phase timing of the audio callback (test builds): cycles per phase summed
 * over the callback's 4 blocks; the worst callback's breakdown is kept and
 * reported by usb_syslog.c ("WK" line), and reset with MX. */
__attribute__((noinline)) static void ph_mark(int i)
{
    uint32_t n = hal_cpu_cycles();

    s_ph_acc[i] += n - s_ph_t;
    s_ph_t = n;
}
__attribute__((noinline)) static void ph_bus_add(uint32_t c) { s_ph_bus += c; }
__attribute__((noinline)) static void ph_snapshot(uint32_t dt)
{
    g_ph_worst[0] = dt;
    g_ph_worst[1] = s_ph_acc[0];
    g_ph_worst[2] = s_ph_acc[1];
    g_ph_worst[3] = s_ph_acc[2];
    g_ph_worst[4] = s_ph_acc[3];
    g_ph_worst[5] = s_ph_acc[4];
    g_ph_worst[6] = s_ph_bus;
    g_ph_worst[7] = s_ph_mod;
}
__attribute__((noinline)) static void ph_begin(uint32_t t0)
{
    s_ph_t = t0;
    s_ph_acc[0] = s_ph_acc[1] = s_ph_acc[2] = s_ph_acc[3] = s_ph_acc[4] = 0u;
    s_ph_bus = 0u;
    s_ph_mod = 0u;
}
#define PH_MARK(i) ph_mark(i)
static void mod_hook_timed(void *user, uint32_t frames)
{
    uint32_t a = hal_cpu_cycles();

    mod_audio_block(user, frames);
    s_ph_mod += hal_cpu_cycles() - a;
}
#else
#define PH_MARK(i) ((void)0)
#endif

APP_RAMFUNC_HI static void audio_cb(float *left, float *right, size_t frames)
{
#ifdef SIM_BUILD
    /* The sim has no DWT; drive the same counter from its wall clock so the
     * CPU guard and the 0x47 telemetry see a real callback duration.  This is
     * a host-time proxy, not a cycle-accurate MK66 measurement. */
    g_sim_dwt = hal_timer_cycles();
#endif
    uint32_t t0 = hal_cpu_cycles();
    float target = g_master;
#if SOAK
    ph_begin(t0);
#endif
    size_t off;

    audio_fpu_init();
    if (g_engine_hold) {
        memset(left, 0, frames * sizeof *left);
        memset(right, 0, frames * sizeof *right);
        return;
    }
    g_audio_callbacks++;

    for (off = 0; off < frames; off += BLOCK) {
        uint32_t block = g_audio_block++;
        uint32_t late = 0;
        drain_ctx_t dc = { &g_engine, &g_out_state };
        int i;

        seq_la_audio_block(&g_la, block);
        /* Control-prepared FX coefficients are copied here, at block
         * start; the audio ISR never runs a prepare. */
        fx_global_audio_sync(&g_fx);
        fx_track_audio_sync(&g_fx);
        fx_block_start(&g_fx);
        (void)seq_la_drain_cb(&g_la, block, drain_apply, &dc, 256, &late);
        g_seq_late += late;

        for (i = 0; i < 16; i++) {
            cmd_t c;

            if (cmd_pop(&g_cmd, &c) != 0) break;
            apply_cmd(&c);
            if (c.type == CMD_ENGINE) break;
        }
        /* Automation: once per 32-frame block from the SRAM event window.
         * The window refills only on pattern/automation changes, so the
         * per-block cost is a few comparisons per lane. */
        if (g_la.seq.running != 0u) {

            autom_win_eval(&g_autom_win, proj_get(),
                           seq_la_block_tick(&g_la, block),
                           autom_apply, NULL);
        }
        /* Click on the beat when the project enables it.  Count-in
         * triggers come from the main loop through g_metro_trigger. */
        if (g_metro_on || g_metro_trigger) {
            proj_project_t *mp = proj_get();

            metro_set_level(&g_metro, (float)mp->metronome_level * 0.01f);
            if (g_metro_on) {
                uint32_t beat = seq_la_block_tick(&g_la, block) / 96u;
                uint32_t beats = mp->ts_num ? (uint32_t)mp->ts_num : 4u;
                int accent = 0;

                if (metro_play_beat(&g_metro_play, 1, g_playing != 0,
                                    beat, beats, &accent))
                    metro_trigger(&g_metro, accent);
            } else {
                g_metro_play.was_playing = (g_playing != 0) ? 1u : 0u;
                if (g_playing)
                    g_metro_play.last_beat =
                        seq_la_block_tick(&g_la, block) / 96u;
            }
            if (g_metro_trigger) {
                g_metro_trigger = 0;
                metro_trigger(&g_metro, g_metro_trigger_accent != 0u);
            }
        } else {
            g_metro_play.was_playing = (g_playing != 0) ? 1u : 0u;
            if (g_playing)
                g_metro_play.last_beat =
                    seq_la_block_tick(&g_la, block) / 96u;
        }
        /* Raw render: no soft clip on the dry mix.  The master gain and the
         * master FX come after this, and the final hard clip at +-1.0 is the
         * only peak protection. */
        PH_MARK(0);
        engine_render_raw(&g_engine, left + off, right + off, BLOCK);
        PH_MARK(1);
        {
            uint32_t nv = g_engine.active_voices;

            if (nv > g_voices_peak) g_voices_peak = nv;
        }

        /* Master gain before the master FX.  The send buses are scaled by
         * the same block gain; the wet returns then follow the master. */
        {
            float g = g_master_gain;
            float sg = g * P2_MASTER_MAKEUP;

            if (g == target) {
                /* Steady state: 4x unrolled constant gain, no smoothing. */
                for (i = 0; i < (int)BLOCK; i += 4) {
                    size_t idx = off + (size_t)i;
                    float l0 = left[idx] * sg;
                    float r0 = right[idx] * sg;
                    float l1 = left[idx + 1u] * sg;
                    float r1 = right[idx + 1u] * sg;
                    float l2 = left[idx + 2u] * sg;
                    float r2 = right[idx + 2u] * sg;
                    float l3 = left[idx + 3u] * sg;
                    float r3 = right[idx + 3u] * sg;

#if !PLAY
                    if (l0 != l0) l0 = 0.0f;
                    if (r0 != r0) r0 = 0.0f;
                    if (l1 != l1) l1 = 0.0f;
                    if (r1 != r1) r1 = 0.0f;
                    if (l2 != l2) l2 = 0.0f;
                    if (r2 != r2) r2 = 0.0f;
                    if (l3 != l3) l3 = 0.0f;
                    if (r3 != r3) r3 = 0.0f;
#endif
                    left[idx] = l0;
                    right[idx] = r0;
                    left[idx + 1u] = l1;
                    right[idx + 1u] = r1;
                    left[idx + 2u] = l2;
                    right[idx + 2u] = r2;
                    left[idx + 3u] = l3;
                    right[idx + 3u] = r3;
                }
            } else {
                for (i = 0; i < (int)BLOCK; i++) {
                    float l, r;

                    g += (target - g) * 0.005f;
                    l = left[off + (size_t)i] * g * P2_MASTER_MAKEUP;
                    r = right[off + (size_t)i] * g * P2_MASTER_MAKEUP;
#if !PLAY
                    if (l != l) l = 0.0f;
                    if (r != r) r = 0.0f;
#endif
                    left[off + (size_t)i] = l;
                    right[off + (size_t)i] = r;
                }
                if (g < 1.0e-5f && target < 1.0e-5f) g = 0.0f;
                g_master_gain = g;
                sg = g * P2_MASTER_MAKEUP;
            }
            if (!g_fx_bypass && g_fx.sends_dirty) {
                if (g_fx.sends_dirty & 1u) {
                    for (i = 0; i < (int)FX_BLOCK_FRAMES; i++) {
                        g_fx.send_a_l[i] *= sg;
#if !PLAY
                        g_fx.send_a_r[i] *= sg;
#endif
                    }
                }
                if (g_fx.sends_dirty & 2u) {
                    for (i = 0; i < (int)FX_BLOCK_FRAMES; i++) {
                        g_fx.send_b_l[i] *= sg;
                        g_fx.send_b_r[i] *= sg;
                    }
                }
            }
        }
        PH_MARK(2);
        if (!g_fx_bypass)
            fx_master_process(&g_fx, left + off, right + off, BLOCK);
        PH_MARK(3);
        if (g_metro.active)
            metro_render(&g_metro, left + off, right + off, BLOCK);
        PH_MARK(4);
        /* Final safety clip (also in bypass mode): the only peak
         * protection on the output. */
        for (i = 0; i < (int)BLOCK; i++) {
            float l = left[off + (size_t)i];
            float r = right[off + (size_t)i];

            if (l > 1.0f) l = 1.0f;
            else if (l < -1.0f) l = -1.0f;
            else if (l != l) l = 0.0f;
            if (r > 1.0f) r = 1.0f;
            else if (r < -1.0f) r = -1.0f;
            else if (r != r) r = 0.0f;
            left[off + (size_t)i] = l;
            right[off + (size_t)i] = r;
        }
        g_audio_frames += BLOCK;
    }
#ifdef SIM_BUILD
    sim_harness_audio(left, right, frames);
#endif
    {
        uint32_t produced = atomic_load_explicit(&g_la.produced,
                                                 memory_order_relaxed);
        if (cmd_ring_pending(&g_seq_cmd) != 0u ||
            block_prep_pending(&g_block_prep) ||
            g_ses.tr.running != 0u ||
            g_ses.tr.xfade_frames != 0u ||
            g_ses.tr.ramp_len != 0u ||
            (g_la.seq.running != 0u &&
             (int32_t)(produced - (g_audio_block + SEQ_LA_BLOCKS)) <= 0)) {
            hal_pendsv_request();
        }
    }
    {
#ifdef SIM_BUILD
        g_sim_dwt = hal_timer_cycles();
#endif
        uint32_t dt = hal_cpu_cycles() - t0;
        uint32_t pendsv_dt = g_pendsv_last_cycles;

        g_pendsv_last_cycles = 0u;
        g_audio_sum += dt;
#if SOAK
        if (dt > g_audio_max) ph_snapshot(dt);
#endif
        if (dt > g_audio_max) g_audio_max = dt;
        {
            static uint8_t s_fx_weight_init;
            static uint8_t s_fx_bypass_last;

            if (!s_fx_weight_init || s_fx_bypass_last != (uint8_t)(g_fx_bypass != 0) ||
                (g_audio_callbacks & 15u) == 0u) {
                s_fx_weight_init = 1u;
                s_fx_bypass_last = (uint8_t)(g_fx_bypass != 0);
                g_fx_weight = g_fx_bypass
                                  ? 0u
                                  : cpu_guard_fx_reserve(fx_active_weight(&g_fx));
            }
        }
#if P1_CPU_GUARD
        {
            cpu_guard_result_t gr = cpu_guard_step(&g_cpu_guard,
                                                   dt + pendsv_dt,
                                                   AUDIO_PERIOD_CYCLES,
                                                   g_fx_weight);

            g_budget = gr.budget;
            g_cpu_load_pct = gr.load_pct;
            if (gr.flags & CPU_GUARD_WARN) {
                g_cpu_warn_flag = 1;
            }
            if (gr.flags & (CPU_GUARD_CUT_SOFT | CPU_GUARD_CUT_OVER |
                            CPU_GUARD_CUT_PANIC)) {
                g_guard_count++;
#if P2_DIAG
                if (g_guard_count > 64u) g_overload = 1;
#endif
            }
        }
        {
            static uint32_t s_ratio_q8 = CPU_GUARD_RATIO_ONE_Q8;
            uint32_t vb;

            s_ratio_q8 = cpu_guard_ratio_step(
                s_ratio_q8, g_cpu_guard.load_q8, AUDIO_PERIOD_CYCLES,
                engine_voice_weight_sum(&g_engine) + g_fx_weight);
            vb = cpu_guard_scaled_voice_budget(g_budget, g_fx_weight,
                                               s_ratio_q8);
            g_engine.voice_budget = (uint16_t)(vb > 0xFFFFu ? 0xFFFFu : vb);
            engine_trim_budget(&g_engine);
        }
#else
        /* Test image: no adaptive cuts.  Report the instantaneous load for
         * the status line and hand the engine the full budget minus the FX
         * reserve; 32-bit math keeps the 64-bit divide out of the callback. */
        g_budget = P1_VOICE_BUDGET;
        g_cpu_load_pct = (dt + pendsv_dt) * 100u / AUDIO_PERIOD_CYCLES;
        if (g_cpu_load_pct > CPU_GUARD_OVER_PCT) g_cpu_warn_flag = 1;
        g_engine.voice_budget = (uint16_t)cpu_guard_voice_budget(
            P1_VOICE_BUDGET, g_fx_weight);
#endif
        if (g_audio_frames >= 176400u) {   /* four-second mean window */
            g_audio_sum = 0;
            g_audio_frames = 0;
        }
    }
}

/* ------------------------------------------------------------- demo song --- */

UI_SIZE void load_demo(void)
{
    engine_config_t ec;
    int i;
    seq_config_t sc;

    seq_config_defaults(&sc);
    sc.sample_rate = 44100.0f;
    sc.bpm = 120.0f;
    sc.track_count = 16;
    sc.seed = 0x5EED1234u;
    if (seq_la_init(&g_la, &sc) != 0) return;
    /* STEP/GEN lane playback: one step-sequencer core per track, advanced
     * from the sequencer clock's 96 PPQN tick. */
    g_step_play = step_play_global();
    step_play_init(g_step_play);
    seq_la_set_tick_hook(&g_la, step_play_hook, NULL);
    mod_init(g_la.seq.sample_rate, g_la.seq.seed);
    seq_scale_init(&g_la.seq.scale, 0, composer_scale_type_chromatic());
    engine_config_defaults(&ec);
    ec.sample_rate = 44100.0f;
    ec.seed = 0x5EED1234u;
    ec.voice_budget = P1_VOICE_BUDGET;
    ec.max_voices = P1_MAX_VOICES;
    if (engine_init(&g_engine, &ec) != 0) return;
    ui_sound_reset();
    for (i = 0; i < PROJ_TRACKS; i++) {
        g_track_armed[i] = 0u;
        ui_sound_set_engine_chosen(i, 0);
    }
    for (i = 0; i < 16; i++)
        engine_set_volume(&g_engine, i, PROJ_LEVEL_DEFAULT);
    /* Build the per-track coefficient caches before audio starts, so the
     * first note-on copies them instead of running expf/powf. */
    engine_flush_params(&g_engine);
    fx_setup();
    mod_audio_init(&g_mod_audio, &g_engine, &g_fx);
    g_mod_audio.cycles = mod_cycles_now;
    g_mod_audio.cap = MOD_AUDIO_CAP_CYCLES;
    composer_block_prep_init();     /* after engine_init and mod_audio_init */
    #if SOAK
    engine_set_block_hook(&g_engine, mod_hook_timed, &g_mod_audio);
#else
    engine_set_block_hook(&g_engine, mod_audio_block, &g_mod_audio);
#endif
    metro_init(&g_metro, 44100.0f);
    metro_play_init(&g_metro_play);
    seq_stop(&g_la.seq);
}


int seq_cmd_push(uint8_t type, uint8_t scope, uint16_t a,
                        uint16_t b, float value)
{
    cmd_t c;

    memset(&c, 0, sizeof c);
    c.type = type;
    c.scope = scope;
    c.a = a;
    c.b = b;
    c.value = value;
    return seq_cmd_push_raw(&c);
}

/* MOD page edits: one CMD_MOD (domain = mod_cmd_kind_t, scope = track,
 * index = pin/LFO/env slot, a/b words, value float) on the same ring the
 * PendSV consumer drains; the page never touches the matrix itself. */
static int u1_mod_cmd_sink(void *user, int track, int kind, int index,
                           int a, int b, float value)
{
    cmd_t c;

    (void)user;
    memset(&c, 0, sizeof c);
    c.type = CMD_MOD;
    c.scope = (uint8_t)track;
    c.domain = (uint8_t)kind;
    c.index = (uint8_t)index;
    c.a = (uint16_t)a;
    c.b = (uint16_t)b;
    c.value = value;
    return seq_cmd_push_raw(&c);
}

/* Audio must sit below SysTick and MIDI, and above USB and panel input.
 * The SDK maps these logical priorities to each board's IRQ numbers. */
static void audio_priority_init(void)
{
#ifndef SIM_BUILD
    (void)hal_irq_priority_set(HAL_IRQ_PRIO_DMA_AUDIO, 0x60u);
    (void)hal_irq_priority_set(HAL_IRQ_PRIO_USB, 0x70u);
    (void)hal_irq_priority_set(HAL_IRQ_PRIO_PANEL_INPUT, 0x80u);
    (void)hal_irq_priority_set(HAL_IRQ_PRIO_DIN_MIDI, 0x40u);
    (void)hal_irq_priority_set(HAL_IRQ_PRIO_SYSTICK, 0x20u);
#endif
}


/* ------------------------------------------------------------------- main --- */

#ifndef SIM_BUILD
/* Software supervisor.  The hardware WDOG is off (libplay startup matches
 * reference), so the main loop watches the audio heartbeat.  If the DMA/ISR path
 * stops, stop the musical state and re-arm I2S/DMA once; a control-ring
 * stall re-pends PendSV instead of waiting for the next audio callback. */
static void audio_watchdog(void)
{
    uint32_t now = hal_millis();
    int st = watchdog_step(&g_audio_watchdog, now, hal_audio_cb_count);

    if (st == WATCHDOG_STALL) {
        if (g_audio_wdt_resets == 0u)
            ui_snprintf(g_status, sizeof g_status, "AUDIO STALL");
        return;
    }
    if (st != WATCHDOG_RESET) return;

    g_audio_wdt_resets++;
    g_engine_hold = 1;
#ifndef SIM_BUILD
    __asm volatile("msr basepri, %0" :: "r"(0xF0u) : "memory");
    __asm volatile("dsb 0xf" ::: "memory");
#endif
    seq_stop(&g_la.seq);
    play_set_running(&g_play, 0);
    g_playing = 0;
    engine_all_notes_off(&g_engine);
    cpu_guard_reset(&g_cpu_guard, P1_VOICE_BUDGET, P1_VOICE_BUDGET);
    g_budget = P1_VOICE_BUDGET;
    g_cpu_load_pct = 0;
#ifndef SIM_BUILD
    {
        uint32_t zero = 0;
        __asm volatile("msr basepri, %0" :: "r"(zero) : "memory");
        __asm volatile("dsb 0xf" ::: "memory");
    }
#endif
    g_engine_hold = 0;
    composer_audio_start(audio_cb);
    audio_priority_init();
    composer_audio_amp(1);
#ifndef SIM_BUILD
    watchdog_start(&g_audio_watchdog, hal_millis(), hal_audio_cb_count);
    g_ctrl_watchdog_ms = hal_millis();
#endif
    hal_pendsv_request();
    ui_snprintf(g_status, sizeof g_status, "AUDIO WATCHDOG RESET");
}

static void control_watchdog(uint32_t now)
{
    if ((int32_t)(g_seq_sent - g_seq_ack) <= 0) {
        g_ctrl_watchdog_ms = now;
        return;
    }
    if ((uint32_t)(now - g_ctrl_watchdog_ms) < 1000u) return;
    g_ctrl_watchdog_ms = now;
    hal_pendsv_request();
    ui_snprintf(g_status, sizeof g_status, "CTRL WATCHDOG");
}
#endif /* !SIM_BUILD */

int main(void)
{
    uint32_t last_ms;
    int rc;

#ifndef SIM_BUILD
    boot_order_reset();
    if (ramfunc_copy() != 0) {
        for (;;) hal_usb_poll();
    }
    if (ramfunc_hi_copy() != 0) {
        for (;;) hal_usb_poll();
    }
#endif
    /* The PC sim links app code without app.ld, so there is nothing to copy,
     * but the stage still exists and the recorded order must match. */
    boot_order_record(BOOT_RAMFUNC);
    hal_debug_stage = 0x50;
    /* Clock, USB, app gates and SDRAM were brought up once by libplay's
     * hal_init() (startup.c, and sim_main.c on the PC) before main().
     * Re-running them here re-locked the PLL, re-attached USB and re-ran
     * the SDRAM init delays for nothing; the stages are only recorded. */
    boot_order_record(BOOT_CLOCK);
    if (cpu_meters_init() != 0) {
        hal_debug_stage = 0xE6; /* GPT1/DWT clock measurement failed. */
        for (;;) { }
    }
    g_budget = P1_VOICE_BUDGET;
    boot_order_record(BOOT_SDRAM);
    sdram_pool_zero();
    /* .sdram_bss is NOLOAD and startup zeroes it, so the C initializer on
     * g_proj_path never reaches the board.  Set the fresh-project name at
     * runtime before mount_sd() / load_project() use it. */
    ui_snprintf(g_proj_path, sizeof g_proj_path, "%s", PROJECT_PATH);
    boot_order_record(BOOT_POOLS);
    hal_leds_init();                 /* LEDs dark before the slow display/font init */
    hal_leds_clear();
    hal_leds_show();
    hal_display_init();
#if !P2_TEXT_UI && !defined(COMPOSER_INPUT_SURVEY)
    if (display_ready()) {
        ui_dl_init(&g_ui_dl);
        boot_splash_draw_early(&g_ui_dl, ui_theme_bigtype());
        ui_backend_hal_render(&g_ui_dl);
    }
    ui_fonts_load();
#endif
    hal_debug_stage = 0x52;
    boot_screen("display");
    boot_order_record(BOOT_DISPLAY);
    hal_keypad_init();
    hal_buttons_mux_init();
    hal_encoder_init();
    encoder_path_reset((int32_t)hal_encoder_detents());
    hal_knobs15_init();
    composer_knob_wake_init(g_u1_knob_wake);
    composer_knob_wake_stats_init(&g_u1_wake_stats);
    composer_knob_wake_pack_0x42(&g_u1_wake_stats, hal_debug_misc);
    hal_midi_uart_init();
    midi_io_init(mio_send);
    proj_set_preset_io(proj_preset_get_cb, proj_preset_set_cb, NULL);
    proj_set_midi_io(proj_midi_get_cb, proj_midi_set_cb, NULL);
    proj_set_fx_io(proj_fx_get_cb, proj_fx_set_cb, NULL);
    proj_set_trkfx_io(proj_trkfx_get_cb, proj_trkfx_set_cb, NULL);
    composer_undo_set_track_extra(u3_trkfx_get, u3_trkfx_set,
                                  sizeof(u3_trkfx_blob_t));
    proj_set_ui_io(proj_ui_get_cb, proj_ui_set_cb, NULL);
    hal_systick_init();
    boot_order_record(BOOT_INPUT);
    hal_debug_stage = 0x53;
    boot_screen("input");

    cmd_ring_init(&g_cmd);
    cmd_ring_init(&g_seq_cmd);
    seq_lane_pool_init();           /* 16-step page pool (cold SDRAM) */
    boot_order_record(BOOT_LANE_POOL);
    proj_init(proj_get());          /* v2 project model (SDRAM, zeroed) */
    boot_order_record(BOOT_PROJECT);
    ses_init(&g_ses);               /* SONG A/B descriptors, tiny clear    */
    ses_set_hooks(&g_ses, &s_ses_hooks, NULL);
    proj_set_session(&g_ses);
    boot_order_record(BOOT_SESSION);
    step_lane_init();               /* STEP lane store (.project_bss) */
    step_lane_set_view_default_source(ui_settings_step_view);
    boot_order_record(BOOT_LANE_STORE);
    gen_board_init();               /* unified GEN source state         */
    boot_order_record(BOOT_GEN_BOARD);
    composer_undo_init();
    composer_undo_attach(&g_engine, &g_la.seq, &g_fx);
    composer_undo_set_fx_io(u3_fx_get, u3_fx_set);
    composer_undo_set_clock(hal_millis);

    hal_debug_stage = 0x54;
    boot_screen("demo");
    load_demo();
    boot_order_record(BOOT_ENGINE);   /* engine_init built the sine table */

    select_track(0);

    hal_debug_stage = 0x55;
    boot_screen("sd");
    rc = mount_sd();
    if (rc == 0) {
        sample_lib_set_fs(&g_sample_fs);
        (void)sample_lib_scan();
        rack_bind_engine(&g_engine);
        if (load_project() != 0) {
            char msg[40];

            ui_snprintf(msg, sizeof msg, "%s", g_status);
            load_demo();
            select_track(0);
            ui_snprintf(g_status, sizeof g_status, "%s", msg);
            boot_order_record(BOOT_ENGINE);
        }
    }
    boot_order_record(BOOT_PROJECT_LOAD);
    /* Boot is CHROMATIC whatever the autosave's live scale was; the
     * project's own scale still applies when it is loaded from PROJECT. */
    composer_boot_scale(&g_la.seq.scale);
    composer_scale_apply(proj_get(), 0, composer_scale_type_chromatic());
    ui_knobs_attach(&s_k2_env);
    u1_sync_project_state();
    u1_apply_track_audibility();
    ui_sound_set_sinks(u8_sound_param_sink, u8_sound_engine_sink,
                       u8_sound_note_sink, NULL);
    ui_sound_set_voice_sink(u8_sound_voice_sink, NULL);
    ui_sound_set_channel_sinks(&s_u8_channel_sinks);
    ui_fxpage_set_sinks(&s_u11_fx_sinks, NULL);
    mod_view_set_sink(u1_mod_cmd_sink, NULL);
    {
        static const ui_filter_sinks_t fs = {
            u10_filter_get, u10_filter_set
        };

        ui_filter_set_sinks(&fs, NULL);
    }
    ui_project_set_io(&s_u4_proj_io);
    /* The boot load ran before the page existed; name it now so the resumed
     * project is highlighted and SAVE AS starts from its name. */
    ui_project_set_current(g_proj_path);
    u4_rack_backend_install();
    ui_cmd_set_sink(u4_ui_cmd_sink, &g_seq_cmd);
    ui_settings_set_sink(u4_settings_tempo_sink, NULL);
    ui_settings_set_sys_ops(&s_u4_settings_sys_ops, NULL);
    u4_settings_apply_prefs(NULL, ui_settings_screen_brt(), ui_settings_led_brt());

    /* Attach the project and the launch state; step_play drives all
     * lane/GEN playback. */
    play_init(&g_play, proj_get());
    autom_win_reset(&g_autom_win);
    (void)autom_win_eval(&g_autom_win, proj_get(), 0, NULL, NULL);

    hal_debug_stage = 0x56;
    /* FPDSCR is the FPSCR every exception handler starts with.  engine_init
     * set FZ|DN only for the main context; the audio ISR and PendSV must use
     * the same flush-to-zero / default-NaN mode the engine was designed and
     * host-tested for. */
    hal_cpu_fp_default_mode();
    install_pendsv();
    seq_out_state_init(&g_out_state);
    (void)seq_la_pump(&g_la, SEQ_LA_BLOCKS);
    boot_order_record(BOOT_PUMP);
    boot_screen("audio");
    composer_audio_start(audio_cb);
    boot_order_record(BOOT_AUDIO);
    audio_priority_init();
    composer_audio_amp(1);
    g_boot_order_error = (uint32_t)boot_order_check();
    if (g_boot_order_error) {
        hal_debug_stage = 0xE5;      /* boot order broken, see the blob */
        ui_snprintf(g_status, sizeof g_status, "BOOT ORDER %u",
                    (unsigned)g_boot_order_error);
        usb_syslog_emit("ERR boot_order");
    }
    g_audio_frames = 0;
    g_voices_peak = 0;
    g_audio_sum = 0;
    g_audio_max = 0;
    g_control_count = 0;
    g_control_sum = 0;
    g_seq_late = 0;
    g_drops = 0;
    /* The audio DMA starts inside hal_audio_start(), before the codec init
     * returns.  Those boot callbacks include preemption and the DWT reset,
     * so do not let them lower the runtime voice budget. */
    g_budget = P1_VOICE_BUDGET;
    g_fx_weight = 0;
    g_guard_count = 0;
    cpu_guard_reset(&g_cpu_guard, g_budget, g_budget);
    g_cpu_load_pct = 0;
    g_cpu_warn_flag = 0;
    g_engine.voice_budget = (uint16_t)g_budget;
    hal_debug_stage = 0x51;
#if P2_DIAG
    /* Diagnostic image: start the demo automatically so the audio path is
     * exercised without a button press. */
    if (seq_cmd_push(CMD_SEQ_START, 0, 0, 0, 0.0f) == 0)
        g_playing = 1;
#endif
    if (g_ui_ok)
        boot_screen("ready");       /* splash at 100 %; the UI replaces it */
    else
        screen_draw();              /* fonts failed: text diagnostics */
#if SOAK
    soak_init();
#endif
    usb_syslog_emit("boot ok");

    {
        static main_sched_t s_sched;
        static uint32_t s_last_input_ms;
        static uint32_t s_last_takeover_gen;

        last_ms = hal_millis();
        main_sched_init(&s_sched, last_ms);
#if defined(COMPOSER_INPUT_SURVEY)
        /* Show the survey/status before touching a partially initialized
         * keypad bus. A later blank screen can then be tied to polling. */
        survey_keypad_start_ms = last_ms + 3000u;
#endif
#ifdef SIM_BUILD
        sim_harness_init();
#endif
        main_sched_force(&s_sched,
                         MAIN_DUE_LED | MAIN_DUE_UI_BUILD | MAIN_DUE_TELEM,
                         last_ms);
        s_last_input_ms = last_ms - 100u;
        s_last_takeover_gen = g_bt_takeover_gen;

        for (;;) {
            uint32_t t0 = hal_cpu_cycles();
            uint32_t now_ms = hal_millis();
            hal_event ev;
            int detents;
            int had_input = 0;
            uint32_t due;
            main_sched_state_t sched_st;

#ifndef SIM_BUILD
            audio_watchdog();
            control_watchdog(now_ms);
#endif

            sched_st.ui_streaming = ui_send_active() != 0;
            sched_st.ui_dirty = (g_ui_sent_sig == 0u) || g_bt_toast.active ||
                                g_bt_takeover.active ||
                                ((uint32_t)(now_ms - s_last_input_ms) < 50u);
            sched_st.led_dirty = (g_led_dirty != 0u) ||
                                 ((uint32_t)(now_ms - s_last_input_ms) < 50u);
            sched_st.bg_active = (g_sample_restore_pending != 0u) ||
                                 (sample_lib_status() == SAMPLE_LIB_LOADING) ||
                                 (rack_status() == RACK_LOADING) ||
                                 (g_ses.bg_state != 0u) ||
                                 (cue_state() != CUE_IDLE) ||
                                 save_active() ||
                                 (g_proj_dirty != 0u);
            sched_st.input_busy = (uint32_t)(now_ms - s_last_input_ms) < 20u;

            due = main_sched_poll(&s_sched, now_ms, &sched_st);

            if (due & MAIN_DUE_INPUT) {
                hal_debug_sub = 1;          /* which call is blocking? */
#if defined(COMPOSER_INPUT_SURVEY)
                if ((int32_t)(now_ms - survey_keypad_start_ms) >= 0)
#endif
                keypad_poll_limited();

                hal_debug_sub = 4;
                midi_poll_all();
                midi_io_service();

                hal_debug_sub = 5;
#if defined(COMPOSER_INPUT_SURVEY)
                for (int slot = 0; slot < HAL_KNOBS15; ++slot) {
                    int delta = hal_knobs15_take_delta(slot);
                    if (delta != 0)
                        survey_toast("KNOB", (unsigned)slot,
                                     (unsigned)(delta < 0 ? 0 : 1));
                }
#else
                knob_poll();
#endif
#ifdef SIM_BUILD
                control_pendsv();
                sim_harness_poll();
#endif
                hal_debug_sub = 6;
                (void)hal_encoder_poll();
                detents = encoder_path_delta((int32_t)hal_encoder_detents());
#if SOAK
                detents += soak_enc_take();
#endif
                if (detents) {
                    had_input = 1;
#if defined(COMPOSER_INPUT_SURVEY)
                    survey_toast("ENC", 0u,
                                 (unsigned)(detents < 0 ? 0 : 1));
#else
                    u1_nav_adjust(detents, 0, 0);
                    if (g_shift) g_u1_shift_map_block = 1; /* Shift+encoder */
#endif
                }
                hal_debug_sub = 7;
                while (hal_input_poll(&ev)) {
#if !defined(COMPOSER_INPUT_SURVEY)
                    int was_shift = g_shift;
#endif

                    had_input = 1;
#if defined(COMPOSER_INPUT_SURVEY)
                    if (ev.value != 0 &&
                        (ev.type == HAL_EV_PAD || ev.type == HAL_EV_BUTTON))
                        survey_toast(ev.type == HAL_EV_PAD ? "PAD" : "BTN",
                                     ev.id, (unsigned)ev.value);
#else
                    if (ev.type == HAL_EV_PAD) pad_event(&ev);
                    else if (ev.type == HAL_EV_BUTTON) button_event(&ev);
                    /* Shift was down before and after: this was another key. */
                    if (was_shift && g_shift &&
                        (ev.type == HAL_EV_PAD || ev.type == HAL_EV_BUTTON))
                        g_u1_shift_map_block = 1;
#endif
                }

#if defined(COMPOSER_INPUT_SURVEY)
                if ((int32_t)(now_ms - survey_next_status_ms) >= 0 &&
                    (uint32_t)(now_ms - survey_last_event_ms) >= 2000u) {
                    hal_keypad_status_t ks;
                    hal_keypad_get_status(&ks);
                    ui_snprintf(g_survey_status, sizeof g_survey_status,
                                "R%u %02X/%02X E%u P%u",
                                (unsigned)ks.ready, (unsigned)ks.cfg[0],
                                (unsigned)ks.cfg[1], (unsigned)ks.errors,
                                (unsigned)ks.polls);
                    ui_snprintf(g_survey_error, sizeof g_survey_error,
                                "I2C %08X EV %u",
                                (unsigned)ks.last_error,
                                (unsigned)ks.events);
                    ui_snprintf(g_survey_mux, sizeof g_survey_mux,
                                "M %u/%u/%u/%u",
                                (unsigned)hal_buttons_mux_select_mismatches(0u),
                                (unsigned)hal_buttons_mux_select_mismatches(1u),
                                (unsigned)hal_buttons_mux_select_mismatches(2u),
                                (unsigned)hal_buttons_mux_select_mismatches(3u));
                    survey_next_status_ms = now_ms + 5000u;
                }
#endif

                if (g_bt_takeover_gen != s_last_takeover_gen) {
                    s_last_takeover_gen = g_bt_takeover_gen;
                    had_input = 1;
                }
                if (had_input || cmd_ring_pending(&g_seq_cmd) != 0u ||
                    cmd_pending(&g_cmd) != 0u) {
                    s_last_input_ms = hal_millis();
                    if (had_input) {
                        g_user_input_ms = s_last_input_ms;
                        led_frame_invalidate();
                        main_sched_force(&s_sched, MAIN_DUE_LED, now_ms);
                    }
                    if (cmd_ring_pending(&g_seq_cmd) != 0u)
                        composer_pendsv_kick();
                }
            }

            if (due & MAIN_DUE_USB) {
                /* v0.3.3: the 1 ms tick owns the button/knob mux. */
                hal_debug_sub = 3;
                hal_usb_poll();
                usb_syslog_poll(now_ms);
            }

            if (due & MAIN_DUE_HOUSEKEEP) {
                uint32_t hk_ms = hal_millis();
                proj_project_t *mp = proj_get();
                int k;

                /* CPU warning (telemetry): show it at most every 2 s. */
                if (g_cpu_warn_flag && hk_ms - g_cpu_warn_ms >= 2000u) {
                    g_cpu_warn_flag = 0;
                    g_cpu_warn_ms = hk_ms;
                    ui_snprintf(g_status, sizeof g_status,
                                "CPU %u%% - GUARD TRIM",
                                (unsigned)g_cpu_load_pct);
                }
#if P2_DIAG
                if (g_overload) {
                    g_overload = 0;
                    if (g_playing) {
                        (void)seq_cmd_push(CMD_SEQ_STOP, 0, 0, 0, 0.0f);
                        g_playing = 0;
                    }
                    engine_all_notes_off(&g_engine);
                    ui_snprintf(g_status, sizeof g_status,
                                "CPU OVERLOAD - STOPPED");
                }
#endif
                for (k = 0; k < 2; k++) {
                    if (!g_u1_key_held[k]) continue;
                    /* The repeat path owns held A/B; held Shift+A/B keeps
                     * scrolling the PIANO rows one note at a time. */
                    if (hk_ms - g_u1_key_ms[k] >= 400u &&
                        hk_ms - g_u1_key_rep_ms[k] >= 120u) {
                        if (g_shift) {
                            if (!u1_piano_scroll(k == 0 ? 1 : -1)) continue;
                        } else {
                            u1_nav_step(k == 0 ? -1 : 1);
                        }
                        g_u1_key_rep_ms[k] = hk_ms;
                        s_last_input_ms = hk_ms;
                    }
                }
                u1_page_key_repeat(hk_ms);
                u3_tick_count_in(hk_ms);
                u3_rec_sweep_poll();
                g_metro_on = (uint8_t)composer_metronome_active(
                    g_playing != 0, g_u1.rec_recording != 0,
                    mp->metronome_flags);
            }

            if (due & MAIN_DUE_MIRROR) {
                if (sched_st.ui_dirty || sched_st.led_dirty || g_playing)
                    u4_sync_ui_ctx(0);
                if (g_fx_reload_pending && !g_fx_cmd_sent) {
                    cmd_t c;

                    memset(&c, 0, sizeof c);
                    c.type = CMD_FX_APPLY_ALL;
                    if (seq_cmd_push_raw(&c) == 0) {
                        g_fx_cmd_sent = 1;
                    }
                }
                if (g_trk_fx_project_valid && !g_trk_fx_cmd_sent) {
                    cmd_t c;

                    memset(&c, 0, sizeof c);
                    c.type = CMD_FX_TRACK_APPLY;
                    if (seq_cmd_push_raw(&c) == 0) {
                        g_trk_fx_cmd_sent = 1;
                    }
                }
            }

            if (due & MAIN_DUE_UI_CHUNK) {
                hal_debug_sub = 9;
#if !P2_TEXT_UI
                (void)ui_send_step(24);
#endif
            } else if (due & MAIN_DUE_LED) {
                hal_debug_sub = 8;
                led_frame();
            } else if (due & MAIN_DUE_UI_BUILD) {
                hal_debug_sub = 9;
#if P2_TEXT_UI
                screen_draw();
#else
                (void)display_ready();  /* watchdog before touching the EVE */
                if (!g_ui_ok) {
                    screen_draw();
                } else {
                    static uint32_t s_idle_sig_ms;
                    int idle_ui = (!g_playing && !sched_st.ui_dirty &&
                                   !g_bt_takeover.active && !g_bt_toast.active &&
                                   g_ui_sent_sig != 0u &&
                                   u4_active_overlay() != U4_OV_MASTER);

                    if (!idle_ui || (now_ms - s_idle_sig_ms) >= 250u) {
                        uint32_t sig;

                        s_idle_sig_ms = now_ms;
                        sig = ui_frame_sig(now_ms);
                        if (sig != g_ui_sent_sig) {
                            if (u4_active_overlay() == U4_OV_PROJECT)
                                g_loop_op = "PROJECT-DRAW";
                            ui_build();
                            ui_send_start(g_ui_sig);
                        }
                    }
                }
#endif
            } else if (due & MAIN_DUE_TELEM) {
                hal_debug_sub = 10;
                /* The 0x42 reply's audio slot (bytes 128..135). */
                hal_debug_extra[0] = hal_audio_irq_count;
                hal_debug_extra[1] = ((hal_audio_codec_id & 0xFFFFu) << 16) |
                                     (hal_audio_codec_rc & 0xFFFFu);
                composer_knob_wake_pack_0x42(&g_u1_wake_stats,
                                             hal_debug_misc);
                hal_debug_sub = 11;
            } else if (due & MAIN_DUE_BG) {
                sample_restore_service();
                rack_poll();
                if (sample_lib_status() == SAMPLE_LIB_LOADING)
                    (void)sample_lib_poll();
                u4_rack_service();
                if (ui_settings_autosave())
                    ui_autosave_tick(&g_ui_ctx, now_ms);
                save_service();
                ui_project_service();
                cue_service();
            }

            /* The main encoder is GPIO sampled here, not in an interrupt:
             * catch the edges again after this pass's heavy task so a long
             * UI build or card write does not lose half a detent. */
            (void)hal_encoder_poll();

            g_loop_last = hal_cpu_cycles() - t0;
            if (g_loop_last > g_loop_max) {
                g_loop_max = g_loop_last;
                g_loop_max_op = g_loop_op;
            }
            g_loop_sum += g_loop_last;
            g_loop_op = "IDLE";
            if (++g_sec_n >= 4096u) {
                g_loop_sum = 0;
                g_sec_n = 0;
            }
            if (hal_millis() - last_ms > 31u) last_ms = hal_millis();
        }
    }
}
