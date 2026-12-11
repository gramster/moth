#include "usb_syslog.h"
#include "composer_internal.h"
#include "midi_port.h"
#include "rt/soak_stage.h"
#include "ui_sound.h"

#include <string.h>
#if SOAK
#include "mk66_regs.h"
#include "seq/persist.h"
#include "dsp_comb2.h"
#include "mod_audio.h"
#include "seq/mod/mod.h"
#include "step_lane.h"

extern mod_audio_t g_mod_audio;
#include "hal_usb_midi.h"
#endif

#define SYSLOG_TAG0 0x7Du
#define SYSLOG_TAG1 0x4Du /* 'M' */
#define SYSLOG_TAG2 0x54u /* 'T' */
#define SYSLOG_TAG3 0x48u /* 'H' */

#define SYSLOG_KIND_LOG  0x01u
#define SYSLOG_KIND_STAT 0x02u
#define SYSLOG_KIND_CMD  0x10u

#define SYSLOG_Q_CAP  8u
#define SYSLOG_LINE   72u

static char s_q[SYSLOG_Q_CAP][SYSLOG_LINE] UI_SDRAM;
static uint8_t s_q_head;
static uint8_t s_q_tail;
static uint32_t s_last_stat_ms;
static uint32_t s_last_drops;
static uint8_t s_force_stat;

static void handle_text(const char *cmd);

static int send_sysex_line(uint8_t kind, const char *txt)
{
    uint8_t buf[6u + SYSLOG_LINE + 1u];
    midi_msg_t m;
    size_t i = 0u, n = 0u;

    if (!txt) return -1;
    buf[i++] = 0xF0u;
    buf[i++] = SYSLOG_TAG0;
    buf[i++] = SYSLOG_TAG1;
    buf[i++] = SYSLOG_TAG2;
    buf[i++] = SYSLOG_TAG3;
    buf[i++] = kind;
    while (txt[n] != '\0' && n < SYSLOG_LINE - 1u) {
        uint8_t ch = (uint8_t)txt[n++];
        if (ch < 0x20u || ch > 0x7Eu) ch = (uint8_t)' ';
        buf[i++] = ch;
    }
    buf[i++] = 0xF7u;
    memset(&m, 0, sizeof m);
    m.type = MIDI_MSG_SYSEX;
    m.sysex = buf;
    m.sysex_len = (uint16_t)i;
#ifndef SIM_BUILD
    return midi_send(MIDI_PORT_USB, &m);
#else
    (void)m;
    return 0;
#endif
}

void usb_syslog_emit(const char *msg)
{
    uint8_t next = (uint8_t)((s_q_tail + 1u) % SYSLOG_Q_CAP);
    size_t n;

    if (!msg || !msg[0]) return;
    if (next == s_q_head) return; /* drop newest when full */
    n = strlen(msg);
    if (n >= SYSLOG_LINE) n = SYSLOG_LINE - 1u;
    memcpy(s_q[s_q_tail], msg, n);
    s_q[s_q_tail][n] = '\0';
    s_q_tail = next;
}

static void emit_telemetry(void)
{
    char line[SYSLOG_LINE];
    uint32_t cb = g_audio_frames >= 128u
        ? (uint32_t)(((uint64_t)g_audio_sum * 100u) /
                     (g_audio_frames / 128u) / AUDIO_PERIOD_CYCLES)
        : 0u;
    uint32_t mx = (uint32_t)(((uint64_t)g_audio_max * 100u) /
                             AUDIO_PERIOD_CYCLES);
    uint32_t bpm = (g_la.seq.bpm_milli + 500u) / 1000u;

    ui_snprintf(line, sizeof line,
                "cb=%u max=%u v=%u pk=%u und=%u bpm=%u play=%u trk=%u mode=%u",
                (unsigned)cb, (unsigned)mx,
                (unsigned)engine_active_voices(&g_engine),
                (unsigned)g_voices_peak,
                (unsigned)g_drops,
                (unsigned)bpm,
                (unsigned)(g_playing ? 1u : 0u),
                (unsigned)g_track,
                (unsigned)g_u1.mode);
    (void)send_sysex_line(SYSLOG_KIND_STAT, line);
}

#if SOAK
/* ------------------------------------------------------- soak driver --- */
extern uint32_t _ebss[], _stack_top[];
#define SOAK_PAINT 0x50414B53u            /* "SKAP" */
/* One FIFO per knob: every K command is delivered in its own poll, so +3 / -3 /
 * +1 (the wake gesture, then the detent) is never merged into a net +1. */
#define SOAK_KQ 16
static volatile int16_t s_soak_kq[15][SOAK_KQ];
static volatile uint8_t s_soak_kh[15], s_soak_kt[15];
static volatile int16_t s_soak_enc;
static uint16_t s_soak_srs;
static uint32_t s_soak_stk_min = 0xFFFFFFFFu;
/* The previous run's fault record (libplay BOOT_RECORD 0x1FFF7FF0: CFSR,
 * HFSR, PC, LR, xPSR at words 1..5), read before anything can overwrite it
 * and cleared so the next boot reports only a new fault. */
static uint32_t s_soak_br[12];
static uint8_t s_soak_br_sent;

/* SOAK fault catcher: store the registers in the fault record (words 1..5
 * as libplay does, 7 = marker, 8..10 = BFAR, MMFAR, SP) and soft-reset, so
 * the next boot can report where the app died.  Does not touch the
 * bootloader: it is an ordinary system reset of the running app. */
#define SOAK_FAULT_MARK 0xFA17FA17u
void soak_fault_c(uint32_t *frame);
__attribute__((naked, noreturn)) static void soak_fault(void)
{
    __asm volatile(
        "tst lr, #4\n"
        "ite eq\n"
        "mrseq r0, msp\n"
        "mrsne r0, psp\n"
        "b soak_fault_c\n"
    );
}

__attribute__((noreturn)) void soak_fault_c(uint32_t *frame)
{
    volatile uint32_t *br = (volatile uint32_t *)0x1FFF7FF0u;

    br[1] = SystemControl->SCB_CFSR;
    br[2] = SystemControl->SCB_HFSR;
    br[3] = frame[6];
    br[4] = frame[5];
    br[5] = frame[7];
    br[8] = SystemControl->SCB_BFAR;
    br[9] = SystemControl->SCB_MMFAR;
    br[10] = (uint32_t)frame;
    br[7] = SOAK_FAULT_MARK;
    SystemControl->SCB_AIRCR = 0x05FA0004u;
    for (;;) { }
}

/* SOAK stall detector: the main loop bumps g_soak_hb every pass.  SysTick
 * (priority 0x20, above USB and every main-context work) watches it; if it
 * has not moved for 8 s, record where the CPU was and soft-reset. */
static volatile uint32_t s_soak_hb;
void (*soak_tick_orig)(void);
void soak_tick_c(uint32_t *frame);
__attribute__((naked)) static void soak_tick(void)
{
    __asm volatile(
        "tst lr, #4\n"
        "ite eq\n"
        "mrseq r0, msp\n"
        "mrsne r0, psp\n"
        "push {r4, lr}\n"
        "bl soak_tick_c\n"
        "pop {r4, lr}\n"
        "ldr r12, =soak_tick_orig\n"
        "ldr r12, [r12]\n"
        "bx r12\n"
    );
}

void soak_tick_c(uint32_t *frame)
{
    static uint32_t last_hb, last_ms, last_stage;
    uint32_t now = hal_millis(), hb = s_soak_hb;
    uint32_t stg = *(volatile uint32_t *)(0x1FFF7FF0u + 44u);

    /* Armed only once the main loop is demonstrably running (a slow boot must
     * never look like a stall: the first soak14 build reset-looped on that). */
    if (hb != last_hb || hb < 8u || now < 6000u) {
        last_hb = hb;
        last_ms = now;
        last_stage = stg;
        return;
    }
    /* A project load is one long synchronous operation: a slow card is
     * progress, not a stall.  Give every load stage its own budget, and
     * restart the clock when the stage advances.  Stage 9 is the post-load
     * list refresh; without it, a read that used most of the 8 s window
     * resets the board just after the project was applied. */
    if (stg != last_stage) {
        last_stage = stg;
        last_ms = now;
    }
    if ((uint32_t)(now - last_ms) <= soak_stage_limit_ms(stg)) return;
    {
        volatile uint32_t *br = (volatile uint32_t *)0x1FFF7FF0u;

        br[1] = 0x57A11u;
        br[2] = hb;
        br[3] = frame[6];
        br[4] = frame[5];
        br[5] = frame[7];
        br[8] = 0u;
        br[9] = 0u;
        br[10] = (uint32_t)frame;
        br[7] = SOAK_FAULT_MARK;
        SystemControl->SCB_AIRCR = 0x05FA0004u;
        for (;;) { }
    }
}

/* Hardware watchdog: 20 s on the 1 kHz LPO (STCTRLH CLKSRC=1; 0 would be the
 * bus clock, a sub-millisecond timeout).  It is armed only 5 s after boot, so
 * a slow boot can never loop, and the main loop refreshes it every pass.  It
 * does not depend on the CPU running, so it also catches a bus or driver hang;
 * a watchdog reset keeps RAM, so the load-stage word survives it. */
static uint8_t s_soak_wd_armed;
static void soak_wdog_service(uint32_t now_ms)
{
    uint32_t pm;

    if (!s_soak_wd_armed && now_ms < 5000u) return;
    __asm volatile ("mrs %0, primask\n cpsid i" : "=r"(pm) :: "memory");
    if (!s_soak_wd_armed) {
        s_soak_wd_armed = 1u;
        WDOG->WDOG_UNLOCK = 0xC520u;
        WDOG->WDOG_UNLOCK = 0xD928u;
        WDOG->WDOG_STCTRLH = 0x0113u;     /* WDOGEN, CLKSRC=LPO, ALLOWUPDATE */
        WDOG->WDOG_TOVALH = 0u;
        WDOG->WDOG_TOVALL = 20000u;
        WDOG->WDOG_PRESC = 0u;
    }
    WDOG->WDOG_REFRESH = 0xA602u;
    WDOG->WDOG_REFRESH = 0xB480u;
    __asm volatile ("msr primask, %0" :: "r"(pm) : "memory");
}

/* Paint the unused stack below the current SP (minus a margin), so the
 * lowest unpainted word later shows the deepest the stack has been. */
void soak_init(void)
{
    uint32_t sp, pm, *w;

    {
        volatile uint32_t *br = (volatile uint32_t *)0x1FFF7FF0u;
        int i;

        s_soak_br[11] = br[11];      /* load stage, survives a watchdog reset */
        if (br[7] == SOAK_FAULT_MARK) {
            for (i = 1; i < 12; i++) s_soak_br[i] = br[i];
            s_soak_br[0] = 1u;
        }
        for (i = 1; i < 12; i++) br[i] = 0u;
        soak_tick_orig = hal_get_exception_handler(HAL_EXC_SYSTICK);
        if (soak_tick_orig)
            (void)hal_set_exception_handler(HAL_EXC_SYSTICK, soak_tick);
        (void)hal_set_exception_handler(HAL_EXC_HARDFAULT, soak_fault);
        (void)hal_set_exception_handler(HAL_EXC_MEMMANAGE, soak_fault);
        (void)hal_set_exception_handler(HAL_EXC_BUSFAULT, soak_fault);
        (void)hal_set_exception_handler(HAL_EXC_USAGEFAULT, soak_fault);
    }
    s_soak_srs = (uint16_t)(((uint16_t)RCM->RCM_SRS1 << 8) | RCM->RCM_SRS0);
    /* Interrupts off: an ISR frame below SP must not be painted over. */
    __asm__ volatile ("mrs %0, primask\n cpsid i" : "=r"(pm) :: "memory");
    __asm__ volatile ("mov %0, sp" : "=r"(sp));
    for (w = _ebss; (uint32_t)(w + 1) < sp - 256u; w++) *w = SOAK_PAINT;
    __asm__ volatile ("msr primask, %0" :: "r"(pm) : "memory");
}

static uint32_t soak_stack_headroom(void)
{
    const uint32_t *w = _ebss;

    while (w < _stack_top && *w == SOAK_PAINT) w++;
    return (uint32_t)((const uint8_t *)w - (const uint8_t *)_ebss);
}

int soak_knob_take(int k)
{
    int d;

    if (k < 0 || k >= 15) return 0;
    if (s_soak_kh[k] == s_soak_kt[k]) return 0;
    d = s_soak_kq[k][s_soak_kh[k]];
    s_soak_kh[k] = (uint8_t)((s_soak_kh[k] + 1u) % SOAK_KQ);
    return d;
}

int soak_enc_take(void)
{
    int d = s_soak_enc;

    s_soak_enc = 0;
    return d;
}

static int soak_num(const char **p, int *out)
{
    int neg = 0, v = 0, any = 0;

    while (**p == ' ') (*p)++;
    if (**p == '-') { neg = 1; (*p)++; }
    while (**p >= '0' && **p <= '9') { v = v * 10 + (**p - '0'); (*p)++; any = 1; }
    *out = neg ? -v : v;
    return any;
}

static void soak_bulk_status(char *out, size_t cap);

static int sync_clamp(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static int s_ls_count;
static void soak_ls_cb(void *ctx, const fat32_entry_t *e)
{
    const char *n;
    char line[SYSLOG_LINE];

    (void)ctx;
    if (!e || (e->attr & 0x10u)) return;
    n = (const char *)e->name;
    s_ls_count++;
    if (!strstr(n, "UNDO") && !strstr(n, ".UND") && !strstr(n, ".BAK") &&
        !strstr(n, ".TMP") && !strstr(n, "AUTO"))
        return;
    ui_snprintf(line, sizeof line, "F %s %u", n, (unsigned)e->size);
    usb_syslog_emit(line);
}

/* --------------------------------------------------------- SES dump ---- *
 * SES is a multi-line dump: 64 ON cells are 66 SysEx messages, more than the
 * USB-MIDI TX ring (128 small packets) can hold at once.  Sending the whole
 * clip inside the command made midi_send() reject lines once the ring filled
 * up, so the host saw 63/64 or 62/64 cells.
 *
 * Instead the command only snapshots the clip descriptor and the poll emits
 * one line per main-loop USB pass.  A line is committed only after
 * send_sysex_line() accepted it; midi_send() rejects a message atomically
 * (no partial write), so a full ring simply retries the same line on the
 * next 1 ms pass.  Nothing here blocks, waits or spins, and every line
 * (header, cells, SE) is delivered in order. */
enum { SES_DUMP_IDLE = 0, SES_DUMP_HEAD, SES_DUMP_CELLS, SES_DUMP_END };

typedef struct {
    const ses_bank_t *bank;     /* bank captured at command time (resident) */
    int16_t track;
    int16_t col;
    int16_t clip;               /* clip index, -1 = no clip                 */
    int16_t steps;              /* clip length at start, -1 = no clip       */
    int16_t zoom;
    int16_t lane;               /* next cell to inspect                     */
    int16_t step;
    uint8_t used;
    uint8_t state;
} ses_dump_t;

static ses_dump_t s_ses_dump;

static void ses_dump_start(void)
{
    const ses_bank_t *b = ses_active_const(&g_ses);
    int col = b ? (int)b->live[g_track] : -1;
    int ci = ses_clip_index(g_track, col);
    const ses_clip_t *c = (b && ci >= 0) ? &b->clip[ci] : NULL;

    s_ses_dump.bank = b;
    s_ses_dump.track = (int16_t)g_track;
    s_ses_dump.col = (int16_t)col;
    s_ses_dump.clip = (c && ci >= 0) ? (int16_t)ci : -1;
    s_ses_dump.steps = c ? (int16_t)c->steps : -1;
    /* A corrupt descriptor must not make one poll pass scan 8 x 65535
     * cells; the model's real maximum is SES_MAX_STEPS. */
    if (s_ses_dump.steps > SES_MAX_STEPS) s_ses_dump.steps = SES_MAX_STEPS;
    s_ses_dump.zoom = c ? (int16_t)c->zoom : -1;
    s_ses_dump.used = c ? c->used : 0u;
    s_ses_dump.lane = 0;
    s_ses_dump.step = 0;
    s_ses_dump.state = SES_DUMP_HEAD;
}

static int ses_dump_send_end(void)
{
    if (send_sysex_line(SYSLOG_KIND_LOG, "SE") != 0) return 0;
    s_ses_dump.state = SES_DUMP_IDLE;
    return 1;
}

/* Try to emit exactly one line.  Returns 1 when one line was accepted, 0 when
 * the TX ring is full (nothing was consumed; call again next pass). */
static int ses_dump_step(void)
{
    char line[SYSLOG_LINE];

    if (s_ses_dump.state == SES_DUMP_HEAD) {
        ui_snprintf(line, sizeof line, "SES %d %d %d %d %d",
                    (int)s_ses_dump.track, (int)s_ses_dump.col,
                    (int)s_ses_dump.steps, (int)s_ses_dump.zoom,
                    (int)s_ses_dump.used);
        if (send_sysex_line(SYSLOG_KIND_LOG, line) != 0) return 0;
        s_ses_dump.state = (s_ses_dump.used && s_ses_dump.clip >= 0 &&
                            s_ses_dump.steps > 0)
                           ? SES_DUMP_CELLS : SES_DUMP_END;
        return 1;
    }
    if (s_ses_dump.state == SES_DUMP_CELLS) {
        const ses_bank_t *b = s_ses_dump.bank;
        int lane = s_ses_dump.lane;
        int step = s_ses_dump.step;

        while (lane < SEQ_LANE_COUNT) {
            const seq_lane_step_t *s;

            if (step >= (int)s_ses_dump.steps) {
                lane++;
                step = 0;
                continue;
            }
            s = ses_clip_cell_const(b, s_ses_dump.clip, lane, step);
            if (s && (s->flags & SEQ_LANE_FLAG_ON)) {
                ui_snprintf(line, sizeof line, "S %d %d %d %d %d",
                            lane, step, (int)s->note, (int)s->velocity,
                            (int)s->length);
                if (send_sysex_line(SYSLOG_KIND_LOG, line) != 0)
                    return 0;                /* retry this cell next pass */
                s_ses_dump.lane = (int16_t)lane;
                s_ses_dump.step = (int16_t)(step + 1);
                return 1;
            }
            step++;
        }
        s_ses_dump.state = SES_DUMP_END;
    }
    if (s_ses_dump.state == SES_DUMP_END) return ses_dump_send_end();
    return 0;
}

static int soak_cmd(const char *cmd)
{
    const char *p = cmd + 2;
    int a = 0, b = 0;

    if (cmd[0] == 'P' && (cmd[1] == 'D' || cmd[1] == 'U') &&
        soak_num(&p, &a) && a >= 0 && a < 160) {
        hal_input_push(HAL_EV_PAD, (uint8_t)a, cmd[1] == 'D' ? 1 : 0);
        return 1;
    }
    if (cmd[0] == 'B' && (cmd[1] == 'D' || cmd[1] == 'U') &&
        soak_num(&p, &a) && a >= 0 && a < 12) {
        hal_input_push(HAL_EV_BUTTON, (uint8_t)(8 + a), cmd[1] == 'D' ? 1 : 0);
        return 1;
    }
    p = cmd + 1;
    if (cmd[0] == 'K' && cmd[1] == ' ' && soak_num(&p, &a) &&
        soak_num(&p, &b) && a >= 0 && a < 15) {
        uint8_t nt = (uint8_t)((s_soak_kt[a] + 1u) % SOAK_KQ);

        if (nt != s_soak_kh[a]) {                  /* full: drop, never merge */
            s_soak_kq[a][s_soak_kt[a]] = (int16_t)b;
            s_soak_kt[a] = nt;
        }
        return 1;
    }
    if (strncmp(cmd, "KNOB ", 5) == 0) {
        /* Read back one contextual knob: normalised 0..1000 and the exact
         * value string the tile draws.  The gate closes its knob loop on
         * this instead of guessing accelerated detents. */
        ui_knob_slot_t slots[15];
        const char *q = cmd + 5;
        int i = 0;

        if (soak_num(&q, &i) && i >= 0 && i < 15) {
            char line[SYSLOG_LINE];

            u1_knob_mode_slots(g_shift ? 1 : 0, slots);
            ui_snprintf(line, sizeof line, "NK %d %d %s", i,
                        (int)(slots[i].norm * 1000.0f + 0.5f),
                        slots[i].value[0] ? slots[i].value : "-");
            usb_syslog_emit(line);
            return 1;
        }
    }
    if (strcmp(cmd, "UI") == 0) {
        const step_lane_track_t *st = step_lane_track(g_track);
        char line[SYSLOG_LINE];

        ui_snprintf(line, sizeof line,
                    "UI %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d",
                    (int)g_u1.mode, (int)g_ui_ctx.page, g_track,
                    (int)u4_active_overlay(), g_shift ? 1 : 0,
                    g_playing ? 1 : 0,
                    st ? (int)st->zoom : -1, st ? (int)st->rate : -1,
                    st ? (int)st->steps : -1,
                    st ? (int)st->sel_lane : -2, st ? (int)st->sel_step : -1,
                    st ? (int)st->brush.v[STEP_PARAM_NOTE] : -1,
                    st ? (int)st->brush.v[STEP_PARAM_VEL] : -1,
                    st ? (int)st->brush.v[STEP_PARAM_LEN] : -1,
                    (int)g_engine.tracks[g_track & 15].type,
                    ui_sound_engine_chosen(g_track) ? 1 : 0);
        usb_syslog_emit(line);
        return 1;
    }
    if (strcmp(cmd, "CLIP") == 0) {
        const step_lane_track_t *st = step_lane_track(g_track);
        char line[SYSLOG_LINE];
        int lane, step;

        if (!st) return 1;
        ui_snprintf(line, sizeof line, "CLIP %d %d %d %d", g_track,
                    (int)st->steps, (int)st->zoom, (int)st->rate);
        (void)send_sysex_line(SYSLOG_KIND_LOG, line);
        for (lane = 0; lane < STEP_LANES; lane++) {
            for (step = 0; step < (int)st->steps && step < STEP_MAX_STEPS;
                 step++) {
                const step_lane_cell_t *c = &st->cell[lane][step];

                if (!c->on) continue;
                ui_snprintf(line, sizeof line, "C %d %d %d %d %d %04x",
                            lane, step, (int)c->v[STEP_PARAM_NOTE],
                            (int)c->v[STEP_PARAM_VEL],
                            (int)c->v[STEP_PARAM_LEN],
                            (unsigned)c->lock);
                (void)send_sysex_line(SYSLOG_KIND_LOG, line);
            }
        }
        (void)send_sysex_line(SYSLOG_KIND_LOG, "CE");
        return 1;
    }
    if (strcmp(cmd, "SES") == 0) {
        /* Start the paced dump; usb_syslog_poll() emits header, one line per
         * ON cell and SE as the USB TX ring accepts them. */
        ses_dump_start();
        return 1;
    }
    if (strcmp(cmd, "SESN") == 0) {
        /* One-line clip summary: the gate's authoritative count and content
         * hash (FNV-1a over each ON cell), independent of the paced SES
         * dump. */
        const ses_bank_t *b = ses_active_const(&g_ses);
        int col = b ? (int)b->live[g_track] : -1;
        int ci = ses_clip_index(g_track, col);
        const ses_clip_t *c = (b && ci >= 0) ? &b->clip[ci] : NULL;
        uint32_t h = 2166136261u;
        int n = 0, lane, step;
        char line[SYSLOG_LINE];

        if (c && c->used) {
            for (lane = 0; lane < SEQ_LANE_COUNT; lane++) {
                for (step = 0; step < (int)c->steps; step++) {
                    const seq_lane_step_t *s =
                        ses_clip_cell_const(b, ci, lane, step);
                    const uint8_t *p = (const uint8_t *)s;
                    uint32_t i;

                    if (!s || !(s->flags & SEQ_LANE_FLAG_ON)) continue;
                    n++;
                    for (i = 0; i < sizeof *s; i++)
                        h = (h ^ p[i]) * 16777619u;
                    h = (h ^ (uint32_t)(lane * 257 + step)) * 16777619u;
                }
            }
        }
        ui_snprintf(line, sizeof line, "SESN %d %d %d %d %08x", g_track,
                    col, c ? (int)c->steps : -1, n, (unsigned)h);
        (void)send_sysex_line(SYSLOG_KIND_LOG, line);
        return 1;
    }
    if (strcmp(cmd, "SYNC") == 0) {
        const step_lane_track_t *st = step_lane_track(g_track);
        proj_pattern_t *pat = u2_active_pattern(g_track);
        ses_bank_t *b = ses_active(&g_ses);
        int ci = ses_clip_index(g_track, 0);
        int is_sample = composer_is_sample_track(track_type());
        int steps = st ? (int)st->steps : (pat ? (int)pat->lanes.steps : 0);
        int zoom = st ? (int)st->rate
                      : (pat ? (int)pat->lanes.zoom : SEQ_LANE_ZOOM_16);
        int lane, step;

        if (!pat || !b || !st || ci < 0 || steps < 1 ||
            steps > SES_MAX_STEPS ||
            ses_clip_resize(b, ci, steps, zoom) != 0) {
            usb_syslog_emit("SYNC FAIL");
            return 1;
        }
        (void)seq_lane_pattern_resize(&pat->lanes, steps);
        pat->lanes.zoom = (uint8_t)zoom;
        pat->used = 1u;
        (void)proj_pattern_set_length(
            pat, (uint32_t)steps * seq_lane_zoom_ticks((uint8_t)zoom));
        for (lane = 0; lane < SEQ_LANE_COUNT; lane++) {
            for (step = 0; step < steps; step++) {
                const step_lane_cell_t *c = &st->cell[lane][step];
                seq_lane_step_t *d = ses_clip_cell(b, ci, lane, step);
                int glide;

                if (!d) continue;
                seq_lane_defaults(d);
                if (!c->on) {
                    if (c->lock & STEP_LANE_USER_LOCK)
                        d->flags = SEQ_LANE_FLAG_LOCKED;
                    continue;
                }
                d->flags = (uint8_t)(SEQ_LANE_FLAG_ON |
                    ((c->lock & STEP_LANE_USER_LOCK)
                         ? SEQ_LANE_FLAG_LOCKED : 0u) |
                    (is_sample ? SEQ_LANE_FLAG_SAMPLE : 0u));
                if (!is_sample && (c->link & STEP_LINK_ON) &&
                    (c->link & 7u) != (unsigned)lane)
                    d->flags |= (uint8_t)(SEQ_LANE_FLAG_LINK |
                        ((c->link & 7u) << SEQ_LANE_LINK_SHIFT));
                glide = c->v[STEP_PARAM_GLIDE];
                d->note = (uint8_t)sync_clamp(c->v[STEP_PARAM_NOTE],
                                           SEQ_LANE_NOTE_MIN,
                                           SEQ_LANE_NOTE_MAX);
                d->velocity = (uint8_t)sync_clamp(c->v[STEP_PARAM_VEL], 1, 127);
                d->length = (uint8_t)sync_clamp(c->v[STEP_PARAM_LEN], 3, 255);
                d->glide = is_sample
                    ? (uint8_t)(sync_clamp(glide, 1, 64) - 1)
                    : (uint8_t)sync_clamp(glide, 0, 100);
                d->ratchet = seq_lane_ratchet_pack(
                    c->v[STEP_PARAM_RATCH], c->v[STEP_PARAM_RRATE]);
                d->rslope = (int8_t)sync_clamp(c->v[STEP_PARAM_RSLOPE],
                                            -100, 100);
                d->rpitch = (int8_t)sync_clamp(c->v[STEP_PARAM_RPITCH],
                                            -12, 12);
                d->nudge = (int8_t)sync_clamp(c->v[STEP_PARAM_NUDGE],
                                           -50, 50);
                d->chance = (uint8_t)sync_clamp(c->v[STEP_PARAM_CHANCE],
                                             0, 100);
                d->action = (uint8_t)sync_clamp(c->v[STEP_PARAM_ACTION], 0,
                                             SEQ_LANE_ACT_COUNT - 1);
            }
        }
        b->live[g_track] = 0;
        b->pat[0].clip[g_track] = 0;
        b->pat[0].used = 1u;
        ses_view_publish(&g_ses);
        usb_syslog_emit("SYNC OK");
        return 1;
    }
    if (strcmp(cmd, "PAT") == 0) {
        const ses_bank_t *b = ses_active_const(&g_ses);
        char line[SYSLOG_LINE];
        int i, t;

        if (!b) return 1;
        for (i = 0; i < SES_PATTERNS; i++) {
            const ses_pattern_t *p = &b->pat[i];

            if (!p->used) continue;
            ui_snprintf(line, sizeof line, "P %d", i);
            for (t = 0; t < SES_TRACKS; t++) {
                size_t l = strlen(line);

                if (l + 5u >= sizeof line) break;
                ui_snprintf(line + l, sizeof line - l, " %d",
                            (int)p->clip[t]);
            }
            (void)send_sysex_line(SYSLOG_KIND_LOG, line);
        }
        (void)send_sysex_line(SYSLOG_KIND_LOG, "PE");
        return 1;
    }
    if (strcmp(cmd, "SLOTS") == 0) {
        const ses_bank_t *b = ses_active_const(&g_ses);
        char line[SYSLOG_LINE];
        int i;

        if (!b) return 1;
        for (i = 0; i < SES_SLOTS; i++) {
            if (b->slot[i].pat < 0) continue;
            ui_snprintf(line, sizeof line, "L %d %d %d", i,
                        (int)b->slot[i].pat, (int)b->slot[i].reps);
            (void)send_sysex_line(SYSLOG_KIND_LOG, line);
        }
        (void)send_sysex_line(SYSLOG_KIND_LOG, "LE");
        return 1;
    }
    if (strcmp(cmd, "LS") == 0) {
        char line[SYSLOG_LINE];
        int rc;

        s_ls_count = 0;
        rc = fat32_list(&g_fs, "/", soak_ls_cb, NULL);
        ui_snprintf(line, sizeof line, "LS rc=%d n=%d", rc, s_ls_count);
        usb_syslog_emit(line);
        return 1;
    }
    if (strcmp(cmd, "SWAPU") == 0) {
        char line[SYSLOG_LINE];
        int rc = proj_swap_apply(0);

        ui_snprintf(line, sizeof line, "SWAPU rc=%d", rc);
        usb_syslog_emit(line);
        return 1;
    }
    if (strcmp(cmd, "REN") == 0) {
        char line[SYSLOG_LINE];
        int a = fat32_rename(&g_fs, "/UNDO_A.UND", "RECOVER.PS2");
        int b = fat32_rename(&g_fs, "/UNDO_B.UND", "RECOVER2.PS2");

        ui_snprintf(line, sizeof line, "REN a=%d b=%d", a, b);
        usb_syslog_emit(line);
        return 1;
    }
    if (strcmp(cmd, "SDRM") == 0) {
        char line[SYSLOG_LINE];
        int rc = mount_sd();

        ui_snprintf(line, sizeof line, "SDRM rc=%d", rc);
        usb_syslog_emit(line);
        return 1;
    }
    if (strcmp(cmd, "BULK") == 0) {
        char line[SYSLOG_LINE];

        soak_bulk_status(line, sizeof line);
        usb_syslog_emit(line);
        return 1;
    }
    if (strcmp(cmd, "UPD") == 0) {
        /* Ask for the bootloader (update mode) from software.  This chip
         * family's convention is BKPT #251 with interrupts off; whatever
         * watches for it takes over.  If nothing answers the BKPT raises a
         * fault, soak_fault soft-resets the app, and the board is back in a
         * few seconds.  Nothing is written anywhere. */
        __asm volatile ("cpsid i" ::: "memory");
        __asm volatile ("bkpt #251");
        for (;;) { }
    }
    if (strcmp(cmd, "MX") == 0) {
        g_audio_max = 0u;       /* per-task CPU peak (BUG_HUNT W-09) */
        { int i; for (i = 0; i < 8; i++) g_ph_worst[i] = 0u; }
        block_prep_mark(&g_block_prep);
        return 1;
    }
    if (strcmp(cmd, "CRC") == 0) {
        /* Project memory checksums, compared with the simulator running the
         * same script (tools/song_test).  ~0.2 s of main loop for 2.7 MB. */
        const proj_project_t *pj = proj_get();
        char line[SYSLOG_LINE];
        int t;

        if (!pj) return 1;
        ui_snprintf(line, sizeof line, "CRC proj=%08x",
                    (unsigned)seq_crc32(pj, sizeof *pj));
        usb_syslog_emit(line);
        for (t = 0; t < 16; t += 4) {
            ui_snprintf(line, sizeof line, "CRCT %d %08x %08x %08x %08x", t,
                        (unsigned)seq_crc32(&pj->track[t], sizeof pj->track[t]),
                        (unsigned)seq_crc32(&pj->track[t + 1], sizeof pj->track[t]),
                        (unsigned)seq_crc32(&pj->track[t + 2], sizeof pj->track[t]),
                        (unsigned)seq_crc32(&pj->track[t + 3], sizeof pj->track[t]));
            usb_syslog_emit(line);
        }
        return 1;
    }
    if (cmd[0] == 'E' && cmd[1] == ' ' && soak_num(&p, &a)) {
        s_soak_enc = (int16_t)(s_soak_enc + a);
        return 1;
    }
    return 0;
}

/* Commands the host queued over EP0 (vendor request 0x4E): the same text
 * commands as the SysEx channel, which the board does not receive today. */
/* File put over EP0 (no card reader needed).  kind 10: begin, a = size bits
 * 16..23, b = size low 16; kind 11: one name character (a, 0 ends the name
 * and opens the file); kind 12: three data bytes (a, b lo, b hi); kind 13:
 * end, reports the byte count and CRC32.  SOAK builds only. */
static fat32_file_t s_put_f;
static char s_put_name[16];
static uint32_t s_put_size, s_put_got, s_put_crc, s_put_fill;
static uint32_t s_put_t0, s_put_sd_us;
static uint8_t s_put_buf[512] UI_SDRAM;
static uint8_t s_put_st;                       /* 0 idle, 1 name, 2 data */

/* Bulk file data arrives on the vendor OUT endpoint (EP2) through the
 * libplay midi_sink hook.  The USB ISR only copies into this ring; the
 * main loop drains it into put_byte(), so SD writes stay off the ISR. */
#define SOAK_BULK_RING 8192u
static volatile uint8_t s_bulk_ring[SOAK_BULK_RING] UI_SDRAM;
static volatile uint16_t s_bulk_head, s_bulk_tail;
static volatile uint8_t s_bulk_ready;
static volatile uint32_t s_bulk_drop;

static uint32_t soak_bulk_free(void)
{
    uint16_t h = s_bulk_head, t = s_bulk_tail;

    return (uint32_t)((t - h - 1u) & (SOAK_BULK_RING - 1u));
}

static void soak_bulk_status(char *out, size_t cap)
{
    ui_snprintf(out, cap, "BK free=%u got=%u drop=%u st=%d",
                (unsigned)soak_bulk_free(), (unsigned)s_put_got,
                (unsigned)s_bulk_drop, s_put_st == 2u ? 0 : (int)s_put_st);
}

static void put_flush(void)
{
    uint32_t put = 0;
    uint32_t t0;

    if (s_put_fill && s_put_st == 2) {
        t0 = hal_micros();
        if (fat32_file_write(&s_put_f, s_put_buf, s_put_fill, &put) != 0 ||
            put != s_put_fill)
            s_put_st = 0xFFu;
        s_put_sd_us += hal_micros() - t0;
    }
    s_put_fill = 0u;
}

static void put_finish(void)
{
    char line[SYSLOG_LINE];

    put_flush();
    if (s_put_st == 2u) {
        if (fat32_file_close(&s_put_f) != 0) s_put_st = 0xFFu;
        else (void)fat32_sync(&g_fs);
    }
    ui_snprintf(line, sizeof line, "PUT %s st=%d got=%u crc=%08x",
                s_put_name, s_put_st == 2u ? 0 : -1, (unsigned)s_put_got,
                (unsigned)~s_put_crc);
    usb_syslog_emit(line);
    ui_snprintf(line, sizeof line, "PUTT ms=%u sd=%u drop=%u",
                (unsigned)((hal_micros() - s_put_t0) / 1000u),
                (unsigned)(s_put_sd_us / 1000u), (unsigned)s_bulk_drop);
    usb_syslog_emit(line);
    s_put_st = 0u;
    s_bulk_ready = 0u;
    s_bulk_head = s_bulk_tail = 0u;
}

static void put_byte(uint8_t b)
{
    if (s_put_st != 2 || s_put_got >= s_put_size) return;
    s_put_buf[s_put_fill++] = b;
    {   /* running CRC32 (zlib polynomial), compared by the host */
        uint32_t c = s_put_crc ^ b;
        int i;
        for (i = 0; i < 8; i++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        s_put_crc = c;
    }
    s_put_got++;
    if (s_put_fill == sizeof s_put_buf) put_flush();
}

static void soak_bulk_sink(uint8_t b)
{
    uint16_t next;

    if (!s_bulk_ready) return;
    next = (uint16_t)((s_bulk_head + 1u) & (SOAK_BULK_RING - 1u));
    if (next == s_bulk_tail) {
        s_bulk_drop++;
        return;
    }
    s_bulk_ring[s_bulk_head] = b;
    s_bulk_head = next;
}

static void soak_bulk_drain(void)
{
    while (s_bulk_tail != s_bulk_head) {
        uint8_t b = s_bulk_ring[s_bulk_tail];

        s_bulk_tail = (uint16_t)((s_bulk_tail + 1u) & (SOAK_BULK_RING - 1u));
        put_byte(b);
    }
    if (s_bulk_ready && s_put_st == 2u && s_put_got >= s_put_size)
        put_finish();
}

static void put_inject(int kind, int a, int b)
{
    switch (kind) {
    case 10:
        s_put_size = ((uint32_t)a << 16) | (uint16_t)b;
        s_put_got = 0u; s_put_fill = 0u; s_put_crc = 0xFFFFFFFFu;
        s_put_name[0] = '\0'; s_put_st = 1u;
        s_put_t0 = hal_micros(); s_put_sd_us = 0u;
        s_bulk_head = s_bulk_tail = 0u; s_bulk_ready = 0u; s_bulk_drop = 0u;
        break;
    case 11:
        if (s_put_st != 1u) break;
        if (a) {
            size_t l = strlen(s_put_name);
            if (l < sizeof s_put_name - 2u) {
                s_put_name[l] = (char)a; s_put_name[l + 1u] = '\0';
            }
        } else {
            char path[20];
            ui_snprintf(path, sizeof path, "/%s", s_put_name);
            s_put_st = (fat32_open_write_size(&g_fs, path, s_put_size,
                                              &s_put_f) == 0) ? 2u : 0xFFu;
            if (s_put_st == 2u) {
                s_bulk_ready = 1u;
                usb_syslog_emit("BULK READY");
            } else {
                usb_syslog_emit("BULK FAIL");
            }
        }
        break;
    case 12:
        put_byte((uint8_t)a); put_byte((uint8_t)b); put_byte((uint8_t)(b >> 8));
        break;
    case 13:
        put_finish();
        break;
    }
}

static void soak_drain_inject(void)
{
    static const char *const text[] = { "", "PING", "PLAY", "STOP", "STATS",
                                        "CRC", "MX", "UPD" };
    uint16_t v, ix;
    int n;

    for (n = 0; n < 64 && hal_usb_inject_pop(&v, &ix); n++) {
        char c[24];
        int kind = v & 0xFF, a = v >> 8, b = (int16_t)ix;

        switch (kind) {
        case 1: ui_snprintf(c, sizeof c, "PD %d", a); break;
        case 2: ui_snprintf(c, sizeof c, "PU %d", a); break;
        case 3: ui_snprintf(c, sizeof c, "BD %d", a); break;
        case 4: ui_snprintf(c, sizeof c, "BU %d", a); break;
        case 5: ui_snprintf(c, sizeof c, "K %d %d", a, b); break;
        case 6: ui_snprintf(c, sizeof c, "E %d", b); break;
        case 9:
            if (a < 1 || a > 7) continue;
            ui_snprintf(c, sizeof c, "%s", text[a]);
            break;
        case 14:
            ui_snprintf(c, sizeof c, "UI");
            break;
        case 15:
            if (a >= 15) continue;
            ui_snprintf(c, sizeof c, "KNOB %d", a);
            break;
        case 16:
            ui_snprintf(c, sizeof c, "BULK");
            break;
        case 17:
            ui_snprintf(c, sizeof c, "CLIP");
            break;
        case 18:
            ui_snprintf(c, sizeof c, "SES");
            break;
        case 19:
            ui_snprintf(c, sizeof c, "SYNC");
            break;
        case 20:
            ui_snprintf(c, sizeof c, "PAT");
            break;
        case 21:
            ui_snprintf(c, sizeof c, "SLOTS");
            break;
        case 22:
            ui_snprintf(c, sizeof c, "SESN");
            break;
        case 23:
            ui_snprintf(c, sizeof c, "LS");
            break;
        case 24:
            ui_snprintf(c, sizeof c, "SWAPU");
            break;
        case 25:
            ui_snprintf(c, sizeof c, "REN");
            break;
        case 26:
            ui_snprintf(c, sizeof c, "SDRM");
            break;
        case 10: case 11: case 12: case 13:
            put_inject(kind, a, (int)ix);
            continue;
        default: continue;
        }
        handle_text(c);
    }
}

static void soak_line(uint32_t now_ms)
{
    char line[SYSLOG_LINE];
    uint32_t h = soak_stack_headroom();

    midi_stats_t ms;

    if (h < s_soak_stk_min) s_soak_stk_min = h;
    {   /* worst callback since MX, split by phase (percent of one callback) */
        uint32_t w[8], i;

        for (i = 0; i < 8u; i++)
            w[i] = (uint32_t)(((uint64_t)g_ph_worst[i] * 100u) / AUDIO_PERIOD_CYCLES);
        ui_snprintf(line, sizeof line,
                    "WK dt=%u pre=%u rnd=%u gain=%u fxm=%u tail=%u bus=%u mod=%u",
                    (unsigned)w[0], (unsigned)w[1], (unsigned)w[2], (unsigned)w[3],
                    (unsigned)w[4], (unsigned)w[5], (unsigned)w[6], (unsigned)w[7]);
        usb_syslog_emit(line);
    }
    if (!s_soak_br_sent && now_ms > 3000u) {
        s_soak_br_sent = 1u;
        ui_snprintf(line, sizeof line, "BR f=%u cfsr=%x hfsr=%x pc=%x lr=%x",
                    (unsigned)s_soak_br[0], (unsigned)s_soak_br[1],
                    (unsigned)s_soak_br[2], (unsigned)s_soak_br[3],
                    (unsigned)s_soak_br[4]);
        usb_syslog_emit(line);
        ui_snprintf(line, sizeof line, "BR2 psr=%x bfar=%x mmfar=%x sp=%x",
                    (unsigned)s_soak_br[5], (unsigned)s_soak_br[8],
                    (unsigned)s_soak_br[9], (unsigned)s_soak_br[10]);
        usb_syslog_emit(line);
        ui_snprintf(line, sizeof line, "BR3 stage=%u srs=%x", (unsigned)s_soak_br[11], (unsigned)s_soak_srs);
        usb_syslog_emit(line);
    }
    {   /* block-prep context, measured apart from the audio callback */
        dsp_comb2_spare_stats_t cs;

        dsp_comb2_spare_stats(&cs);
        ui_snprintf(line, sizeof line,
                    "PREP max=%u last=%u runs=%u hit=%u miss=%u rdy=%u "
                    "mh=%u mm=%u md=%u",
                    (unsigned)g_block_prep.cycles_max,
                    (unsigned)g_block_prep.cycles_last,
                    (unsigned)g_block_prep.runs,
                    (unsigned)cs.hits, (unsigned)cs.misses,
                    (unsigned)dsp_comb2_spare_ready(),
                    (unsigned)g_mod_audio.prep_hits,
                    (unsigned)g_mod_audio.prep_misses,
                    (unsigned)mod_events_dropped());
        usb_syslog_emit(line);
    }
    midi_stats(MIDI_PORT_USB, &ms);
    /* USB MIDI receive counters: bytes, decoded messages, malformed,
     * dropped (queue full) -- shows where host -> board input is lost. */
    ui_snprintf(line, sizeof line,
                "SOAK up=%u stk=%u srs=%x rxb=%u rxm=%u mal=%u drp=%u st=%u ph=%u,%u,%u",
                (unsigned)(now_ms / 1000u), (unsigned)s_soak_stk_min,
                (unsigned)s_soak_srs, (unsigned)ms.rx_bytes,
                (unsigned)ms.rx_messages, (unsigned)ms.rx_malformed,
                (unsigned)ms.rx_dropped, (unsigned)g_soak_st_cyc,
                (unsigned)g_eng_prof[1], (unsigned)g_eng_prof[2], (unsigned)g_eng_prof[3]);
    (void)send_sysex_line(SYSLOG_KIND_LOG, line);
    /* Real glitch/control counters (the old SOAK "und" is g_drops). */
    {
        uint32_t pc = g_control_count ? g_control_count : 1u;

        ui_snprintf(line, sizeof line,
                    "PERF und=%u late=%u drop=%u pv=%u lm=%u cm=%u",
                    (unsigned)hal_audio_underruns, (unsigned)g_seq_late,
                    (unsigned)g_drops, (unsigned)g_pendsv_last_cycles,
                    (unsigned)(g_loop_max / (COMPOSER_CYCLES_PER_US * 1000u)),
                    (unsigned)((uint64_t)g_control_sum / pc /
                               (COMPOSER_CYCLES_PER_US * 1000u)));
        (void)send_sysex_line(SYSLOG_KIND_LOG, line);
    }
    {
        uint32_t d[6];

        hal_usb_midi_debug(d);
        ui_snprintf(line, sizeof line, "USBD e3=%x b0=%x b1=%x o2=%u o3=%u si=%u",
                    (unsigned)d[0], (unsigned)d[1], (unsigned)d[2],
                    (unsigned)d[3], (unsigned)d[4], (unsigned)d[5]);
        (void)send_sysex_line(SYSLOG_KIND_LOG, line);
    }
    {
        uint32_t e[8];

        hal_usb_midi_debug2(e);
        ui_snprintf(line, sizeof line,
                    "USBE cfg=%x,%x now=%x,%x addr=%x n=%x ep2=%x st=%x",
                    (unsigned)e[0], (unsigned)e[1], (unsigned)e[2],
                    (unsigned)e[3], (unsigned)e[4], (unsigned)e[5],
                    (unsigned)e[6], (unsigned)e[7]);
        (void)send_sysex_line(SYSLOG_KIND_LOG, line);
    }
}
#endif

void usb_syslog_poll(uint32_t now_ms)
{
    uint32_t drops = g_drops;

#if SOAK
    static uint8_t s_bulk_init;

    if (!s_bulk_init) {
        hal_usb_set_midi_sink(soak_bulk_sink);
        s_bulk_init = 1u;
    }
    s_soak_hb++;
    (void)soak_wdog_service;     /* hardware watchdog removed: it boot-looped the board */
    soak_drain_inject();
    soak_bulk_drain();
#endif

    if (drops != s_last_drops) {
        char w[32];
        s_last_drops = drops;
        ui_snprintf(w, sizeof w, "WARN drops=%u", (unsigned)drops);
        usb_syslog_emit(w);
    }
    if (s_q_head != s_q_tail) {
        if (send_sysex_line(SYSLOG_KIND_LOG, s_q[s_q_head]) == 0)
            s_q_head = (uint8_t)((s_q_head + 1u) % SYSLOG_Q_CAP);
    }
#if SOAK
    else if (s_ses_dump.state != SES_DUMP_IDLE) {
        /* One syslog line per USB pass.  The dump yields to queued logs so
         * ordinary telemetry keeps flowing, and retries on the next pass if
         * the USB TX ring was full. */
        (void)ses_dump_step();
    }
#endif
    if (s_force_stat || (uint32_t)(now_ms - s_last_stat_ms) >= 1000u) {
        s_force_stat = 0u;
        s_last_stat_ms = now_ms;
        emit_telemetry();
#if SOAK
        soak_line(now_ms);
#endif
    }
}

void usb_syslog_handle_sysex(const uint8_t *data, size_t len)
{
    char cmd[32];
    size_t n, i;

    if (!data || len < 7u) return;
    if (data[0] != 0xF0u || data[len - 1u] != 0xF7u) return;
    if (data[1] != SYSLOG_TAG0 || data[2] != SYSLOG_TAG1 ||
        data[3] != SYSLOG_TAG2 || data[4] != SYSLOG_TAG3 ||
        data[5] != SYSLOG_KIND_CMD)
        return;
    n = len - 7u;
    if (n >= sizeof cmd) n = sizeof cmd - 1u;
    for (i = 0u; i < n; i++) cmd[i] = (char)data[6u + i];
    cmd[n] = '\0';
    handle_text(cmd);
}

/* One text command, from SysEx or (SOAK) the EP0 inject ring. */
static void handle_text(const char *cmd)
{
#if SOAK
    if (soak_cmd(cmd)) return;
#endif
    if (strcmp(cmd, "PING") == 0) {
        usb_syslog_emit("PONG");
    } else if (strcmp(cmd, "STATS") == 0) {
        s_force_stat = 1u;
    } else if (strcmp(cmd, "PLAY") == 0) {
        if (!g_playing) {
            (void)seq_cmd_push(CMD_SEQ_START, 0, 0, 0, 0.0f);
            g_playing = 1;
            g_u1.playing = 1;
        }
        usb_syslog_emit("OK PLAY");
    } else if (strcmp(cmd, "STOP") == 0) {
        if (g_playing) {
            (void)seq_cmd_push(CMD_SEQ_STOP, 0, 0, 0, 0.0f);
            g_playing = 0;
            g_u1.playing = 0;
        }
        usb_syslog_emit("OK STOP");
    }
}
