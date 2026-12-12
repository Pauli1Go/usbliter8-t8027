#include <pico/stdio.h>
#include <pico/time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hardware/clocks.h"
#include "hardware/watchdog.h"
#include "led.h"
#include "pico/stdlib.h"
#include "pico/bootrom.h"

#include "bus.h"
#include "exploit.h"
#include "usb.h"
#include "log.h"

#if WITH_AUTO_MODE

#define WITH_AUTO_REBOOT            (0)
#define FAILURE_REBOOT_DELAY_SEC    (3)
#define SUCCESS_REBOOT_DELAY_SEC    (5)

#define CONNECTION_FAIL_SLEEP_MS    (500)

__attribute__((noreturn))
void fatal_failure(void) {
    led_set_state(LED_STATE_ERROR);

#if WITH_AUTO_REBOOT
    printf("\nfatal failure, rebooting in %d seconds\n", FAILURE_REBOOT_DELAY_SEC);

    sleep_ms(FAILURE_REBOOT_DELAY_SEC * 1000);

    watchdog_reboot(0, SRAM_END, 1);
    while (1) {}

#else
    printf("\nfatal failure, spinning forever\n");

    while (1) {
        sleep_ms(100);
    }
#endif
}

#if USBLITER8_RUN446_DEMOTE_CHECK
int device_identify(uint16_t *cpid, bool *pwnd);

static int run446_demote_req(bus_t *b, void *ctx) {
    // DFU class OUT, bRequest 7 (CUSTOM_DEMOTE), no data stage.
    uint8_t setup[8] = { 0x21, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    *(int *)ctx = bus_control_xfer(b, setup, NULL, 0, false, 500);
    return 0;
}

struct run447_rb { int rc; uint32_t w[8]; };

static int run447_readback_req(bus_t *b, void *ctx) {
    // DFU class IN, bRequest 10 (CUSTOM_READBACK), 32 bytes.
    struct run447_rb *r = ctx;
    uint8_t setup[8] = { 0xA1, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x20, 0x00 };
    memset(r->w, 0, sizeof(r->w));
    r->rc = bus_control_xfer(b, setup, (uint8_t *)r->w, 32, true, 500);
    return 0;
}

static void run447_readback(const char *tag) {
    struct run447_rb r = { .rc = 99 };
    sleep_ms(200);
    usb_bus_reset_open_ep0();
    int ex = usb_bus_execute(run447_readback_req, &r, 1000 * 1000);
    printf("RUN447_READBACK %s exec=%d rc=%d magic=0x%08lx cpfm=0x%08lx prod=0x%08lx secure=0x%08lx reg000=0x%08lx reg300=0x%08lx reg304=0x%08lx end=0x%08lx\n",
           tag, ex, r.rc,
           (unsigned long)r.w[0], (unsigned long)r.w[1], (unsigned long)r.w[2],
           (unsigned long)r.w[3], (unsigned long)r.w[4], (unsigned long)r.w[5],
           (unsigned long)r.w[6], (unsigned long)r.w[7]);
}

static void run446_demote_check(void) {
    int rc = 99;
    run447_readback("before");
    sleep_ms(200);
    usb_bus_reset_open_ep0();
    int ex = usb_bus_execute(run446_demote_req, &rc, 1000 * 1000);
    printf("RUN446_DEMOTE exec=%d control_rc=%d (0=ACK,-1=STALL/err,-2=timeout)\n", ex, rc);
    run447_readback("after");
    sleep_ms(200);
    usb_bus_reset_open_ep0();
    uint16_t cpid = 0; bool pwnd = false;
    int id = device_identify(&cpid, &pwnd);
    printf("RUN446_POST_IDENTIFY rc=%d cpid=0x%04x pwnd=%d\n", id, cpid, (int)pwnd);
}
#endif

#if USBLITER8_PASSTHROUGH
#include "passthrough.h"
int device_identify(uint16_t *cpid, bool *pwnd);
#include "ringlog.h"

extern volatile uint64_t pt_gone_since_us;

__attribute__((noreturn))
static void idle_forever(void) {
    while (1) {
        sleep_ms(1000);
        uint64_t since = pt_gone_since_us;
        if (since && time_us_64() - since > 420ull * 1000 * 1000) {
            // core1 may be stuck in a host transfer; hand the board to picotool
            reset_usb_boot(0, 0);
        }
    }
}

__attribute__((noreturn))
static void go_passthrough(void) {
    printf("\nPASSTHROUGH: exposing the device on the board's USB-C port\n");
    usb_bus_start(passthrough_run, NULL);
    idle_forever();
}

__attribute__((noreturn))
static void go_status(void) {
    printf("\nSTATUS: exploit failed, status device only (log + BOOTSEL)\n");
    usb_bus_start(status_run, NULL);
    idle_forever();
}
#endif

__attribute__((noreturn))
void do_auto(void) {
    while (true) {
        int ret = exploit_run();

        /*
         * This case means not even device descriptor
         * could be queried
         *
         * On those boards with redundant resistor
         * it could mean that device was not even
         * connected yet
         *
         * So we sleep a bit, reset the bus and try again
         *
         * UPDATE: same behavior for already PWNED devices
         */
        if (ret == -2) {
#if USBLITER8_PASSTHROUGH
            // exploit_run's own identify said "no DFU" or "already PWNED".
            // Only now ask why, so a fresh DFU sees exactly the original
            // request sequence before the exploit (RUN449/451/452 failed
            // with an extra identify in front).
            {
                uint16_t cpid = 0; bool pwnd = false;
                usb_bus_reset_open_ep0();
                int idr = device_identify(&cpid, &pwnd);
                printf("PASSTHROUGH_CHECK identify=%d cpid=0x%04x pwnd=%d\n", idr, cpid, (int)pwnd);
                if ((idr == 0 && pwnd) || idr == -1) {
                    // pwned DFU, or an Apple non-DFU device (iBSS recovery)
                    go_passthrough();
                }
            }
#endif
            sleep_ms(CONNECTION_FAIL_SLEEP_MS);
            usb_bus_reset_open_ep0();
            continue;
        }

        /* no-go failure, bailing */
        if (ret != 0) {
#if USBLITER8_PASSTHROUGH
            go_status();
#else
            fatal_failure();
#endif
        }

        /* it all went well then */
        break;
    }

#if USBLITER8_RUN446_DEMOTE_CHECK
    run446_demote_check();
#endif
#if USBLITER8_PASSTHROUGH
    go_passthrough();
#endif

#if WITH_AUTO_REBOOT
    printf("\nsuccess, rebooting in %d seconds\n", SUCCESS_REBOOT_DELAY_SEC);

    sleep_ms(SUCCESS_REBOOT_DELAY_SEC * 1000);

    watchdog_reboot(0, SRAM_END, 1);
    while (1) {}
#else
    printf("\nsuccess, spinning forever\n");

    while (1) {
        sleep_ms(100);
    }
#endif
}

#else

static void help(void) {
    printf("'e'\texploit\n");
    printf("'r'\tbus reset\n");
    printf("'p'\treboot\n");
    printf("'h'\thelp\n");
}

void do_shell(void) {
    char buf[2] = { 0 };

    printf("\nDEBUG build, starting command prompt\n");

    printf("\n");
    help();
    printf("\n");

    while (1) {
        printf("> ");

        char c = stdio_getchar();

        printf("%c\n", c);

        switch (c) {
            case 'r': {
                printf("Resetting the bus...\n");
                usb_bus_reset_open_ep0();
                break;
            }

            case 'e': {
                usb_bus_reset_open_ep0();
                int ret = exploit_run();

                if (ret == -2) {
                    printf("failed to discover a device\n");
                }

                break;
            }

            case 'p': {
                printf("Rebooting the Pico...\n");

                sleep_ms(100);
                watchdog_reboot(0, SRAM_END, 1);
                while (1) {}
            }

            case 'h': {
                help();
                break;
            }

            default: {
                printf("Unknown command '%s'\n", buf);
                break;
            }
        }
    }
}

#endif

#ifndef USBLITER8_RP2350_SYS_KHZ
#define USBLITER8_RP2350_SYS_KHZ 156000
#endif

int main(void) {
    // PIO USB needs sys_clk to be a multiple of 12 MHz
#if PICO_RP2350
    set_sys_clock_khz(USBLITER8_RP2350_SYS_KHZ, true);
#elif PICO_RP2040
    set_sys_clock_khz(120000, true);
#else
#error What is this MCU even?
#endif

#if USBLITER8_WRAPPER_VBUS
    // RUN444 wrapper adaptation (only hardware glue, no exploit change):
    // GPIO8 PD_TX low (BC546 off, CC released), GPIO7 CC boost hi-Z,
    // GPIO10 VBUS enable high (2N7000 -> 5 V to the iPad).
    gpio_init(8);
    gpio_set_dir(8, GPIO_OUT);
    gpio_put(8, 0);
    gpio_init(7);
    gpio_set_dir(7, GPIO_IN);
    gpio_init(10);
    gpio_set_dir(10, GPIO_OUT);
    gpio_put(10, 1);
#endif

    led_init();
    led_set_state(LED_STATE_BOOTING);

    stdio_init_all();
#if USBLITER8_PASSTHROUGH
    ringlog_init();
#endif

    // this delay being long enough, seems to have
    // a HUGE impact on the exploit reliability
    sleep_ms(2000);

    led_set_state(LED_STATE_IDLE);

    printf("\n============ %s v%s ============\n", PICO_PROGRAM_NAME, PICO_PROGRAM_VERSION_STRING);
    printf("built for %s, PIO USB @ GP%d/%d (D+/D-)\n\n", BOARD_NAME, PIO_USB_DP_PIN_DEFAULT, PIO_USB_DP_PIN_DEFAULT + 1);
    printf("RUN444 clk_sys=%lu Hz start_khz=%u wrapper_vbus=%d\n\n",
           (unsigned long)clock_get_hz(clk_sys),
           (unsigned)USBLITER8_RP2350_SYS_KHZ, (int)USBLITER8_WRAPPER_VBUS);

#if PICO_RP2040
    printf("==========================================================\n");
    printf("WARNING: RP2040 reliability is not the best in many cases,\n");
    printf("you shall better switch to RP2350\n");
    printf("==========================================================\n");
    printf("\n");
#endif

    usb_start();
    usb_bus_init();
    usb_bus_wait_for_device();
    usb_bus_reset_open_ep0();

#if WITH_AUTO_MODE
    do_auto();
#else
    do_shell();
#endif
}
