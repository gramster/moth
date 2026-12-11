/* On-device SD card firmware updater (.ppf Intel HEX -> MK66 FTFE flash).
 * See fw_update.h for safety guarantees and memory rules. */

#include "fw_update.h"

#include <string.h>

#if !defined(LIBPLAY_BOARD_RT) && !defined(LIBPLAY_BOARD_PLUS)
#include "composer_internal.h"
#if defined(__arm__) && !defined(SIM_BUILD)
#include "hal_flash_k66.h"
_Static_assert(FW_APP_WINDOW == HAL_FLASH_APP_WINDOW, "K66 flash window mismatch");
_Static_assert(FW_SECTOR_SIZE == HAL_FLASH_SECTOR_SIZE, "K66 flash sector mismatch");
#endif
#endif

/* ========================================================================
 * Board / Simulator SD scanning, staging, and SRAM-resident FTFE flasher
 * ======================================================================== */
#if defined(LIBPLAY_BOARD_RT) || defined(LIBPLAY_BOARD_PLUS)

/* The K66 FTFE path must never be linked into an RT/Play+ image. The stock
 * FlexSPI update contract and recovery path have not been validated yet. */
int fw_update_scan(fw_file_entry_t *out, int cap, const char **dir_out)
{
    (void)out;
    (void)cap;
    if (dir_out) *dir_out = "";
    return 0;
}

fw_err_t fw_update_stage_file(const char *path, fw_image_info_t *info,
                              void (*progress_cb)(int pct, void *user),
                              void *user)
{
    (void)path;
    (void)info;
    (void)progress_cb;
    (void)user;
    return FW_ERR_UNSUPPORTED;
}

int fw_update_flash_staged(void) { return -1; }

#else

/* 708 KiB SDRAM staging buffer in unused tail of .project_bss (1.62 MiB free
 * between _eproject_bss and SAMPLE).  Never touches the user's project/samples
 * if validation fails or the user cancels. */
#if defined(__arm__)
static uint8_t s_fw_stage[FW_APP_WINDOW]
    __attribute__((section(".project_bss"), aligned(8)));
#else
static uint8_t s_fw_stage[FW_APP_WINDOW];
#endif

static uint8_t s_fw_staged_ok;

typedef struct {
    fw_file_entry_t *out;
    int              cap;
    int              count;
    const char      *dir;
} fw_scan_ctx_t;

static int has_ppf_ext(const char *name)
{
    size_t n = strlen(name);
    if (n < 5u) return 0;
    return name[n - 4u] == '.' &&
           (name[n - 3u] == 'P' || name[n - 3u] == 'p') &&
           (name[n - 2u] == 'P' || name[n - 2u] == 'p') &&
           (name[n - 1u] == 'F' || name[n - 1u] == 'f');
}

UI_SIZE static void fw_scan_cb(void *ctx, const fat32_entry_t *e)
{
    fw_scan_ctx_t *sc = (fw_scan_ctx_t *)ctx;
    fw_file_entry_t *dst;
    const char *nm = (const char *)e->name;

    if (sc->count >= sc->cap) return;
    if (e->attr & 0x10u) return;                /* skip directories */
    if (!has_ppf_ext(nm)) return;
    if (e->size < 1024u) return;

    dst = &sc->out[sc->count++];
    ui_snprintf(dst->name, sizeof dst->name, "%s", nm);
    if (sc->dir[0] == '/' && sc->dir[1] == '\0')
        ui_snprintf(dst->path, sizeof dst->path, "/%s", nm);
    else
        ui_snprintf(dst->path, sizeof dst->path, "%s/%s", sc->dir, nm);
    dst->size = e->size;
}

UI_SIZE int fw_update_scan(fw_file_entry_t *out, int cap, const char **dir_out)
{
    fw_scan_ctx_t sc;
    int root_rc, fw_rc;
    int root_count;

    if (!out || cap <= 0) return 0;
    if (g_fs.cluster_size == 0u) return -1;     /* SD not mounted */

    sc.out = out;
    sc.cap = cap;
    sc.count = 0;

    /* Scan SD root first (matches official Polyend Play), then /FIRMWARE so
     * .ppf files in either location are always found. */
    sc.dir = "/";
    root_rc = fat32_list(&g_fs, "/", fw_scan_cb, &sc);
    root_count = sc.count;

    sc.dir = "/FIRMWARE";
    fw_rc = fat32_list(&g_fs, "/FIRMWARE", fw_scan_cb, &sc);

    if (root_rc != 0 && fw_rc != 0) return -1;
    if (dir_out) {
        if (root_count > 0 && sc.count == root_count) *dir_out = "/";
        else if (root_count == 0 && sc.count > 0) *dir_out = "/FIRMWARE";
        else *dir_out = "/ & /FIRMWARE";
    }
    return sc.count;
}

UI_SIZE fw_err_t fw_update_stage_file(const char *path, fw_image_info_t *info,
                                      void (*progress_cb)(int pct, void *user),
                                      void *user)
{
    fat32_file_t f;
    fw_ppf_parser_t parser;
    uint8_t chunk[512];
    uint32_t total = 0u;
    int last_pct = -1;
    fw_err_t err;

    s_fw_staged_ok = 0u;
    if (!path || g_fs.cluster_size == 0u) return FW_ERR_IO;
    if (fat32_open_read(&g_fs, path, &f) != 0) return FW_ERR_IO;

    fw_ppf_init(&parser, s_fw_stage);
    if (progress_cb) progress_cb(0, user);

    for (;;) {
        uint32_t got = 0u;
        int rc = fat32_file_read(&f, chunk, sizeof chunk, &got);
        if (rc < 0) {
            fat32_file_close(&f);
            return FW_ERR_IO;
        }
        if (got == 0u) break;
        err = fw_ppf_feed(&parser, chunk, got);
        if (err != FW_OK) {
            fat32_file_close(&f);
            return err;
        }
        total += got;
        if (progress_cb && f.size > 0u) {
            int pct = (int)((total / 1024u) * 100u / ((f.size + 1023u) / 1024u));
            if (pct > 99) pct = 99;
            if (pct >= last_pct + 4) {
                last_pct = pct;
                progress_cb(pct, user);
            }
        }
    }
    fat32_file_close(&f);

    err = fw_ppf_finish(&parser, info);
    if (err == FW_OK) {
        s_fw_staged_ok = 1u;
        if (progress_cb) progress_cb(100, user);
    }
    return err;
}


UI_SIZE int fw_update_flash_staged(void)
{
    if (!s_fw_staged_ok) return -1;
#if defined(__arm__) && !defined(SIM_BUILD)
    hal_audio_output_mute(1);
    hal_audio_amp(0);
    hal_flash_k66_replace_and_reboot((const uint32_t *)s_fw_stage);
#else
    return 0;
#endif
}

#endif /* K66 updater */
