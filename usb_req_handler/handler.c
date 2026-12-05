#include <stdint.h>
#include <stdlib.h>
#include "offsets.h"

#define USB_DIRECTION_MASK  0x80
#define USB_DEVICE2HOST     0x80
#define USB_HOST2DEVICE     0x00

#define EP0_IN  0x80

struct usb_device_request {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} __attribute__((packed));

enum {
    DFU_DETACH = 0,
    DFU_DNLOAD,
    DFU_UPLOAD,
    DFU_GETSTATUS,
    DFU_CLR_STATUS,
    DFU_GETSTATE,
    DFU_ABORT,
    CUSTOM_DEMOTE,
    CUSTOM_BOOT,
    CUSTOM_PROBE
};

#ifndef SUPPORT_CUSTOM_DEMOTE
#define SUPPORT_CUSTOM_DEMOTE 1
#endif

#ifndef SUPPORT_CUSTOM_BOOT
#define SUPPORT_CUSTOM_BOOT 1
#endif

static int  (*orig_handle_usb_req)(struct usb_device_request *request, uint8_t **io_buffer) = (void *)HANDLE_USB_REQ;
#if SUPPORT_CUSTOM_DEMOTE && defined(PLATFORM_DEMOTE)
static void (*platform_demote)() = (void *)PLATFORM_DEMOTE;
#endif
#if SUPPORT_CUSTOM_BOOT
static void (*platform_set_remote_boot)() = (void *)PLATFORM_SET_REMOTE_BOOT;
#endif

#if WITH_PAC && SUPPORT_CUSTOM_BOOT

__attribute__((naked))
uint64_t PACIB(uint64_t ptr, uint64_t ctx) {
    asm("PACIB x0, x1");
    asm("RET");
}

#endif

static int marker_only_custom_request(void) {
#if defined(CUSTOM_MARKER_ADDR) && defined(CUSTOM_MARKER_VALUE)
    *(volatile uint32_t *)CUSTOM_MARKER_ADDR = CUSTOM_MARKER_VALUE;
    return 0;
#else
    return -1;
#endif
}

int custom_handle_usb_req(struct usb_device_request *request, uint8_t **io_buffer) {
    uint8_t bmRequestType = request->bmRequestType;
    uint8_t bRequest      = request->bRequest;

    if ((bmRequestType & USB_DIRECTION_MASK) == USB_HOST2DEVICE) {
        switch (bRequest) {
            case CUSTOM_DEMOTE: {
#if SUPPORT_CUSTOM_DEMOTE
#if defined(PLATFORM_DEMOTE_MMIO_REG) && defined(PLATFORM_DEMOTE_MMIO_VAL)
                *(volatile uint32_t *)PLATFORM_DEMOTE_MMIO_REG = PLATFORM_DEMOTE_MMIO_VAL;
                return 0;
#elif defined(PLATFORM_DEMOTE)
                platform_demote();
                return 0;
#else
                return marker_only_custom_request();
#endif
#else
                return marker_only_custom_request();
#endif
            }

            case CUSTOM_BOOT: {
#if SUPPORT_CUSTOM_BOOT
                platform_set_remote_boot();

                uint64_t ptr = -1;
#if WITH_PAC && SUPPORT_CUSTOM_BOOT
                ptr = PACIB(JUMP_AWAY, MAIN_TASK_STACK_LR + 8);
#else
                ptr = JUMP_AWAY;
#endif

                *(volatile uint64_t *)MAIN_TASK_STACK_LR = ptr;
                return 0;
#else
                return marker_only_custom_request();
#endif
            }
        }

    } else if ((bmRequestType & USB_DIRECTION_MASK) == USB_DEVICE2HOST) {
        switch (bRequest) {
            case CUSTOM_PROBE: {
#if defined(CUSTOM_MARKER_ADDR) && defined(CUSTOM_PROBE_VALUE)
                *(volatile uint32_t *)CUSTOM_MARKER_ADDR = CUSTOM_PROBE_VALUE;
                *io_buffer = (uint8_t *)CUSTOM_MARKER_ADDR;
                return sizeof(uint32_t);
#else
                return -1;
#endif
            }
        }
    }

    /* everything that doesn't fall under the conditions above goes to the original handler */
    return orig_handle_usb_req(request, io_buffer);
}
