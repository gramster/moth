/* Moth's SD file picker and progress policy for the SDK firmware updater. */
#include "fw_update.h"
#include "composer_internal.h"
#include <string.h>

#if defined(__arm__)
static uint8_t s_fw_stage[HAL_FW_STAGE_MAX_BYTES]
    __attribute__((section(".project_bss"), aligned(8)));
#else
static uint8_t s_fw_stage[HAL_FW_STAGE_MAX_BYTES] __attribute__((aligned(8)));
#endif

typedef struct {
    fw_file_entry_t *out;
    int cap;
    int count;
    const char *dir;
} fw_scan_ctx_t;

static int has_update_ext(const char *name)
{
    const char *ext = hal_fw_update_extension();
    size_t n, e, i;
    if (!ext) return 0;
    n = strlen(name);
    e = strlen(ext);
    if (n <= e || name[n - e - 1u] != '.') return 0;
    for (i = 0; i < e; ++i) {
        char a = name[n - e + i], b = ext[i];
        if (a >= 'a' && a <= 'z') a -= 'a' - 'A';
        if (b >= 'a' && b <= 'z') b -= 'a' - 'A';
        if (a != b) return 0;
    }
    return 1;
}

UI_SIZE static void fw_scan_cb(void *ctx, const fat32_entry_t *e)
{
    fw_scan_ctx_t *sc = (fw_scan_ctx_t *)ctx;
    fw_file_entry_t *dst;
    const char *nm = (const char *)e->name;
    if (sc->count >= sc->cap || (e->attr & 0x10u) ||
        !has_update_ext(nm) || e->size < 1024u) return;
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
    int root_rc, fw_rc, root_count;
    if (dir_out) *dir_out = "";
    if (!hal_fw_update_available() || !out || cap <= 0) return 0;
    if (g_fs.cluster_size == 0u) return -1;
    sc.out = out;
    sc.cap = cap;
    sc.count = 0;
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

UI_SIZE hal_fw_err_t fw_update_stage_file(const char *path,
                                          hal_fw_image_info_t *info,
                                          void (*progress_cb)(int pct, void *user),
                                          void *user)
{
    fat32_file_t f;
    uint8_t chunk[512];
    uint32_t total = 0u;
    int last_pct = -1;
    hal_fw_err_t err;
    hal_fw_update_stage_cancel();
    if (!hal_fw_update_available()) return HAL_FW_ERR_UNSUPPORTED;
    if (!path || g_fs.cluster_size == 0u) return HAL_FW_ERR_IO;
    if (hal_fw_update_stage_bytes() > sizeof s_fw_stage)
        return HAL_FW_ERR_BUFFER;
    if (fat32_open_read(&g_fs, path, &f) != 0) return HAL_FW_ERR_IO;
    err = hal_fw_update_stage_begin(s_fw_stage, sizeof s_fw_stage);
    if (err != HAL_FW_OK) {
        fat32_file_close(&f);
        return err;
    }
    if (progress_cb) progress_cb(0, user);
    for (;;) {
        uint32_t got = 0u;
        int rc = fat32_file_read(&f, chunk, sizeof chunk, &got);
        if (rc < 0) {
            err = HAL_FW_ERR_IO;
            break;
        }
        if (got == 0u) break;
        err = hal_fw_update_stage_feed(chunk, got);
        if (err != HAL_FW_OK) break;
        total += got;
        if (progress_cb && f.size > 0u) {
            int pct = (int)((total / 1024u) * 100u /
                            ((f.size + 1023u) / 1024u));
            if (pct > 99) pct = 99;
            if (pct >= last_pct + 4) {
                last_pct = pct;
                progress_cb(pct, user);
            }
        }
    }
    fat32_file_close(&f);
    if (err == HAL_FW_OK) err = hal_fw_update_stage_finish(info);
    if (err != HAL_FW_OK) hal_fw_update_stage_cancel();
    else if (progress_cb) progress_cb(100, user);
    return err;
}

UI_SIZE int fw_update_flash_staged(void)
{
    return hal_fw_update_install_staged();
}
