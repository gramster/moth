#include "model/project.h"
#include "model/autom.h"
#include "rt/tempo.h"
#include "rt/fastmath.h"

#include <string.h>
#include <math.h>
#include <stdio.h>

#include "seq/persist.h"
#include "seq/seq.h"
#include "engine/engine.h"
#include "engine/engines/sample.h"
#include "model/rack.h"
#include "model/sample_lib.h"
#include "model/session.h"
#include "model/session_file.h"

/* ---- container chunks (PRJ2 payload) ---------------------------------- */
#define P2HD 0x44483250u   /* 'P2HD' */
#define P2TR 0x52543250u   /* 'P2TR' */
#define P2PT 0x54503250u   /* 'P2PT' */
#define P2PI 0x49503250u   /* 'P2PI': track/pattern index for the next P2PT */
#define P2PS 0x53503250u   /* 'P2PS': one SOUND preset record */
#define P2MI 0x494D3250u   /* 'P2MI': MIDI settings blob */
#define P2FX 0x32463250u   /* 'P2F2': master FX blob, FX v2 layout */
#define P2TX 0x32543250u   /* 'P2T2': 16 x per-track FX, 36 values */
#define P2UG 0x47553250u   /* 'P2UG': unified STEP+GEN track state (v6) */
#define P2LP 0x504C3250u   /* 'P2LP': next page belongs to this pattern */
#define P2PD 0x44503250u   /* 'P2PD': one 16-step lane page payload */
#define P2UI 0x49553250u   /* 'P2UI': opaque UI settings, <= 32 B */
#define P2FL 0x4C463250u   /* 'P2FL': FILTER page values, 16 tracks */
#define P2DM 0x4D443250u   /* 'P2DM': drum sound per MODEL, 16 tracks */
/* Unknown chunk ids are skipped by the reader, so a chunk this build no
 * longer writes loads cleanly (project_migrate_engine_ids range-checks the
 * engine ids that remain). */
/* 'P2RK': the TAPE RACK metadata (one path + eco flag per dense slot).
 * Loaded samples are reloaded from the card on project load. */
#define P2RK 0x4B523250u
#define P2RK_VERSION 1u
typedef struct {
    uint8_t version;
    uint8_t count;
    uint8_t pad[2];
} p2rk_hdr_t;
typedef struct {
    uint8_t eco;
    char path[RACK_PATH_LEN];
} p2rk_slot_t;
#if defined(__arm__)
static uint8_t s_rk_buf[sizeof(p2rk_hdr_t) +
                        RACK_MAX_SLOTS * sizeof(p2rk_slot_t)]
    __attribute__((section(".project_bss"), aligned(8)));
#else
static uint8_t s_rk_buf[sizeof(p2rk_hdr_t) +
                        RACK_MAX_SLOTS * sizeof(p2rk_slot_t)];
#endif

static void project_migrate_engine_ids(proj_project_t *p);
static void project_sanitise(proj_project_t *p);
static void project_sanitise_preset(proj_preset_t *pr);
static int project_blob_is_finite_floats(const void *buf, size_t len);

typedef struct {
    uint16_t version;
    float tempo;
    uint8_t scale_root, scale_type, ts_num, ts_den;
    uint8_t launch, count_in, rec_quantise, metronome_flags;
    uint16_t metronome_level;
} p2_header_t;

typedef struct {
    uint8_t track;
    uint8_t slot;
    uint8_t pad[2];
    proj_preset_t preset;
} p2_preset_t;

/* Older v2 files have no preset name at the end. */
#define P2PS_V1_SIZE (sizeof(p2_preset_t) - sizeof(((proj_preset_t *)0)->name))

/* v6 unified STEP+GEN state, one record per track.  `version` guards the
 * layout; a record from another version is ignored and the track keeps the
 * defaults proj_init() set.  v2 replaces the retired Ratch/Glide probability
 * pair with the OCT RANGE knob; v1 records are not migrated (no shim). */
#define P2UG_VERSION 3u
typedef struct {
    uint8_t version;
    uint8_t track;
    uint8_t source;
    uint8_t armed;
    uint8_t voices;
    uint8_t scale;
    uint8_t oct_range;
    uint8_t pad[5];
    uint32_t seed;
    float algo[SEQ_UGEN_PARAMS];
} p2_ugen_t;

/* P2LP header: the next P2PD payload is page `page` (1-based, page 0 is
 * inline in proj_pattern_t) of (track, pattern). */
typedef struct {
    uint8_t track;
    uint8_t pattern;
    uint16_t page;
    uint16_t pad[2];
} p2_lpage_t;

/* v4: the per-track/per-preset engine extension blob (env_ext) grew to
 * 128 bytes so the wavetable's nine-target envelope table fits beside the
 * FM one.  There are no older files in the wild; the version is bumped so
 * a stray file is rejected instead of misread.
 *
 * v5: the step sequencer's 8 x 16 lane grid in every pattern (seq/lane.h).
 *
 * v6: the unified STEP+GEN state (P2UG) and lane storage in 16-step pages
 * beyond the inline first page (P2LP/P2PD), so Steps goes past 16.
 *
 * v7: the session model replaces the old
 * scene/section/song/setlist storage.  P2SC (sections) and P2SG (song slots)
 * are gone and the P2ST/P2BA..P2CB chunks carry the two SONG banks.  Older
 * files are rejected, as before: no shim is written.
 *
 * v9: the performance fill is retired: the pattern fill flag, the FILL /
 * !FILL trigger conditions and the FILL-held behavior are gone.
 *
 * v10: the master FX blob (P2FX) carries only the reverb and delay values.
 *
 * v11: the header no longer stores swing and a pattern (P2PT) no longer
 * carries the unplayed note list.  Older files are rejected; no shim is
 * written.
 *
 * v12: a lane cell is 14 bytes (step vibrato and humanize are gone), a
 * ratchet carries its RATCH RATE in the high nibble, and P2UG v3 drops the
 * per-track root (one project root/scale).
 *
 * v13: the drum and sampler PAN params are gone (MIX PAN is the one pan),
 * so later drum/sampler param ids shift down by one. */
#define P2_VERSION 13u

#if defined(__arm__)
/* Project model in its own SDRAM window (the 4 MB .sdram_bss region is
 * already full with the delay/reverb lines).  Two buffers for the setlist's
 * background load and atomic pointer swap. */
static proj_project_t s_proj[2] __attribute__((section(".project_bss"), aligned(16)));
#else
static proj_project_t s_proj[2];
#endif
static uint8_t s_proj_active;
static const char *s_last_error = "ok";
static struct ses_s *s_session;

void proj_set_session(struct ses_s *s)
{
    s_session = s;
    if (s_session) ses_attach_project(s_session, proj_get());
    else seq_lane_set_source(NULL, NULL);
}

struct ses_s *proj_get_session(void)
{
    return s_session;
}

volatile uint32_t proj_autom_rev = 1u;
_Atomic uint32_t proj_autom_busy_mask = 0u;

/* Optional external banks (installed by main). */
static proj_preset_get_fn s_preset_get;
static proj_preset_set_fn s_preset_set;
static void *s_preset_user;
static proj_midi_get_fn s_midi_get;
static proj_midi_set_fn s_midi_set;
static void *s_midi_user;
static proj_fx_get_fn s_fx_get;
static proj_fx_set_fn s_fx_set;
static void *s_fx_user;
static proj_trkfx_get_fn s_trkfx_get;
static proj_trkfx_set_fn s_trkfx_set;
static void *s_trkfx_user;
static proj_ui_get_fn s_ui_get;
static proj_ui_set_fn s_ui_set;
static void *s_ui_user;

void proj_set_preset_io(proj_preset_get_fn get, proj_preset_set_fn set,
                        void *user)
{
    s_preset_get = get;
    s_preset_set = set;
    s_preset_user = user;
}

void proj_set_midi_io(proj_midi_get_fn get, proj_midi_set_fn set, void *user)
{
    s_midi_get = get;
    s_midi_set = set;
    s_midi_user = user;
}

void proj_set_fx_io(proj_fx_get_fn get, proj_fx_set_fn set, void *user)
{
    s_fx_get = get;
    s_fx_set = set;
    s_fx_user = user;
}

void proj_set_trkfx_io(proj_trkfx_get_fn get, proj_trkfx_set_fn set,
                       void *user)
{
    s_trkfx_get = get;
    s_trkfx_set = set;
    s_trkfx_user = user;
}

void proj_set_ui_io(proj_ui_get_fn get, proj_ui_set_fn set, void *user)
{
    s_ui_get = get;
    s_ui_set = set;
    s_ui_user = user;
}

proj_project_t *proj_get(void)
{
    return &s_proj[s_proj_active];
}

proj_project_t *proj_back(void)
{
    return &s_proj[s_proj_active ^ 1u];
}

void proj_init(proj_project_t *p)
{
    int t;
    int chromatic = seq_scale_type_find("chromatic");

    memset(p, 0, sizeof *p);
    p->version = P2_VERSION;
    p->lane_pool_magic = PROJ_LANE_POOL_MAGIC;
    p->tempo = 120.0f;
    p->scale_root = 0;
    p->scale_type = (uint8_t)(chromatic >= 0 ? chromatic : 0);
    p->ts_num = 4;
    p->ts_den = 4;
    p->launch = PROJ_LAUNCH_BAR;
    p->count_in = 0;
    p->rec_quantise = 0;
    p->metronome_flags = 0;
    p->metronome_level = 60;

    for (t = 0; t < PROJ_TRACKS; t++) {
        proj_track_t *tr = &p->track[t];
        int i;

        tr->type = 0;
        tr->engine = 0;
        tr->midi_ch = 0xFF;
        tr->colour = (uint8_t)t;
        tr->active = 0;
        tr->level = PROJ_LEVEL_DEFAULT;
        tr->pan = 0.0f;
        tr->send_a = 0.0f;
        tr->send_b = 0.0f;
        tr->send_c = 0.0f;
        seq_ugen_defaults(&tr->ugen);
        tr->param_count = 0;
        for (i = 0; i < PROJ_PATTERNS; i++) {
            tr->pattern[i].length = 16u * PROJ_STEP_TICKS;   /* one bar */
            seq_lane_pattern_defaults(&tr->pattern[i].lanes);
        }
        dsp_filter_defaults(p->filter[t].v);
    }
    proj_autom_rev++;
}

void proj_lane_pool_release_all(proj_project_t *p)
{
    int t, i;

    if (!p || p->version != P2_VERSION ||
        p->lane_pool_magic != PROJ_LANE_POOL_MAGIC)
        return;
    for (t = 0; t < PROJ_TRACKS; t++)
        for (i = 0; i < PROJ_PATTERNS; i++)
            seq_lane_pattern_release(&p->track[t].pattern[i].lanes);
    p->lane_pool_magic = 0;
}

/* A loaded P2PT carries the saved page grant, which is meaningless in this
 * process: drop it, then re-grant from the pool before the P2PD payloads
 * arrive.  `want` is the saved page count; the steps are clamped to what the
 * pool could grant, so a full pool truncates instead of failing the load. */
static void pattern_after_load(proj_pattern_t *pp)
{
    int want_pages, want_steps;

    if (!pp) return;
    want_pages = pp->lanes.pages;
    want_steps = pp->lanes.steps;
    pp->lanes.page_base = -1;
    pp->lanes.pages = 1;
    if (want_pages < 1) want_pages = 1;
    if (want_pages > SEQ_LANE_MAX_PAGES) want_pages = SEQ_LANE_MAX_PAGES;
    if (want_steps < 1) want_steps = 1;
    if (want_steps > want_pages * SEQ_LANE_STEPS)
        want_steps = want_pages * SEQ_LANE_STEPS;
    pp->lanes.steps = 1;
    (void)seq_lane_pattern_resize(&pp->lanes, want_steps);
}

proj_track_t *proj_track(proj_project_t *p, int track)
{
    if (!p || track < 0 || track >= PROJ_TRACKS) return NULL;
    return &p->track[track];
}

#if defined(__arm__)
__attribute__((optimize("Os")))
#endif
int proj_remap_sample_refs(int removed)
{
    proj_project_t *p = proj_get();
    int semp = engine_type_find("sample");
    int moved = 0;
    int t;

    if (!p || removed < 0) return 0;
    for (t = 0; t < PROJ_TRACKS; t++) {
        proj_track_t *tr = &p->track[t];
        int pi;

        if (tr->engine != (uint8_t)semp && tr->type != (uint8_t)semp) continue;
        if (tr->param_count > SMP_PARAM_SAMPLE) {
            int id = (int)(tr->param[SMP_PARAM_SAMPLE] + 0.5f);
            int nid = rack_remap_id(id, removed);

            if (nid != id) {
                tr->param[SMP_PARAM_SAMPLE] = (float)nid;
                moved++;
            }
        }
        {
            int sid = (int)tr->sample_slot;
            int nid = rack_remap_id(sid, removed);

            if (nid != sid) {
                tr->sample_slot = (uint8_t)nid;
                moved++;
            }
        }
        for (pi = 0; pi < PROJ_PATTERNS; pi++) {
            proj_pattern_t *pat = &tr->pattern[pi];

            {
                int cap = (int)pat->lanes.pages * SEQ_LANE_STEPS;
                int ln, st;

                if (cap < SEQ_LANE_STEPS) cap = SEQ_LANE_STEPS;
                if (cap > SEQ_LANE_MAX_STEPS) cap = SEQ_LANE_MAX_STEPS;
                for (ln = 0; ln < SEQ_LANE_COUNT; ln++) {
                    for (st = 0; st < cap; st++) {
                        seq_lane_step_t *lc = seq_lane_cell(&pat->lanes, ln, st);
                        int id, nid;

                        if (!lc || !(lc->flags & SEQ_LANE_FLAG_ON) ||
                            !(lc->flags & SEQ_LANE_FLAG_SAMPLE))
                            continue;
                        id = (int)lc->glide;
                        nid = rack_remap_id(id, removed);
                        if (nid < 0) nid = 0;
                        if (nid > 63) nid = 63;
                        if (nid != id) {
                            lc->glide = (uint8_t)nid;
                            moved++;
                        }
                    }
                }
            }
        }
    }
    if (s_preset_get && s_preset_set) {
        int slot;

        for (t = 0; t < PROJ_TRACKS; t++) {
            for (slot = 0; slot < PROJ_PRESET_SLOTS; slot++) {
                proj_preset_t pr;

                memset(&pr, 0, sizeof pr);
                if (s_preset_get(s_preset_user, t, slot, &pr) != 0 ||
                    !pr.used)
                    continue;
                if (pr.engine != (uint8_t)semp) continue;
                {
                    int id = (int)(pr.v[SMP_PARAM_SAMPLE] + 0.5f);
                    int nid = rack_remap_id(id, removed);

                    if (nid != id) {
                        pr.v[SMP_PARAM_SAMPLE] = (float)nid;
                        moved++;
                        (void)s_preset_set(s_preset_user, t, slot, &pr);
                    }
                }
            }
        }
    }
    return moved;
}

int proj_track_set_sample(proj_track_t *tr, const char *name, int slot)
{
    size_t n;

    if (!tr) return -1;
    if (!name) name = "";
    n = strlen(name);
    if (n >= PROJ_SAMPLE_NAME) n = PROJ_SAMPLE_NAME - 1;
    memset(tr->sample_name, 0, sizeof tr->sample_name);
    memcpy(tr->sample_name, name, n);
    tr->sample_slot = (uint8_t)(slot < 0 ? 0 : (slot > 63 ? 63 : slot));
    return 0;
}

proj_pattern_t *proj_pattern(proj_project_t *p, int track, int pattern)
{
    if (!p || track < 0 || track >= PROJ_TRACKS ||
        pattern < 0 || pattern >= PROJ_PATTERNS)
        return NULL;
    return &p->track[track].pattern[pattern];
}

int proj_pattern_set_length(proj_pattern_t *pat, uint32_t ticks)
{
    if (!pat) return -1;
    if (ticks < PROJ_STEP_TICKS) ticks = PROJ_STEP_TICKS;
    if (ticks > 16u * PROJ_BAR_TICKS) ticks = 16u * PROJ_BAR_TICKS;
    if (ticks != 16u * PROJ_STEP_TICKS) pat->used = 1;
    pat->length = ticks;
    /* A longer pattern may no longer fit a fine lane grid in 64 events. */
    for (int i = 0; i < PROJ_LANES; i++)
        if (pat->lane[i].used) (void)proj_lane_res_fit(&pat->lane[i], ticks);
    return 0;
}

void proj_pattern_clear_steps(proj_pattern_t *pat)
{
    uint16_t steps;
    int lane, step, total_steps, clear_steps;

    if (!pat) return;
    /* The lane grid is content: clear the cells but keep the pattern's page
     * settings (length, playhead, zoom, seed) and its automation lanes. */
    steps = pat->lanes.steps;
    seq_lane_pattern_release(&pat->lanes);
    pat->lanes.steps = SEQ_LANE_STEPS;
    for (lane = 0; lane < SEQ_LANE_COUNT; lane++)
        for (step = 0; step < SEQ_LANE_STEPS; step++)
            seq_lane_defaults(&pat->lanes.step[lane][step]);
    total_steps = SEQ_LANE_STEPS;
    if (steps > SEQ_LANE_STEPS && steps <= SEQ_LANE_MAX_STEPS) {
        total_steps = seq_lane_pattern_resize(&pat->lanes, (int)steps);
    } else if (steps >= 1u && steps < SEQ_LANE_STEPS) {
        pat->lanes.steps = steps;
        total_steps = (int)steps;
    }
    /* Clear through seq_lane_cell() as well so a live session mirror
     * clears its underlying clip cells (including page 0, steps 0..15). */
    clear_steps = (int)steps > total_steps ? (int)steps : total_steps;
    if (clear_steps < SEQ_LANE_STEPS) clear_steps = SEQ_LANE_STEPS;
    if (clear_steps > SEQ_LANE_MAX_STEPS) clear_steps = SEQ_LANE_MAX_STEPS;
    for (lane = 0; lane < SEQ_LANE_COUNT; lane++)
        for (step = 0; step < clear_steps; step++) {
            seq_lane_step_t *c = seq_lane_cell(&pat->lanes, lane, step);
            if (c) seq_lane_defaults(c);
        }
    proj_autom_rev++;
}

void proj_pattern_clear(proj_pattern_t *pat)
{
    int l;
    uint16_t prev_steps;

    if (!pat) return;
    prev_steps = pat->lanes.steps;
    pat->lane_mask = 0;
    /* The lane grid is content: clear the cells but keep the pattern's
     * playhead mode, zoom and seed (they are page settings, not notes).  A
     * cleared pattern is one page again: Steps goes back to 16. */
    seq_lane_pattern_release(&pat->lanes);
    pat->lanes.steps = SEQ_LANE_STEPS;
    {
        int lane, step;
        int clear_steps = prev_steps > SEQ_LANE_STEPS
                        ? (int)prev_steps : SEQ_LANE_STEPS;

        if (clear_steps > SEQ_LANE_MAX_STEPS) clear_steps = SEQ_LANE_MAX_STEPS;
        for (lane = 0; lane < SEQ_LANE_COUNT; lane++) {
            for (step = 0; step < SEQ_LANE_STEPS; step++)
                seq_lane_defaults(&pat->lanes.step[lane][step]);
            for (step = 0; step < clear_steps; step++) {
                seq_lane_step_t *c = seq_lane_cell(&pat->lanes, lane, step);
                if (c) seq_lane_defaults(c);
            }
        }
    }
    proj_autom_rev++;
    for (l = 0; l < PROJ_LANES; l++) {
        memset(&pat->lane[l], 0, sizeof pat->lane[l]);
    }
    pat->used = 0;
}

_Static_assert(SMP_PARAM_SAMPLE == 0,
               "seq/out.c lane_sample assumes SMP_PARAM_SAMPLE == 0");

int proj_pattern_has_lanes(const proj_pattern_t *pat)
{
    int lane, step, n;

    if (!pat) return 0;
    n = (int)pat->lanes.steps;
    if (n < 1) n = 1;
    if (n > SEQ_LANE_MAX_STEPS) n = SEQ_LANE_MAX_STEPS;
    for (lane = 0; lane < SEQ_LANE_COUNT; lane++) {
        for (step = 0; step < n; step++) {
            const seq_lane_step_t *c = seq_lane_cell_const(&pat->lanes, lane, step);

            if (c && (c->flags & SEQ_LANE_FLAG_ON)) return 1;
        }
    }
    return 0;
}

proj_lane_t *proj_lane_get(proj_pattern_t *pat, int lane)
{
    if (!pat || lane < 0 || lane >= PROJ_LANES) return NULL;
    return &pat->lane[lane];
}

proj_lane_t *proj_lane_find(proj_pattern_t *pat, int kind, uint16_t addr)
{
    int i;

    if (!pat) return NULL;
    for (i = 0; i < PROJ_LANES; i++) {
        proj_lane_t *l = &pat->lane[i];

        if (l->used && l->kind == kind && l->addr == addr) return l;
    }
    return NULL;
}

uint32_t proj_lane_res_ticks_of(int res)
{
    static const uint8_t k_ticks[PROJ_LANE_RES_COUNT] = { 3, 6, 12, 24, 48, 96 };

    if (res < 1 || res > PROJ_LANE_RES_COUNT) res = PROJ_LANE_RES_DEFAULT;
    return k_ticks[res - 1];
}

int proj_lane_res_finest(uint32_t pattern_len)
{
    int r;

    if (pattern_len == 0u) pattern_len = 16u * PROJ_STEP_TICKS;
    for (r = 1; r < PROJ_LANE_RES_COUNT; r++) {
        uint32_t t = proj_lane_res_ticks_of(r);

        if ((pattern_len + t - 1u) / t <= (uint32_t)PROJ_LANE_EVENTS) break;
    }
    return r;
}

int proj_lane_res_fit(proj_lane_t *lane, uint32_t pattern_len)
{
    int r, lo;

    if (!lane) return PROJ_LANE_RES_DEFAULT;
    r = (lane->res >= 1 && lane->res <= PROJ_LANE_RES_COUNT)
        ? (int)lane->res : PROJ_LANE_RES_DEFAULT;
    lo = proj_lane_res_finest(pattern_len);
    if (r < lo) r = lo;
    if ((uint8_t)r != lane->res) {
        lane->res = (uint8_t)r;
        proj_autom_rev++;
    }
    return r;
}

uint32_t proj_lane_res_ticks(const proj_lane_t *lane)
{
    return proj_lane_res_ticks_of(lane ? (int)lane->res : 0);
}

int proj_lane_add(proj_pattern_t *pat, int kind, uint16_t addr)
{
    int i;

    if (!pat) return -1;
    if (proj_lane_find(pat, kind, addr)) return -1;
    for (i = 0; i < PROJ_LANES; i++) {
        proj_lane_t *l = &pat->lane[i];

        if (!l->used) {
            memset(l, 0, sizeof *l);
            l->used = 1;
            l->kind = (uint8_t)kind;
            l->addr = addr;
            l->res = PROJ_LANE_RES_DEFAULT;
            (void)proj_lane_res_fit(l, pat->length);
            pat->lane_mask |= (uint16_t)(1u << i);
            proj_autom_rev++;
            return i;
        }
    }
    return -1;
}

int proj_lane_remove(proj_pattern_t *pat, int lane)
{
    if (!pat || lane < 0 || lane >= PROJ_LANES) return -1;
    memset(&pat->lane[lane], 0, sizeof pat->lane[lane]);
    pat->lane_mask &= (uint16_t)~(1u << lane);
    proj_autom_rev++;
    return 0;
}

int proj_lane_event_add(proj_lane_t *lane, uint16_t tick, float value)
{
    int i;

    if (!lane || !lane->used || lane->count >= PROJ_LANE_EVENTS) return -1;
    i = lane->count;
    while (i > 0 && lane->ev[i - 1].tick > tick) {
        lane->ev[i] = lane->ev[i - 1];
        i--;
    }
    lane->ev[i].tick = tick;
    lane->ev[i].value = value;
    lane->count++;
    proj_autom_rev++;
    return 0;
}

float proj_lane_value(const proj_lane_t *lane, uint16_t tick)
{
    int i;

    if (!lane || !lane->used) return NAN;
    if (lane->count == 0)
        return lane->has_default ? lane->def : NAN;
    if (tick <= lane->ev[0].tick) return lane->ev[0].value;
    if (tick >= lane->ev[lane->count - 1].tick)
        return lane->ev[lane->count - 1].value;

    for (i = 1; i < lane->count; i++) {
        if (tick < lane->ev[i].tick) {
            return lane->ev[i - 1].value;   /* lanes play in steps */
        }
    }
    return lane->ev[lane->count - 1].value;
}

int proj_lane_clear(proj_lane_t *lane)
{
    if (!lane) return -1;
    lane->count = 0;
    proj_autom_rev++;
    return 0;
}

/* Lanes play in steps, so a point can go only when it repeats the value
 * already held (within tolerance); dropping a point on a straight line would
 * turn a ramp of steps into one long step. */
int proj_lane_thin(proj_lane_t *lane, float tolerance)
{
    int kept;
    int i;

    if (!lane || lane->count < 2) return 0;
    kept = 1;                       /* first point */
    for (i = 1; i < lane->count; i++) {
        if (fast_fabsf(lane->ev[i].value - lane->ev[kept - 1].value) >
            tolerance)
            lane->ev[kept++] = lane->ev[i];
    }
    {
        int removed = lane->count - kept;

        lane->count = (uint16_t)kept;
        proj_autom_rev++;
        return removed;
    }
}

void proj_file_name(int index, char *out, size_t cap)
{
    /* Fixed 8.3 name, no printf in the model. */
    static const char prefix[4] = { 'P', 'R', 'J', 0 };
    int n = index & 0x7F;
    char name[10];
    size_t len = sizeof name;

    if (!out || cap == 0) return;
    name[0] = prefix[0];
    name[1] = prefix[1];
    name[2] = prefix[2];
    name[3] = (char)('0' + (n / 10) % 10);
    name[4] = (char)('0' + n % 10);
    name[5] = '.';
    name[6] = 'P';
    name[7] = 'S';
    name[8] = '2';
    name[9] = '\0';
    if (cap - 1u < len) len = cap - 1u;
    memcpy(out, name, len);
    out[len] = '\0';
}

/* ---- background load (setlist) ---------------------------------------- */

typedef struct {
    seq_persist_reader_t r;
    uint32_t id;
    const uint8_t *data;
    size_t size, off;
    int track;
    int next_track, next_pattern;
    int active, done;
    uint8_t hdr_seen;
    uint8_t have_index;
    _Alignas(4) uint8_t rec[sizeof(p2_preset_t)];
    _Alignas(4) uint8_t ugen[sizeof(p2_ugen_t)];
    int lp_track, lp_pattern, lp_page;
    uint8_t midi[128];
    /* The preset bank and MIDI settings of the next project are staged
     * until the bar swap, so the playing project keeps its own bank. */
    proj_preset_t staged[PROJ_TRACKS][PROJ_PRESET_SLOTS];
    uint8_t staged_midi[128];
    size_t staged_midi_len;
    _Alignas(4) uint8_t staged_fx[256];
    size_t staged_fx_len;
    _Alignas(4) uint8_t staged_trkfx[PROJ_TRKFX_BYTES];
    size_t staged_trkfx_len;
    uint8_t staged_ui[32];
    size_t staged_ui_len;
    uint8_t have_presets;
    uint8_t have_midi;
    uint8_t have_fx;
    uint8_t have_trkfx;
    uint8_t have_ui;
} proj_bg_state_t;

#if defined(__arm__)
static proj_bg_state_t s_bg __attribute__((section(".project_bss"), aligned(8)));
#else
static proj_bg_state_t s_bg;
#endif

int proj_bg_begin(const void *buf, size_t len)
{
    proj_project_t *b = proj_back();

    if (!buf || !len) return -1;
    memset(&s_bg, 0, sizeof s_bg);
    if (seq_persist_open(&s_bg.r, buf, len) != 0) return -1;
    proj_lane_pool_release_all(b);
    proj_init(b);
    s_bg.lp_track = -1;
    s_bg.lp_pattern = -1;
    s_bg.active = 1;
    s_bg.have_presets = 0;
    s_bg.have_trkfx = 0;
    s_bg.have_midi = 0;
    s_bg.have_fx = 0;
    return 0;
}

int proj_bg_done(void)
{
    return s_bg.done;
}

static int bg_apply_header(proj_project_t *b, const p2_header_t *h)
{
    if (h->version != P2_VERSION) return -1;
    b->tempo = h->tempo;
    b->scale_root = h->scale_root;
    b->scale_type = h->scale_type;
    b->ts_num = h->ts_num;
    b->ts_den = h->ts_den;
    b->launch = h->launch;
    b->count_in = h->count_in;
    b->rec_quantise = h->rec_quantise;
    b->metronome_flags = h->metronome_flags;
    b->metronome_level = h->metronome_level > 100u
                             ? 100u : (uint8_t)h->metronome_level;
    /* Clamp an oversized song length to the slots that exist instead of
     * dropping the whole song. */
    return 0;
}

int proj_bg_step(size_t max_bytes)
{
    proj_project_t *b = proj_back();

    if (!s_bg.active || s_bg.done) return 0;
    while (max_bytes > 0) {
        if (s_bg.off >= s_bg.size) {
            if (seq_persist_next(&s_bg.r, &s_bg.id, &s_bg.data,
                                 &s_bg.size) <= 0) {
                if (!s_bg.hdr_seen) {
                    s_bg.active = 0;
                    s_bg.done = 0;
                    return -1;
                }
                s_bg.done = 1;
                return 0;
            }
            s_bg.off = 0;
            if (s_bg.id == P2HD) {
                p2_header_t h;

                if (s_bg.size != sizeof h) {
                    s_bg.active = 0;
                    s_bg.done = 0;
                    return -1;
                }
                memcpy(&h, s_bg.data, sizeof h);
                if (bg_apply_header(b, &h) != 0) {
                    s_bg.active = 0;
                    s_bg.done = 0;
                    return -1;
                }
                s_bg.hdr_seen = 1;
                s_bg.off = s_bg.size;
                continue;
            }
            if (!s_bg.hdr_seen) {
                /* The project file places MODS/ENGN before P2HD. */
                s_bg.off = s_bg.size;
                continue;
            }
            if (s_bg.id == P2PI) {
                if (s_bg.size < 4) { s_bg.done = 1; return -1; }
                s_bg.next_track = s_bg.data[0];
                s_bg.next_pattern = s_bg.data[1];
                s_bg.have_index = 1;
                s_bg.off = s_bg.size;
                continue;
            }
            if (s_bg.id == P2LP) {
                if (s_bg.size != sizeof(p2_lpage_t)) {
                    s_bg.done = 1;
                    return -1;
                }
                s_bg.lp_track = s_bg.data[0];
                s_bg.lp_pattern = s_bg.data[1];
                s_bg.lp_page = (int)((const p2_lpage_t *)s_bg.data)->page;
                s_bg.off = s_bg.size;
                continue;
            }
        }

        {
            size_t left = s_bg.size - s_bg.off;
            size_t n = left < max_bytes ? left : max_bytes;
            uint8_t *dst = NULL;
            size_t cap = 0;

            switch (s_bg.id) {
            case P2TR:
                if (s_bg.track >= PROJ_TRACKS) { n = left; break; }
                dst = (uint8_t *)&b->track[s_bg.track];
                cap = offsetof(proj_track_t, pattern);
                break;
            case P2PT:
                if (!s_bg.have_index ||
                    s_bg.next_track < 0 || s_bg.next_track >= PROJ_TRACKS ||
                    s_bg.next_pattern < 0 || s_bg.next_pattern >= PROJ_PATTERNS) {
                    n = left;
                    break;
                }
                dst = (uint8_t *)&b->track[s_bg.next_track]
                           .pattern[s_bg.next_pattern];
                cap = sizeof(proj_pattern_t);
                break;
            case P2FL:
                dst = (uint8_t *)b->filter;
                cap = sizeof b->filter;
                break;
            case P2DM:
                dst = (uint8_t *)b->drum_mem;
                cap = sizeof b->drum_mem;
                break;
            case P2PS:
                dst = s_bg.rec;
                cap = sizeof s_bg.rec;
                if (s_bg.off == 0) memset(s_bg.rec, 0, sizeof s_bg.rec);
                break;
            case P2UG:
                dst = s_bg.ugen;
                cap = sizeof s_bg.ugen;
                break;
            case P2PD:
                if (s_bg.lp_track >= 0 && s_bg.lp_track < PROJ_TRACKS &&
                    s_bg.lp_pattern >= 0 &&
                    s_bg.lp_pattern < PROJ_PATTERNS) {
                    seq_lane_pattern_t *lanes = &b->track[s_bg.lp_track]
                        .pattern[s_bg.lp_pattern].lanes;

                    dst = (uint8_t *)seq_lane_pool_page(lanes->page_base,
                                                        s_bg.lp_page);
                    cap = dst ? sizeof(seq_lane_page_t) : 0;
                }
                break;
            case P2MI:
                dst = s_bg.midi;
                cap = sizeof s_bg.midi;
                break;
            case P2FX:
                dst = s_bg.staged_fx;
                cap = sizeof s_bg.staged_fx;
                break;
            case P2TX:
                dst = s_bg.staged_trkfx;
                cap = sizeof s_bg.staged_trkfx;
                break;
            case P2UI:
                dst = s_bg.staged_ui;
                cap = sizeof s_bg.staged_ui;
                break;
            default:
                break;
            }
            if (dst) {
                size_t room = cap > s_bg.off ? cap - s_bg.off : 0;

                if (n > room) n = room;
                if (n > 0) memcpy(dst + s_bg.off, s_bg.data + s_bg.off, n);
            }
            s_bg.off += n;
            max_bytes = max_bytes > n ? max_bytes - n : 0;
        }

        if (s_bg.off >= s_bg.size) {
            if (s_bg.id == P2TR) s_bg.track++;
            if (s_bg.id == P2PT) {
                if (s_bg.have_index &&
                    s_bg.next_track >= 0 && s_bg.next_track < PROJ_TRACKS &&
                    s_bg.next_pattern >= 0 &&
                    s_bg.next_pattern < PROJ_PATTERNS)
                    pattern_after_load(&b->track[s_bg.next_track]
                                            .pattern[s_bg.next_pattern]);
                s_bg.have_index = 0;
            }
            if (s_bg.id == P2UG && s_bg.size == sizeof(p2_ugen_t)) {
                const p2_ugen_t *rec = (const p2_ugen_t *)s_bg.ugen;

                if (rec->version == P2UG_VERSION &&
                    rec->track < PROJ_TRACKS) {
                    proj_track_t *tr = &b->track[rec->track];

                    tr->ugen.source = rec->source;
                    tr->ugen.armed = rec->armed;
                    tr->ugen.voices = rec->voices;
                    tr->ugen.scale = rec->scale;
                    tr->ugen.oct_range = rec->oct_range;
                    tr->ugen.seed = rec->seed;
                    memcpy(tr->ugen.algo, rec->algo,
                           sizeof tr->ugen.algo);
                    seq_ugen_sanitise(&tr->ugen);
                }
            }
            if (s_bg.id == P2PS &&
                (s_bg.size == sizeof(p2_preset_t) ||
                 s_bg.size == P2PS_V1_SIZE)) {
                const p2_preset_t *rec = (const p2_preset_t *)s_bg.rec;

                if (rec->track < PROJ_TRACKS &&
                    rec->slot < PROJ_PRESET_SLOTS) {
                    s_bg.staged[rec->track][rec->slot] = rec->preset;
                    s_bg.have_presets = 1;
                }
            }
            if (s_bg.id == P2MI && s_bg.size <= sizeof s_bg.midi) {
                memcpy(s_bg.staged_midi, s_bg.midi, s_bg.size);
                s_bg.staged_midi_len = s_bg.size;
                s_bg.have_midi = 1;
            }
            if (s_bg.id == P2FX && s_bg.size <= sizeof s_bg.staged_fx &&
                project_blob_is_finite_floats(s_bg.staged_fx, s_bg.size)) {
                s_bg.staged_fx_len = s_bg.size;
                s_bg.have_fx = 1;
            }
            if (s_bg.id == P2TX && s_bg.size <= sizeof s_bg.staged_trkfx &&
                project_blob_is_finite_floats(s_bg.staged_trkfx, s_bg.size)) {
                s_bg.staged_trkfx_len = s_bg.size;
                s_bg.have_trkfx = 1;
            }
            if (s_bg.id == P2UI && s_bg.size <= sizeof s_bg.staged_ui) {
                s_bg.staged_ui_len = s_bg.size;
                s_bg.have_ui = 1;
            }
            s_bg.off = s_bg.size;
        }
        if (max_bytes == 0) return 1;
    }
    return 1;
}

static int proj_bg_commit_swap(void)
{
    if (!proj_bg_done()) return 0;
    s_proj_active ^= 1u;
    s_bg.done = 0;
    project_sanitise(proj_get());
    project_migrate_engine_ids(proj_get());
    if (s_bg.have_presets && s_preset_set) {
        int t, i;

        for (t = 0; t < PROJ_TRACKS; t++)
            for (i = 0; i < PROJ_PRESET_SLOTS; i++) {
                proj_preset_t rec = s_bg.staged[t][i];

                project_sanitise_preset(&rec);
                (void)s_preset_set(s_preset_user, t, i, &rec);
            }
    }
    if (s_bg.have_midi && s_midi_set)
        (void)s_midi_set(s_midi_user, s_bg.staged_midi,
                         s_bg.staged_midi_len);
    if (s_bg.have_fx && s_fx_set)
        (void)s_fx_set(s_fx_user, s_bg.staged_fx, s_bg.staged_fx_len);
    if (s_bg.have_trkfx && s_trkfx_set)
        (void)s_trkfx_set(s_trkfx_user, s_bg.staged_trkfx,
                          s_bg.staged_trkfx_len);
    if (s_bg.have_ui && s_ui_set)
        (void)s_ui_set(s_ui_user, s_bg.staged_ui, s_bg.staged_ui_len);
    s_bg.have_presets = 0;
    s_bg.have_midi = 0;
    s_bg.have_fx = 0;
    s_bg.have_trkfx = 0;
    s_bg.have_ui = 0;
    autom_bypass_clear_all();   /* a cue/setlist swap is a different project */
    return 1;
}

int proj_bg_try_swap(uint32_t tick)
{
    if (!proj_bg_done()) return 0;
    if ((tick % PROJ_BAR_TICKS) != 0) return 0;
    return proj_bg_commit_swap();
}

int proj_bg_try_swap_now(void)
{
    return proj_bg_commit_swap();
}

int proj_bg_try_swap_block(uint32_t prev_tick, uint32_t cur_tick)
{
    uint32_t bar_tick;

    if (!proj_bg_done()) return 0;
    if ((cur_tick % PROJ_BAR_TICKS) == 0u)
        return proj_bg_try_swap(cur_tick);
    if ((cur_tick / PROJ_BAR_TICKS) <= (prev_tick / PROJ_BAR_TICKS))
        return 0;
    bar_tick = (cur_tick / PROJ_BAR_TICKS) * PROJ_BAR_TICKS;
    return proj_bg_try_swap(bar_tick);
}

/* ---- save / load ------------------------------------------------------ */

/* Control-context serialisation: size, not speed (flash is tight). */
#if defined(__arm__)
__attribute__((optimize("Os")))
#endif
int proj_add_chunks(seq_persist_writer_t *w, const proj_project_t *p)
{
    p2_header_t h;
    int t, i;

    if (!w || !p) return -1;
    memset(&h, 0, sizeof h);
    h.version = P2_VERSION;
    h.tempo = p->tempo;
    h.scale_root = p->scale_root;
    h.scale_type = p->scale_type;
    h.ts_num = p->ts_num;
    h.ts_den = p->ts_den;
    h.launch = p->launch;
    h.count_in = p->count_in;
    h.rec_quantise = p->rec_quantise;
    h.metronome_flags = p->metronome_flags;
    h.metronome_level = p->metronome_level;
    if (seq_persist_chunk(w, P2HD, &h, sizeof h) != 0) return -1;

    for (t = 0; t < PROJ_TRACKS; t++) {
        const proj_track_t *tr = &p->track[t];
        size_t meta = offsetof(proj_track_t, pattern);

        if (seq_persist_chunk(w, P2TR, tr, meta) != 0) return -1;
        {
            p2_ugen_t u;

            memset(&u, 0, sizeof u);
            u.version = P2UG_VERSION;
            u.track = (uint8_t)t;
            u.source = tr->ugen.source;
            u.armed = tr->ugen.armed;
            u.voices = tr->ugen.voices;
            u.scale = tr->ugen.scale;
            u.oct_range = tr->ugen.oct_range;
            u.seed = tr->ugen.seed;
            memcpy(u.algo, tr->ugen.algo, sizeof u.algo);
            if (seq_persist_chunk(w, P2UG, &u, sizeof u) != 0) return -1;
        }
        for (i = 0; i < PROJ_PATTERNS; i++) {
            uint8_t idx[4] = { (uint8_t)t, (uint8_t)i, 0, 0 };

            if (!tr->pattern[i].used) continue;
            if (seq_persist_chunk(w, P2PI, idx, sizeof idx) != 0) return -1;
            if (seq_persist_chunk(w, P2PT, &tr->pattern[i],
                                  sizeof tr->pattern[i]) != 0)
                return -1;
            {
                int pg;

                for (pg = 1; pg < tr->pattern[i].lanes.pages; pg++) {
                    seq_lane_step_t *page = seq_lane_pool_page(
                        tr->pattern[i].lanes.page_base, pg);
                    p2_lpage_t lh;

                    if (!page) break;
                    memset(&lh, 0, sizeof lh);
                    lh.track = (uint8_t)t;
                    lh.pattern = (uint8_t)i;
                    lh.page = (uint16_t)pg;
                    if (seq_persist_chunk(w, P2LP, &lh, sizeof lh) != 0)
                        return -1;
                    if (seq_persist_chunk(w, P2PD, page,
                                          sizeof(seq_lane_page_t)) != 0)
                        return -1;
                }
            }
        }
    }
    if (seq_persist_chunk(w, P2FL, p->filter, sizeof p->filter) != 0)
        return -1;
    if (seq_persist_chunk(w, P2DM, p->drum_mem, sizeof p->drum_mem) != 0)
        return -1;
    if (s_session && ses_file_add_chunks(w, s_session) != 0) return -1;
    if (rack_count() > 0) {
        p2rk_hdr_t *rh = (p2rk_hdr_t *)s_rk_buf;
        p2rk_slot_t *rec = (p2rk_slot_t *)(s_rk_buf + sizeof *rh);
        int n = rack_count();
        int slot;

        if (n > RACK_MAX_SLOTS) n = RACK_MAX_SLOTS;
        memset(s_rk_buf, 0, sizeof s_rk_buf);
        rh->version = P2RK_VERSION;
        rh->count = (uint8_t)n;
        for (slot = 0; slot < n; slot++) {
            const rack_slot_t *m = rack_slot(slot);

            if (!m) continue;
            rec[slot].eco = m->eco;
            memcpy(rec[slot].path, m->path, sizeof rec[slot].path);
            rec[slot].path[sizeof rec[slot].path - 1u] = '\0';
        }
        if (seq_persist_chunk(w, P2RK,
                              s_rk_buf,
                              sizeof *rh + (size_t)n * sizeof *rec) != 0)
            return -1;
    }
    if (s_preset_get) {
        int track, slot;

        for (track = 0; track < PROJ_TRACKS; track++) {
            for (slot = 0; slot < PROJ_PRESET_SLOTS; slot++) {
                p2_preset_t rec;

                memset(&rec, 0, sizeof rec);
                rec.track = (uint8_t)track;
                rec.slot = (uint8_t)slot;
                if (s_preset_get(s_preset_user, track, slot,
                                 &rec.preset) != 0)
                    continue;
                if (seq_persist_chunk(w, P2PS, &rec, sizeof rec) != 0)
                    return -1;
            }
        }
    }
    if (s_midi_get) {
        uint8_t midi[128];
        size_t n = s_midi_get(s_midi_user, midi, sizeof midi);

        if (n > 0 && seq_persist_chunk(w, P2MI, midi, n) != 0)
            return -1;
    }
    if (s_fx_get) {
        uint8_t fxbuf[256];
        size_t n = s_fx_get(s_fx_user, fxbuf, sizeof fxbuf);

        if (n > 0 && seq_persist_chunk(w, P2FX, fxbuf, n) != 0)
            return -1;
    }
    if (s_trkfx_get) {
        uint8_t trkbuf[PROJ_TRKFX_BYTES];
        size_t n = s_trkfx_get(s_trkfx_user, trkbuf, sizeof trkbuf);

        if (n > 0 && seq_persist_chunk(w, P2TX, trkbuf, n) != 0)
            return -1;
    }
    if (s_ui_get) {
        uint8_t ui[32];
        size_t n = s_ui_get(s_ui_user, ui, sizeof ui);

        if (n > sizeof ui) n = sizeof ui;
        if (n > 0 && seq_persist_chunk(w, P2UI, ui, n) != 0) return -1;
    }
    return 0;
}

size_t proj_save(const proj_project_t *p, void *buf, size_t cap)
{
    seq_persist_writer_t w;

    if (!p || !buf) return 0;
    seq_persist_writer_init(&w, buf, cap);
    if (proj_add_chunks(&w, p) != 0) return 0;
    {
        size_t n = seq_persist_finish(&w);

        if (n > 0) s_last_error = "ok";
        return n;
    }
}

const char *proj_last_error(void)
{
    return s_last_error;
}

/* A project file is untrusted input.  Values that are used as array indexes
 * or divisors are range-checked here, once, on load (proj_load).
 * Without this a corrupt file can index past proj_track_t.pattern[] with
 * `active` or leave a zero pattern length for the playhead. */
static uint32_t project_sane_length(uint32_t len)
{
    if (len < PROJ_STEP_TICKS || len > 16u * PROJ_BAR_TICKS)
        return PROJ_BAR_TICKS;
    return len;
}

static void project_sanitise_pattern(proj_pattern_t *pat)
{
    int i, e;

    pat->length = project_sane_length(pat->length);
    pat->follow %= 5u;
    if (pat->follow_chance > 100u) pat->follow_chance = 100u;
    pat->colour &= 0x0Fu;
    for (i = 0; i < PROJ_LANES; i++) {
        proj_lane_t *lane = &pat->lane[i];

        if (lane->count > PROJ_LANE_EVENTS) lane->count = PROJ_LANE_EVENTS;
        if (lane->kind > PROJ_DEST_KIND_LAST) lane->kind = PROJ_DEST_ENGINE;
        if (lane->kind == PROJ_DEST_LANE_PITCH && lane->addr > 7u) lane->addr = 0u;
        lane->legacy_interp = 0u;
        if (lane->res > PROJ_LANE_RES_COUNT) lane->res = 0u;
        if (!isfinite(lane->def)) lane->def = 0.0f;
        if (!isfinite(lane->sent)) lane->sent = 0.0f;
        for (e = 0; e < (int)lane->count; e++)
            if (!isfinite(lane->ev[e].value)) lane->ev[e].value = 0.0f;
    }
    seq_lane_pattern_sanitise(&pat->lanes);
}

static void project_sanitise(proj_project_t *p)
{
    int t, i;

    if (!moth_tempo_valid(p->tempo))
        p->tempo = 120.0f;
    if (p->ts_num < 1u || p->ts_num > 32u) p->ts_num = 4;
    if (p->ts_den < 1u || p->ts_den > 32u) p->ts_den = 4;
    /* The scale header indexes seq_scale_type_count() and a 0..11 root;
     * a corrupt byte must not hand seq_scale_init a type past its table
     * (the KEYS page resolves the name by walking that table). */
    if (p->scale_root > 11u) p->scale_root = 0;
    if (p->scale_type >= (uint8_t)seq_scale_type_count()) {
        int chromatic = seq_scale_type_find("chromatic");

        p->scale_type = (uint8_t)(chromatic >= 0 ? chromatic : 0);
    }
    if (p->launch > PROJ_LAUNCH_PATTERN) p->launch = PROJ_LAUNCH_BAR;
    if (p->count_in > 2u) p->count_in = 0;
    if (p->metronome_level > 100u) p->metronome_level = 100u;
    for (t = 0; t < PROJ_TRACKS; t++) {
        proj_track_t *tr = &p->track[t];

        if (tr->active >= PROJ_PATTERNS) tr->active = 0;
        if (tr->midi_ch != 0xFFu && tr->midi_ch >= 16u) tr->midi_ch = 0xFFu;
        /* MIX state: both fields are booleans in P2TR; a corrupt byte must
         * not leak past the bit test. */
        tr->muted = tr->muted ? 1u : 0u;
        tr->soloed = tr->soloed ? 1u : 0u;
        if (tr->param_count > PROJ_PARAMS) tr->param_count = PROJ_PARAMS;
        if (!isfinite(tr->level) || tr->level < 0.0f) tr->level = 0.0f;
        if (tr->level > 2.0f) tr->level = 2.0f;
        if (!isfinite(tr->pan) || tr->pan < -1.0f) tr->pan = -1.0f;
        if (tr->pan > 1.0f) tr->pan = 1.0f;
        seq_ugen_sanitise(&tr->ugen);
        for (i = 0; i < PROJ_PATTERNS; i++)
            project_sanitise_pattern(&tr->pattern[i]);
        for (i = 0; i < PROJ_FILTER_PARAMS; i++)
            if (!isfinite(p->filter[t].v[i])) p->filter[t].v[i] = 0.0f;
        dsp_filter_clamp(p->filter[t].v);
        /* A corrupt drum memory slot is dropped (the model's stock sound
         * loads instead); the UI clamps each value as it applies it. */
        for (i = 0; i < PROJ_DRUM_MODELS; i++) {
            proj_drum_sound_t *d = &p->drum_mem[t].model[i];

            if (d->valid > 1u ||
                !project_blob_is_finite_floats(d->v, sizeof d->v))
                memset(d, 0, sizeof *d);
        }
    }
}

/* P2PS: the preset's engine id indexes the engine table and `count` walks
 * preset.v[]; both are untrusted. */
static void project_sanitise_preset(proj_preset_t *pr)
{
    int i, n;

    if (!pr) return;
    /* An id outside the engine table carries no meaning: land on the
     * default engine rather than replaying a foreign parameter layout. */
    if (pr->engine >= engine_type_count()) pr->engine = 0;
    n = pr->count;
    if (n > ENGINE_MAX_PARAMS) n = ENGINE_MAX_PARAMS;
    pr->count = (uint16_t)n;
    for (i = 0; i < ENGINE_MAX_PARAMS; i++) {
        if (!isfinite(pr->v[i])) pr->v[i] = 0.0f;
        if (i >= n) pr->v[i] = 0.0f;
    }
    pr->name[sizeof pr->name - 1] = '\0';
}

/* P2FX and P2TX are arrays of 4-byte floats written by the app adapters.
 * A blob that is not a whole number of finite floats is dropped here, before
 * it can reach the FX chain and its output. */
static int project_blob_is_finite_floats(const void *buf, size_t len)
{
    const uint8_t *b = (const uint8_t *)buf;

    if (!buf || len == 0 || (len & 3u) != 0u) return 0;
    for (size_t i = 0; i < len; i += 4) {
        float v;

        memcpy(&v, b + i, sizeof v);
        if (!isfinite(v)) return 0;
    }
    return 1;
}

/* Engine ids are plain indices into the engine table.  A file is untrusted
 * input, so an id outside the table lands on the default engine instead of
 * indexing past it. */
static void project_migrate_engine_ids(proj_project_t *p)
{
    int t;

    if (!p) return;
    for (t = 0; t < PROJ_TRACKS; t++) {
        proj_track_t *tr = &p->track[t];

        /* A track's engine and its type are the same id; a file that
         * carries an id outside the table lands on the default engine. */
        if (tr->engine >= engine_type_count()) tr->engine = 0;
        if (tr->type >= engine_type_count()) tr->type = 0;
        tr->type = tr->engine;
    }
}

#if defined(__arm__)
__attribute__((optimize("Os")))
#endif
int proj_load(proj_project_t *p, const void *buf, size_t len)
{
    seq_persist_reader_t r;
    const uint8_t *data;
    size_t size;
    uint32_t id;
    int v2 = 0, track = 0;
    int next_track = -1, next_pattern = -1;
    int lp_track = -1, lp_pattern = -1, lp_page = 0;

    s_last_error = "not a project";
    if (!p || !buf) return -1;
    if (seq_persist_open(&r, buf, len) != 0) return -1;
    proj_lane_pool_release_all(p);
    proj_init(p);

    while (seq_persist_next(&r, &id, &data, &size) > 0) {
        if (id == P2HD && size >= sizeof(p2_header_t)) {
            p2_header_t h;

            memcpy(&h, data, sizeof h);
            if (h.version != P2_VERSION) {
                s_last_error = h.version > P2_VERSION
                                   ? "newer project version"
                                   : "older project version";
                return -1;
            }
            p->tempo = h.tempo;
            p->scale_root = h.scale_root;
            p->scale_type = h.scale_type;
            p->ts_num = h.ts_num;
            p->ts_den = h.ts_den;
            p->launch = h.launch;
            p->count_in = h.count_in;
            p->rec_quantise = h.rec_quantise;
            p->metronome_flags = h.metronome_flags;
            p->metronome_level = h.metronome_level > 100u
                                     ? 100u : (uint8_t)h.metronome_level;
            if (s_session) ses_file_load_begin(s_session);
            v2 = 1;
        } else if (id == P2TR && size <= offsetof(proj_track_t, pattern)) {
            if (track < PROJ_TRACKS) {
                memcpy(&p->track[track], data, size);
                track++;
            }
        } else if (id == P2PI && size >= 4) {
            next_track = data[0];
            next_pattern = data[1];
        } else if (id == P2PT && size == sizeof(proj_pattern_t)) {
            if (next_track >= 0 && next_track < PROJ_TRACKS &&
                next_pattern >= 0 && next_pattern < PROJ_PATTERNS) {
                proj_pattern_t *pp = &p->track[next_track]
                                          .pattern[next_pattern];

                memcpy(pp, data, size);
                pattern_after_load(pp);
            }
            next_track = -1;
            next_pattern = -1;
        } else if (id == P2LP && size == sizeof(p2_lpage_t)) {
            const p2_lpage_t *h = (const p2_lpage_t *)data;

            lp_track = h->track;
            lp_pattern = h->pattern;
            lp_page = h->page;
        } else if (id == P2PD && size == sizeof(seq_lane_page_t) &&
                   lp_track >= 0 && lp_track < PROJ_TRACKS &&
                   lp_pattern >= 0 && lp_pattern < PROJ_PATTERNS) {
            seq_lane_pattern_t *lanes =
                &p->track[lp_track].pattern[lp_pattern].lanes;
            seq_lane_step_t *page = seq_lane_pool_page(lanes->page_base,
                                                       lp_page);

            if (page)
                memcpy(page, data, sizeof(seq_lane_page_t));
        } else if (id == P2UG && size == sizeof(p2_ugen_t)) {
            const p2_ugen_t *rec = (const p2_ugen_t *)data;

            if (rec->version == P2UG_VERSION && rec->track < PROJ_TRACKS) {
                proj_track_t *tr = &p->track[rec->track];

                tr->ugen.source = rec->source;
                tr->ugen.armed = rec->armed;
                tr->ugen.voices = rec->voices;
                tr->ugen.scale = rec->scale;
                tr->ugen.oct_range = rec->oct_range;
                tr->ugen.seed = rec->seed;
                memcpy(tr->ugen.algo, rec->algo, sizeof tr->ugen.algo);
                seq_ugen_sanitise(&tr->ugen);
            }
        } else if (id == SES_CHUNK_TRANSPORT || id == SES_CHUNK_BANK_A ||
                   id == SES_CHUNK_BANK_B || id == SES_CHUNK_PAT_A ||
                   id == SES_CHUNK_PAT_B || id == SES_CHUNK_SLOT_A ||
                   id == SES_CHUNK_SLOT_B || id == SES_CHUNK_PATCH_A ||
                   id == SES_CHUNK_PATCH_B || id == SES_CHUNK_CLIP_A ||
                   id == SES_CHUNK_CLIP_B || id == SES_CHUNK_AUTO_A ||
                   id == SES_CHUNK_AUTO_B) {
            if (s_session) (void)ses_file_read_chunk(s_session, id, data, size);
        } else if (id == P2FL && size == sizeof p->filter) {
            memcpy(p->filter, data, size);
        } else if (id == P2DM && size == sizeof p->drum_mem) {
            memcpy(p->drum_mem, data, size);
        } else if (id == P2PS &&
                   (size == sizeof(p2_preset_t) || size == P2PS_V1_SIZE)) {
            p2_preset_t rec;

            memset(&rec, 0, sizeof rec);
            memcpy(&rec, data, size);
            /* The helper clears a preset saved for the removed drum
             * engine and range-checks the engine id, count and values. */
            project_sanitise_preset(&rec.preset);
            if (s_preset_set && rec.track < PROJ_TRACKS &&
                rec.slot < PROJ_PRESET_SLOTS)
                (void)s_preset_set(s_preset_user, rec.track, rec.slot,
                                   &rec.preset);
        } else if (id == P2RK && size >= sizeof(p2rk_hdr_t)) {
            const p2rk_hdr_t *h = (const p2rk_hdr_t *)data;
            const p2rk_slot_t *rec = (const p2rk_slot_t *)
                (data + sizeof *h);
            int n = h->count;
            int i;

            if (h->version == P2RK_VERSION && n <= RACK_MAX_SLOTS &&
                size >= sizeof *h + (size_t)n * sizeof *rec) {
                sample_pool_reset();
                sample_lib_clear_slots();
                rack_reset_meta();
                for (i = 0; i < n; i++) {
                    char path[RACK_PATH_LEN];

                    memcpy(path, rec[i].path, sizeof path);
                    path[sizeof path - 1u] = '\0';
                    (void)rack_restore_slot(i, path, rec[i].eco);
                }
            }
        } else if (id == P2MI && size <= 128 && s_midi_set) {
            (void)s_midi_set(s_midi_user, data, size);
        } else if (id == P2FX && size <= 256 && s_fx_set) {
            if (project_blob_is_finite_floats(data, size))
                (void)s_fx_set(s_fx_user, data, size);
        } else if (id == P2TX && size <= PROJ_TRKFX_BYTES && s_trkfx_set) {
            if (project_blob_is_finite_floats(data, size))
                (void)s_trkfx_set(s_trkfx_user, data, size);
        } else if (id == P2UI && size <= 32 && s_ui_set) {
            /* Any length is valid; a non-zero return is a warning only. */
            (void)s_ui_set(s_ui_user, data, size);
        }
    }

    project_sanitise(p);
    project_migrate_engine_ids(p);
    if (s_session) ses_attach_project(s_session, p);

    if (v2) {
        int t, i, l;

        s_last_error = "ok";

        for (t = 0; t < PROJ_TRACKS; t++)
            for (i = 0; i < PROJ_PATTERNS; i++)
                for (l = 0; l < PROJ_LANES; l++)
                    p->track[t].pattern[i].lane[l].sent_valid = 0;
        return 2;
    }
    s_last_error = "no project header";
    return -1;
}
