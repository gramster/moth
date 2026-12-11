/* SPDX-License-Identifier: MIT */
/* Generate a real Moth project file for PlayEmu's SD integration gate.
 * This is the production persistence code, not the host UI simulator. */
#include "model/model.h"
#include <stdio.h>

static unsigned char image[1024 * 1024];

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: make_qemu_project OUTPUT\n");
        return 2;
    }
    proj_project_t *project = proj_get();
    proj_init(project);
    project->tempo = 137.0f;
    /* A short, self-contained wavetable phrase makes the QEMU card useful
     * for listening as well as SD and UI integration. No factory samples or
     * preset files are required. Press Play to hear it. */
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
    FILE *file = fopen(argv[1], "wb");
    if (!file) return 1;
    int ok = fwrite(image, 1, bytes, file) == bytes;
    ok &= fclose(file) == 0;
    if (!ok) return 1;
    printf("wrote %zu project bytes to %s\n", bytes, argv[1]);
    return 0;
}
