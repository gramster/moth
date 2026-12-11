#ifndef COMPOSER_FW_UPDATE_H
#define COMPOSER_FW_UPDATE_H

/* On-device SD card firmware updater (.ppf Intel HEX -> MK66 FTFE flash).
 *
 * Supports both Moth (libplay) and official Polyend Play (MK66) .ppf images:
 *   - Parses Intel HEX in a streaming pass into a 0xB1000 SDRAM staging buffer.
 *   - Accepts records in 0x00000000..0x000B0FFF (MK66 application window).
 *   - Ignores records in 0x60000000..0x60FFFFFF (Play Rev 2 / Play+ FlexSPI
 *     region present in universal official Polyend .ppf packages) after
 *     verifying their Intel HEX checksums.
 *   - Refuses any record outside those two ranges (so the MK66 bootloader
 *     above 0xB1000 is never addressed).
 *   - Validates the full MK66 bootloader contract (SP, Thumb reset vector,
 *     vector table, exact FTFE flash-config field at 0x400..0x40F) before
 *     touching flash.
 *   - Identifies Moth images via the libplay CRC32 app_id at 0x410 and
 *     official Polyend Play images via the MK66 contract.
 *   - On hardware, steps down from HSRUN (180 MHz) to RUN (90 MHz), executes
 *     FTFE Erase Sector / Program Phrase strictly from SRAM with interrupts
 *     and DMA stopped, verifies flash against SDRAM, and resets via AIRCR.
 */

#include <stddef.h>
#include <stdint.h>

#define FW_APP_WINDOW   0x000B1000u
#define FW_SECTOR_SIZE  0x00001000u
#define FW_APP_ID_OFF   0x00000410u
#define FW_FCFG_OFF     0x00000400u
#define FW_RT1062_BASE  0x60000000u
#define FW_RT1062_END   0x61000000u
#define FW_MAX_FILES    32

typedef enum {
    FW_OK = 0,
    FW_ERR_IO,
    FW_ERR_SYNTAX,
    FW_ERR_CHECKSUM,
    FW_ERR_NO_EOF,
    FW_ERR_BAD_ADDR,
    FW_ERR_NO_MK66,
    FW_ERR_BAD_SP,
    FW_ERR_BAD_RESET,
    FW_ERR_BAD_FCFG,
    FW_ERR_BAD_VECT,
    FW_ERR_FLASH,
    FW_ERR_UNSUPPORTED
} fw_err_t;

typedef enum {
    FW_KIND_NONE = 0,
    FW_KIND_MOTH,
    FW_KIND_OFFICIAL
} fw_kind_t;

typedef struct {
    fw_kind_t kind;
    uint32_t  mk66_bytes;    /* bytes written inside 0x0..0xB0FFF */
    uint32_t  mk66_max_addr; /* highest address + 1 inside 0x0..0xB0FFF */
    uint32_t  sp;
    uint32_t  reset_vec;
    uint32_t  app_id;        /* valid libplay CRC32 when kind == FW_KIND_MOTH */
    uint8_t   has_rt1062;    /* 1 if universal .ppf also carried 0x60000000+ */
} fw_image_info_t;

typedef struct {
    uint8_t  *dst;           /* FW_APP_WINDOW bytes, pre-filled with 0xFF */
    uint32_t  ext_addr;      /* upper address from type 02 / 04 records */
    uint32_t  mk66_bytes;
    uint32_t  mk66_max_addr;
    uint8_t   has_rt1062;
    uint8_t   eof_seen;
    fw_err_t  err;
    char      line[128];
    uint8_t   line_len;
} fw_ppf_parser_t;

/* Pure C streaming Intel HEX parser & MK66 contract validator (host-testable). */
void     fw_ppf_init(fw_ppf_parser_t *p, uint8_t *dst_window);
fw_err_t fw_ppf_feed(fw_ppf_parser_t *p, const uint8_t *buf, size_t len);
fw_err_t fw_ppf_finish(fw_ppf_parser_t *p, fw_image_info_t *out);
const char *fw_err_str(fw_err_t err);
uint32_t fw_crc32_app_id(const uint8_t *window);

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
