/* SD block hooks, mount, project load/save, undo, set load and project IO.
 *
 * Moved verbatim out of main.c.
 */
#include "composer_internal.h"
#include "step_lane.h"
#include "usb_syslog.h"
#include "sd_retry.h"
#include "model/session_file.h"

#include "engine/engines/fm.h"
#include "engine/engines/wavetable.h"

/* ------------------------------------------------------------------ SD ---- */

static int sd_read_raw(uint32_t lba, void *buf)
{
    return hal_sd_read_block(lba, buf);
}

/* Single-sector reads retry, then drop the card to the slow clock for the
 * session (sd_retry.h).  The FAT layer's bulk path falls back to these on a
 * failed CMD18, so it inherits the same recovery. */
static sd_retry_t s_sd_retry = { sd_read_raw, hal_sd_set_clock, 0, 0, 0, 0 };

static int sd_read(void *ctx, uint32_t lba, void *buf)
{
    int down = 0;
    int rc;

    (void)ctx;
    rc = sd_retry_read(&s_sd_retry, lba, buf, &down);
    if (down) {
        char line[40];

        hal_debug_misc[0] = 0u;           /* the card is now at 375 kHz */
        ui_snprintf(line, sizeof line, "SD SLOW lba=%u", (unsigned)lba);
        usb_syslog_emit(line);
    }
    return rc;
}

static int sd_read_multi(void *ctx, uint32_t lba, void *buf, uint32_t count)
{
    (void)ctx;
    return hal_sd_read_blocks(lba, buf, count);
}

static int sd_write(void *ctx, uint32_t lba, const void *buf)
{
    (void)ctx;
    return hal_sd_write_block(lba, buf);
}

/* FAT device sync: wait for the card's internal programming/cache to
 * settle before an atomic rename is considered committed. */
static int sd_sync(void *ctx)
{
    (void)ctx;
    return hal_sd_sync();
}

/* Project-load phase marks (SOAK image only): backup, read, apply, FX/finish.
 * The line is emitted after stage 9; the project-list refresh logs separately
 * as LDL so a slow scan cannot hide in the total. */
#if SOAK
static uint32_t s_load_us[10];
static uint32_t s_load_bytes;
#define LOAD_MARK(i) (s_load_us[i] = (uint32_t)hal_micros())
#else
#define LOAD_MARK(i) ((void)0)
#endif

int mount_sd(void)
{
    fat32_dev_t dev = { sd_read, sd_write, NULL, sd_sync, NULL,
                        sd_read_multi };
    int rc = -1;
    int fast = 0;

    /* The card can answer the first init after a heavy write sequence with
     * a transient error.  Retry a few times with a short settle gap before
     * declaring the card absent (previously this needed a full power cycle
     * just to re-run hal_sd_init). */
    for (int tries = 0; tries < 3; tries++) {
        uint32_t t0;

        rc = hal_sd_init();
        if (rc == 0) break;
        t0 = hal_millis();
        while ((uint32_t)(hal_millis() - t0) < 20u) { }
    }
    if (rc != 0) {
        ui_snprintf(g_status, sizeof g_status, "SD INIT %d", rc);
        return -1;
    }
    /* Init runs at 375 kHz (10 ms per 512-byte block).  The card and the
     * 4-bit bus support 6 MHz, which is what makes a 200 KB project load in
     * under a second instead of eight.  Mount at the fast clock; if the
     * card does not take it, fall back before anything is read again. */
    if (hal_sd_set_clock(1) == 0) fast = 1;
    rc = fat32_mount(&g_fs, &dev);
    if (rc != 0 && fast) {
        fast = 0;
        (void)hal_sd_set_clock(0);
        rc = fat32_mount(&g_fs, &dev);
    }
    if (rc != 0) {
        /* A stale/failed mount can also be cured by one more card init at
         * the slow clock; do not leave the session with an unmounted card
         * until the next power cycle. */
        (void)hal_sd_init();
        fast = 0;
        (void)hal_sd_set_clock(0);
        rc = fat32_mount(&g_fs, &dev);
    }
    if (rc != 0) {
        ui_snprintf(g_status, sizeof g_status, "SD MOUNT FAIL");
        return -1;
    }
    hal_debug_misc[0] = (uint32_t)fast;
    s_sd_retry.fast = fast;
    /* A power cut between the atomic rename steps can leave the project as
     * .BAK (target missing) or a stale .TMP; recover before the first load. */
    if (fat32_recover_atomic(&g_fs, g_proj_path) != 0)
        ui_snprintf(g_status, sizeof g_status, "SD RECOVER ERR");
    else
        ui_snprintf(g_status, sizeof g_status, "SD READY");
    for (int b = 0; b < PRESET_LIB_ENGINES; b++) {
        const char *bp = preset_lib_bank_path(b);

        if (bp) (void)fat32_recover_atomic(&g_fs, bp);
    }
    preset_lib_set_fs(&g_preset_fs);
    preset_lib_load_all();
    return 0;
}

UI_SIZE static int preset_board_read(void *user, const char *path, void *buf,
                                     uint32_t cap, uint32_t *got)
{
    (void)user;
    if (!hal_sd_ready() || !path) return -1;
    return fat32_read_file(&g_fs, path, buf, cap, got);
}

UI_SIZE static int preset_board_write(void *user, const char *path,
                                      const void *buf, uint32_t len)
{
    (void)user;
    if (!hal_sd_ready() || !path) return -1;
    return fat32_write_file_atomic(&g_fs, path, buf, len);
}

const preset_lib_fs_t g_preset_fs = {
    NULL, preset_board_read, preset_board_write
};

static int seq_wait_ack(uint32_t sent, uint32_t timeout_ms)
{
    uint32_t deadline = hal_millis() + timeout_ms;
    uint32_t spins = 0;

    while ((int32_t)(g_seq_ack - sent) < 0) {
#ifdef SIM_BUILD
        control_pendsv();       /* the simulator runs control inline */
#else
        /* audio_cb() returns early while g_engine_hold == 1, so re-pend
         * PendSV here in case more than 8 commands were queued ahead of us. */
        composer_pendsv_kick();
#endif
        if ((int32_t)(hal_millis() - deadline) >= 0) return -1;
        if (++spins > 2000000u) return -1;
    }
    return 0;
}

static void pendsv_mask(void)
{
#ifndef SIM_BUILD
    __asm volatile("msr basepri, %0" :: "r"(0xF0u) : "memory");
    __asm volatile("dsb 0xf" ::: "memory");
#endif
}

static void pendsv_unmask(void)
{
#ifndef SIM_BUILD
    uint32_t zero = 0;

    __asm volatile("msr basepri, %0" :: "r"(zero) : "memory");
    __asm volatile("dsb 0xf" ::: "memory");
#endif
}

/* Runtime project I/O: stop the sequencer through the control ring and wait
 * for the acknowledgment before touching seq_t.  PendSV is then masked at
 * its own priority; the audio DMA IRQ is higher and keeps running. */
static int seq_stop_for_io(void)
{
    if (seq_cmd_push(CMD_SEQ_STOP, 0, 0, 0, 0.0f) != 0) {
        ui_snprintf(g_status, sizeof g_status, "SEQ CMD FULL");
        return -1;
    }
    g_playing = 0;
    if (seq_wait_ack(g_seq_sent, 250) != 0) {
        ui_snprintf(g_status, sizeof g_status, "SEQ BUSY");
        return -1;
    }
    return 0;
}

/* Load/new/swap capture stops the sequencer through the ring so the
 * control context is not writing seq_t while the main context rewrites the
 * whole session.  Saves only mask PendSV for the snapshot now, so a SAVE
 * never interrupts playback.  The instrument must start playing again
 * afterwards: the old path left it stopped and F5 looked like a mute. */
static void seq_resume(int was_playing)
{
    if (!was_playing) return;
    if (seq_cmd_push(CMD_SEQ_START, 0, 0, 0, 0.0f) == 0)
        g_playing = 1;
    else
        ui_snprintf(g_status, sizeof g_status, "RESUME CMD FULL");
}

/* The engines' envelope extension tables live in the engines themselves
 * (ENGINE_MAX_PARAMS has no room for ~90 values), so the project's per-track
 * blob is filled from them just before a save snapshot and imported back
 * after a load.  A track on another engine keeps a zero blob. */
static void sd_export_env_tables(void)
{
    proj_project_t *p = proj_get();
    int t;

    if (!p) return;
    for (t = 0; t < PROJ_TRACKS; t++) {
        proj_track_t *tr = &p->track[t];

        memset(tr->env_ext, 0, PROJ_ENV_BYTES);
        if (tr->engine == (uint8_t)engine_type_find("fm"))
            (void)fm_env_export(t, tr->env_ext, PROJ_ENV_BYTES);
        else if (tr->engine == (uint8_t)engine_type_find("wavetable"))
            (void)wt_env_export(t, tr->env_ext, PROJ_ENV_BYTES);
        else if (tr->engine == (uint8_t)engine_type_find("sample"))
            (void)smp_env_export(t, tr->env_ext, PROJ_ENV_BYTES);
    }
}

/* The project's send levels onto the live audio state.  fx_setup() (every
 * runtime load) resets every send to 0, so this runs both when the project is
 * applied and again after the FX reset: without the second call a loaded
 * project had a reverb and a delay that received no signal (BUG_HUNT P9). */
static void apply_project_sends(void)
{
    proj_project_t *p = proj_get();
    int t;

    if (!p) return;
    for (t = 0; t < PROJ_TRACKS; t++) {
        const proj_track_t *tr = &p->track[t];

        g_fx.trk_sends[t].send_a = tr->send_a;
        g_fx.trk_sends[t].send_b = tr->send_b;
        g_fx.trk_sends[t].send_c = 0.0f;
        g_fx.trk_sends[t].post_fader = tr->send_post ? 1u : 0u;
        (void)fx_track_control_set(t, FX_PARAM_TRK_SEND_A, tr->send_a * 100.0f);
        (void)fx_track_control_set(t, FX_PARAM_TRK_SEND_B, tr->send_b * 100.0f);
    }
}

/* Apply a v2 project to the engine/sequencer after load.  The UI owns
 * editing; this is the runtime sync: tempo/scale, mixer, track sound params,
 * mute and pattern mode. */
void project_v2_apply(void)
{
    proj_project_t *p = proj_get();
    int t, i;

    seq_set_tempo(&g_la.seq, p->tempo);
    seq_scale_init(&g_la.seq.scale, p->scale_root, p->scale_type);
    for (t = 0; t < PROJ_TRACKS; t++) {
        proj_track_t *tr = &p->track[t];
        int n = tr->param_count;

        if (n > PROJ_PARAMS) n = PROJ_PARAMS;
        for (i = 0; i < n; i++)
            engine_param(&g_engine, t, i, tr->param[i]);
        engine_filter_apply(&g_engine, t, p->filter[t].v);
        /* The track's engine extension blob (the FM or wavetable envelope
         * table; versioned, clamped by the engine's import).  A missing or
         * foreign blob lands neutral. */
        if (tr->engine == (uint8_t)engine_type_find("fm")) {
            if (fm_env_import(t, tr->env_ext, PROJ_ENV_BYTES) != 0)
                fm_env_reset(t);
        } else if (tr->engine == (uint8_t)engine_type_find("wavetable")) {
            if (wt_env_import(t, tr->env_ext, PROJ_ENV_BYTES) != 0)
                wt_env_reset(t);
        } else if (tr->engine == (uint8_t)engine_type_find("sample")) {
            if (smp_env_import(t, tr->env_ext, PROJ_ENV_BYTES) != 0)
                smp_env_reset(t);
        }
        engine_set_volume(&g_engine, t, tr->level);
        engine_set_pan(&g_engine, t, tr->pan);
        /* The MIX fader shadow and its 0..127 LED copy must follow a loaded
         * project too, or the fader popup/bar would still show the previous
         * project's level. */
        {
            int tv;

            g_u1_trk_base_vol[t] = tr->level;
            tv = (int)(tr->level / MIX_LEVEL_FULL * 127.0f + 0.5f);
            if (tv < 0) tv = 0;
            if (tv > 127) tv = 127;
            g_u1.track_vol[t] = (uint8_t)tv;
            if (tr->muted) g_u1.mix_mute_mask |= (uint16_t)(1u << t);
            else g_u1.mix_mute_mask &= (uint16_t)~(1u << t);
            if (tr->soloed) g_u1.mix_solo_mask |= (uint16_t)(1u << t);
            else g_u1.mix_solo_mask &= (uint16_t)~(1u << t);
        }
        seq_set_mute(&g_la.seq, t, tr->muted);
        g_track_armed[t] = 1u;
        ui_sound_set_preset_chosen(t, 1);
    }
    apply_project_sends();
    engine_flush_params(&g_engine);
    /* The masks now mirror muted/soloed (or a fresh project's zeros); push
     * them once so a muted or non-soloed track is silent from the first
     * block and its notes are released normally. */
    u1_apply_track_audibility();
    play_set_project(&g_play, p);
    ses_view_publish(&g_ses);
    /* A loaded project re-seeds the STEP lane view from its patterns. */
    step_lane_invalidate();
    g_sample_restore_pending = 1;
}

/* Cooperative SD save.  The snapshot is built in g_project (short, the only
 * part that stops the sequencer); the card write then runs 8 KB per main-loop
 * pass so the display, buttons and knobs keep working, and the old file stays
 * valid until the final rename (temp file + backup swap, as the atomic write).
 * g_project belongs to the job until it ends: anything else that uses the
 * buffer calls save_drain() first. */
enum { SAVE_IDLE = 0, SAVE_WRITE = 1 };
#define SAVE_CHUNK 8192u
/* A live autosave runs while the instrument keeps playing: a smaller slice
 * per main-loop pass keeps input and the display responsive. */
#define AUTOSAVE_CHUNK 4096u
static struct {
    uint8_t state;
    uint8_t mark;
    uint8_t quiet;              /* live autosave: no status, no failure noise */
    int8_t rc;
    fat32_file_t f;
    uint32_t pos;
    uint32_t len;
    char target[32];
    char tmp[48];
    char bak[48];
} g_save UI_SDRAM;
static uint32_t g_save_snap_cycles;   /* snapshot build, DWT cycles */
/* Live autosave completion: 1 = last background snapshot committed,
 * -1 = it failed (the UI retries without waiting for another edit),
 * 0 = none yet / one is running. */
static int8_t s_autosave_result;

/* A live autosave only does its long main-loop passes (snapshot + open,
 * and the close/rename/sync commit) once the user has left the controls
 * alone this long.  Each such pass can take tens of ms, and the main
 * encoder is sampled by the main loop, so a pass mid-twist ate clicks. */
#define AUTOSAVE_QUIET_MS 2000u
/* save_drain() finishes the job now, whatever the controls are doing. */
static uint8_t s_save_force;

static int autosave_input_busy(void)
{
    uint32_t now = hal_millis();
    int i;

    if (s_save_force) return 0;
    if ((uint32_t)(now - g_user_input_ms) < AUTOSAVE_QUIET_MS) return 1;
    for (i = 0; i < 15; i++)
        if (g_u1_knob_wake[i].awake) return 1;
    return 0;
}

static const char *save_basename(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

/* ----------------------------------------------------------- resume ------ */

/* The small card record that makes the next power-on open the session the
 * user was last on.  It lives beside the projects (RESUME.CFG), so the
 * project browser never lists it.  `project` is the file SAVE writes to;
 * AUTOSAVE means the newest state is the automatic copy taken after the
 * last SAVE (the boot then reports the session as unsaved); FRESH means the
 * last project operation was NEW PROJECT / FACTORY RESET, so the next boot
 * starts empty instead of reopening an older file. */
#define RESUME_PATH "RESUME.CFG"
/* The live snapshot is internal: the .LIV extension keeps it out of the
 * project browser.  AUTOSAVE.SYN is the older visible name, still accepted
 * when booting a card written by the previous firmware. */
#define AUTOSAVE_PATH "AUTOSAVE.LIV"
#define AUTOSAVE_LEGACY "AUTOSAVE.SYN"
#define RESUME_MAGIC 0x3153524Du     /* "MRS1" */
#define RESUME_VERSION 1u
#define RESUME_F_AUTOSAVE 0x0001u
#define RESUME_F_FRESH    0x0002u
/* The autosave was taken while the named project was the one actually in
 * RAM.  Old records and records written after a failed load lack it: such a
 * state must be committed with SAVE AS, never by overwriting the name. */
#define RESUME_F_TRUSTED  0x0004u
#define RESUME_NAME_MAX   16u
#define RESUME_BYTES      32u
#define RESUME_BOOT_MAX   5

/* The record already on the card, so a live autosave that keeps the same
 * project/flags does not rewrite the directory every two seconds. */
static char s_resume_name[RESUME_NAME_MAX];
static uint16_t s_resume_flags;
static uint8_t s_resume_valid;
/* 1 when the RAM state is known to belong to g_proj_path (loaded from it,
 * explicitly saved to it, or a deliberate NEW).  A failed/partial load, or
 * a boot resumed from an older untrusted autosave, clears it so SAVE cannot
 * silently overwrite a different project. */
static uint8_t s_proj_path_trusted = 1;

static uint32_t resume_sum(const uint8_t *b, uint32_t n)
{
    uint32_t h = 2166136261u;

    while (n--) {
        h ^= *b++;
        h *= 16777619u;
    }
    return h;
}

static uint32_t resume_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void resume_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* Record where the live session came from.  `project` is the 8.3 name SAVE
 * writes to; flags says whether the live snapshot holds the newest state or
 * the project is a deliberate NEW.  A failed write is not fatal: the next
 * boot then falls back to COMPOSER.SYN / AUTOSAVE.SYN. */
UI_SIZE static void resume_note(const char *project, uint16_t flags)
{
    uint8_t b[RESUME_BYTES];
    const char *name = (project && project[0]) ? save_basename(project)
                                               : PROJECT_PATH;
    size_t n;

    if (!hal_sd_ready()) return;
    if (s_proj_path_trusted) flags |= RESUME_F_TRUSTED;
    if (s_resume_valid && s_resume_flags == flags &&
        strcmp(s_resume_name, name) == 0)
        return;
    memset(b, 0, sizeof b);
    resume_wr32(b, RESUME_MAGIC);
    b[4] = (uint8_t)RESUME_VERSION;
    b[5] = (uint8_t)(RESUME_VERSION >> 8);
    b[6] = (uint8_t)flags;
    b[7] = (uint8_t)(flags >> 8);
    n = strlen(name);
    if (n > RESUME_NAME_MAX - 1u) n = RESUME_NAME_MAX - 1u;
    memcpy(b + 8, name, n);
    resume_wr32(b + 24, resume_sum(b, 24u));
    /* The state file is already committed; this is the tiny pointer that
     * tells the next boot which state is newest.  A transient card error
     * must not make the pointer lag behind, so retry a few times before the
     * next autosave gets another chance. */
    for (int i = 0; i < 3; i++) {
        if (fat32_write_file_atomic(&g_fs, RESUME_PATH, b, sizeof b) != 0)
            continue;
        s_resume_valid = 1;
        s_resume_flags = flags;
        ui_snprintf(s_resume_name, sizeof s_resume_name, "%s", name);
        return;
    }
}

UI_SIZE static int resume_read(char *project, size_t cap, uint16_t *flags)
{
    uint8_t b[RESUME_BYTES];
    uint16_t version, fl;
    uint32_t len = 0;

    if (!hal_sd_ready()) return 0;
    if (fat32_read_file(&g_fs, RESUME_PATH, b, sizeof b, &len) != 0 ||
        len < 28u)
        return 0;
    version = (uint16_t)((uint16_t)b[4] | ((uint16_t)b[5] << 8));
    if (resume_rd32(b) != RESUME_MAGIC || version != RESUME_VERSION)
        return 0;
    if (resume_rd32(b + 24) != resume_sum(b, 24u)) return 0;
    fl = (uint16_t)((uint16_t)b[6] | ((uint16_t)b[7] << 8));
    if (project && cap) {
        size_t n = 0;

        while (n + 1u < cap && n < RESUME_NAME_MAX && b[8 + n]) {
            project[n] = (char)b[8 + n];
            n++;
        }
        project[n] = '\0';
    }
    if (flags) *flags = fl;
    s_resume_valid = 1;
    s_resume_flags = fl;
    if (project)
        ui_snprintf(s_resume_name, sizeof s_resume_name, "%s", project);
    return 1;
}

static void save_fail(const char *msg)
{
    (void)fat32_file_close(&g_save.f);
    (void)fat32_unlink(&g_fs, g_save.tmp);
    if (g_save.mark) proj_mark_dirty();
    if (g_save.quiet) s_autosave_result = -1;
    g_save.state = SAVE_IDLE;
    g_save.rc = -1;
    if (!g_save.quiet)
        ui_snprintf(g_status, sizeof g_status, "%s", msg);
}

static void save_commit(void)
{
    int had;

    g_loop_op = g_save.quiet ? "AUTOSAVE-COMMIT" : "SAVE-COMMIT";
    (void)fat32_file_close(&g_save.f);
    if (fat32_sync(&g_fs) != 0) { save_fail("SAVE SYNC ERR"); return; }
    had = fat32_exists(&g_fs, g_save.target);
    if (had) {
        if (fat32_rename(&g_fs, g_save.target, save_basename(g_save.bak)) != 0 ||
            fat32_sync(&g_fs) != 0) {
            save_fail("SAVE SWAP ERR");
            return;
        }
    }
    if (fat32_rename(&g_fs, g_save.tmp, save_basename(g_save.target)) != 0) {
        if (had)
            (void)fat32_rename(&g_fs, g_save.bak, save_basename(g_save.target));
        save_fail("SAVE RENAME ERR");
        return;
    }
    (void)fat32_sync(&g_fs);
    if (had) {
        (void)fat32_unlink(&g_fs, g_save.bak);
        (void)fat32_sync(&g_fs);
    }
    if (g_save.mark) {
        if (strcmp(g_save.target, g_proj_path) != 0)
            ui_snprintf(g_proj_path, sizeof g_proj_path, "%s", g_save.target);
        s_proj_path_trusted = 1;
        ui_snprintf(g_status, sizeof g_status, "SAVED %u B",
                    (unsigned)g_save.len);
    } else if (!g_save.quiet) {
        ui_snprintf(g_status, sizeof g_status, "AUTOSAVE %u B",
                    (unsigned)g_save.len);
    }
    g_save.state = SAVE_IDLE;
    g_save.rc = 0;
    if (g_save.quiet) s_autosave_result = 1;
    /* The next start resumes this state: the named file after SAVE / SAVE
     * AS, or the live snapshot after an automatic copy. */
    resume_note(g_proj_path, g_save.mark ? 0u : RESUME_F_AUTOSAVE);
    /* The file only exists now: the PROJECT list scanned the card when the
     * save started, so it must look again.  The live snapshot (.LIV) is
     * never listed, so it does not cost a full directory scan. */
    if (!g_save.quiet) ui_project_files_changed();
    if (!g_save.quiet) g_ui_sent_sig = 0;
}

int save_active(void) { return g_save.state != SAVE_IDLE; }

/* One bounded step (<= 8 KB of card write).  Safe to call every pass. */
void save_service(void)
{
    uint32_t n, put = 0;

    if (g_save.state != SAVE_WRITE) return;
    n = g_save.len - g_save.pos;
    if (n > (uint32_t)(g_save.quiet ? AUTOSAVE_CHUNK : SAVE_CHUNK))
        n = (uint32_t)(g_save.quiet ? AUTOSAVE_CHUNK : SAVE_CHUNK);
    if (n) {
        if (fat32_file_write(&g_save.f, g_project + g_save.pos, n, &put) != 0 ||
            put == 0) {
            save_fail("SAVE WRITE ERR");
            return;
        }
        g_save.pos += put;
    }
    if (g_save.quiet) g_loop_op = "AUTOSAVE-WRITE";
    if (g_save.len && !g_save.quiet)
        ui_snprintf(g_status, sizeof g_status, "SAVING %u%%",
                    (unsigned)(g_save.pos * 100u / g_save.len));
    if (g_save.pos >= g_save.len) {
        /* The data is written; the commit is the long pass.  A live
         * autosave waits for the controls to be left alone. */
        if (g_save.quiet && autosave_input_busy()) return;
        save_commit();
    }
}

static void save_drain(void)
{
    s_save_force = 1u;
    while (g_save.state != SAVE_IDLE) save_service();
    s_save_force = 0u;
}

/* Build the snapshot and open the temp file; the write is left to
 * save_service().  Returns 0 when the job started.
 *
 * `quiet` is the live autosave: no status line, no failure noise.  A save
 * never stops the sequencer; the audio callback keeps draining its lookahead
 * FIFO.  The snapshot is normally taken with PendSV masked (the control pump
 * pauses for the few milliseconds the 768 KB build takes, so the file is
 * coherent).  A quiet snapshot while the transport runs leaves PendSV alone:
 * a live crash copy may mix an edit that lands mid-copy, which is harmless
 * and is superseded by the next snapshot; the foreground never pauses. */
static int save_begin(const char *path, int mark, int quiet)
{
    const char *target = (path && path[0]) ? path : g_proj_path;
    size_t len;
    int was_playing;
    int was_quiet = g_save.quiet;
    int mask_pendsv;

    if (!hal_sd_ready()) {
        if (!quiet) ui_snprintf(g_status, sizeof g_status, "NO SD CARD");
        return -1;
    }
    /* Never drain a running save here: that wrote the rest of the file in
     * one main-loop pass (the PROJECT freeze).  A user SAVE may cancel a
     * background autosave (its snapshot is superseded by this one); a
     * second user save still waits, and an autosave retries later. */
    if (g_save.state != SAVE_IDLE) {
        if (!quiet && was_quiet) {
            (void)fat32_file_close(&g_save.f);
            (void)fat32_unlink(&g_fs, g_save.tmp);
            g_save.state = SAVE_IDLE;
            g_save.rc = -1;
            s_autosave_result = -1;
        } else {
            if (!quiet) ui_snprintf(g_status, sizeof g_status, "SAVE BUSY");
            return -1;
        }
    }
    g_save.quiet = (uint8_t)(quiet != 0);
    if (strlen(target) >= sizeof g_save.target ||
        fat32_sibling_name(target, "TMP", g_save.tmp, sizeof g_save.tmp) != 0 ||
        fat32_sibling_name(target, "BAK", g_save.bak, sizeof g_save.bak) != 0) {
        if (!quiet) ui_snprintf(g_status, sizeof g_status, "SAVE NAME ERR");
        return -1;
    }
    was_playing = g_playing;
    mask_pendsv = !(quiet && was_playing);
    if (mask_pendsv) pendsv_mask();
    g_loop_op = mark ? "SAVE-SNAP" : "AUTOSAVE-SNAP";
    {
        uint32_t t_snap = hal_cpu_cycles();

        sd_export_env_tables();
        len = project_file_save(&g_engine, proj_get(), g_project,
                                sizeof g_project);
        g_save_snap_cycles = hal_cpu_cycles() - t_snap;
    }
    if (mask_pendsv) pendsv_unmask();
    if (len == 0) {
        if (!quiet) ui_snprintf(g_status, sizeof g_status, "SAVE BUILD FAIL");
        return -1;
    }
    if (fat32_recover_atomic(&g_fs, target) != 0 ||
        fat32_open_write_size(&g_fs, g_save.tmp, (uint32_t)len,
                              &g_save.f) != 0) {
        if (!quiet) ui_snprintf(g_status, sizeof g_status, "SAVE OPEN ERR");
        return -1;
    }
    ui_snprintf(g_save.target, sizeof g_save.target, "%s", target);
    g_save.pos = 0;
    g_save.len = (uint32_t)len;
    g_save.mark = (uint8_t)(mark != 0);
    g_save.rc = 0;
    /* Edits made while the card is written must stay "unsaved". */
    if (mark) g_proj_dirty = 0;
    if (quiet) s_autosave_result = 0;
    g_save.state = SAVE_WRITE;
    if (!quiet) ui_snprintf(g_status, sizeof g_status, "SAVING...");
    return 0;
}

int save_project(void)
{
    /* The RAM state is not known to belong to g_proj_path (failed load, or
     * a resumed older autosave): a plain SAVE must not overwrite it. */
    if (!s_proj_path_trusted) {
        ui_snprintf(g_status, sizeof g_status, "SAVE AS FIRST");
        return -1;
    }
    return save_begin(g_proj_path, 1, 0);
}

static int load_project_read_path(const char *path, uint32_t *len_out)
{
    const char *target = (path && path[0]) ? path : PROJECT_PATH;
    uint32_t len = 0;

    save_drain();
    if (!hal_sd_ready()) {
        ui_snprintf(g_status, sizeof g_status, "NO SD CARD");
        return -1;
    }
    if (fat32_read_file(&g_fs, target, g_project, sizeof g_project,
                        &len) != 0) {
        ui_snprintf(g_status, sizeof g_status, "NO %s", target);
        return -1;
    }
    if (len == 0) {
        ui_snprintf(g_status, sizeof g_status, "EMPTY PROJECT");
        return -1;
    }
#if SOAK
    s_load_bytes = len;
#endif
    *len_out = len;
    return 0;
}

UI_SIZE static int load_project_apply(uint32_t len)
{
    int r;

    g_fx_project_valid = 0;
    g_fx_reload_pending = 1;
    g_fx_cmd_sent = 0;
    SOAK_STAGE(60);
    r = project_file_load(&g_engine, proj_get(), g_project, len);
    SOAK_STAGE(61);

    if (r < 0) {
        ui_snprintf(g_status, sizeof g_status, "PROJECT: %s",
                    proj_last_error());
        return -1;
    }
    seq_stop(&g_la.seq);
    play_set_running(&g_play, 0);
    SOAK_STAGE(62);
    project_v2_apply();
    SOAK_STAGE(63);
    ses_view_publish(&g_ses);
    g_proj_dirty = 0;
    ui_snprintf(g_status, sizeof g_status, "PROJECT LOADED");
    return 0;
}

/* fx_setup()/fx_track_control_init() rewrite live FX state.  The
 * audio callback may still be inside a block, so raise the engine hold and
 * wait for a callback entry that sees it (that entry returns silence without
 * touching the FX chain) before resetting anything. */
UI_SIZE static void audio_quiesce_for_fx_reset(void)
{
    uint32_t n = hal_audio_cb_count;
    uint32_t t0 = hal_millis();

    g_engine_hold = 1;
    while (hal_audio_cb_count == n && (uint32_t)(hal_millis() - t0) < 30u)
        ;
}

UI_SIZE static void project_load_finish(void)
{
    int was_hold = g_engine_hold;

    audio_quiesce_for_fx_reset();
    engine_flush_params(&g_engine);
    fx_setup();
    if (g_fx_project_valid) {
        (void)fx_global_set_values(g_fx_project_values, FX_PARAM_GLOB_COUNT);
        g_fx_project_valid = 0;
    } else {
        fx_global_init();
    }
    (void)fx_global_apply(&g_fx, (float)g_la.seq.bpm_milli * 0.001f);
    apply_project_sends();      /* fx_setup() zeroed them */
    g_fx_reload_pending = 0;
    g_fx_cmd_sent = 0;
    g_engine_hold = was_hold;
    /* A load (or a project-undo restore) is a different set of lanes; the
     * runtime bypass must not silence the new project's automation. */
    autom_bypass_clear_all();
}

/* Project-operation undo: capture the full session (project + seq +
 * model + engine) into an 8.3 file on the SD card.  RAM cannot hold two
 * 768 KB copies (the SDRAM window is 4 MB), and project ops already require
 * the card.  The sequencer is stopped only for the RAM build, then resumed. */
UI_SIZE static size_t proj_swap_capture(int slot)
{
    save_drain();
    int was_playing = g_playing;
    size_t len;

    if (slot < 0 || slot > 1 || !hal_sd_ready()) return 0;
    if (seq_stop_for_io() != 0) return 0;
    pendsv_mask();
    g_loop_op = "SWAP-SNAP";
    {
        uint32_t t_snap = hal_cpu_cycles();

        sd_export_env_tables();
        len = project_file_save(&g_engine, proj_get(), g_project,
                                sizeof g_project);
        g_save_snap_cycles = hal_cpu_cycles() - t_snap;
    }
    pendsv_unmask();
    seq_resume(was_playing);
    if (len == 0) return 0;
    if (fat32_write_file_atomic(&g_fs, g_proj_swap_name[slot], g_project,
                                (uint32_t)len) != 0)
        return 0;
    ui_snprintf(g_proj_swap_path[slot], sizeof g_proj_swap_path[slot],
                "%s", g_proj_path);
    g_proj_swap_dirty[slot] = g_proj_dirty;
    g_proj_swap_have[slot] = 1;
    return len;
}

/* Mark the current session as the one before a NEW/LOAD operation.  The
 * snapshot is one level only: a second project operation replaces it. */
UI_SIZE static int proj_swap_backup(void)
{
    if (proj_swap_capture(0) == 0) {
        ui_snprintf(g_status, sizeof g_status, "PROJECT BACKUP FAIL");
        return -1;
    }
    g_proj_swap_have[1] = 0;
    g_proj_swap_cur = -1;
    g_proj_swap_valid = 1;
    return 0;
}

/* Swap the live session with snapshot `target`.  The current session is
 * captured into the other slot first, which makes the operation redoable. */
UI_SIZE static int proj_swap_restore(int target)
{
    save_drain();
    int other = 1 - target;
    uint32_t len = 0;
    int rc;

    if (!g_proj_swap_valid || !g_proj_swap_have[target]) return -1;
    audio_quiesce_for_fx_reset();       /* see u4_proj_io_load */
    if (proj_swap_capture(other) == 0) {
        g_engine_hold = 0;
        return -1;
    }
    if (fat32_read_file(&g_fs, g_proj_swap_name[target], g_project,
                        sizeof g_project, &len) != 0 || len == 0) {
        g_engine_hold = 0;
        return -1;
    }
    audio_quiesce_for_fx_reset();
    pendsv_mask();
    rc = load_project_apply(len);
    if (rc == 0) {
        step_lookahead_refresh(atomic_load_explicit(&g_la.audio,
                                                    memory_order_acquire));
    }
    pendsv_unmask();
    g_engine_hold = 0;
    if (rc != 0) return -1;
    project_load_finish();
    ui_snprintf(g_proj_path, sizeof g_proj_path, "%s",
                g_proj_swap_path[target]);
    g_proj_dirty = g_proj_swap_dirty[target];
    g_proj_swap_cur = (int8_t)target;
    /* Project undo/redo back to a clean snapshot names the file the state
     * came from; an unsaved snapshot has no exact card copy, so leave the
     * record for AUTOSAVE to refresh. */
    if (!g_proj_dirty) resume_note(g_proj_path, 0u);
    composer_undo_init();
    return 0;
}

UI_SIZE int proj_swap_apply(int is_redo)
{
    int target;

    if (!g_proj_swap_valid) return -1;
    if (is_redo) {
        if (g_proj_swap_cur < 0) return -1;
        target = 1 - (int)g_proj_swap_cur;
    } else {
        target = g_proj_swap_cur < 0 ? 0 : 1 - (int)g_proj_swap_cur;
    }
    if (!g_proj_swap_have[target]) return -1;
    return proj_swap_restore(target);
}

typedef struct {
    char path[32];
    char shown[RESUME_NAME_MAX];
    uint8_t autosave;
} resume_candidate_t;

UI_SIZE static void resume_candidate(resume_candidate_t *c, int *n,
                                    const char *path, const char *shown,
                                    int autosave)
{
    int i;

    if (!c || !n || *n >= RESUME_BOOT_MAX || !path || !path[0]) return;
    for (i = 0; i < *n; i++)
        if (strcmp(c[i].path, path) == 0) return;
    if (fat32_recover_atomic(&g_fs, path) != 0) return;
    if (!fat32_exists(&g_fs, path)) return;
    ui_snprintf(c[*n].path, sizeof c[*n].path, "%s", path);
    ui_snprintf(c[*n].shown, sizeof c[*n].shown, "%s",
             (shown && shown[0]) ? shown : path);
    c[*n].autosave = (uint8_t)(autosave != 0);
    (*n)++;
}

/* Boot project load.  The last session wins: the resume record names the
 * project file and says whether the live snapshot has a newer state; without
 * a record the old behaviour (COMPOSER.SYN, then the autosave) still applies.
 * A FRESH record means NEW PROJECT / FACTORY RESET was the last operation,
 * so no older file is forced back on the user. */
int load_project(void)
{
    resume_candidate_t cand[RESUME_BOOT_MAX];
    char name[RESUME_NAME_MAX] = "";
    uint16_t flags = 0;
    int have, n = 0, i;

    (void)fat32_recover_atomic(&g_fs, RESUME_PATH);
    have = resume_read(name, sizeof name, &flags);
    if (have && (flags & RESUME_F_FRESH)) return -1;
    if (have) {
        if (flags & RESUME_F_AUTOSAVE)
            resume_candidate(cand, &n, AUTOSAVE_PATH,
                             name[0] ? name : PROJECT_PATH, 1);
        if (name[0])
            resume_candidate(cand, &n, name, name, 0);
        /* The named file was deleted outside Moth: its live snapshot is
         * still closer to the last session than the untouched COMPOSER.SYN. */
        resume_candidate(cand, &n, AUTOSAVE_PATH, name, 1);
    }
    /* Legacy cards (no resume record have no live snapshot yet) keep the
     * old COMPOSER.SYN order; AUTOSAVE.SYN is the old visible name. */
    resume_candidate(cand, &n, PROJECT_PATH, PROJECT_PATH, 0);
    resume_candidate(cand, &n, AUTOSAVE_PATH,
                     have && name[0] ? name : PROJECT_PATH, 1);
    resume_candidate(cand, &n, AUTOSAVE_LEGACY,
                     have && name[0] ? name : PROJECT_PATH, 1);

    for (i = 0; i < n; i++) {
        uint32_t len = 0;

        if (load_project_read_path(cand[i].path, &len) != 0) continue;
        if (load_project_apply(len) != 0) continue;
        project_load_finish();
        if (cand[i].autosave) {
            /* Only an autosave written while the named project was actually
             * in RAM may later be committed over that name.  Older records
             * and legacy AUTOSAVE.SYN are resumed read-only-until-SAVE-AS. */
            int recorded = have && (flags & RESUME_F_AUTOSAVE) &&
                           strcmp(cand[i].path, AUTOSAVE_PATH) == 0;

            s_proj_path_trusted =
                (uint8_t)(recorded && (flags & RESUME_F_TRUSTED) ? 1u : 0u);
            ui_snprintf(g_proj_path, sizeof g_proj_path, "%s",
                        cand[i].shown);
            g_proj_dirty = 1;
            ui_snprintf(g_status, sizeof g_status, "RESUMED AUTOSAVE");
        } else {
            s_proj_path_trusted = 1;
            ui_snprintf(g_proj_path, sizeof g_proj_path, "%s",
                        cand[i].path);
            g_proj_dirty = 0;
            ui_snprintf(g_status, sizeof g_status, "RESUMED %.24s",
                        cand[i].path);
        }
        resume_note(g_proj_path,
                    cand[i].autosave ? RESUME_F_AUTOSAVE : 0u);
        return 0;
    }
    return -1;
}

/* Runtime load: read the SD file with audio and PendSV still running, then
 * mask PendSV only for the RAM apply.  The slow part must never sit inside
 * the mask. */
UI_SIZE static int load_project_path_runtime(const char *path)
{
    const char *target = (path && path[0]) ? path : g_proj_path;
    uint32_t len;
    int rc;
    int was_playing = g_playing;

    SOAK_STAGE(3);
    LOAD_MARK(3);
    if (seq_stop_for_io() != 0) {
        seq_resume(was_playing);
        return -1;
    }
    SOAK_STAGE(4);
    LOAD_MARK(4);
    if (load_project_read_path(target, &len) != 0) {
        seq_resume(was_playing);
        return -1;
    }
    SOAK_STAGE(5);
    LOAD_MARK(5);
    audio_quiesce_for_fx_reset();
    SOAK_STAGE(6);
    LOAD_MARK(6);
    pendsv_mask();
    rc = load_project_apply(len);
    pendsv_unmask();
    SOAK_STAGE(7);
    LOAD_MARK(7);
    g_engine_hold = 0;
    if (rc == 0) {
        project_load_finish();
        SOAK_STAGE(8);
        LOAD_MARK(8);
        if (target != g_proj_path)
            ui_snprintf(g_proj_path, sizeof g_proj_path, "%s", target);
        s_proj_path_trusted = 1;
        g_proj_dirty = 0;
        resume_note(g_proj_path, 0u);
        composer_undo_init();
        {
            proj_project_t *p = proj_get();

            for (int t = 0; p && t < PROJ_TRACKS; t++) {
                cmd_t vc;

                memset(&vc, 0, sizeof vc);
                vc.type = CMD_VOICE_MODE;
                vc.scope = (uint8_t)t;
                vc.a = (uint16_t)(p->track[t].voice_mode ? 1 : 0);
                (void)cmd_push(&g_cmd, &vc);
            }
        }
    }
    seq_resume(was_playing);
    return rc;
}

int load_project_runtime(void)
{
    return load_project_path_runtime(g_proj_path);
}

/* ----------------------------------------------------------- CUE (seamless) */
#if defined(__arm__)
uint8_t g_cue_file[PROJECT_CAP] __attribute__((section(".project_bss"), aligned(16)));
#else
uint8_t g_cue_file[PROJECT_CAP];
#endif
cue_track_snap_t g_cue_snap[PROJ_TRACKS] UI_SDRAM;
_Atomic uint8_t g_cue_ready;
_Atomic uint8_t g_cue_swapped;
uint8_t g_cue_have_ses;

#define CUE_READ_CHUNK 8192u
static struct {
    uint8_t state;
    uint8_t file_open;
    uint8_t ses_active;
    uint8_t smp_loading;
    uint8_t smp_track;
    fat32_file_t f;
    uint32_t pos;
    uint32_t len;
    char path[32];
} g_cue UI_SDRAM;

int cue_state(void)
{
    return (int)g_cue.state;
}

const char *cue_path(void)
{
    return g_cue.path;
}

void cue_cancel(void)
{
    atomic_store_explicit(&g_cue_ready, 0u, memory_order_release);
    atomic_store_explicit(&g_cue_swapped, 0u, memory_order_release);
    g_cue_have_ses = 0;
    if (g_cue.file_open) {
        (void)fat32_file_close(&g_cue.f);
        g_cue.file_open = 0;
    }
    g_cue.ses_active = 0;
    g_cue.smp_loading = 0;
    g_cue.state = CUE_IDLE;
    ui_snprintf(g_status, sizeof g_status, "CUE CANCELLED");
}

int cue_begin(const char *path)
{
    /* A live autosave (often only waiting for the controls to rest before
     * its commit) gives way: the old snapshot stays valid on the card and
     * the next idle takes a new one. */
    if (g_save.state != SAVE_IDLE && g_save.quiet) {
        (void)fat32_file_close(&g_save.f);
        (void)fat32_unlink(&g_fs, g_save.tmp);
        g_save.state = SAVE_IDLE;
        g_save.rc = -1;
        s_autosave_result = -1;
    }
    if (g_save.state != SAVE_IDLE) {
        ui_snprintf(g_status, sizeof g_status, "SAVE BUSY");
        return -1;
    }
    if (!hal_sd_ready()) {
        ui_snprintf(g_status, sizeof g_status, "NO SD CARD");
        return -1;
    }
    if (!path || !path[0] || strlen(path) >= sizeof g_cue.path) {
        ui_snprintf(g_status, sizeof g_status, "CUE NAME ERR");
        return -1;
    }
    if (g_cue.state != CUE_IDLE)
        cue_cancel();
    if (fat32_open_read(&g_fs, path, &g_cue.f) != 0) {
        ui_snprintf(g_status, sizeof g_status, "NO %s", path);
        return -1;
    }
    if (g_cue.f.size == 0 || g_cue.f.size > sizeof g_cue_file) {
        (void)fat32_file_close(&g_cue.f);
        ui_snprintf(g_status, sizeof g_status, "CUE SIZE ERR");
        return -1;
    }
    ui_snprintf(g_cue.path, sizeof g_cue.path, "%s", path);
    g_cue.file_open = 1;
    g_cue.ses_active = 0;
    g_cue.smp_loading = 0;
    g_cue.smp_track = 0;
    g_cue.pos = 0;
    g_cue.len = g_cue.f.size;
    g_cue_have_ses = 0;
    atomic_store_explicit(&g_cue_ready, 0u, memory_order_release);
    atomic_store_explicit(&g_cue_swapped, 0u, memory_order_release);
    g_cue.state = CUE_READING;
    ui_snprintf(g_status, sizeof g_status, "CUE: LOADING");
    return 0;
}

static void cue_fail(const char *msg)
{
    if (g_cue.file_open) {
        (void)fat32_file_close(&g_cue.f);
        g_cue.file_open = 0;
    }
    g_cue.ses_active = 0;
    g_cue.smp_loading = 0;
    g_cue.state = CUE_IDLE;
    atomic_store_explicit(&g_cue_ready, 0u, memory_order_release);
    ui_snprintf(g_status, sizeof g_status, "%s", msg);
}

static int cue_check_ses(const uint8_t *buf, size_t len, int *has_ses)
{
    seq_persist_reader_t r;
    uint32_t id;
    const uint8_t *data;
    size_t size;

    *has_ses = 0;
    if (seq_persist_open(&r, buf, len) != 0) return -1;
    while (seq_persist_next(&r, &id, &data, &size) > 0) {
        (void)data;
        (void)size;
        if (id == SES_CHUNK_BANK_A) *has_ses = 1;
    }
    return 0;
}

static int cue_find_loaded_slot(const char *name)
{
    int slot;

    for (slot = 0; slot < SAMPLE_POOL_MAX_SAMPLES; slot++) {
        const char *sn;

        if (sample_lib_slot_sample(slot) < 0) continue;
        sn = sample_lib_slot_name(slot);
        if (sn && strcmp(sn, name) == 0) return slot;
    }
    return -1;
}

static int cue_find_free_slot(void)
{
    int slot;

    for (slot = 0; slot < SAMPLE_POOL_MAX_SAMPLES; slot++) {
        if (sample_lib_slot_sample(slot) < 0) return slot;
    }
    return -1;
}

static void cue_prepare_snapshots(void)
{
    proj_project_t *p = proj_back();
    int t;

    for (t = 0; t < PROJ_TRACKS; t++) {
        const proj_track_t *tr = &p->track[t];
        cue_track_snap_t *sn = &g_cue_snap[t];
        int n = tr->param_count;

        if (n > PROJ_PARAMS) n = PROJ_PARAMS;
        memset(sn, 0, sizeof *sn);
        sn->engine = tr->engine;
        sn->param_count = (uint16_t)n;
        sn->voice_mode = tr->voice_mode ? 1u : 0u;
        if (n > 0) memcpy(sn->param, tr->param, (size_t)n * sizeof(float));
        memcpy(sn->filter, p->filter[t].v, sizeof sn->filter);
        memcpy(sn->env_ext, tr->env_ext, sizeof sn->env_ext);
        sn->level = tr->level;
        sn->pan = tr->pan;
    }
}

void cue_service(void)
{
    if (atomic_exchange_explicit(&g_cue_swapped, 0u, memory_order_acq_rel)) {
        cue_finish_main();
        return;
    }
    switch (g_cue.state) {
    case CUE_IDLE:
    case CUE_READY:
        break;
    case CUE_READING: {
        uint32_t left = g_cue.len - g_cue.pos;
        uint32_t chunk = left > CUE_READ_CHUNK ? CUE_READ_CHUNK : left;
        uint32_t got = 0;

        if (chunk > 0) {
            if (fat32_file_read(&g_cue.f, g_cue_file + g_cue.pos,
                                chunk, &got) != 0) {
                cue_fail("CUE FAILED: READ ERR");
                return;
            }
            g_cue.pos += got;
        }
        if (got == 0 || g_cue.pos >= g_cue.len) {
            (void)fat32_file_close(&g_cue.f);
            g_cue.file_open = 0;
            g_cue.len = g_cue.pos;
            if (proj_bg_begin(g_cue_file, g_cue.len) != 0) {
                cue_fail("CUE FAILED: BAD FILE");
                return;
            }
            g_cue.state = CUE_PARSING;
        }
        break;
    }
    case CUE_PARSING:
        if (!proj_bg_done()) {
            int rc = proj_bg_step(4096u);

            if (rc < 0) {
                char msg[40];

                ui_snprintf(msg, sizeof msg, "CUE FAILED: %.24s",
                            proj_last_error());
                cue_fail(msg);
                return;
            }
            if (!proj_bg_done()) return;
            {
                int has_ses = 0;

                if (cue_check_ses(g_cue_file, g_cue.len, &has_ses) != 0) {
                    cue_fail("CUE FAILED: FILE");
                    return;
                }
                if (has_ses) {
                    if (ses_bg_begin(&g_ses, g_cue_file, g_cue.len) != 0) {
                        cue_fail("CUE FAILED: SESSION");
                        return;
                    }
                    g_cue.ses_active = 1;
                }
            }
        }
        if (g_cue.ses_active) {
            int rc = ses_bg_step(&g_ses, 8192u);

            if (rc < 0) {
                cue_fail("CUE FAILED: SESSION");
                return;
            }
            if (rc > 0) return;
            g_cue.ses_active = 0;
            g_cue_have_ses = 1;
        }
        g_cue.smp_track = 0;
        g_cue.smp_loading = 0;
        g_cue.state = CUE_SAMPLES;
        break;
    case CUE_SAMPLES:
        if (sample_lib_status() == SAMPLE_LIB_LOADING) return;
        if (g_cue.smp_loading) {
            g_cue.smp_loading = 0;
            if (sample_lib_status() == SAMPLE_LIB_ERROR) {
                cue_fail("CUE: SAMPLES DON'T FIT, USE LOAD");
                return;
            }
        }
        while (g_cue.smp_track < PROJ_TRACKS) {
            int t = g_cue.smp_track++;
            proj_track_t *tr = &proj_back()->track[t];
            int slot, idx;

            if (!tr->sample_name[0]) continue;
            slot = cue_find_loaded_slot(tr->sample_name);
            if (slot >= 0) {
                tr->sample_slot = (uint8_t)slot;
                tr->param[SMP_PARAM_SAMPLE] = (float)slot;
                continue;
            }
            idx = sample_lib_find(tr->sample_name);
            if (idx < 0) continue;
            slot = cue_find_free_slot();
            if (slot < 0 || sample_lib_load(idx, slot) != 0) {
                cue_fail("CUE: SAMPLES DON'T FIT, USE LOAD");
                return;
            }
            tr->sample_slot = (uint8_t)slot;
            tr->param[SMP_PARAM_SAMPLE] = (float)slot;
            g_cue.smp_loading = 1;
            return;
        }
        cue_prepare_snapshots();
        g_cue.state = CUE_READY;
        {
            const char *when = "NEXT BAR";

            if (g_ses.tr.swap_quant == SES_QUANT_NOW ||
                g_ses.tr.swap_quant == SES_QUANT_INST) {
                when = "NOW";
            } else if (g_ses.tr.swap_quant == SES_QUANT_PAT) {
                when = "PAT END";
            }
            ui_snprintf(g_status, sizeof g_status, "CUED: %.14s (%s)",
                        g_cue.path, when);
        }
        atomic_store_explicit(&g_cue_ready, 1u, memory_order_release);
        break;
    }
}

void cue_finish_main(void)
{
    proj_project_t *p = proj_get();
    int t;

    for (t = 0; t < PROJ_TRACKS; t++) {
        cmd_t c;
        const proj_track_t *tr = &p->track[t];
        int tv;

        memset(&c, 0, sizeof c);
        c.type = CMD_TRACK_SNAPSHOT;
        c.scope = (uint8_t)t;
        (void)cmd_push(&g_cmd, &c);

        g_u1_trk_base_vol[t] = tr->level;
        tv = (int)(tr->level / MIX_LEVEL_FULL * 127.0f + 0.5f);
        if (tv < 0) tv = 0;
        if (tv > 127) tv = 127;
        g_u1.track_vol[t] = (uint8_t)tv;
        if (tr->muted) g_u1.mix_mute_mask |= (uint16_t)(1u << t);
        else g_u1.mix_mute_mask &= (uint16_t)~(1u << t);
        if (tr->soloed) g_u1.mix_solo_mask |= (uint16_t)(1u << t);
        else g_u1.mix_solo_mask &= (uint16_t)~(1u << t);

        g_fx.trk_sends[t].send_a = tr->send_a;
        g_fx.trk_sends[t].send_b = tr->send_b;
        g_fx.trk_sends[t].send_c = 0.0f;
        (void)fx_track_control_set(t, FX_PARAM_TRK_SEND_A,
                                   tr->send_a * 100.0f);
        (void)fx_track_control_set(t, FX_PARAM_TRK_SEND_B,
                                   tr->send_b * 100.0f);
    }
    u1_apply_track_audibility();
    g_fx_reload_pending = 1;
    ui_snprintf(g_proj_path, sizeof g_proj_path, "%s", g_cue.path);
    g_proj_dirty = 0;
    resume_note(g_proj_path, 0u);
    composer_undo_init();
    step_lane_invalidate();
    ses_view_publish(&g_ses);
    g_ui_sent_sig = 0;
    ui_snprintf(g_status, sizeof g_status, "SWITCHED: %.24s", g_cue.path);
    g_cue.state = CUE_IDLE;
}

typedef struct {
    ui_project_entry_t *out;
    int max;
    int count;
} u4_proj_list_ctx_t;

UI_SIZE static int u4_has_ext_ci(const char *name, const char *ext)
{
    size_t nl = strlen(name);
    size_t el = strlen(ext);
    const char *p;

    if (nl < el) return 0;
    p = name + nl - el;
    for (size_t i = 0; i < el; i++) {
        char a = p[i];
        char b = ext[i];
        if (a >= 'a' && a <= 'z') a = (char)(a - 'a' + 'A');
        if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
        if (a != b) return 0;
    }
    return 1;
}

UI_SIZE static void u4_proj_list_cb(void *ctx, const fat32_entry_t *e)
{
    u4_proj_list_ctx_t *lc = (u4_proj_list_ctx_t *)ctx;
    const char *name;

    if (!lc || !e || lc->count >= lc->max) return;
    if (e->attr & 0x10u) return;
    name = (const char *)e->name;
    if (!u4_has_ext_ci(name, ".PS2") && !u4_has_ext_ci(name, ".SYN")) return;
    memset(&lc->out[lc->count], 0, sizeof lc->out[0]);
    ui_snprintf(lc->out[lc->count].name, sizeof lc->out[lc->count].name,
             "%s", name);
    lc->out[lc->count].size = e->size;
    lc->count++;
}

UI_SIZE static int u4_proj_io_list(void *user, ui_project_entry_t *out, int max)
{
    u4_proj_list_ctx_t lc;

    (void)user;
    g_loop_op = "PROJECT-LIST";
    if (!hal_sd_ready()) return -1;
    if (!out || max <= 0) return 0;
    lc.out = out;
    lc.max = max;
    lc.count = 0;
#if SOAK
    {
        uint32_t t0 = (uint32_t)hal_micros();
        int rc = fat32_list(&g_fs, "/", u4_proj_list_cb, &lc);
        char line[64];

        ui_snprintf(line, sizeof line, "LDL ms=%u n=%d",
                    (unsigned)(((uint32_t)hal_micros() - t0) / 1000u),
                    lc.count);
        usb_syslog_emit(line);
        if (rc != 0) return -1;
    }
#else
    if (fat32_list(&g_fs, "/", u4_proj_list_cb, &lc) != 0) return -1;
#endif
    return lc.count;
}

UI_SIZE static int u4_proj_io_load(void *user, const char *name)
{
    int rc;

    (void)user;
    if (cue_state() != CUE_IDLE)
        cue_cancel();
    SOAK_STAGE(1);
    LOAD_MARK(0);
    /* The whole operation runs with the audio callback held: it returns
     * silence at once, so the card work gets the whole CPU.  A project with
     * a full MOD matrix and many inserts otherwise leaves the main loop so
     * little time that the load stalls for good (BUG_HUNT P7/P8).  Slow is
     * fine; stuck is not. */
    audio_quiesce_for_fx_reset();
    if (proj_swap_backup() != 0)
        g_proj_swap_valid = 0;
    SOAK_STAGE(2);
    LOAD_MARK(1);
    rc = load_project_path_runtime(name);
    g_engine_hold = 0;
    SOAK_STAGE(9);
    LOAD_MARK(9);
#if SOAK
    {
        char line[112];
        uint32_t t = (uint32_t)hal_micros();

        if (rc == 0) {
            ui_snprintf(line, sizeof line,
                        "LD %s b=%u tot=%u bak=%u rd=%u ap=%u fx=%u",
                        name ? name : "?", (unsigned)s_load_bytes,
                        (unsigned)((t - s_load_us[0]) / 1000u),
                        (unsigned)((s_load_us[1] - s_load_us[0]) / 1000u),
                        (unsigned)((s_load_us[5] - s_load_us[4]) / 1000u),
                        (unsigned)((s_load_us[7] - s_load_us[5]) / 1000u),
                        (unsigned)((s_load_us[8] - s_load_us[7]) / 1000u));
        } else {
            ui_snprintf(line, sizeof line, "LD %s FAIL",
                        name ? name : "?");
        }
        usb_syslog_emit(line);
    }
#endif
    if (rc != 0) {
        g_proj_swap_valid = 0;
        /* The RAM state is not the requested project; never let a later
         * SAVE or autosave commit it under that name. */
        s_proj_path_trusted = 0;
    }
    return rc;
}

UI_SIZE static int u4_proj_io_save_as(void *user, const char *name)
{
    (void)user;
    g_loop_op = "SAVE";
    return save_begin(name, 1, 0);
}

UI_SIZE static int u4_proj_io_remove(void *user, const char *name)
{
    (void)user;
    if (!hal_sd_ready() || !name) return -1;
    return fat32_unlink(&g_fs, name);
}

/* The state a boot without a card project starts in: an empty project
 * model, a fresh session (SONG A/B with only the C001 set), empty STEP lanes
 * and GEN boards, the factory track sounds and FX.  NEW PROJECT and FACTORY
 * RESET share it, so neither keeps any part of the previous project.  The
 * caller holds the audio (g_engine_hold) and masks PendSV. */
UI_SIZE static void composer_fresh_state(void)
{
    proj_project_t *p = proj_get();

    proj_lane_pool_release_all(p);      /* proj_init would leak the pages */
    proj_init(p);
    ses_init(&g_ses);
    proj_set_session(&g_ses);           /* ses_init cleared the attach */
    step_lane_init();
    gen_board_init();
    load_demo();
    autom_bypass_clear_all();
    autom_win_reset(&g_autom_win);
    composer_lane_bends_clear();        /* no LANE PITCH lane is left */
    (void)autom_win_eval(&g_autom_win, p, 0, NULL, NULL);
    ses_view_publish(&g_ses);
    composer_undo_init();
    g_playing = 0;
    g_u1.playing = 0;
}

#if SOAK
/* NEW PROJECT trace (SOAK image only): how long each stage took and where
 * a refused NEW stopped. */
static void new_trace(const char *stage, uint32_t t0)
{
    char line[80];

    ui_snprintf(line, sizeof line, "NEW %s %ums play=%d st=%s", stage,
                (unsigned)(hal_millis() - t0), g_playing, g_status);
    usb_syslog_emit(line);
}
#define NEW_TRACE(stage) new_trace(stage, t_new)
#else
#define NEW_TRACE(stage) ((void)0)
#endif

UI_SIZE static int u4_proj_io_new(void *user)
{
    int was_playing = g_playing;
    uint32_t t_new = hal_millis();

    (void)user;
    (void)t_new;
    NEW_TRACE("begin");
    if (cue_state() != CUE_IDLE)
        cue_cancel();
    audio_quiesce_for_fx_reset();       /* see u4_proj_io_load */
    if (proj_swap_backup() != 0)
        g_proj_swap_valid = 0;
    NEW_TRACE("backup");
    if (seq_stop_for_io() != 0) {
        g_engine_hold = 0;
        seq_resume(was_playing);
        g_proj_swap_valid = 0;
        NEW_TRACE("refused");
        /* g_status names the reason (SEQ BUSY / SEQ CMD FULL). */
        u3_toast("NEW FAILED", g_status);
        g_ui_sent_sig = 0;
        return -1;
    }
    audio_quiesce_for_fx_reset();
    pendsv_mask();
    composer_fresh_state();
    pendsv_unmask();
    g_engine_hold = 0;
    ui_snprintf(g_proj_path, sizeof g_proj_path, "%s", PROJECT_PATH);
    g_proj_dirty = 0;
    /* A power cut before the first save of a NEW project must open the new
     * empty state, not bring an older file back.  An AUTOSAVE taken after
     * this point replaces the record (resume_note in save_commit). */
    resume_note(g_proj_path, RESUME_F_FRESH);
    select_track(0);
    u1_sync_project_state();
    u1_apply_track_audibility();
    ui_snprintf(g_status, sizeof g_status, "NEW PROJECT");
    NEW_TRACE("done");
    g_ui_sent_sig = 0;
    return 0;
}

UI_SIZE void composer_factory_reset(void)
{
    save_drain();
    (void)seq_stop_for_io();
    audio_quiesce_for_fx_reset();
    pendsv_mask();
    composer_fresh_state();
    pendsv_unmask();
    g_engine_hold = 0;
    ui_snprintf(g_proj_path, sizeof g_proj_path, "%s", PROJECT_PATH);
    g_proj_dirty = 0;
    resume_note(g_proj_path, RESUME_F_FRESH);
    select_track(0);
    u1_sync_project_state();
    u1_apply_track_audibility();
}

UI_SIZE static int u4_proj_io_dirty(void *user)
{
    (void)user;
    return g_proj_dirty != 0;
}

/* The live autosave's change token: every edit bumps it, so the writer can
 * skip the card entirely while the instrument sits idle. */
UI_SIZE static uint32_t u4_proj_io_change_gen(void *user)
{
    (void)user;
    return g_proj_edit_gen;
}

UI_SIZE static int u4_proj_io_save_active(void *user)
{
    (void)user;
    return save_active();
}

UI_SIZE static int u4_proj_io_autosave_result(void *user)
{
    (void)user;
    return s_autosave_result;
}

UI_SIZE static int u4_proj_io_autosave(void *user)
{
    (void)user;
    /* An untrusted RAM state has no safe project name to resume under; let
     * the user establish one with SAVE AS before autosaving again. */
    if (!s_proj_path_trusted) {
        s_autosave_result = -1;
        return -1;
    }
    return save_begin(AUTOSAVE_PATH, 0, 1);
}

UI_SIZE static int u4_proj_io_defer(void *user)
{
    (void)user;
    return autosave_input_busy();
}

UI_SIZE static void u4_proj_io_saved(void *user, const char *name)
{
    (void)user;
    if (name && name[0])
        ui_snprintf(g_proj_path, sizeof g_proj_path, "%s", name);
    g_proj_dirty = 0;
}

UI_SIZE static int u4_proj_io_cue(void *user, const char *name)
{
    (void)user;
    return cue_begin(name);
}

UI_SIZE static void u4_proj_io_cue_cancel(void *user)
{
    (void)user;
    cue_cancel();
}

UI_SIZE static int u4_proj_io_cue_state(void *user)
{
    (void)user;
    return cue_state();
}

/* SET list on the card: COMPOSER.SET.  If it is missing, seed it from the
 * project files so the SET screen is useful on first boot. */
const ui_project_io_t s_u4_proj_io = {
    .user = NULL,
    .list = u4_proj_io_list,
    .load = u4_proj_io_load,
    .save_as = u4_proj_io_save_as,
    .remove = u4_proj_io_remove,
    .new_project = u4_proj_io_new,
    .dirty = u4_proj_io_dirty,
    .change_gen = u4_proj_io_change_gen,
    .autosave = u4_proj_io_autosave,
    .defer = u4_proj_io_defer,
    .save_active = u4_proj_io_save_active,
    .autosave_result = u4_proj_io_autosave_result,
    .saved = u4_proj_io_saved,
    .cue = u4_proj_io_cue,
    .cue_cancel = u4_proj_io_cue_cancel,
    .cue_state = u4_proj_io_cue_state,
};
