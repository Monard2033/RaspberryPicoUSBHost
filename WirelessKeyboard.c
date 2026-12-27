#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "hardware/clocks.h"
#include "hardware/sync.h"
#include "hardware/spi.h"
#include "hardware/gpio.h"
#include "hardware/adc.h"
#include "hardware/pwm.h"
#include "hardware/flash.h"
#include "hardware/watchdog.h"
#include "hardware/structs/watchdog.h"
#include "hardware/structs/psm.h"
#include "hardware/structs/rosc.h"
#include "hardware/pll.h"
#include "hardware/xosc.h"
#include "pico/flash.h"
#include "bsp/board_api.h"
#include "tusb.h"
#include "host/usbh.h"
#include "pio_usb.h"
#include "pio_usb_ll.h"
#include "ota_layout.h"

#ifndef RUNTIME_LOGGING
#define RUNTIME_LOGGING 0
#endif

/* Strict OTA DFU receiver. The WirelessKeyboardSafe CMake target compiles
 * this file with the value 0: no DFU state machine, no flash writers, and
 * no reaction to any DFU ack payload — absolute immunity to a stray
 * flash_ota.exe. The main target keeps 1 (dormant unless addressed). */
#ifndef WIRELESS_KEYBOARD_OTA_SUPPORT
#define WIRELESS_KEYBOARD_OTA_SUPPORT 0
#endif

/* PIO-USB's full-speed receiver (usb_rx.pio) samples at 96 MHz, so clk_sys
 * must stay >= 96 MHz for a valid SM divider. 96 MHz is the lowest safe
 * setting; override with -DRP2040_SYS_CLOCK_KHZ=120000 to restore the
 * original clock. Must remain a multiple of 12 MHz for the TX program. */
#ifndef RP2040_SYS_CLOCK_KHZ
#define RP2040_SYS_CLOCK_KHZ 96000u
#endif

#if WIRELESS_KEYBOARD_OTA_SUPPORT
/* Declared before the logging macro so every runtime print, including calls
 * made from Core 0 HID callbacks and the Core 1 SPI worker, can be silenced
 * while DFU is moving pages.  stdio is a shared UART mutex and per-frame
 * diagnostics otherwise starve the reverse-ACK/flash pipeline. */
static volatile bool dfu_session_active;
#if RUNTIME_LOGGING
static bool dfu_uart_log_allowed(void)
{
    return !dfu_session_active;
}
#endif
#endif

#if !RUNTIME_LOGGING
#define printf(...) do { } while (0)
#elif WIRELESS_KEYBOARD_OTA_SUPPORT
#define printf(...) do { if (dfu_uart_log_allowed()) printf(__VA_ARGS__); } while (0)
#endif

/*--------------------------------------------------------------------+
 *  Pin assignments
 *--------------------------------------------------------------------*/
#define USB_HOST_DP_PIN   4   // D+  (D- is forced to DP_PIN + 1 = GP5 by the lib)

#define SPI_PORT          spi0
#define SPI_BAUD_HZ       8000000
#define PIN_SPI_MISO      16   // SPI0 RX  (Pin 21) <- nRF P0.08 (MISO)
#define PIN_SPI_CSN       17   // SPI0 CSn (Pin 22) -> nRF P0.22 (CSN)
#define PIN_SPI_SCK       18   // SPI0 SCK (Pin 24) -> nRF P0.17 (SCK)
#define PIN_SPI_MOSI      19   // SPI0 TX  (Pin 25) -> nRF P0.20 (MOSI)

#define KBD_REPORT_LEN    8    // boot report: modifier, reserved, key1..key6
#define LINK_FRAME_LEN    12
#define LINK_MAGIC        0xA5
#define LINK_VERSION      0x03
#define LINK_TYPE_KEYBOARD 0x01
#define LINK_TYPE_CONSUMER 0x02
#define LINK_TYPE_CONTROL  0x03
#define LINK_TYPE_BATTERY  0x04
#define LINK_TYPE_DFU_START     0x10
#define LINK_TYPE_DFU_DATA      0x11
#define LINK_TYPE_DFU_FINISH    0x12
#define LINK_TYPE_DFU_STATUS    0x13
#define LINK_TYPE_DFU_CRC       0x14
#define LINK_TYPE_DFU_ACTIVATE  0x15
#define LINK_TYPE_DFU_ABORT     0x16
#define LINK_TYPE_DFU_QUERY     0x17
#define LINK_CONTROL_SYSTEM_OFF 0x01
#define LINK_CONTROL_POLL_ACK   0x02
#define LINK_CONTROL_SESSION_RESET 0x03
/* Host-off System OFF variant: the Transmitter keeps querying the Receiver
 * about once a second and raises MISO (GP16) when the PC is back. */
#define LINK_CONTROL_HOST_SLEEP 0x04
#define LINK_ACK_MAGIC           0x5A
#define LINK_ACK_TYPE_LOCK_STATE 0x01
#define LINK_ACK_TYPE_DFU       0x02
#define LINK_ACK_TYPE_HOST_STATE  0x03  /* Receiver: data[0]=1 -> PC off   */
#define LINK_ACK_TYPE_LINK_STATUS 0x04  /* Transmitter: data[0]=1 -> no RX */
#define HOST_STATE_OFF          0x01
#define LINK_STATUS_DOWN        0x01

/* Host-off DORMANT: when the PC is off (Receiver reports a long USB suspend)
 * or the dongle is unreachable for HOST_LINK_LOST_MS, stop PIO-USB, power the
 * nRF52840 down and put the RP2040 into DORMANT with no wake source. Only a
 * power cycle (off -> on) brings the keyboard back. */
#ifndef HOST_OFF_DORMANT_ENABLE
#define HOST_OFF_DORMANT_ENABLE 1
#endif
/* Link-loss detector: dongle unplugged, or its PC cut the 5 V.
 * The Transmitter reports "no answer" only after one frame used every ESB
 * retry (5 x 7 transmissions, ~20 ms). A single miss proves nothing, so from
 * the first one the RP2040 probes every HOST_LINK_PROBE_MS. The host is gone
 * when every probe stayed unanswered for HOST_LINK_LOST_MS, with at least
 * HOST_LINK_LOST_MISSES separate frames. One answered frame clears the
 * streak, so a radio fade shorter than the window can never trigger it.
 * A false positive still costs little: the Transmitter's host-sleep queries
 * find the live Receiver and wake the keyboard again. */
#ifndef HOST_LINK_LOST_MS
#define HOST_LINK_LOST_MS        1000u
#endif
#define HOST_LINK_LOST_MISSES    8u
#define HOST_LINK_PROBE_MS       100u
/* Observations closer than this may describe the same failed frame. */
#define HOST_LINK_MISS_GAP_MS    50u
/* A streak that gets no further report for this long is void. */
#define HOST_LINK_STALE_MS       1000u
/* Never go DORMANT before the boot battery display has finished. */
#define HOST_OFF_MIN_UPTIME_MS   6000u
/* While the radio sleeps after RADIO_INACTIVITY_MS, wake it this often for a
 * short probe so a PC shut down after a long idle period is still noticed.
 * 0 disables the periodic check. */
#ifndef HOST_CHECK_INTERVAL_MS
#define HOST_CHECK_INTERVAL_MS   3000u
#endif
/* The result of poll N is visible on MISO from poll N+2 (the snapshot is
 * armed right after each transaction). The check polls at this pace until
 * the link has answered either way, or gives up after the timeout. */
#define HOST_CHECK_POLL_MS       40u
#define HOST_CHECK_TIMEOUT_MS    600u
#define HOST_OFF_RADIO_WAIT_MS   2000u

/* Idle DORMANT: after RADIO_INACTIVITY_MS without a key the whole keyboard
 * sleeps, not only the radio. The nRF52840 goes to System OFF as before; then
 * core 0 enables USB remote wakeup on the keyboard, stops SOF (the keyboard
 * suspends) and puts the RP2040 into DORMANT. A key press makes the keyboard
 * pull its idle-high data line low. That edge wakes the RP2040, which wakes
 * the nRF52840 and reboots into a clean session; the waking key is lost.
 * Hardware-proven 2026-12-27: only the pulled-up line may be armed. The
 * other line is held low by the weak RP2040 pull-down alone, and its noise
 * ended DORMANT within milliseconds.
 * Not entered while charging (the LED keeps showing the charge) or when the
 * keyboard does not declare and accept remote wakeup. In both cases the
 * radio-only sleep with its periodic host check stays as the fallback.
 * A PC that is off never waits for this timer: the link-loss detector above
 * sends the keyboard to DORMANT within seconds on its own. */
#ifndef IDLE_DORMANT_ENABLE
#define IDLE_DORMANT_ENABLE 1
#endif
#if !HOST_OFF_DORMANT_ENABLE
#undef IDLE_DORMANT_ENABLE
#define IDLE_DORMANT_ENABLE 0
#endif
/* Suspended bus settle time before the idle levels are read and armed. */
#define IDLE_DORMANT_BUS_SETTLE_MS 20u
#define IDLE_DORMANT_CONTROL_TIMEOUT_MS 250u

#define FLASH_STAGING_OFFSET (1024u * 1024u)   /* 1MB offset (safe for 2MB, 4MB, 8MB, 16MB) */
#define FLASH_STAGING_MAX_SIZE (900u * 1024u)  /* Up to 900KB firmware image size */

#define DFU_STATUS_IDLE         0x00u
#define DFU_STATUS_BUSY         0x01u
#define DFU_STATUS_OK           0x02u
#define DFU_STATUS_ERR_SIZE     0x03u
#define DFU_STATUS_ERR_CRC      0x04u
#define DFU_STATUS_ERR_FLASH    0x05u
#define DFU_STATUS_VERIFIED     0x06u
#define DFU_STATUS_ERR_TARGET   0x07u
#define DFU_STATUS_ERR_PROTOCOL 0x08u
#define DFU_STATUS_ERR_SESSION  0x09u
#define DFU_STATUS_ERR_STATE    0x0Au
#define DFU_STATUS_APPLYING     0x0Bu
#define DFU_STATUS_BOOT_OK      0x0Cu
#define DFU_STATUS_ABORTED      0x0Du
#ifndef RADIO_INACTIVITY_MS
#define RADIO_INACTIVITY_MS (5u * 60u * 1000u)
#endif
#define RADIO_OFF_SETTLE_MS 10u
/* Experimental post-CSN boot guard: queued inputs stay held during wake.
 * Validate wake after >=5 min idle; restore 250u if this 100u trial fails. */
#define RADIO_BOOT_WAIT_MS  20u
#define RADIO_WAKE_QUEUE_DEPTH 128u
#define SPI_INPUT_QUEUE_DEPTH 128u
#define RADIO_SLEEP_BLINK_COUNT 4u
#define RADIO_SLEEP_BLINK_HALF_PERIOD_MS 100u
#define SPI_MIN_GUARD_US     150u  /* physical min for SPIS thread re-arm    */
#define SPI_RETRY_GUARD_US   100u  /* pause between MISO-triggered retries   */
#define SPI_MAX_RETRIES      8u    /* safety cap (8 × ~116 us ≈ 1 ms worst)  */
#define SPI_ACK_POLL_MS 100u
#define SPI_ACK_POLL_IDLE_MS 250u
#define SPI_ACK_POLL_DFU_MS  1u
#define SPI_ACK_POLL_QUIET_MS 20u
#define OTA_RADIO_DISCOVERY_MS 30000u
#define DFU_APPLY_DELAY_MS 1500u
#define DFU_SESSION_TIMEOUT_MS 60000u
#define KEYBOARD_HID_STALL_RECOVERY_MS 250u
#define HID_ACTIVE_POLL_INTERVAL_MS 1u
#define HID_IDLE_POLL_INTERVAL_MS 8u
#define HID_INPUT_IDLE_TIMEOUT_MS 60000u
#define SONIX_KEYBOARD_EP_IN 0x81u
#define PIO_USB_ROOT_INDEX 0u
#define RP2040_WATCHDOG_TIMEOUT_MS 2000u
#define BATTERY_TELEMETRY_PERIOD_MS 20000u
#define BATTERY_HID_QUIET_GUARD_MS 50u
#define MAX_HID_REPORTS   8
#define MAX_CONSUMER_FIELDS 16
#define MAX_LED_LOCAL_USAGES 16
#define MAX_LED_OUTPUT_REPORT_LEN 16
#define HID_KEY_A         0x04
#define HID_KEY_D         0x07
#define HID_KEY_S         0x16
#define HID_KEY_W         0x1A
#define HID_KEY_CAPS_LOCK   0x39
#define HID_KEY_SCROLL_LOCK 0x47
#define HID_KEY_NUM_LOCK    0x53

#define HID_LED_NUM_LOCK    0x01
#define HID_LED_CAPS_LOCK   0x02
#define HID_LED_SCROLL_LOCK 0x04

#define HID_USAGE_PAGE_LEDS             0x08
#define HID_USAGE_PAGE_CONSUMER_CONTROL 0x0C
#define HID_USAGE_CONSUMER_CONTROL      0x01
#define HID_USAGE_CONSUMER_SCAN_NEXT    0x00B5
#define HID_USAGE_CONSUMER_SCAN_PREVIOUS 0x00B6
#define HID_USAGE_CONSUMER_PLAY_PAUSE   0x00CD
#define HID_USAGE_CONSUMER_MUTE         0x00E2
#define HID_USAGE_CONSUMER_VOLUME_UP    0x00E9
#define HID_USAGE_CONSUMER_VOLUME_DOWN  0x00EA

// --- Battery (read locally, RP2040 is the sole "brain" for this) --------
#define PIN_BATT_ADC      28   // GP28 = ADC2. Battery divider tap goes here.
#define BATT_ADC_INPUT    2    // adc_select_input() channel matching GP28
#define BATT_ADC_SCALE_NUM 9817u // Calibrated from 3712 mV reported vs 3912 mV measured; GP28 = 1294 mV
#define BATT_ADC_SCALE_DEN 4095u
#define BATT_VALID_MIN_MV  2800  // Reject impossible/corrupt 1S telemetry.
#define BATT_VALID_MAX_MV  4250
#define BATT_MIN_MV        3050  // User-selected 1S empty reference.
#define BATT_MAX_MV        4190  // Measured absolute full-charge voltage of this pack.
#define BATT_CHECK_MS      1000
#define BATT_BOOT_SHOW_MS  8000
#define BATT_EVENT_SHOW_MS 8000
#define BATT_PULSE_WINDOW_MS 2000
#define BATT_PULSE_PERIOD_MS 2500
#define BATT_LED_UPDATE_MS  20
#define BATT_POST_BOOT_SLOPE_GUARD_MS 3000
#define BATT_CV_THRESHOLD_MV     4100  // Above 4.10V (~90-95%), TP4056 enters CV mode
#define BATT_CHARGE_STEP_MV        15  // Sudden rise >= 15mV confirms 500mA plug-in (rejects 9-12mV backlight rebound)
#define BATT_CHARGE_SLOPE_MV        2  // Sustained rise >= 2mV in 15s confirms CC charging
#define BATT_CHARGE_STEP_CONFIRMS   2  // 2 samples (~500-1000ms delay) to enter CHARGING
#define BATT_UNPLUG_DROP_MV        14  // Drop >= 14mV from charge peak confirms charger disconnected
#define BATT_FULL_EXIT_MV        4120  // Voltage threshold to exit FULL after unplug
#define BATT_NO_RISE_TIMEOUT_S     600 // CC mode fallback timeout (10 min) if flat/falling
#define BATT_HISTORY_LEN           16  // 16 samples = 15-second rolling window at 1Hz

// --- RGB LED, driven locally by RP2040 PWM on GP7, GP8, GP9 (Catod Comun) ---
#define PIN_LED_R         7    // GP7 (Pin 10) - PWM3B
#define PIN_LED_G         8    // GP8 (Pin 11) - PWM4A
#define PIN_LED_B         9    // GP9 (Pin 12) - PWM4B
#define LED_PWM_WRAP      255   // 8-bit duty resolution
#define LED_COMMON_ANODE  0     // 0 = common cathode to GND, 1 = common anode to 3V3

#ifndef SPI_LINK_TEST_MODE
#define SPI_LINK_TEST_MODE 0   /* 1 = send 0xAA+counter pattern every 1s (diagnostic only) */
#endif

#ifndef USB_HOST_EVENT_OVERFLOW_SELFTEST
#define USB_HOST_EVENT_OVERFLOW_SELFTEST 0   /* 1 = probe the SPSC ring overflow path at boot */
#endif

#ifndef HOT_PATH_DEBUG
#define HOT_PATH_DEBUG    0   /* Per-report UART logging breaks 1 kHz operation. */
#endif

#ifndef PERIODIC_DEBUG
#define PERIODIC_DEBUG    0   /* Runtime UART summaries also pause USB servicing. */
#endif

#ifndef CONSUMER_DEBUG
#define CONSUMER_DEBUG    0   /* Set to 1 only for descriptor/raw diagnostics. */
#endif

#ifndef HID_DIAGNOSTIC_LOG
#define HID_DIAGNOSTIC_LOG 0 /* Bounded changed-report UART trace for DAPLink. */
#endif

#ifndef NULL_MOVEMENT_ENABLED
#define NULL_MOVEMENT_ENABLED 1 /* Null Movement (Snap Tap / SOCD Last Win) enabled for A/D and W/S */
#endif

#ifndef KEYBOARD_LED_SYNC_ENABLED
#define KEYBOARD_LED_SYNC_ENABLED 1
#endif

#define KEYBOARD_SE0_WATCHDOG_TIMEOUT_MS 500u

/*--------------------------------------------------------------------+
 *  USB keyboard state
 *--------------------------------------------------------------------*/
static uint8_t           kbd_dev_addr = 0;
static uint8_t           kbd_instance = 0;
static bool              kbd_is_mounted = false;
static uint8_t           previous_physical_report[KBD_REPORT_LEN];
static uint8_t           previous_output_report[KBD_REPORT_LEN];
static uint8_t           active_ad_key;
static uint8_t           active_ws_key;
static bool              previous_physical_valid;
static bool              previous_output_valid;
static uint8_t           keyboard_input_report_id;
static uint8_t           keyboard_led_output_report_id;
static uint8_t           keyboard_led_output_report_len = 1;
static uint16_t          keyboard_led_output_bit_offsets[3] = { 0, 1, 2 };
static bool              keyboard_uses_report_protocol;
static uint32_t          keyboard_last_report_ms;
static uint32_t          keyboard_recovery_after_ms;
static bool              keyboard_halt_recovery_pending;
static bool              keyboard_halt_recovery_in_progress;
static uint8_t           keyboard_consecutive_failed_count;
#if HID_DIAGNOSTIC_LOG
static uint32_t          keyboard_last_diagnostic_ms;
static uint32_t          hid_diagnostic_last_summary_ms;
#endif

struct link_input_frame {
    uint8_t magic;
    uint8_t version;
    uint8_t type;
    uint8_t sequence;
    uint8_t data[KBD_REPORT_LEN];
} __attribute__((packed));

_Static_assert(sizeof(struct link_input_frame) == LINK_FRAME_LEN,
               "SPI link frame must remain 12 bytes");

struct link_ack_frame {
    uint8_t magic;
    uint8_t version;
    uint8_t type;
    uint8_t sequence;
    uint8_t data[KBD_REPORT_LEN];
} __attribute__((packed));

_Static_assert(sizeof(struct link_ack_frame) == LINK_FRAME_LEN,
               "SPI ACK frame must remain 12 bytes");

struct consumer_field {
    uint8_t report_id;
    uint16_t bit_offset;
    uint8_t bit_size;
    uint16_t usage;
    bool is_array;
};

struct keyboard_input_layout {
    uint8_t report_id;
    uint16_t modifier_bit_offset;
    uint8_t modifier_bit_size;
    uint16_t key_bitmap_bit_offset;
    uint16_t key_bitmap_bit_count;
    bool has_modifier;
    bool has_key_bitmap;
};

struct hid_instance_state {
    uint8_t dev_addr;
    uint8_t report_count;
    tuh_hid_report_info_t reports[MAX_HID_REPORTS];
    uint8_t consumer_field_count;
    struct consumer_field consumer_fields[MAX_CONSUMER_FIELDS];
    bool has_consumer;
    uint8_t led_output_report_id;
    uint8_t led_output_report_len;
    uint16_t led_output_bit_offsets[3];
    bool has_led_output;
    struct keyboard_input_layout keyboard_layout;
    bool has_keyboard_layout;
};

static struct hid_instance_state hid_instances[CFG_TUH_HID];
static uint16_t previous_consumer_usage;
static bool previous_consumer_valid;

/* Timestamp of the last non-zero consumer usage.  Used by consumer_task as a
 * safety-release timeout so a lost consumer release (sticky key) does not
 * leave a usage permanently pressed.  Set before the dedup check so held keys
 * that re-send the same usage keep the timeout armed. */
static uint32_t consumer_press_ms;
static uint32_t const CONSUMER_SAFETY_RELEASE_MS = 2000;

/* When spi_queue_input rejects a consumer frame (queue full), the usage is
 * stashed here and retried on every consumer_task iteration.  The retry always
 * tracks the *latest* usage so press->release ordering is preserved even
 * across multiple queue-overflow events.  consumer_task checks this before the
 * safety-release timeout so queued releases (usage=0) take priority. */
static bool consumer_retry_pending;
static uint16_t consumer_retry_usage;

enum radio_power_state {
    RADIO_AWAKE,
    RADIO_POWERING_OFF,
    RADIO_SYSTEM_OFF,
    RADIO_WAKING,
};

static enum radio_power_state radio_power_state = RADIO_AWAKE;

/* Host-off state. Written on core 1 (SPI ACK + radio tasks); core 0 only
 * reads host_dormant_ready and then takes the whole chip down. */
static volatile bool host_off_requested;
static volatile bool host_dormant_ready;
#if IDLE_DORMANT_ENABLE
/* Core 1 asks, core 0 takes the chip down, new input withdraws the request. */
static volatile bool idle_dormant_requested;
/* Core 0: the keyboard cannot wake a DORMANT RP2040; radio-only sleep stays. */
static volatile bool idle_dormant_unsupported;
/* Core 0 only: host_enter_dormant() was called for the idle sleep. */
static bool idle_dormant_active;
/* Core 0 only: consecutive failed attempts to enable remote wakeup. */
static uint8_t idle_dormant_failures;
static bool battery_allows_idle_dormant(void);
#endif
static uint32_t host_off_requested_ms;
static bool host_link_down_valid;
static uint32_t host_link_down_since_ms;
static uint32_t host_link_miss_ms;
static uint32_t host_link_news_ms;
static uint8_t host_link_misses;
static bool radio_host_check_active;
static bool radio_host_check_answered;
static uint32_t radio_host_check_started_ms;
static bool radio_host_check_quiet_sleep;
static uint32_t radio_host_check_due_ms;
static uint32_t radio_last_activity_ms;
static uint32_t radio_transition_after_ms;
static bool radio_wake_requested;
static uint32_t hid_activity_hash[CFG_TUH_HID];
static uint16_t hid_activity_len[CFG_TUH_HID];
static bool hid_activity_valid[CFG_TUH_HID];
static bool hid_receive_rearm_pending[CFG_TUH_HID];
static uint32_t hid_last_real_activity_ms;
static bool hid_poll_idle;
static bool hid_keyboard_held;
static uint8_t hid_last_delivered_keyboard_global[KBD_REPORT_LEN];
static bool hid_last_delivered_keyboard_global_valid;
static uint8_t hid_last_keyboard_global[KBD_REPORT_LEN];
static bool hid_last_keyboard_global_valid;
static bool hid_consumer_held;
static bool hid_consumer_held_by_instance[CFG_TUH_HID];
static uint32_t hid_poll_fast_grace_until_ms;
static bool hid_poll_fast_grace_active;
static uint8_t hid_last_keyboard_report[CFG_TUH_HID][KBD_REPORT_LEN];
static bool hid_last_keyboard_valid[CFG_TUH_HID];
static uint16_t hid_last_consumer_usage[CFG_TUH_HID];
static bool hid_last_consumer_valid[CFG_TUH_HID];
static uint8_t hid_last_delivered_keyboard[CFG_TUH_HID][KBD_REPORT_LEN];
static bool hid_last_delivered_keyboard_valid[CFG_TUH_HID];
static uint16_t hid_last_delivered_consumer[CFG_TUH_HID];
static bool hid_last_delivered_consumer_valid[CFG_TUH_HID];
static void led_pwm_enable(bool enable);

/* PIO-USB is timing-sensitive: core 0 owns the TinyUSB/PIO-USB host callbacks
 * and is the sole producer into this lock-free ring; core 1 owns SPI/radio and
 * is the sole consumer (usb_host_event_task).  No callback may wait for SPI or
 * issue radio traffic.  At 1 kHz this leaves 64 complete keyboard states
 * (64 ms) of headroom without allocation or locks.
 *
 * SPSC invariant: usb_host_event_head is written only by the producer and
 * usb_host_event_tail only by the consumer, so neither index needs an atomic
 * read-modify-write.  usb_host_event_push() must therefore never touch
 * usb_host_event_tail; on a full ring it drops the newest event (see below). */
#define USB_HOST_EVENT_QUEUE_DEPTH 64u
_Static_assert((USB_HOST_EVENT_QUEUE_DEPTH &
                (USB_HOST_EVENT_QUEUE_DEPTH - 1u)) == 0,
               "USB host event queue depth must be a power of two");
enum usb_host_event_type {
    USB_HOST_EVENT_DEVICE_MOUNT,
    USB_HOST_EVENT_DEVICE_UMOUNT,
    USB_HOST_EVENT_KEYBOARD_MOUNT,
    USB_HOST_EVENT_KEYBOARD_UMOUNT,
    USB_HOST_EVENT_KEYBOARD_REPORT,
    USB_HOST_EVENT_CONSUMER_REPORT,
};
struct usb_host_event {
    uint8_t type;
    uint8_t dev_addr;
    uint8_t instance;
    uint8_t data[KBD_REPORT_LEN];
};
static struct usb_host_event usb_host_event_queue[USB_HOST_EVENT_QUEUE_DEPTH];
static volatile uint8_t usb_host_event_head;      /* producer (core 0) only */
static volatile uint8_t usb_host_event_tail;      /* consumer (core 1) only */
static volatile uint32_t usb_host_event_overruns; /* producer (core 0) only */

static inline bool usb_host_event_ring_is_empty(void)
{
    return usb_host_event_head == usb_host_event_tail;
}

static bool usb_host_event_push(uint8_t type, uint8_t dev_addr,
                                uint8_t instance, uint8_t const *data)
{
    uint8_t const head = usb_host_event_head;
    uint8_t const next = (uint8_t)((head + 1u) &
                                   (USB_HOST_EVENT_QUEUE_DEPTH - 1u));
    if (next == usb_host_event_tail) {
        /* Ring full: drop the NEWEST event.  Advancing the tail here would
         * make the producer a second writer of the consumer's read cursor;
         * pop()'s read-modify-write could then lose an update and skew
         * head/tail permanently for that mount (stale ghost key, or input
         * seen as empty and dropped).  Dropping the newest keeps exactly one
         * writer per index.  The ring retains the oldest DEPTH-1 events;
         * because every KEYBOARD_REPORT is an absolute snapshot, the next
         * report the keyboard sends on any state change re-syncs the consumer,
         * so a deferred report cannot leave a key latched.  Only reachable
         * when the consumer is starved (e.g. the 1-2 s dfu_flash_* spins
         * during OTA); normal operation never reaches it. */
        ++usb_host_event_overruns;
        return false;
    }

    struct usb_host_event *event = &usb_host_event_queue[head];
    event->type = type;
    event->dev_addr = dev_addr;
    event->instance = instance;
    if (data != NULL) memcpy(event->data, data, KBD_REPORT_LEN);
    else memset(event->data, 0, KBD_REPORT_LEN);
    __dmb();
    usb_host_event_head = next;
    /* Wake core 1 immediately if it is idle-napping; without this, USB input
     * would wait for its bounded timer nap to expire. */
    __sev();
    return true;
}

static bool usb_host_event_pop(struct usb_host_event *event)
{
    uint8_t const tail = usb_host_event_tail;
    if (tail == usb_host_event_head) return false;

    __dmb();
    *event = usb_host_event_queue[tail];
    __dmb();
    usb_host_event_tail = (uint8_t)((tail + 1u) &
                                    (USB_HOST_EVENT_QUEUE_DEPTH - 1u));
    return true;
}

#if USB_HOST_EVENT_OVERFLOW_SELFTEST
/* Diagnostic (default off).  Exercises the overflow path deterministically on
 * core 0 before core 1 is launched: fill the ring past capacity, verify the
 * producer dropped the newest events and counted each drop, then drain and
 * confirm FIFO order plus an empty ring (head == tail proves no index skew).
 * The result is kept in a volatile and a failure panics, so the probe stays
 * observable even when the release build compiles printf() away
 * (RUNTIME_LOGGING == 0). */
static volatile bool usb_host_event_selftest_ok;

static void usb_host_event_overflow_selftest(void)
{
    uint32_t const limit = USB_HOST_EVENT_QUEUE_DEPTH + 10u;
    uint32_t accepted = 0;
    uint32_t const overruns_before = usb_host_event_overruns;

    for (uint32_t i = 0; i < limit; ++i) {
        uint8_t data[KBD_REPORT_LEN] = { 0 };
        data[0] = (uint8_t)i;
        if (usb_host_event_push(USB_HOST_EVENT_KEYBOARD_REPORT, 1, 0, data)) {
            ++accepted;
        }
    }

    uint32_t const overruns = usb_host_event_overruns - overruns_before;
    bool ok = (accepted == USB_HOST_EVENT_QUEUE_DEPTH - 1u) &&
              (overruns == (limit - accepted));

    struct usb_host_event event;
    uint32_t drained = 0;
    while (usb_host_event_pop(&event)) {
        if (event.type != USB_HOST_EVENT_KEYBOARD_REPORT ||
            event.data[0] != (uint8_t)drained) {
            ok = false;
        }
        ++drained;
    }
    if (drained != accepted || usb_host_event_tail != usb_host_event_head) {
        ok = false;
    }

    usb_host_event_selftest_ok = ok;
    printf("[SELFTEST] usb_host_event overflow: accepted=%u overruns=%u "
           "drained=%u %s\n",
           (unsigned)accepted, (unsigned)overruns, (unsigned)drained,
           ok ? "PASS" : "FAIL");
    if (!ok) panic("usb_host_event overflow selftest failed");
}
#endif

struct pending_radio_input {
    uint8_t type;
    uint8_t data[KBD_REPORT_LEN];
};

static struct pending_radio_input radio_wake_queue[RADIO_WAKE_QUEUE_DEPTH];
static uint8_t radio_wake_queue_head;
static uint8_t radio_wake_queue_count;
static struct pending_radio_input spi_input_queue[SPI_INPUT_QUEUE_DEPTH];
static uint8_t spi_input_queue_head;
static uint8_t spi_input_queue_count;
static bool radio_sleep_indicator_active;
static uint32_t radio_sleep_indicator_started_ms;
static uint8_t spi_sequence;
static uint8_t spi_control_sequence;
static struct link_input_frame spi_retry_frame;
static bool spi_retry_pending;
static uint32_t spi_retry_after_us;
static uint8_t spi_retry_count;
static uint32_t spi_frames_lost;
static uint32_t spi_miso_retries;
static uint8_t last_transport_keyboard[KBD_REPORT_LEN];
static bool last_transport_keyboard_valid;
static uint16_t last_transport_consumer_usage;
static bool last_transport_consumer_valid;
static struct pending_radio_input battery_spi_pending_frame;
static bool battery_spi_pending;
static uint32_t spi_last_ack_poll_ms;

static uint8_t remote_keyboard_led_state;
static uint8_t remote_keyboard_led_sequence;
static uint8_t remote_keyboard_led_epoch;
static bool remote_keyboard_led_valid;

/* Locally simulated keyboard lock state. */
static volatile uint8_t  keyboard_led_state;
static volatile uint8_t  keyboard_target_led_state = HID_LED_NUM_LOCK;
static uint8_t           keyboard_rendered_led_state = 0xFF;
#if KEYBOARD_LED_SYNC_ENABLED
static uint8_t           keyboard_led_tx_report[MAX_LED_OUTPUT_REPORT_LEN];
static uint8_t           keyboard_led_tx_state;
#endif
static uint8_t           keyboard_lock_pressed;
static volatile bool     keyboard_led_update_pending;
static volatile bool     keyboard_led_transfer_active;
static volatile uint32_t keyboard_led_retry_after_ms;

static bool              battery_tx_pending;
static bool              battery_material_step;
static uint32_t          battery_last_tx_ms;
static uint32_t          battery_last_check_ms;
static uint8_t           battery_sequence;

static uint32_t total_hid_reports_received = 0;
static uint32_t total_spi_frames_sent      = 0;
static uint32_t total_output_reports_sent  = 0;

enum { BLINK_NOT_MOUNTED = 250, BLINK_MOUNTED = 1000, BLINK_SUSPENDED = 2500 };
static volatile uint32_t blink_interval_ms = BLINK_NOT_MOUNTED;
static volatile uint8_t pending_descriptor_dev_addr;
static volatile uint32_t descriptor_dump_after_ms;

/*--------------------------------------------------------------------+
 *  SPI master bridge to the nRF52840 (SPI slave). The fixed 12-byte frame
 *  carries either an 8-byte boot keyboard state, a normalized 16-bit Consumer
 *  Control usage, or a low-priority latest-state Battery record. RGB control
 *  remains local; the RP2040 remains the battery measurement authority.
 *--------------------------------------------------------------------*/
static void spi_master_init(void)
{
    spi_init(SPI_PORT, SPI_BAUD_HZ);
    spi_set_format(SPI_PORT, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);

    gpio_set_function(PIN_SPI_SCK,  GPIO_FUNC_SPI);
    gpio_set_function(PIN_SPI_MOSI, GPIO_FUNC_SPI);
    gpio_set_function(PIN_SPI_MISO, GPIO_FUNC_SPI);
    gpio_pull_up(PIN_SPI_MISO);

    gpio_init(PIN_SPI_CSN);
    gpio_set_dir(PIN_SPI_CSN, GPIO_OUT);
    gpio_put(PIN_SPI_CSN, 1);

    printf("[SPI] Master init OK: %d Hz, SCK=GP%d MOSI=GP%d MISO=GP%d ACK CSN=GP%d\n",
           SPI_BAUD_HZ, PIN_SPI_SCK, PIN_SPI_MOSI, PIN_SPI_MISO, PIN_SPI_CSN);
#if SPI_LINK_TEST_MODE
    printf("[SPI] *** LINK TEST MODE ENABLED ***\n");
#endif
}

static bool spi_sequence_is_newer(uint8_t sequence, uint8_t previous)
{
    return (int8_t)(sequence - previous) > 0;
}

static bool pending_radio_queue_push(struct pending_radio_input *queue,
                                     uint8_t *head, uint8_t *count,
                                     uint8_t depth, uint8_t type,
                                     const uint8_t data[KBD_REPORT_LEN])
{
    if (*count >= depth) return false;

    uint8_t const tail = (uint8_t)((*head + *count) % depth);
    queue[tail].type = type;
    memcpy(queue[tail].data, data, KBD_REPORT_LEN);
    ++(*count);
    return true;
}

static bool pending_radio_queue_pop(struct pending_radio_input *queue,
                                    uint8_t *head, uint8_t *count,
                                    uint8_t depth,
                                    struct pending_radio_input *output)
{
    if (*count == 0) return false;

    *output = queue[*head];
    *head = (uint8_t)((*head + 1u) % depth);
    --(*count);
    return true;
}

#if WIRELESS_KEYBOARD_OTA_SUPPORT
/* Strict OTA DFU session state (ported from codex/rp2040-ota-strict, link
 * protocol 0x03).  Every PC command carries a session id (data[1]) and the
 * reverse-ACK frame sequence as a command token; every reply echoes both so
 * the tool can match responses to commands.  Flash writes run in bounded
 * flash_safe_execute windows: staging erase is chunked per 4 kB sector with
 * the watchdog fed between chunks, streaming programs one 256-byte page at a
 * time, and the final slot swap runs on core 0 after core 1 has been reset,
 * so the apply path never executes from flash while SSI is in command mode. */
static uint32_t dfu_total_size;
static uint32_t dfu_expected_crc32;
static uint32_t dfu_bytes_accepted;
static uint32_t dfu_bytes_committed;
static uint8_t dfu_page_buffer[FLASH_PAGE_SIZE];
static uint16_t dfu_page_buffer_len;
static uint8_t dfu_session;
static uint8_t dfu_last_command_token;
static uint8_t dfu_last_command;
static uint8_t dfu_last_chunk_seq;
static uint8_t dfu_last_status;
static uint8_t dfu_last_detail;
static uint32_t dfu_last_status_value;
static bool dfu_crc_received;
static bool dfu_image_verified;
static bool dfu_last_command_valid;
static bool dfu_apply_pending;
static uint32_t dfu_apply_after_ms;
static uint32_t dfu_last_progress_ms;
static volatile bool dfu_apply_requested;
static volatile uint32_t dfu_apply_size;
static uint8_t dfu_boot_report_count;
static uint32_t dfu_boot_report_after_ms;

static volatile uint8_t  dfu_core0_flash_cmd;
static volatile uint32_t dfu_core0_flash_offset;
static volatile uint32_t dfu_core0_flash_size;
static const uint8_t * volatile dfu_core0_flash_data;
static volatile bool     dfu_core0_flash_done;

static void __no_inline_not_in_flash_func(dfu_core0_flash_exec)(void)
{
    if (!dfu_core0_flash_cmd) return;

    uint32_t const ints = save_and_disable_interrupts();
    if (dfu_core0_flash_cmd == 1) {
        flash_range_erase(dfu_core0_flash_offset, dfu_core0_flash_size);
    } else if (dfu_core0_flash_cmd == 2) {
        flash_range_program(dfu_core0_flash_offset, dfu_core0_flash_data,
                            dfu_core0_flash_size);
    }
    restore_interrupts(ints);

    __dmb();
    dfu_core0_flash_cmd = 0;
    dfu_core0_flash_done = true;
    __sev();
}

static bool __no_inline_not_in_flash_func(dfu_flash_erase)(uint32_t offset, uint32_t size)
{
    dfu_core0_flash_offset = offset;
    dfu_core0_flash_size = size;
    dfu_core0_flash_data = NULL;
    dfu_core0_flash_done = false;
    __dmb();
    dfu_core0_flash_cmd = 1;
    __sev();

    uint32_t const start = time_us_32();
    while (!dfu_core0_flash_done) {
        if ((uint32_t)(time_us_32() - start) > 2000000u) {
            return false;
        }
        tight_loop_contents();
    }
    return true;
}

static bool __no_inline_not_in_flash_func(dfu_flash_program)(uint32_t offset,
                                                             const uint8_t *data,
                                                             uint32_t size)
{
    dfu_core0_flash_offset = offset;
    dfu_core0_flash_size = size;
    dfu_core0_flash_data = data;
    dfu_core0_flash_done = false;
    __dmb();
    dfu_core0_flash_cmd = 2;
    __sev();

    uint32_t const start = time_us_32();
    while (!dfu_core0_flash_done) {
        if ((uint32_t)(time_us_32() - start) > 1000000u) {
            return false;
        }
        tight_loop_contents();
    }
    return true;
}



static bool spi_queue_input(uint8_t type, const uint8_t data[KBD_REPORT_LEN]);

static void dfu_send_status(uint8_t status, uint8_t session,
                            uint8_t command_token, uint8_t detail,
                            uint32_t value)
{
    uint8_t data[KBD_REPORT_LEN] = {
        status,
        session,
        command_token,
        detail,
        (uint8_t)value,
        (uint8_t)(value >> 8),
        (uint8_t)(value >> 16),
        (uint8_t)(value >> 24),
    };
    (void)spi_queue_input(LINK_TYPE_DFU_STATUS, data);
}

static void dfu_reply(uint8_t status, uint8_t detail, uint32_t value)
{
    dfu_last_status = status;
    dfu_last_detail = detail;
    dfu_last_status_value = value;
    dfu_send_status(status, dfu_session, dfu_last_command_token, detail,
                    value);
}

static void dfu_repeat_last_reply(void)
{
    dfu_send_status(dfu_last_status, dfu_session, dfu_last_command_token,
                    dfu_last_detail, dfu_last_status_value);
}

static void dfu_reset_session(void)
{
    dfu_total_size = 0;
    dfu_expected_crc32 = 0;
    dfu_bytes_accepted = 0;
    dfu_bytes_committed = 0;
    dfu_page_buffer_len = 0;
    dfu_session_active = false;
    dfu_crc_received = false;
    dfu_image_verified = false;
    dfu_last_chunk_seq = 0u;
    dfu_boot_report_count = 20u;
}

/* A START enables the high-rate DFU poll path and suppresses the normal
 * radio/battery worker.  A vanished host must therefore have a bounded way
 * back to the ordinary idle path.  Only accepted session progress refreshes
 * this clock; QUERY, retries, and duplicate DATA frames do not. */
static void dfu_note_session_progress(uint32_t now)
{
    dfu_last_progress_ms = now;
    radio_last_activity_ms = now;
}

static void dfu_timeout_task(void)
{
    if (!dfu_session_active || dfu_apply_pending || dfu_apply_requested) {
        return;
    }

    uint32_t const now = board_millis();
    if ((uint32_t)(now - dfu_last_progress_ms) < DFU_SESSION_TIMEOUT_MS) {
        return;
    }

    dfu_reset_session();
    dfu_apply_pending = false;
}

static bool dfu_flush_page(void)
{
    if (dfu_page_buffer_len == 0u) return true;

    for (uint16_t i = dfu_page_buffer_len; i < FLASH_PAGE_SIZE; ++i) {
        dfu_page_buffer[i] = 0xFFu;
    }
    if (!dfu_flash_program(FLASH_STAGING_OFFSET + dfu_bytes_committed,
                           dfu_page_buffer, FLASH_PAGE_SIZE)) {
        return false;
    }
    dfu_bytes_committed += dfu_page_buffer_len;
    dfu_page_buffer_len = 0;
    return true;
}

/* Without the Etapa B bootloader, ACTIVATE itself records what was applied:
 * the page is unused by the current single-app layout, survives the reboot,
 * and gives QUERY/BOOT_OK a real, CRC-protected answer. */
static bool dfu_write_install_metadata(void)
{
    struct ota_install_metadata metadata;
    uint8_t *raw = (uint8_t *)&metadata;

    for (size_t i = 0; i < sizeof(metadata); ++i) raw[i] = 0xFFu;
    metadata.magic = OTA_METADATA_MAGIC;
    metadata.format = OTA_METADATA_FORMAT;
    metadata.target = OTA_TARGET_RP2040;
    metadata.protocol = OTA_PROTOCOL_VERSION;
    metadata.board_id = OTA_BOARD_WEACT_RP2040_4MB;
    metadata.session = dfu_session;
    metadata.command_token = dfu_last_command_token;
    metadata.image_size = dfu_total_size;
    metadata.image_crc32 = dfu_expected_crc32;
    metadata.immutable_crc32 = ota_metadata_immutable_crc(&metadata);
    metadata.state = OTA_METADATA_STATE_INSTALLED;

    return dfu_flash_erase(OTA_METADATA_OFFSET, FLASH_SECTOR_SIZE) &&
           dfu_flash_program(OTA_METADATA_OFFSET,
                             (const uint8_t *)&metadata, FLASH_PAGE_SIZE);
}

/* The staged image is a complete flash image (boot2 at 0, ARM vectors at
 * 0x100).  Reject anything that is not a plausible application for this
 * board even when its CRC matches, so a wrong-device or wrong-slot package
 * can never overwrite the running application. */
static bool dfu_staged_image_vectors_valid(void)
{
    const uint32_t *const vectors =
        (const uint32_t *)(XIP_BASE + FLASH_STAGING_OFFSET + 0x100u);
    uint32_t const stack_pointer = vectors[0];
    uint32_t const reset_handler = vectors[1];

    return stack_pointer >= SRAM_BASE && stack_pointer <= SRAM_END &&
           (reset_handler & 1u) != 0u &&
           (reset_handler & ~1u) >= XIP_BASE + 0x100u &&
           (reset_handler & ~1u) < XIP_BASE + FLASH_STAGING_OFFSET;
}

/* Called from the core 0 main loop once core 1 has requested the swap, so
 * multicore_reset_core1() runs in its documented core 0 direction and only
 * one core exists from here on. The watchdog is disabled for the bounded
 * erase/program transaction and re-armed by the SRAM restart helper below. */
static uint8_t dfu_swap_sram_buffer[128 * 1024];

/* IMPORTANT: erase/program of Slot 0 (flash offset 0) destroys the running
 * image's own XIP content. Every instruction executed while Slot 0 is
 * erased/rewritten must live in SRAM. watchdog_update() sits in .text
 * (XIP flash), so calling it here would jump into erased flash. The 2 s
 * watchdog is disabled BEFORE the first erase and the whole swap runs
 * watchdog-free; erase+program of 128 KB completes well within a single
 * transaction with interrupts masked. flash_range_erase/program are
 * RAM-resident SDK functions.
 *
 * The restart helper below is deliberately kept as raw SRAM code. DO NOT
 * CHANGE its SRAM-only implementation or the IRQ-masked reset invariant:
 * after Slot 0 is erased, SDK calls may resolve into the old XIP image and
 * IRQ vectors are stale. Preserve this memo for future code changes once the
 * final reboot path is confirmed working on the target hardware.
 * HARDWARE VALIDATED 2026-10-05: payload 74120, CRC32 0xED0CD8FB;
 * OTA restart succeeded and PIO USB keyboard returned immediately to working
 * state without a power cycle. */

/* RP2040 watchdog reboot sequence, expressed only as MMIO so it remains
 * valid after the old XIP image has been erased. The SDK's _watchdog_enable()
 * resets every watchdog-selected block except ROSC/XOSC, clears debug pause,
 * loads the 2 s timeout (RP2040 watchdog ticks at 2x), and enables it. The
 * final trigger performs a normal flash boot and clears scratch4. */
static void __no_inline_not_in_flash_func(dfu_restart_from_sram)(void)
{
    volatile uint32_t *const watchdog_ctrl =
        (volatile uint32_t *)(WATCHDOG_BASE + WATCHDOG_CTRL_OFFSET);
    volatile uint32_t *const watchdog_load =
        (volatile uint32_t *)(WATCHDOG_BASE + WATCHDOG_LOAD_OFFSET);
    volatile uint32_t *const watchdog_scratch4 =
        (volatile uint32_t *)(WATCHDOG_BASE + WATCHDOG_SCRATCH4_OFFSET);
    volatile uint32_t *const psm_wdsel =
        (volatile uint32_t *)(PSM_BASE + PSM_WDSEL_OFFSET);

    /* Keep the normal flash path selected and stop any previous watchdog. */
    *watchdog_ctrl &= ~WATCHDOG_CTRL_ENABLE_BITS;
    *watchdog_scratch4 = 0u;

    /* Reset all watchdog-selected blocks, except ROSC and XOSC. */
    *psm_wdsel |= PSM_WDSEL_BITS & ~(PSM_WDSEL_ROSC_BITS | PSM_WDSEL_XOSC_BITS);

    /* Do not pause during debug; this is the SDK's pause_on_debug=false path. */
    *watchdog_ctrl &= ~(WATCHDOG_CTRL_PAUSE_DBG0_BITS |
                        WATCHDOG_CTRL_PAUSE_DBG1_BITS |
                        WATCHDOG_CTRL_PAUSE_JTAG_BITS);
    *watchdog_load = RP2040_WATCHDOG_TIMEOUT_MS * 2000u;
    *watchdog_ctrl |= WATCHDOG_CTRL_ENABLE_BITS;
    *watchdog_ctrl |= WATCHDOG_CTRL_TRIGGER_BITS;

    /* The reset must win while interrupts remain masked; never return into
     * code or a vector table that may have been erased/replaced. */
    for (;;) {
        __asm volatile("nop");
    }
}

static void __no_inline_not_in_flash_func(dfu_apply_and_reboot)(uint32_t size)
{
    /* 0. Stop Core 1 completely to prevent XIP instruction fetch collisions */
    multicore_reset_core1();

    uint32_t const aligned_size = (size + FLASH_SECTOR_SIZE - 1u) & ~(FLASH_SECTOR_SIZE - 1u);
    if (aligned_size > sizeof(dfu_swap_sram_buffer)) {
        watchdog_reboot(0, 0, 0);
        return;
    }

    /* 1. Copy entire staging image into SRAM BEFORE erasing Slot 0 */
    const uint8_t *src_xip = (const uint8_t *)(XIP_BASE + FLASH_STAGING_OFFSET);
    for (uint32_t i = 0; i < aligned_size; ++i) {
        dfu_swap_sram_buffer[i] = src_xip[i];
    }

    /* Disable the watchdog: its update function lives in XIP flash, which
     * is about to be erased. From here on no XIP fetch may occur. */
    watchdog_disable();

    uint32_t const ints = save_and_disable_interrupts();
    (void)ints;

    /* 2. Erase Slot A (active application starting at offset 0) */
    for (uint32_t off = 0; off < aligned_size; off += FLASH_SECTOR_SIZE) {
        flash_range_erase(off, FLASH_SECTOR_SIZE);
    }

    /* 3. Program Slot A directly from SRAM */
    for (uint32_t off = 0; off < aligned_size; off += FLASH_PAGE_SIZE) {
        flash_range_program(off, dfu_swap_sram_buffer + off, FLASH_PAGE_SIZE);
    }

    /* 4. Re-arm and trigger a normal flash boot from SRAM. Keep interrupts
     * masked through reset: restoring them would dispatch stale vectors from
     * the erased old image before the watchdog reset takes effect. */
    dfu_restart_from_sram();
}

static void dfu_process_command(struct link_ack_frame const *ack)
{
    uint8_t const command = ack->data[0];
    uint8_t const command_session = ack->data[1];

    /* The reverse ACK path can redeliver one command while its reply is
     * still queued.  Replay the stored reply instead of double-applying. */
    if (dfu_last_command_valid &&
        ack->sequence == dfu_last_command_token &&
        command == dfu_last_command && command_session == dfu_session) {
        dfu_repeat_last_reply();
        return;
    }

    dfu_last_command_valid = true;
    dfu_last_command_token = ack->sequence;
    dfu_last_command = command;

    if (command == LINK_TYPE_DFU_START) {
        uint8_t const target = ack->data[2];
        uint8_t const protocol = ack->data[3];
        uint32_t const image_size = (uint32_t)ack->data[4] |
            ((uint32_t)ack->data[5] << 8) |
            ((uint32_t)ack->data[6] << 16) |
            ((uint32_t)ack->data[7] << 24);

        dfu_session = command_session;
        if (target != OTA_TARGET_RP2040) {
            dfu_reply(DFU_STATUS_ERR_TARGET, target, 0);
            return;
        }
        if (protocol != OTA_PROTOCOL_VERSION) {
            dfu_reply(DFU_STATUS_ERR_PROTOCOL, protocol, 0);
            return;
        }
        if (image_size <= 0x100u + 8u ||
            image_size > FLASH_STAGING_MAX_SIZE) {
            dfu_reply(DFU_STATUS_ERR_SIZE, 0, image_size);
            return;
        }

        dfu_reset_session();
        dfu_session = command_session;
        dfu_total_size = image_size;
        dfu_session_active = true;
        dfu_note_session_progress(board_millis());
        dfu_reply(DFU_STATUS_OK, 0, 0);
        return;
    }

    if (command == LINK_TYPE_DFU_QUERY) {
        const struct ota_install_metadata *const metadata =
            (const struct ota_install_metadata *)(XIP_BASE +
                                                  OTA_METADATA_OFFSET);
        dfu_session = command_session;
        if (ack->data[2] != OTA_TARGET_RP2040) {
            dfu_reply(DFU_STATUS_ERR_TARGET, ack->data[2], 0);
        } else if (ack->data[3] != OTA_PROTOCOL_VERSION) {
            dfu_reply(DFU_STATUS_ERR_PROTOCOL, ack->data[3], 0);
        } else if (ota_metadata_is_valid(metadata) &&
                   metadata->state == OTA_METADATA_STATE_INSTALLED) {
            dfu_reply(DFU_STATUS_BOOT_OK, 0, metadata->image_crc32);
        } else {
            dfu_reply(DFU_STATUS_IDLE, 0, 0);
        }
        return;
    }

    if (!dfu_session_active) {
        dfu_session = command_session;
        dfu_reply(DFU_STATUS_ERR_SESSION, 0, 0);
        return;
    }
    dfu_session = command_session;

    if (command == LINK_TYPE_DFU_CRC) {
        uint16_t const board_id = (uint16_t)ack->data[6] |
            ((uint16_t)ack->data[7] << 8);
        if (board_id != OTA_BOARD_WEACT_RP2040_4MB) {
            dfu_reply(DFU_STATUS_ERR_TARGET, 0, board_id);
            return;
        }
        if (dfu_bytes_accepted != 0u) {
            dfu_reply(DFU_STATUS_ERR_STATE, 1u, dfu_bytes_accepted);
            return;
        }
        dfu_expected_crc32 = (uint32_t)ack->data[2] |
            ((uint32_t)ack->data[3] << 8) |
            ((uint32_t)ack->data[4] << 16) |
            ((uint32_t)ack->data[5] << 24);
        dfu_crc_received = true;
        dfu_note_session_progress(board_millis());
        dfu_reply(DFU_STATUS_OK, 0, 0);
        return;
    }

    if (command == LINK_TYPE_DFU_DATA) {
        if (!dfu_crc_received || dfu_image_verified) {
            dfu_reply(DFU_STATUS_ERR_STATE, 2u, dfu_bytes_accepted);
            return;
        }
        /* Chunk sequence (protocol v2): the tool labels every 5-byte chunk
         * with a rolling sequence in data[7]. The dongle stamps every
         * feature-report resend with a fresh SPI token, so the token replay
         * guard above cannot catch a redelivered chunk; a duplicate would
         * shift the whole stream and corrupt the staged image. Drop any
         * chunk whose sequence is not the expected next one — re-sent
         * duplicates are silently ignored, and the tool recovers by
         * re-sending exactly from the reported device count. */
        uint8_t const chunk_seq = ack->data[7];
        if (chunk_seq != (uint8_t)(dfu_last_chunk_seq + 1u)) {
            /* Duplicate or out-of-order chunk: silently ignore and report
             * the current accepted count so the tool re-aligns. */
            dfu_reply(DFU_STATUS_OK, 0u, dfu_bytes_accepted);
            return;
        }
        dfu_last_chunk_seq = chunk_seq;
        dfu_note_session_progress(board_millis());
        for (uint8_t i = 2u; i < 7u &&
             dfu_bytes_accepted < dfu_total_size; ++i) {
            dfu_page_buffer[dfu_page_buffer_len++] = ack->data[i];
            ++dfu_bytes_accepted;
            if (dfu_page_buffer_len == FLASH_PAGE_SIZE) {
                if ((dfu_bytes_committed & (FLASH_SECTOR_SIZE - 1u)) == 0u) {
                    if (!dfu_flash_erase(
                            FLASH_STAGING_OFFSET + dfu_bytes_committed,
                            FLASH_SECTOR_SIZE)) {
                        dfu_reply(DFU_STATUS_ERR_FLASH, 1u,
                                  dfu_bytes_accepted);
                        return;
                    }
                }
                if (!dfu_flash_program(
                        FLASH_STAGING_OFFSET + dfu_bytes_committed,
                        dfu_page_buffer, FLASH_PAGE_SIZE)) {
                    dfu_reply(DFU_STATUS_ERR_FLASH, 2u,
                              dfu_bytes_accepted);
                    return;
                }
                dfu_bytes_committed += FLASH_PAGE_SIZE;
                dfu_page_buffer_len = 0;
                uint8_t const progress =
                    (uint8_t)((dfu_bytes_accepted * 100u) / dfu_total_size);
                dfu_reply(DFU_STATUS_OK, progress, dfu_bytes_accepted);
            }
        }
        if (dfu_bytes_accepted == dfu_total_size) {
            dfu_reply(DFU_STATUS_OK, 100u, dfu_bytes_accepted);
        }
        return;
    }

    if (command == LINK_TYPE_DFU_FINISH) {
        if (!dfu_crc_received || dfu_bytes_accepted != dfu_total_size) {
            dfu_reply(DFU_STATUS_ERR_STATE, 3u, dfu_bytes_accepted);
            return;
        }
        if (!dfu_flush_page()) {
            dfu_reply(DFU_STATUS_ERR_FLASH, 3u, dfu_bytes_accepted);
            return;
        }
        if (!dfu_staged_image_vectors_valid()) {
            dfu_reply(DFU_STATUS_ERR_TARGET, 1u, 0);
            return;
        }
        uint32_t const actual_crc = ota_crc32(
            (const uint8_t *)(XIP_BASE + FLASH_STAGING_OFFSET),
            dfu_total_size);
        if (actual_crc != dfu_expected_crc32) {
            dfu_reply(DFU_STATUS_ERR_CRC, 0, actual_crc);
        } else {
            dfu_image_verified = true;
            dfu_note_session_progress(board_millis());
            dfu_reply(DFU_STATUS_VERIFIED, 100u, actual_crc);
        }
        return;
    }

    if (command == LINK_TYPE_DFU_ACTIVATE) {
        if (!dfu_image_verified) {
            dfu_reply(DFU_STATUS_ERR_STATE, 4u, dfu_bytes_accepted);
            return;
        }
        if (!dfu_write_install_metadata()) {
            dfu_reply(DFU_STATUS_ERR_FLASH, 4u, 0);
            return;
        }
        dfu_reply(DFU_STATUS_APPLYING, 100u, dfu_expected_crc32);
        dfu_apply_pending = true;
        dfu_apply_after_ms = board_millis() + DFU_APPLY_DELAY_MS;
        return;
    }

    if (command == LINK_TYPE_DFU_ABORT) {
        dfu_reset_session();
        dfu_session = command_session;
        dfu_apply_pending = false;
        dfu_reply(DFU_STATUS_ABORTED, 0, 0);
        return;
    }

    dfu_reply(DFU_STATUS_ERR_PROTOCOL, command, 0);
}

/* Core 1 waits until the APPLYING reply has fully drained through SPI/ESB,
 * then asks core 0 to perform the slot swap (see main loop). */
static void dfu_apply_task(void)
{
    if (!dfu_apply_pending) return;
    if ((int32_t)(board_millis() - dfu_apply_after_ms) < 0) return;
    if (spi_retry_pending || spi_input_queue_count != 0 ||
        battery_spi_pending) {
        return;
    }

    dfu_apply_size = dfu_total_size;
    __dmb();
    dfu_apply_requested = true;
    dfu_apply_pending = false;
    __sev();
}

/* After a successful install the new image confirms itself: the metadata
 * page written by ACTIVATE still says INSTALLED, so the tool gets its
 * post-reboot BOOT_OK without any bootloader. */
static void dfu_boot_report_task(void)
{
    if (dfu_boot_report_count >= 20u ||
        (int32_t)(board_millis() - dfu_boot_report_after_ms) < 0) {
        return;
    }

    const struct ota_install_metadata *const metadata =
        (const struct ota_install_metadata *)(XIP_BASE +
                                              OTA_METADATA_OFFSET);
    if (!ota_metadata_is_valid(metadata) ||
        metadata->state != OTA_METADATA_STATE_INSTALLED) {
        dfu_boot_report_count = 20u;
        return;
    }

    dfu_send_status(DFU_STATUS_BOOT_OK, metadata->session,
                    metadata->command_token, 0, metadata->image_crc32);
    ++dfu_boot_report_count;
    dfu_boot_report_after_ms = board_millis() + 250u;
}
#endif /* WIRELESS_KEYBOARD_OTA_SUPPORT */

#if HID_DIAGNOSTIC_LOG
/* Temporary OTA reverse-path diagnostic (diagnostic builds only):
 * color 1 = blue flash -> a fresh lock-state ACK arrived over MISO,
 * color 2 = red flash  -> any DFU ACK arrived over MISO.
 * Rendered by battery_update_led as a 300 ms LED flash. */
static uint8_t ota_diag_blink_color;
static uint32_t ota_diag_blink_until_ms;
static void ota_diag_blink(uint8_t color)
{
    ota_diag_blink_color = color;
    ota_diag_blink_until_ms = board_millis() + 300u;
}
#endif

static void host_off_request(char const *reason)
{
    (void)reason;  /* printf() compiles out in silent builds */
#if HOST_OFF_DORMANT_ENABLE
#if WIRELESS_KEYBOARD_OTA_SUPPORT
    if (dfu_session_active) return;
#endif
    if (host_off_requested) return;
    if (board_millis() < HOST_OFF_MIN_UPTIME_MS) return;
    host_off_requested_ms = board_millis();
    host_off_requested = true;
    printf("[POWER] Host off (%s): entering DORMANT\n", reason);
#endif
}

/* The Receiver acknowledged a frame: any miss streak is over. */
static void host_link_answered(void)
{
    host_link_down_valid = false;
    host_link_misses = 0;
    radio_host_check_answered = true;
}

static void spi_process_ack(uint8_t const rx[LINK_FRAME_LEN])
{
    struct link_ack_frame ack;

    memcpy(&ack, rx, sizeof(ack));
    if (ack.magic != LINK_ACK_MAGIC || ack.version != LINK_VERSION) {
        return;
    }

    if (ack.type == LINK_ACK_TYPE_LINK_STATUS) {
        if (ack.data[0] != LINK_STATUS_DOWN) {
            host_link_answered();
            return;
        }
        uint32_t const now = board_millis();
        host_link_news_ms = now;
        if (!host_link_down_valid) {
            host_link_down_valid = true;
            host_link_down_since_ms = now;
            host_link_miss_ms = now;
            host_link_misses = 1;
        } else if ((uint32_t)(now - host_link_miss_ms) >=
                   HOST_LINK_MISS_GAP_MS) {
            host_link_miss_ms = now;
            if (host_link_misses < 0xFFu) host_link_misses++;
        }
        if (host_link_misses >= HOST_LINK_LOST_MISSES &&
            (uint32_t)(now - host_link_down_since_ms) >= HOST_LINK_LOST_MS) {
            host_off_request("dongle unreachable");
        }
        return;
    }

    /* Typed frames came from a live Receiver. Type 0 is only the fresh-boot
     * placeholder of a just-woken nRF and says nothing about the link. */
    if (ack.type != 0x00u) {
        host_link_answered();
    }

    if (ack.type == LINK_ACK_TYPE_HOST_STATE) {
        if (ack.data[0] == HOST_STATE_OFF) {
            host_off_request("PC USB suspended");
        }
        return;
    }

#if WIRELESS_KEYBOARD_OTA_SUPPORT
    if (ack.type == LINK_ACK_TYPE_DFU) {
#if HID_DIAGNOSTIC_LOG
        ota_diag_blink(2u);
#endif
        dfu_process_command(&ack);
        return;
    }
#endif

    if (ack.type != LINK_ACK_TYPE_LOCK_STATE ||
        (ack.data[1] & 0x01u) == 0) {
        return;
    }

    if (remote_keyboard_led_valid &&
        ack.data[2] == remote_keyboard_led_epoch &&
        !spi_sequence_is_newer(ack.sequence, remote_keyboard_led_sequence)) {
        return;
    }

    if (!remote_keyboard_led_valid ||
        ack.data[2] != remote_keyboard_led_epoch) {
        remote_keyboard_led_epoch = ack.data[2];
        remote_keyboard_led_valid = false;
    }
    remote_keyboard_led_sequence = ack.sequence;
    remote_keyboard_led_valid = true;
    remote_keyboard_led_state = ack.data[0] &
        (HID_LED_NUM_LOCK | HID_LED_CAPS_LOCK | HID_LED_SCROLL_LOCK);
#if HID_DIAGNOSTIC_LOG
    ota_diag_blink(1u);
#endif

    if (keyboard_led_state != remote_keyboard_led_state) {
        keyboard_led_state = remote_keyboard_led_state;
        keyboard_target_led_state = remote_keyboard_led_state;
        keyboard_led_update_pending = true;
    }
#if HID_DIAGNOSTIC_LOG
    static uint8_t last_logged_led = 0xFF;
    if (ack.data[0] != last_logged_led) {
        printf("[SPI ACK] seq=%u led=0x%02x\n", ack.sequence, ack.data[0]);
        last_logged_led = ack.data[0];
    }
#endif
}

static bool spi_write_frame(struct link_input_frame const *frame)
{
    uint8_t rx[LINK_FRAME_LEN] = { 0 };
#if HOT_PATH_DEBUG
    uint32_t const t0 = time_us_32();
#endif

    gpio_put(PIN_SPI_CSN, 0);
    sleep_us(2);
    spi_write_read_blocking(SPI_PORT, (uint8_t const *)frame, rx,
                            sizeof(*frame));
    sleep_us(2);
    gpio_put(PIN_SPI_CSN, 1);

    total_spi_frames_sent++;

    /* MISO carries the reverse-ACK snapshot when SPIS was armed (magic 0x5A),
     * or the def-char 0x00 when SPIS was not yet re-armed by its RTOS thread.
     * This is the deterministic delivery indicator that replaces the blind
     * timing guard. */
    bool const slave_armed = (rx[0] == LINK_ACK_MAGIC &&
                              rx[1] == LINK_VERSION);
    if (slave_armed) {
        spi_process_ack(rx);
    }
#if HID_DIAGNOSTIC_LOG
    static uint8_t miso_witness[3];
    if (rx[0] != miso_witness[0] || rx[1] != miso_witness[1] ||
        rx[2] != miso_witness[2]) {
        miso_witness[0] = rx[0];
        miso_witness[1] = rx[1];
        miso_witness[2] = rx[2];
        printf("[MISO] %02x %02x %02x %02x %02x %02x\n",
               rx[0], rx[1], rx[2], rx[3], rx[4], rx[5]);
    }
    printf("[SPI TX #%lu] type=%u seq=%u data=%02x %02x %02x %02x %02x %02x %02x %02x\n",
           (unsigned long)total_spi_frames_sent,
           frame->type, frame->sequence,
           frame->data[0], frame->data[1], frame->data[2], frame->data[3],
           frame->data[4], frame->data[5], frame->data[6], frame->data[7]);
#elif HOT_PATH_DEBUG
    uint32_t const dt_us = time_us_32() - t0;
    printf("[SPI TX #%lu] took %lu us | type=%u seq=%u data=%02x %02x %02x %02x %02x %02x %02x %02x\n",
           (unsigned long)total_spi_frames_sent, (unsigned long)dt_us,
           frame->type, frame->sequence,
           frame->data[0], frame->data[1], frame->data[2], frame->data[3],
           frame->data[4], frame->data[5], frame->data[6], frame->data[7]);
#endif
    return slave_armed;
}

static bool spi_queue_input(uint8_t type, const uint8_t data[KBD_REPORT_LEN])
{
    if (type == LINK_TYPE_BATTERY) {
        battery_spi_pending_frame.type = type;
        memcpy(battery_spi_pending_frame.data, data, KBD_REPORT_LEN);
        battery_spi_pending = true;
        return true;
    }

    if (type != LINK_TYPE_CONTROL && radio_power_state != RADIO_AWAKE) {
        return pending_radio_queue_push(radio_wake_queue,
                                        &radio_wake_queue_head,
                                        &radio_wake_queue_count,
                                        RADIO_WAKE_QUEUE_DEPTH, type, data);
    }

    return pending_radio_queue_push(spi_input_queue,
                                    &spi_input_queue_head,
                                    &spi_input_queue_count,
                                    SPI_INPUT_QUEUE_DEPTH, type, data);
}

static bool spi_send_keyboard_transition(
    const uint8_t data[KBD_REPORT_LEN])
{
    return spi_queue_input(LINK_TYPE_KEYBOARD, data);
}

static bool keyboard_transport_has_key(
    const uint8_t report[KBD_REPORT_LEN], uint8_t key)
{
    for (uint8_t i = 2; i < KBD_REPORT_LEN; ++i) {
        if (report[i] == key) return true;
    }
    return false;
}

static bool __unused keyboard_transition_releases_state(
    const uint8_t previous[KBD_REPORT_LEN],
    const uint8_t current[KBD_REPORT_LEN])
{
    if ((previous[0] & (uint8_t)~current[0]) != 0U) {
        return true;
    }
    for (uint8_t i = 2; i < KBD_REPORT_LEN; ++i) {
        uint8_t const key = previous[i];
        if (key != 0U && !keyboard_transport_has_key(current, key)) {
            return true;
        }
    }
    return false;
}

static uint32_t spi_last_tx_us = 0;

static void spi_service_task(void)
{
    struct pending_radio_input pending;

    if (radio_power_state != RADIO_AWAKE &&
        radio_power_state != RADIO_POWERING_OFF) return;

    /* ---- Retry a previously unacknowledged frame ---- */
    if (spi_retry_pending) {
        /* Short guard between rapid retries */
        if ((uint32_t)(time_us_32() - spi_last_tx_us) < SPI_RETRY_GUARD_US)
            return;

        if (spi_retry_count >= SPI_MAX_RETRIES) {
            /* SPIS was unresponsive for 8 × ~116 us ≈ 1 ms — give up on this
             * frame to avoid blocking the pipeline indefinitely.  The next
             * keyboard state change will carry the correct snapshot. */
            spi_retry_pending = false;
            spi_retry_count = 0;
            spi_frames_lost++;
            /* Fall through to try the next queued frame */
        } else {
            bool delivered = spi_write_frame(&spi_retry_frame);
            spi_last_tx_us = time_us_32();
            if (delivered) {
                spi_retry_pending = false;
                spi_retry_count = 0;
                if (spi_retry_frame.type == LINK_TYPE_KEYBOARD) {
                    memcpy(last_transport_keyboard,
                           spi_retry_frame.data, KBD_REPORT_LEN);
                    last_transport_keyboard_valid = true;
                } else if (spi_retry_frame.type == LINK_TYPE_CONSUMER) {
                    uint16_t const usage =
                        (uint16_t)spi_retry_frame.data[0] |
                        ((uint16_t)spi_retry_frame.data[1] << 8);
                    last_transport_consumer_usage = usage;
                    last_transport_consumer_valid = true;
                }
            } else {
                spi_retry_count++;
                spi_miso_retries++;
                spi_retry_after_us = spi_last_tx_us + SPI_RETRY_GUARD_US;
            }
            return;
        }
    }

    /* ---- Minimum guard for new frames ---- */
    if ((uint32_t)(time_us_32() - spi_last_tx_us) < SPI_MIN_GUARD_US) {
        return;
    }

    if (!pending_radio_queue_pop(spi_input_queue, &spi_input_queue_head,
                                 &spi_input_queue_count,
                                 SPI_INPUT_QUEUE_DEPTH, &pending)) {
        if (!battery_spi_pending) return;
        pending = battery_spi_pending_frame;
        battery_spi_pending = false;
    }

    spi_retry_frame = (struct link_input_frame) {
        .magic = LINK_MAGIC,
        .version = LINK_VERSION,
        .type = pending.type,
        .sequence = spi_sequence++,
        .data = { pending.data[0], pending.data[1], pending.data[2],
                  pending.data[3], pending.data[4], pending.data[5],
                  pending.data[6], pending.data[7] },
    };

    bool delivered = spi_write_frame(&spi_retry_frame);
    spi_last_tx_us = time_us_32();

    if (delivered) {
        spi_retry_pending = false;
        if (pending.type == LINK_TYPE_KEYBOARD) {
            memcpy(last_transport_keyboard, pending.data, KBD_REPORT_LEN);
            last_transport_keyboard_valid = true;
        } else if (pending.type == LINK_TYPE_CONSUMER) {
            uint16_t const usage = (uint16_t)pending.data[0] |
                                   ((uint16_t)pending.data[1] << 8);
            last_transport_consumer_usage = usage;
            last_transport_consumer_valid = true;
        }
    } else {
        /* SPIS wasn't armed — schedule retry with the same sequence number.
         * The Transmitter's dedup filter (memcmp on full 12-byte frame)
         * guarantees that if both the lost and retried transfer somehow both
         * arrive, only one is forwarded to ESB. */
        spi_retry_pending = true;
        spi_retry_count = 1;
        spi_miso_retries++;
        spi_retry_after_us = spi_last_tx_us + SPI_RETRY_GUARD_US;
    }
}

static void spi_send_control_command(uint8_t command)
{
    if (radio_power_state != RADIO_AWAKE) {
        return;
    }

    struct link_input_frame const frame = {
        .magic = LINK_MAGIC,
        .version = LINK_VERSION,
        .type = LINK_TYPE_CONTROL,
        /* SPI-only control traffic is not visible to the Receiver's per-type
         * input sequence tracking, but keep it out of the Keyboard/Consumer
         * sequence namespace anyway so hidden polls can never make a later
         * key transition look like an old packet. */
        .sequence = spi_control_sequence++,
        .data = { command, 0, 0, 0, 0, 0, 0, 0 },
    };

    bool delivered = spi_write_frame(&frame);
    /* A control transaction uses the same SPIS EasyDMA endpoint as input:
     * preserve the inter-frame gap before a key transition can be sent. */
    spi_last_tx_us = time_us_32();

    if (!delivered) {
        /* Control commands (POLL_ACK, SYSTEM_OFF) benefit from retry too */
        spi_retry_frame = frame;
        spi_retry_pending = true;
        spi_retry_count = 1;
        spi_miso_retries++;
        spi_retry_after_us = spi_last_tx_us + SPI_RETRY_GUARD_US;
    }
}

/* Reverse-ACK pump.  During an OTA session the PC's DFU commands travel as
 * ESB ACK payloads and need regular SPI transactions to be delivered; 1 kHz
 * input alone cannot guarantee that.  Idle polling stays far from the input
 * hot path (never within SPI_ACK_POLL_QUIET_MS of real input, never while
 * input work is queued) and doubles as LED-state refresh.  While the radio
 * is in System OFF, the radio sleeps uninterrupted until a physical keypress. */
static void spi_ack_poll_task(void)
{
    if (radio_power_state == RADIO_SYSTEM_OFF) {
        return;
    }

    uint32_t const now = board_millis();

#if WIRELESS_KEYBOARD_OTA_SUPPORT
    if (dfu_session_active) {
        if (radio_power_state != RADIO_AWAKE || spi_retry_pending ||
            spi_input_queue_count != 0 || battery_spi_pending ||
            (uint32_t)(time_us_32() - spi_last_tx_us) < SPI_MIN_GUARD_US) {
            return;
        }
        spi_send_control_command(LINK_CONTROL_POLL_ACK);
        return;
    }
#endif

    /* Probe fast while a miss streak is open or a host check is waiting for
     * its answer; otherwise keep the relaxed idle pace. */
    uint32_t const interval =
        host_link_down_valid ? HOST_LINK_PROBE_MS :
        radio_host_check_active ? HOST_CHECK_POLL_MS : SPI_ACK_POLL_IDLE_MS;

    if (radio_power_state != RADIO_AWAKE || spi_retry_pending ||
        spi_input_queue_count != 0 || battery_spi_pending ||
        (uint32_t)(now - radio_last_activity_ms) < SPI_ACK_POLL_QUIET_MS ||
        (uint32_t)(now - spi_last_ack_poll_ms) < interval ||
        (uint32_t)(time_us_32() - spi_last_tx_us) < SPI_MIN_GUARD_US) {
        return;
    }

    spi_last_ack_poll_ms = now;
    spi_send_control_command(LINK_CONTROL_POLL_ACK);
}

static bool keyboard_report_is_released(void)
{
    static uint8_t const released[KBD_REPORT_LEN] = { 0 };

    return !previous_output_valid ||
           memcmp(previous_output_report, released, sizeof(released)) == 0;
}

static uint32_t hid_report_hash(uint8_t const *report, uint16_t len)
{
    uint32_t hash = 2166136261u;

    for (uint16_t i = 0; i < len; ++i) {
        hash ^= report[i];
        hash *= 16777619u;
    }
    return hash;
}

static bool hid_report_changed(uint8_t instance,
                               uint8_t const *report, uint16_t len)
{
    if (instance >= CFG_TUH_HID) return true;

    uint32_t const hash = hid_report_hash(report, len);
    bool const changed = !hid_activity_valid[instance] ||
        hid_activity_len[instance] != len ||
        hid_activity_hash[instance] != hash;

    hid_activity_hash[instance] = hash;
    hid_activity_len[instance] = len;
    hid_activity_valid[instance] = true;
    return changed;
}

static void radio_note_activity(void)
{
    radio_last_activity_ms = board_millis();
    hid_last_real_activity_ms = radio_last_activity_ms;
#if IDLE_DORMANT_ENABLE
    idle_dormant_requested = false;
#endif
    if (radio_power_state == RADIO_SYSTEM_OFF ||
        radio_power_state == RADIO_POWERING_OFF) {
        radio_wake_requested = true;
    }
}

static void radio_start_wake(void)
{
    /* P0.22 is armed for active-low sense in System OFF. This first CSN pulse
     * only wakes/reset the nRF; no SPI clocks are generated until it boots. */
    gpio_put(PIN_SPI_CSN, 0);
    sleep_us(100);
    gpio_put(PIN_SPI_CSN, 1);
    /* A Receiver reboot may restart its LED sequence. The next valid ACK is
     * allowed to establish a fresh epoch after wake. */
    remote_keyboard_led_valid = false;
    radio_power_state = RADIO_WAKING;
    radio_wake_requested = false;
    radio_transition_after_ms = board_millis() + RADIO_BOOT_WAIT_MS;
    radio_sleep_indicator_active = false;
    led_pwm_enable(true);
}

/* Host is gone: put the nRF52840 into System OFF (keypresses no longer wake
 * it), then hand over to core 0 for DORMANT. Bounded by
 * HOST_OFF_RADIO_WAIT_MS so a stuck SPI link can never keep the RP2040 up;
 * the Transmitter also has its own 5-minute idle System OFF fallback. */
static void host_off_power_task(uint32_t now)
{
    if (host_dormant_ready) return;

    bool const timed_out = (uint32_t)(now - host_off_requested_ms) >=
                           HOST_OFF_RADIO_WAIT_MS;
    radio_wake_requested = false;
    radio_host_check_active = false;

    switch (radio_power_state) {
    case RADIO_SYSTEM_OFF:
        host_dormant_ready = true;
        return;

    case RADIO_POWERING_OFF:
        if ((!spi_retry_pending && spi_input_queue_count == 0) || timed_out) {
            radio_power_state = RADIO_SYSTEM_OFF;
            host_dormant_ready = true;
        }
        return;

    case RADIO_WAKING:
        if ((int32_t)(now - radio_transition_after_ms) < 0 && !timed_out) {
            return;
        }
        /* Inputs captured for a PC that is off are meaningless. */
        radio_wake_queue_count = 0;
        radio_wake_queue_head = 0;
        radio_power_state = RADIO_AWAKE;
        return;

    case RADIO_AWAKE:
    default:
        if (timed_out) {
            host_dormant_ready = true;
            return;
        }
        if (spi_retry_pending || spi_input_queue_count != 0) {
            return;
        }
        battery_spi_pending = false;
        {
            uint8_t const command[KBD_REPORT_LEN] = {
                LINK_CONTROL_HOST_SLEEP, 0, 0, 0, 0, 0, 0, 0
            };
            if (spi_queue_input(LINK_TYPE_CONTROL, command)) {
                radio_power_state = RADIO_POWERING_OFF;
            }
        }
        return;
    }
}

static void radio_power_task(void)
{
#if WIRELESS_KEYBOARD_OTA_SUPPORT
    if (dfu_session_active) return;
#endif
    uint32_t const now = board_millis();

    if (host_off_requested) {
        host_off_power_task(now);
        return;
    }

    if (host_link_down_valid &&
        (uint32_t)(now - host_link_news_ms) >= HOST_LINK_STALE_MS) {
        host_link_down_valid = false;
        host_link_misses = 0;
    }

#if IDLE_DORMANT_ENABLE
    /* Core 0 is deciding or already taking the chip down: no radio wake and
     * no host check until it either sleeps or withdraws the request. */
    if (idle_dormant_requested) return;
#endif

    if (radio_power_state == RADIO_SYSTEM_OFF) {
        if (radio_wake_requested &&
            (int32_t)(now - radio_transition_after_ms) >= 0) {
            radio_start_wake();
            return;
        }
#if IDLE_DORMANT_ENABLE
        /* The radio is off and nothing is pending: hand the chip to core 0.
         * Wait for the blue sleep cue to finish, and never sleep while the
         * LED is showing a charge or a battery event. */
        if (!idle_dormant_unsupported && !radio_sleep_indicator_active &&
            (int32_t)(now - radio_transition_after_ms) >= 0 &&
            battery_allows_idle_dormant() &&
            keyboard_report_is_released() &&
            !(previous_consumer_valid && previous_consumer_usage != 0) &&
            !keyboard_led_transfer_active &&
            usb_host_event_ring_is_empty()) {
            idle_dormant_requested = true;
            return;
        }
#endif
#if HOST_OFF_DORMANT_ENABLE && HOST_CHECK_INTERVAL_MS
        /* Periodic host check: a short wake with a few polls, no LED cue. */
        if ((int32_t)(now - radio_host_check_due_ms) >= 0 &&
            (int32_t)(now - radio_transition_after_ms) >= 0) {
            radio_host_check_active = true;
            radio_host_check_answered = false;
            radio_host_check_started_ms = now;
            radio_start_wake();
        }
#endif
        return;
    }

    if (radio_power_state == RADIO_POWERING_OFF) {
        if (spi_retry_pending || spi_input_queue_count != 0) {
            return;
        }

        /* The control frame and its SPI safety copy have both completed.
         * Battery is latest-state-only and must never postpone System OFF.
         * A quiet host check re-arms it only if it dropped a frame, so the
         * checks never raise the telemetry rate above its normal period. */
        if (battery_spi_pending || !radio_host_check_quiet_sleep) {
            battery_tx_pending = true;
        }
        battery_spi_pending = false;
        host_link_down_valid = false;
        host_link_misses = 0;
        /* A host-check cycle goes back to sleep silently (no blue blink). */
        radio_sleep_indicator_active = !radio_host_check_quiet_sleep;
        radio_host_check_quiet_sleep = false;
        radio_sleep_indicator_started_ms = now;
        radio_power_state = RADIO_SYSTEM_OFF;
        radio_transition_after_ms = now + RADIO_OFF_SETTLE_MS;
        radio_host_check_due_ms = now + HOST_CHECK_INTERVAL_MS;
#if PERIODIC_DEBUG
        printf("[POWER] nRF52840 System OFF control completed\n");
#endif
        return;
    }

    if (radio_power_state == RADIO_WAKING) {
        if ((int32_t)(now - radio_transition_after_ms) < 0) return;

        bool const had_wake_inputs = (radio_wake_queue_count != 0);
        uint8_t const released[KBD_REPORT_LEN] = { 0 };
        uint8_t consumer[KBD_REPORT_LEN] = {
            (uint8_t)previous_consumer_usage,
            (uint8_t)(previous_consumer_usage >> 8),
            0, 0, 0, 0, 0, 0
        };

        radio_power_state = RADIO_AWAKE;
        while (radio_wake_queue_count != 0) {
            struct pending_radio_input pending;

            if (!pending_radio_queue_pop(radio_wake_queue,
                                         &radio_wake_queue_head,
                                         &radio_wake_queue_count,
                                         RADIO_WAKE_QUEUE_DEPTH, &pending)) {
                break;
            }
            (void)spi_queue_input(pending.type, pending.data);
        }

        /* If waking without fresh queued inputs, only transmit state if a
         * key or consumer usage is actively held. Never inject empty release
         * frames that would trigger useless +8 dBm RF bursts. */
        if (!had_wake_inputs) {
            if (!keyboard_report_is_released()) {
                (void)spi_queue_input(LINK_TYPE_KEYBOARD,
                                      previous_output_valid ? previous_output_report : released);
            }
            if (previous_consumer_usage != 0) {
                (void)spi_queue_input(LINK_TYPE_CONSUMER, consumer);
            }
        }
        return;
    }

    /* A miss streak is open: keep the radio up and let the detector finish.
     * It ends in host_off_request() or with an answered frame. */
    if (host_link_down_valid) {
        return;
    }

    if (radio_host_check_active) {
        /* Stay up until the link has answered either way. */
        if (!radio_host_check_answered &&
            (uint32_t)(now - radio_host_check_started_ms) <
                HOST_CHECK_TIMEOUT_MS) {
            return;
        }
        radio_host_check_active = false;
        /* Real input during the check restarts the normal idle timer. */
        radio_host_check_quiet_sleep =
            (uint32_t)(now - radio_last_activity_ms) >= RADIO_INACTIVITY_MS;
    }

    if ((uint32_t)(now - radio_last_activity_ms) < RADIO_INACTIVITY_MS) {
        /* Real input since the last check: the next sleep is a normal one. */
        radio_host_check_quiet_sleep = false;
    }

    if ((uint32_t)(now - radio_last_activity_ms) < RADIO_INACTIVITY_MS ||
        !keyboard_report_is_released() ||
        (previous_consumer_valid && previous_consumer_usage != 0) ||
        keyboard_led_transfer_active || spi_retry_pending ||
        spi_input_queue_count != 0 || radio_wake_queue_count != 0) {
        return;
    }

    /* Drop/retain only the latest low-priority telemetry; it will be sent
     * after a real keyboard/Consumer wake, never as a wake source itself. */
    if (battery_spi_pending || !radio_host_check_quiet_sleep) {
        battery_tx_pending = true;
    }
    battery_spi_pending = false;
    uint8_t const command[KBD_REPORT_LEN] = {
        LINK_CONTROL_SYSTEM_OFF, 0, 0, 0, 0, 0, 0, 0
    };
    if (!spi_queue_input(LINK_TYPE_CONTROL, command)) {
        return;
    }

    radio_power_state = RADIO_POWERING_OFF;
    radio_wake_requested = false;
#if PERIODIC_DEBUG
    printf("[POWER] nRF52840 System OFF queued after idle timeout\n");
#endif
}

#if SPI_LINK_TEST_MODE
static void spi_link_test_task(void)
{
    static absolute_time_t next_send;
    static uint8_t counter = 0;
    if (absolute_time_diff_us(get_absolute_time(), next_send) > 0) return;
    next_send = make_timeout_time_ms(1000);
    uint8_t test_data[KBD_REPORT_LEN] = {
        0xAA, counter, 0xAA, counter, 0xAA, counter, 0xAA, counter
    };
    counter++;
    (void)spi_queue_input(LINK_TYPE_KEYBOARD, test_data);
}
#endif

static bool consumer_usage_supported(uint16_t usage)
{
    switch (usage) {
    case HID_USAGE_CONSUMER_SCAN_NEXT:
    case HID_USAGE_CONSUMER_SCAN_PREVIOUS:
    case HID_USAGE_CONSUMER_PLAY_PAUSE:
    case HID_USAGE_CONSUMER_MUTE:
    case HID_USAGE_CONSUMER_VOLUME_UP:
    case HID_USAGE_CONSUMER_VOLUME_DOWN:
        return true;
    default:
        return false;
    }
}

static uint32_t hid_item_value(uint8_t const *data, uint8_t size)
{
    uint32_t value = 0;
    for (uint8_t i = 0; i < size; ++i) value |= (uint32_t)data[i] << (8u * i);
    return value;
}

/* Extract enough HID descriptor information to normalize common Consumer
 * array and bitmap reports. Unknown/vendor items are skipped safely. */
static void parse_consumer_fields(struct hid_instance_state *state,
                                  uint8_t const *desc, uint16_t len)
{
    uint16_t usage_page = 0;
    uint8_t report_size = 0;
    uint8_t report_count = 0;
    uint8_t report_id = 0;
    uint16_t input_offsets[256] = { 0 };
    uint16_t usages[MAX_CONSUMER_FIELDS] = { 0 };
    uint8_t usage_count = 0;
    uint16_t usage_min = 0;
    bool usage_min_valid = false;

    for (uint16_t pos = 0; pos < len;) {
        uint8_t const prefix = desc[pos++];
        if (prefix == 0xFE) {
            if (pos + 2 > len) break;
            uint8_t const long_size = desc[pos++];
            pos++;
            pos = (uint16_t)((pos + long_size <= len) ? pos + long_size : len);
            continue;
        }

        uint8_t const size_code = prefix & 0x03;
        uint8_t const size = size_code == 3 ? 4 : size_code;
        uint8_t const type = (prefix >> 2) & 0x03;
        uint8_t const tag = (prefix >> 4) & 0x0F;
        if (pos + size > len) break;
        uint32_t const value = hid_item_value(desc + pos, size);
        pos += size;

        if (type == 1) { /* Global */
            if (tag == 0) usage_page = (uint16_t)value;
            else if (tag == 7) report_size = (uint8_t)value;
            else if (tag == 8) report_id = (uint8_t)value;
            else if (tag == 9) report_count = (uint8_t)value;
            continue;
        }
        if (type == 2) { /* Local */
            if (tag == 0 && usage_count < MAX_CONSUMER_FIELDS) {
                usages[usage_count++] = (uint16_t)value;
            } else if (tag == 1) {
                usage_min = (uint16_t)value;
                usage_min_valid = true;
            }
            continue;
        }
        if (type != 0) continue;

        if (tag == 8) { /* Input */
            bool const constant = (value & 0x01u) != 0;
            bool const variable = (value & 0x02u) != 0;
            uint16_t const base = input_offsets[report_id];

            if (!constant && usage_page == HID_USAGE_PAGE_CONSUMER_CONTROL &&
                report_size > 0 && report_size <= 16) {
                if (variable) {
                    for (uint8_t i = 0; i < report_count &&
                         state->consumer_field_count < MAX_CONSUMER_FIELDS; ++i) {
                        uint16_t usage = i < usage_count ? usages[i] :
                            (usage_min_valid ? (uint16_t)(usage_min + i) : 0);
                        if (!consumer_usage_supported(usage)) continue;
                        state->consumer_fields[state->consumer_field_count++] =
                            (struct consumer_field) {
                                .report_id = report_id,
                                .bit_offset = (uint16_t)(base + i * report_size),
                                .bit_size = report_size,
                                .usage = usage,
                                .is_array = false,
                            };
                    }
                } else if (state->consumer_field_count < MAX_CONSUMER_FIELDS) {
                    state->consumer_fields[state->consumer_field_count++] =
                        (struct consumer_field) {
                            .report_id = report_id,
                            .bit_offset = base,
                            .bit_size = report_size,
                            .usage = 0,
                            .is_array = true,
                        };
                }
            }
            input_offsets[report_id] =
                (uint16_t)(base + (uint16_t)report_size * report_count);
        }

        /* Local items apply only to the next Main item. */
        usage_count = 0;
        usage_min_valid = false;
    }

    state->has_consumer = state->consumer_field_count != 0;
}

/* Capture the bit layout of a real Keyboard application report.  Offsets are
 * relative to the report payload (the Report ID byte is stripped by
 * hid_report_info_for_input()).  This is deliberately descriptor driven: the
 * first byte is not guessed to be a Report ID. */
static void parse_keyboard_input_layout(struct hid_instance_state *state,
                                        uint8_t const *desc, uint16_t len)
{
    uint16_t usage_page = 0;
    uint8_t report_size = 0, report_count = 0, report_id = 0;
    uint16_t input_offsets[256] = { 0 };
    uint16_t usage_min = 0, usage_max = 0;
    bool usage_min_valid = false, usage_max_valid = false;
    bool keyboard_application = false;

    for (uint16_t pos = 0; pos < len;) {
        uint8_t const prefix = desc[pos++];
        if (prefix == 0xFE) {
            if (pos + 2 > len) break;
            uint8_t const long_size = desc[pos++];
            pos++;
            pos = (uint16_t)((pos + long_size <= len) ? pos + long_size : len);
            continue;
        }
        uint8_t const size_code = prefix & 0x03u;
        uint8_t const size = size_code == 3 ? 4 : size_code;
        uint8_t const type = (prefix >> 2) & 0x03u;
        uint8_t const tag = (prefix >> 4) & 0x0Fu;
        if (pos + size > len) break;
        uint32_t const value = hid_item_value(desc + pos, size);
        pos += size;

        if (type == 1) {
            if (tag == 0) usage_page = (uint16_t)value;
            else if (tag == 7) report_size = (uint8_t)value;
            else if (tag == 8) report_id = (uint8_t)value;
            else if (tag == 9) report_count = (uint8_t)value;
            continue;
        }
        if (type == 2) {
            if (tag == 1) { usage_min = (uint16_t)value; usage_min_valid = true; }
            else if (tag == 2) { usage_max = (uint16_t)value; usage_max_valid = true; }
            else if (tag == 0 && usage_page == HID_USAGE_PAGE_DESKTOP &&
                     value == HID_USAGE_DESKTOP_KEYBOARD) {
                keyboard_application = true;
            }
            continue;
        }
        if (type != 0) continue;
        if (tag == 10) { /* Collection */
            continue;
        }
        if (tag == 12) { /* End Collection */
            keyboard_application = false;
            continue;
        }
        if (tag == 8) { /* Input */
            uint16_t const base = input_offsets[report_id];
            bool const constant = (value & 0x01u) != 0;
            bool const variable = (value & 0x02u) != 0;
            bool const matching_report = keyboard_application &&
                usage_page == HID_USAGE_PAGE_KEYBOARD;
            if (!constant && matching_report && report_size != 0) {
                if (variable && report_size == 1 && usage_min_valid &&
                    usage_min == 0xE0u && usage_max_valid && usage_max == 0xE7u) {
                    state->keyboard_layout.report_id = report_id;
                    state->keyboard_layout.modifier_bit_offset = base;
                    state->keyboard_layout.modifier_bit_size = report_count;
                    state->keyboard_layout.has_modifier = true;
                    state->has_keyboard_layout = true;
                } else if (variable && report_size == 1 && usage_min_valid &&
                           usage_min == 0u && usage_max_valid && usage_max <= 0xFFu) {
                    state->keyboard_layout.report_id = report_id;
                    state->keyboard_layout.key_bitmap_bit_offset = base;
                    state->keyboard_layout.key_bitmap_bit_count = report_count;
                    state->keyboard_layout.has_key_bitmap = true;
                    state->has_keyboard_layout = true;
                }
            }
            input_offsets[report_id] = (uint16_t)(base +
                (uint16_t)report_size * report_count);
        }
        usage_min_valid = false;
        usage_max_valid = false;
    }
    if (!state->keyboard_layout.has_modifier ||
        !state->keyboard_layout.has_key_bitmap) {
        state->has_keyboard_layout = false;
    }
}

/* Locate the Num/Caps/Scroll LED bits in the keyboard's real Output report.
 * Report IDs and bit positions are independent from the Input report, so the
 * common one-byte/same-ID layout is only a fallback. */
static void parse_keyboard_led_output(struct hid_instance_state *state,
                                      uint8_t const *desc, uint16_t len)
{
    uint16_t usage_page = 0;
    uint8_t report_size = 0;
    uint8_t report_count = 0;
    uint8_t report_id = 0;
    uint16_t output_offsets[256] = { 0 };
    uint16_t usages[MAX_LED_LOCAL_USAGES] = { 0 };
    uint8_t usage_count = 0;
    uint16_t usage_min = 0;
    bool usage_min_valid = false;
    bool selected = false;
    uint8_t selected_report_id = 0;
    uint16_t selected_offsets[3] = { 0xFFFFu, 0xFFFFu, 0xFFFFu };

    for (uint16_t pos = 0; pos < len;) {
        uint8_t const prefix = desc[pos++];
        if (prefix == 0xFE) {
            if (pos + 2 > len) break;
            uint8_t const long_size = desc[pos++];
            pos++;
            pos = (uint16_t)((pos + long_size <= len) ? pos + long_size : len);
            continue;
        }

        uint8_t const size_code = prefix & 0x03;
        uint8_t const size = size_code == 3 ? 4 : size_code;
        uint8_t const type = (prefix >> 2) & 0x03;
        uint8_t const tag = (prefix >> 4) & 0x0F;
        if (pos + size > len) break;
        uint32_t const value = hid_item_value(desc + pos, size);
        pos += size;

        if (type == 1) { /* Global */
            if (tag == 0) usage_page = (uint16_t)value;
            else if (tag == 7) report_size = (uint8_t)value;
            else if (tag == 8) report_id = (uint8_t)value;
            else if (tag == 9) report_count = (uint8_t)value;
            continue;
        }
        if (type == 2) { /* Local */
            if (tag == 0 && usage_count < MAX_LED_LOCAL_USAGES) {
                usages[usage_count++] = (uint16_t)value;
            } else if (tag == 1) {
                usage_min = (uint16_t)value;
                usage_min_valid = true;
            }
            continue;
        }
        if (type != 0) continue;

        if (tag == 9) { /* Output */
            bool const constant = (value & 0x01u) != 0;
            bool const variable = (value & 0x02u) != 0;
            uint16_t const base = output_offsets[report_id];

            if (!constant && variable && usage_page == HID_USAGE_PAGE_LEDS &&
                report_size == 1) {
                for (uint8_t i = 0; i < report_count; ++i) {
                    uint16_t const usage = i < usage_count ? usages[i] :
                        (usage_min_valid ? (uint16_t)(usage_min + i) : 0);
                    if (usage < 1 || usage > 3) continue;

                    if (!selected) {
                        selected = true;
                        selected_report_id = report_id;
                    }
                    if (selected_report_id == report_id) {
                        selected_offsets[usage - 1] =
                            (uint16_t)(base + i);
                    }
                }
            }
            output_offsets[report_id] =
                (uint16_t)(base + (uint16_t)report_size * report_count);
        }

        /* HID local items apply only to the next Main item. */
        usage_count = 0;
        usage_min_valid = false;
    }

    if (!selected || (selected_offsets[0] == 0xFFFFu && selected_offsets[1] == 0xFFFFu)) {
        return;
    }

    uint16_t const payload_bytes =
        (uint16_t)((output_offsets[selected_report_id] + 7u) / 8u);
    uint16_t const output_bytes = payload_bytes +
        (selected_report_id != 0 ? 1u : 0u);
    if (payload_bytes == 0 || output_bytes > MAX_LED_OUTPUT_REPORT_LEN) {
        return;
    }

    state->led_output_report_id = selected_report_id;
    state->led_output_report_len = (uint8_t)output_bytes;
    memcpy(state->led_output_bit_offsets, selected_offsets,
           sizeof(selected_offsets));
    state->has_led_output = true;
}

static uint16_t read_report_bits(uint8_t const *data, uint16_t len,
                                 uint16_t bit_offset, uint8_t bit_size)
{
    if (bit_size == 0 || bit_size > 16 ||
        bit_offset + bit_size > (uint32_t)len * 8u) return 0;
    uint16_t value = 0;
    for (uint8_t i = 0; i < bit_size; ++i) {
        uint16_t const bit = (uint16_t)(bit_offset + i);
        if (data[bit / 8] & (1u << (bit % 8))) value |= (uint16_t)(1u << i);
    }
    return value;
}

static uint16_t decode_consumer_usage(struct hid_instance_state const *state,
                                      uint8_t const *report, uint16_t len)
{
    uint8_t report_id = 0;
    bool has_report_ids = false;
    for (uint8_t i = 0; i < state->report_count; ++i) {
        if (state->reports[i].report_id != 0) { has_report_ids = true; break; }
    }
    if (has_report_ids) {
        if (len == 0) return 0;
        report_id = *report++;
        --len;
    }

    for (uint8_t i = 0; i < state->consumer_field_count; ++i) {
        struct consumer_field const *field = &state->consumer_fields[i];
        if (field->report_id != report_id) continue;
        uint16_t const value = read_report_bits(report, len,
                                                field->bit_offset,
                                                field->bit_size);
        uint16_t const usage = field->is_array ? value :
            (value != 0 ? field->usage : 0);
        if (consumer_usage_supported(usage)) return usage;
    }

    /* Fallback for the widespread Report-ID + 16-bit usage array layout. */
    for (uint16_t i = 0; i + 1 < len; i += 2) {
        uint16_t const usage = (uint16_t)(report[i] | (report[i + 1] << 8));
        if (consumer_usage_supported(usage)) return usage;
    }
    return 0;
}

static void forward_consumer_usage(uint16_t usage)
{
    if (usage != 0) {
        consumer_press_ms = board_millis();
    }
    if (previous_consumer_valid && usage == previous_consumer_usage) return;
    uint8_t data[KBD_REPORT_LEN] = {
        (uint8_t)usage, (uint8_t)(usage >> 8), 0, 0, 0, 0, 0, 0
    };
    radio_note_activity();
    if (!spi_queue_input(LINK_TYPE_CONSUMER, data)) {
        /* SPI queue full: stash the latest usage for retry in consumer_task
         * and invalidate dedup state so the next press of the same key is not
         * silently blocked.  Always overwrite consumer_retry_usage with the
         * most recent value so a release (0) replaces a stale press. */
        consumer_retry_usage = usage;
        consumer_retry_pending = true;
        previous_consumer_valid = false;
        return;
    }
    previous_consumer_usage  = usage;
    previous_consumer_valid  = true;
    consumer_retry_pending   = false;
#if CONSUMER_DEBUG
    printf("[CONSUMER] usage=0x%04x\n", usage);
#endif
}

static void consumer_task(void)
{
    /* Retry a consumer frame that was rejected by a full SPI queue.  The
     * caller invokes spi_service_task later in the same loop iteration, so
     * the queue drains between retries. */
    if (consumer_retry_pending) {
        uint8_t data[KBD_REPORT_LEN] = {
            (uint8_t)consumer_retry_usage,
            (uint8_t)(consumer_retry_usage >> 8),
            0, 0, 0, 0, 0, 0
        };
        radio_note_activity();
        if (spi_queue_input(LINK_TYPE_CONSUMER, data)) {
            previous_consumer_usage  = consumer_retry_usage;
            previous_consumer_valid  = true;
            /* Refresh the press timestamp so a retry that arrives after a
             * long stall does not immediately trigger the safety release. */
            if (consumer_retry_usage != 0) {
                consumer_press_ms = board_millis();
            }
            consumer_retry_pending = false;
        }
    }

    if (previous_consumer_valid && previous_consumer_usage != 0 &&
        (uint32_t)(board_millis() - consumer_press_ms) >=
            CONSUMER_SAFETY_RELEASE_MS) {
        forward_consumer_usage(0);
    }
}

static void forward_keyboard_report(const uint8_t input[KBD_REPORT_LEN]);

static bool report_has_key(const uint8_t report[KBD_REPORT_LEN], uint8_t key)
{
    for (uint8_t i = 2; i < KBD_REPORT_LEN; ++i) {
        if (report[i] == key) return true;
    }
    return false;
}

static bool keyboard_boot_report_has_error(
    const uint8_t report[KBD_REPORT_LEN])
{
    for (uint8_t i = 2; i < KBD_REPORT_LEN; ++i) {
        /* HID Keyboard page reserves 0x01..0x03 for ErrorRollOver,
         * POSTFail and ErrorUndefined. They are not actual pressed keys. */
        if (report[i] >= 0x01u && report[i] <= 0x03u) return true;
    }
    return false;
}

/*
 * Decodes any incoming keyboard report:
 * 1. Standard 6KRO 8-byte report: [modifier, reserved, k1..k6]
 * 2. 6KRO with 1-byte Report ID (9 bytes): [id, modifier, reserved, k1..k6]
 * 3. NKRO Bitmap report (10 to 64 bytes): [modifier, bitmap...] or [id, modifier, bitmap...]
 * Outputs standard 8-byte normalized report [modifier, 0, key1..key6].
 * Returns true if valid keyboard report decoded.
 */
static bool keyboard_decode_report(struct hid_instance_state const *state,
                                   tuh_hid_report_info_t const *info,
                                   uint8_t const *report, uint16_t len,
                                   uint8_t output[KBD_REPORT_LEN])
{
    if (report == NULL || len == 0) return false;

    memset(output, 0, KBD_REPORT_LEN);

    /* The BOOT protocol is fixed and unnumbered. */
    if (info != NULL && info->report_id == 0 && len == KBD_REPORT_LEN) {
        memcpy(output, report, KBD_REPORT_LEN);
        output[1] = 0; /* Clear reserved byte */
        if (keyboard_boot_report_has_error(output)) {
            /* Rollover/error: clear keys, retain modifiers */
            memset(output + 2, 0, KBD_REPORT_LEN - 2);
        }
        return true;
    }

    /* A numbered boot-style report is passed with its ID already removed. */
    if (info != NULL && info->report_id != 0 && !state->has_keyboard_layout &&
        len == KBD_REPORT_LEN) {
        memcpy(output, report, KBD_REPORT_LEN);
        output[1] = 0;
        if (keyboard_boot_report_has_error(output)) {
            memset(output + 2, 0, KBD_REPORT_LEN - 2);
        }
        return true;
    }

    if (state == NULL || info == NULL || !state->has_keyboard_layout ||
        info->report_id != state->keyboard_layout.report_id) return false;

    struct keyboard_input_layout const *layout = &state->keyboard_layout;
    uint16_t const total_bits = (uint16_t)(len * 8u);
    if (!layout->has_modifier || !layout->has_key_bitmap ||
        layout->modifier_bit_offset + layout->modifier_bit_size > total_bits ||
        layout->key_bitmap_bit_offset + layout->key_bitmap_bit_count > total_bits) {
        return false;
    }

    output[0] = (uint8_t)read_report_bits(report,
        len, layout->modifier_bit_offset, layout->modifier_bit_size);
    uint8_t key_idx = 2;
    for (uint16_t bit = 0; bit < layout->key_bitmap_bit_count &&
         key_idx < KBD_REPORT_LEN; ++bit) {
        uint16_t const usage = bit;
        if (usage < 0x04u || usage > 0xE7u) continue;
        if (read_report_bits(report, len,
                             (uint16_t)(layout->key_bitmap_bit_offset + bit), 1) != 0) {
            output[key_idx++] = (uint8_t)usage;
        }
    }
    return true;
}


static void keyboard_led_reset(void)
{
    keyboard_led_state = HID_LED_NUM_LOCK;
    keyboard_target_led_state = HID_LED_NUM_LOCK;
    keyboard_rendered_led_state = 0xFF;
    keyboard_lock_pressed = 0;
    keyboard_led_update_pending = true;
    keyboard_led_retry_after_ms = 0;
}

#if KEYBOARD_LED_SYNC_ENABLED
static void keyboard_led_build_output_report(uint8_t led_state)
{
    memset(keyboard_led_tx_report, 0, sizeof(keyboard_led_tx_report));
    for (uint8_t i = 0; i < 3; ++i) {
        if ((led_state & (1u << i)) == 0) continue;

        /* Report-ID interfaces carry the ID as the first data byte too. */
        uint16_t const bit = (uint16_t)keyboard_led_output_bit_offsets[i] +
                             (keyboard_led_output_report_id != 0 ? 8u : 0u);
        if (bit < (uint16_t)keyboard_led_output_report_len * 8u) {
            keyboard_led_tx_report[bit / 8u] |= (uint8_t)(1u << (bit % 8u));
        }
    }
    if (keyboard_led_output_report_id != 0) {
        keyboard_led_tx_report[0] = keyboard_led_output_report_id;
    }
    keyboard_led_tx_state = led_state;
}
#endif

static void keyboard_led_toggle_on_press(
    const uint8_t input[KBD_REPORT_LEN])
{
    static const struct {
        uint8_t key;
        uint8_t led;
    } lock_keys[] = {
        { HID_KEY_NUM_LOCK,    HID_LED_NUM_LOCK },
        { HID_KEY_CAPS_LOCK,   HID_LED_CAPS_LOCK },
        { HID_KEY_SCROLL_LOCK, HID_LED_SCROLL_LOCK },
    };

    uint8_t pressed_now = 0;

    for (size_t i = 0; i < sizeof(lock_keys) / sizeof(lock_keys[0]); ++i) {
        if (report_has_key(input, lock_keys[i].key)) {
            pressed_now |= lock_keys[i].led;
        }
        if ((pressed_now & lock_keys[i].led) != 0 &&
            (keyboard_lock_pressed & lock_keys[i].led) == 0) {
            keyboard_led_state ^= lock_keys[i].led;
            keyboard_target_led_state = keyboard_led_state;
            keyboard_led_update_pending = true;
#if PERIODIC_DEBUG
            printf("[KBD LED] local state=0x%02x\n", keyboard_led_state);
#endif
        }
    }

    keyboard_lock_pressed = pressed_now;
}

/* Scenario B: True PC Host Protocol Replication for Sonix SN32 Keyboard.
 * Delivers LED output report via asynchronous EP0 SET_REPORT transfers as soon
 * as the previous transfer has completed. The request is submitted immediately;
 * bus completion still determines when the next request may be issued. */
static void keyboard_led_task(void)
{
#if !KEYBOARD_LED_SYNC_ENABLED
    keyboard_led_update_pending = false;
    return;
#else
    if (!kbd_is_mounted || keyboard_led_transfer_active) {
        return;
    }

    if (keyboard_target_led_state == keyboard_rendered_led_state) {
        return;
    }

#if HID_DIAGNOSTIC_LOG
    uint32_t const now = board_millis();
#endif

    keyboard_led_build_output_report(keyboard_target_led_state);
#if HID_DIAGNOSTIC_LOG
    printf("[LED TX %lu] SET_REPORT id=%u type=%u len=%u state=%02x wire=",
           (unsigned long)now, keyboard_led_output_report_id,
           HID_REPORT_TYPE_OUTPUT, keyboard_led_output_report_len,
           keyboard_led_tx_state);
    for (uint8_t i = 0; i < keyboard_led_output_report_len; ++i) {
        printf(" %02x", keyboard_led_tx_report[i]);
    }
    printf("\n");
#endif
    bool const submitted = tuh_hid_set_report(kbd_dev_addr, kbd_instance,
                           keyboard_led_output_report_id,
                           HID_REPORT_TYPE_OUTPUT,
                           keyboard_led_tx_report,
                           keyboard_led_output_report_len);
#if HID_DIAGNOSTIC_LOG
    printf("[LED SUBMIT %lu] accepted=%u\n", (unsigned long)now,
           submitted ? 1u : 0u);
#endif
    if (submitted) {
        keyboard_led_transfer_active = true;
    } else {
        /* TinyUSB can reject a control transfer while EP0 is busy. Keep the
         * target dirty and retry on the next normal main-loop iteration. */
    }
#endif
}


static void null_movement_reset(void)
{
    memset(previous_physical_report, 0, sizeof(previous_physical_report));
    memset(previous_output_report, 0, sizeof(previous_output_report));
    active_ad_key = 0;
    active_ws_key = 0;
    previous_physical_valid = false;
    previous_output_valid = false;
}

#if NULL_MOVEMENT_ENABLED
static uint8_t select_last_input_key(bool first_now, bool second_now,
                                     bool first_pressed, bool second_pressed,
                                     uint8_t first_key, uint8_t second_key,
                                     uint8_t previous_active)
{
    if (first_pressed != second_pressed) {
        return first_pressed ? first_key : second_key;
    }
    if (first_now && second_now) {
        if (previous_active == first_key || previous_active == second_key) {
            return previous_active;
        }
        /* Both arrived in one USB poll, so their physical order is unknowable. */
        return second_key;
    }
    if (first_now) return first_key;
    if (second_now) return second_key;
    return 0;
}

static void append_key_once(uint8_t output[KBD_REPORT_LEN],
                            uint8_t *output_index, uint8_t key)
{
    if (key == 0 || *output_index >= KBD_REPORT_LEN) return;

    for (uint8_t i = 2; i < *output_index; ++i) {
        if (output[i] == key) return;
    }
    output[(*output_index)++] = key;
}
#endif

/*
 * Implements the attached AutoHotkey script in firmware. Physical state and
 * output state are kept separately: the most recently pressed key wins while
 * both opposites are held, and releasing it restores the still-held key.
 */
static void filter_null_movement(const uint8_t input[KBD_REPORT_LEN],
                                 uint8_t output[KBD_REPORT_LEN])
{
#if !NULL_MOVEMENT_ENABLED
    memcpy(output, input, KBD_REPORT_LEN);
    return;
#else
    bool const a_now = report_has_key(input, HID_KEY_A);
    bool const d_now = report_has_key(input, HID_KEY_D);
    bool const w_now = report_has_key(input, HID_KEY_W);
    bool const s_now = report_has_key(input, HID_KEY_S);
    bool const a_before = previous_physical_valid &&
                            report_has_key(previous_physical_report, HID_KEY_A);
    bool const d_before = previous_physical_valid &&
                            report_has_key(previous_physical_report, HID_KEY_D);
    bool const w_before = previous_physical_valid &&
                            report_has_key(previous_physical_report, HID_KEY_W);
    bool const s_before = previous_physical_valid &&
                            report_has_key(previous_physical_report, HID_KEY_S);

    active_ad_key = select_last_input_key(a_now, d_now,
                                         a_now && !a_before,
                                         d_now && !d_before,
                                         HID_KEY_A, HID_KEY_D, active_ad_key);
    active_ws_key = select_last_input_key(w_now, s_now,
                                         w_now && !w_before,
                                         s_now && !s_before,
                                         HID_KEY_W, HID_KEY_S, active_ws_key);

    memset(output, 0, KBD_REPORT_LEN);
    output[0] = input[0];
    output[1] = input[1];
    uint8_t output_index = 2;

    for (uint8_t i = 2; i < KBD_REPORT_LEN; ++i) {
        uint8_t const key = input[i];

        if ((key == HID_KEY_A || key == HID_KEY_D) && key != active_ad_key) {
            continue;
        }
        if ((key == HID_KEY_W || key == HID_KEY_S) && key != active_ws_key) {
            continue;
        }
        append_key_once(output, &output_index, key);
    }

    memcpy(previous_physical_report, input, KBD_REPORT_LEN);
    previous_physical_valid = true;
#endif
}

static void forward_keyboard_report(const uint8_t input[KBD_REPORT_LEN])
{
    uint8_t output[KBD_REPORT_LEN];

    keyboard_led_toggle_on_press(input);
    filter_null_movement(input, output);
    if (previous_output_valid &&
        memcmp(output, previous_output_report, KBD_REPORT_LEN) == 0) {
        return;
    }

    radio_note_activity();
    if (!spi_send_keyboard_transition(output)) return;
    memcpy(previous_output_report, output, KBD_REPORT_LEN);
    previous_output_valid = true;
    total_output_reports_sent++;

#if HOT_PATH_DEBUG
    printf("[HID->SPI #%lu] %02x %02x %02x %02x %02x %02x %02x %02x\n",
           (unsigned long)total_output_reports_sent,
           output[0], output[1], output[2], output[3],
           output[4], output[5], output[6], output[7]);
#endif
}

/*--------------------------------------------------------------------+
 *  RGB battery LED — fully local to RP2040, PWM on GP21/20/19.
 *--------------------------------------------------------------------*/
struct rgb_color {
    uint8_t r;
    uint8_t g;
    uint8_t b;
};

static uint slice_r, slice_g, slice_b;
static uint chan_r, chan_g, chan_b;
static bool led_pwm_running = true;

static void led_off(void);

static void led_pwm_enable(bool enable)
{
    if (led_pwm_running == enable) return;
    led_pwm_running = enable;
    if (!enable) {
        led_off();
    }
    pwm_set_enabled(slice_r, enable);
    pwm_set_enabled(slice_g, enable);
    if (slice_b != slice_g) {
        pwm_set_enabled(slice_b, enable);
    }
}

static void led_pwm_init(void)
{
    gpio_set_function(PIN_LED_R, GPIO_FUNC_PWM);
    gpio_set_function(PIN_LED_G, GPIO_FUNC_PWM);
    gpio_set_function(PIN_LED_B, GPIO_FUNC_PWM);

    slice_r = pwm_gpio_to_slice_num(PIN_LED_R);
    slice_g = pwm_gpio_to_slice_num(PIN_LED_G);
    slice_b = pwm_gpio_to_slice_num(PIN_LED_B);
    chan_r  = pwm_gpio_to_channel(PIN_LED_R);
    chan_g  = pwm_gpio_to_channel(PIN_LED_G);
    chan_b  = pwm_gpio_to_channel(PIN_LED_B);

    pwm_set_wrap(slice_r, LED_PWM_WRAP);
    pwm_set_wrap(slice_g, LED_PWM_WRAP);
    pwm_set_wrap(slice_b, LED_PWM_WRAP);
    uint8_t const off_level = LED_COMMON_ANODE ? LED_PWM_WRAP : 0;
    pwm_set_chan_level(slice_r, chan_r, off_level);
    pwm_set_chan_level(slice_g, chan_g, off_level);
    pwm_set_chan_level(slice_b, chan_b, off_level);
    pwm_set_enabled(slice_r, true);
    pwm_set_enabled(slice_g, true);
    pwm_set_enabled(slice_b, true);
    led_pwm_running = true;
}

static uint8_t led_pwm_level(uint8_t brightness)
{
#if LED_COMMON_ANODE
    return LED_PWM_WRAP - brightness;
#else
    return brightness;
#endif
}

static void led_apply(struct rgb_color color)
{
    if (!led_pwm_running && (color.r != 0 || color.g != 0 || color.b != 0)) {
        led_pwm_enable(true);
    }
    pwm_set_chan_level(slice_r, chan_r, led_pwm_level(color.r));
    pwm_set_chan_level(slice_g, chan_g, led_pwm_level(color.g));
    pwm_set_chan_level(slice_b, chan_b, led_pwm_level(color.b));
}

static struct rgb_color led_scale(struct rgb_color color, uint8_t level)
{
    return (struct rgb_color) {
        .r = (uint8_t)(((uint16_t)color.r * level) / 255u),
        .g = (uint8_t)(((uint16_t)color.g * level) / 255u),
        .b = (uint8_t)(((uint16_t)color.b * level) / 255u),
    };
}

static void led_off(void)
{
    uint8_t const off_level = LED_COMMON_ANODE ? LED_PWM_WRAP : 0;
    pwm_set_chan_level(slice_r, chan_r, off_level);
    pwm_set_chan_level(slice_g, chan_g, off_level);
    pwm_set_chan_level(slice_b, chan_b, off_level);
}

static struct rgb_color battery_color_for_pct(uint8_t pct)
{
    if (pct >= 75) return (struct rgb_color) { 0, 255, 0 };   // green
    if (pct >= 50) return (struct rgb_color) { 255, 255, 0 }; // yellow
    if (pct >= 25) return (struct rgb_color) { 255, 75, 0 };  // orange
    return (struct rgb_color) { 255, 0, 0 };                  // red
}

/*--------------------------------------------------------------------+
 *  Battery measurement/state machine — local ADC authority plus low-priority
 *  telemetry; never blocks or wakes the urgent input path.
 *--------------------------------------------------------------------*/
enum battery_led_state {
    BATT_LED_BOOT,
    BATT_LED_IDLE,
    BATT_LED_CHARGING,
    BATT_LED_FULL,
    BATT_LED_UNPLUG_SHOW,
};

static enum battery_led_state battery_led_state = BATT_LED_BOOT;

#if IDLE_DORMANT_ENABLE
/* CHARGING keeps the keyboard up so its LED stays visible. FULL does not:
 * without a charger-detect pin it cannot be told apart from a full battery
 * that was unplugged, and that state lasts for hours. */
static bool battery_allows_idle_dormant(void)
{
    return battery_led_state == BATT_LED_IDLE ||
           battery_led_state == BATT_LED_FULL;
}
#endif
static uint32_t battery_state_started_ms;
static uint32_t battery_slope_enable_after_ms;
static uint32_t battery_filtered_mv;
static uint32_t battery_previous_sample_mv;
static uint32_t battery_baseline_mv;
static uint32_t battery_charge_peak_mv;
static uint32_t battery_history_mv[BATT_HISTORY_LEN];
static uint8_t  battery_history_idx = 0;
static bool     battery_history_filled = false;
static uint16_t battery_no_rise_seconds = 0;
static int8_t   battery_trend_counter;
static uint8_t  battery_pct;
static bool     battery_sample_valid;
static uint32_t battery_invalid_sample_count;

static void battery_adc_init(void)
{
    adc_init();
    adc_gpio_init(PIN_BATT_ADC);
    adc_select_input(BATT_ADC_INPUT);

    printf("[BATT] ADC init OK on GP%d (input %d)\n",
           PIN_BATT_ADC, BATT_ADC_INPUT);
}

static uint32_t battery_read_mv(void)
{
    adc_select_input(BATT_ADC_INPUT);
    uint32_t raw_sum = 0;

    /* Discard the first conversion after selecting the high-impedance divider
     * channel, then average 64 conversions for ultra-low noise and maximum ENOB. */
    (void)adc_read();
    for (uint8_t i = 0; i < 64; ++i) {
        raw_sum += adc_read();
    }

    uint32_t const raw_average = (raw_sum + 32u) / 64u;
    uint32_t const battery_mv = (raw_average * BATT_ADC_SCALE_NUM + (BATT_ADC_SCALE_DEN / 2u)) / BATT_ADC_SCALE_DEN;
    if (battery_mv < BATT_VALID_MIN_MV ||
        battery_mv > BATT_VALID_MAX_MV) {
        battery_invalid_sample_count++;
        return 0;
    }
    return battery_mv;
}

static uint8_t battery_pct_for_mv(uint32_t batt_mv)
{
    if (batt_mv <= BATT_MIN_MV) return 0;
    if (batt_mv >= BATT_MAX_MV) return 100;
    return (uint8_t)((batt_mv - BATT_MIN_MV) * 100 /
                     (BATT_MAX_MV - BATT_MIN_MV));
}


static void battery_reset_history(uint32_t val)
{
    for (uint8_t i = 0; i < BATT_HISTORY_LEN; ++i) {
        battery_history_mv[i] = val;
    }
    battery_history_idx = 0;
    battery_history_filled = false;
}

static bool battery_visual_update_deferred(void)
{
    return spi_retry_pending || spi_input_queue_count != 0 ||
           radio_wake_queue_count != 0 ||
           usb_host_event_head != usb_host_event_tail;
}

static void battery_update_led(uint32_t now)
{
#if HID_DIAGNOSTIC_LOG
    /* Temporary OTA reverse-path diagnostic flash (see ota_diag_blink). */
    if (ota_diag_blink_color != 0u) {
        if ((int32_t)(ota_diag_blink_until_ms - now) > 0) {
            led_apply(ota_diag_blink_color == 1u
                          ? (struct rgb_color){ 0, 0, 255 }
                          : (struct rgb_color){ 255, 0, 0 });
            return;
        }
        ota_diag_blink_color = 0u;
        led_off();
    }
#endif

    static uint32_t last_led_update_ms = 0;
    if (battery_visual_update_deferred() ||
        (uint32_t)(now - last_led_update_ms) < BATT_LED_UPDATE_MS) {
        return;
    }
    last_led_update_ms = now;

    if (radio_sleep_indicator_active) {
        uint32_t const elapsed = now - radio_sleep_indicator_started_ms;
        uint32_t const duration = RADIO_SLEEP_BLINK_COUNT * 2u *
                                  RADIO_SLEEP_BLINK_HALF_PERIOD_MS;

        if (elapsed < duration) {
            if ((elapsed / RADIO_SLEEP_BLINK_HALF_PERIOD_MS) % 2u == 0u) {
                led_apply((struct rgb_color) { 0, 0, 255 });
            } else {
                led_off();
            }
            return;
        }
        radio_sleep_indicator_active = false;
    }

    if (radio_power_state == RADIO_SYSTEM_OFF && keyboard_report_is_released()) {
        if (battery_led_state != BATT_LED_CHARGING && battery_led_state != BATT_LED_FULL) {
            led_pwm_enable(false);
            return;
        }
    }

    if (!battery_sample_valid) {
        led_off();
        return;
    }

    struct rgb_color const color = battery_color_for_pct(battery_pct);

    switch (battery_led_state) {
    case BATT_LED_BOOT:
    case BATT_LED_FULL:
    case BATT_LED_UNPLUG_SHOW:
        led_apply(color);
        break;
    case BATT_LED_CHARGING:
        /* Hardware-PWM breathing: smooth pulse with minimum brightness floor
         * so it is clearly visible and breathing continuously, never turning completely off. */
        {
            uint32_t const phase = (now - battery_state_started_ms) %
                                   BATT_PULSE_PERIOD_MS;
            uint32_t const half_period = BATT_PULSE_PERIOD_MS / 2u;
            uint32_t const ramp = phase < half_period ?
                                  phase : (BATT_PULSE_PERIOD_MS - phase);
            uint8_t const min_brightness = 25;
            uint8_t const brightness = (uint8_t)(
                min_brightness + (((255u - min_brightness) * ramp) / half_period));
            led_apply(led_scale(color, brightness));
        }
        break;
    case BATT_LED_IDLE:
    default:
        led_off();
        break;
    }
}

static void battery_start_display(void)
{
    uint32_t const initial_mv = battery_read_mv();

    battery_filtered_mv = initial_mv;
    battery_previous_sample_mv = initial_mv;
    battery_baseline_mv = initial_mv;
    battery_charge_peak_mv = initial_mv;
    battery_trend_counter = 0;
    battery_sample_valid = initial_mv != 0;
    battery_pct = battery_sample_valid ? battery_pct_for_mv(initial_mv) : 0;
    battery_state_started_ms = board_millis();
    battery_last_check_ms = battery_state_started_ms;
    battery_led_state = BATT_LED_BOOT;
    battery_last_tx_ms = battery_state_started_ms;
    battery_tx_pending = false;
    battery_spi_pending = false;
    battery_reset_history(initial_mv);
    battery_no_rise_seconds = 0;
    battery_update_led(battery_state_started_ms);

#if PERIODIC_DEBUG
    printf("[BATT] boot mv=%lu pct=%u\n",
           (unsigned long)initial_mv, battery_pct);
#endif
}

static void battery_set_led_state(enum battery_led_state next_state,
                                  uint32_t now)
{
    if (battery_led_state == next_state) {
        return;
    }
    battery_led_state = next_state;
    battery_pct = battery_pct_for_mv(battery_filtered_mv);
    battery_state_started_ms = now;
    battery_material_step = true;
    battery_tx_pending = true;
    if (next_state == BATT_LED_CHARGING || next_state == BATT_LED_FULL) {
        led_pwm_enable(true);
    }
}

static void battery_sample_task(uint32_t now)
{
    if (now - battery_last_check_ms < BATT_CHECK_MS) return;
    battery_last_check_ms = now;

    uint32_t const sample_mv = battery_read_mv();
    if (sample_mv == 0) {
        return;
    }
    if (!battery_sample_valid) {
        battery_filtered_mv = sample_mv;
        battery_previous_sample_mv = sample_mv;
        battery_baseline_mv = sample_mv;
        battery_charge_peak_mv = sample_mv;
        battery_trend_counter = 0;
        battery_pct = battery_pct_for_mv(sample_mv);
        battery_sample_valid = true;
        battery_material_step = true;
        battery_tx_pending = true;
        battery_reset_history(sample_mv);
        battery_no_rise_seconds = 0;
        return;
    }
    /* During Boot, use the current hardware-filtered ADC sample directly. */
    if (battery_led_state == BATT_LED_BOOT) {
        battery_previous_sample_mv = battery_filtered_mv;
        battery_filtered_mv = sample_mv;
        battery_pct = battery_pct_for_mv(sample_mv);
        battery_baseline_mv = sample_mv;
        battery_charge_peak_mv = sample_mv;
        battery_trend_counter = 0;
        battery_reset_history(sample_mv);
        battery_no_rise_seconds = 0;
        return;
    }

    uint32_t const previous_filtered_mv = battery_filtered_mv;
    battery_filtered_mv = (battery_filtered_mv * 3 + sample_mv) / 4;
    battery_previous_sample_mv = previous_filtered_mv;
    battery_pct = battery_pct_for_mv(battery_filtered_mv);

    /* Update rolling 15-second history */
    uint32_t const oldest_history_mv = battery_history_mv[battery_history_idx];
    battery_history_mv[battery_history_idx] = battery_filtered_mv;
    battery_history_idx = (battery_history_idx + 1) % BATT_HISTORY_LEN;
    if (battery_history_idx == 0) {
        battery_history_filled = true;
    }

    if ((int32_t)(now - battery_slope_enable_after_ms) < 0) {
        battery_baseline_mv = battery_filtered_mv;
        battery_charge_peak_mv = battery_filtered_mv;
        battery_trend_counter = 0;
        battery_no_rise_seconds = 0;
        return;
    }

    if (battery_baseline_mv == 0) {
        battery_baseline_mv = battery_filtered_mv;
    }
    if (battery_charge_peak_mv == 0) {
        battery_charge_peak_mv = battery_filtered_mv;
    }

    int32_t const delta_15s = battery_history_filled ?
        ((int32_t)battery_filtered_mv - (int32_t)oldest_history_mv) : 0;

    switch (battery_led_state) {
    case BATT_LED_IDLE: {
        /* Check if battery reached full on battery power */
        if (battery_filtered_mv >= BATT_MAX_MV) {
            battery_charge_peak_mv = battery_filtered_mv;
            battery_baseline_mv = battery_filtered_mv;
            battery_trend_counter = 0;
            battery_no_rise_seconds = 0;
            battery_set_led_state(BATT_LED_FULL, now);
            return;
        }

        int32_t const diff_from_baseline = (int32_t)battery_filtered_mv - (int32_t)battery_baseline_mv;
        bool const plug_step = diff_from_baseline >= (int32_t)BATT_CHARGE_STEP_MV ||
                               (battery_history_filled && delta_15s >= (int32_t)BATT_CHARGE_STEP_MV);
        bool const cc_rising = battery_history_filled && (delta_15s >= (int32_t)BATT_CHARGE_SLOPE_MV);

        if (plug_step || cc_rising) {
            if (battery_trend_counter < 10) battery_trend_counter += 2;
            if (battery_trend_counter >= (plug_step ? BATT_CHARGE_STEP_CONFIRMS : 3)) {
                battery_charge_peak_mv = battery_filtered_mv;
                battery_baseline_mv = battery_filtered_mv;
                battery_no_rise_seconds = 0;
                battery_trend_counter = 0;
                battery_reset_history(battery_filtered_mv);
                led_pwm_enable(true);
                battery_set_led_state(BATT_LED_CHARGING, now);
                return;
            }
        } else if (diff_from_baseline < 0) {
            /* Very slow baseline pull downwards (tau ~ 256s) so temporary backlight doesn't drag baseline down */
            battery_baseline_mv = (battery_baseline_mv * 255 + battery_filtered_mv + 128) / 256;
            if (battery_trend_counter > 0) battery_trend_counter--;
        } else {
            /* Minor drift: very slow baseline pull and decay trend counter */
            battery_baseline_mv = (battery_baseline_mv * 63 + battery_filtered_mv + 32) / 64;
            if (battery_trend_counter > 0) battery_trend_counter--;
        }
        break;
    }

    case BATT_LED_CHARGING: {
        if (battery_filtered_mv > battery_charge_peak_mv) {
            battery_charge_peak_mv = battery_filtered_mv;
            battery_no_rise_seconds = 0;
        } else {
            if (battery_no_rise_seconds < 3600) battery_no_rise_seconds++;
        }
        battery_baseline_mv = battery_charge_peak_mv;

        /* Check if reached 100% full */
        if (battery_filtered_mv >= BATT_MAX_MV) {
            battery_trend_counter = 0;
            battery_no_rise_seconds = 0;
            battery_reset_history(battery_filtered_mv);
            battery_set_led_state(BATT_LED_FULL, now);
            return;
        }

        /* Check for unplug: sudden drop >= BATT_UNPLUG_DROP_MV below peak */
        int32_t const drop_from_peak = (int32_t)battery_charge_peak_mv - (int32_t)battery_filtered_mv;
        if (drop_from_peak >= (int32_t)BATT_UNPLUG_DROP_MV) {
            battery_baseline_mv = battery_filtered_mv;
            battery_charge_peak_mv = battery_filtered_mv;
            battery_trend_counter = 0;
            battery_no_rise_seconds = 0;
            battery_reset_history(battery_filtered_mv);
            battery_set_led_state(BATT_LED_UNPLUG_SHOW, now);
            return;
        }

        /* In CC range (< 4.10V), if voltage has not risen at all for BATT_NO_RISE_TIMEOUT_S (600s) and flat/falling, exit to IDLE */
        if (battery_filtered_mv < BATT_CV_THRESHOLD_MV && battery_no_rise_seconds >= BATT_NO_RISE_TIMEOUT_S && delta_15s <= 0) {
            battery_baseline_mv = battery_filtered_mv;
            battery_charge_peak_mv = battery_filtered_mv;
            battery_trend_counter = 0;
            battery_no_rise_seconds = 0;
            battery_reset_history(battery_filtered_mv);
            battery_set_led_state(BATT_LED_IDLE, now);
            return;
        }
        break;
    }

    case BATT_LED_FULL: {
        if (battery_filtered_mv > battery_charge_peak_mv) {
            battery_charge_peak_mv = battery_filtered_mv;
        }
        battery_baseline_mv = battery_charge_peak_mv;

        int32_t const drop_from_peak = (int32_t)battery_charge_peak_mv - (int32_t)battery_filtered_mv;
        if (drop_from_peak >= (int32_t)BATT_UNPLUG_DROP_MV || battery_filtered_mv < BATT_FULL_EXIT_MV) {
            battery_baseline_mv = battery_filtered_mv;
            battery_charge_peak_mv = battery_filtered_mv;
            battery_trend_counter = 0;
            battery_no_rise_seconds = 0;
            battery_reset_history(battery_filtered_mv);
            battery_set_led_state(BATT_LED_UNPLUG_SHOW, now);
            return;
        }
        break;
    }

    case BATT_LED_UNPLUG_SHOW:
    case BATT_LED_BOOT:
    default:
        break;
    }
}

static uint8_t battery_link_state(void)
{
    switch (battery_led_state) {
    case BATT_LED_CHARGING:
        return 1; /* charging */
    case BATT_LED_FULL:
        return 3; /* full */
    case BATT_LED_UNPLUG_SHOW:
    case BATT_LED_IDLE:
        return 2; /* discharging */
    case BATT_LED_BOOT:
    default:
        return 4; /* unknown */
    }
}

static void battery_telemetry_task(uint32_t now)
{
    if (battery_material_step ||
        (uint32_t)(now - battery_last_tx_ms) >=
        BATTERY_TELEMETRY_PERIOD_MS) {
        battery_tx_pending = true;
    }

    if (!battery_sample_valid || !battery_tx_pending ||
        radio_power_state != RADIO_AWAKE) {
        return;
    }

    if ((uint32_t)(now - radio_last_activity_ms) <
            BATTERY_HID_QUIET_GUARD_MS ||
        radio_wake_queue_count != 0 || spi_input_queue_count != 0 ||
        spi_retry_pending || battery_spi_pending ||
        keyboard_led_transfer_active) {
        return;
    }

    uint32_t const tx_mv = battery_filtered_mv;
    uint8_t data[KBD_REPORT_LEN] = {
        battery_pct,
        battery_link_state(),
        (uint8_t)tx_mv,
        (uint8_t)(tx_mv >> 8),
        battery_sequence++,
        (uint8_t)(0x01u | (battery_material_step ? 0x02u : 0x00u)),
        0,
        0,
    };

    if (spi_queue_input(LINK_TYPE_BATTERY, data)) {
        battery_tx_pending = false;
        battery_material_step = false;
        battery_last_tx_ms = now;
    }
}

static void battery_task(void)
{
#if WIRELESS_KEYBOARD_OTA_SUPPORT
    if (dfu_session_active) return;
#endif
    uint32_t const now = board_millis();

    battery_sample_task(now);

    if (battery_led_state == BATT_LED_BOOT &&
        now - battery_state_started_ms >= BATT_BOOT_SHOW_MS) {
        battery_led_state = battery_sample_valid &&
                            battery_filtered_mv >= BATT_MAX_MV ?
                            BATT_LED_FULL : BATT_LED_IDLE;
        battery_state_started_ms = now;
        battery_slope_enable_after_ms = now +
                                        BATT_POST_BOOT_SLOPE_GUARD_MS;
        battery_baseline_mv = battery_filtered_mv;
        battery_charge_peak_mv = battery_filtered_mv;
        battery_trend_counter = 0;
        battery_no_rise_seconds = 0;
        battery_reset_history(battery_filtered_mv);
        battery_material_step = true;
        battery_tx_pending = true;
    } else if (battery_led_state == BATT_LED_UNPLUG_SHOW &&
               now - battery_state_started_ms >= BATT_EVENT_SHOW_MS) {
        battery_led_state = battery_sample_valid &&
                            battery_filtered_mv >= BATT_MAX_MV ?
                            BATT_LED_FULL : BATT_LED_IDLE;
        battery_state_started_ms = now;
        battery_baseline_mv = battery_filtered_mv;
        battery_charge_peak_mv = battery_filtered_mv;
        battery_trend_counter = 0;
        battery_no_rise_seconds = 0;
        battery_reset_history(battery_filtered_mv);
        battery_material_step = true;
        battery_tx_pending = true;
    }

    battery_update_led(now);
    battery_telemetry_task(now);
}

/*--------------------------------------------------------------------+
 *  Periodic status dump
 *--------------------------------------------------------------------*/
static void status_task(void)
{
#if PERIODIC_DEBUG
    static uint32_t last_print_ms = 0;
    uint32_t now = board_millis();
    if (now - last_print_ms < 3000) return;
    last_print_ms = now;

    printf("[STATUS] uptime=%lus | HID mounted=%d addr=%u | HID reports rx=%lu | SPI frames tx=%lu\n",
           (unsigned long)(now / 1000), kbd_is_mounted, kbd_dev_addr,
           (unsigned long)total_hid_reports_received,
           (unsigned long)total_spi_frames_sent);
#endif
}

static void usb_descriptor_dump_task(void)
{
#if CONSUMER_DEBUG
    if (pending_descriptor_dev_addr == 0 ||
        (int32_t)(board_millis() - descriptor_dump_after_ms) < 0) return;

    uint8_t const dev_addr = pending_descriptor_dev_addr;
    pending_descriptor_dev_addr = 0;
    tusb_desc_device_t device_desc;
    uint8_t const device_result = tuh_descriptor_get_device_sync(
        dev_addr, &device_desc, sizeof(device_desc));
    if (device_result != XFER_RESULT_SUCCESS) {
        printf("[USB DESC] device read failed: result=%u\n", device_result);
        return;
    }

    printf("[USB DESC] VID=%04x PID=%04x USB=%04x class=%02x/%02x/%02x configs=%u\n",
           device_desc.idVendor, device_desc.idProduct, device_desc.bcdUSB,
           device_desc.bDeviceClass, device_desc.bDeviceSubClass,
           device_desc.bDeviceProtocol, device_desc.bNumConfigurations);

    static uint8_t config_desc[512] __attribute__((aligned(4)));
    for (uint8_t config_index = 0;
         config_index < device_desc.bNumConfigurations; ++config_index) {
        uint8_t result = tuh_descriptor_get_configuration_sync(
            dev_addr, config_index, config_desc, sizeof(tusb_desc_configuration_t));
        if (result != XFER_RESULT_SUCCESS) {
            printf("[USB DESC] config[%u] header failed: result=%u\n",
                   config_index, result);
            continue;
        }

        tusb_desc_configuration_t const *header =
            (tusb_desc_configuration_t const *)config_desc;
        uint16_t const requested_len = header->wTotalLength < sizeof(config_desc) ?
            header->wTotalLength : sizeof(config_desc);
        result = tuh_descriptor_get_configuration_sync(
            dev_addr, config_index, config_desc, requested_len);
        if (result != XFER_RESULT_SUCCESS) {
            printf("[USB DESC] config[%u] body failed: result=%u\n",
                   config_index, result);
            continue;
        }

        header = (tusb_desc_configuration_t const *)config_desc;
        printf("[USB DESC] config[%u] value=%u interfaces=%u total=%u captured=%u\n",
               config_index, header->bConfigurationValue,
               header->bNumInterfaces, header->wTotalLength, requested_len);
        for (uint16_t offset = 0; offset + 2 <= requested_len;) {
            uint8_t const length = config_desc[offset];
            uint8_t const type = config_desc[offset + 1];
            if (length < 2 || offset + length > requested_len) break;
            printf("[USB CFG %03u]", offset);
            for (uint8_t i = 0; i < length; ++i) {
                printf(" %02x", config_desc[offset + i]);
            }
            printf("\n");
            if (type == TUSB_DESC_INTERFACE &&
                length >= sizeof(tusb_desc_interface_t)) {
                tusb_desc_interface_t const *itf =
                    (tusb_desc_interface_t const *)(config_desc + offset);
                printf("[USB ITF] num=%u alt=%u eps=%u class=%02x/%02x/%02x\n",
                       itf->bInterfaceNumber, itf->bAlternateSetting,
                       itf->bNumEndpoints, itf->bInterfaceClass,
                       itf->bInterfaceSubClass, itf->bInterfaceProtocol);
            }
            offset = (uint16_t)(offset + length);
        }
    }
#endif
}

#if HID_DIAGNOSTIC_LOG
static void hid_endpoint_diagnostic_task(void)
{
    uint32_t const now = board_millis();
    if ((uint32_t)(now - hid_diagnostic_last_summary_ms) < 1000u) return;
    hid_diagnostic_last_summary_ms = now;
    if (!kbd_is_mounted || kbd_dev_addr == 0) return;

    for (uint8_t ordinal = 0; ordinal < CFG_TUH_HID; ++ordinal) {
        endpoint_t *const ep = pio_usb_find_interrupt_in_endpoint(
            kbd_dev_addr, ordinal);
        if (ep == NULL) {
            break;
        }
        printf("[HID EP t=%lu] dev=%u ep=0x%02x size=%u interval=%u "
               "has_transfer=%u actual_len=%u total_len=%u expected_toggle=%u "
               "attempts=%lu accepted=%lu nak=%lu stall=%lu mismatch=%lu "
               "oversize=%lu error=%lu no_response=%lu last_complete=%u "
               "last_pid=0x%02x last_len=%d\n",
               (unsigned long)now, ep->dev_addr, ep->ep_num,
               ep->size, ep->interval, ep->has_transfer ? 1u : 0u,
               ep->actual_len, ep->total_len, ep->data_id,
               (unsigned long)ep->rx_attempt_count,
               (unsigned long)ep->rx_accepted_count,
               (unsigned long)ep->rx_nak_count,
               (unsigned long)ep->rx_stall_count,
               (unsigned long)ep->rx_toggle_mismatch_count,
               (unsigned long)ep->rx_oversize_count,
               (unsigned long)ep->rx_error_count,
               (unsigned long)ep->rx_no_response_count,
               ep->rx_last_complete ? 1u : 0u, ep->rx_last_pid,
               ep->rx_last_length);
    }
}
#endif

/*--------------------------------------------------------------------+
 *  USB HID host callbacks
 *--------------------------------------------------------------------*/
static void hid_poll_note_real_activity(void)
{
    hid_last_real_activity_ms = board_millis();
    if (hid_poll_idle) {
        hid_poll_idle = false;
        (void)pio_usb_host_device_set_interrupt_poll_interval(
            PIO_USB_ROOT_INDEX, kbd_dev_addr, HID_ACTIVE_POLL_INTERVAL_MS);
    }
}

static void hid_poll_force_fast(void)
{
    hid_poll_idle = false;
    hid_poll_fast_grace_until_ms = board_millis() + 250u;
    hid_poll_fast_grace_active = true;
    (void)pio_usb_host_device_set_interrupt_poll_interval(
        PIO_USB_ROOT_INDEX, kbd_dev_addr, HID_ACTIVE_POLL_INTERVAL_MS);
}

static bool hid_keyboard_human_state_equal(uint8_t const *a,
                                            uint8_t const *b)
{
    return a[0] == b[0] && memcmp(&a[2], &b[2], KBD_REPORT_LEN - 2u) == 0;
}

static void hid_poll_policy_task(void)
{
    uint32_t const now = board_millis();
    if (hid_poll_fast_grace_active &&
        (uint32_t)(now - (hid_poll_fast_grace_until_ms - 250u)) >= 250u) {
        hid_poll_fast_grace_active = false;
    }
    if (!kbd_is_mounted || hid_poll_idle || hid_keyboard_held ||
        hid_consumer_held ||
        hid_poll_fast_grace_active ||
        (uint32_t)(now - hid_last_real_activity_ms) <
            HID_INPUT_IDLE_TIMEOUT_MS) {
        return;
    }

    if (pio_usb_host_device_set_interrupt_poll_interval(
            PIO_USB_ROOT_INDEX, kbd_dev_addr, HID_IDLE_POLL_INTERVAL_MS) != 0) {
        hid_poll_idle = true;
    }
}

static void hid_receive_arm_or_defer(uint8_t dev_addr, uint8_t instance)
{
    if (instance >= CFG_TUH_HID) return;

    if (dev_addr == kbd_dev_addr && instance == kbd_instance &&
        (keyboard_halt_recovery_pending || keyboard_halt_recovery_in_progress)) {
        return;
    }

    /* A completed interrupt-IN transfer can briefly remain busy inside the
     * host stack. Losing this one re-arm permanently stops all keyboard input,
     * so remember the failure and retry from the main loop without blocking. */
    hid_receive_rearm_pending[instance] =
        !tuh_hid_receive_report(dev_addr, instance);
}

static void hid_receive_rearm_task(void)
{
    static uint32_t last_rearm_check_ms = 0;
    uint32_t const now = board_millis();
    if ((uint32_t)(now - last_rearm_check_ms) < 2u) return;
    last_rearm_check_ms = now;

    for (uint8_t instance = 0; instance < CFG_TUH_HID; ++instance) {
        if (!hid_receive_rearm_pending[instance]) continue;

        struct hid_instance_state const *state = &hid_instances[instance];
        if (state->dev_addr == 0) {
            hid_receive_rearm_pending[instance] = false;
            continue;
        }

        if (state->dev_addr == kbd_dev_addr && instance == kbd_instance &&
            (keyboard_halt_recovery_pending || keyboard_halt_recovery_in_progress)) {
            continue;
        }

        if (tuh_hid_receive_report(state->dev_addr, instance)) {
            hid_receive_rearm_pending[instance] = false;
        }
    }
}

static void keyboard_halt_recovery_complete(tuh_xfer_t *xfer)
{
    keyboard_halt_recovery_in_progress = false;

    if (!kbd_is_mounted || xfer->daddr != kbd_dev_addr ||
        xfer->result != XFER_RESULT_SUCCESS) {
        keyboard_recovery_after_ms = board_millis() + 20u;
        return;
    }

    /* CLEAR_FEATURE(ENDPOINT_HALT) resets the device toggle to DATA0. Keep
     * the PIO scheduler in the same state before the first new IN poll. */
    pio_usb_host_endpoint_reset_toggle(PIO_USB_ROOT_INDEX, kbd_dev_addr,
                                       SONIX_KEYBOARD_EP_IN);
    keyboard_consecutive_failed_count = 0;
    keyboard_halt_recovery_pending = false;
    keyboard_last_report_ms = board_millis();
    hid_receive_arm_or_defer(kbd_dev_addr, kbd_instance);
}

static void keyboard_halt_recovery_task(void)
{
    if (!kbd_is_mounted || !keyboard_halt_recovery_pending ||
        keyboard_halt_recovery_in_progress ||
        (int32_t)(board_millis() - keyboard_recovery_after_ms) < 0) {
        return;
    }

    static tusb_control_request_t const clear_halt_request = {
        .bmRequestType_bit = {
            .recipient = TUSB_REQ_RCPT_ENDPOINT,
            .type = TUSB_REQ_TYPE_STANDARD,
            .direction = TUSB_DIR_OUT,
        },
        .bRequest = TUSB_REQ_CLEAR_FEATURE,
        .wValue = tu_htole16(TUSB_REQ_FEATURE_EDPT_HALT),
        .wIndex = tu_htole16(SONIX_KEYBOARD_EP_IN),
        .wLength = 0,
    };
    tuh_xfer_t const xfer = {
        .daddr = kbd_dev_addr,
        .ep_addr = 0,
        .setup = &clear_halt_request,
        .complete_cb = keyboard_halt_recovery_complete,
    };

    if (tuh_control_xfer((tuh_xfer_t *)&xfer)) {
        keyboard_halt_recovery_in_progress = true;
    } else {
        /* An unrelated control transfer is active. Retry shortly without
         * touching any interrupt endpoint or delaying input. */
        keyboard_recovery_after_ms = board_millis() + 2u;
    }
}

static void keyboard_hid_stall_recovery_task(void)
{
    if (!kbd_is_mounted || keyboard_halt_recovery_pending) return;

    uint32_t const now = board_millis();
    if ((int32_t)(now - keyboard_recovery_after_ms) < 0 ||
        (uint32_t)(now - keyboard_last_report_ms) <
            KEYBOARD_HID_STALL_RECOVERY_MS) {
        return;
    }

    /* An endpoint made ready by an error completion has no callback to re-arm
     * it. Repair that case even if the last keyboard state was released. */
    if (tuh_hid_receive_ready(kbd_dev_addr, kbd_instance)) {
        hid_receive_arm_or_defer(kbd_dev_addr, kbd_instance);
    }
    keyboard_last_report_ms = now;
}

/* Hardware SE0 Watchdog kept inert to avoid false resets */
#if 0
static void keyboard_se0_bus_reset(void)
{
    printf("\n*** [WATCHDOG] Sonix controller wedged! Executing 50ms SE0 bus reset... ***\n");

    root_port_t *root = PIO_USB_ROOT_PORT(0);
    /* Signal disconnect to TinyUSB so all pending transfers fail and device unmounts cleanly */
    root->connected = false;
    root->suspended = true;
    root->ints |= PIO_USB_INTS_DISCONNECT_BITS;

    for (int ep_idx = 0; ep_idx < PIO_USB_EP_POOL_CNT; ep_idx++) {
        endpoint_t *ep = PIO_USB_ENDPOINT(ep_idx);
        if (ep->root_idx == 0 && ep->size && ep->has_transfer) {
            pio_usb_ll_transfer_complete(ep, PIO_USB_INTS_ENDPOINT_ERROR_BITS);
        }
    }

    pio_usb_host_port_reset_start(0);
    watchdog_update();
    sleep_ms(50);
    watchdog_update();
    pio_usb_host_port_reset_end(0);

    kbd_dev_addr = 0;
    kbd_is_mounted = false;
    hid_keyboard_held = false;
    keyboard_halt_recovery_pending = false;
    keyboard_halt_recovery_in_progress = false;
    keyboard_consecutive_failed_count = 0;
    keyboard_last_report_ms = board_millis();
}
#endif

static void keyboard_watchdog_task(void)
{
    /* Kept inert so it doesn't falsely reset anything */
}

void tuh_mount_cb(uint8_t dev_addr)
{
    printf("\n*** [USB] DEVICE MOUNTED: addr=%u ***\n", dev_addr);
    (void)usb_host_event_push(USB_HOST_EVENT_DEVICE_MOUNT, dev_addr, 0, NULL);
}

void tuh_umount_cb(uint8_t dev_addr)
{
    printf("\n*** [USB] DEVICE UNMOUNTED: addr=%u ***\n", dev_addr);
    (void)usb_host_event_push(USB_HOST_EVENT_DEVICE_UMOUNT, dev_addr, 0, NULL);
    if (dev_addr == kbd_dev_addr) {
        kbd_dev_addr = 0;
        kbd_is_mounted = false;
    }
}

static tuh_hid_report_info_t const *hid_report_info_for_input(
    struct hid_instance_state const *state,
    uint8_t const **report, uint16_t *len)
{
    if (state->report_count == 0) return NULL;
    if (state->report_count == 1 && state->reports[0].report_id == 0) {
        return &state->reports[0];
    }
    if (*len == 0) return NULL;

    uint8_t const report_id = (*report)[0];
    ++(*report);
    --(*len);
    for (uint8_t i = 0; i < state->report_count; ++i) {
        if (state->reports[i].report_id == report_id) return &state->reports[i];
    }
    return NULL;
}

void tuh_hid_mount_cb(uint8_t dev_addr, uint8_t instance,
                      uint8_t const *desc_report, uint16_t desc_len)
{
    uint8_t const itf_protocol = tuh_hid_interface_protocol(dev_addr, instance);
    printf("\n[HID] MOUNTED dev=%u inst=%u protocol=%s\n", dev_addr, instance,
           itf_protocol == HID_ITF_PROTOCOL_KEYBOARD ? "KEYBOARD" :
           itf_protocol == HID_ITF_PROTOCOL_MOUSE    ? "MOUSE"    : "NONE");
    struct hid_instance_state *state = instance < CFG_TUH_HID ?
        &hid_instances[instance] : NULL;
    if (state != NULL) {
        memset(state, 0, sizeof(*state));
        hid_activity_valid[instance] = false;
        hid_last_keyboard_valid[instance] = false;
        hid_last_consumer_valid[instance] = false;
        hid_last_delivered_keyboard_valid[instance] = false;
        hid_last_delivered_consumer_valid[instance] = false;
        state->dev_addr = dev_addr;
        if (desc_report != NULL && desc_len != 0) {
            state->report_count = tuh_hid_parse_report_descriptor(
                state->reports, MAX_HID_REPORTS, desc_report, desc_len);
            parse_consumer_fields(state, desc_report, desc_len);
            parse_keyboard_input_layout(state, desc_report, desc_len);
            parse_keyboard_led_output(state, desc_report, desc_len);
        }
        printf("[HID] reports=%u consumer_fields=%u led_output=%u\n",
               state->report_count, state->consumer_field_count,
               state->has_led_output ? 1u : 0u);
#if CONSUMER_DEBUG || HID_DIAGNOSTIC_LOG
        printf("[HID] descriptor len=%u:", desc_len);
        for (uint16_t i = 0; i < desc_len; ++i) {
            if ((i % 16u) == 0) printf("\n[HID DESC %03u]", i);
            printf(" %02x", desc_report[i]);
        }
        printf("\n");
        for (uint8_t i = 0; i < state->report_count; ++i) {
            printf("[HID] report[%u] id=%u page=0x%04x usage=0x%02x\n",
                   i, state->reports[i].report_id,
                   state->reports[i].usage_page, state->reports[i].usage);
        }
#endif
    }

    if (itf_protocol == HID_ITF_PROTOCOL_KEYBOARD) {
        kbd_dev_addr = dev_addr;
        kbd_instance = instance;
        kbd_is_mounted = true;
#if IDLE_DORMANT_ENABLE
        idle_dormant_unsupported = false;
        idle_dormant_failures = 0;
#endif
        keyboard_input_report_id = 0;
        keyboard_led_output_report_id = 0;
        keyboard_led_output_report_len = 1;
        keyboard_led_output_bit_offsets[0] = 0;
        keyboard_led_output_bit_offsets[1] = 1;
        keyboard_led_output_bit_offsets[2] = 2;
        /* Proven baseline: interface is configured as HID_PROTOCOL_BOOT prior to
         * tuh_init(). Sonix manages its own matrix LEDs autonomously, keeping EP0 quiet
         * and streaming input at pure 1000 Hz. */
        keyboard_uses_report_protocol = false;
        keyboard_last_report_ms = board_millis();
        keyboard_recovery_after_ms = keyboard_last_report_ms;
        keyboard_halt_recovery_pending = false;
        keyboard_halt_recovery_in_progress = false;
        keyboard_consecutive_failed_count = 0;
        hid_last_real_activity_ms = board_millis();
        hid_poll_idle = false;
        hid_keyboard_held = false;
        hid_last_delivered_keyboard_global_valid = false;
        hid_last_keyboard_global_valid = false;
        hid_consumer_held = false;
        hid_poll_fast_grace_until_ms = 0;
        hid_poll_fast_grace_active = false;
        keyboard_led_transfer_active = false;
        keyboard_target_led_state = HID_LED_NUM_LOCK;
        keyboard_rendered_led_state = 0xFF;
        keyboard_led_update_pending = false;
        if (state != NULL && keyboard_uses_report_protocol) {
            for (uint8_t i = 0; i < state->report_count; ++i) {
                if (state->reports[i].usage_page == HID_USAGE_PAGE_DESKTOP &&
                    state->reports[i].usage == HID_USAGE_DESKTOP_KEYBOARD) {
                    keyboard_input_report_id = state->reports[i].report_id;
                    break;
                }
            }
            if (state->has_led_output) {
                keyboard_led_output_report_id = state->led_output_report_id;
                keyboard_led_output_report_len = state->led_output_report_len;
                memcpy(keyboard_led_output_bit_offsets,
                       state->led_output_bit_offsets,
                       sizeof(keyboard_led_output_bit_offsets));
            } else {
                /* BOOT protocol LED output is a one-byte, unnumbered report.
                 * An input Report ID is never a valid substitute for the
                 * output report ID when the descriptor has no LED Output. */
                keyboard_led_output_report_id = 0;
                keyboard_led_output_report_len = 1;
            }
        } else if (!keyboard_uses_report_protocol) {
            /* BOOT protocol has the fixed 8-byte keyboard report and a
             * one-byte unnumbered LED output report. Never inherit IDs or
             * offsets parsed from the alternate REPORT descriptor. */
            keyboard_input_report_id = 0;
            keyboard_led_output_report_id = 0;
            keyboard_led_output_report_len = 1;
            keyboard_led_output_bit_offsets[0] = 0;
            keyboard_led_output_bit_offsets[1] = 1;
            keyboard_led_output_bit_offsets[2] = 2;
        }
        /* The default REPORT protocol is selected before tuh_init(). Starting
         * another control transfer from this mount callback would interrupt
         * TinyUSB while it is still configuring the remaining HID interfaces. */
    }
    if (itf_protocol == HID_ITF_PROTOCOL_KEYBOARD) {
        (void)usb_host_event_push(USB_HOST_EVENT_KEYBOARD_MOUNT,
                                  dev_addr, instance, NULL);
    }
    hid_receive_arm_or_defer(dev_addr, instance);
}

void tuh_hid_umount_cb(uint8_t dev_addr, uint8_t instance)
{
    printf("[HID] UNMOUNTED dev=%u inst=%u\n", dev_addr, instance);
    if (dev_addr == kbd_dev_addr && instance == kbd_instance) {
        (void)usb_host_event_push(USB_HOST_EVENT_KEYBOARD_UMOUNT,
                                  dev_addr, instance, NULL);
        kbd_dev_addr = 0;
        kbd_is_mounted = false;
        keyboard_target_led_state = HID_LED_NUM_LOCK;
        keyboard_rendered_led_state = 0xFF;
        keyboard_led_transfer_active = false;
        keyboard_led_update_pending = false;
        keyboard_last_report_ms = 0;
        keyboard_recovery_after_ms = 0;
        keyboard_halt_recovery_pending = false;
        keyboard_halt_recovery_in_progress = false;
        keyboard_consecutive_failed_count = 0;
    }
    if (instance < CFG_TUH_HID) {
        hid_receive_rearm_pending[instance] = false;
        memset(&hid_instances[instance], 0, sizeof(hid_instances[instance]));
        hid_activity_valid[instance] = false;
        hid_last_keyboard_valid[instance] = false;
        hid_last_consumer_valid[instance] = false;
        hid_last_delivered_keyboard_valid[instance] = false;
        hid_last_delivered_consumer_valid[instance] = false;
        if (instance == kbd_instance) {
            hid_keyboard_held = false;
        }
        hid_consumer_held_by_instance[instance] = false;
        hid_consumer_held = false;
        for (uint8_t i = 0; i < CFG_TUH_HID; ++i) {
            if (hid_consumer_held_by_instance[i]) {
                hid_consumer_held = true;
                break;
            }
        }
    }
}

void tuh_hid_set_report_complete_cb(uint8_t dev_addr, uint8_t instance,
                                    uint8_t report_id, uint8_t report_type,
                                    uint16_t len)
{
    if (dev_addr != kbd_dev_addr || instance != kbd_instance ||
        report_id != keyboard_led_output_report_id ||
        report_type != HID_REPORT_TYPE_OUTPUT) {
        return;
    }

    keyboard_led_transfer_active = false;
#if HID_DIAGNOSTIC_LOG
    printf("[LED CB %lu] dev=%u inst=%u id=%u result_len=%u expected_len=%u state=%02x\n",
           (unsigned long)board_millis(), dev_addr, instance, report_id, len,
           keyboard_led_output_report_len, keyboard_led_tx_state);
#endif
    if (len == keyboard_led_output_report_len) {
        keyboard_rendered_led_state = keyboard_led_tx_state;
        keyboard_led_update_pending = false;
    } else {
        /* A zero length is TinyUSB's failure indication. Do not claim that
         * the LED was rendered; the target remains pending for retry. */
        keyboard_led_update_pending = true;
    }
    keyboard_last_report_ms = board_millis();

    /* Cleanly re-arm keyboard interrupt-IN report after control transfer completion.
     * USB 2.0 Spec §8.6: EP 0x81 data toggles are preserved without resetting. */
    hid_receive_arm_or_defer(dev_addr, instance);
}

void tuh_hid_report_received_cb(uint8_t dev_addr, uint8_t instance,
                                 uint8_t const *report, uint16_t len)
{
    total_hid_reports_received++;

    bool const hid_changed = hid_report_changed(instance, report, len);
    (void)hid_changed;

#if CONSUMER_DEBUG || HID_DIAGNOSTIC_LOG
    static uint8_t previous_raw[CFG_TUH_HID][64];
    static uint16_t previous_raw_len[CFG_TUH_HID];
    static uint32_t raw_last_log_ms;
    bool const raw_changed = instance >= CFG_TUH_HID || len > 64 ||
        previous_raw_len[instance] != len ||
        memcmp(previous_raw[instance], report, len) != 0;
    bool const raw_log_due = (uint32_t)(board_millis() - raw_last_log_ms) >= 20u;
    if (raw_changed && raw_log_due) {
        printf("[HID RAW] dev=%u inst=%u len=%u:", dev_addr, instance, len);
        uint16_t const log_len = len > 64u ? 64u : len;
        for (uint16_t i = 0; i < log_len; ++i) printf(" %02x", report[i]);
        printf("\n");
        raw_last_log_ms = board_millis();
    }
    if (raw_changed) {
        if (instance < CFG_TUH_HID && len <= 64) {
            memcpy(previous_raw[instance], report, len);
            previous_raw_len[instance] = len;
        }
    }
#endif

    struct hid_instance_state const *state =
        instance < CFG_TUH_HID && hid_instances[instance].dev_addr == dev_addr ?
        &hid_instances[instance] : NULL;
    uint8_t const *payload = report;
    uint16_t payload_len = len;
    tuh_hid_report_info_t const *info = state != NULL ?
        hid_report_info_for_input(state, &payload, &payload_len) : NULL;
    bool const consumer_report = info != NULL &&
        info->usage_page == HID_USAGE_PAGE_CONSUMER_CONTROL &&
        info->usage == HID_USAGE_CONSUMER_CONTROL;
    bool const keyboard_report = (info != NULL &&
        info->usage_page == HID_USAGE_PAGE_DESKTOP &&
        info->usage == HID_USAGE_DESKTOP_KEYBOARD) ||
        (info != NULL && info->report_id == 0 &&
         tuh_hid_interface_protocol(dev_addr, instance) == HID_ITF_PROTOCOL_KEYBOARD);

    /* Hardware validated 2026-10-08 on Sonix FS300: the keyboard stream
     * moves from BOOT EP81 to application EP83 Report ID 1 while the shared
     * Consumer stream remains Report ID 3. Classify usage per descriptor
     * report across every HID instance; never restore an instance==kbd_instance
     * filter or infer a bitmap from len. The global release deduplication below
     * is part of source handoff between the BOOT and application streams. */
    if (dev_addr == kbd_dev_addr && keyboard_report) {
        bool const keyboard_xfer_failed = len == 0;
        if (keyboard_xfer_failed) {
            hid_poll_force_fast();
            keyboard_consecutive_failed_count++;
            if (keyboard_consecutive_failed_count >= 3 &&
                !keyboard_halt_recovery_in_progress &&
                !keyboard_halt_recovery_pending) {
                keyboard_halt_recovery_pending = true;
                keyboard_recovery_after_ms = board_millis();
            }
        } else {
            keyboard_consecutive_failed_count = 0;
            keyboard_last_report_ms = board_millis();
            uint8_t normalized[KBD_REPORT_LEN];
            if (keyboard_decode_report(state, info, payload, payload_len, normalized)) {
                bool const changed = !hid_last_keyboard_global_valid ||
                    !hid_keyboard_human_state_equal(
                        hid_last_keyboard_global, normalized);
                hid_last_keyboard_valid[instance] = true;
                memcpy(hid_last_keyboard_report[instance], normalized,
                       KBD_REPORT_LEN);
                hid_last_keyboard_global_valid = true;
                memcpy(hid_last_keyboard_global, normalized, KBD_REPORT_LEN);
                hid_keyboard_held = false;
                if (normalized[0] != 0) hid_keyboard_held = true;
                for (uint8_t i = 2; i < KBD_REPORT_LEN; ++i) {
                    if (normalized[i] != 0) {
                        hid_keyboard_held = true;
                        break;
                    }
                }
                if (changed) hid_poll_note_real_activity();

                bool released = true;
                if (normalized[0] != 0) released = false;
                for (uint8_t i = 2; i < KBD_REPORT_LEN; ++i) {
                    if (normalized[i] != 0) {
                        released = false;
                        break;
                    }
                }
                bool const duplicate_release = released &&
                    hid_last_delivered_keyboard_global_valid &&
                    memcmp(hid_last_delivered_keyboard_global, normalized,
                           KBD_REPORT_LEN) == 0;
                if (!duplicate_release) {
                    if (usb_host_event_push(USB_HOST_EVENT_KEYBOARD_REPORT,
                                            dev_addr, instance, normalized)) {
                        memcpy(hid_last_delivered_keyboard_global, normalized,
                               KBD_REPORT_LEN);
                        hid_last_delivered_keyboard_global_valid = true;
                        memcpy(hid_last_delivered_keyboard[instance],
                               normalized, KBD_REPORT_LEN);
                        hid_last_delivered_keyboard_valid[instance] = true;
                    }
                }
            }
#if HOT_PATH_DEBUG
            if (len >= KBD_REPORT_LEN) {
                printf("[HID RX #%lu] len=%u mod=%02x keys=%02x %02x %02x %02x %02x %02x\n",
                        (unsigned long)total_hid_reports_received, len,
                        normalized[0], normalized[2], normalized[3],
                        normalized[4], normalized[5], normalized[6], normalized[7]);
            }
#endif
        }
#if HID_DIAGNOSTIC_LOG
        if (hid_changed &&
            (uint32_t)(keyboard_last_report_ms - keyboard_last_diagnostic_ms) >= 20u) {
            uint8_t const b0 = len > 0 ? report[0] : 0;
            uint8_t const b1 = len > 1 ? report[1] : 0;
            uint8_t const b2 = len > 2 ? report[2] : 0;
            uint8_t const b3 = len > 3 ? report[3] : 0;
            uint8_t const b4 = len > 4 ? report[4] : 0;
            uint8_t const b5 = len > 5 ? report[5] : 0;
            uint8_t const b6 = len > 6 ? report[6] : 0;
            uint8_t const b7 = len > 7 ? report[7] : 0;
            printf("[KBD RX] len=%u raw=%02x %02x %02x %02x %02x %02x %02x %02x q=%u retry=%u\n",
                   len, b0, b1, b2, b3, b4, b5, b6, b7,
                   spi_input_queue_count, spi_retry_pending ? 1u : 0u);
            keyboard_last_diagnostic_ms = keyboard_last_report_ms;
        }
#endif
    }

    if (consumer_report && state != NULL) {
        uint16_t const usage = decode_consumer_usage(state, report, len);
        bool const changed = !hid_last_consumer_valid[instance] ||
            hid_last_consumer_usage[instance] != usage;
        hid_last_consumer_valid[instance] = true;
        hid_last_consumer_usage[instance] = usage;
        hid_consumer_held_by_instance[instance] = usage != 0;
        hid_consumer_held = false;
        for (uint8_t i = 0; i < CFG_TUH_HID; ++i) {
            if (hid_consumer_held_by_instance[i]) {
                hid_consumer_held = true;
                break;
            }
        }
        if (changed) hid_poll_note_real_activity();
        uint8_t consumer[KBD_REPORT_LEN] = {
            (uint8_t)usage, (uint8_t)(usage >> 8), 0, 0, 0, 0, 0, 0
        };
        bool const duplicate_release = usage == 0 &&
            hid_last_delivered_consumer_valid[instance] &&
            hid_last_delivered_consumer[instance] == 0;
        if (!duplicate_release &&
            usb_host_event_push(USB_HOST_EVENT_CONSUMER_REPORT,
                                dev_addr, instance, consumer)) {
            hid_last_delivered_consumer[instance] = usage;
            hid_last_delivered_consumer_valid[instance] = true;
        }
    }

    /* Re-arm every completed transfer, including zero-length failures. A
     * transient busy result is retried by the host-core task; no control
     * transfer or delay is allowed to interrupt the 1 kHz input path. */
    hid_receive_arm_or_defer(dev_addr, instance);
}

/* Core 1 consumes complete reports in arrival order. The only work on Core 0
 * in the PIO-USB callback is descriptor decoding, copying eight bytes and
 * immediately arming the next IN transfer. */
static void usb_host_event_task(void)
{
    struct usb_host_event event;

    while (usb_host_event_pop(&event)) {
        switch (event.type) {
        case USB_HOST_EVENT_DEVICE_MOUNT:
            radio_note_activity();
            blink_interval_ms = BLINK_MOUNTED;
            pending_descriptor_dev_addr = event.dev_addr;
            descriptor_dump_after_ms = board_millis() + 250u;
            break;

        case USB_HOST_EVENT_DEVICE_UMOUNT:
            radio_note_activity();
            blink_interval_ms = BLINK_NOT_MOUNTED;
            break;

        case USB_HOST_EVENT_KEYBOARD_MOUNT:
            radio_note_activity();
            remote_keyboard_led_valid = false;
            previous_consumer_usage = 0;
            previous_consumer_valid = false;
            keyboard_led_reset();
            break;

        case USB_HOST_EVENT_KEYBOARD_UMOUNT: {
            uint8_t const released[KBD_REPORT_LEN] = { 0 };
            radio_note_activity();
            (void)spi_send_keyboard_transition(released);
            forward_consumer_usage(0);
            null_movement_reset();
            keyboard_led_update_pending = false;
            remote_keyboard_led_valid = false;
            break;
        }

        case USB_HOST_EVENT_KEYBOARD_REPORT:
            forward_keyboard_report(event.data);
            break;

        case USB_HOST_EVENT_CONSUMER_REPORT:
            forward_consumer_usage((uint16_t)(event.data[0] |
                                              (event.data[1] << 8)));
            break;

        default:
            break;
        }
    }
}

/* Core 1 spins while work is pending; otherwise it naps with WFE so the clock
 * tree gates the CPU. Core 0 raises SEV on every queued USB event (see
 * usb_host_event_push), so input latency is unaffected. In RADIO_SYSTEM_OFF,
 * a 10 ms sleep bounds wake-up cadence while slashing core1 idling wakeups
 * by 10x; watchdog is 2000 ms, so 10 ms is completely safe. The 1 ms cap bounds
 * battery/LED/power-state cadence, and a pending SPI MISO retry schedules an
 * exact timer wake so its 100 us retry guard is never overslept. */
static void worker_core1_idle_wait(void)
{
#if WIRELESS_KEYBOARD_OTA_SUPPORT
    if (dfu_session_active) return;
#endif
    if (!usb_host_event_ring_is_empty() ||
        spi_input_queue_count != 0 || radio_wake_queue_count != 0 ||
        battery_spi_pending || consumer_retry_pending ||
        radio_wake_requested) {
        return;
    }

    if (spi_retry_pending) {
        sleep_until(from_us_since_boot(spi_retry_after_us));
        return;
    }

    if (radio_power_state == RADIO_SYSTEM_OFF) {
        sleep_until(make_timeout_time_ms(10));
        return;
    }

    sleep_until(make_timeout_time_ms(1));
}

static void worker_core1_main(void)
{
    /* Core 1 owns every operation downstream of USB capture: ordered event
     * consumption, SPI transmission, ADC/charging state and RGB handling.
     * It never calls TinyUSB/PIO-USB APIs. */
    while (true) {
        watchdog_update();
        usb_host_event_task();
        consumer_task();
        spi_service_task();
        radio_power_task();
        battery_task();
#if SPI_LINK_TEST_MODE
        spi_link_test_task();
#endif
        spi_ack_poll_task();
#if WIRELESS_KEYBOARD_OTA_SUPPORT
        dfu_timeout_task();
        dfu_apply_task();
        dfu_boot_report_task();
#endif
        status_task();
        worker_core1_idle_wait();
    }
}

/*--------------------------------------------------------------------+
 *  Onboard status LED task (WeAct GP25 blue LED disabled for power savings)
 *--------------------------------------------------------------------*/
static void led_blinking_task(void)
{
    /* Kept off permanently to eliminate glare and save power */
}

#if HOST_OFF_DORMANT_ENABLE
/* Core 0 only. Core 1 has already sent HOST_SLEEP to the nRF52840. The only
 * wake source is a rising edge on MISO (GP16), raised by the Transmitter when
 * the Receiver reports HOST_ON; a power cycle still works as before. */
static void __attribute__((noreturn)) host_enter_dormant(void)
{
    /* No more SOF: the Sonix keyboard enters USB suspend after 3 ms idle. */
    pio_usb_host_stop();
    multicore_reset_core1();
    hw_clear_bits(&watchdog_hw->ctrl, WATCHDOG_CTRL_ENABLE_BITS);

#if IDLE_DORMANT_ENABLE
    if (idle_dormant_active) {
        /* Core 1 already showed the blue radio-sleep cue. */
        led_off();
    } else
#endif
    {
        /* Two short magenta pulses: "dormant", not "battery dead". */
        for (int i = 0; i < 2; ++i) {
            led_apply((struct rgb_color) { 160, 0, 160 });
            busy_wait_ms(150);
            led_off();
            busy_wait_ms(150);
        }
    }
    led_pwm_enable(false);

    uint const led_pins[] = { PIN_LED_R, PIN_LED_G, PIN_LED_B };
    for (size_t i = 0; i < count_of(led_pins); ++i) {
        gpio_init(led_pins[i]);
        gpio_set_dir(led_pins[i], GPIO_OUT);
        gpio_put(led_pins[i], LED_COMMON_ANODE ? 1 : 0);
    }

    /* CSN LOW is the nRF52840 System OFF wake source: hold it HIGH. */
    gpio_put(PIN_SPI_CSN, 1);

    /* Release D+/D- from PIO with host-side pull-downs: idle J state. */
    busy_wait_ms(5);
    for (uint pin = USB_HOST_DP_PIN; pin <= USB_HOST_DP_PIN + 1u; ++pin) {
        gpio_init(pin);
        gpio_set_dir(pin, GPIO_IN);
        gpio_pull_down(pin);
    }
    adc_run(false);

    /* MISO idles low (Transmitter drives it low in host-sleep, or it is
     * hi-Z with this pull-down). Clear any edge latched by SPI traffic. */
    gpio_init(PIN_SPI_MISO);
    gpio_set_dir(PIN_SPI_MISO, GPIO_IN);
    gpio_pull_down(PIN_SPI_MISO);
    busy_wait_ms(2);

    bool wake_armed = false;
#if IDLE_DORMANT_ENABLE
    uint usb_wake_pin = USB_HOST_DP_PIN;
    if (idle_dormant_active) {
        /* The suspended keyboard holds idle J: one data line high through
         * its 1.5 k pull-up, the other low through the weak RP2040 pull-down
         * only. Remote wakeup drives K, which pulls the high line low. Arm
         * that line alone; MISO floats while the nRF52840 is in System OFF
         * and stays unarmed for the same reason. */
        busy_wait_ms(IDLE_DORMANT_BUS_SETTLE_MS);
        bool const dp_high = gpio_get(USB_HOST_DP_PIN);
        bool const dm_high = gpio_get(USB_HOST_DP_PIN + 1u);

        if (dp_high != dm_high) {
            usb_wake_pin = dp_high ? USB_HOST_DP_PIN : USB_HOST_DP_PIN + 1u;
            gpio_acknowledge_irq(usb_wake_pin,
                                 GPIO_IRQ_EDGE_RISE | GPIO_IRQ_EDGE_FALL);
            gpio_set_dormant_irq_enabled(usb_wake_pin, GPIO_IRQ_EDGE_FALL,
                                         true);
            wake_armed = true;
        }
        /* No idle J (keyboard gone meanwhile): nothing could end DORMANT,
         * so skip it and reboot straight away. */
    } else
#endif
    {
        gpio_acknowledge_irq(PIN_SPI_MISO, GPIO_IRQ_EDGE_RISE);
        gpio_set_dormant_irq_enabled(PIN_SPI_MISO, GPIO_IRQ_EDGE_RISE, true);
        wake_armed = true;
    }

    (void)save_and_disable_interrupts();

    if (wake_armed) {
        /* clk_ref already runs from XOSC: move clk_sys off the PLL, stop the
         * rest, power the PLLs and ROSC down, then stop XOSC itself. */
        clock_configure(clk_sys, CLOCKS_CLK_SYS_CTRL_SRC_VALUE_CLK_REF, 0,
                        12u * MHZ, 12u * MHZ);
        clock_stop(clk_peri);
        clock_stop(clk_usb);
        clock_stop(clk_adc);
        clock_stop(clk_rtc);
        pll_deinit(pll_sys);
        pll_deinit(pll_usb);
        hw_write_masked(&rosc_hw->ctrl,
                        ROSC_CTRL_ENABLE_VALUE_DISABLE << ROSC_CTRL_ENABLE_LSB,
                        ROSC_CTRL_ENABLE_BITS);
        xosc_dormant();
    }

#if IDLE_DORMANT_ENABLE
    if (idle_dormant_active) {
        if (wake_armed) {
            gpio_set_dormant_irq_enabled(usb_wake_pin, GPIO_IRQ_EDGE_FALL,
                                         false);
        }
        /* The nRF52840 is in System OFF: wake it now so it has booted
         * before the rebooted firmware sends its first frame. */
        gpio_put(PIN_SPI_CSN, 0);
        busy_wait_us(100);
        gpio_put(PIN_SPI_CSN, 1);
    }
#endif

    /* Woken by the PC or by a key. XOSC is running again; ROSC must be back
     * before the reset because clk_ref restarts from it. A full watchdog
     * reboot gives clean clocks, PIO-USB enumeration and a new link session. */
    gpio_set_dormant_irq_enabled(PIN_SPI_MISO, GPIO_IRQ_EDGE_RISE, false);
    gpio_acknowledge_irq(PIN_SPI_MISO, GPIO_IRQ_EDGE_RISE);
    hw_write_masked(&rosc_hw->ctrl,
                    ROSC_CTRL_ENABLE_VALUE_ENABLE << ROSC_CTRL_ENABLE_LSB,
                    ROSC_CTRL_ENABLE_BITS);
    while ((rosc_hw->status & ROSC_STATUS_STABLE_BITS) == 0u) {
        tight_loop_contents();
    }
    watchdog_reboot(0, 0, 0);

    for (;;) {
        __wfi();
    }
}
#endif

#if IDLE_DORMANT_ENABLE
static volatile uint8_t idle_control_result;

static void idle_control_done_cb(tuh_xfer_t *xfer)
{
    idle_control_result = (uint8_t)xfer->result;
}

/* TinyUSB's own blocking transfers have no timeout; a keyboard that stops
 * answering must not freeze core 0, so wait with a deadline instead. */
static bool idle_control_wait(void)
{
    absolute_time_t const deadline =
        make_timeout_time_ms(IDLE_DORMANT_CONTROL_TIMEOUT_MS);

    while (idle_control_result == XFER_RESULT_INVALID) {
        if (time_reached(deadline)) return false;
        tuh_task();
    }
    return idle_control_result == XFER_RESULT_SUCCESS;
}

/* Core 0 main-loop context (never inside a TinyUSB callback), SOF still
 * running. Returns only when the sleep was called off. */
static void idle_dormant_enter(void)
{
    static uint8_t config_header[16] TU_ATTR_ALIGNED(4);
    bool wake_capable = false;
    /* A clear "no" from the keyboard is final; a busy control pipe or a
     * timeout only costs one of a few attempts. */
    bool refused = !(kbd_is_mounted && kbd_dev_addr != 0);

    if (kbd_is_mounted && kbd_dev_addr != 0) {
        /* Let a pending LED SET_REPORT leave the control pipe first. */
        absolute_time_t const deadline =
            make_timeout_time_ms(IDLE_DORMANT_CONTROL_TIMEOUT_MS);
        while (keyboard_led_transfer_active && !time_reached(deadline)) {
            tuh_task();
        }

        memset(config_header, 0, sizeof(config_header));
        idle_control_result = XFER_RESULT_INVALID;
        if (tuh_descriptor_get_configuration(
                kbd_dev_addr, 0, config_header,
                sizeof(tusb_desc_configuration_t),
                idle_control_done_cb, 0) &&
            idle_control_wait()) {
            tusb_desc_configuration_t const *config =
                (tusb_desc_configuration_t const *)config_header;

            if ((config->bmAttributes &
                 TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP) == 0) {
                refused = true;
            } else {
                tusb_control_request_t const request = {
                    .bmRequestType_bit = {
                        .recipient = TUSB_REQ_RCPT_DEVICE,
                        .type = TUSB_REQ_TYPE_STANDARD,
                        .direction = TUSB_DIR_OUT,
                    },
                    .bRequest = TUSB_REQ_SET_FEATURE,
                    .wValue = TUSB_REQ_FEATURE_REMOTE_WAKEUP,
                    .wIndex = 0,
                    .wLength = 0,
                };
                tuh_xfer_t xfer = {
                    .daddr = kbd_dev_addr,
                    .ep_addr = 0,
                    .setup = &request,
                    .buffer = NULL,
                    .complete_cb = idle_control_done_cb,
                    .user_data = 0,
                };

                idle_control_result = XFER_RESULT_INVALID;
                wake_capable = tuh_control_xfer(&xfer) && idle_control_wait();
                if (idle_control_result == XFER_RESULT_STALLED) {
                    refused = true;
                }
            }
        }
    }

    if (!wake_capable) {
        /* No key could end DORMANT: keep the radio-only sleep instead, for
         * good once the keyboard said no or three attempts failed. */
        if (refused || ++idle_dormant_failures >= 3u) {
            idle_dormant_unsupported = true;
        }
        idle_dormant_requested = false;
        return;
    }
    idle_dormant_failures = 0;

    /* A key that arrived meanwhile wins: core 1 withdrew the request, or the
     * event is still waiting in the ring. */
    if (!idle_dormant_requested || !usb_host_event_ring_is_empty()) {
        idle_dormant_requested = false;
        return;
    }

    idle_dormant_active = true;
    host_enter_dormant();
}
#endif

/*--------------------------------------------------------------------+
 *  MAIN
 *--------------------------------------------------------------------*/
int main(void)
{
    set_sys_clock_khz(RP2040_SYS_CLOCK_KHZ, true);

    board_init();

    /* Force onboard blue LED (GP25) OFF permanently */
    gpio_init(25);
    gpio_set_dir(25, GPIO_OUT);
    gpio_put(25, 0);

    /* Disable physical KEY button (GP23) - no pulls, high impedance */
    gpio_init(23);
    gpio_set_dir(23, GPIO_IN);
    gpio_disable_pulls(23);
#if RUNTIME_LOGGING
    stdio_init_all();
    sleep_ms(100);
    if (watchdog_caused_reboot()) {
        printf("[WATCHDOG] Previous execution reset by watchdog\n");
    }
#endif

    printf("\n\n=== RP2040 USB HID HOST + BATTERY/RGB LED (fully local) -> SPI BRIDGE ===\n");
    printf("[INIT] D+ = GP%d, D- = GP%d\n", USB_HOST_DP_PIN, USB_HOST_DP_PIN + 1);

    spi_master_init();
    led_pwm_init();
    battery_adc_init();
    watchdog_enable(RP2040_WATCHDOG_TIMEOUT_MS, true);

    printf("[INIT] Starting 5-second battery display...\n");
    battery_start_display();

    radio_last_activity_ms = board_millis();
    /* Receiver remains enumerated while RP2040 may reboot independently.
     * Reset its per-session sequence/cache state before any captured input. */
    uint8_t const session_reset[KBD_REPORT_LEN] = {
        LINK_CONTROL_SESSION_RESET, 0, 0, 0, 0, 0, 0, 0
    };
    (void)spi_queue_input(LINK_TYPE_CONTROL, session_reset);
#if USB_HOST_EVENT_OVERFLOW_SELFTEST
    usb_host_event_overflow_selftest();
#endif
    multicore_reset_core1();
    multicore_launch_core1(worker_core1_main);
    printf("[INIT] SPI/battery/RGB worker initialized on core 1\n");

    /* Core 0 is dedicated to PIO-USB/TinyUSB host timing and immediate
     * endpoint re-arm. No SPI, ADC, radio or battery work runs here. */
    pio_usb_configuration_t pio_cfg = PIO_USB_DEFAULT_CONFIG;
    pio_cfg.pin_dp = USB_HOST_DP_PIN;
    tuh_configure(BOARD_TUH_RHPORT, TUH_CFGID_RPI_PIO_USB_CONFIGURATION,
                  &pio_cfg);
    tuh_hid_set_default_protocol(HID_PROTOCOL_BOOT);
    /* TinyUSB performs the normal bus reset during enumeration; do not add a
     * second startup SE0 pulse here. */
    tuh_init(BOARD_TUH_RHPORT);
    printf("[INIT] TinyUSB/PIO-USB host initialized on core 0\n");

    printf("[INIT] Ready. Waiting for keyboard on D+/D-...\n\n");

    while (1) {
#if WIRELESS_KEYBOARD_OTA_SUPPORT
        if (dfu_core0_flash_cmd) {
            dfu_core0_flash_exec();
        }
        /* Core 1 hands the verified slot swap to core 0: this is the only
         * context where multicore_reset_core1() is used in its documented
         * direction before dfu_apply_and_reboot takes the whole chip. */
        if (dfu_apply_requested) {
            dfu_apply_requested = false;
            dfu_apply_and_reboot(dfu_apply_size);
        }
#endif

        watchdog_update();
        tuh_task();
        hid_poll_policy_task();
        hid_receive_rearm_task();
        keyboard_halt_recovery_task();
        keyboard_hid_stall_recovery_task();
        keyboard_led_task();
        keyboard_watchdog_task();
        usb_descriptor_dump_task();
#if HID_DIAGNOSTIC_LOG
        hid_endpoint_diagnostic_task();
#endif
        led_blinking_task();
#if HOST_OFF_DORMANT_ENABLE
        if (host_dormant_ready) {
            host_enter_dormant();
        }
#if IDLE_DORMANT_ENABLE
        if (idle_dormant_requested) {
            idle_dormant_enter();
        }
#endif
#endif
        /* PIO-USB's repeating 1 ms SOF timer, transactions, and Core 1 __sev()
         * wake WFE instantly without waiting for a hardware interrupt. */
        __wfe();
    }
}
