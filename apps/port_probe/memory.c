/* Moth's four large K66 pools translated onto the RT/Play+ SEMC span.
 * This is an emulator memory/startup probe, not the composer application. */
#include <stdint.h>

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

void board_memory_init(void)
{
    marker[8] = 0x53454d43u;
    app[0] = 0xa5u;
    app[3u * MIB - 1u] = 0x5au;
}
void hal_init(void) { marker[9] = 0x48414c21u; }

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
    if (marker[8] == 0x53454d43u && marker[9] == 0x48414c21u)
        result |= 64u;
    marker[4] = result;
    for (;;) { }
}
