#ifndef COMPOSER_FW_UPDATE_H
#define COMPOSER_FW_UPDATE_H

/* Moth's SD-card firmware picker and staging policy. The SDK owns board
 * selection, image validation, and installation. */

#include <stddef.h>
#include <stdint.h>

#include "hal_fw_update.h"

#define FW_MAX_FILES 32

/* Board / simulator file picker and flash driver. */
typedef struct {
    char     name[16];       /* 8.3 display name */
    char     path[32];       /* full SD path (e.g. "/FIRMWARE/MOTH.PPF") */
    uint32_t size;           /* file size in bytes */
} fw_file_entry_t;

/* Scans SD root and /FIRMWARE for the SDK-supported update extension.
 * Returns the number stored (0..cap), or -1 if SD is unavailable. */
int fw_update_scan(fw_file_entry_t *out, int cap, const char **dir_out);

/* Streams `path` from SD into the SDRAM staging buffer and validates it.
 * Calls `progress_cb(pct, user)` periodically (0..100). */
hal_fw_err_t fw_update_stage_file(const char *path, hal_fw_image_info_t *info,
                                  void (*progress_cb)(int pct, void *user),
                                  void *user);

/* Installs the SDK-validated image. On supported hardware, success resets. */
int fw_update_flash_staged(void);

#endif /* COMPOSER_FW_UPDATE_H */
