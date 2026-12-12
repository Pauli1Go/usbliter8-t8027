// SPDX-License-Identifier: MIT
/*
 * Passthrough: the phone on the USB-A port shows up on the computer on the
 * USB-C port, as if plugged in there, so tools like irecovery and
 * tools/iboot-boot.sh work without moving the cable.
 *
 * The board is a USB proxy. TinyUSB is the device the computer sees, with
 * the phone's own descriptors. Control requests go to the phone and their
 * answers come back. Bulk and interrupt data is copied both ways. Both sides
 * are full speed, 12 Mbit/s.
 *
 * The USB-A port's pull-up (R13) hides unplugs, so the phone counts as gone
 * when it stops answering. Then the computer sees an unplug too, and the board
 * waits for the phone to come back, e.g. as iBSS in recovery mode.
 *
 * Everything runs on core1 with PIO USB, from usb_bus_execute().
 */
#include "passthrough.h"

#include <string.h>

#include <stdarg.h>
#include <stdio.h>

#include "pico/stdlib.h"
#include "tusb.h"
#include "device/usbd_pvt.h"

#include "pio_usb.h"
#include "pio_usb_ll.h"
#include "usb_definitions.h"

#include "bus.h"
#include "pico/bootrom.h"
#include "ringlog.h"

// burnegg LED API differs from germin8; passthrough runs dark
#define led_set(rgb, blink) do { } while (0)
#include "usb.h"

#define PHONE_ADDR      1
// pio_usb_host.c gives up on a transaction after this many tries
#define PIO_MAX_RETRY   3
#define CTRL_TIMEOUT_MS 5000
#define BULK_TIMEOUT_MS 5000
// a phone quiet this long is asked for its status, and counts as gone after
// two missed answers in a row. Never between the computer's own requests,
// so the phone sees the same traffic as from a computer.
#define PROBE_MS        1000

static bus_t *bus;
static bool phone_gone;
static bool status_mode;

/*
 * A small log, read from the computer with a vendor request that never goes
 * to the phone: bmRequestType 0xc0, bRequest 0x47, wValue and wIndex 0x3838.
 */
#define LOG_REQ     0x47
#define LOG_MAGIC   0x3838
#define BOOTSEL_REQ 0x48   /* 0x40/0x48/0x3838/0x3838: reboot into BOOTSEL */

static __unused void plog(const char *fmt, ...) {
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
    line[n++] = '\n';
    ringlog_write(line, n);
}
static absolute_time_t probe_at;

static void phone_seen(void) {
    probe_at = make_timeout_time_ms(PROBE_MS);
}
static volatile bool pause_req, paused;

static uint8_t dev_desc[18];
static uint8_t cfg_desc[1024];

// Endpoints of the current configuration and alternate settings
static struct ep {
    uint8_t addr;           // 0: free
    uint8_t itf;
    bool to_pc;             // IN, and its data is with the computer
    uint8_t buf[512];
} eps[16];

static __unused struct ep *ep_find(uint8_t addr) {
    for (size_t i = 0; i < count_of(eps); i++) {
        if (eps[i].addr == addr)
            return &eps[i];
    }
    return NULL;
}

static endpoint_t *pio_ep(uint8_t addr) {
    for (int i = 0; i < PIO_USB_EP_POOL_CNT; i++) {
        endpoint_t *ep = PIO_USB_ENDPOINT(i);
        if (ep->size && ep->dev_addr == PHONE_ADDR && ep->ep_num == addr)
            return ep;
    }
    return NULL;
}

// A control request to the phone. Returns the IN length, or -1 for a STALL,
// an error or a timeout.
static int phone_control_timeout(const tusb_control_request_t *req, uint8_t *data,
                                 uint32_t timeout_ms) {
    if (phone_gone)
        return -1;
    bool in = req->bmRequestType & 0x80;
    int rc = bus_control_xfer(bus, (const uint8_t *)req, data, req->wLength, in, timeout_ms);
    if (rc == -2)
        pio_usb_host_endpoint_abort_transfer(0, PHONE_ADDR, 0x00);
    if (rc)
        return -1;
    phone_seen();
    return in ? bus->dev->control_pipe.buffer_idx : 0;
}

static __unused int phone_control(const tusb_control_request_t *req, uint8_t *data) {
    return phone_control_timeout(req, data, CTRL_TIMEOUT_MS);
}

// Every device answers GET_STATUS, a phone that left does not
static bool phone_alive(void) {
    static const tusb_control_request_t get_status = {
        .bmRequestType = 0x80, .bRequest = TUSB_REQ_GET_STATUS, .wLength = 2};
    uint8_t status[2];
    return phone_control_timeout(&get_status, status, 500) == 2;
}

// core0 watches this: no phone for long -> BOOTSEL (core1 may be stuck in a transfer)
volatile uint64_t pt_gone_since_us = 0;

static __unused void phone_lost(void) {
    plog("phone lost");
    if (!pt_gone_since_us)
        pt_gone_since_us = time_us_64();
    phone_gone = true;
}

// One transfer to or from a phone endpoint, waited for. Returns the length
// done, or -1.
static __unused int phone_xfer(uint8_t addr, uint8_t *buf, uint16_t len, uint32_t timeout_ms) {
    endpoint_t *ep = pio_ep(addr);
    if (!ep || !pio_usb_host_endpoint_transfer(0, PHONE_ADDR, addr, buf, len))
        return -1;
    absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
    while (ep->has_transfer) {
        if (time_reached(deadline)) {
            pio_usb_host_endpoint_abort_transfer(0, PHONE_ADDR, addr);
            return -1;
        }
        tight_loop_contents();
    }
    if (ep->failed_count >= PIO_MAX_RETRY)
        return -1;
    phone_seen();
    return ep->actual_len;
}

static void __no_inline_not_in_flash_func(park)(void) {
    uint32_t flags = save_and_disable_interrupts();
    paused = true;
    while (pause_req) {
    }
    paused = false;
    restore_interrupts(flags);
}

bool passthrough_paused(bool (*fn)(void)) {
    pause_req = true;
    while (!paused) {
    }
    bool r = fn();
    pause_req = false;
    while (paused) {
    }
    return r;
}

// One attempt to address the phone and read its descriptors. Logs only
// when the outcome changes, so a long wait does not flood the ring log.
static int attach_last_conn = -2, attach_last_rc = -1000;
static bool attach_try(void) {
    bus_reset_ep0_reopen(bus);
    uint8_t setup_dev[8] = {0x80, 6, 0, 1, 0, 0, 18, 0};
    int rc = bus_control_xfer(bus, setup_dev, dev_desc, 18, true, 200);
    int conn = bus->root->connected;
    if (conn != attach_last_conn || rc != attach_last_rc) {
        plog("t=%llu ms attach: connected %d, device descriptor %d",
             (unsigned long long)(time_us_64() / 1000), conn, rc);
        attach_last_conn = conn;
        attach_last_rc = rc;
    }
    if (rc != 0)
        return false;
    uint8_t setup_addr[8] = {0x00, 5, PHONE_ADDR, 0, 0, 0, 0, 0};
    rc = bus_control_xfer(bus, setup_addr, NULL, 0, false, 500);
    plog("attach: VID:PID %02x%02x:%02x%02x mps0 %u bcdUSB %02x%02x, set address %d",
         dev_desc[9], dev_desc[8], dev_desc[11], dev_desc[10], dev_desc[7], dev_desc[3],
         dev_desc[2], rc);
    if (rc != 0)
        return false;
    sleep_ms(2);
    pio_usb_host_endpoint_close(0, 0, 0x00);
    bus->dev->address = PHONE_ADDR;
    bus_open_ep0(bus, dev_desc[7] ? dev_desc[7] : 64);

    uint8_t setup_cfg[8] = {0x80, 6, 0, 2, 0, 0, 9, 0};
    rc = bus_control_xfer(bus, setup_cfg, cfg_desc, 9, true, 500);
    if (rc != 0) {
        plog("attach: config descriptor %d", rc);
        return false;
    }
    uint16_t total = cfg_desc[2] | cfg_desc[3] << 8;
    if (total > sizeof(cfg_desc))
        total = sizeof(cfg_desc);
    setup_cfg[6] = total;
    setup_cfg[7] = total >> 8;
    rc = bus_control_xfer(bus, setup_cfg, cfg_desc, total, true, 500);
    plog("attach: config %u bytes, rc %d", total, rc);
    return rc == 0;
}

// Address the phone and read its descriptors. Returns once it answers.
#define ATTACH_GIVEUP_MS 600000
static void __unused phone_attach_old(void);
static void phone_attach(void) {
    led_set(LED_CYAN, 300);
    if (!pt_gone_since_us)
        pt_gone_since_us = time_us_64();
    absolute_time_t giveup = make_timeout_time_ms(ATTACH_GIVEUP_MS);
    while (!attach_try()) {
        if (time_reached(giveup))
            reset_usb_boot(0, 0);
        if (pause_req)
            park();
        sleep_ms(500);
    }
    dev_desc[7] = 64;
    phone_gone = false;
    pt_gone_since_us = 0;
    led_set(LED_CYAN, 0);
}

static void __unused phone_attach_old(void) {
    led_set(LED_CYAN, 300);
    if (!pt_gone_since_us)
        pt_gone_since_us = time_us_64();
    absolute_time_t giveup = make_timeout_time_ms(ATTACH_GIVEUP_MS);
    for (;;) {
        if (time_reached(giveup)) {
            // no phone for a long time: hand the board to picotool
            reset_usb_boot(0, 0);
        }
        if (pause_req)
            park();
        bus_reset_ep0_reopen(bus);
        uint8_t setup_dev[8] = {0x80, 6, 0, 1, 0, 0, 18, 0};
        int rc = bus_control_xfer(bus, setup_dev, dev_desc, 18, true, 200);
        printf("phone: connected %d, device descriptor %d\n", bus->root->connected, rc);
        if (rc == 0) {
            uint8_t setup_addr[8] = {0x00, 5, PHONE_ADDR, 0, 0, 0, 0, 0};
            rc = bus_control_xfer(bus, setup_addr, NULL, 0, false, 500);
            printf("phone: set address %d\n", rc);
            if (rc == 0) {
                sleep_ms(2);
                pio_usb_host_endpoint_close(0, 0, 0x00);
                bus->dev->address = PHONE_ADDR;
                bus_open_ep0(bus, dev_desc[7] ? dev_desc[7] : 64);

                uint8_t setup_cfg[8] = {0x80, 6, 0, 2, 0, 0, 9, 0};
                rc = bus_control_xfer(bus, setup_cfg, cfg_desc, 9, true, 500);
                printf("phone: config descriptor %d\n", rc);
                if (rc == 0) {
                    uint16_t total = cfg_desc[2] | cfg_desc[3] << 8;
                    if (total > sizeof(cfg_desc))
                        total = sizeof(cfg_desc);
                    setup_cfg[6] = total;
                    setup_cfg[7] = total >> 8;
                    if (bus_control_xfer(bus, setup_cfg, cfg_desc, total, true, 500) == 0)
                        break;
                }
            }
        }
        sleep_ms(500);
    }
    // the computer side is full speed, with 64 byte packets on EP0
    dev_desc[7] = 64;
    phone_gone = false;
    pt_gone_since_us = 0;
    led_set(LED_CYAN, 0);
}

#if LIB_PICO_STDIO_USB

// The log has the USB-C port: only read the phone and print what it said
int passthrough_run(bus_t *b, __unused void *ctx) {
    extern volatile bool pio_usb_host_burst;
    pio_usb_host_burst = true;
    bus = b;
    phone_attach();
    uint16_t total = cfg_desc[2] | cfg_desc[3] << 8;
    printf("phone: VID:PID %02x%02x:%02x%02x, config %u bytes:", dev_desc[9], dev_desc[8],
           dev_desc[11], dev_desc[10], total);
    for (uint16_t i = 0; i < total && i < sizeof(cfg_desc); i++)
        printf("%s%02x", i % 16 ? " " : "\n  ", cfg_desc[i]);
    printf("\n");
    for (;;) {
        if (pause_req)
            park();
        printf("phone alive %d\n", phone_alive());
        sleep_ms(1000);
    }
}

#else

static void eps_close(void) {
    for (size_t i = 0; i < count_of(eps); i++) {
        if (eps[i].addr)
            pio_usb_host_endpoint_close(0, PHONE_ADDR, eps[i].addr);
        eps[i].addr = 0;
    }
}

static void ep_in_poll(struct ep *e) {
    e->to_pc = false;
    if (!phone_gone)
        pio_usb_host_endpoint_transfer(0, PHONE_ADDR, e->addr, e->buf, sizeof(e->buf));
}

// Open the endpoints of interface itf, alternate setting alt, on both sides
static void eps_open(uint8_t rhport, uint8_t itf, uint8_t alt) {
    for (size_t i = 0; i < count_of(eps); i++) {
        if (eps[i].addr && eps[i].itf == itf) {
            usbd_edpt_close(rhport, eps[i].addr);
            pio_usb_host_endpoint_close(0, PHONE_ADDR, eps[i].addr);
            eps[i].addr = 0;
        }
    }

    uint16_t total = cfg_desc[2] | cfg_desc[3] << 8;
    bool ours = false;
    for (uint16_t i = 0; i + 1 < total && cfg_desc[i]; i += cfg_desc[i]) {
        const uint8_t *d = &cfg_desc[i];
        if (d[1] == TUSB_DESC_INTERFACE)
            ours = d[2] == itf && d[3] == alt;
        if (!ours || d[1] != TUSB_DESC_ENDPOINT)
            continue;

        struct ep *e = ep_find(0);
        bool dev_ok = e && usbd_edpt_open(rhport, (const tusb_desc_endpoint_t *)d);
        bool host_ok = dev_ok && pio_usb_host_endpoint_open(0, PHONE_ADDR, d, false);
        plog("itf %u alt %u: ep %02x dev %d host %d", itf, alt, d[2], dev_ok, host_ok);
        if (!host_ok)
            continue;
        e->addr = d[2];
        e->itf = itf;
        if (e->addr & 0x80)
            ep_in_poll(e);
        else
            plog("  arm %02x: %d", e->addr, usbd_edpt_xfer(rhport, e->addr, e->buf, sizeof(e->buf)));
    }
}

//--------------------------------------------------------------------+
// What TinyUSB asks for
//--------------------------------------------------------------------+

static const uint8_t status_dev[18];
static const uint8_t status_cfg[18];

uint8_t const *tud_descriptor_device_cb(void) {
    return status_mode ? status_dev : dev_desc;
}

uint8_t const *tud_descriptor_configuration_cb(uint8_t index) {
    (void)index;
    return status_mode ? status_cfg : cfg_desc;
}

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
    static uint16_t str[128];
    if (status_mode)
        return NULL;
    tusb_control_request_t req = {
        .bmRequestType = 0x80,
        .bRequest = TUSB_REQ_GET_DESCRIPTOR,
        .wValue = TUSB_DESC_STRING << 8 | index,
        .wIndex = langid,
        .wLength = sizeof(str),
    };
    return phone_control(&req, (uint8_t *)str) >= 2 ? str : NULL;
}

// Any request the phone should answer
static bool forward(uint8_t rhport, uint8_t stage, tusb_control_request_t const *req) {
    static uint8_t data[4096];
    if (req->wLength > sizeof(data))
        return false;
    bool in = req->bmRequestType & 0x80;

    if (stage == CONTROL_STAGE_SETUP) {
        if (in) {
            int n = phone_control(req, data);
            return n >= 0 && tud_control_xfer(rhport, req, data, n);
        }
        if (req->wLength)
            return tud_control_xfer(rhport, req, data, req->wLength);
        return phone_control(req, NULL) == 0 && tud_control_status(rhport, req);
    }
    if (stage == CONTROL_STAGE_DATA && !in)
        return phone_control(req, data) == 0;
    return true;
}

bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *req) {
    if (req->bmRequestType == 0xc0 && req->bRequest == LOG_REQ && req->wValue == LOG_MAGIC &&
        req->wIndex == LOG_MAGIC) {
        if (stage != CONTROL_STAGE_SETUP)
            return true;
        size_t len = ringlog_len();
        size_t n = len < req->wLength ? len : req->wLength;
        return tud_control_xfer(rhport, req, (void *)ringlog_buf(), n);
    }
    if (req->bmRequestType == 0x40 && req->bRequest == BOOTSEL_REQ && req->wValue == LOG_MAGIC &&
        req->wIndex == LOG_MAGIC) {
        if (stage == CONTROL_STAGE_SETUP) {
            tud_control_status(rhport, req);
            return true;
        }
        if (stage == CONTROL_STAGE_ACK) {
            sleep_ms(20);
            reset_usb_boot(0, 0);
        }
        return true;
    }
    if (status_mode)
        return false;
    return forward(rhport, stage, req);
}

void tud_mount_cb(void) {
    if (status_mode)
        return;
    plog("mount, config %u", cfg_desc[5]);
    tusb_control_request_t req = {
        .bRequest = TUSB_REQ_SET_CONFIGURATION, .wValue = cfg_desc[5]};
    phone_control(&req, NULL);

    // alternate setting 0 of every interface
    uint16_t total = cfg_desc[2] | cfg_desc[3] << 8;
    for (uint16_t i = 0; i + 1 < total && cfg_desc[i]; i += cfg_desc[i]) {
        if (cfg_desc[i + 1] == TUSB_DESC_INTERFACE && cfg_desc[i + 3] == 0)
            eps_open(0, cfg_desc[i + 2], 0);
    }
}

static void drv_init(void) {
}

static void drv_reset(uint8_t rhport) {
    (void)rhport;
    eps_close();
}

// Claims one interface, or all of an interface association, with alternate
// settings and class descriptors. TinyUSB binds the interfaces of an IAD to
// whoever opens the first one. Endpoints open once it is configured.
static uint16_t drv_open(uint8_t rhport, tusb_desc_interface_t const *itf, uint16_t max_len) {
    (void)rhport;
    if (status_mode)
        return sizeof(tusb_desc_interface_t);
    uint8_t first = itf->bInterfaceNumber, count = 1;
    uint16_t total = cfg_desc[2] | cfg_desc[3] << 8;
    for (uint16_t i = 0; i + 3 < total && cfg_desc[i]; i += cfg_desc[i]) {
        if (cfg_desc[i + 1] == TUSB_DESC_INTERFACE_ASSOCIATION && cfg_desc[i + 2] == first)
            count = cfg_desc[i + 3];
    }

    const uint8_t *p = (const uint8_t *)itf, *end = p + max_len;
    const uint8_t *d = p + p[0];
    while (d < end && d[0] && d[1] != TUSB_DESC_INTERFACE_ASSOCIATION &&
           !(d[1] == TUSB_DESC_INTERFACE && (d[2] < first || d[2] >= first + count))) {
        d += d[0];
    }
    return d - p;
}

static bool drv_control(uint8_t rhport, uint8_t stage, tusb_control_request_t const *req) {
    bool set_itf = req->bmRequestType == 0x01 && req->bRequest == TUSB_REQ_SET_INTERFACE;
    if (stage == CONTROL_STAGE_SETUP)
        plog("ctl %02x %02x %04x %04x %u", req->bmRequestType, req->bRequest, req->wValue,
             req->wIndex, req->wLength);
    if (!forward(rhport, stage, req))
        return false;
    if (set_itf && stage == CONTROL_STAGE_SETUP)
        eps_open(rhport, req->wIndex, req->wValue);
    // a cleared halt on the computer side is cleared on the phone too, and
    // both data toggles start over
    if (req->bmRequestType == 0x02 && req->bRequest == TUSB_REQ_CLEAR_FEATURE &&
        stage == CONTROL_STAGE_SETUP) {
        endpoint_t *ep = pio_ep(req->wIndex);
        if (ep)
            ep->data_id = 0;
    }
    return true;
}

static bool drv_xfer(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t len) {
    struct ep *e = ep_find(ep_addr);
    if (!e)
        return false;

    if (ep_addr & 0x80) {
        // the computer has it, read the next piece from the phone
        ep_in_poll(e);
        return true;
    }

    int done = result == XFER_RESULT_SUCCESS ? phone_xfer(ep_addr, e->buf, len, BULK_TIMEOUT_MS) : -9;
    static uint32_t outs;
    if (outs++ < 20 || done != (int)len)
        plog("out %02x: %lu bytes, result %d, phone %d", ep_addr, (unsigned long)len, result, done);
    if (done != (int)len && result == XFER_RESULT_SUCCESS)
        phone_lost();
    usbd_edpt_xfer(rhport, ep_addr, e->buf, sizeof(e->buf));
    return true;
}

static const usbd_class_driver_t drv = {
    .name = "passthrough",
    .init = drv_init,
    .reset = drv_reset,
    .open = drv_open,
    .control_xfer_cb = drv_control,
    .xfer_cb = drv_xfer,
};

usbd_class_driver_t const *usbd_app_driver_get_cb(uint8_t *count) {
    *count = 1;
    return &drv;
}

//--------------------------------------------------------------------+

// IN data the phone sent goes on to the computer
static void ins_service(void) {
    for (size_t i = 0; i < count_of(eps); i++) {
        struct ep *e = &eps[i];
        if (!(e->addr & 0x80) || e->to_pc || phone_gone)
            continue;
        endpoint_t *ep = pio_ep(e->addr);
        if (!ep || ep->has_transfer)
            continue;
        if (ep->failed_count >= PIO_MAX_RETRY) {
            phone_lost();
            continue;
        }
        e->to_pc = true;
        phone_seen();
        usbd_edpt_xfer(0, e->addr, e->buf, ep->actual_len);
    }
}

/*
 * Status device (exploit failed): no phone, only the log and BOOTSEL vendor
 * requests, so the computer can read what happened and reflash the board.
 */
static const uint8_t status_dev[18] = {
    18, 1, 0x00, 0x02, 0xff, 0, 0, 64, 0x8a, 0x2e, 0x47, 0x47, 0x00, 0x01, 0, 0, 0, 1};
static const uint8_t status_cfg[18] = {
    9, 2, 18, 0, 1, 1, 0, 0x80, 50,
    9, 4, 0, 0, 0, 0xff, 0, 0, 0};

int status_run(__unused bus_t *b, __unused void *ctx) {
    status_mode = true;
    phone_gone = true;
    memcpy(dev_desc, status_dev, sizeof(status_dev));
    memcpy(cfg_desc, status_cfg, sizeof(status_cfg));
    tud_init(0);
    for (;;)
        tud_task();
}

int passthrough_run(bus_t *b, __unused void *ctx) {
    extern volatile bool pio_usb_host_burst;
    pio_usb_host_burst = true;
    bus = b;

    phone_attach();
    tud_init(0);

    phone_seen();
    int missed = 0;
    for (;;) {
        if (pause_req)
            park();
        tud_task();
        ins_service();

        // nothing else notices a phone that left while idle
        if (time_reached(probe_at)) {
            missed = phone_alive() ? 0 : missed + 1;
            if (missed >= 2)
                phone_lost();
            phone_seen();
        }

        if (phone_gone) {
            // While the phone is away the computer sees the status device
            // (2e8a:4747): log and BOOTSEL requests work during the wait.
            tud_disconnect();
            eps_close();
            status_mode = true;
            plog("t=%llu ms phone gone: status device while waiting",
                 (unsigned long long)(time_us_64() / 1000));
            if (!pt_gone_since_us)
                pt_gone_since_us = time_us_64();
            sleep_ms(50);
            tud_connect();
            absolute_time_t giveup = make_timeout_time_ms(ATTACH_GIVEUP_MS);
            for (;;) {
                absolute_time_t next = make_timeout_time_ms(500);
                while (!time_reached(next)) {
                    if (pause_req)
                        park();
                    tud_task();
                }
                if (time_reached(giveup))
                    reset_usb_boot(0, 0);
                if (attach_try())
                    break;
            }
            tud_disconnect();
            eps_close();
            status_mode = false;
            dev_desc[7] = 64;
            phone_gone = false;
            pt_gone_since_us = 0;
            plog("t=%llu ms phone back: passthrough",
                 (unsigned long long)(time_us_64() / 1000));
            sleep_ms(50);
            tud_connect();
            phone_seen();
            missed = 0;
        }
    }
}

#endif
