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

/*
 * RUN447 readback (T8027 IN convention, ROM-verified 2026-12-07):
 * the class handler must queue IN data itself via
 * usb_ep_queue(0x80, buf, len, 0) = 0x10000EAB0 using the DFU IO buffer
 * pointer at 0x19C010DF8, then return 0 (see original GETSTATUS path
 * 0x10000efb8).  Values: live CPFM getter 0x10000B164 (prod | secure<<1),
 * production 0x100012AF8, secure 0x100012AF0, raw chipid words
 * 0x23D2BC000 (demote reg, ROM demote 0x10000844c writes+reads it),
 * 0x23D2BC300, 0x23D2BC304.
 */
#define SUPPORT_CUSTOM_READBACK     1
#define USB_EP_QUEUE                0x10000EAB0
#define DFU_IO_BUFFER_PTR           0x19C010DF8
#define CHIPID_GET_CPFM             0x10000B164
#define CHIPID_GET_PRODUCTION       0x100012AF8
#define CHIPID_GET_SECURE           0x100012AF0
#define CHIPID_REG_BASE             0x23D2BC000ULL
#define READBACK_MAGIC              0x37324252U   /* "RB27" */
