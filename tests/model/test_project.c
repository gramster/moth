#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "model/project.h"
#include "model/model.h"
#include "model/autom.h"
#include "model/play.h"
#include "engines/wavetable.h"
#include "engines/drums2_models.h"
#include "env_ext.h"
#include "seq/seq.h"
#include "seq/persist.h"
#include "seq/mod/mod.h"
#include "seq/gen_unified.h"
#include "model/session.h"
#include "model/session_file.h"

static int fails;
static int checks;

#define CHECK(cond, msg) do { \
    checks++; \
    if (!(cond)) { fails++; printf("FAIL: %s (line %d)\n", msg, __LINE__); } \
} while (0)

/* Put one ON step-lane cell into a pattern (lane 0). */
static void put_step(proj_pattern_t *pat, int step, int note)
{
    seq_lane_step_t *c = seq_lane_cell(&pat->lanes, 0, step);

    if (!c) return;
    seq_lane_defaults(c);
    c->flags = SEQ_LANE_FLAG_ON;
    c->note = (uint8_t)note;
    pat->used = 1;
}

static int step_on(const proj_pattern_t *pat, int step, int note)
{
    const seq_lane_step_t *c = seq_lane_cell_const(&pat->lanes, 0, step);

    return c && (c->flags & SEQ_LANE_FLAG_ON) && (int)c->note == note;
}

static void test_model(void)
{
    proj_project_t *p = proj_get();
    proj_track_t *tr;
    proj_pattern_t *pat;
    int li;
    proj_lane_t *lane;

    proj_init(p);
    CHECK(p->version == 13, "version 13");
    CHECK(p->tempo == 120.0f, "default tempo");
    CHECK(p->track[0].pattern[0].length == 16u * PROJ_STEP_TICKS,
          "default pattern is one bar");

    tr = proj_track(p, 0);
    pat = proj_pattern(p, 0, 0);
    CHECK(tr && pat && tr->pattern == pat, "track/pattern lookup");
    CHECK(proj_pattern(p, 16, 0) == NULL, "track bounds");
    CHECK(proj_pattern_set_length(pat, 0) == 0 &&
          pat->length == PROJ_STEP_TICKS, "length clamped low");
    CHECK(proj_pattern_set_length(pat, 999999) == 0 &&
          pat->length == 16u * PROJ_BAR_TICKS, "length clamped high");
    pat->length = 4u * PROJ_BAR_TICKS;

    li = proj_lane_add(pat, PROJ_DEST_ENGINE, 7);
    CHECK(li >= 0, "lane add");
    lane = proj_lane_get(pat, li);
    CHECK(proj_lane_find(pat, PROJ_DEST_ENGINE, 7) == lane, "lane find");
    CHECK(proj_lane_event_add(lane, 0, 0.0f) == 0, "lane ev 0");
    CHECK(proj_lane_event_add(lane, 96, 1.0f) == 0, "lane ev 96");
    CHECK(lane->res == PROJ_LANE_RES_DEFAULT, "a new lane starts at 1/16");
    CHECK(proj_lane_res_ticks(lane) == 24u, "1/16 is 24 ticks");
    CHECK(proj_lane_value(lane, 48) == 0.0f,
          "lanes play in steps: the midpoint holds the first value");
    CHECK(proj_lane_value(lane, 200) == 1.0f, "the last value holds at the end");
    /* A lane saved with the retired RAMP flag still plays in steps. */
    lane->legacy_interp = 1u;
    CHECK(proj_lane_value(lane, 48) == 0.0f, "old RAMP lanes play in steps");
    lane->legacy_interp = 0u;
    lane->res = 0u;
    CHECK(proj_lane_res_ticks(lane) == 24u, "res 0 (old files) is 1/16");
    lane->res = 1u;
    CHECK(proj_lane_res_ticks(lane) == 3u, "res 1 is 1/128");
    lane->res = 6u;
    CHECK(proj_lane_res_ticks(lane) == 96u, "res 6 is 1/4");
    lane->res = PROJ_LANE_RES_DEFAULT;

    li = proj_lane_add(pat, PROJ_DEST_PAN, 0);
    lane = proj_lane_get(pat, li);
    proj_lane_event_add(lane, 0, 0.2f);
    proj_lane_event_add(lane, 96, 0.8f);
    CHECK(proj_lane_value(lane, 95) == 0.2f, "step holds value");

    /* Thinning a step lane drops only repeats; every change is a step. */
    li = proj_lane_add(pat, PROJ_DEST_LEVEL, 0);
    lane = proj_lane_get(pat, li);
    proj_lane_event_add(lane, 0, 0.0f);
    proj_lane_event_add(lane, 48, 0.5f);
    proj_lane_event_add(lane, 72, 0.5f);
    proj_lane_event_add(lane, 96, 1.0f);
    CHECK(proj_lane_thin(lane, 0.01f) == 1 && lane->count == 3,
          "lane thinning drops a repeat and keeps every step");
    CHECK(proj_lane_value(lane, 60) == 0.5f && proj_lane_value(lane, 96) == 1.0f,
          "thinning does not change what plays");

}

static void test_save_load(void)
{
    proj_project_t *p = proj_get();
    proj_project_t *copy = malloc(sizeof *copy);
    size_t cap = sizeof(proj_project_t) + 65536u;
    void *buf = malloc(cap);
    size_t n;
    int r;

    CHECK(copy && buf, "round-trip buffers");
    if (!copy || !buf) return;

    proj_init(p);
    p->tempo = 137.5f;
    p->scale_root = 3;
    p->scale_type = 2;
    p->track[5].active = 4;
    p->track[5].level = 0.55f;
    p->track[5].send_a = 0.25f;
    p->metronome_flags = 3;
    p->metronome_level = 42;
    p->drum_mem[12].model[3].valid = 1;           /* P2DM round-trips */
    p->drum_mem[12].model[3].v[0] = 420.0f;
    proj_track_set_sample(&p->track[5], "KICK.WAV", 3);
    proj_pattern_set_length(&p->track[5].pattern[4], 16u * PROJ_BAR_TICKS);
    {
        int li = proj_lane_add(&p->track[5].pattern[4], PROJ_DEST_SEND_A, 1);
        int lj = proj_lane_add(&p->track[5].pattern[4], PROJ_DEST_PAN, 0);

        /* RES and the retired interp byte through the raw P2PT copy. */
        proj_lane_get(&p->track[5].pattern[4], li)->res = 6u;
        proj_lane_get(&p->track[5].pattern[4], li)->legacy_interp = 1u;
        proj_lane_get(&p->track[5].pattern[4], lj)->res = 0xFFu;
        proj_lane_event_add(proj_lane_get(&p->track[5].pattern[4], li), 0, 0.1f);
        proj_lane_event_add(proj_lane_get(&p->track[5].pattern[4], li), 480, 0.9f);
    }
    /* The per-track engine extension blob (FM envelope table) rides the
     * P2TR chunk; fill it with a pattern and let the full memcmp prove
     * it round-trips. */
    for (int i = 0; i < PROJ_ENV_BYTES; i++)
        p->track[5].env_ext[i] = (uint8_t)(0x11 + i);
    /* FILTER page chunk: valid per-parameter values, so P2FL round-trips
     * byte for byte (the loader also sanitises; out-of-range input would be
     * clamped and the memcmp would rightly fail). */
    dsp_filter_defaults(p->filter[5].v);
    dsp_filter_defaults(p->filter[9].v);
    p->filter[5].v[DSP_FILTER_CUTOFF] = 61.0f;
    p->filter[5].v[DSP_FILTER_MORPH] = 77.0f;
    p->filter[5].v[DSP_FILTER_PITCH] = 12.0f;
    p->filter[5].v[DSP_FILTER_DECAY] = -40.0f;
    p->filter[5].v[DSP_FILTER_ROUTE] = 2.0f;
    p->filter[9].v[DSP_FILTER_RESON] = 42.0f;
    p->filter[9].v[DSP_FILTER_GATE] = 88.0f;
    /* The step sequencer's lane grid: N, zoom, playhead, seed and a fully
     * populated cell.  The loader sanitises, so every value here is already
     * in range and the full memcmp proves the grid round-trips exactly. */
    {
        seq_lane_pattern_t *ln = &p->track[5].pattern[4].lanes;
        seq_lane_step_t *c = &ln->step[3][7];

        ln->steps = 5;
        ln->zoom = SEQ_LANE_ZOOM_8T;
        ln->playhead = SEQ_PH_SHUF;
        ln->seed = 0xC0FFEE01u;
        c->flags = SEQ_LANE_FLAG_ON | SEQ_LANE_FLAG_LOCKED;
        c->note = 43;
        c->velocity = 117;
        c->length = 180;
        c->glide = 45;
        c->ratchet = 6;
        c->rslope = -60;
        c->rpitch = 5;
        c->nudge = -12;
        c->chance = 65;
        c->action = SEQ_LANE_ACT_R_NOTE;
        c->jump = 11;
        c->cents = -37;
        seq_lane_pattern_sanitise(ln);
    }

    memcpy(copy, p, sizeof *copy);
    /* The load sanitises lanes: the retired interp byte is zeroed and a junk
     * RES falls back to the default (0); a valid RES is kept. */
    {
        proj_pattern_t *cp = &copy->track[5].pattern[4];

        for (int l = 0; l < PROJ_LANES; l++) {
            cp->lane[l].legacy_interp = 0u;
            if (cp->lane[l].res > PROJ_LANE_RES_COUNT) cp->lane[l].res = 0u;
        }
    }
    n = proj_save(p, buf, cap);
    CHECK(n > 0, "proj_save returns bytes");

    proj_init(p);
    r = proj_load(p, buf, n);
    CHECK(r == 2, "v2 container load");
    CHECK(p->tempo == 137.5f &&
          p->scale_root == 3 && p->scale_type == 2, "v3 header");
    CHECK(memcmp(p, copy, sizeof *copy) == 0, "v3 full-project round trip");
    CHECK(p->track[5].pattern[4].length == 16u * PROJ_BAR_TICKS,
          "16-bar pattern length round-trips");
    {
        const proj_lane_t *ls = proj_lane_find(&p->track[5].pattern[4],
                                               PROJ_DEST_SEND_A, 1);
        const proj_lane_t *lp = proj_lane_find(&p->track[5].pattern[4],
                                               PROJ_DEST_PAN, 0);

        CHECK(ls && ls->res == 6u && ls->legacy_interp == 0u,
              "a lane's RES round-trips; the old interp byte loads as 0");
        CHECK(lp && lp->res == 0u, "a junk RES loads as the default");
    }
    CHECK(strcmp(p->track[5].sample_name, "KICK.WAV") == 0 &&
          p->track[5].sample_slot == 3, "sample file name/slot round-trip");
    CHECK(p->metronome_flags == 3 && p->metronome_level == 42,
          "metronome project flags round-trip");
    CHECK(p->track[5].env_ext[0] == 0x11 &&
          p->track[5].env_ext[PROJ_ENV_BYTES - 1] ==
              (uint8_t)(0x11 + PROJ_ENV_BYTES - 1),
          "engine extension blob round-trips");
    {
        const seq_lane_pattern_t *ln = &p->track[5].pattern[4].lanes;
        const seq_lane_step_t *c = &ln->step[3][7];

        CHECK(ln->steps == 5 && ln->zoom == SEQ_LANE_ZOOM_8T &&
              ln->playhead == SEQ_PH_SHUF && ln->seed == 0xC0FFEE01u,
              "lane header (N, zoom, playhead, seed) round-trips");
        CHECK(c->flags == (SEQ_LANE_FLAG_ON | SEQ_LANE_FLAG_LOCKED) &&
              c->note == 43 && c->velocity == 117 && c->length == 180 &&
              c->glide == 45 && c->ratchet == 6 && c->rslope == -60 &&
              c->rpitch == 5 && c->nudge == -12 && c->chance == 65 &&
              c->action == SEQ_LANE_ACT_R_NOTE && c->jump == 11 &&
              c->cents == -37,
              "lane cell round-trips field for field");
        CHECK(p->track[5].pattern[4].lanes.step[0][0].flags == 0,
              "unset lane cell stays empty");
    }
    CHECK(p->filter[5].v[DSP_FILTER_PITCH] == 12.0f &&
          p->filter[5].v[DSP_FILTER_ROUTE] == 2.0f &&
          p->filter[9].v[DSP_FILTER_RESON] == 42.0f &&
          p->filter[9].v[DSP_FILTER_GATE] == 88.0f,
          "FILTER page (P2FL) values round-trip per track");

    /* The wavetable ENVELOPES page's own data through the project: export
     * the track's envelope table into the project record, save, load and
     * import it back into the engine. */
    {
        uint8_t before[PROJ_ENV_BYTES];

        wt_env_reset_all();
        wt_env_set(5, WTENV_O1_POS, ENVX_A, 0.12f);
        wt_env_set(5, WTENV_O1_POS, ENVX_D, 0.44f);
        wt_env_set(5, WTENV_O1_POS, ENVX_S, 0.33f);
        wt_env_set(5, WTENV_O1_POS, ENVX_R, 0.25f);
        wt_env_set(5, WTENV_GLOBAL_PITCH, ENVX_PRE, 0.1f);
        wt_env_set(5, WTENV_GLOBAL_PITCH, ENVX_ATK_SNAP, 0.9f);
        wt_env_set(5, WTENV_GLOBAL_PITCH, ENVX_STRETCH, 2.0f);
        wt_env_set(5, WTENV_GLOBAL_PITCH, ENVX_INVERT, 1.0f);
        wt_env_set_vel(5, WTENV_VEL_SUB, 0.7f);
        CHECK(wt_env_export(5, p->track[5].env_ext, PROJ_ENV_BYTES) == 0,
              "wt env export into the project");
        memcpy(before, p->track[5].env_ext, sizeof before);
        n = proj_save(p, buf, cap);
        CHECK(n > 0, "proj_save with the wavetable envelope");
        proj_init(p);
        CHECK(proj_load(p, buf, n) == 2, "proj_load with the wavetable envelope");
        wt_env_reset_all();
        CHECK(wt_env_import(5, p->track[5].env_ext, PROJ_ENV_BYTES) == 0,
              "wt env import after load");
        CHECK(memcmp(before, p->track[5].env_ext, sizeof before) == 0,
              "wt env blob is byte-identical after the round trip");
        CHECK(wt_env_get(5, WTENV_O1_POS, ENVX_A) > 0.1f &&
              wt_env_get(5, WTENV_O1_POS, ENVX_D) > 0.4f &&
              wt_env_get(5, WTENV_O1_POS, ENVX_S) > 0.3f &&
              wt_env_get(5, WTENV_O1_POS, ENVX_R) > 0.2f,
              "wt env ADSR survives the project round trip");
        CHECK(fabsf(wt_env_get(5, WTENV_GLOBAL_PITCH, ENVX_PRE) - 0.1f) <
                  1e-4f &&
              fabsf(wt_env_get(5, WTENV_GLOBAL_PITCH, ENVX_ATK_SNAP) -
                    0.9f) < 1e-4f &&
              fabsf(wt_env_get(5, WTENV_GLOBAL_PITCH, ENVX_STRETCH) -
                    2.0f) < 1e-3f &&
              wt_env_get(5, WTENV_GLOBAL_PITCH, ENVX_INVERT) == 1.0f,
              "wt env shape survives the project round trip");
        CHECK(fabsf(wt_env_get_vel(5, WTENV_VEL_SUB) - 0.7f) < 1e-4f,
              "wt env velocity survives the project round trip");
        wt_env_reset_all();
    }

    /* A truncated file is rejected. */
    CHECK(proj_load(p, buf, n / 2) <= 0, "truncated file rejected");
    CHECK(proj_load(p, "junk", 4) <= 0, "bad file rejected");

    free(buf);
    free(copy);
}

static int ev_n;
static int ev_track, ev_kind;
static uint16_t ev_addr;
static float ev_value;

static void autom_cb(void *user, int track, int kind, uint16_t addr, float v)
{
    (void)user;
    ev_n++;
    ev_track = track;
    ev_kind = kind;
    ev_addr = addr;
    ev_value = v;
}

static void test_scale_header_roundtrip(void)
{
    proj_project_t *p = proj_get();
    proj_project_t *q = malloc(sizeof *q);
    size_t cap = sizeof(proj_project_t) + 65536u;
    void *buf = malloc(cap);
    int types = seq_scale_type_count();
    int fails0 = fails;

    CHECK(q && buf, "scale round-trip buffers");
    if (!q || !buf) { free(q); free(buf); return; }
    CHECK(types == 44, "the scale table offers 44 scales");

    for (int r = 0; r < 12; r++) {
        for (int t = 0; t < types; t++) {
            size_t n;

            proj_init(p);
            p->scale_root = (uint8_t)r;
            p->scale_type = (uint8_t)t;
            n = proj_save(p, buf, cap);
            if (n == 0) {
                CHECK(0, "scale project saves");
                continue;
            }
            memset(q, 0, sizeof *q);
            CHECK(proj_load(q, buf, n) == 2, "scale project loads");
            CHECK(q->scale_root == r && q->scale_type == t,
                  "root/scale survive the project chunk");
        }
    }
    CHECK(fails == fails0, "every root/scale pair round-trips");
    free(q);
    free(buf);
}

static void test_automation(void)
{
    proj_project_t *p = proj_get();
    proj_pattern_t *pat;
    proj_lane_t *ramp, *step, *muted;
    autom_state_t aut;
    int lr, ls, lm;

    proj_init(p);
    pat = proj_pattern(p, 0, 0);
    lr = proj_lane_add(pat, PROJ_DEST_ENGINE, 8);
    ls = proj_lane_add(pat, PROJ_DEST_PAN, 0);
    lm = proj_lane_add(pat, PROJ_DEST_LEVEL, 0);
    ramp = proj_lane_get(pat, lr);
    step = proj_lane_get(pat, ls);
    muted = proj_lane_get(pat, lm);
    CHECK(ramp && step && muted, "automation lanes");
    proj_lane_event_add(ramp, 0, 0.0f);
    proj_lane_event_add(ramp, 96, 1.0f);
    proj_lane_event_add(step, 0, 0.2f);
    proj_lane_event_add(step, 96, 0.8f);
    proj_lane_event_add(muted, 0, 0.5f);
    muted->mute = 1;
    p->track[0].active = 0;

    autom_reset(&aut);
    ev_n = 0;
    CHECK(autom_eval_track(&aut, 0, pat, 0, autom_cb, NULL) == 2,
          "two active lanes emit at tick 0");
    ev_n = 0;
    autom_eval_track(&aut, 0, pat, 48, autom_cb, NULL);
    CHECK(ev_n == 0, "between events every lane holds its step");
    ev_n = 0;
    autom_eval_track(&aut, 0, pat, 48, autom_cb, NULL);
    CHECK(ev_n == 0, "unchanged automation is not re-sent");
    ev_n = 0;
    autom_eval_track(&aut, 0, pat, 96, autom_cb, NULL);
    CHECK(ev_n == 2, "both lanes step at the next event");
    ev_n = 0;
    autom_eval_track(&aut, 0, pat, 0, autom_cb, NULL);
    CHECK(ev_n == 2, "loop wrap re-sends the start values");

    /* Touch-latch recording replaces only the touched window. */
    CHECK(autom_touch(ramp, 48, 0.7f, 24) == 0,
          "touch adds an event");
    CHECK(autom_touch(ramp, 72, 0.8f, 24) == 0,
          "touch overwrites its window");
    CHECK(proj_lane_value(ramp, 0) == 0.0f, "event before window survives");
    CHECK(proj_lane_value(ramp, 96) == 1.0f, "event after window survives");
    CHECK(proj_lane_value(ramp, 72) == 0.8f, "touch value recorded");
    {
        int found_48 = 0;
        for (int i = 0; i < ramp->count; i++)
            if (ramp->ev[i].tick == 48) found_48 = 1;
        CHECK(!found_48, "window event replaced");
    }

    /* A touch pass that crosses the loop boundary. */
    proj_lane_clear(ramp);
    proj_lane_event_add(ramp, 0, 0.1f);
    proj_lane_event_add(ramp, 300, 0.9f);
    CHECK(autom_touch(ramp, 10, 0.4f, 350) == 0,
          "wrapped touch");
    CHECK(proj_lane_value(ramp, 300) == 0.9f, "wrapped touch keeps inside");
    CHECK(proj_lane_value(ramp, 10) == 0.4f, "wrapped touch value");

    /* Lane generators: range, determinism, seed. */
    {
        static const int shapes[6] = {
            AUTOM_SHAPE_SINE, AUTOM_SHAPE_TRI, AUTOM_SHAPE_RAMP,
            AUTOM_SHAPE_SQUARE, AUTOM_SHAPE_RANDOM, AUTOM_SHAPE_SMOOTH
        };
        proj_lane_event_t first[AUTOM_GEN_POINTS];

        for (int s = 0; s < 6; s++) {
            int n = autom_generate(ramp, 384, 2, 0.1f, 0.9f, shapes[s], 7u);

            CHECK(n == AUTOM_GEN_POINTS, "generator fills the lane");
            for (int i = 0; i < n; i++)
                CHECK(ramp->ev[i].value >= 0.1f && ramp->ev[i].value <= 0.9f,
                      "generator stays in range");
            for (int i = 0; i < n; i++) first[i] = ramp->ev[i];
            autom_generate(ramp, 384, 2, 0.1f, 0.9f, shapes[s], 7u);
            CHECK(memcmp(first, ramp->ev, sizeof first) == 0,
                  "generator is deterministic for a seed");
            if (shapes[s] == AUTOM_SHAPE_RANDOM) {
                autom_generate(ramp, 384, 2, 0.1f, 0.9f, shapes[s], 8u);
                CHECK(memcmp(first, ramp->ev, sizeof first) != 0,
                      "random generator changes with the seed");
            }
        }
    }
}

/* A live twist bypasses one destination on a track.  The bypass is keyed by
 * (kind, addr), so another pattern's lane in the same slot still plays; and
 * re-engaging sends the current value even when it equals the last one sent
 * before the bypass (the knob moved it in between). */
static void test_autom_bypass(void)
{
    proj_project_t *p = proj_get();
    proj_pattern_t *pa, *pb;
    proj_lane_t *la, *lb;
    autom_state_t aut, autb;
    int ia, ib;

    proj_init(p);
    pa = proj_pattern(p, 0, 0);
    pb = proj_pattern(p, 0, 1);
    ia = proj_lane_add(pa, PROJ_DEST_LEVEL, 0);
    ib = proj_lane_add(pb, PROJ_DEST_PAN, 0);
    la = proj_lane_get(pa, ia);
    lb = proj_lane_get(pb, ib);
    CHECK(ia >= 0 && ib >= 0 && la && lb, "bypass lanes");
    proj_lane_event_add(la, 0, 0.1f);
    proj_lane_event_add(la, 96, 0.9f);
    proj_lane_event_add(lb, 0, 0.5f);
    p->track[0].active = 0;
    autom_bypass_clear_all();

    autom_reset(&aut);
    ev_n = 0;
    CHECK(autom_eval_track(&aut, 0, pa, 0, autom_cb, NULL) == 1,
          "lane emits before it is bypassed");
    CHECK(autom_bypass_set(0, PROJ_DEST_LEVEL, 0, 1) == 1 &&
          autom_bypassed(0, PROJ_DEST_LEVEL, 0),
          "a twist bypasses the destination");
    CHECK(autom_bypass_set(0, PROJ_DEST_LEVEL, 0, 1) == 0,
          "a second bypass is a no-op");
    ev_n = 0;
    CHECK(autom_eval_track(&aut, 0, pa, 48, autom_cb, NULL) == 0,
          "a bypassed lane does not emit");

    /* The same slot in another pattern is a different destination. */
    autom_reset(&autb);
    ev_n = 0;
    CHECK(autom_eval_track(&autb, 0, pb, 0, autom_cb, NULL) == 1,
          "another pattern's lane in the same slot still emits");

    CHECK(autom_bypass_set(0, PROJ_DEST_LEVEL, 0, 0) == 1,
          "bypass clears");
    ev_n = 0;
    CHECK(autom_eval_track(&aut, 0, pa, 48, autom_cb, NULL) == 1 &&
          ev_kind == PROJ_DEST_LEVEL && ev_value == 0.1f,
          "re-engaged lane re-sends the held value");

    /* The per-track table has AUTOM_LANES entries; a 17th fails closed (no
     * eviction, no wrong entry), and freeing one reuses the slot. */
    {
        int all = 1;

        for (int a = 0; a < AUTOM_LANES; a++)
            if (autom_bypass_set(1, PROJ_DEST_PAN, (uint16_t)a, 1) != 1)
                all = 0;
        CHECK(all, "all 16 destination slots take a bypass");
        CHECK(autom_bypass_set(1, PROJ_DEST_PAN, 99, 1) == -1,
              "a 17th destination fails closed");
        CHECK(!autom_bypassed(1, PROJ_DEST_PAN, 99) &&
              autom_bypassed(1, PROJ_DEST_PAN, 5),
              "a failed set leaves the other entries alone");
        CHECK(autom_bypass_set(1, PROJ_DEST_PAN, 0, 0) == 1,
              "freeing one slot");
        CHECK(autom_bypass_set(1, PROJ_DEST_PAN, 99, 1) == 1,
              "the freed slot is reused");
    }
    autom_bypass_clear_all();
    CHECK(!autom_bypassed(0, PROJ_DEST_LEVEL, 0),
          "clear_all drops every bypass");
}

static engine_voice_t *find_note(engine_t *e, int track, int note)
{
    int i;

    for (i = 0; i < (int)e->max_voices; i++) {
        engine_voice_t *v = &e->voices[i];

        if (v->active && !v->retiring && !v->pending &&
            v->owner == track && (int)v->note == note)
            return v;
    }
    return NULL;
}

static void test_voice_locks(void)
{
    engine_config_t cfg;
    engine_t e;
    engine_lock_t lk[2] = {
        { WT_O1_POS, 0, 0.2f },
        { WT_DETUNE, 0, 10.0f },
    };
    float l[32], r[32];
    int blk;

    engine_config_defaults(&cfg);
    cfg.max_voices = 4;
    cfg.voice_budget = ENGINE_BUDGET_UNLIMITED;
    cfg.track_type[0] = (uint8_t)engine_type_find("wavetable");
    cfg.track_polyphony[0] = 4;
    CHECK(engine_init(&e, &cfg) == 0, "lock test engine init");
    engine_param(&e, 0, WT_O1_POS, 0.8f);
    engine_param(&e, 0, WT_DETUNE, 1.2f);
    engine_flush_params(&e);

    engine_note_on(&e, 0, 60, 0.8f);
    engine_note_on_locked_cents(&e, 0, 64, 0.8f, 0, lk, 2);

    {
        engine_voice_t *a = find_note(&e, 0, 60);
        engine_voice_t *b = find_note(&e, 0, 64);

        CHECK(a && b, "both voices active");
        CHECK(a && a->use_snapshot == 0, "unlocked note uses the track sound");
        CHECK(b && b->use_snapshot == 1, "locked note uses its snapshot");
        CHECK(b && b->params[WT_O1_POS] == 0.2f,
              "lock value in the voice");
        CHECK(b && b->params[WT_DETUNE] == 10.0f, "second lock value");
        CHECK(e.tracks[0].params[WT_O1_POS] == 0.8f &&
              e.tracks[0].params[WT_DETUNE] == 1.2f,
              "track sound is untouched");
    }

    for (blk = 0; blk < 4; blk++) {
        engine_render(&e, l, r, 32);
        for (int i = 0; i < 32; i++)
            CHECK(l[i] == l[i] && r[i] == r[i], "locked voices render finite");
    }

    /* Next unlocked note on the same track: back to the track sound. */
    engine_track_all_notes_off(&e, 0);
    for (blk = 0; blk < 600; blk++) engine_render(&e, l, r, 32);
    engine_note_on(&e, 0, 67, 0.8f);
    {
        engine_voice_t *c = find_note(&e, 0, 67);

        CHECK(c && c->use_snapshot == 0,
              "next unlocked note restores the track sound");
    }

    /* Stolen voice path: polyphony 1, the locked note begins after the fade. */
    cfg.track_polyphony[0] = 1;
    CHECK(engine_init(&e, &cfg) == 0, "stolen-lock engine init");
    engine_param(&e, 0, WT_O1_POS, 0.8f);
    engine_flush_params(&e);
    engine_note_on(&e, 0, 60, 0.8f);
    engine_note_on_locked_cents(&e, 0, 64, 0.8f, 0, lk, 2);
    for (blk = 0; blk < 8; blk++) engine_render(&e, l, r, 32);
    {
        engine_voice_t *d = find_note(&e, 0, 64);

        CHECK(d && d->use_snapshot == 1 &&
              d->params[WT_O1_POS] == 0.2f,
              "stolen note gets its locks when it begins");
    }
}

static void test_playback(void)
{
    proj_project_t *p = proj_get();
    play_t pl;

    proj_init(p);
    p->launch = PROJ_LAUNCH_BAR;
    p->track[0].active = 0;

    play_init(&pl, p);
    play_set_running(&pl, 1);
    play_advance(&pl, 0);
    CHECK(pl.track[0].active == 0, "playback starts on the active pattern");

    /* Queued pattern switches on the next bar, not mid-bar. */
    play_queue_pattern(&pl, 0, 2);
    play_advance(&pl, 100);
    CHECK(p->track[0].active == 0, "queued switch waits for the bar");
    play_advance(&pl, PROJ_BAR_TICKS);
    CHECK(p->track[0].active == 2 && pl.track[0].active == 2,
          "queued pattern switches on the bar");

}

static void test_background_load(void)
{
    proj_project_t *p = proj_get();
    proj_project_t *old_active;
    void *buf;
    size_t cap = sizeof(proj_project_t) + 65536u;
    size_t n;

    proj_init(p);
    p->tempo = 123.0f;
    put_step(&p->track[0].pattern[0], 2, 60);
    buf = malloc(cap);
    CHECK(buf != NULL, "background buffer");
    if (!buf) return;
    n = proj_save(p, buf, cap);
    CHECK(n > 0, "background source saved");

    p->tempo = 99.0f;
    old_active = p;
    CHECK(proj_bg_begin(buf, n) == 0, "background load begin");
    {
        int guard = 0;

        while (proj_bg_step(4096u) > 0 && guard++ < 100000) { }
    }
    CHECK(proj_bg_done(), "background load complete");
    CHECK(proj_get()->tempo == 99.0f, "active project untouched while loading");
    CHECK(proj_bg_try_swap(1) == 0, "no swap mid-bar");
    CHECK(proj_get() == old_active, "active pointer unchanged before the bar");
    autom_bypass_clear_all();
    CHECK(autom_bypass_set(0, PROJ_DEST_PAN, 0, 1) == 1,
          "bypass before the cue swap");
    CHECK(proj_bg_try_swap(PROJ_BAR_TICKS) == 1, "swap at the bar");
    CHECK(!autom_bypassed(0, PROJ_DEST_PAN, 0),
          "a cue swap re-engages automation");
    CHECK(proj_get()->tempo == 123.0f, "loaded project is now active");
    CHECK(step_on(&proj_get()->track[0].pattern[0], 2, 60),
          "loaded patterns are complete");
    CHECK(proj_back() == old_active, "old project becomes the back buffer");

    /* Block straddling a bar boundary also triggers the swap. */
    proj_get()->tempo = 88.0f;
    CHECK(proj_bg_begin(buf, n) == 0, "straddle background load begin");
    {
        int guard = 0;

        while (proj_bg_step(4096u) > 0 && guard++ < 100000) { }
    }
    CHECK(proj_bg_done(), "straddle background load complete");
    CHECK(proj_bg_try_swap_block(10u, 20u) == 0, "no swap inside bar");
    CHECK(proj_bg_try_swap_block(PROJ_BAR_TICKS - 4u, PROJ_BAR_TICKS + 6u) == 1,
          "swap when block crosses the bar");
    CHECK(proj_get()->tempo == 123.0f, "straddled swap activates new project");
    free(buf);
}

static void test_setlist_swap_undo(void)
{
    proj_project_t *p = proj_get();
    size_t cap = sizeof(proj_project_t) + 65536u;
    uint8_t *a = malloc(cap);
    uint8_t *b = malloc(cap);
    size_t la = 0, lb = 0;

    CHECK(a && b, "setlist undo buffers");
    if (!a || !b) {
        free(a);
        free(b);
        return;
    }
    proj_init(p);
    p->tempo = 100.0f;
    proj_pattern_clear(&p->track[0].pattern[0]);
    put_step(&p->track[0].pattern[0], 0, 60);
    la = proj_save(p, a, cap);
    CHECK(la > 0, "setlist undo source A");

    p->tempo = 200.0f;
    proj_pattern_clear(&p->track[0].pattern[0]);
    put_step(&p->track[0].pattern[0], 1, 67);
    lb = proj_save(p, b, cap);
    CHECK(lb > 0, "setlist undo source B");

    /* UNDO: restore the pre-setlist project. */
    CHECK(proj_load(p, a, la) == 2 && fabsf(p->tempo - 100.0f) < 1.0e-6f,
          "setlist undo restores the earlier project");

    /* Setlist/autosave replacement loads B in the back buffer and swaps. */
    CHECK(proj_bg_begin(b, lb) == 0, "setlist replacement begins");
    {
        int guard = 0;

        while (proj_bg_step(4096u) > 0 && guard++ < 100000) { }
    }
    CHECK(proj_bg_done() && proj_bg_try_swap(PROJ_BAR_TICKS) == 1,
          "setlist replacement swaps at the bar");
    CHECK(fabsf(proj_get()->tempo - 200.0f) < 1.0e-6f,
          "setlist replacement is live");

    /* The one-level project undo restores A again. */
    CHECK(proj_load(proj_get(), a, la) == 2 &&
          fabsf(proj_get()->tempo - 100.0f) < 1.0e-6f,
          "setlist replacement undo restores the earlier project");

    free(a);
    free(b);
}

static proj_preset_t s_fake_bank[PROJ_TRACKS][PROJ_PRESET_SLOTS];
static uint8_t s_fake_midi[16];
static size_t s_fake_midi_len;

static int fake_preset_get(void *user, int track, int slot, proj_preset_t *out)
{
    (void)user;
    if (track < 0 || track >= PROJ_TRACKS ||
        slot < 0 || slot >= PROJ_PRESET_SLOTS)
        return -1;
    *out = s_fake_bank[track][slot];
    return 0;
}

static int fake_preset_set(void *user, int track, int slot,
                           const proj_preset_t *in)
{
    (void)user;
    if (track < 0 || track >= PROJ_TRACKS ||
        slot < 0 || slot >= PROJ_PRESET_SLOTS)
        return -1;
    s_fake_bank[track][slot] = *in;
    return 0;
}

static size_t fake_midi_get(void *user, void *buf, size_t cap)
{
    (void)user;
    if (!buf || cap < s_fake_midi_len) return 0;
    memcpy(buf, s_fake_midi, s_fake_midi_len);
    return s_fake_midi_len;
}

static int fake_midi_set(void *user, const void *buf, size_t len)
{
    (void)user;
    if (!buf || len > sizeof s_fake_midi) return -1;
    memcpy(s_fake_midi, buf, len);
    s_fake_midi_len = len;
    return 0;
}

static float s_fake_fx[4];

static size_t fake_fx_get(void *user, void *buf, size_t cap)
{
    (void)user;
    if (!buf || cap < sizeof s_fake_fx) return 0;
    memcpy(buf, s_fake_fx, sizeof s_fake_fx);
    return sizeof s_fake_fx;
}

static int fake_fx_set(void *user, const void *buf, size_t len)
{
    (void)user;
    if (!buf || len != sizeof s_fake_fx) return -1;
    memcpy(s_fake_fx, buf, len);
    return 0;
}

static void test_fx_chunk(void)
{
    proj_project_t *p = proj_get();
    void *buf = malloc(sizeof(proj_project_t) + 65536u);
    size_t n;

    CHECK(buf != NULL, "FX chunk buffer");
    if (!buf) return;
    proj_set_fx_io(fake_fx_get, fake_fx_set, NULL);
    s_fake_fx[0] = 12.0f;
    s_fake_fx[1] = 34.0f;
    s_fake_fx[2] = 56.0f;
    s_fake_fx[3] = 78.0f;
    proj_init(p);
    n = proj_save(p, buf, sizeof(proj_project_t) + 65536u);
    CHECK(n > 0, "project with P2FX saves");
    memset(s_fake_fx, 0, sizeof s_fake_fx);
    proj_init(p);
    CHECK(proj_load(p, buf, n) == 2, "project with P2FX loads");
    CHECK(s_fake_fx[0] == 12.0f && s_fake_fx[3] == 78.0f,
          "P2FX values round-trip");
    proj_set_fx_io(NULL, NULL, NULL);
    free(buf);
}

#define FAKE_TRKFX_N (16 * 12)
static float s_fake_trkfx[FAKE_TRKFX_N];

static size_t fake_trkfx_get(void *user, void *buf, size_t cap)
{
    (void)user;
    if (!buf || cap < sizeof s_fake_trkfx) return 0;
    memcpy(buf, s_fake_trkfx, sizeof s_fake_trkfx);
    return sizeof s_fake_trkfx;
}

static int fake_trkfx_set(void *user, const void *buf, size_t len)
{
    (void)user;
    if (!buf || len != sizeof s_fake_trkfx) return -1;
    memcpy(s_fake_trkfx, buf, len);
    return 0;
}

static void test_trkfx_chunk(void)
{
    proj_project_t *p = proj_get();
    void *buf = malloc(sizeof(proj_project_t) + 65536u);
    size_t n;

    CHECK(buf != NULL, "track FX chunk buffer");
    if (!buf) return;
    proj_set_trkfx_io(fake_trkfx_get, fake_trkfx_set, NULL);
    for (int i = 0; i < FAKE_TRKFX_N; i++)
        s_fake_trkfx[i] = (float)(i + 1) * 0.25f;
    proj_init(p);
    n = proj_save(p, buf, sizeof(proj_project_t) + 65536u);
    CHECK(n > 0, "project with P2TX saves");
    memset(s_fake_trkfx, 0, sizeof s_fake_trkfx);
    proj_init(p);
    CHECK(proj_load(p, buf, n) == 2, "project with P2TX loads");
    CHECK(s_fake_trkfx[0] == 0.25f && s_fake_trkfx[79] == 20.0f &&
          s_fake_trkfx[FAKE_TRKFX_N - 1] == 48.0f,
          "P2TX values round-trip");
    proj_set_trkfx_io(NULL, NULL, NULL);
    free(buf);
}

static uint8_t s_fake_ui[32];
static size_t s_fake_ui_len;
static int s_fake_ui_rc;
static int s_fake_ui_calls;

static size_t fake_ui_get(void *user, void *buf, size_t cap)
{
    (void)user;
    if (!buf || cap < s_fake_ui_len) return 0;
    memcpy(buf, s_fake_ui, s_fake_ui_len);
    return s_fake_ui_len;
}

static int fake_ui_set(void *user, const void *buf, size_t len)
{
    (void)user;
    s_fake_ui_calls++;
    if (!buf || len > sizeof s_fake_ui) return -1;
    memcpy(s_fake_ui, buf, len);
    s_fake_ui_len = len;
    return s_fake_ui_rc;
}

static void test_ui_chunk(void)
{
    proj_project_t *p = proj_get();
    void *buf = malloc(sizeof(proj_project_t) + 65536u);
    size_t n;

    CHECK(buf != NULL, "UI chunk buffer");
    if (!buf) return;

    s_fake_ui_len = 5;
    for (int i = 0; i < 5; i++) s_fake_ui[i] = (uint8_t)(0x10 + i);
    s_fake_ui_rc = 0;
    proj_set_ui_io(fake_ui_get, fake_ui_set, NULL);
    proj_init(p);
    n = proj_save(p, buf, sizeof(proj_project_t) + 65536u);
    CHECK(n > 0, "project with P2UI saves");

    /* A different length on load is handed to set as-is. */
    s_fake_ui_len = 9;
    s_fake_ui_calls = 0;
    proj_init(p);
    CHECK(proj_load(p, buf, n) == 2, "project with P2UI loads");
    CHECK(s_fake_ui_calls == 1 && s_fake_ui_len == 5 &&
          s_fake_ui[0] == 0x10 && s_fake_ui[4] == 0x14,
          "P2UI payload round-trips at its stored length");

    /* A non-zero set return is a warning, never a load failure. */
    s_fake_ui_rc = -7;
    proj_init(p);
    CHECK(proj_load(p, buf, n) == 2,
          "a rejected P2UI payload does not fail the load");

    /* No adapter means no chunk; a file without P2UI loads with defaults. */
    s_fake_ui_rc = 0;
    proj_set_ui_io(NULL, NULL, NULL);
    proj_init(p);
    n = proj_save(p, buf, sizeof(proj_project_t) + 65536u);
    CHECK(n > 0, "project without P2UI saves");
    proj_set_ui_io(fake_ui_get, fake_ui_set, NULL);
    s_fake_ui_calls = 0;
    proj_init(p);
    CHECK(proj_load(p, buf, n) == 2, "file without P2UI loads");
    CHECK(s_fake_ui_calls == 0, "set is not called for a missing P2UI");

    proj_set_ui_io(NULL, NULL, NULL);
    free(buf);
}

static void test_presets_midi(void)
{
    proj_project_t *p = proj_get();
    size_t cap = sizeof(proj_project_t) + 200000u;
    void *buf = malloc(cap);
    size_t n;

    CHECK(buf != NULL, "preset test buffer");
    if (!buf) return;

    memset(s_fake_bank, 0, sizeof s_fake_bank);
    s_fake_bank[2][3].used = 1;
    s_fake_bank[2][3].engine = 1;
    s_fake_bank[2][3].count = 2;
    s_fake_bank[2][3].v[0] = 0.25f;
    s_fake_bank[2][3].v[1] = 0.75f;
    snprintf(s_fake_bank[2][3].name, sizeof s_fake_bank[2][3].name,
             "%s", "BASS");
    s_fake_midi_len = 12;
    for (int i = 0; i < 12; i++) s_fake_midi[i] = (uint8_t)(0xA0 + i);

    proj_set_preset_io(fake_preset_get, fake_preset_set, NULL);
    proj_set_midi_io(fake_midi_get, fake_midi_set, NULL);
    proj_init(p);
    p->tempo = 111.0f;
    n = proj_save(p, buf, cap);
    CHECK(n > 0, "project with presets and MIDI saves");

    memset(s_fake_bank, 0, sizeof s_fake_bank);
    memset(s_fake_midi, 0, sizeof s_fake_midi);
    s_fake_midi_len = 0;
    proj_init(p);
    CHECK(proj_load(p, buf, n) == 2, "project with presets and MIDI loads");
    CHECK(s_fake_bank[2][3].used && s_fake_bank[2][3].engine == 1 &&
          s_fake_bank[2][3].count == 2 &&
          s_fake_bank[2][3].v[0] == 0.25f &&
          s_fake_bank[2][3].v[1] == 0.75f &&
          strcmp(s_fake_bank[2][3].name, "BASS") == 0,
          "preset bank and name round-trip");
    CHECK(!s_fake_bank[2][4].used, "unused preset slot is cleared");
    CHECK(s_fake_midi_len == 12 && s_fake_midi[0] == 0xA0 &&
          s_fake_midi[11] == 0xAB, "MIDI settings round-trip");

    /* Background load stages the bank/MIDI until the bar swap. */
    {
        proj_preset_t before = s_fake_bank[2][3];

        s_fake_bank[2][3].used = 0;    /* sentinel: the old project's bank */
        CHECK(proj_bg_begin(buf, n) == 0, "preset background load begins");
        {
            int guard = 0;

            while (proj_bg_step(4096u) > 0 && guard++ < 100000) { }
        }
        CHECK(proj_bg_done(), "preset background load completes");
        CHECK(!s_fake_bank[2][3].used, "bank stays with the playing project");
        CHECK(proj_bg_try_swap(PROJ_BAR_TICKS) == 1, "preset swap at the bar");
        CHECK(s_fake_bank[2][3].used &&
              s_fake_bank[2][3].v[1] == 0.75f,
              "staged bank applied at the bar");
        CHECK(s_fake_midi_len == 12 && s_fake_midi[0] == 0xA0,
              "staged MIDI applied at the bar");
        (void)before;
    }

    /* Without the adapters the same project still loads (no P2PS/P2MI). */
    proj_set_preset_io(NULL, NULL, NULL);
    proj_set_midi_io(NULL, NULL, NULL);
    n = proj_save(p, buf, cap);
    CHECK(n > 0, "project without adapters saves");
    proj_init(p);
    CHECK(proj_load(p, buf, n) == 2, "v2 without P2PS/P2MI loads");
    free(buf);
}

/* The drum engine's 30 canonical parameters survive a project save and
 * load unchanged (the project layer stores param[id] verbatim). */
static void test_drum_params_roundtrip(void)
{
    proj_project_t *p = proj_get();
    proj_project_t *q = malloc(sizeof *q);
    size_t cap = sizeof(proj_project_t) + 65536u;
    void *buf = malloc(cap);
    const engine_vtable_t *vt = engine_type(engine_type_find("drums2"));
    size_t n;
    float defs[DRUM_PARAM_COUNT];
    int i, ok = 1;

    CHECK(q && buf && vt, "drum params round-trip buffers");
    if (!q || !buf || !vt) { free(q); free(buf); return; }

    proj_init(p);
    p->track[0].engine = (uint8_t)engine_type_find("drums2");
    p->track[0].type = p->track[0].engine;
    p->track[0].param_count = (uint16_t)vt->param_count;
    drum_model_defaults(DRUM_MODEL_RIM, defs);
    for (i = 0; i < DRUM_PARAM_COUNT; i++) {
        /* Deterministic, parameter-specific values inside the range. */
        const drum_param_desc_t *dd = drum_param_desc(i);
        float v = dd->min + (dd->max - dd->min) *
                  (float)((i * 37) % 100) * 0.01f;

        if (i == DRUM_PARAM_MODEL) v = (float)DRUM_MODEL_RIM;
        if (i == DRUM_PARAM_RAND) v = 0.0f;
        p->track[0].param[i] = v;
    }
    p->track[0].param[DRUM_PARAM_HARM] = 0.73f;
    p->track[0].param[DRUM_PARAM_TRIG] = (float)DRUM_TRIG_CHOKE;

    n = proj_save(p, buf, cap);
    CHECK(n > 0, "drum params project saves");
    memset(q, 0, sizeof *q);
    CHECK(proj_load(q, buf, n) == 2, "drum params project loads");
    CHECK(q->track[0].param_count == DRUM_PARAM_COUNT,
          "drum params count round-trips");
    for (i = 0; i < DRUM_PARAM_COUNT; i++) {
        if (q->track[0].param[i] != p->track[0].param[i]) ok = 0;
    }
    CHECK(ok, "all 30 drum parameters round-trip");
    CHECK(q->track[0].param[DRUM_PARAM_HARM] == 0.73f &&
          q->track[0].param[DRUM_PARAM_TRIG] == (float)DRUM_TRIG_CHOKE,
          "drum HARM and TRIG round-trip");
    free(q);
    free(buf);
}

/* Load safety: a project file is untrusted input.  Values that are used as
 * array indexes or divisors must be range-checked at load, or a corrupt (or
 * hand-edited) file can index past proj_pattern_t.pattern[] or divide by a
 * zero pattern length. */
static void test_load_sanitises(void)
{
    proj_project_t *p = proj_get();
    proj_project_t *q = malloc(sizeof *q);
    size_t cap = sizeof(proj_project_t) + 65536u;
    void *buf = malloc(cap);
    proj_pattern_t *pat;
    size_t n;

    CHECK(q && buf, "sanitise buffers");
    if (!q || !buf) { free(q); free(buf); return; }

    proj_init(p);
    p->tempo = 0.0f / 0.0f;              /* NaN, as a corrupt file can hold */
    p->ts_num = 0;
    p->ts_den = 0;
    p->count_in = 200;
    p->metronome_level = 250;
    p->scale_root = 99;
    p->scale_type = 250;
    p->track[0].active = 200;            /* indexes proj_track_t.pattern[] */
    p->track[1].midi_ch = 200;
    p->track[1].drum_lanes = 99;
    pat = &p->track[0].pattern[0];
    pat->used = 1;
    pat->length = 0;                     /* div by zero in the playhead */
    pat->follow = 200;
    pat->follow_chance = 250;
    pat->lane[0].used = 1;
    pat->lane[0].count = 60000;          /* past ev[PROJ_LANE_EVENTS] */
    pat->lane[0].kind = 200;
    n = proj_save(p, buf, cap);
    CHECK(n > 0, "corrupt project saves");

    memset(q, 0, sizeof *q);
    CHECK(proj_load(q, buf, n) == 2, "corrupt project loads");
    CHECK(isfinite(q->tempo) && q->tempo >= 20.0f && q->tempo <= 300.0f,
          "tempo is finite and in range");
    CHECK(q->ts_num >= 1 && q->ts_num <= 32 &&
          q->ts_den >= 1 && q->ts_den <= 32, "time signature is sane");
    CHECK(q->count_in <= 2, "count-in is sane");
    CHECK(q->metronome_level <= 100, "metronome level is sane");
    CHECK(q->scale_root <= 11, "scale root is in range");
    CHECK(q->scale_type < (uint8_t)seq_scale_type_count(),
          "scale type indexes the table");
    CHECK(q->track[0].active < PROJ_PATTERNS, "active pattern is in range");
    CHECK(q->track[1].midi_ch == 0xFF || q->track[1].midi_ch < 16,
          "MIDI channel is in range");
    pat = &q->track[0].pattern[0];
    CHECK(pat->length >= PROJ_STEP_TICKS &&
          pat->length <= 16u * PROJ_BAR_TICKS, "pattern length is in range");
    CHECK(pat->follow < 5 && pat->follow_chance <= 100,
          "pattern follow fields are in range");
    CHECK(pat->lane[0].count <= PROJ_LANE_EVENTS, "lane event count fits");
    CHECK(pat->lane[0].kind <= PROJ_DEST_MASTER_FX, "lane destination exists");

    /* The set-list background loader stages the same file and swaps it at
     * the bar; it must sanitise too. */
    {
        int guard = 0;

        CHECK(proj_bg_begin(buf, n) == 0, "corrupt background load begins");
        while (proj_bg_step(4096u) > 0 && guard++ < 200000) { }
        CHECK(proj_bg_done(), "corrupt background load completes");
        CHECK(proj_bg_try_swap(0u) == 1, "corrupt background load swaps");
        CHECK(isfinite(proj_get()->tempo) &&
              proj_get()->tempo >= 20.0f && proj_get()->tempo <= 300.0f,
              "the background load sanitises the header");
        CHECK(proj_get()->track[0].active < PROJ_PATTERNS &&
              proj_get()->track[0].pattern[0].length >= PROJ_STEP_TICKS,
              "the background load sanitises the patterns");
    }

    /* project_v2_apply feeds the loaded tempo straight into the sequencer;
     * a NaN here used to reach seq_set_tempo's integer division. */
    {
        static seq_t sq;
        seq_config_t sc;

        seq_config_defaults(&sc);
        CHECK(seq_init(&sq, &sc) == 0, "sanitise seq init");
        seq_set_tempo(&sq, q->tempo);
        CHECK(sq.bpm_milli >= 20000u && sq.bpm_milli <= 300000u &&
              sq.tick_num != 0ull,
              "the loaded tempo is safe for the sequencer");
    }

    /* The sequencer can start on the loaded project without touching an
     * out-of-range pattern. */
    {
        static play_t pl;

        play_init(&pl, q);
        play_set_running(&pl, 1);
        play_advance(&pl, 0u);
        play_advance(&pl, PROJ_BAR_TICKS);
        play_advance(&pl, 4u * PROJ_BAR_TICKS);
        CHECK(1, "the loaded project survives three bars of playback");
    }

    free(buf);
    free(q);
}

/* Every chunk of the container is untrusted input.  The ids are the
 * ones model/project.c writes (the P2xx project chunks). */
#define T_P2HD 0x44483250u
#define T_P2TR 0x52543250u
#define T_P2PT 0x54503250u
#define T_P2PI 0x49503250u
#define T_P2PS 0x53503250u
#define T_P2MI 0x494D3250u
#define T_P2FX 0x32463250u   /* P2F2 after the FX section redesign */
#define T_P2TX 0x32543250u   /* P2T2, 38 values per track */
#define T_P2UI 0x49553250u
/* The removed rack engine's chunk id: kept for the load-compat test below. */
#define T_P2RK 0x4B523250u

/* Overwrite every payload of `id` with 0xFF (NaN floats, 0xFF indexes).
 * Returns how many chunks were hit. */
static int corrupt_chunks(void *buf, size_t n, uint32_t id)
{
    seq_persist_reader_t r;
    const uint8_t *data;
    size_t size;
    uint32_t cid;
    int found = 0;

    if (seq_persist_open(&r, buf, n) != 0) return 0;
    while (seq_persist_next(&r, &cid, &data, &size) > 0) {
        size_t off;

        if (cid != id || size == 0 || n == 0) continue;
        off = (size_t)(data - (const uint8_t *)buf);
        if (off + size > n) continue;
        memset((uint8_t *)buf + off, 0xFF, size);
        found++;
    }
    return found;
}

/* The invariants every load must hold, whatever the file said. */
static void check_loaded_project_is_sane(const proj_project_t *q,
                                        const char *what)
{
    char msg[64];
    int t;

    snprintf(msg, sizeof msg, "%s: tempo sane", what);
    CHECK(isfinite(q->tempo) && q->tempo >= 20.0f && q->tempo <= 300.0f, msg);
    for (t = 0; t < PROJ_TRACKS; t++) {
        const proj_track_t *tr = &q->track[t];
        int i;

        snprintf(msg, sizeof msg, "%s: track %d indexes in range", what, t);
        CHECK(tr->active < PROJ_PATTERNS &&
              tr->engine < (uint8_t)engine_type_count() &&
              tr->type < (uint8_t)engine_type_count() &&
              tr->param_count <= PROJ_PARAMS, msg);
        for (i = 0; i < PROJ_PATTERNS; i++) {
            const proj_pattern_t *pat = &tr->pattern[i];

            snprintf(msg, sizeof msg, "%s: track %d pattern lengths", what, t);
            CHECK(pat->length >= PROJ_STEP_TICKS &&
                  pat->length <= 16u * PROJ_BAR_TICKS, msg);
        }
    }
}

static void test_load_sanitises_every_chunk(void)
{
    proj_project_t *p = proj_get();
    proj_project_t *q = malloc(sizeof *q);
    size_t cap = sizeof(proj_project_t) + 256u * 1024u;
    uint8_t *good = malloc(cap);
    uint8_t *bad = malloc(cap);
    uint8_t *all = malloc(cap);
    size_t n;
    int i;

    CHECK(q && good && bad && all, "chunk buffers");
    if (!q || !good || !bad || !all) {
        free(q); free(good); free(bad); free(all);
        return;
    }

    /* A project that uses every chunk, with the bad values a corrupt file
     * would carry. */
    memset(s_fake_bank, 0, sizeof s_fake_bank);
    s_fake_bank[0][0].used = 1;
    s_fake_bank[0][0].engine = 200;          /* past the engine table */
    s_fake_bank[0][0].count = 60000;         /* past v[ENGINE_MAX_PARAMS] */
    s_fake_bank[0][0].v[0] = 0.0f / 0.0f;    /* NaN */
    strcpy(s_fake_bank[0][0].name, "CORRUPT");
    s_fake_bank[0][1].used = 1;
    s_fake_bank[0][1].engine = ENGINE_ID_COUNT;  /* one past the table */
    s_fake_bank[0][1].count = 2;
    s_fake_bank[0][1].v[0] = 0.5f;
    strcpy(s_fake_bank[0][1].name, "PAST_END");
    s_fake_midi_len = 4;
    for (i = 0; i < 4; i++) s_fake_midi[i] = (uint8_t)i;
    s_fake_fx[0] = 0.0f / 0.0f;              /* NaN master FX value */
    s_fake_fx[1] = 1.0f;
    s_fake_fx[2] = 2.0f;
    s_fake_fx[3] = 3.0f;
    s_fake_trkfx[0] = 0.0f / 0.0f;           /* NaN track FX value */
    s_fake_ui_len = 8;
    s_fake_ui_rc = 0;
    proj_set_preset_io(fake_preset_get, fake_preset_set, NULL);
    proj_set_midi_io(fake_midi_get, fake_midi_set, NULL);
    proj_set_fx_io(fake_fx_get, fake_fx_set, NULL);
    proj_set_trkfx_io(fake_trkfx_get, fake_trkfx_set, NULL);
    proj_set_ui_io(fake_ui_get, fake_ui_set, NULL);

    proj_init(p);
    p->tempo = 128.0f;
    p->track[1].engine = ENGINE_ID_COUNT;    /* one past the table */
    p->track[1].type = ENGINE_ID_COUNT;
    p->track[0].pattern[0].used = 1;
    put_step(&p->track[0].pattern[0], 0, 60);
    n = proj_save(p, good, cap);
    CHECK(n > 0, "the every-chunk project saves");
    memcpy(bad, good, n);

    /* Load it as saved: the writer wrote the bad values, the loader must
     * make them safe. */
    /* Sentinels: a rejected FX blob must leave the live bank untouched. */
    s_fake_fx[0] = -1.0f;
    s_fake_trkfx[0] = -1.0f;
    memset(q, 0, sizeof *q);
    CHECK(proj_load(q, bad, n) == 2, "the every-chunk project loads");
    check_loaded_project_is_sane(q, "saved-bad");
    CHECK(s_fake_bank[0][0].engine < (uint8_t)engine_type_count() &&
          s_fake_bank[0][0].count <= ENGINE_MAX_PARAMS &&
          isfinite(s_fake_bank[0][0].v[0]),
          "P2PS: engine, count and values are sanitised");
    CHECK(q->track[1].engine == 0 && q->track[1].type == 0,
          "P2TR: an engine id past the table loads as wavetable");
    CHECK(s_fake_bank[0][1].engine == 0,
          "P2PS: a preset engine id past the table loads as wavetable");
    CHECK(s_fake_fx[0] == -1.0f, "P2FX: a NaN blob is not applied");
    CHECK(s_fake_trkfx[0] == -1.0f, "P2TX: a NaN blob is not applied");

    /* Structural corruption: set every payload byte of one chunk to 0xFF
     * and load again.  The loader must either reject the file cleanly or
     * sanitise it; it must never crash or keep an index/divisor. */
    {
        static const struct {
            uint32_t id;
            const char *name;
        } chunks[] = {
            { T_P2HD, "P2HD" }, { T_P2TR, "P2TR" }, { T_P2PT, "P2PT" },
            { T_P2PI, "P2PI" }, { T_P2PS, "P2PS" }, { T_P2MI, "P2MI" },
            { T_P2FX, "P2FX" }, { T_P2TX, "P2TX" },
            { T_P2UI, "P2UI" },
        };

        for (i = 0; i < (int)(sizeof chunks / sizeof chunks[0]); i++) {
            char what[48];
            int r;

            memcpy(bad, good, n);
            snprintf(what, sizeof what, "0xFF %s", chunks[i].name);
            CHECK(corrupt_chunks(bad, n, chunks[i].id) > 0, what);
            memset(q, 0, sizeof *q);
            r = proj_load(q, bad, n);
            if (r == 2) {
                check_loaded_project_is_sane(q, what);
                {
                    static play_t pl;

                    play_init(&pl, q);
                    play_set_running(&pl, 1);
                    play_advance(&pl, 0u);
                    play_advance(&pl, PROJ_BAR_TICKS);
                    CHECK(1, "the corrupt file plays");
                }
            } else {
                CHECK(r <= 0, "a corrupt header is rejected cleanly");
            }
        }
    }

    proj_set_preset_io(NULL, NULL, NULL);
    proj_set_midi_io(NULL, NULL, NULL);
    proj_set_fx_io(NULL, NULL, NULL);
    proj_set_trkfx_io(NULL, NULL, NULL);
    proj_set_ui_io(NULL, NULL, NULL);
    free(q);
    free(good);
    free(bad);
    free(all);
}


static void test_engn_polyphony_roundtrip(void)
{
    static engine_t e1, e2;
    engine_config_t cfg;
    seq_persist_writer_t w;
    seq_persist_reader_t r;
    static uint8_t buf[256 * 1024];
    const uint8_t *data;
    size_t size, n;
    uint32_t id;
    int found = 0;

    engine_config_defaults(&cfg);
    cfg.max_voices = 32;
    cfg.voice_budget = ENGINE_BUDGET_UNLIMITED;
    cfg.track_type[0] = (uint8_t)engine_type_find("wavetable");
    cfg.track_polyphony[0] = 12;
    CHECK(engine_init(&e1, &cfg) == 0, "ENGN poly init");
    seq_persist_writer_init(&w, buf, sizeof buf);
    CHECK(engine_persist_add_engn(&w, &e1) == 0, "ENGN chunk write");
    n = seq_persist_finish(&w);
    CHECK(n > 0, "ENGN file size");
    CHECK(seq_persist_open(&r, buf, n) == 0, "ENGN file opens");
    while (seq_persist_next(&r, &id, &data, &size) > 0) {
        if (id == SEQ_CHUNK_ENGN) {
            engine_config_defaults(&cfg);
            cfg.max_voices = 32;
            cfg.voice_budget = ENGINE_BUDGET_UNLIMITED;
            CHECK(engine_init(&e2, &cfg) == 0, "ENGN load engine init");
            CHECK(engine_persist_read_engn(&e2, data, size) == 0,
                  "ENGN chunk reads");
            CHECK(e2.tracks[0].polyphony == 12,
                  "stored polyphony survives save/load");
            engine_set_polyphony(&e2, 0, 1);
            CHECK(e2.tracks[0].polyphony == 1, "MONO caps the track");
            CHECK(engine_polyphony_base(&e2, 0) == 12,
                  "MONO keeps the stored base polyphony");
            /* Saving while mono must still write the base, not 1. */
            seq_persist_writer_init(&w, buf, sizeof buf);
            CHECK(engine_persist_add_engn(&w, &e2) == 0,
                  "mono ENGN chunk write");
            n = seq_persist_finish(&w);
            CHECK(seq_persist_open(&r, buf, n) == 0, "mono ENGN opens");
            while (seq_persist_next(&r, &id, &data, &size) > 0) {
                if (id == SEQ_CHUNK_ENGN) {
                    static engine_t e3;
                    engine_config_t c3;

                    engine_config_defaults(&c3);
                    c3.max_voices = 32;
                    c3.voice_budget = ENGINE_BUDGET_UNLIMITED;
                    CHECK(engine_init(&e3, &c3) == 0, "mono load engine");
                    CHECK(engine_persist_read_engn(&e3, data, size) == 0,
                          "mono ENGN reads");
                    engine_set_polyphony(&e3, 0, 1);
                    engine_set_polyphony(&e3, 0,
                                         engine_polyphony_base(&e3, 0));
                    CHECK(e3.tracks[0].polyphony == 12,
                          "mono save/load keeps 12 for POLY");
                    break;
                }
            }
            found = 1;
            break;
        }
    }
    CHECK(found, "ENGN chunk found");
}

static size_t rebuild_version(const uint8_t *src, size_t len, uint16_t ver,
                              uint8_t *dst, size_t cap)
{
    seq_persist_reader_t r;
    seq_persist_writer_t w;
    const uint8_t *data;
    size_t size;
    uint32_t id;

    if (seq_persist_open(&r, src, len) != 0) return 0;
    seq_persist_writer_init(&w, dst, cap);
    while (seq_persist_next(&r, &id, &data, &size) > 0) {
        if (id == 0x44483250u && size >= 2) {
            uint8_t h[64];

            if (size > sizeof h) return 0;
            memcpy(h, data, size);
            h[0] = (uint8_t)(ver & 0xFFu);
            h[1] = (uint8_t)(ver >> 8);
            if (seq_persist_chunk(&w, id, h, size) != 0) return 0;
        } else if (seq_persist_chunk(&w, id, data, size) != 0) {
            return 0;
        }
    }
    return seq_persist_finish(&w);
}

static void test_load_errors(void)
{
    proj_project_t *p = proj_get();
    static uint8_t buf[512 * 1024];
    size_t n;

    proj_init(p);
    n = proj_save(p, buf, sizeof buf);
    CHECK(n > 0, "error test save");
    CHECK(strcmp(proj_last_error(), "ok") == 0, "ok load error state");
    CHECK(proj_load(p, buf, 4) == -1, "truncated project rejected");
    CHECK(strcmp(proj_last_error(), "not a project") == 0,
          "truncated project message");

    /* Build valid containers with a newer/older P2HD version. */
    {
        static uint8_t newer[512 * 1024];
        static uint8_t older[512 * 1024];
        size_t nn = rebuild_version(buf, n, 99, newer, sizeof newer);
        size_t no = rebuild_version(buf, n, 1, older, sizeof older);

        CHECK(nn > 0 && no > 0, "rebuilt version buffers");
        CHECK(proj_load(p, newer, nn) == -1, "newer project rejected");
        CHECK(strcmp(proj_last_error(), "newer project version") == 0,
              "newer project message");
        CHECK(proj_load(p, older, no) == -1, "older project rejected");
        CHECK(strcmp(proj_last_error(), "older project version") == 0,
              "older project message");
    }

    /* A container with no project header is rejected and says so. */
    {
        seq_persist_writer_t w;
        static uint8_t bare[1024];
        size_t vn;

        seq_persist_writer_init(&w, bare, sizeof bare);
        vn = seq_persist_finish(&w);
        proj_init(p);
        CHECK(proj_load(p, bare, vn) == -1, "a headerless file is rejected");
        CHECK(strcmp(proj_last_error(), "no project header") == 0,
              "headerless file message");
    }
}


/* --------------------------------------------------------- join chunks --- */
/* One full project file carrying a MOD pin set (MODS), a generator track
 * with its SEED/OCT RANGE (P2UG v2) and session clips: save and load them all
 * together and prove each survives. */
static void test_join_chunks(void)
{
    static ses_t ses;
    proj_project_t *p = proj_get();
    size_t cap = sizeof(proj_project_t) + 262144u;
    void *buf = malloc(cap);
    mod_pin_t pins[MOD_PINS_PER_TRACK];
    const seq_lane_step_t *cell;
    size_t n;
    int r;

    CHECK(buf != NULL, "join: round-trip buffer");
    if (!buf) return;

    proj_init(p);
    ses_init(&ses);
    ses_bank_defaults(&ses.bank[0], "A", 120.0f);
    proj_set_session(&ses);
    mod_init(44100.0f, 1u);
    CHECK(mod_pin_set(0, 0, MOD_SRC_L1, (int)MOD_DEST_VOLUME, 44) >= 0 &&
          mod_pin_set(3, 1, MOD_SRC_E1, (int)MOD_DEST_PAN, -55) >= 0,
          "join: two MOD pins");
    p->track[0].ugen.source = 7;
    p->track[0].ugen.scale = SEQ_UGEN_SCALE_CHROMATIC;
    p->track[0].ugen.oct_range = 3;
    p->track[0].ugen.seed = 777;
    {
        proj_pattern_t *pat = proj_pattern(p, 0, (int)p->track[0].active);

        pat->lanes.steps = 16;
        pat->lanes.zoom = SEQ_LANE_ZOOM_16;
        CHECK(seq_ugen_fill(p, 0, (int)p->track[0].active) >= 0,
              "join: GEN track stamped");
    }
    CHECK(ses_clip_resize(&ses.bank[0], ses_clip_index(0, 0), 32,
                          SEQ_LANE_ZOOM_16) == 0, "join: clip created");
    ses.bank[0].clip[ses_clip_index(0, 0)].end_mode = SES_CLIP_STOP;
    cell = ses_clip_cell_const(&ses.bank[0], ses_clip_index(0, 0), 2, 9);
    if (cell) {
        seq_lane_step_t *w = ses_clip_cell(&ses.bank[0],
                                           ses_clip_index(0, 0), 2, 9);

        w->flags |= SEQ_LANE_FLAG_ON;
        w->note = 64;
        w->velocity = 100;
    }
    ses.bank[0].live_dirty = 1u;

    n = project_file_save(NULL, p, buf, cap);
    CHECK(n > 0, "join: the full project saves");
    proj_set_session(NULL);

    proj_init(p);
    ses_init(&ses);
    proj_set_session(&ses);
    mod_init(44100.0f, 2u);                 /* the load must restore the pins */
    r = project_file_load(NULL, p, buf, n);
    CHECK(r == 2, "join: the full project loads");

    CHECK(mod_pins_copy(0, pins) == 0 && mod_pin_used(&pins[0]) &&
          pins[0].src == MOD_SRC_L1 && pins[0].depth == 44,
          "join: MOD pins load from MODS");
    CHECK(mod_pins_copy(3, pins) == 0 && mod_pin_used(&pins[1]) &&
          pins[1].depth == -55, "join: the second track's pins load too");
    CHECK(p->track[0].ugen.seed == 777 &&
          p->track[0].ugen.oct_range == 3 &&
          p->track[0].ugen.scale == SEQ_UGEN_SCALE_CHROMATIC &&
          p->track[0].ugen.source == 7,
          "join: the GEN SEED/OCT RANGE/scale load (P2UG v3)");
    CHECK(ses.bank[0].clip[ses_clip_index(0, 0)].used &&
          ses.bank[0].clip[ses_clip_index(0, 0)].steps == 32u &&
          ses.bank[0].clip[ses_clip_index(0, 0)].end_mode == SES_CLIP_STOP,
          "join: the session clip loads");
    cell = ses_clip_cell_const(&ses.bank[0], ses_clip_index(0, 0), 2, 9);
    CHECK(cell && (cell->flags & SEQ_LANE_FLAG_ON) && cell->note == 64 &&
          cell->velocity == 100, "join: the clip cell loads");
    CHECK(ses.bank[0].live_dirty == 1u, "join: the live flag loads");
    proj_set_session(NULL);
    free(buf);
}

static void test_legacy_pattern_import(void)
{
    static ses_t session;
    static uint8_t file[1024 * 1024];
    proj_project_t *p = proj_get();
    const seq_lane_step_t *cell;
    size_t bytes;

    proj_set_session(NULL);
    proj_init(p);
    put_step(&p->track[0].pattern[0], 0, 65);
    bytes = project_file_save(NULL, p, file, sizeof file);
    CHECK(bytes > 0, "legacy pattern: saved without session chunks");
    if (!bytes) return;

    proj_init(p);
    ses_init(&session);
    proj_set_session(&session); /* boot attaches an empty default clip */
    CHECK(project_file_load(NULL, p, file, bytes) == 2,
          "legacy pattern: project loads");
    cell = ses_clip_cell_const(ses_active(&session), ses_clip_index(0, 0),
                               0, 0);
    CHECK(cell && (cell->flags & SEQ_LANE_FLAG_ON) && cell->note == 65,
          "legacy pattern: active clip imports saved note");
    proj_set_session(NULL);
}

int main(void)
{
    test_model();
    test_save_load();
    test_scale_header_roundtrip();
    test_drum_params_roundtrip();
    test_load_sanitises();
    test_load_sanitises_every_chunk();
    test_background_load();
    test_setlist_swap_undo();
    test_playback();
    test_automation();
    test_autom_bypass();
    test_voice_locks();
    test_fx_chunk();
    test_trkfx_chunk();
    test_ui_chunk();
    test_presets_midi();
    test_engn_polyphony_roundtrip();
    test_load_errors();
    test_join_chunks();
    test_legacy_pattern_import();

    printf("project model: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
