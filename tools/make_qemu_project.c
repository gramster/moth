/* SPDX-License-Identifier: MIT */
/* Generate a real Moth project file for PlayEmu's SD integration gate.
 * This is the production persistence code, not the host UI simulator. */
#include "model/model.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static unsigned char image[1024 * 1024];

static void put16(FILE *file, unsigned value)
{
    fputc(value & 255, file);
    fputc((value >> 8) & 255, file);
}

static void put32(FILE *file, unsigned value)
{
    put16(file, value);
    put16(file, value >> 16);
}

static int write_sample(const char *path)
{
    enum { rate = 44100, frames = 22050, data_bytes = frames * 2 };
    FILE *file = fopen(path, "wb");
    if (!file) return 1;
    fwrite("RIFF", 1, 4, file);
    put32(file, 36 + data_bytes);
    fwrite("WAVEfmt ", 1, 8, file);
    put32(file, 16);
    put16(file, 1);  /* PCM */
    put16(file, 1);  /* mono */
    put32(file, rate);
    put32(file, rate * 2);
    put16(file, 2);
    put16(file, 16);
    fwrite("data", 1, 4, file);
    put32(file, data_bytes);
    for (unsigned i = 0; i < frames; ++i) {
        /* A short, decaying 440 Hz note, independent of factory content. */
        double envelope = 1.0 - (double)i / frames;
        int sample = (int)(24000.0 * envelope * sin(2.0 * 3.141592653589793
                                                     * 440.0 * i / rate));
        put16(file, (unsigned)(uint16_t)sample);
    }
    return fclose(file) != 0;
}

int main(int argc, char **argv)
{
    int sample_mode = argc == 4 && strcmp(argv[1], "--sample") == 0;
    if (argc != 2 && !sample_mode) {
        fprintf(stderr, "usage: make_qemu_project [--sample] OUTPUT [WAV]\n");
        return 2;
    }
    proj_project_t *project = proj_get();
    proj_init(project);
    project->tempo = 137.0f;
    if (sample_mode) {
        int engine = engine_type_find("sample");
        if (engine < 0 || write_sample(argv[3])) return 1;
        project->track[0].type = (uint8_t)engine;
        project->track[0].engine = (uint8_t)engine;
        if (proj_track_set_sample(&project->track[0], "TONE.WAV", 0)) return 1;
    }
    /* Both cards have the same short phrase. The default uses a wavetable;
     * --sample uses the generated WAV. No factory content is required. */
    static const uint8_t notes[4] = {60, 64, 67, 72};
    proj_pattern_t *pattern = &project->track[0].pattern[0];
    for (unsigned i = 0; i < 4; ++i) {
        seq_lane_step_t *cell = seq_lane_cell(&pattern->lanes, 0, (int)i * 4);
        if (!cell) return 1;
        seq_lane_defaults(cell);
        cell->flags = SEQ_LANE_FLAG_ON;
        cell->note = notes[i];
        cell->velocity = 110;
        cell->length = 75;
        cell->chance = 100;
    }
    pattern->used = 1;
    size_t bytes = project_file_save(NULL, project, image, sizeof image);
    if (!bytes) return 1;
    const char *output = sample_mode ? argv[2] : argv[1];
    FILE *file = fopen(output, "wb");
    if (!file) return 1;
    int ok = fwrite(image, 1, bytes, file) == bytes;
    ok &= fclose(file) == 0;
    if (!ok) return 1;
    printf("wrote %zu project bytes to %s\n", bytes, output);
    return 0;
}
