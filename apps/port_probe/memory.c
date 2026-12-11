/* Moth's four large K66 pools translated onto the RT/Play+ SEMC span.
 * This is an emulator memory/startup probe, not the composer application. */
#include <stdint.h>
#include "hal_semc_imx.h"

#define MIB (1024u * 1024u)
#define IN_SECTION(name) __attribute__((section(name), aligned(16)))
static volatile uint8_t session[6u * MIB] IN_SECTION(".session_bss");
static volatile uint8_t app[3u * MIB] IN_SECTION(".sdram_bss");
static volatile uint8_t project[11u * MIB] IN_SECTION(".project_bss");
static volatile uint8_t sample[12u * MIB] IN_SECTION(".sample_bss");
static volatile uint32_t data_cookie = 0x13579bdfu;
static volatile uint32_t *const marker = (volatile uint32_t *)0x20000000u;

__attribute__((section(".ramfunc"), noinline, noipa))
static uint32_t itcm_result(void)
{
    marker[10] = 0x52414d31u;
    return marker[10];
}
__attribute__((section(".ramfunc_hi"), noinline, noipa))
static uint32_t itcm_hi_result(void)
{
    marker[11] = 0x52414d32u;
    return marker[11];
}

int board_memory_init(void)
{
    marker[8] = 0x53454d43u;
#if defined(MEMORY_INIT_FAIL)
    return 0x53454d01u;
#else
#if defined(MEMORY_PROBE_EMULATOR)
    /* PlayEmu starts at reset without Polyend's loader clock settings. */
    volatile uint32_t *cscmr1 = (volatile uint32_t *)0x400fc01cu;
    volatile uint32_t *pfd528 = (volatile uint32_t *)0x400d8100u;
    *cscmr1 = (*cscmr1 & ~(3u << 29)) | (1u << 29);
    *pfd528 |= 0x800000u;
#endif
    uint32_t status = hal_semc_imx_init();
    if (status != 0u) return status;
    app[0] = 0xa5u;
    app[3u * MIB - 1u] = 0x5au;
    return 0;
#endif
}
void hal_init(void) { marker[9] = 0x48414c21u; }

static int banks_are_distinct(void)
{
    static const uint32_t offset[] = { 0u, 4u * MIB, 8u * MIB,
                                       16u * MIB - 4u };
    volatile uint32_t *loc[8];
    uint32_t saved[8];
    for (unsigned side = 0; side < 2u; ++side) {
        for (unsigned i = 0; i < 4u; ++i) {
            unsigned n = side * 4u + i;
            loc[n] = (volatile uint32_t *)(uintptr_t)
                     (0x80000000u + side * 16u * MIB + offset[i]);
            saved[n] = *loc[n];
        }
    }
    for (unsigned i = 0; i < 8u; ++i)
        *loc[i] = 0xa5c30000u ^ (0x01010101u * (i + 1u));
    __asm volatile ("dsb" ::: "memory");
    int distinct = 1;
    for (unsigned i = 0; i < 8u; ++i)
        if (*loc[i] != (0xa5c30000u ^ (0x01010101u * (i + 1u))))
            distinct = 0;
    for (unsigned i = 0; i < 8u; ++i) *loc[i] = saved[i];
    __asm volatile ("dsb" ::: "memory");
    return distinct;
}

int main(void)
{
    marker[0] = 0x4d4f5448u;
#if defined(LIBPLAY_BOARD_RT)
    marker[1] = 2u;
    marker[2] = 0x60020000u;
#else
    marker[1] = 3u;
    marker[2] = 0x60030000u;
#endif
    marker[3] = 0x80000000u;
    uint32_t result = 0;
    if (data_cookie == 0x13579bdfu) result |= 1u;
    if (itcm_result() == 0x52414d31u &&
        itcm_hi_result() == 0x52414d32u &&
        ((uintptr_t)itcm_result & ~1u) < 0x80000u &&
        ((uintptr_t)itcm_hi_result & ~1u) < 0x80000u)
        result |= 2u;
    if ((uintptr_t)session == 0x80000000u &&
        (uintptr_t)app == 0x80600000u &&
        (uintptr_t)project == 0x80900000u &&
        (uintptr_t)sample == 0x81400000u) result |= 4u;
    if (app[0] == 0u && app[3u * MIB - 1u] == 0u) result |= 8u;
    project[7u * MIB - 1u] = 0x5au; /* last byte of SEMC bank 0 */
    project[7u * MIB] = 0xa5u;     /* first byte of SEMC bank 1 */
    if (project[7u * MIB - 1u] == 0x5au &&
        project[7u * MIB] == 0xa5u) result |= 16u;
    session[0] = 1u;
    sample[12u * MIB - 1u] = 2u;
    if (session[0] == 1u && sample[12u * MIB - 1u] == 2u) result |= 32u;
    volatile uint32_t *semc = (volatile uint32_t *)0x402f0000u;
    if (marker[8] == 0x53454d43u && marker[9] == 0x48414c21u &&
        semc[4] == 0x80000019u && semc[5] == 0x81000019u &&
        semc[0x40u / 4u] == 0xf01u &&
        semc[0x44u / 4u] == 0x602a33u &&
        semc[0x48u / 4u] == 0x0a0a0au &&
        semc[0x4cu / 4u] == 0x2c2b0301u
#if defined(MEMORY_PROBE_EMULATOR)
        && semc[0xfcu / 4u] == 8u
#endif
        )
        result |= 64u;
    if (banks_are_distinct()) result |= 128u;
    marker[4] = result;
    for (;;) { }
}
