#ifndef COMPOSER_FW_UPDATE_H
#define COMPOSER_FW_UPDATE_H

/* Moth's SD-card firmware picker and staging policy. moth-sdk validates the
 * MK66 PPF image contract (fw_image_k66.h) and owns the FTFE flash writer
 * (hal_flash_k66.h). RT/Play+ updates remain unavailable pending a verified
 * bootloader and recovery contract. */

#include <stddef.h>
#include <stdint.h>

#include "fw_image_k66.h"

#define FW_MAX_FILES 32

/* Board / simulator file picker and flash driver. */
typedef struct {
    char     name[16];       /* 8.3 display name */
    char     path[32];       /* full SD path (e.g. "/FIRMWARE/MOTH.PPF") */
    uint32_t size;           /* file size in bytes */
} fw_file_entry_t;

/* Scans /FIRMWARE (falling back to / if /FIRMWARE is missing or has no .PPF
 * files).  Returns number of .PPF entries stored (0..cap), or -1 if SD is
 * unavailable. */
int fw_update_scan(fw_file_entry_t *out, int cap, const char **dir_out);

/* Streams `path` from SD into the SDRAM staging buffer and validates it.
 * Calls `progress_cb(pct, user)` periodically (0..100). */
fw_err_t fw_update_stage_file(const char *path, fw_image_info_t *info,
                              void (*progress_cb)(int pct, void *user),
                              void *user);

/* Flashes the validated SDRAM staging buffer to MK66 internal flash
 * (0x00000000..0x000B0FFF), verifies it, and triggers a system reset.
 * Does not return on hardware.  In SIM_BUILD, returns 0 cleanly. */
int fw_update_flash_staged(void);

#endif /* COMPOSER_FW_UPDATE_H */
