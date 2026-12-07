#include <stdint.h>
#include "offsets.h"

extern void *tramp;
extern void *restore_rom_table_and_boot_copy;
extern void *add_pwnd_hook;

#define SET32(_addr, _val) \
    *(volatile uint32_t *)(_addr) = _val;

#define SET64(_addr, _val) \
    *(volatile uint64_t *)(_addr) = _val;

#define NOP (0xd503201f)

static
uint32_t arm64_assemble_bl(uint64_t src, uint64_t dst) {
    return ((0b100101 << 26) | (((dst - src) / 4) & 0x3FFFFFF));
}

static
uint64_t tramp_func_off(void *func) {
    uint64_t shc_off = func - (void *)&tramp;
    return ROM_BASE + ROM_SIZE + shc_off + TRAMP_OFF;
}

void rom_patchup(void) {
    /*
     * T8027 load-area size getter at ROM+0x73ec.
     * Keep the post-restart load area below TTBR_BASE/ROM_NEW_PA.
     */
    SET32(ROM_NEW_PA + 0x73EC, 0x10000060); // adr x0, 0xc
    SET32(ROM_NEW_PA + 0x73F0, 0xb9400000); // ldr w0, [x0]
    SET32(ROM_NEW_PA + 0x73F4, 0xd65f03c0); // ret
    SET32(ROM_NEW_PA + 0x73F8, LOAD_AREA_SIZE);

    /*
     * T8027 boot selector at ROM+0x75bc.
     * Force the selector to return command 5 (DFU) on restart.
     */
    SET32(ROM_NEW_PA + 0x75BC, 0x528000a8); // mov w8, #5
    SET32(ROM_NEW_PA + 0x75C0, 0xb9000028); // str w8, [x1]
    SET32(ROM_NEW_PA + 0x75C4, 0xb900005f); // str wzr, [x2]
    SET32(ROM_NEW_PA + 0x75C8, 0xb900007f); // str wzr, [x3]
    SET32(ROM_NEW_PA + 0x75CC, 0x52800020); // mov w0, #1
    SET32(ROM_NEW_PA + 0x75D0, 0xd65f03c0); // ret

    /*
     * T8027 serial builder callsite at ROM+0x68c0:
     * original call appends " SRTG:[...]" to the ASCII serial string.
     * The trampoline hook preserves that append, appends PWND, and installs
     * DFU_HANDLER_SLOT after BSS has been reinitialized.
     */
    SET32(ROM_NEW_PA + 0x68C0,
          arm64_assemble_bl(ROM_BASE + 0x68C0, tramp_func_off(&add_pwnd_hook)));

    /*
     * RUN446 fix: the DFU interface init (0x10000eccc) runs AFTER the serial
     * builder hook and rewrites DFU_HANDLER_SLOT (iface+0x40) at 0x10000ed9c
     * from `adr x9, 0x10000ede8`.  Point that adr at the custom handler.
     */
    SET32(ROM_NEW_PA + 0xED88, 0x100C73C9); // adr x9, #0x100027c00

    /*
     * T8027 keep-ROM-remap equivalent inside the early page-table builder.
     * ROM+0x7508 originally calls the boot-copy helper at 0x100006c28 after
     * rebuilding TTBR0 at 0x19c000000.  Route that call through the trampoline
     * so the ROM L1 entry is restored to ROM_PTE_BASE before the helper runs.
     */
    SET32(ROM_NEW_PA + 0x7508,
          arm64_assemble_bl(ROM_BASE + 0x7508,
                            tramp_func_off(&restore_rom_table_and_boot_copy)));
}
