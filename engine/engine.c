#include "engine.h"
#include "engines/fm.h"
#include "rt/fastmath.h"

#include <math.h>
#include <string.h>
#if defined(__SSE__)
#include <xmmintrin.h>
#endif

#include "dsp.h"
#include "ram.h"
#ifdef ENGINE_PROFILE
#include "hal_cpu.h"
#endif


/* Fade time for a stolen or killed voice: 1.5 ms at any sample rate. */
#define VOICE_FADE_SECONDS 0.0015f
#define PARAM_SMOOTH       0.5f

_Static_assert(ENGINE_MAX_TRACKS <= 32,
               "used_mask assumes ENGINE_MAX_TRACKS <= 32");

static int track_ok(int track)
{
    return track >= 0 && track < ENGINE_MAX_TRACKS;
}

static int type_ok(int type)
{
    return type >= 0 && type < engine_type_count();
}

#if PLAY
ENGINE_INLINE int any_render_voice(const engine_t *e)
{
    return (e->active_mask[0] | e->active_mask[1] |
            e->active_mask[2] | e->active_mask[3]) != 0u;
}

static int any_track_dirty(const engine_t *e)
{
    for (int t = 0; t < ENGINE_MAX_TRACKS; t++)
        if (e->params_dirty[t] || e->gain_dirty[t]) return 1;
    return 0;
}
#endif

static uint16_t engine_voice_weight(const engine_t *e, int track);
static ENGINE_RAMFUNC_HI void voice_apply_locks(engine_t *e, engine_voice_t *v,
                                             const engine_lock_t *locks, int n);

static void voice_mask_set(engine_t *e, int i)
{
    e->active_mask[i >> 5] |= 1u << (i & 31);
}

static void voice_mask_clear(engine_t *e, int i)
{
    e->active_mask[i >> 5] &= ~(1u << (i & 31));
}

static float clamp_param(const engine_param_info_t *info, float value)
{
    return dsp_clampf(value, info->min, info->max);
}

static const float *track_params(const engine_t *e, int track);

static const engine_param_info_t *param_for(int type, int id)
{
    const engine_vtable_t *vt;
    int i;
    if (id < 0 || id >= ENGINE_MAX_PARAMS) return NULL;
    if (!type_ok(type)) return NULL;
    vt = engine_type(type);
    for (i = 0; i < (int)vt->param_count; i++) {
        if ((int)vt->param_info[i].id == id) return &vt->param_info[i];
    }
    return NULL;
}

const engine_param_info_t *engine_param_info(int type, int id)
{
    return param_for(type, id);
}

int engine_param_is_internal(const engine_param_info_t *pi)
{
    return pi && pi->unit && strcmp(pi->unit, "internal") == 0;
}

#ifdef ENGINE_PROFILE            /* board SOAK builds only: phase timing of an engine switch */
volatile uint32_t g_eng_prof[4];
#define PROF_NOW() hal_cpu_cycles()
#else
#define PROF_NOW() 0u
#endif
#define PROF_SET(i, t0) PROF_STORE(i, t0)
#ifdef ENGINE_PROFILE
#define PROF_STORE(i, t0) (g_eng_prof[i] = PROF_NOW() - (t0))
#else
#define PROF_STORE(i, t0) ((void)(t0))
#endif

static void track_set_type(engine_t *e, int track, int type)
{
    engine_track_t *t = &e->tracks[track];
    const engine_vtable_t *vt = engine_type(type);
    int i;

    memset(t->params, 0, sizeof t->params);
    memset(t->params_target, 0, sizeof t->params_target);
    memset(t->param_eps, 0, sizeof t->param_eps);
    t->param_dirty_mask = 0ull;
    t->param_discrete_mask = 0ull;
    t->type = (uint8_t)type;
    t->vt = vt;
    for (i = 0; i < (int)vt->param_count; i++) {
        const engine_param_info_t *info = &vt->param_info[i];
        float eps = (info->max - info->min) * 1.0e-5f;

        if (eps < 1.0e-6f) eps = 1.0e-6f;
        t->params[info->id] = info->def;
        t->params_target[info->id] = info->def;
        t->param_eps[info->id] = eps;
        if (info->kind == ENGINE_PARAM_DISCRETE)
            t->param_discrete_mask |= (1ull << (unsigned)info->id);
    }
    memset(t->params_eff, 0, sizeof t->params_eff);
    t->mod_volume = 0.0f;
    t->mod_pan = 0.0f;
    t->mod_on = 0;
    e->gain_dirty[track] = 1;
    t->param_epoch++;
    if (type == ENGINE_ID_FM)
        fm_bind_track_slot(t->params, t->params_target, track);
    if (vt->track_prepare) {
        uint32_t pt = PROF_NOW();

        vt->track_prepare(t->track_state, t->params, e->sample_rate);
        PROF_SET(2, pt);                    /* track_prepare of the new engine */
    }
}

void engine_config_defaults(engine_config_t *cfg)
{
    int t;
    if (!cfg) return;
    memset(cfg, 0, sizeof *cfg);
    cfg->max_voices = ENGINE_DEFAULT_SLOTS;
    cfg->voice_budget = ENGINE_VOICE_BUDGET_DEFAULT;
    cfg->sample_rate = 44100.0f;
    cfg->seed = 1u;
    for (t = 0; t < ENGINE_MAX_TRACKS; t++) {
        cfg->track_type[t] = 0;            /* wavetable (default)          */
        cfg->track_polyphony[t] = 8;
        cfg->track_volume[t] = 0.8f;
        cfg->track_pan[t] = 0.0f;
    }
}

static void engine_float_mode(void)
{
#if defined(__arm__)
    uint32_t f;
    __asm volatile("vmrs %0, fpscr" : "=r"(f));
    f |= (1u << 24) | (1u << 25);       /* FZ | DN */
    __asm volatile("vmsr fpscr, %0" :: "r"(f));
#elif defined(__SSE__)
    _mm_setcsr(_mm_getcsr() | 0x8040u); /* FTZ | DAZ */
#endif
}

int engine_init(engine_t *e, const engine_config_t *cfg)
{
    int t;

    if (!e || !cfg) return -1;
    engine_float_mode();
    /* The nearest-index sine table lives in SRAM and is rebuilt from its
     * quarter wave here, before any voice can read it. */
    dsp_sine_table4096_init();
    if (cfg->max_voices == 0 || cfg->max_voices > ENGINE_MAX_VOICES) return -1;
    if (cfg->sample_rate < 8000.0f || cfg->sample_rate > 192000.0f) return -1;
    if (engine_type_count() <= 0) return -1;
    for (t = 0; t < engine_type_count(); t++) {
        const engine_vtable_t *vt = engine_type(t);
        if (vt->voice_bytes > ENGINE_MAX_VOICE_BYTES) return -1;
        if (vt->param_count > ENGINE_MAX_PARAMS) return -1;
        if (vt->track_state_bytes > ENGINE_MAX_TRACK_STATE_BYTES)
            return -1;
    }

    memset(e, 0, sizeof *e);
    for (int i = 0; i < ENGINE_MAX_VOICES; i++) {
        e->voices[i].engine = e;
    }
    e->max_voices = cfg->max_voices;
    e->voice_budget = cfg->voice_budget;
    e->budget_used = 0;
    e->sample_rate = cfg->sample_rate;
    e->seed = cfg->seed ? cfg->seed : 1u;
    e->age = 0;
    e->frames = 0;
    e->pre_peak = 0.0f;
    e->post_peak = 0.0f;
    e->nonfinite = 0;

    for (t = 0; t < ENGINE_MAX_TRACKS; t++) {
        engine_track_t *tr = &e->tracks[t];
        int type = (int)cfg->track_type[t];
        int poly = (int)cfg->track_polyphony[t];

        if (!type_ok(type)) type = 0;
        if (poly < 0) poly = 0;
        if (poly > (int)cfg->max_voices) poly = (int)cfg->max_voices;

        tr->polyphony = (uint8_t)poly;
        tr->polyphony_base = (uint8_t)poly;
        tr->active = 0;
        tr->volume = dsp_clampf(cfg->track_volume[t], 0.0f, 1.0f);
        tr->volume_target = tr->volume;
        tr->pan = dsp_clampf(cfg->track_pan[t], -1.0f, 1.0f);
        tr->pan_target = tr->pan;
        tr->gain_l = fast_sqrtf(0.5f * (1.0f - tr->pan)) * tr->volume;
        tr->gain_r = fast_sqrtf(0.5f * (1.0f + tr->pan)) * tr->volume;
        tr->gain_l_c = tr->gain_l;
        tr->gain_r_c = tr->gain_r;
        tr->gain_pan_ep = tr->pan;
        tr->gain_vol_ep = tr->volume;
        e->gain_dirty[t] = 0;
        e->params_dirty[t] = 0;
        memset(tr->track_state, 0, sizeof tr->track_state);
        dsp_filter_init(&tr->filt, t, e->sample_rate);
        dsp_filter_defaults(tr->filt_p);
        memset(tr->filt_held, 0, sizeof tr->filt_held);
        tr->filt_key_notes = 0;
        track_set_type(e, t, type);
        e->gain_dirty[t] = 0;
    }

    return 0;
}

void engine_set_callback_engine(engine_t *e)
{
    (void)e;
}

ENGINE_RAMCODE static void voice_begin(engine_t *e, engine_voice_t *v, int track, int note,
                        float velocity, int16_t cents, uint32_t age,
                        const engine_lock_t *locks, int nlocks)
{
    const engine_vtable_t *vt = e->tracks[track].vt;
    /* The vtable of the engine that owns v->state right now.  Only that
     * engine may interpret (and release) the state layout; calling the new
     * engine's cleanup here would read a foreign layout and crash. */
    const engine_vtable_t *old_vt = v->vt;
    uint32_t seed;

    v->active = 1;
    voice_mask_set(e, (int)(v - e->voices));
    v->engine = e;
    v->vt = vt;
    v->weight = engine_voice_weight(e, track);
    e->budget_used += v->weight;
    v->owner = (uint8_t)track;
    v->render_track = (uint8_t)track;
    e->tracks[track].render_active++;
    v->type = e->tracks[track].type;
    v->note = (uint8_t)note;
    v->releasing = 0;
    v->pending = 0;
    v->pending_track = 0;
    v->pending_note = 0;
    v->cents = cents;
    v->pending_cents = 0;
    /* A new generation makes every handle the sequencer holds for this slot
     * stale, so a lane can never retarget a recycled voice. */
    if (++e->voice_uid == 0u) e->voice_uid = 1u;
    v->uid = e->voice_uid;
    v->cents_cur = (float)cents;
    v->cents_step = 0.0f;
    v->cents_blocks = 0;
    v->pitch_applied = cents;
    v->bend = 0;
    v->pending_bend = 0;
    v->retiring = 0;
    v->use_snapshot = 0;
    v->age = age;
    v->pending_velocity = 0.0f;
    v->fade = 0.0f;
    v->fade_step = 0.0f;

    if (locks && nlocks > 0)
        voice_apply_locks(e, v, locks, nlocks);

    /* vt->init() clears the engine-specific part; the core bytes beyond
     * voice_bytes are never read.  The old 384-byte memset here was a second
     * clear per note-on.  If the previous engine attached external state to
     * this voice, release it through the
     * previous engine's free_state before the new engine overwrites the
     * layout.  v->vt on a fresh (never used) voice is NULL. */
    if (old_vt && old_vt->free_state) {
        old_vt->free_state(v->state);
    }
    seed = e->seed ^ ((uint32_t)track << 20) ^ ((uint32_t)note << 8) ^ age;
    vt->init(v->state, e->sample_rate, seed);
    vt->note_on(v->state, e->tracks[track].track_state,
                v->use_snapshot ? v->params : track_params(e, track),
                note, velocity, cents);
}

/* The contiguous parameter block the voices must read.  A quiet track reads
 * its base block exactly as before; only a modulated track pays for the
 * overlay copy. */
static const float *track_params(const engine_t *e, int track)
{
    const engine_track_t *tr = &e->tracks[track];

    return tr->mod_on ? tr->params_eff : tr->params;
}

static const float *voice_params(const engine_t *e, const engine_voice_t *v)
{
    if (v->use_snapshot) return v->params;
    return track_params(e, v->render_track);
}

static uint16_t engine_voice_weight(const engine_t *e, int track)
{
    const engine_vtable_t *vt = e->tracks[track].vt;

    if (vt->voice_weight)
        return vt->voice_weight(track_params(e, track));
    return vt->weight;
}

/* Pending per-note locks for stolen voices: kept in engine_t, not in
 * engine_voice_t, to protect SRAM stack headroom. */
static void engine_pending_locks_clear(engine_t *e, int vi)
{
    int i;

    for (i = 0; i < 4; i++) {
        if (e->pending_lock_n[i] &&
            (int)e->pending_lock_voice[i] == vi) {
            e->pending_lock_n[i] = 0;
            return;
        }
    }
}

static void engine_pending_locks_store(engine_t *e, int vi,
                                       const engine_lock_t *locks, int n)
{
    int i;

    for (i = 0; i < 4; i++) {
        if (!e->pending_lock_n[i]) {
            e->pending_lock_voice[i] = (uint8_t)vi;
            e->pending_lock_n[i] = (uint8_t)n;
            memcpy(e->pending_lock[i], locks,
                   (size_t)n * sizeof locks[0]);
            return;
        }
    }
}

/* Start a 1.5 ms fade.  With pending != 0 the voice becomes the new note on
 * pending_track when the fade ends; otherwise it is killed for good and its
 * bookkeeping is released immediately. */
static void voice_fade(engine_t *e, engine_voice_t *v, int pending,
                       int pending_track, int pending_note, float velocity,
                       int16_t cents)
{
    if (v->fade <= 0.0f) {
        v->fade = 1.0f;
        v->fade_step = 1.0f / (VOICE_FADE_SECONDS * e->sample_rate);
    }
    v->releasing = 1;
    v->note = 0xFFu;
    engine_pending_locks_clear(e, (int)(v - e->voices));
    if (pending) {
        v->pending = 1;
        v->pending_track = (uint8_t)pending_track;
        v->pending_note = (uint8_t)pending_note;
        v->pending_velocity = velocity;
        v->pending_cents = cents;
        v->pending_bend = e->note_bend;
    } else if (!v->retiring) {
        v->retiring = 1;
        v->pending = 0;
        if (e->tracks[v->owner].active > 0) e->tracks[v->owner].active--;
        if (e->active_voices > 0) e->active_voices--;
    }
}

/* Overlay per-note sound locks on a copy of the track params for this voice
 * only.  The track params are never edited. */
static ENGINE_RAMFUNC_HI void voice_apply_locks(engine_t *e, engine_voice_t *v,
                                             const engine_lock_t *locks, int n)
{
    const engine_vtable_t *vt = v->vt;
    int i;

    if (!vt || !locks || n <= 0) return;
    if (n > ENGINE_MAX_VOICE_LOCKS) n = ENGINE_MAX_VOICE_LOCKS;
    {
        const float *src = track_params(e, v->render_track);
        int j;

        for (j = 0; j < ENGINE_MAX_PARAMS; j++)
            v->params[j] = src[j];
    }
    for (i = 0; i < n; i++) {
        if (locks[i].id < vt->param_count)
            v->params[locks[i].id] = locks[i].value;
    }
    v->use_snapshot = 1;
    if (vt->voice_weight) {
        uint16_t w = vt->voice_weight(v->params);

        if (e->budget_used >= v->weight) e->budget_used -= v->weight;
        v->weight = w;
        e->budget_used += w;
    }
}

static void voice_set_pitch(engine_t *e, engine_voice_t *v, int note,
                            float cents);

ENGINE_RAMCODE static void voice_finish(engine_t *e, engine_voice_t *v)
{
    if (v->pending) {
        int track = v->pending_track;
        int note = v->pending_note;
        float velocity = v->pending_velocity;
        int16_t cents = v->pending_cents;
        int16_t pb = v->pending_bend;

        engine_lock_t locks[ENGINE_MAX_VOICE_LOCKS];
        int nlocks = 0;
        int vi = (int)(v - e->voices);
        int li;

        for (li = 0; li < 4; li++) {
            if (e->pending_lock_n[li] &&
                (int)e->pending_lock_voice[li] == vi) {
                nlocks = e->pending_lock_n[li];
                {
                    int k;

                    for (k = 0; k < nlocks; k++)
                        locks[k] = e->pending_lock[li][k];
                }
                e->pending_lock_n[li] = 0;
                break;
            }
        }
        if (e->budget_used >= v->weight) e->budget_used -= v->weight;
        if (e->tracks[v->render_track].render_active > 0)
            e->tracks[v->render_track].render_active--;
        voice_begin(e, v, track, note, velocity, cents, ++e->age,
                    nlocks > 0 ? locks : NULL, nlocks);
        /* A stolen lane note keeps its lane's LANE PITCH bend. */
        if (pb != 0) {
            v->bend = pb;
            voice_set_pitch(e, v, note, v->cents_cur);
        }
        return;
    }

    if (e->budget_used >= v->weight) e->budget_used -= v->weight;
    if (e->tracks[v->render_track].render_active > 0)
        e->tracks[v->render_track].render_active--;
    if (!v->retiring) {
        if (e->tracks[v->owner].active > 0) e->tracks[v->owner].active--;
        if (e->active_voices > 0) e->active_voices--;
    }
    v->active = 0;
    voice_mask_clear(e, (int)(v - e->voices));
    v->retiring = 0;
    v->fade = 0.0f;
    v->pending = 0;
}

static engine_voice_t *voice_free(engine_t *e)
{
    int words = ((int)e->max_voices + 31) / 32;
    int i;

    /* active_mask has a zero bit for every free slot, so finding the first
     * free voice is a word scan plus ctz, not a 64-slot walk per note-on. */
    for (i = 0; i < words; i++) {
        uint32_t free = ~e->active_mask[i];

        if (i == words - 1) {
            int rem = (int)e->max_voices - i * 32;

            if (rem < 32) free &= (1u << rem) - 1u;
        }
        if (free)
            return &e->voices[i * 32 + __builtin_ctz(free)];
    }
    return NULL;
}

static engine_voice_t *voice_quietest_releasing(engine_t *e, int track,
                                                int only_track,
                                                uint16_t need_weight)
{
    engine_voice_t *best = NULL;
    float best_level = 1.0e30f;
    int i;

    for (i = 0; i < (int)e->max_voices; i++) {
        engine_voice_t *v = &e->voices[i];
        const engine_vtable_t *vt;
        float level;
        if (!v->active || v->retiring || v->pending || !v->releasing) {
            continue;
        }
        if (only_track && v->owner != track) continue;
        if (v->weight < need_weight) continue;
        vt = v->vt;
        level = vt->level(v->state);
        if (v->fade > 0.0f) level *= v->fade;
        if (level < best_level) {
            best_level = level;
            best = v;
        }
    }
    return best;
}

static engine_voice_t *voice_oldest(engine_t *e, int track, int only_track,
                                    uint16_t need_weight)
{
    engine_voice_t *best = NULL;
    uint32_t best_age = 0xFFFFFFFFu;
    int i;

    for (i = 0; i < (int)e->max_voices; i++) {
        engine_voice_t *v = &e->voices[i];
        if (!v->active || v->retiring || v->pending) continue;
        if (only_track && v->owner != track) continue;
        if (v->weight < need_weight) continue;
        if (best == NULL || v->age < best_age) {
            best = v;
            best_age = v->age;
        }
    }
    return best;
}

/* Used when a cap is lowered: pending voices must be cancellable too. */
static engine_voice_t *voice_oldest_any(engine_t *e, int track, int only_track)
{
    engine_voice_t *best = NULL;
    uint32_t best_age = 0xFFFFFFFFu;
    int i;

    for (i = 0; i < (int)e->max_voices; i++) {
        engine_voice_t *v = &e->voices[i];
        if (!v->active || v->retiring) continue;
        if (only_track && v->owner != track) continue;
        if (best == NULL || v->age < best_age) {
            best = v;
            best_age = v->age;
        }
    }
    return best;
}

static engine_voice_t *voice_victim(engine_t *e, int track, int only_track,
                                    uint16_t need_weight)
{
    engine_voice_t *v = voice_quietest_releasing(e, track, only_track,
                                                 need_weight);
    if (!v) v = voice_oldest(e, track, only_track, need_weight);
    return v;
}

int engine_note_on_locked_cents(engine_t *e, int track, int note,
                                float velocity, int16_t cents,
                                const engine_lock_t *locks, int n)
{
    engine_track_t *tr;
    engine_voice_t *v;

    if (!e || !track_ok(track)) return -1;
    if (note < 0 || note > 127) return -1;
    if (!(velocity > 0.0f)) {
        engine_note_off(e, track, note);
        return 0;
    }
    if (!locks || n <= 0) {
        locks = NULL;
        n = 0;
    } else if (n > ENGINE_MAX_VOICE_LOCKS) {
        n = ENGINE_MAX_VOICE_LOCKS;
    }
    /* One limit for every engine: two octaves each way keeps 2^(c/1200) in
     * 0.25..4.0, so no pitch path can overflow its phase or fold above
     * Nyquist from the offset alone. */
    if (cents > ENGINE_CENTS_MAX) cents = ENGINE_CENTS_MAX;
    if (cents < -ENGINE_CENTS_MAX) cents = -ENGINE_CENTS_MAX;
    velocity = dsp_clampf(velocity, 0.0f, 1.0f);
    tr = &e->tracks[track];
    if (tr->polyphony == 0) return -1;
    /* 0 is not "unlimited": it means the guard has no room for a new voice. */
    if (e->voice_budget == 0) return -1;

    /* FILTER page keyboard tracking and the GATE damper read the exact key
     * state, not the voice pool: a stolen voice must not close the comb
     * while the key is still held. */
    {
        uint32_t bit = 1u << (note & 31);
        uint32_t *w = &tr->filt_held[note >> 5];

        if (!(*w & bit)) {
            *w |= bit;
            if (tr->filt_key_notes != 0xFFFFu) tr->filt_key_notes++;
        }
        dsp_filter_set_note(&tr->filt, note);
        dsp_filter_set_gate(&tr->filt, 1);
    }

    {
        uint16_t need = engine_voice_weight(e, track);

        if (tr->active >= tr->polyphony) {
            v = voice_victim(e, track, 1, need);
            if (!v) return -1;
            voice_fade(e, v, 1, track, note, velocity, cents);
            if (locks && n > 0)
                engine_pending_locks_store(e, (int)(v - e->voices), locks, n);
            return 0;
        }

        if ((e->voice_budget == ENGINE_BUDGET_UNLIMITED ||
             e->budget_used + need <= e->voice_budget) &&
            e->active_voices < e->max_voices) {
            v = voice_free(e);
            if (v) {
                voice_begin(e, v, track, note, velocity, cents, ++e->age,
                            locks, n);
                tr->active++;
                e->active_voices++;
                return 0;
            }
        }

        v = voice_victim(e, track, 0, need);
        if (!v) return -1;
    }
    {
        int old_owner = v->owner;
        if (!v->use_snapshot) {
            memcpy(v->params, e->tracks[v->render_track].params,
                   sizeof v->params);
            v->use_snapshot = 1;
        }
        voice_fade(e, v, 1, track, note, velocity, cents);
        if (locks && n > 0)
            engine_pending_locks_store(e, (int)(v - e->voices), locks, n);
        if (old_owner != track) {
            if (e->tracks[old_owner].active > 0) e->tracks[old_owner].active--;
            tr->active++;
        }
        v->owner = (uint8_t)track;
    }
    return 0;
}

int engine_note_on_cents(engine_t *e, int track, int note, float velocity,
                         int16_t cents)
{
    return engine_note_on_locked_cents(e, track, note, velocity, cents, NULL, 0);
}

int engine_note_on(engine_t *e, int track, int note, float velocity)
{
    return engine_note_on_cents(e, track, note, velocity, 0);
}


/* ------------------------------------------------- sequencer lane voices --- */

/* A handle is (generation << 16) | slot, so a lane's stored id can never hit
 * a different note that reused the slot.  Liveness includes a releasing
 * voice: a glide may still want to take it over. */
static engine_voice_t *voice_lookup(engine_t *e, uint32_t handle)
{
    uint32_t slot = handle & 0xFFFFu;
    uint32_t gen = handle >> 16;
    engine_voice_t *v;

    if (!e || handle == ENGINE_VOICE_NONE || slot >= e->max_voices) return NULL;
    v = &e->voices[slot];
    if (!v->active || v->retiring) return NULL;
    if ((uint32_t)v->uid != gen) return NULL;
    return v;
}

static uint32_t voice_handle(const engine_t *e, const engine_voice_t *v)
{
    (void)e;
    return ((uint32_t)v->uid << 16) | (uint32_t)(v - e->voices);
}

static void voice_set_pitch(engine_t *e, engine_voice_t *v, int note,
                            float cents)
{
    float total = cents + (float)v->bend;
    int32_t c = (int32_t)(total >= 0.0f ? total + 0.5f : total - 0.5f);

    (void)e;
    if (c > ENGINE_CENTS_MAX) c = ENGINE_CENTS_MAX;
    if (c < -ENGINE_CENTS_MAX) c = -ENGINE_CENTS_MAX;
    v->note = (uint8_t)note;
    v->cents_cur = cents;
    v->pitch_applied = (int16_t)c;
    if (v->vt && v->vt->retune)
        v->vt->retune(v->state, note, (int16_t)c);
}

/* Block-rate pitch: the glide ramp writes the per-voice cents offset every
 * engine already accepts at note-on; the engine only re-derives its
 * frequency, so envelopes and phases are untouched.
 *
 * A glide_ms ramp divides the cents distance into blocks at 44.1 kHz:
 *     blocks = max(1, sample_rate * glide_ms / (1000 * 32))
 * and the ramp lands exactly on the target on the last block. */
/* Once per voice per block, so it lives out of line in the high SRAM window
 * (the low .ramfunc window is full) rather than being inlined into
 * render_block.  The fast path returns immediately when no glide is running. */
static ENGINE_RAMFUNC_HI void voice_pitch_block(engine_voice_t *v)
{
    float cur;
    int32_t want;
    int32_t applied;

    if (!v->cents_blocks) return;
    cur = v->cents_cur;
    if (v->cents_blocks) {
        cur += v->cents_step;
        if (--v->cents_blocks == 0u) cur = (float)v->cents;
        v->cents_cur = cur;
    }
    cur += (float)v->bend;
    want = (int32_t)(cur >= 0.0f ? cur + 0.5f : cur - 0.5f);
    if (want > ENGINE_CENTS_MAX) want = ENGINE_CENTS_MAX;
    if (want < -ENGINE_CENTS_MAX) want = -ENGINE_CENTS_MAX;
    applied = v->pitch_applied;
    if (want == applied) return;
    v->pitch_applied = (int16_t)want;
    if (v->vt && v->vt->retune)
        v->vt->retune(v->state, (int)v->note, (int16_t)want);
}

uint32_t engine_note_on_lane_locked_cents(engine_t *e, int track, int note,
                                          float velocity, int16_t cents,
                                          const engine_lock_t *locks, int n,
                                          int16_t bend)
{
    int i, rc;

    if (bend > ENGINE_CENTS_MAX) bend = ENGINE_CENTS_MAX;
    if (bend < -ENGINE_CENTS_MAX) bend = -ENGINE_CENTS_MAX;
    e->note_bend = bend;    /* a stolen note picks it up when it starts */
    rc = engine_note_on_locked_cents(e, track, note, velocity, cents, locks, n);
    e->note_bend = 0;
    if (rc != 0)
        return ENGINE_VOICE_NONE;
    for (i = 0; i < (int)e->max_voices; i++) {
        engine_voice_t *v = &e->voices[i];

        if (!v->active || v->retiring || v->pending) continue;
        if (v->owner != (uint8_t)track || (int)v->note != note) continue;
        if (v->age != e->age) continue;
        if (bend != 0) {
            v->bend = bend;
            voice_set_pitch(e, v, note, v->cents_cur);
        }
        return voice_handle(e, v);
    }
    /* A stolen note begins after its fade; the lane picks it up on its next
     * attack instead of retargeting a voice that is still fading out. */
    return ENGINE_VOICE_NONE;
}

uint32_t engine_note_on_lane_cents(engine_t *e, int track, int note,
                                   float velocity, int16_t cents)
{
    return engine_note_on_lane_locked_cents(e, track, note, velocity, cents,
                                            NULL, 0, 0);
}

int engine_voice_alive(const engine_t *e, uint32_t handle)
{
    return voice_lookup((engine_t *)e, handle) != NULL;
}

int engine_voice_retarget(engine_t *e, uint32_t handle, int note,
                          int16_t cents, uint16_t glide_ms)
{
    engine_voice_t *v = voice_lookup(e, handle);
    float old_pitch, start;

    if (!v) return -1;
    if (note < 0 || note > 127) return -1;
    if (v->pending) return -1;
    if (cents > ENGINE_CENTS_MAX) cents = ENGINE_CENTS_MAX;
    if (cents < -ENGINE_CENTS_MAX) cents = -ENGINE_CENTS_MAX;
    old_pitch = (float)v->note * 100.0f + v->cents_cur;
    v->cents = cents;
    /* The new note's offset starts at the distance to the old pitch, so the
     * first sample after the step continues exactly where the old note was. */
    start = old_pitch - (float)note * 100.0f;
    if (glide_ms == 0u) {
        v->cents_cur = (float)cents;
        v->cents_blocks = 0;
        voice_set_pitch(e, v, note, (float)cents);
        return 0;
    }
    {
        uint32_t sr = (uint32_t)(e->sample_rate + 0.5f);
        uint32_t blocks = (uint32_t)(((uint64_t)sr * (uint64_t)glide_ms) /
                                     (1000u * 32u));

        if (blocks < 1u) blocks = 1u;
        if (blocks > 0x7FFFu) blocks = 0x7FFFu;
        v->cents_cur = start;
        v->cents_blocks = (uint16_t)blocks;
        v->cents_step = ((float)cents - start) / (float)blocks;
        voice_set_pitch(e, v, note, start);
    }
    return 0;
}

int engine_voice_glide_from(engine_t *e, uint32_t handle,
                            int from_note, int16_t from_cents,
                            uint16_t glide_ms)
{
    engine_voice_t *v = voice_lookup(e, handle);
    float old_pitch, start;
    uint32_t sr, blocks;

    if (!v || v->pending || glide_ms == 0u) return -1;
    old_pitch = (float)from_note * 100.0f + (float)from_cents;
    start = old_pitch - (float)v->note * 100.0f;
    sr = (uint32_t)(e->sample_rate + 0.5f);
    blocks = (uint32_t)(((uint64_t)sr * (uint64_t)glide_ms) / (1000u * 32u));
    if (blocks < 1u) blocks = 1u;
    if (blocks > 0x7FFFu) blocks = 0x7FFFu;
    v->cents_cur = start;
    v->cents_blocks = (uint16_t)blocks;
    v->cents_step = ((float)v->cents - start) / (float)blocks;
    voice_set_pitch(e, v, (int)v->note, start);
    return 0;
}

int engine_voice_set_bend(engine_t *e, uint32_t handle, int16_t cents)
{
    engine_voice_t *v = voice_lookup(e, handle);

    if (!v || v->pending) return -1;
    if (cents > ENGINE_CENTS_MAX) cents = ENGINE_CENTS_MAX;
    if (cents < -ENGINE_CENTS_MAX) cents = -ENGINE_CENTS_MAX;
    if (v->bend == cents) return 0;
    v->bend = cents;
    /* Re-apply now; a running glide picks the bend up each block. */
    voice_set_pitch(e, v, (int)v->note, v->cents_cur);
    return 0;
}

void engine_voice_release(engine_t *e, uint32_t handle)
{
    engine_voice_t *v = voice_lookup(e, handle);

    if (!v) return;
    if (v->pending) {
        v->pending = 0;
        engine_pending_locks_clear(e, (int)(v - e->voices));
        return;
    }
    if (v->vt && v->vt->note_off)
        v->vt->note_off(v->state, voice_params(e, v), (int)v->note);
    v->releasing = 1;
}

void engine_note_off(engine_t *e, int track, int note)
{
    int i;
    if (!e || !track_ok(track)) return;
    if (note >= 0 && note <= 127) {
        engine_track_t *tr = &e->tracks[track];
        uint32_t bit = 1u << (note & 31);
        uint32_t *w = &tr->filt_held[note >> 5];

        if (*w & bit) {
            *w &= ~bit;
            if (tr->filt_key_notes) tr->filt_key_notes--;
        }
        dsp_filter_set_gate(&tr->filt, tr->filt_key_notes > 0u);
    }

    for (i = 0; i < (int)e->max_voices; i++) {
        engine_voice_t *v = &e->voices[i];
        const engine_vtable_t *vt;
        if (!v->active || v->retiring || v->owner != track) continue;
        if (v->pending) {
            if ((int)v->pending_note == note) {
                v->pending = 0;
                engine_pending_locks_clear(e, i);
            }
            continue;
        }
        if ((int)v->note != note) continue;
        vt = v->vt;
        vt->note_off(v->state, voice_params(e, v), note);
        v->releasing = 1;
    }
}

void engine_track_all_notes_off(engine_t *e, int track)
{
    engine_track_t *tr;
    int i;
    if (!e || !track_ok(track)) return;
    tr = &e->tracks[track];
    memset(tr->filt_held, 0, sizeof tr->filt_held);
    tr->filt_key_notes = 0;
    dsp_filter_set_gate(&tr->filt, 0);
    /* A stopped transport's reset sends ALL_OFF to every track.  When the
     * track has no voice there is nothing to release, so skip the 48-slot
     * scan; this keeps the first PLAY block's reset away from the voice
     * pool. */
    if (tr->active == 0u && tr->render_active == 0u) return;

    for (i = 0; i < (int)e->max_voices; i++) {
        engine_voice_t *v = &e->voices[i];
        const engine_vtable_t *vt;
        if (!v->active || v->retiring || v->owner != track) continue;
        if (v->pending) {
            v->pending = 0;
            engine_pending_locks_clear(e, i);
            continue;
        }
        vt = v->vt;
        vt->note_off(v->state, voice_params(e, v), (int)v->note);
        v->releasing = 1;
    }
}

void engine_all_notes_off(engine_t *e)
{
    int t;
    if (!e) return;
    for (t = 0; t < ENGINE_MAX_TRACKS; t++) {
        engine_track_all_notes_off(e, t);
    }
}

/* Boot/project-load helper (main context, before audio starts): snap the
 * smoothed params to their targets and rebuild every track cache, so the
 * first note-on already has the preset coefficients and note_on never runs
 * expf/powf. */
void engine_flush_params(engine_t *e)
{
    int t;

    if (!e) return;
    for (t = 0; t < ENGINE_MAX_TRACKS; t++) {
        engine_track_t *tr = &e->tracks[t];
        const engine_vtable_t *vt = tr->vt;
        int i;

        for (i = 0; i < (int)vt->param_count; i++) {
            int id = vt->param_info[i].id;

            tr->params[id] = tr->params_target[id];
        }
        tr->volume = tr->volume_target;
        tr->pan = tr->pan_target;
        e->gain_dirty[t] = 1;
        tr->param_dirty_mask = 0ull;
        tr->param_epoch++;
        if (tr->type == ENGINE_ID_FM)
            fm_bind_track_slot(tr->params, tr->params_target, t);
        if (vt->track_prepare)
            vt->track_prepare(tr->track_state, tr->params, e->sample_rate);
        e->params_dirty[t] = 0;
    }
}

void engine_set_type(engine_t *e, int track, int type)
{
    int i;
    if (!e || !track_ok(track) || !type_ok(type)) return;

    for (i = 0; i < (int)e->max_voices; i++) {
        engine_voice_t *v = &e->voices[i];
        if (!v->active) continue;
        if (v->render_track == track && !v->use_snapshot) {
            memcpy(v->params, e->tracks[track].params, sizeof v->params);
            v->use_snapshot = 1;
        }
        if (!v->retiring && v->owner == track) {
            voice_fade(e, v, 0, 0, 0, 0.0f, 0);
        }
    }
    /* The new engine's cache must start from its sentinels, not the old
     * engine's filter state. */
    memset(e->tracks[track].track_state, 0, sizeof e->tracks[track].track_state);
    {
        uint32_t pt = PROF_NOW();

        dsp_filter_reset(&e->tracks[track].filt);
        PROF_SET(1, pt);                    /* filter reset */
    }
    {
        uint32_t pt = PROF_NOW();

        track_set_type(e, track, type);
        PROF_SET(3, pt);                    /* whole track_set_type */
    }
}

void engine_set_polyphony(engine_t *e, int track, int cap)
{
    engine_track_t *tr;
    if (!e || !track_ok(track)) return;
    if (cap < 0) cap = 0;
    if (cap > (int)e->max_voices) cap = (int)e->max_voices;
    tr = &e->tracks[track];
    tr->polyphony = (uint8_t)cap;
    if (cap > 1) tr->polyphony_base = (uint8_t)cap;
    if (tr->polyphony_base == 0) tr->polyphony_base = (uint8_t)cap;

    while (tr->active > tr->polyphony) {
        engine_voice_t *v = voice_oldest_any(e, track, 1);
        if (!v) break;
        voice_fade(e, v, 0, 0, 0, 0.0f, 0);
    }
}

int engine_polyphony_base(const engine_t *e, int track)
{
    if (!e || !track_ok(track)) return 8;
    return e->tracks[track].polyphony_base ?
           e->tracks[track].polyphony_base : 8;
}

uint32_t engine_voice_weight_sum(const engine_t *e)
{
    uint32_t sum = 0;

    if (!e) return 0;
    for (int i = 0; i < (int)e->max_voices; i++) {
        const engine_voice_t *v = &e->voices[i];

        if (v->active && !v->retiring) sum += v->weight;
    }
    return sum;
}

void engine_trim_budget(engine_t *e)
{
    uint32_t projected = 0;

    if (!e || e->voice_budget == ENGINE_BUDGET_UNLIMITED) return;
    for (int i = 0; i < (int)e->max_voices; i++) {
        const engine_voice_t *v = &e->voices[i];

        if (v->active && !v->retiring) projected += v->weight;
    }
    while (projected > e->voice_budget) {
        engine_voice_t *v = voice_oldest_any(e, 0, 0);

        if (!v) break;
        projected = (projected >= v->weight) ? projected - v->weight : 0;
        voice_fade(e, v, 0, 0, 0, 0.0f, 0);
    }
}

void engine_set_bus_tap(engine_t *e, engine_bus_fn fn, void *user)
{
    if (!e) return;
    e->bus_tap = fn;
    e->bus_user = user;
}

void engine_set_bus_mix(engine_t *e, engine_mix_fn fn, void *user)
{
    if (!e) return;
    e->bus_mix = fn;
    e->bus_user = user;
}

void engine_set_block_hook(engine_t *e, engine_block_fn fn, void *user)
{
    if (!e) return;
    e->block_hook = fn;
    e->block_user = user;
}

void engine_set_volume(engine_t *e, int track, float volume)
{
    if (!e || !track_ok(track)) return;
    e->tracks[track].volume_target = dsp_clampf(volume, 0.0f, 1.0f);
    e->params_dirty[track] = 1;
    e->gain_dirty[track] = 1;
}

void engine_set_pan(engine_t *e, int track, float pan)
{
    if (!e || !track_ok(track)) return;
    e->tracks[track].pan_target = dsp_clampf(pan, -1.0f, 1.0f);
    e->params_dirty[track] = 1;
    e->gain_dirty[track] = 1;
}


void engine_param(engine_t *e, int track, int id, float value)
{
    engine_track_t *tr;
    const engine_param_info_t *info;
    const engine_vtable_t *vt;
    float cur;

    if (!e || !track_ok(track)) return;
    tr = &e->tracks[track];
    vt = tr->vt;
    if (!vt || id < 0 || id >= ENGINE_MAX_PARAMS) return;
    info = NULL;
    if (id < (int)vt->param_count && (int)vt->param_info[id].id == id) {
        info = &vt->param_info[id];
    } else {
        for (int i = 0; i < (int)vt->param_count; i++) {
            if ((int)vt->param_info[i].id == id) {
                info = &vt->param_info[i];
                break;
            }
        }
    }
    if (!info) return;
    value = clamp_param(info, value);
    cur = tr->params[id];
    vt->set_param(tr->params_target, id, value);
    e->params_dirty[track] = 1;
    tr->param_epoch++;
    if (info->kind == ENGINE_PARAM_DISCRETE) tr->params[id] = value;
    /* An unchanged write is a no-op, except for the internal discrete
     * registration (env_slot): the ENVELOPES pages write it after every
     * extension edit as the explicit "rebuild the track cache" request,
     * and its value is normally already the track's own.  Automation never
     * writes internal parameters, so this stays off the block path. */
    if (cur != value ||
        (info->kind == ENGINE_PARAM_DISCRETE && engine_param_is_internal(info)))
        tr->param_dirty_mask |= (1ull << (unsigned)id);
}

float engine_param_value(const engine_t *e, int track, int id)
{
    if (!e || !track_ok(track) || id < 0 || id >= ENGINE_MAX_PARAMS) return 0.0f;
    return e->tracks[track].params[id];
}

/* ---------------------------------------------------- block-rate MOD overlay ---
 * The base (params/params_target, volume/pan) is never written here.  begin
 * seeds params_eff with the base so track_prepare() and the voice render see
 * a complete block; param_mod replaces only the destinations that actually
 * carry a pin.  Discrete parameters are excluded: a normalised offset cannot
 * be quantised without wobbling between values every block, so the pin simply
 * does not apply to an enum destination (the MOD model only lists continuous
 * engine parameters). */
void engine_mod_begin(engine_t *e, int track)
{
    engine_track_t *tr;

    if (!e || !track_ok(track)) return;
    tr = &e->tracks[track];
    memcpy(tr->params_eff, tr->params, sizeof tr->params_eff);
    tr->mod_volume = 0.0f;
    tr->mod_pan = 0.0f;
    tr->mod_on = 1;
}

void engine_param_mod(engine_t *e, int track, int id, float value)
{
    engine_track_t *tr;
    const engine_param_info_t *info;

    if (!e || !track_ok(track) || id < 0 || id >= ENGINE_MAX_PARAMS) return;
    tr = &e->tracks[track];
    info = param_for(tr->type, id);
    if (!info || info->kind != ENGINE_PARAM_CONTINUOUS) return;
    tr->params_eff[id] = clamp_param(info, value);
}

void engine_mix_mod(engine_t *e, int track, float volume_off, float pan_off)
{
    engine_track_t *tr;

    if (!e || !track_ok(track)) return;
    tr = &e->tracks[track];
    tr->mod_volume = dsp_clampf(volume_off, -1.0f, 1.0f);
    tr->mod_pan = dsp_clampf(pan_off, -2.0f, 2.0f);
}

int engine_mod_active(const engine_t *e, int track)
{
    if (!e || !track_ok(track)) return 0;
    return e->tracks[track].mod_on ? 1 : 0;
}

void engine_mod_clear(engine_t *e, int track)
{
    if (!e || !track_ok(track)) return;
    e->tracks[track].mod_on = 0;
    e->tracks[track].mod_volume = 0.0f;
    e->tracks[track].mod_pan = 0.0f;
    e->gain_dirty[track] = 1;
}

float engine_modulated_value(const engine_t *e, int track, int id)
{
    const engine_track_t *tr;

    if (!e || !track_ok(track) || id < 0 || id >= ENGINE_MAX_PARAMS) return 0.0f;
    tr = &e->tracks[track];
    return tr->mod_on ? tr->params_eff[id] : tr->params[id];
}

float engine_modulated_volume(const engine_t *e, int track)
{
    const engine_track_t *tr;

    if (!e || !track_ok(track)) return 0.0f;
    tr = &e->tracks[track];
    return dsp_clampf(tr->volume + tr->mod_volume, 0.0f, 1.0f);
}

float engine_modulated_pan(const engine_t *e, int track)
{
    const engine_track_t *tr;

    if (!e || !track_ok(track)) return 0.0f;
    tr = &e->tracks[track];
    return dsp_clampf(tr->pan + tr->mod_pan, -1.0f, 1.0f);
}

/* ------------------------------------------------------- FILTER page --- */
void engine_filter_param(engine_t *e, int track, int id, float value)
{
    engine_track_t *tr;

    if (!e || !track_ok(track) || id < 0 || id >= DSP_FILTER_PARAMS) return;
    tr = &e->tracks[track];
    if (value != value) value = tr->filt_p[id];           /* NaN guard */
    tr->filt_p[id] = value;
    dsp_filter_clamp(tr->filt_p);
    dsp_filter_set_params(&tr->filt, tr->filt_p);
}

void engine_filter_apply(engine_t *e, int track,
                         const float p[DSP_FILTER_PARAMS])
{
    if (!e || !track_ok(track) || !p) return;
    memcpy(e->tracks[track].filt_p, p, sizeof e->tracks[track].filt_p);
    dsp_filter_clamp(e->tracks[track].filt_p);
    dsp_filter_set_params(&e->tracks[track].filt,
                          e->tracks[track].filt_p);
}

ENGINE_RAMFUNC_HI static int track_update(engine_t *e, engine_track_t *tr,
                                          int *out_synth_moved)
{
    const engine_vtable_t *vt = tr->vt;
    uint64_t mask = tr->param_dirty_mask;
    int moving = 0, synth_moved = 0;

    while (mask) {
        int id = __builtin_ctzll(mask);
        uint64_t bit = 1ull << (unsigned)id;

        mask &= mask - 1ull;
        if (tr->param_discrete_mask & bit) {
            tr->params[id] = tr->params_target[id];
            tr->param_dirty_mask &= ~bit;
            synth_moved = 1;
        } else if (tr->params[id] != tr->params_target[id]) {
            tr->params[id] +=
                (tr->params_target[id] - tr->params[id]) * PARAM_SMOOTH;
#if PLAY
            if (fast_fabsf(tr->params_target[id] - tr->params[id]) <=
                tr->param_eps[id]) {
                tr->params[id] = tr->params_target[id];
                tr->param_dirty_mask &= ~bit;
            } else {
                moving = 1;
            }
#else
            if (tr->params[id] != tr->params_target[id]) moving = 1;
            else tr->param_dirty_mask &= ~bit;
#endif
            synth_moved = 1;
        } else {
            tr->param_dirty_mask &= ~bit;
        }
    }

    if (tr->volume != tr->volume_target) {
        tr->volume += (tr->volume_target - tr->volume) * PARAM_SMOOTH;
#if PLAY
        if (fast_fabsf(tr->volume_target - tr->volume) <= 1.0e-5f)
            tr->volume = tr->volume_target;
        else
            moving = 1;
#else
        if (tr->volume != tr->volume_target) moving = 1;
#endif
        e->gain_dirty[tr - e->tracks] = 1;
    }
    if (tr->pan != tr->pan_target) {
        tr->pan += (tr->pan_target - tr->pan) * PARAM_SMOOTH;
#if PLAY
        if (fast_fabsf(tr->pan_target - tr->pan) <= 1.0e-5f)
            tr->pan = tr->pan_target;
        else
            moving = 1;
#else
        if (tr->pan != tr->pan_target) moving = 1;
#endif
        e->gain_dirty[tr - e->tracks] = 1;
    }
    if (tr->mod_on) synth_moved = 1;
    if (synth_moved) {
        /* Rebuild the per-track coefficient cache after any synth param move.
         * Volume and pan changes do not touch the engine parameter cache. */
        if (vt->track_prepare)
            vt->track_prepare(tr->track_state,
                              tr->mod_on ? tr->params_eff : tr->params,
                              e->sample_rate);
    }
    if (out_synth_moved) *out_synth_moved = synth_moved;
    return moving;
}

ENGINE_RAMCODE static void track_target_gain(engine_track_t *tr, float *left,
                              float *right)
{
    /* Pan and volume rarely move: the two square roots run only when they
     * do (same result as computing them every block). */
    {
        float vol = dsp_clampf(tr->volume + tr->mod_volume, 0.0f, 1.0f);
        float key = dsp_clampf(tr->pan + tr->mod_pan, -1.0f, 1.0f);
        if (key != tr->gain_pan_ep || vol != tr->gain_vol_ep) {
            tr->gain_l_c = fast_sqrtf(0.5f * (1.0f - key)) * vol;
            tr->gain_r_c = fast_sqrtf(0.5f * (1.0f + key)) * vol;
            tr->gain_pan_ep = key;
            tr->gain_vol_ep = vol;
        }
    }
    *left = tr->gain_l_c;
    *right = tr->gain_r_c;
}

ENGINE_RAMCODE static void master_block(engine_t *e, float *left, float *right, uint32_t n,
                         int clip)
{
    uint32_t i;

    if (!clip) {
        /* Raw path (the board app: its final hard clip owns the peaks).  The
         * peak only feeds the level meter, so every 4th frame is enough and
         * the samples are not touched. */
        float pk = e->pre_peak;

        for (i = 0; i < n; i += 4) {
            float pa = fast_fabsf(left[i]);
            float pb = fast_fabsf(right[i]);

            if (pa > pk) pk = pa;
            if (pb > pk) pk = pb;
        }
        e->pre_peak = pk;
        e->post_peak = pk;
        return;
    }
    for (i = 0; i < n; i++) {
        float a = left[i];
        float b = right[i];
        float pa = fast_fabsf(a);
        float pb = fast_fabsf(b);
        float peak = (pa > pb) ? pa : pb;

        if (peak > e->pre_peak) e->pre_peak = peak;

        if (clip) {
#if !PLAY
            a = dsp_flushf(a);
            b = dsp_flushf(b);
            if (!isfinite(a)) {
                e->nonfinite++;
                a = 0.0f;
            }
            if (!isfinite(b)) {
                e->nonfinite++;
                b = 0.0f;
            }
#endif
            a = dsp_softclip(a);
            b = dsp_softclip(b);
            pa = fast_fabsf(a);
            pb = fast_fabsf(b);
            peak = (pa > pb) ? pa : pb;
            if (peak > e->post_peak) e->post_peak = peak;
        } else {
            e->post_peak = e->pre_peak;
        }

        left[i] = a;
        right[i] = b;
    }
}

static float s_render_bus[ENGINE_MAX_TRACKS][ENGINE_BLOCK_FRAMES];
static uint32_t s_render_used_mask;

ENGINE_RAMCODE const float *engine_render_bus(int track)
{
    if (track < 0 || track >= ENGINE_MAX_TRACKS) return NULL;
    if (!(s_render_used_mask & (1u << (unsigned)track))) return NULL;
    return s_render_bus[track];
}

ENGINE_RAMCODE static void render_block(engine_t *e, float *left, float *right, uint32_t n,
                         int clip)
{
    int t;
    float (*bus)[ENGINE_BLOCK_FRAMES] = s_render_bus;
    float target_l[ENGINE_MAX_TRACKS];
    float target_r[ENGINE_MAX_TRACKS];
    uint32_t used_mask = 0u;
    uint32_t finish_mask[4] = { 0u, 0u, 0u, 0u };
    int any_finish = 0;
    int i;
    uint32_t k;

    /* One MOD evaluation per 32-frame block, before any voice renders.  No
     * hook (or no pins) means the old path is untouched. */
    if (e->block_hook)
        e->block_hook(e->block_user, n);

    /* Mark the tracks that actually have a voice, clear only their buses,
     * and update gain only when its target moved.  The per-track render
     * count is maintained at note-on, steal and finish, so no 64-slot scan
     * is needed here. */
    for (t = 0; t < ENGINE_MAX_TRACKS; t++) {
        engine_track_t *tr = &e->tracks[t];

        /* A modulated track refreshes its overlay and coefficient cache every
         * block; a quiet track keeps the old dirty-only path and is
         * bit-identical to a build without MOD. */
        if (tr->mod_on) e->params_dirty[t] = 1;
        if (e->params_dirty[t]) {
            int synth_moved = 0;
            if (!track_update(e, tr, &synth_moved)) e->params_dirty[t] = 0;
            if (synth_moved) tr->param_epoch++;
        }
        if (tr->render_active) {
            float *b = bus[t];
            uint32_t k4 = n & ~3u;

            used_mask |= (1u << (unsigned)t);
            if (__builtin_expect(
                    e->gain_dirty[t] || tr->mod_on, 0)) {
                track_target_gain(tr, &target_l[t], &target_r[t]);
                e->gain_dirty[t] = 0;
            } else {
                target_l[t] = tr->gain_l;
                target_r[t] = tr->gain_r;
            }
            for (k = 0; k < k4; k += 4) {
                b[k] = 0.0f;
                b[k + 1] = 0.0f;
                b[k + 2] = 0.0f;
                b[k + 3] = 0.0f;
            }
            for (; k < n; k++) b[k] = 0.0f;
        }
    }

    for (i = 0; i < 4; i++) {
        uint32_t m = e->active_mask[i];

        while (m) {
            int b = __builtin_ctz(m);
            int vi = i * 32 + b;
            engine_voice_t *v = &e->voices[vi];
            const engine_vtable_t *vt;
            const float *vp;
            engine_render_fn render;
            float *track_bus;

            int vdone;
            uint32_t epoch;

            m &= m - 1u;
            t = v->render_track;
            vt = v->vt;
            vp = voice_params(e, v);
            if (__builtin_expect(v->cents_blocks != 0u, 0))
                voice_pitch_block(v);
            track_bus = bus[t];
            epoch = v->use_snapshot ? 0xFFFFFFFFu
                                    : e->tracks[t].param_epoch;

            if (vt->render_voice) {
                if (v->fade > 0.0f) {
                    float tmp[ENGINE_BLOCK_FRAMES];
                    float g = v->fade;

                    for (k = 0; k < n; k++) tmp[k] = 0.0f;
                    vdone = vt->render_voice(v->state, tmp, n, vp, epoch);
                    for (k = 0; k < n; k++) {
                        track_bus[k] += tmp[k] * ((g > 0.0f) ? g : 0.0f);
                        g -= v->fade_step;
                    }
                    v->fade -= v->fade_step * (float)n;
                    if (v->fade <= 0.0f || vdone) {
                        finish_mask[i] |= (1u << (unsigned)b);
                        any_finish = 1;
                    }
                } else {
                    vdone = vt->render_voice(v->state, track_bus, n, vp,
                                             epoch);
                    if (vdone) {
                        finish_mask[i] |= (1u << (unsigned)b);
                        any_finish = 1;
                    }
                }
            } else {
                if (vt->prepare_ep)
                    vt->prepare_ep(v->state, n, vp, epoch);
                else if (vt->prepare)
                    vt->prepare(v->state, n, vp);
                render = vt->select_render ? vt->select_render(v->state)
                                           : vt->render_block;

                if (v->fade > 0.0f) {
                    float tmp[ENGINE_BLOCK_FRAMES];
                    float g = v->fade;

                    for (k = 0; k < n; k++) tmp[k] = 0.0f;
                    render(v->state, tmp, n, vp);
                    for (k = 0; k < n; k++) {
                        track_bus[k] += tmp[k] * ((g > 0.0f) ? g : 0.0f);
                        g -= v->fade_step;
                    }
                    v->fade -= v->fade_step * (float)n;
                    if (v->fade <= 0.0f || vt->done(v->state)) {
                        finish_mask[i] |= (1u << (unsigned)b);
                        any_finish = 1;
                    }
                } else {
                    /* Render straight into the track bus: no tmp, no copy. */
                    render(v->state, track_bus, n, vp);
                    if (vt->done(v->state)) {
                        finish_mask[i] |= (1u << (unsigned)b);
                        any_finish = 1;
                    }
                }
            }
        }
    }

    if (used_mask) {
        uint32_t fm = used_mask;
        uint32_t um = used_mask;

        /* FILTER page: run all active tracks before bus_mix so external
         * sidechain taps via engine_render_bus() see post-filter audio
         * regardless of track order. */
        while (fm) {
            int ft = __builtin_ctz(fm);

            fm &= fm - 1u;
            dsp_filter_process(&e->tracks[ft].filt, bus[ft], n);
        }

        s_render_used_mask = used_mask;
        while (um) {
            engine_track_t *tr;
            const float *b;
            float gl, gr, tl, tr_g;

            t = __builtin_ctz(um);
            um &= um - 1u;
            tr = &e->tracks[t];

            b = bus[t];
            gl = tr->gain_l;
            gr = tr->gain_r;
            tl = target_l[t];
            tr_g = target_r[t];

            if (e->bus_mix) {
                /* FX tap and dry mix fused: the bus is read once. */
                float inv_n = (n == ENGINE_BLOCK_FRAMES) ? (1.0f / (float)ENGINE_BLOCK_FRAMES) : (1.0f / (float)n);

                e->bus_mix(e->bus_user, t, bus[t], left, right, n,
                           gl, gr, (tl - gl) * inv_n, (tr_g - gr) * inv_n);
                tr->gain_l = tl;
                tr->gain_r = tr_g;
                continue;
            }
            if (e->bus_tap)
                e->bus_tap(e->bus_user, t, bus[t], n);
            if (gl == tl && gr == tr_g) {
                uint32_t k4 = n & ~3u;

                for (k = 0; k < k4; k += 4) {
                    float s0 = b[k];
                    float s1 = b[k + 1];
                    float s2 = b[k + 2];
                    float s3 = b[k + 3];

                    left[k] += s0 * gl;
                    right[k] += s0 * gr;
                    left[k + 1] += s1 * gl;
                    right[k + 1] += s1 * gr;
                    left[k + 2] += s2 * gl;
                    right[k + 2] += s2 * gr;
                    left[k + 3] += s3 * gl;
                    right[k + 3] += s3 * gr;
                }
                for (; k < n; k++) {
                    float s = b[k];

                    left[k] += s * gl;
                    right[k] += s * gr;
                }
            } else {
                float inv_n = (n == ENGINE_BLOCK_FRAMES) ? (1.0f / (float)ENGINE_BLOCK_FRAMES) : (1.0f / (float)n);
                float dl = (tl - gl) * inv_n;
                float dr = (tr_g - gr) * inv_n;

                for (k = 0; k < n; k++) {
                    float s = b[k];

                    left[k] += s * gl;
                    right[k] += s * gr;
                    gl += dl;
                    gr += dr;
                }
                tr->gain_l = tl;
                tr->gain_r = tr_g;
            }
        }
        s_render_used_mask = 0u;
    }

    if (__builtin_expect(any_finish != 0, 0)) {
        for (i = 0; i < 4; i++) {
            uint32_t fm = finish_mask[i];

            while (fm) {
                int b = __builtin_ctz(fm);

                fm &= fm - 1u;
                voice_finish(e, &e->voices[i * 32 + b]);
            }
        }
    }

    if (!used_mask) {
        e->pre_peak = 0.0f;
        e->post_peak = 0.0f;
        return;
    }
    master_block(e, left, right, n, clip);
}

ENGINE_RAMCODE static void render_internal(engine_t *e, float *left, float *right,
                            size_t frames, int clip)
{
    size_t done = 0;

    if (!e || !left || !right) return;
    /* The callback contract is "write the block", not "add to it".  libplay's
     * hal_audio.c reuses the same static buffers for every callback.  Use a
     * plain loop: memset is a flash veneer call from .ramfunc. */
    {
        size_t i = 0;
        size_t f4 = frames & ~(size_t)3u;

        for (; i < f4; i += 4) {
            left[i] = 0.0f;
            right[i] = 0.0f;
            left[i + 1] = 0.0f;
            right[i + 1] = 0.0f;
            left[i + 2] = 0.0f;
            right[i + 2] = 0.0f;
            left[i + 3] = 0.0f;
            right[i + 3] = 0.0f;
        }
        for (; i < frames; i++) {
            left[i] = 0.0f;
            right[i] = 0.0f;
        }
    }
    e->pre_peak = 0.0f;
    e->post_peak = 0.0f;

#if PLAY
    /* Silent tracks do no per-track work.  A dirty track still needs its
     * coefficient/gain pass so the next note starts from the right state. */
    if (!any_render_voice(e) && !any_track_dirty(e)) {
        e->frames += (uint32_t)frames;
        return;
    }
#endif

    while (done < frames) {
        uint32_t n = (uint32_t)(frames - done);
        if (n > ENGINE_BLOCK_FRAMES) n = ENGINE_BLOCK_FRAMES;
        render_block(e, left + done, right + done, n, clip);
        done += n;
    }
    e->frames += (uint32_t)frames;
}

ENGINE_RAMFUNC void engine_render(engine_t *e, float *left, float *right, size_t frames)
{
    render_internal(e, left, right, frames, 1);
}

ENGINE_RAMFUNC void engine_render_raw(engine_t *e, float *left, float *right, size_t frames)
{
    render_internal(e, left, right, frames, 0);
}

int engine_active_voices(const engine_t *e)
{
    return e ? (int)e->active_voices : 0;
}

uint32_t engine_budget_used(const engine_t *e)
{
    return e ? e->budget_used : 0;
}

int engine_used_voices(const engine_t *e)
{
    if (!e) return 0;
    return __builtin_popcount(e->active_mask[0]) +
           __builtin_popcount(e->active_mask[1]) +
           __builtin_popcount(e->active_mask[2]) +
           __builtin_popcount(e->active_mask[3]);
}

int engine_track_active(const engine_t *e, int track)
{
    if (!e || !track_ok(track)) return 0;
    return (int)e->tracks[track].active;
}

int engine_note_active(const engine_t *e, int track, int note)
{
    int i;
    if (!e || !track_ok(track)) return 0;
    for (i = 0; i < (int)e->max_voices; i++) {
        const engine_voice_t *v = &e->voices[i];
        if (!v->active || v->retiring || v->owner != track) continue;
        if (v->pending) {
            if ((int)v->pending_note == note) return 1;
        } else if ((int)v->note == note) {
            return 1;
        }
    }
    return 0;
}

float engine_last_post_peak(const engine_t *e)
{
    return e ? e->post_peak : 0.0f;
}

int engine_track_siblings(const void *voice_state, engine_voice_t **out, int max)
{
    if (!voice_state || !out || max <= 0) return 0;

    const engine_voice_t *ev = (const engine_voice_t *)(
        (const char *)voice_state - offsetof(engine_voice_t, state));
    engine_t *e = ev->engine;
    if (!e) return 0;
    if (ev < &e->voices[0] || ev >= &e->voices[ENGINE_MAX_VOICES]) return 0;

    int count = 0;
    for (uint32_t i = 0; i < e->max_voices && count < max; i++) {
        engine_voice_t *other = &e->voices[i];
        if (other == ev) continue;
        if (!other->active || other->retiring) continue;
        if (other->vt != ev->vt) continue;
        if (other->render_track != ev->render_track) continue;
        out[count++] = other;
    }
    return count;
}
