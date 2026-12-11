/* On-device SD card firmware updater (.ppf Intel HEX -> MK66 FTFE flash).
 * See fw_update.h for safety guarantees and memory rules. */

#include "fw_update.h"

#include <string.h>

#if !defined(FW_UPDATE_PURE_ONLY) && \
    !defined(LIBPLAY_BOARD_RT) && !defined(LIBPLAY_BOARD_PLUS)
#include "composer_internal.h"
#if defined(__arm__) && !defined(SIM_BUILD)
#include "mk66_regs.h"
#endif
#endif

/* Expected MK66 FTFE Flash Configuration Field at 0x400..0x40F.
 * Byte 0x40C = 0xDE (FSEC: unsecured, mass-erase enabled), 0x40D = 0xF9 (FOPT).
 * Refusing any other value guarantees the chip can never be locked. */
static const uint8_t s_fcfg_expected[16] = {
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
    0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xDEu, 0xF9u, 0xFFu, 0xFFu
};

static uint32_t rd32_le(const uint8_t *p, uint32_t off)
{
    return (uint32_t)p[off]
         | ((uint32_t)p[off + 1u] << 8)
         | ((uint32_t)p[off + 2u] << 16)
         | ((uint32_t)p[off + 3u] << 24);
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static int hex_byte(const char *s)
{
    int hi = hex_nibble(s[0]);
    int lo = hex_nibble(s[1]);
    if (hi < 0 || lo < 0) return -1;
    return (hi << 4) | lo;
}

uint32_t fw_crc32_app_id(const uint8_t *window)
{
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t i;

    for (i = 0u; i < FW_APP_WINDOW; i++) {
        uint8_t b = (i >= FW_APP_ID_OFF && i < FW_APP_ID_OFF + 4u)
                        ? 0u : window[i];
        int bit;
        crc ^= (uint32_t)b;
        for (bit = 0; bit < 8; bit++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

const char *fw_err_str(fw_err_t err)
{
    switch (err) {
    case FW_OK:            return "OK";
    case FW_ERR_IO:        return "SD READ ERROR";
    case FW_ERR_SYNTAX:    return "INVALID PPF HEX";
    case FW_ERR_CHECKSUM:  return "HEX CHECKSUM ERR";
    case FW_ERR_NO_EOF:    return "TRUNCATED PPF";
    case FW_ERR_BAD_ADDR:  return "OUTSIDE APP WINDOW";
    case FW_ERR_NO_MK66:   return "NOT MK66 FIRMWARE";
    case FW_ERR_BAD_SP:    return "BAD STACK PTR";
    case FW_ERR_BAD_RESET: return "BAD RESET VECTOR";
    case FW_ERR_BAD_FCFG:  return "BAD FLASH CONFIG";
    case FW_ERR_BAD_VECT:  return "EMPTY VECTOR TABLE";
    case FW_ERR_FLASH:     return "FLASH WRITE ERR";
    case FW_ERR_UNSUPPORTED: return "UPDATER UNAVAILABLE";
    default:               return "UNKNOWN ERROR";
    }
}

void fw_ppf_init(fw_ppf_parser_t *p, uint8_t *dst_window)
{
    memset(p, 0, sizeof *p);
    p->dst = dst_window;
    memset(dst_window, 0xFF, FW_APP_WINDOW);
}

static fw_err_t parse_line(fw_ppf_parser_t *p)
{
    uint32_t len = p->line_len;
    uint8_t raw[40];
    uint8_t count, rectype;
    uint16_t addr16;
    uint32_t sum = 0u;
    uint32_t i, nbytes;

    /* Trim trailing whitespace. */
    while (len > 0u && (p->line[len - 1u] == ' ' || p->line[len - 1u] == '\t'))
        len--;
    if (len == 0u) return FW_OK;
    if (p->line[0] != ':') return FW_ERR_SYNTAX;
    if (len < 11u || ((len - 1u) & 1u) != 0u) return FW_ERR_SYNTAX;

    nbytes = (len - 1u) / 2u;
    if (nbytes > sizeof raw) return FW_ERR_SYNTAX;

    for (i = 0u; i < nbytes; i++) {
        int b = hex_byte(&p->line[1u + i * 2u]);
        if (b < 0) return FW_ERR_SYNTAX;
        raw[i] = (uint8_t)b;
        sum += (uint32_t)b;
    }

    count = raw[0];
    if (nbytes != (uint32_t)count + 5u) return FW_ERR_SYNTAX;
    if ((sum & 0xFFu) != 0u) return FW_ERR_CHECKSUM;

    addr16 = (uint16_t)(((uint16_t)raw[1] << 8) | raw[2]);
    rectype = raw[3];

    switch (rectype) {
    case 0x00u: {
        const uint8_t *data = &raw[4];
        p->eof_seen = 0u;
        for (i = 0u; i < count; i++) {
            uint32_t a = p->ext_addr + (uint32_t)addr16 + i;
            if (a < FW_APP_WINDOW) {
                p->dst[a] = data[i];
                p->mk66_bytes++;
                if (a + 1u > p->mk66_max_addr) p->mk66_max_addr = a + 1u;
            } else if (a >= FW_RT1062_BASE && a < FW_RT1062_END) {
                /* Universal official Polyend .ppf also carries the i.MX RT1062
                 * (Play Rev 2 / Play+) FlexSPI image at 0x60020000+.  Its HEX
                 * checksum was verified above; ignore payload on MK66. */
                p->has_rt1062 = 1u;
            } else {
                /* Refuse anything outside the 0x0..0xB0FFF MK66 app window
                 * (including bootloader / upper MK66 flash). */
                return FW_ERR_BAD_ADDR;
            }
        }
        return FW_OK;
    }
    case 0x01u:
        if (count != 0u) return FW_ERR_SYNTAX;
        p->eof_seen = 1u;
        p->ext_addr = 0u;
        return FW_OK;
    case 0x02u:
        if (count != 2u) return FW_ERR_SYNTAX;
        p->eof_seen = 0u;
        p->ext_addr = (((uint32_t)raw[4] << 8) | raw[5]) << 4;
        return FW_OK;
    case 0x04u:
        if (count != 2u) return FW_ERR_SYNTAX;
        p->eof_seen = 0u;
        p->ext_addr = (((uint32_t)raw[4] << 8) | raw[5]) << 16;
        return FW_OK;
    case 0x05u:
        if (count != 4u) return FW_ERR_SYNTAX;
        return FW_OK;
    default:
        return FW_ERR_SYNTAX;
    }
}

fw_err_t fw_ppf_feed(fw_ppf_parser_t *p, const uint8_t *buf, size_t len)
{
    size_t i;

    if (p->err != FW_OK) return p->err;
    for (i = 0; i < len; i++) {
        char c = (char)buf[i];
        if (c == '\r' || c == '\n') {
            if (p->line_len > 0u) {
                p->err = parse_line(p);
                p->line_len = 0u;
                if (p->err != FW_OK) return p->err;
            }
        } else {
            if (p->line_len >= sizeof(p->line) - 1u) {
                p->err = FW_ERR_SYNTAX;
                return p->err;
            }
            p->line[p->line_len++] = c;
        }
    }
    return FW_OK;
}

fw_err_t fw_ppf_finish(fw_ppf_parser_t *p, fw_image_info_t *out)
{
    uint32_t sp, rv, target, stored_id, crc;
    int sp_ok, vec_nonzero = 0;
    uint32_t i;

    if (p->err != FW_OK) return p->err;
    if (p->line_len > 0u) {
        p->err = parse_line(p);
        p->line_len = 0u;
        if (p->err != FW_OK) return p->err;
    }
    if (!p->eof_seen) {
        p->err = FW_ERR_NO_EOF;
        return p->err;
    }
    if (p->mk66_bytes < 0x414u) {
        p->err = FW_ERR_NO_MK66;
        return p->err;
    }

    sp = rd32_le(p->dst, 0u);
    rv = rd32_le(p->dst, 4u);

    sp_ok = ((sp >= 0x1FFF0000u && sp <= 0x1FFFFFFFu) ||
             (sp >= 0x20000000u && sp <= 0x20030000u)) &&
            ((sp & 7u) == 0u);
    if (!sp_ok) {
        p->err = FW_ERR_BAD_SP;
        return p->err;
    }

    target = rv & ~1u;
    if ((rv & 1u) == 0u || target < 0x1D0u || target >= FW_APP_WINDOW) {
        p->err = FW_ERR_BAD_RESET;
        return p->err;
    }

    for (i = 0u; i < 0x20u; i++) {
        if (p->dst[i] != 0u && p->dst[i] != 0xFFu) {
            vec_nonzero = 1;
            break;
        }
    }
    if (!vec_nonzero) {
        p->err = FW_ERR_BAD_VECT;
        return p->err;
    }

    if (memcmp(&p->dst[FW_FCFG_OFF], s_fcfg_expected, 16u) != 0) {
        p->err = FW_ERR_BAD_FCFG;
        return p->err;
    }

    stored_id = rd32_le(p->dst, FW_APP_ID_OFF);
    crc = fw_crc32_app_id(p->dst);

    if (out) {
        memset(out, 0, sizeof *out);
        out->mk66_bytes = p->mk66_bytes;
        out->mk66_max_addr = p->mk66_max_addr;
        out->sp = sp;
        out->reset_vec = rv;
        out->has_rt1062 = p->has_rt1062;
        if (stored_id != 0u && stored_id != 0xFFFFFFFFu && stored_id == crc) {
            out->kind = FW_KIND_MOTH;
            out->app_id = stored_id;
        } else {
            out->kind = FW_KIND_OFFICIAL;
            out->app_id = 0u;
        }
    }
    return FW_OK;
}

/* ========================================================================
 * Board / Simulator SD scanning, staging, and SRAM-resident FTFE flasher
 * ======================================================================== */
#if !defined(FW_UPDATE_PURE_ONLY)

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

#if defined(__arm__) && !defined(SIM_BUILD)

/* MK66F18 FTFE + FMC registers.
 * Note: mk66_regs.h lists FTFE_FCCOB0..11 in ascending offset order, but on
 * Kinetis silicon the FCCOB bytes are big-endian within each 32-bit word:
 *   0x40020004 = FCCOB3 (addr[7:0])  .. 0x40020007 = FCCOB0 (cmd)
 *   0x40020008 = FCCOB7 (data[0])    .. 0x4002000B = FCCOB4 (data[3])
 *   0x4002000C = FCCOBB (data[4])    .. 0x4002000F = FCCOB8 (data[7])
 * Writing 32-bit words directly matches little-endian ARM layout cleanly. */
#define FW_FTFE_FSTAT   (*(volatile uint8_t  *)0x40020000u)
#define FW_FTFE_FCCOB03 (*(volatile uint32_t *)0x40020004u)
#define FW_FTFE_FCCOB47 (*(volatile uint32_t *)0x40020008u)
#define FW_FTFE_FCCOB8B (*(volatile uint32_t *)0x4002000Cu)
#define FW_FMC_PFB01CR  (*(volatile uint32_t *)0x4001F004u)
#define FW_SYST_CSR     (*(volatile uint32_t *)0xE000E010u)
#define FW_DMA_CERQ     (*(volatile uint8_t  *)0x40008019u)

/* Runs strictly from SRAM_L (.ramfunc) with all interrupts and DMA stopped.
 * Calls ZERO functions in flash (no libc, no helpers). */
__attribute__((section(".ramfunc"), noinline, noreturn))
static void fw_ftfe_flash_and_reboot(const uint32_t *src32)
{
    uint32_t pass, addr, off;
    volatile uint32_t d;

    __asm volatile ("cpsid i" ::: "memory");

    /* Stop SysTick and all eDMA channels so nothing touches flash or SDRAM. */
    FW_SYST_CSR = 0u;
    FW_DMA_CERQ = 0x40u;                         /* CAER: clear all requests */
    for (d = 0u; d < 4000u; d++) { }

    /* Refresh watchdog in case it was armed. */
    WDOG->WDOG_REFRESH = 0xA602u;
    WDOG->WDOG_REFRESH = 0xB480u;

    /* MK66F18 requires RUN mode (<=120 MHz) for FTFE erase/program; HSRUN
     * (180 MHz) forbids flash programming.  Step dividers down to 90 MHz core /
     * 60 MHz bus / 60 MHz FlexBus / 22.5 MHz flash before leaving HSRUN. */
    SIM->SIM_CLKDIV1 = 0x12270000u;
    __asm volatile ("dsb\n isb\n" ::: "memory");
    for (d = 0u; d < 2000u; d++) { }

    SMC->SMC_PMCTRL = 0x00u;                     /* RUN mode */
    while (SMC->SMC_PMSTAT != 0x01u) { }

    /* Disable and invalidate LMEM program-flash cache and FMC prefetch/cache. */
    LMEM->LMEM_PCCCR = 0x85000000u;              /* GO | INVW1 | INVW0, ENC=0 */
    while (LMEM->LMEM_PCCCR & 0x80000000u) { }
    FW_FMC_PFB01CR = (FW_FMC_PFB01CR & ~0x0000001Fu) | 0x00F00000u;
    __asm volatile ("dsb\n isb\n" ::: "memory");

    /* Flash sectors 0x00001000..0x000B0000 first (pass 0), then Sector 0
     * (0x00000000) last (pass 1) so the 0x400..0x40F FCFG erased window is
     * kept to ~15 ms. */
    for (pass = 0u; pass < 2u; pass++) {
        uint32_t start = (pass == 0u) ? FW_SECTOR_SIZE : 0u;
        uint32_t end   = (pass == 0u) ? FW_APP_WINDOW  : FW_SECTOR_SIZE;

        for (addr = start; addr < end; addr += FW_SECTOR_SIZE) {
            /* Keep watchdog fed on every 4 KiB sector. */
            WDOG->WDOG_REFRESH = 0xA602u;
            WDOG->WDOG_REFRESH = 0xB480u;

            /* 1. Erase 4 KiB sector (FTFE cmd 0x09). */
            while (!(FW_FTFE_FSTAT & 0x80u)) { }
            FW_FTFE_FSTAT = 0x70u;               /* clear RDCOLERR/ACCERR/FPVIOL */
            FW_FTFE_FCCOB03 = (0x09u << 24) | (addr & 0x00FFFFFFu);
            FW_FTFE_FSTAT = 0x80u;               /* launch */
            while (!(FW_FTFE_FSTAT & 0x80u)) { }
            if (FW_FTFE_FSTAT & 0x71u) {
                /* Erase failed: reset so bootloader takes over safely. */
                SystemControl->SCB_AIRCR = 0x05FA0004u;
                for (;;) { }
            }

            /* 2. Program 8-byte phrases (FTFE cmd 0x07), skipping all-0xFF. */
            for (off = 0u; off < FW_SECTOR_SIZE; off += 8u) {
                uint32_t idx = (addr + off) >> 2;
                uint32_t w0 = src32[idx];
                uint32_t w1 = src32[idx + 1u];

                if (w0 == 0xFFFFFFFFu && w1 == 0xFFFFFFFFu) continue;

                while (!(FW_FTFE_FSTAT & 0x80u)) { }
                FW_FTFE_FSTAT = 0x70u;
                FW_FTFE_FCCOB03 = (0x07u << 24) | ((addr + off) & 0x00FFFFFFu);
                FW_FTFE_FCCOB47 = w0;
                FW_FTFE_FCCOB8B = w1;
                FW_FTFE_FSTAT = 0x80u;
                while (!(FW_FTFE_FSTAT & 0x80u)) { }
                if (FW_FTFE_FSTAT & 0x71u) {
                    SystemControl->SCB_AIRCR = 0x05FA0004u;
                    for (;;) { }
                }
            }
        }
    }

    /* Invalidate FMC cache and trigger full MCU reset into the new firmware. */
    FW_FMC_PFB01CR |= 0x00F00000u;
    __asm volatile ("dsb\n isb\n" ::: "memory");
    SystemControl->SCB_AIRCR = 0x05FA0004u;
    for (;;) { }
}
#endif

UI_SIZE int fw_update_flash_staged(void)
{
    if (!s_fw_staged_ok) return -1;
#if defined(__arm__) && !defined(SIM_BUILD)
    hal_audio_output_mute(1);
    hal_audio_amp(0);
    fw_ftfe_flash_and_reboot((const uint32_t *)s_fw_stage);
#else
    return 0;
#endif
}

#endif /* K66 updater */
#endif /* !FW_UPDATE_PURE_ONLY */
