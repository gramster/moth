/* Host unit tests for moth-sdk's Intel HEX .ppf parser and MK66 image
 * contract validator. */

#include "apps/composer/core/fw_update.h"
#include "fw_image_k66.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { fprintf(stderr, "FAIL: %s (line %d)\n", (msg), __LINE__); g_fail++; } \
} while (0)

static uint8_t g_win[FW_APP_WINDOW];
static uint8_t g_sdk_win[HAL_FW_STAGE_MAX_BYTES] __attribute__((aligned(8)));

static void write_ihex_rec(FILE *f, uint8_t rectype, uint16_t addr,
                           const uint8_t *data, uint8_t len)
{
    uint32_t sum = len + (addr >> 8) + (addr & 0xFFu) + rectype;
    uint8_t i;
    fprintf(f, ":%02X%04X%02X", len, addr, rectype);
    for (i = 0; i < len; i++) {
        fprintf(f, "%02X", data[i]);
        sum += data[i];
    }
    fprintf(f, "%02X\r\n", (unsigned)((-sum) & 0xFFu));
}

static fw_err_t parse_file_chunked(const char *path, size_t chunk_sz,
                                   fw_image_info_t *info)
{
    FILE *f = fopen(path, "rb");
    fw_ppf_parser_t p;
    uint8_t buf[512];
    size_t n;
    fw_err_t err = FW_OK;

    if (!f) return FW_ERR_IO;
    if (chunk_sz > sizeof buf) chunk_sz = sizeof buf;
    fw_ppf_init(&p, g_win);
    while ((n = fread(buf, 1, chunk_sz, f)) > 0) {
        err = fw_ppf_feed(&p, buf, n);
        if (err != FW_OK) {
            fclose(f);
            return err;
        }
    }
    fclose(f);
    return fw_ppf_finish(&p, info);
}

static void build_synthetic_ppf(const char *path,
                                uint32_t sp, uint32_t rv,
                                uint8_t fsec, int with_app_id,
                                int with_eof, int corrupt_cksum,
                                uint32_t extra_addr, int include_mk66)
{
    static uint8_t img[FW_APP_WINDOW];
    FILE *f = fopen(path, "wb");
    uint32_t off;

    memset(img, 0xFF, sizeof img);
    img[0] = (uint8_t)(sp & 0xFFu);
    img[1] = (uint8_t)((sp >> 8) & 0xFFu);
    img[2] = (uint8_t)((sp >> 16) & 0xFFu);
    img[3] = (uint8_t)((sp >> 24) & 0xFFu);
    img[4] = (uint8_t)(rv & 0xFFu);
    img[5] = (uint8_t)((rv >> 8) & 0xFFu);
    img[6] = (uint8_t)((rv >> 16) & 0xFFu);
    img[7] = (uint8_t)((rv >> 24) & 0xFFu);
    img[0x40C] = fsec;
    img[0x40D] = 0xF9u;
    img[0x410] = 0u; img[0x411] = 0u; img[0x412] = 0u; img[0x413] = 0u;
    img[0x500] = 0x10u; img[0x501] = 0xB5u;

    if (with_app_id) {
        uint32_t crc = fw_crc32_app_id(img);
        img[0x410] = (uint8_t)(crc & 0xFFu);
        img[0x411] = (uint8_t)((crc >> 8) & 0xFFu);
        img[0x412] = (uint8_t)((crc >> 16) & 0xFFu);
        img[0x413] = (uint8_t)((crc >> 24) & 0xFFu);
    }

    if (include_mk66) {
        for (off = 0; off < 0x600u; off += 16u) {
            if (corrupt_cksum && off == 0x400u) {
                fprintf(f, ":10040000FFFFFFFFFFFFFFFFFFFFFFFFDEF9FFFF00\r\n");
            } else {
                write_ihex_rec(f, 0x00u, (uint16_t)off, &img[off], 16u);
            }
        }
    }
    if (extra_addr != 0u) {
        uint8_t ela[2] = {
            (uint8_t)((extra_addr >> 24) & 0xFFu),
            (uint8_t)((extra_addr >> 16) & 0xFFu)
        };
        uint8_t payload[4] = { 0x11u, 0x22u, 0x33u, 0x44u };
        write_ihex_rec(f, 0x04u, 0u, ela, 2u);
        write_ihex_rec(f, 0x00u, (uint16_t)(extra_addr & 0xFFFFu), payload, 4u);
    }
    if (with_eof) {
        write_ihex_rec(f, 0x01u, 0u, NULL, 0u);
    }
    fclose(f);
}

int main(void)
{
    fw_image_info_t info;
    fw_err_t err;
    const char *tmp = "build/moth_fw_test.ppf";

    /* 1. Synthetic valid Moth image (with app_id CRC32). */
    build_synthetic_ppf(tmp, 0x20030000u, 0x1D1u, 0xDEu, 1, 1, 0, 0u, 1);
    err = parse_file_chunked(tmp, 37u, &info);
    CHECK(err == FW_OK, "synthetic moth passes");
    CHECK(info.kind == FW_KIND_LIBPLAY, "synthetic SDK image has libplay ID");
    CHECK(info.app_id != 0u, "synthetic moth has app_id");
    CHECK(info.has_rt1062 == 0u, "synthetic moth has no rt1062");
    {
        FILE *f = fopen(tmp, "rb");
        uint8_t buf[37];
        size_t n;
        hal_fw_image_info_t sdk_info;
        hal_fw_err_t sdk_err = hal_fw_update_stage_begin(g_sdk_win,
                                                          sizeof g_sdk_win);
        CHECK(hal_fw_update_available() == 1, "K66 updater available");
        CHECK(sdk_err == HAL_FW_OK, "SDK staging starts");
        while (f && (n = fread(buf, 1, sizeof buf, f)) > 0 &&
               sdk_err == HAL_FW_OK)
            sdk_err = hal_fw_update_stage_feed(buf, n);
        if (f) fclose(f);
        CHECK(sdk_err == HAL_FW_OK, "SDK staging feeds valid PPF");
        sdk_err = hal_fw_update_stage_finish(&sdk_info);
        CHECK(sdk_err == HAL_FW_OK, "SDK staging validates PPF");
        CHECK(sdk_info.kind == HAL_FW_KIND_LIBPLAY_CRC,
              "SDK reports Libplay kind");
        CHECK(sdk_info.app_id == info.app_id, "SDK preserves image ID");
        CHECK(hal_fw_update_install_staged() == 0,
              "host SDK accepts validated image");
        hal_fw_update_stage_cancel();
        CHECK(hal_fw_update_install_staged() == -1,
              "cancel prevents installation");
    }

    /* 2. Synthetic universal official image (no app_id, has 0x60020000 region). */
    build_synthetic_ppf(tmp, 0x20030000u, 0x1D1u, 0xDEu, 0, 1, 0, 0x60020000u, 1);
    err = parse_file_chunked(tmp, 512u, &info);
    CHECK(err == FW_OK, "synthetic official universal passes");
    CHECK(info.kind == FW_KIND_UNSTAMPED, "synthetic official has no libplay ID");
    CHECK(info.has_rt1062 == 1u, "synthetic official flags rt1062");

    /* 3. Bootloader protection: 0x000B1000 must be refused! */
    build_synthetic_ppf(tmp, 0x20030000u, 0x1D1u, 0xDEu, 1, 1, 0, 0x000B1000u, 1);
    err = parse_file_chunked(tmp, 512u, &info);
    CHECK(err == FW_ERR_BAD_ADDR, "0x000B1000 bootloader boundary refused");

    /* A record straddling 0xFFFFFFFF must not wrap into sector zero. */
    build_synthetic_ppf(tmp, 0x20030000u, 0x1D1u, 0xDEu, 1, 1, 0,
                        0xFFFFFFFEu, 1);
    err = parse_file_chunked(tmp, 512u, &info);
    CHECK(err == FW_ERR_BAD_ADDR, "32-bit HEX address wrap refused");

    /* 4. Play+-only PPF (only 0x60020000, no MK66 region) refused! */
    build_synthetic_ppf(tmp, 0x20030000u, 0x1D1u, 0xDEu, 0, 1, 0, 0x60020000u, 0);
    err = parse_file_chunked(tmp, 512u, &info);
    CHECK(err == FW_ERR_NO_MK66, "Play+-only PPF refused");

    /* 5. Bad FCFG (chip lock protection) refused! */
    build_synthetic_ppf(tmp, 0x20030000u, 0x1D1u, 0xFEu, 0, 1, 0, 0u, 1);
    err = parse_file_chunked(tmp, 512u, &info);
    CHECK(err == FW_ERR_BAD_FCFG, "bad FCFG refused");

    /* 6. Bad SP refused! */
    build_synthetic_ppf(tmp, 0x20030004u, 0x1D1u, 0xDEu, 0, 1, 0, 0u, 1);
    err = parse_file_chunked(tmp, 512u, &info);
    CHECK(err == FW_ERR_BAD_SP, "misaligned SP refused");

    /* 7. Bad reset vector refused! */
    build_synthetic_ppf(tmp, 0x20030000u, 0x000001D0u, 0xDEu, 0, 1, 0, 0u, 1);
    err = parse_file_chunked(tmp, 512u, &info);
    CHECK(err == FW_ERR_BAD_RESET, "non-Thumb reset vector refused");

    /* 8. Bad checksum refused! */
    build_synthetic_ppf(tmp, 0x20030000u, 0x1D1u, 0xDEu, 0, 1, 1, 0u, 1);
    err = parse_file_chunked(tmp, 512u, &info);
    CHECK(err == FW_ERR_CHECKSUM, "bad HEX checksum refused");

    /* 9. Truncated PPF (missing EOF) refused! */
    build_synthetic_ppf(tmp, 0x20030000u, 0x1D1u, 0xDEu, 0, 0, 0, 0u, 1);
    err = parse_file_chunked(tmp, 512u, &info);
    CHECK(err == FW_ERR_NO_EOF, "missing EOF refused");

    /* 10. Real Moth .ppf in repo (if built). */
    {
        const char *moth_ppf = "apps/composer/build/moth_p0_0xb1000.ppf";
        FILE *probe = fopen(moth_ppf, "rb");
        if (probe) {
            fclose(probe);
            err = parse_file_chunked(moth_ppf, 512u, &info);
            CHECK(err == FW_OK, "built Moth PPF passes");
            CHECK(info.kind == FW_KIND_LIBPLAY, "real Moth PPF has libplay ID");
            CHECK(info.app_id != 0u, "real Moth PPF has valid app_id");
            CHECK(info.sp == 0x20030000u, "real Moth PPF SP=0x20030000");
            CHECK(info.reset_vec == 0x1D1u, "real Moth PPF RV=0x1D1");
            printf("  built Moth PPF: kind=LIBPLAY app_id=0x%08X bytes=%u\n",
                   (unsigned)info.app_id, (unsigned)info.mk66_bytes);
        }
    }

    /* 11. Real official Polyend Play v1.6.0 .ppf (if present). */
    {
        const char *off_ppf =
            "/data/downloads/PolyendPlay_v1.6.0.ppf_ (2)/PolyendPlay_v1.6.0.ppf";
        FILE *probe = fopen(off_ppf, "rb");
        if (probe) {
            fclose(probe);
            err = parse_file_chunked(off_ppf, 512u, &info);
            CHECK(err == FW_OK, "real Official Play v1.6.0 PPF passes");
            CHECK(info.kind == FW_KIND_UNSTAMPED,
                  "real Official Play PPF has no libplay ID");
            CHECK(info.has_rt1062 == 1u,
                  "real Official Play PPF flags universal rt1062 region");
            CHECK(info.mk66_bytes == 722588u,
                  "real Official Play PPF MK66 byte count == 722588");
            CHECK(info.sp == 0x20030000u, "real Official Play PPF SP=0x20030000");
            CHECK(info.reset_vec == 0x1D1u, "real Official Play PPF RV=0x1D1");
            printf("  real Official PPF: kind=OFFICIAL bytes=%u rt1062=%u\n",
                   (unsigned)info.mk66_bytes, (unsigned)info.has_rt1062);
        }
    }

    remove(tmp);
    printf("fw_update_test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
