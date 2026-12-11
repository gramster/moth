/* Live clip binding: the playing clip of each track is the storage the lane
 * player reads.
 *
 * The lane player (apps/composer/control/step_play.c) and the STEP page address the
 * project pattern block `proj->track[t].pattern[track.active].lanes`.  This
 * module turns exactly that block into a *mirror* of the track's live clip:
 *
 *   - seq/lane.c's source hook resolves every cell read/write of a mirror
 *     pattern to the clip's page pool (model/session.h), so the existing
 *     player -- 8 lanes, playhead modes, glide, ratchet, vibrato, actions --
 *     plays the clip with no copy and no second sequencer.
 *   - the mirror's N/zoom/playhead/seed and `length` are written here.  A
 *     LOOP clip's N is its own step count, so the player wraps modulo the
 *     clip length; a STOP clip's N is the pattern cycle, with no cells past
 *     the clip, so it rests until the pattern boundary.  A changed value
 *     bumps a bind generation in the seed, which makes the player release its
 *     sounding voices and rebind (no stuck notes at a swap).
 *   - STEP edits therefore land in the clip: the app writes through
 *     seq_lane_cell(), which the hook resolves to the clip.  STEPS/ZOOM/
 *     PLAYHEAD/SEED edits are adopted back into the clip here.
 *   - per-clip automation lanes are mirrored into the pattern's lane[0..1]
 *     (the automation window and autom_eval_project already read them) and
 *     pattern edits are adopted back through proj_autom_rev.
 *   - an optional patch snapshot is applied at the boundary through two
 *     engine-parameter automation lanes (lane[2..3]); no allocation.
 *
 * A fresh project gets C001 auto-created and live on every track (and P001 in
 * slot S001, INF repeats), so the sequencer starts exactly like before and
 * every STEP edit goes into C001.  A project loaded without session data
 * imports each track's active pattern into C001, so old projects keep
 * sounding and become editable as clips.
 *
 * Control context only.  No allocation, no I/O.
 */

#include "model/session.h"

#include <stdatomic.h>
#include <string.h>

#include "model/boundary.h"
#include "model/project.h"
#include "seq/lane.h"

#include <stddef.h>

/* The cell source registered with seq/lane.c.  A mirror pattern is one of
 * the 16 project pattern blocks this engine drives. */
static const seq_lane_step_t *live_source(void *user, const seq_lane_pattern_t *p,
                                          int lane, int step, int *handled)
{
    ses_t *s = user;
    ses_bank_t *b;
    int t;

    if (!s || !handled) return NULL;
    for (t = 0; t < SES_TRACKS; t++) {
        const ses_live_track_t *lt = &s->live.tr[t];

        if (!lt->mirror || lt->mirror != p) continue;
        *handled = 1;
        b = ses_active(s);
        if (lt->clip < 0 && !s->tr.running) {
            /* Stopped and unbound: the cells are the clip PLAY will launch
             * (the live combination), so STEP edits made before the first
             * PLAY land in it.  Answering NULL here dropped every such edit
             * (BUG_HUNT 43). */
            int live = ses_clip_index(t, b->live[t]);

            /* b->live[] holds a column; reading it as a clip index sent
             * every track's edits into T1's clips (BUG_HUNT 59). */
            if (live < 0 || live >= SES_CLIPS || !b->clip[live].used)
                return NULL;
            return ses_clip_cell_const(b, live, lane, step);
        }
        if (lt->clip < 0 || lt->clip >= SES_CLIPS) return NULL;
        if (!b->clip[lt->clip].used) return NULL;
        return ses_clip_cell_const(b, lt->clip, lane, step);
    }
    *handled = 0;
    return NULL;
}

static int clamp_i(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* The mirror points at the pattern's lane block; the rest of the live shape
 * (length, lane[]) lives in the enclosing proj_pattern_t. */
static proj_pattern_t *pat_of(seq_lane_pattern_t *lanes)
{
    return (proj_pattern_t *)(void *)((uint8_t *)lanes -
                                      offsetof(proj_pattern_t, lanes));
}

static int active_pattern(const proj_project_t *p, int track)
{
    int a = p->track[track].active;

    if (a < 0 || a >= PROJ_PATTERNS) a = 0;
    return a;
}

static proj_pattern_t *mirror_of(proj_project_t *p, int track)
{
    return &p->track[track].pattern[active_pattern(p, track)];
}

static int stopped_live_clip(const ses_t *s, const ses_bank_t *b, int t);

/* ---------------------------------------------------------------- setup --- */

/* Copy one project pattern's lane grid into the track's C001. */
static void import_pattern(ses_bank_t *b, proj_project_t *p, int t)
{
    proj_pattern_t *pat = mirror_of(p, t);
    int idx = ses_clip_index(t, 0);
    int steps = clamp_i((int)pat->lanes.steps, 1, SES_MAX_STEPS);
    int zoom = pat->lanes.zoom < SEQ_LANE_ZOOM_COUNT ? pat->lanes.zoom
                                                     : SEQ_LANE_ZOOM_16;
    int lane, step;

    if (b->clip[idx].used) return;
    if (ses_clip_resize(b, idx, steps, zoom) != SES_OK) return;
    b->clip[idx].seed = pat->lanes.seed;
    b->clip[idx].playhead = pat->lanes.playhead < SEQ_PH_COUNT
                            ? pat->lanes.playhead : SEQ_PH_FWD;
    for (lane = 0; lane < SEQ_LANE_COUNT; lane++) {
        for (step = 0; step < steps; step++) {
            const seq_lane_step_t *src = seq_lane_cell_const(&pat->lanes, lane,
                                                             step);
            seq_lane_step_t *dst = ses_clip_cell(b, idx, lane, step);

            if (src && dst) *dst = *src;
        }
    }
}

/* A bank that has never been initialised gets C001 on every track and P001
 * in S001 (INF), so a fresh project plays and STEP edits go into a clip. */
static void init_bank(ses_t *s)
{
    ses_bank_t *b = ses_active(s);
    proj_project_t *p = s->live.p;
    int t;

    /* A project saved before session chunks existed leaves both banks clear
     * in ses_file_load_begin(). Give its active bank a valid default before
     * importing the project's pattern into C001. */
    if (!b->valid) {
        ses_bank_defaults(b, s->active_deck ? "SONG B" : "SONG A",
                          p ? p->tempo : 120.0f);
    }
    if (b->defaults) return;
    for (t = 0; t < SES_TRACKS; t++) {
        if (!b->clip[ses_clip_index(t, 0)].used) import_pattern(b, p, t);
        b->pat[0].clip[t] = (int16_t)(b->clip[ses_clip_index(t, 0)].used
                                      ? 0 : SES_NONE);
        b->live[t] = b->pat[0].clip[t];
    }
    b->pat[0].used = 1u;
    b->pat[0].len_mode = SES_LEN_LONGEST;
    b->pat[0].anchor_trk = 0u;
    if (b->slot[0].pat < 0) {
        b->slot[0].pat = 0;
        b->slot[0].reps = SES_REPS_INF;
    }
    b->live_dirty = 0u;
    b->defaults = 1u;
}

void ses_attach_project(ses_t *s, proj_project_t *p)
{
    ses_live_t *l;

    if (!s) return;
    l = &s->live;
    /* Never let a stale registration redirect the import itself. */
    seq_lane_set_source(NULL, NULL);
    memset(l, 0, sizeof *l);
    l->p = p;
    l->attached = (p != NULL && p->lane_pool_magic == PROJ_LANE_POOL_MAGIC)
                  ? 1u : 0u;
    if (!l->attached) return;
    init_bank(s);
    seq_lane_set_source(live_source, s);
    ses_live_sync(s);
}

void ses_live_adopt_shape(ses_t *s, int track)
{
    ses_bank_t *b;
    ses_live_track_t *lt;
    proj_pattern_t *m;
    int live, steps, zoom;

    if (!s || track < 0 || track >= SES_TRACKS) return;
    if (!s->live.attached || !s->live.p) return;
    b = ses_active(s);
    lt = &s->live.tr[track];
    m = pat_of(lt->mirror);
    if (!m) return;
    live = lt->clip >= 0 ? lt->clip : stopped_live_clip(s, b, track);
    if (live < 0 || live >= SES_CLIPS || !b->clip[live].used) return;
    steps = clamp_i((int)m->lanes.steps, 1, SES_MAX_STEPS);
    zoom = m->lanes.zoom < SEQ_LANE_ZOOM_COUNT ? m->lanes.zoom
                                               : SEQ_LANE_ZOOM_16;
    if (ses_clip_resize(b, live, steps, zoom) != SES_OK) return;
    b->clip[live].seed = m->lanes.seed;
    if (m->lanes.playhead < SEQ_PH_COUNT)
        b->clip[live].playhead = m->lanes.playhead;
    lt->shape1 = (uint16_t)(live + 1);
    lt->steps = (uint16_t)steps;
    lt->zoom = (uint8_t)zoom;
    b->rev++;
}

const seq_lane_pattern_t *ses_live_mirror(const ses_t *s, int track)
{
    if (!s || track < 0 || track >= SES_TRACKS) return NULL;
    return s->live.tr[track].mirror;
}

/* ------------------------------------------------------------ automation --- */

static void mirror_autom(ses_t *s, int t, proj_pattern_t *m)
{
    const ses_bank_t *b = ses_active_const(s);
    const ses_live_track_t *lt = &s->live.tr[t];
    const ses_auto_t *a = lt->clip >= 0
                          ? ses_clip_auto_const(b, lt->clip) : NULL;
    const ses_patch_t *patch = lt->clip >= 0
                               ? ses_clip_patch(b, lt->clip) : NULL;
    int n = 0, i, k;

    atomic_fetch_or_explicit(&proj_autom_busy_mask, 1u << (unsigned)t,
                             memory_order_release);
    memset(m->lane, 0, sizeof m->lane);
    m->lane_mask = 0u;
    for (i = 0; i < SES_AUTO_LANES; i++) {
        const ses_auto_lane_t *src;

        if (!a || !(a->mask & (1u << i))) continue;
        src = &a->lane[i];
        if (!src->used) continue;
        {
            proj_lane_t *dst = &m->lane[n];
            int count = src->count;

            if (count > PROJ_LANE_EVENTS) count = PROJ_LANE_EVENTS;
            dst->used = 1u;
            dst->kind = src->kind;
            dst->res = src->res;
            dst->addr = src->addr;
            dst->count = (uint16_t)count;
            dst->has_default = 1u;
            dst->def = src->def;
            for (k = 0; k < count; k++) {
                dst->ev[k].tick = src->ev[k].tick;
                dst->ev[k].value = src->ev[k].value;
            }
            m->lane_mask |= (uint16_t)(1u << n);
            n++;
        }
    }
    /* Patch snapshot: the first two parameters ride engine automation lanes,
     * so the app's automation emitter applies them at the boundary with no
     * audio-thread allocation.  Values are normalised 0..1. */
    if (patch && patch->used && patch->count > 0) {
        int applied = patch->count;

        if (applied > 2) applied = 2;
        for (i = 0; i < applied && n < PROJ_LANES; i++) {
            proj_lane_t *dst = &m->lane[n];

            dst->used = 1u;
            dst->kind = PROJ_DEST_ENGINE;
            dst->addr = (uint16_t)i;
            dst->count = 1u;
            dst->has_default = 1u;
            {
                float v = patch->v[i];

                if (!(v >= 0.0f)) v = 0.0f;
                if (v > 1.0f) v = 1.0f;
                dst->def = v;
            }
            dst->ev[0].tick = 0u;
            dst->ev[0].value = dst->def;
            m->lane_mask |= (uint16_t)(1u << n);
            n++;
        }
    }
    proj_autom_rev++;
    atomic_fetch_and_explicit(&proj_autom_busy_mask, ~(1u << (unsigned)t),
                              memory_order_release);
}

/* Adopt the pattern's automation edits (the AUTOM page bumps proj_autom_rev)
 * back into the clip. */
static void adopt_autom(ses_t *s)
{
    ses_bank_t *b = ses_active(s);
    int t;

    for (t = 0; t < SES_TRACKS; t++) {
        ses_live_track_t *lt = &s->live.tr[t];
        proj_pattern_t *m;
        ses_auto_t *a;
        int i, k;

        if (lt->clip < 0 || !lt->mirror) continue;
        m = pat_of(lt->mirror);
        a = ses_clip_auto(b, lt->clip);
        if (!a) continue;
        for (i = 0; i < SES_AUTO_LANES; i++) {
            const proj_lane_t *src = &m->lane[i];
            ses_auto_lane_t *dst = &a->lane[i];
            int count;

            if (!src->used) {
                a->mask &= (uint8_t)~(1u << i);
                dst->used = 0u;
                continue;
            }
            dst->used = 1u;
            dst->kind = src->kind;
            dst->res = src->res;
            dst->addr = src->addr;
            dst->def = src->has_default ? src->def : 0.0f;
            count = clamp_i((int)src->count, 0, SES_AUTO_EVENTS);
            dst->count = (uint16_t)count;
            for (k = 0; k < count; k++) {
                dst->ev[k].tick = src->ev[k].tick;
                dst->ev[k].value = src->ev[k].value;
            }
            a->mask |= (uint8_t)(1u << i);
        }
    }
}

/* -------------------------------------------------------------- fields --- */

/* Adopt STEPS/ZOOM/PLAYHEAD/SEED edits the app made on the mirror pattern
 * into clip `clip` (the bound clip, or a stopped track's live clip).  A
 * change rebinds the player only when `rebind` is set: a stopped, unbound
 * track has nothing playing to release. */
static void adopt_fields(ses_t *s, int t, int clip, int rebind)
{
    ses_bank_t *b = ses_active(s);
    ses_live_track_t *lt = &s->live.tr[t];
    proj_pattern_t *m = pat_of(lt->mirror);
    ses_clip_t *c;
    int steps, zoom, ph, changed = 0;

    if (clip < 0 || clip >= SES_CLIPS) return;
    c = &b->clip[clip];
    if (!m || !c->used) return;
    steps = clamp_i((int)m->lanes.steps, 1, SES_MAX_STEPS);
    zoom = m->lanes.zoom < SEQ_LANE_ZOOM_COUNT ? m->lanes.zoom : c->zoom;
    ph = m->lanes.playhead < SEQ_PH_COUNT ? m->lanes.playhead : c->playhead;
    if (steps != (int)lt->steps || zoom != (int)lt->zoom) {
        int grew = steps > (int)c->steps;

        if (ses_clip_resize(b, clip, steps, zoom) == SES_OK) {
            changed = 1;
            /* A generator filled the new steps before the clip had them
             * (the cells resolve to the clip): the UI fills again.  Not
             * here: this runs in the control interrupt. */
            if (grew && s->live.p && s->live.p->track[t].ugen.source != 0u)
                atomic_store_explicit(&lt->refill, 1u, memory_order_release);
        }
    }
    if (ph != (int)c->playhead) {
        c->playhead = (uint8_t)ph;
        changed = 1;
    }
    if (m->lanes.seed != lt->seed) {
        /* A seed edit by the app: adopt it and rebind on the write. */
        c->seed = m->lanes.seed;
        changed = 1;
    }
    if (changed && rebind) lt->bind = 1u;
}

/* While the transport is stopped an unbound track's cells are the clip PLAY
 * will launch (live_source, BUG_HUNT 43); its mirror shows that clip's shape
 * too.  -1 when the track has no such clip. */
static int stopped_live_clip(const ses_t *s, const ses_bank_t *b, int t)
{
    int live;

    if (s->tr.running) return -1;
    live = ses_clip_index(t, b->live[t]);   /* b->live[] is a column */
    if (live < 0 || live >= SES_CLIPS || !b->clip[live].used) return -1;
    return live;
}

void ses_live_request_refill(ses_t *s, int track)
{
    if (!s || track < 0 || track >= SES_TRACKS) return;
    atomic_store_explicit(&s->live.tr[track].refill, 1u, memory_order_release);
}

int ses_live_take_refill(ses_t *s, int track)
{
    if (!s || track < 0 || track >= SES_TRACKS) return 0;
    return atomic_exchange_explicit(&s->live.tr[track].refill, 0u,
                                    memory_order_acq_rel) != 0u;
}

/* Write the clip's playback shape into the mirror pattern. */
static void write_fields(ses_t *s, int t, ses_clip_t *c)
{
    ses_live_track_t *lt = &s->live.tr[t];
    proj_pattern_t *m = pat_of(lt->mirror);
    uint32_t zoom_ticks, length;
    uint16_t steps;
    uint8_t zoom, ph;

    if (!m) return;
    zoom = c ? (c->zoom < SEQ_LANE_ZOOM_COUNT ? c->zoom : SEQ_LANE_ZOOM_16)
             : SEQ_LANE_ZOOM_16;
    zoom_ticks = seq_lane_zoom_ticks(zoom);
    ph = c ? (c->playhead < SEQ_PH_COUNT ? c->playhead : SEQ_PH_FWD)
           : SEQ_PH_FWD;
    if (c && c->end_mode == SES_CLIP_STOP) {
        uint32_t pticks = s->tr.pat_len ? s->tr.pat_len : SES_BAR_TICKS;
        uint32_t psteps = (pticks + zoom_ticks - 1u) / zoom_ticks;

        steps = (uint16_t)clamp_i((int)(psteps > c->steps ? psteps
                                                         : c->steps),
                                  1, SES_MAX_STEPS);
    } else {
        steps = c ? c->steps : 1u;
    }
    length = c ? (uint32_t)steps * zoom_ticks
               : (s->tr.pat_len ? s->tr.pat_len : SES_BAR_TICKS);
    {
        uint16_t seed = c ? c->seed : 1u;

        if (!lt->bind &&
            m->lanes.steps == steps &&
            m->lanes.zoom == zoom &&
            m->lanes.playhead == ph &&
            m->lanes.seed == seed &&
            m->length == length &&
            m->used == 1u &&
            lt->steps == steps &&
            lt->zoom == zoom &&
            lt->playhead == ph &&
            lt->seed == seed &&
            lt->length == length)
            return;

        m->lanes.steps = steps;
        m->lanes.zoom = zoom;
        m->lanes.playhead = ph;
        m->lanes.seed = seed;
        m->length = length;
        m->used = 1u;
        lt->steps = steps;
        lt->zoom = zoom;
        lt->playhead = ph;
        lt->seed = seed;
        lt->length = length;
        lt->bind = 0u;
    }
}

/* Force the lane player to rebind: it compares the pattern pointer, so the
 * mirror moves to the other of the two scratch pattern slots.  Both slots'
 * cells resolve to the same clip; the new one is prepared here. */
static void switch_mirror(ses_t *s, int t)
{
    ses_live_track_t *lt = &s->live.tr[t];
    proj_project_t *p = s->live.p;
    int cur = p->track[t].active;
    int next = (cur == 0) ? 1 : 0;

    if (next < 0 || next >= PROJ_PATTERNS) next = 0;
    p->track[t].active = (uint8_t)next;
    /* The automation window must follow the pattern; publish it before the
     * revision the audio waits on. */
    atomic_signal_fence(memory_order_release);
    proj_autom_rev++;
    lt->mirror = &p->track[t].pattern[next].lanes;
    lt->bind = 0u;
    /* The old slot keeps no project pages; the new slot's inline page is
     * bypassed by the source, so its grant is released. */
    seq_lane_pattern_release(&p->track[t].pattern[next].lanes);
    p->track[t].pattern[next].lanes.pages = 1u;
    p->track[t].pattern[next].lanes.page_base = -1;
    p->track[t].pattern[next].lanes.grant = 0u;
}

/* Switch a track to `want` (-1 = no clip). */
static void bind_clip(ses_t *s, int t, int want, ses_clip_t *c)
{
    ses_live_track_t *lt = &s->live.tr[t];
    proj_pattern_t *m = pat_of(lt->mirror);

    lt->clip = want;
    lt->bind = 1u;
    lt->autom_dirty = 1u;
    if (m && c) {
        /* Seed the shape from the clip before the first write. */
        lt->steps = c->steps;
        lt->zoom = c->zoom;
        lt->playhead = c->playhead;
        lt->seed = c->seed;
    }
}

void ses_live_sync(ses_t *s)
{
    ses_live_t *l;
    proj_project_t *p;
    ses_bank_t *b;
    uint32_t rev;
    int t;

    if (!s) return;
    l = &s->live;
    p = l->p;
    if (!l->attached || !p) return;
    b = ses_active(s);
    rev = proj_autom_rev;
    if (l->autom_rev_seen != rev) {
        int i;

        adopt_autom(s);
        for (i = 0; i < SES_TRACKS; i++)
            if (l->tr[i].clip >= 0) l->tr[i].autom_dirty = 1u;
    }
    for (t = 0; t < SES_TRACKS; t++) {
        ses_live_track_t *lt = &l->tr[t];
        proj_pattern_t *m = mirror_of(p, t);
        int want = s->tr.playing[t];
        ses_clip_t *c = NULL;

        if (want < 0 || want >= SES_CLIPS || !b->clip[want].used ||
            b->clip[want].first_page == 0xFFFFu)
            want = -1;
        else
            c = &b->clip[want];
        if (lt->mirror != &m->lanes) {
            lt->mirror = &m->lanes;
            lt->clip = -2;          /* force a bind on the new block */
            lt->shape1 = 0u;
            lt->bind = 1u;
        }
        if (lt->clip == want && want >= 0) adopt_fields(s, t, want, 1);
        if (lt->clip != want && lt->clip >= 0 && lt->clip < SES_CLIPS)
            adopt_fields(s, t, lt->clip, 0);
        if (lt->clip != want && lt->clip < 0 && lt->shape1 > 0u)
            adopt_fields(s, t, (int)lt->shape1 - 1, 0);
        if (lt->clip != want) bind_clip(s, t, want, c);
        if (lt->bind) switch_mirror(s, t);
        if (want < 0) {
            /* Stopped and unbound: show the live clip's shape instead of a
             * one-step placeholder (a generator fills `lanes.steps` steps).
             * Edits are adopted only once this clip's shape was written,
             * so the placeholder never shrinks the clip. */
            int live = stopped_live_clip(s, b, t);

            if (live >= 0 && lt->shape1 == (uint16_t)(live + 1))
                adopt_fields(s, t, live, 0);
            c = live >= 0 ? &b->clip[live] : NULL;
            lt->shape1 = (uint16_t)(live + 1);
        } else {
            lt->shape1 = 0u;
        }
        write_fields(s, t, c);
        m = pat_of(lt->mirror);
        if (lt->autom_dirty) {
            mirror_autom(s, t, m);
            lt->autom_dirty = 0u;
        }
    }
    l->autom_rev_seen = proj_autom_rev;
}
