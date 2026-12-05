// T8027 ROM

#define WITH_PAC    (1)

#define HANDLE_USB_REQ              0x10000EDE8

/*
 * T8027 demotion is a direct chipid_clear_production_mode MMIO primitive:
 * iBSS writes 0xA050C030 to 0x23D2BC000.  The same write was live-tested from
 * T8027 shellcode before wiring this handler path.
 */
#define SUPPORT_CUSTOM_DEMOTE       1
#define PLATFORM_DEMOTE_MMIO_REG    0x23D2BC000ULL
#define PLATFORM_DEMOTE_MMIO_VAL    0xA050C030U

/*
 * T8027 custom boot follows the A13/T8020 handler model:
 * set remote-boot state, overwrite the main task's DFU receive-loop saved LR,
 * then let the main task wake and return into the remote boot tail block.
 */
#define SUPPORT_CUSTOM_BOOT         1
#define PLATFORM_SET_REMOTE_BOOT    0x100006E9C
#define MAIN_TASK_STACK_LR          0x19C01DF08
#define JUMP_AWAY                   0x1000020A0

#define CUSTOM_MARKER_ADDR          0x19C010244
#define CUSTOM_MARKER_VALUE         0x31484853
#define CUSTOM_PROBE_VALUE          0x54385043
