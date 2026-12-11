/* Session persistence.  See model/session_file.h for the format. */

#include "model/session_file.h"
#include "rt/tempo.h"

#include <string.h>

#include "model/project.h"
#include "seq/lane.h"

#if defined(__arm__)
#define SES_FILE_SDRAM __attribute__((section(".session_bss"), aligned(16)))
#else
#define SES_FILE_SDRAM __attribute__((aligned(16)))
#endif

/* One clip record staging buffer: descriptor + 16 sparse pages. */
static uint8_t s_clip_rec[16 + sizeof(ses_clip_t) +
                          SES_MAX_PAGES * (2u + 16u + sizeof(seq_lane_step_t) * 128u)]
    SES_FILE_SDRAM;

_Static_assert(sizeof(seq_lane_step_t) == 14, "cell is the file cell");

/* ---- little-endian field helpers --------------------------------------- */

static void put16(uint8_t **p, uint16_t v)
{
    (*p)[0] = (uint8_t)(v & 0xFFu);
    (*p)[1] = (uint8_t)((v >> 8) & 0xFFu);
    *p += 2;
}

static void put32(uint8_t **p, uint32_t v)
{
    (*p)[0] = (uint8_t)(v & 0xFFu);
    (*p)[1] = (uint8_t)((v >> 8) & 0xFFu);
    (*p)[2] = (uint8_t)((v >> 16) & 0xFFu);
    (*p)[3] = (uint8_t)((v >> 24) & 0xFFu);
    *p += 4;
}

static void putf(uint8_t **p, float v)
{
    uint32_t u;

    memcpy(&u, &v, sizeof u);
    put32(p, u);
}

static uint16_t get16(const uint8_t **p)
{
    uint16_t v = (uint16_t)((*p)[0] | ((uint16_t)(*p)[1] << 8));

    *p += 2;
    return v;
}

static uint32_t get32(const uint8_t **p)
{
    uint32_t v = (uint32_t)(*p)[0] | ((uint32_t)(*p)[1] << 8) |
                 ((uint32_t)(*p)[2] << 16) | ((uint32_t)(*p)[3] << 24);

    *p += 4;
    return v;
}

static float getf(const uint8_t **p)
{
    uint32_t u = get32(p);
    float v;

    memcpy(&v, &u, sizeof v);
    return v;
}

/* ---- clip record -------------------------------------------------------- */

static int cell_is_default(const seq_lane_step_t *c)
{
    seq_lane_step_t d;

    seq_lane_defaults(&d);
    return memcmp(c, &d, sizeof d) == 0;
}

/* Serialise the clip at `clip` into s_clip_rec; returns the record length or
 * 0 when the clip is empty.  Deterministic: page/cell order is index order. */
static size_t clip_record(const ses_bank_t *b, int clip)
{
    const ses_clip_t *c = &b->clip[clip];
    uint8_t *p = s_clip_rec;
    uint16_t page;

    if (!c->used || c->first_page == 0xFFFFu) return 0u;
    put16(&p, (uint16_t)clip);
    put16(&p, (uint16_t)c->pages);
    put16(&p, c->steps);
    put16(&p, c->seed);
    put16(&p, (uint16_t)c->patch);
    put16(&p, (uint16_t)c->autom);
    *p++ = c->zoom;
    *p++ = c->playhead;
    *p++ = c->end_mode;
    *p++ = c->used;
    for (page = 0; page < c->pages; page++) {
        const seq_lane_page_t *pg;
        uint8_t *count_at;
        uint16_t bitmap_at;
        int lane, step, n = 0;
        uint8_t bits[16];

        if ((int)c->first_page + page >= SES_POOL_PAGES) break;
        pg = &b->page[c->first_page + page];
        count_at = p;
        put16(&p, 0u);
        bitmap_at = (uint16_t)(p - s_clip_rec);
        memset(bits, 0, sizeof bits);
        p += 16;
        for (lane = 0; lane < SEQ_LANE_COUNT; lane++) {
            for (step = 0; step < SES_STEPS_PER_PAGE; step++) {
                const seq_lane_step_t *cell = &pg->cell[lane][step];
                int idx = lane * SES_STEPS_PER_PAGE + step;

                if (cell_is_default(cell)) continue;
                bits[idx >> 3] |= (uint8_t)(1u << (idx & 7));
                memcpy(p, cell, sizeof *cell);
                p += sizeof *cell;
                n++;
            }
        }
        memcpy(s_clip_rec + bitmap_at, bits, sizeof bits);
        {
            uint8_t *q = count_at;

            put16(&q, (uint16_t)n);
        }
    }
    return (size_t)(p - s_clip_rec);
}

/* Load one clip record into `b`; returns SES_OK or an error.  Every index is
 * checked; a short or inconsistent record is rejected whole. */
static int clip_read(ses_bank_t *b, const uint8_t *data, size_t size)
{
    const uint8_t *p = data;
    int clip, i;
    uint16_t pages;
    ses_clip_t d;
    uint32_t rc;

    if (!data || size < 16u) return SES_ERR_ARG;
    memset(&d, 0, sizeof d);
    clip = get16(&p);
    pages = get16(&p);
    d.steps = get16(&p);
    d.seed = get16(&p);
    d.patch = (int16_t)get16(&p);
    d.autom = (int16_t)get16(&p);
    d.zoom = *p++;
    d.playhead = *p++;
    d.end_mode = *p++;
    d.used = *p++;
    if (clip < 0 || clip >= SES_CLIPS) return SES_ERR_ARG;
    if (d.steps < 1u || d.steps > SES_MAX_STEPS) return SES_ERR_ARG;
    if (d.zoom >= SEQ_LANE_ZOOM_COUNT || d.playhead >= SEQ_PH_COUNT)
        return SES_ERR_ARG;
    if (d.end_mode > SES_CLIP_STOP) return SES_ERR_ARG;
    if (d.patch < SES_NONE || d.patch >= SES_PATCH_SLOTS) d.patch = SES_NONE;
    if (d.autom < SES_NONE || d.autom >= SES_AUTO_SLOTS) d.autom = SES_NONE;
    pages = (uint16_t)((d.steps + SES_STEPS_PER_PAGE - 1) /
                       SES_STEPS_PER_PAGE);
    if (pages < 1u || pages > SES_MAX_PAGES) return SES_ERR_ARG;

    /* Replace any earlier copy of the same clip (a duplicated record). */
    if (b->clip[clip].used) ses_clip_free(b, clip);
    rc = (uint32_t)ses_clip_resize(b, clip, d.steps, d.zoom);
    if (rc != (uint32_t)SES_OK) return (int)rc;
    b->clip[clip].seed = d.seed;
    b->clip[clip].playhead = d.playhead;
    b->clip[clip].end_mode = d.end_mode;
    b->clip[clip].patch = d.patch;
    b->clip[clip].autom = d.autom;
    /* Default every cell first: the record only carries the differences. */
    {
        uint16_t pg;

        for (pg = 0; pg < pages; pg++) {
            seq_lane_page_t *page = &b->page[b->clip[clip].first_page + pg];
            int lane, step;

            for (lane = 0; lane < SEQ_LANE_COUNT; lane++)
                for (step = 0; step < SES_STEPS_PER_PAGE; step++)
                    seq_lane_defaults(&page->cell[lane][step]);
        }
    }
    for (i = 0; i < (int)pages; i++) {
        uint16_t n;
        const uint8_t *bits;
        uint8_t bitmap[16];
        int lane, step;

        if ((size_t)(p - data) + 18u > size) return SES_ERR_ARG;
        n = get16(&p);
        bits = p;
        memcpy(bitmap, bits, sizeof bitmap);
        p += 16;
        if ((size_t)(p - data) + (size_t)n * sizeof(seq_lane_step_t) > size)
            return SES_ERR_ARG;
        {
            uint16_t used = 0;

            for (lane = 0; lane < SEQ_LANE_COUNT; lane++) {
                for (step = 0; step < SES_STEPS_PER_PAGE; step++) {
                    int idx = lane * SES_STEPS_PER_PAGE + step;

                    if (!((bitmap[idx >> 3] >> (idx & 7)) & 1u)) continue;
                    if (used >= n ||
                        (size_t)(p - data) + sizeof(seq_lane_step_t) > size)
                        return SES_ERR_ARG;
                    {
                        seq_lane_step_t *cell = ses_clip_cell(b, clip, lane,
                                                             i * SES_STEPS_PER_PAGE
                                                             + step);

                        if (!cell) return SES_ERR_ARG;
                        memcpy(cell, p, sizeof *cell);
                        p += sizeof *cell;
                        used++;
                    }
                }
            }
        }
    }
    return SES_OK;
}

/* ---- bank header / tables ---------------------------------------------- */

static int write_bank_header(seq_persist_writer_t *w, uint32_t id,
                             const ses_bank_t *b)
{
    uint8_t buf[64];
    uint8_t *p = buf;
    int i;

    memset(buf, 0, sizeof buf);
    put32(&p, SES_FILE_VERSION);
    memcpy(p, b->name, SES_NAME_LEN);
    p += SES_NAME_LEN;
    putf(&p, b->bpm);
    for (i = 0; i < SES_TRACKS; i++) put16(&p, (uint16_t)b->live[i]);
    *p++ = b->live_dirty;
    *p++ = b->valid;
    return seq_persist_chunk(w, id, buf, (size_t)(p - buf));
}

static int read_bank_header(ses_bank_t *b, const uint8_t *data, size_t size)
{
    const uint8_t *p = data;
    int i;

    if (!data || size < 4u + SES_NAME_LEN + 4u + SES_TRACKS * 2u)
        return SES_ERR_ARG;
    if (get32(&p) != SES_FILE_VERSION) return SES_ERR_ARG;
    memcpy(b->name, p, SES_NAME_LEN);
    b->name[SES_NAME_LEN - 1] = '\0';
    p += SES_NAME_LEN;
    b->bpm = getf(&p);
    if (!moth_tempo_valid(b->bpm)) b->bpm = 120.0f;
    for (i = 0; i < SES_TRACKS; i++) {
        int16_t v = (int16_t)get16(&p);

        b->live[i] = (v == SES_NONE) ? SES_NONE
                    : (v >= 0 && v < SES_CLIPS_PER_TRACK) ? v : SES_NONE;
    }
    b->live_dirty = (size > (size_t)(p - data)) ? *p++ : 0u;
    b->valid = (size > (size_t)(p - data)) ? *p : 1u;
    /* A loaded bank is authoritative: never inject the fresh-project clips. */
    b->defaults = 1u;
    return SES_OK;
}

static int write_patterns(seq_persist_writer_t *w, uint32_t id,
                          const ses_bank_t *b)
{
    uint8_t buf[SES_PATTERNS * (SES_TRACKS * 2 + 4)];
    uint8_t *p = buf;
    int i, t;

    for (i = 0; i < SES_PATTERNS; i++) {
        for (t = 0; t < SES_TRACKS; t++)
            put16(&p, (uint16_t)b->pat[i].clip[t]);
        *p++ = b->pat[i].len_mode;
        *p++ = b->pat[i].anchor_trk;
        *p++ = b->pat[i].used;
        *p++ = 0u;
    }
    return seq_persist_chunk(w, id, buf, (size_t)(p - buf));
}

static int read_patterns(ses_bank_t *b, const uint8_t *data, size_t size)
{
    const uint8_t *p = data;
    int i, t;

    if (!data || size < SES_PATTERNS * (SES_TRACKS * 2 + 4)) return SES_ERR_ARG;
    for (i = 0; i < SES_PATTERNS; i++) {
        ses_pattern_t *pat = &b->pat[i];

        for (t = 0; t < SES_TRACKS; t++) {
            int16_t v = (int16_t)get16(&p);

            pat->clip[t] = (v >= 0 && v < SES_CLIPS_PER_TRACK) ? v : SES_NONE;
        }
        pat->len_mode = *p++;
        pat->anchor_trk = *p++;
        pat->used = *p++;
        p++;                                /* pad */
        if (pat->len_mode > SES_LEN_ANCHOR) pat->len_mode = SES_LEN_LONGEST;
        if (pat->anchor_trk >= SES_TRACKS) pat->anchor_trk = 0u;
        pat->pad = 0u;
    }
    return SES_OK;
}

static int write_slots(seq_persist_writer_t *w, uint32_t id,
                       const ses_bank_t *b)
{
    uint8_t buf[SES_SLOTS * 4];
    uint8_t *p = buf;
    int i;

    for (i = 0; i < SES_SLOTS; i++) {
        put16(&p, (uint16_t)b->slot[i].pat);
        *p++ = b->slot[i].reps;
        *p++ = 0u;
    }
    return seq_persist_chunk(w, id, buf, (size_t)(p - buf));
}

static int read_slots(ses_bank_t *b, const uint8_t *data, size_t size)
{
    const uint8_t *p = data;
    int i;

    if (!data || size < SES_SLOTS * 4) return SES_ERR_ARG;
    for (i = 0; i < SES_SLOTS; i++) {
        int16_t pat = (int16_t)get16(&p);
        uint8_t reps = *p++;

        p++;
        b->slot[i].pat = (pat >= 0 && pat < SES_PATTERNS) ? pat : SES_NONE;
        b->slot[i].reps = (reps == SES_REPS_INF || (reps >= 1u && reps <= 32u))
                          ? reps : 1u;
    }
    return SES_OK;
}

static int write_patches(seq_persist_writer_t *w, uint32_t id,
                         const ses_bank_t *b)
{
    uint8_t buf[SES_PATCH_SLOTS * (4u + SES_PATCH_PARAMS * 4u)];
    uint8_t *p = buf;
    int i, k;

    for (i = 0; i < SES_PATCH_SLOTS; i++) {
        const ses_patch_t *s = &b->patch[i];

        *p++ = s->used;
        *p++ = s->engine;
        *p++ = s->ins;
        *p++ = s->count;
        for (k = 0; k < SES_PATCH_PARAMS; k++) putf(&p, s->v[k]);
    }
    return seq_persist_chunk(w, id, buf, (size_t)(p - buf));
}

static int read_patches(ses_bank_t *b, const uint8_t *data, size_t size)
{
    const uint8_t *p = data;
    int i, k;

    if (!data || size < SES_PATCH_SLOTS * (4u + SES_PATCH_PARAMS * 4u))
        return SES_ERR_ARG;
    for (i = 0; i < SES_PATCH_SLOTS; i++) {
        ses_patch_t *s = &b->patch[i];

        s->used = *p++;
        s->engine = *p++;
        s->ins = *p++;
        s->count = *p++;
        if (s->count > SES_PATCH_PARAMS) s->count = SES_PATCH_PARAMS;
        for (k = 0; k < SES_PATCH_PARAMS; k++) s->v[k] = getf(&p);
    }
    return SES_OK;
}

static int write_automation(seq_persist_writer_t *w, uint32_t id,
                            const ses_bank_t *b)
{
    static uint8_t buf[4 + SES_AUTO_SLOTS *
                       (2u + 2u * (12u + SES_AUTO_EVENTS * 8u))]
        SES_FILE_SDRAM;
    uint8_t *p = buf;
    int i, k, n = 0;

    for (i = 0; i < SES_AUTO_SLOTS; i++) {
        const ses_auto_t *a = &b->auto_slot[i];

        if (!a->used) continue;
        put16(&p, (uint16_t)i);
        *p++ = a->mask;
        *p++ = 0u;
        for (k = 0; k < SES_AUTO_LANES; k++) {
            const ses_auto_lane_t *l = &a->lane[k];

            *p++ = l->used;
            *p++ = l->kind;
            /* The old STEP(0)/RAMP(1) byte now carries RES: 0 = default,
             * else res + 1, so an old file's 0 or 1 reads back as default. */
            *p++ = ses_file_res_byte(l->res);
            *p++ = 0u;
            put16(&p, l->addr);
            put16(&p, l->count);
            putf(&p, l->def);
            n++;
        }
        for (k = 0; k < SES_AUTO_LANES; k++) {
            const ses_auto_lane_t *l = &a->lane[k];
            int e, count = l->count;

            if (count > SES_AUTO_EVENTS) count = SES_AUTO_EVENTS;
            for (e = 0; e < SES_AUTO_EVENTS; e++) {
                put16(&p, e < count ? l->ev[e].tick : 0u);
                putf(&p, e < count ? l->ev[e].value : 0.0f);
            }
        }
        (void)n;
    }
    return seq_persist_chunk(w, id, buf, (size_t)(p - buf));
}

uint8_t ses_file_res_byte(uint8_t res)
{
    if (res < 1u || res > PROJ_LANE_RES_COUNT) return 0u;
    return (uint8_t)(res + 1u);
}

uint8_t ses_file_res_from_byte(uint8_t b)
{
    /* 0 and 1 are the retired STEP/RAMP values: the 1/16 default. */
    if (b <= 1u || b > PROJ_LANE_RES_COUNT + 1u) return 0u;
    return (uint8_t)(b - 1u);
}

static int read_automation(ses_bank_t *b, const uint8_t *data, size_t size)
{
    const uint8_t *p = data;
    const uint8_t *end = data + size;

    while (p + 4u <= end) {
        int idx = get16(&p);
        uint8_t mask = *p++;
        int k, e;

        p++;                            /* pad */
        if (idx < 0 || idx >= SES_AUTO_SLOTS) return SES_ERR_ARG;
        if (p + SES_AUTO_LANES * 12u > end) return SES_ERR_ARG;
        memset(&b->auto_slot[idx], 0, sizeof b->auto_slot[idx]);
        b->auto_slot[idx].used = 1u;
        b->auto_slot[idx].mask = mask;
        for (k = 0; k < SES_AUTO_LANES; k++) {
            ses_auto_lane_t *l = &b->auto_slot[idx].lane[k];

            l->used = *p++;
            l->kind = *p++;
            l->res = ses_file_res_from_byte(*p++);
            p++;
            l->addr = get16(&p);
            l->count = get16(&p);
            l->def = getf(&p);
            if (l->count > SES_AUTO_EVENTS) l->count = SES_AUTO_EVENTS;
            if (l->kind > PROJ_DEST_KIND_LAST) l->kind = PROJ_DEST_ENGINE;
            if (l->kind == PROJ_DEST_LANE_PITCH && l->addr > 7u) l->addr = 0u;
            /* The old "FILT CUT" destination (TRACK_FX 2) is the track
             * filter cutoff (TRACK_FX 16 + DSP_FILTER_CUTOFF = 16), so the
             * knob, bypass and record paths find the same lane. */
            if (l->kind == PROJ_DEST_TRACK_FX && l->addr == 2u) l->addr = 16u;
        }
        if (p + SES_AUTO_LANES * SES_AUTO_EVENTS * 6u > end) return SES_ERR_ARG;
        for (k = 0; k < SES_AUTO_LANES; k++) {
            ses_auto_lane_t *l = &b->auto_slot[idx].lane[k];

            for (e = 0; e < SES_AUTO_EVENTS; e++) {
                l->ev[e].tick = get16(&p);
                l->ev[e].value = getf(&p);
                if (!(l->ev[e].value >= 0.0f)) l->ev[e].value = 0.0f;
                if (l->ev[e].value > 1.0f) l->ev[e].value = 1.0f;
            }
        }
    }
    return SES_OK;
}

/* ---- transport ---------------------------------------------------------- */

static int write_transport(seq_persist_writer_t *w, const ses_t *s)
{
    uint8_t buf[48];
    uint8_t *p = buf;

    memset(buf, 0, sizeof buf);
    put32(&p, SES_FILE_VERSION);
    putf(&p, s->bpm);
    *p++ = s->active_deck & 1u;
    *p++ = s->tr.play_mode;
    *p++ = s->tr.swap_quant;
    *p++ = s->tr.pat_quant;
    *p++ = s->tr.tail_mode;
    *p++ = s->tr.tempo_sync;
    put16(&p, s->tr.loop_start);
    put16(&p, s->tr.loop_end);
    *p++ = s->tr.cue_slot;
    return seq_persist_chunk(w, SES_CHUNK_TRANSPORT, buf, (size_t)(p - buf));
}

static int read_transport(ses_t *s, const uint8_t *data, size_t size)
{
    const uint8_t *p = data;
    float bpm;

    if (!data || size < 4u + 4u + 6u + 4u + 1u) return SES_ERR_ARG;
    if (get32(&p) != SES_FILE_VERSION) return SES_ERR_ARG;
    bpm = getf(&p);
    if (!moth_tempo_valid(bpm)) bpm = 120.0f;
    s->bpm = bpm;
    s->tr.bpm_from = bpm;
    s->tr.bpm_to = bpm;
    s->tr.ramp_len = 0u;
    s->tr.ramp_pos = 0u;
    s->active_deck = (uint8_t)(*p++ & 1u);
    s->tr.play_mode = *p++;
    s->tr.swap_quant = *p++;
    s->tr.pat_quant = *p++;
    s->tr.tail_mode = *p++;
    s->tr.tempo_sync = *p++;
    s->tr.loop_start = get16(&p);
    s->tr.loop_end = get16(&p);
    s->tr.cue_slot = *p++;
    if (s->tr.play_mode > SES_PLAY_LOOP) s->tr.play_mode = SES_PLAY_SONG;
    if (s->tr.swap_quant > SES_QUANT_NOW) s->tr.swap_quant = SES_QUANT_BAR;
    if (s->tr.pat_quant > SES_PATQUANT_END)
        s->tr.pat_quant = SES_PATQUANT_END;
    if (s->tr.tail_mode > SES_TAIL_CUT) s->tr.tail_mode = SES_TAIL_RING;
    if (s->tr.tempo_sync > SES_SYNC_SONG) s->tr.tempo_sync = SES_SYNC_LOCK;
    if (s->tr.loop_start >= SES_SLOTS) s->tr.loop_start = 0u;
    if (s->tr.loop_end >= SES_SLOTS)
        s->tr.loop_end = (uint16_t)(SES_SLOTS - 1u);
    if (s->tr.loop_start > s->tr.loop_end) {
        uint16_t t = s->tr.loop_start;

        s->tr.loop_start = s->tr.loop_end;
        s->tr.loop_end = t;
    }
    if (s->tr.cue_slot >= SES_SLOTS) s->tr.cue_slot = 0u;
    return SES_OK;
}

/* ---- public writer ------------------------------------------------------ */

int ses_file_add_chunks(seq_persist_writer_t *w, const ses_t *s)
{
    static const uint32_t bank_id[2] = { SES_CHUNK_BANK_A, SES_CHUNK_BANK_B };
    static const uint32_t pat_id[2] = { SES_CHUNK_PAT_A, SES_CHUNK_PAT_B };
    static const uint32_t slot_id[2] = { SES_CHUNK_SLOT_A, SES_CHUNK_SLOT_B };
    static const uint32_t patch_id[2] = { SES_CHUNK_PATCH_A, SES_CHUNK_PATCH_B };
    static const uint32_t clip_id[2] = { SES_CHUNK_CLIP_A, SES_CHUNK_CLIP_B };
    static const uint32_t auto_id[2] = { SES_CHUNK_AUTO_A, SES_CHUNK_AUTO_B };
    int deck, clip;

    if (!w || !s) return -1;
    if (write_transport(w, s) != 0) return -1;
    for (deck = 0; deck < 2; deck++) {
        const ses_bank_t *b = &s->bank[deck];

        if (write_bank_header(w, bank_id[deck], b) != 0) return -1;
        if (write_patterns(w, pat_id[deck], b) != 0) return -1;
        if (write_slots(w, slot_id[deck], b) != 0) return -1;
        if (write_patches(w, patch_id[deck], b) != 0) return -1;
        if (write_automation(w, auto_id[deck], b) != 0) return -1;
        for (clip = 0; clip < SES_CLIPS; clip++) {
            size_t n = clip_record(b, clip);

            if (n == 0u) continue;
            if (seq_persist_chunk(w, clip_id[deck], s_clip_rec, n) != 0)
                return -1;
        }
    }
    return 0;
}

/* ---- public reader ------------------------------------------------------ */

int ses_file_read_chunk(ses_t *s, uint32_t id, const void *data, size_t size)
{
    if (!s) return -1;
    switch (id) {
    case SES_CHUNK_TRANSPORT:
        return read_transport(s, (const uint8_t *)data, size) == SES_OK ? 1 : -1;
    case SES_CHUNK_BANK_A:
        ses_bank_clear(&s->bank[0]);
        if (read_bank_header(&s->bank[0], (const uint8_t *)data, size)
            != SES_OK) return -1;
        s->bank[0].rev++;
        return 1;
    case SES_CHUNK_BANK_B:
        ses_bank_clear(&s->bank[1]);
        if (read_bank_header(&s->bank[1], (const uint8_t *)data, size)
            != SES_OK) return -1;
        s->bank[1].rev++;
        return 1;
    case SES_CHUNK_PAT_A:
        if (read_patterns(&s->bank[0], (const uint8_t *)data, size) != SES_OK)
            return -1;
        s->bank[0].rev++;
        return 1;
    case SES_CHUNK_PAT_B:
        if (read_patterns(&s->bank[1], (const uint8_t *)data, size) != SES_OK)
            return -1;
        s->bank[1].rev++;
        return 1;
    case SES_CHUNK_SLOT_A:
        if (read_slots(&s->bank[0], (const uint8_t *)data, size) != SES_OK)
            return -1;
        s->bank[0].rev++;
        return 1;
    case SES_CHUNK_SLOT_B:
        if (read_slots(&s->bank[1], (const uint8_t *)data, size) != SES_OK)
            return -1;
        s->bank[1].rev++;
        return 1;
    case SES_CHUNK_PATCH_A:
        if (read_patches(&s->bank[0], (const uint8_t *)data, size) != SES_OK)
            return -1;
        s->bank[0].rev++;
        return 1;
    case SES_CHUNK_PATCH_B:
        if (read_patches(&s->bank[1], (const uint8_t *)data, size) != SES_OK)
            return -1;
        s->bank[1].rev++;
        return 1;
    case SES_CHUNK_AUTO_A:
        if (read_automation(&s->bank[0], (const uint8_t *)data, size) != SES_OK)
            return -1;
        s->bank[0].rev++;
        return 1;
    case SES_CHUNK_AUTO_B:
        if (read_automation(&s->bank[1], (const uint8_t *)data, size) != SES_OK)
            return -1;
        s->bank[1].rev++;
        return 1;
    case SES_CHUNK_CLIP_A:
        if (clip_read(&s->bank[0], (const uint8_t *)data, size) != SES_OK)
            return -1;
        s->bank[0].rev++;
        return 1;
    case SES_CHUNK_CLIP_B:
        if (clip_read(&s->bank[1], (const uint8_t *)data, size) != SES_OK)
            return -1;
        s->bank[1].rev++;
        return 1;
    default:
        return 0;
    }
}

void ses_file_load_begin(ses_t *s)
{
    if (!s) return;
    ses_bank_clear(&s->bank[0]);
    ses_bank_clear(&s->bank[1]);
}

int ses_file_bank_begin(ses_bank_t *b, int deck)
{
    if (!b || (deck != 0 && deck != 1)) return SES_ERR_ARG;
    ses_bank_clear(b);
    b->valid = 0u;
    return SES_OK;
}

/* Minimal PSYN walker over s->bg_buf/bg_pos: one chunk per call. */
int ses_file_stream_step(ses_t *s, size_t max_bytes, int *done)
{
    const uint8_t *buf;
    size_t len, off, size;
    uint32_t id;
    int rc;

    (void)max_bytes;    /* one record per call bounds the work */
    if (!s || !done) return -1;
    if (!s->bg_buf || s->bg_len < SEQ_PERSIST_HEADER) return -1;
    buf = s->bg_buf;
    len = s->bg_len;
    off = s->bg_pos;
    if (off == 0u) {
        uint32_t magic = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
                         ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);

        if (magic != SEQ_PERSIST_MAGIC) return -1;
        off = SEQ_PERSIST_HEADER;
    }
    *done = 0;
    if (off + 8u > len) {
        *done = 1;
        return 0;
    }
    id = (uint32_t)buf[off] | ((uint32_t)buf[off + 1] << 8) |
         ((uint32_t)buf[off + 2] << 16) | ((uint32_t)buf[off + 3] << 24);
    size = (size_t)buf[off + 4] | ((size_t)buf[off + 5] << 8) |
           ((size_t)buf[off + 6] << 16) | ((size_t)buf[off + 7] << 24);
    off += 8u;
    if (off + size > len) return -1;
    s->bg_pos = (uint32_t)(off + ((size + 3u) & ~(size_t)3u));
    if (s->bg_pos > len) return -1;

    /* Only the standby bank is ever written.  The stream's SONG A records
     * become the standby deck's song; SONG B records are ignored, so a
     * caller streams exactly one song at a time. */
    {
        static const uint32_t ids[2][6] = {
            { SES_CHUNK_BANK_A, SES_CHUNK_PAT_A, SES_CHUNK_SLOT_A,
              SES_CHUNK_PATCH_A, SES_CHUNK_AUTO_A, SES_CHUNK_CLIP_A },
            { SES_CHUNK_BANK_B, SES_CHUNK_PAT_B, SES_CHUNK_SLOT_B,
              SES_CHUNK_PATCH_B, SES_CHUNK_AUTO_B, SES_CHUNK_CLIP_B }
        };
        int kind = -1, i;
        int deck = s->bg_deck & 1;
        ses_bank_t *b = &s->bank[deck];
        const uint8_t *data = buf + off;

        for (i = 0; i < 6; i++)
            if (id == ids[0][i]) kind = i;
        if (kind < 0) return 0;     /* SONG B or an unrelated chunk */
        rc = SES_OK;
        switch (kind) {
        case 0:
            ses_bank_clear(b);
            rc = read_bank_header(b, data, size);
            break;
        case 1: rc = read_patterns(b, data, size); break;
        case 2: rc = read_slots(b, data, size); break;
        case 3: rc = read_patches(b, data, size); break;
        case 4: rc = read_automation(b, data, size); break;
        case 5: rc = clip_read(b, data, size); break;
        default: break;
        }
        return rc == SES_OK ? 0 : -1;
    }
}
