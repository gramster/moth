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
