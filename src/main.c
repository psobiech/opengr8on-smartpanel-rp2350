// Grenton SMART_PANEL_FM_4 emulator on the Waveshare RP2350-Touch-LCD-4 (480x480 RGB LCD, GT911
// touch, RS485 on UART1 GPIO8/9 with an auto-direction transceiver, PWM buzzer on GPIO1).
//
// The TFBUS module logic lives in core/panel_core.c (host-tested). This file is the board glue:
//   UART1 RX IRQ -> panel_rx() (replies go out from a timer 800 us after the request: bus turnaround),
//   main loop     -> touch, IMU tap, panel_tick(), display sleep, pixel shift, buzzer, temperature, rendering
//                    of the replica UI; while the display is blank the core sleeps (WFE) between
//                    interrupts (UART RX, GT911 INT, timers), at least every BLANK_WAKE_INTERVAL_US.
//   QMI8658 tap engine -> a knock on the panel wakes the display like a touch (see tap_poll).
//   core1         -> the rows through the OLED dot area, composed per scan line (src/scanout.c).
//   SD card       -> button icons (IconA / IconB), loaded from the main loop (src/icons.c); a firmware
//                    update (0:/smartpanel.bin) installed at boot (src/firmware_update.c).
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsp_gt911.h"
#include "bsp_i2c.h"
#include "bsp_qmi8658.h"
#include "bsp_st7701.h"
#include "firmware_update.h"
#include "hardware/adc.h"
#include "hardware/clocks.h"
#include "hardware/irq.h"
#include "hardware/pwm.h"
#include "hardware/sync.h"
#include "hardware/uart.h"
#include "icons.h"
#include "log.h"
#include "panel_core.h"
#include "pico/stdlib.h"
#include "pico/unique_id.h"
#include "pio_rgb.h"

#include "scanout.h"
#include "ui.h"

#define LCD_W 480
#define LCD_H 480

#define RS485_UART    uart1
#define RS485_IRQ     UART1_IRQ
#define RS485_TX_PIN  8
#define RS485_RX_PIN  9
#define RS485_BAUD    115200

#define BUZZER_PIN    1
#define TOUCH_STALE_US   150000 // no GT911 report for this long while "touched" = released
#define TOUCH_RELEASE_US 40000  // release debounce
// GT911 sensitivity (CMake options PANEL_TOUCH_LEVEL / PANEL_TOUCH_LEAVE_LEVEL, lower = more
// sensitive; written to the GT911, which keeps it). The board shipped with 80 / 60: light fingertip
// taps were missed (no GT911 touch report).
#ifndef PANEL_TOUCH_LEVEL
#define PANEL_TOUCH_LEVEL 60
#endif
#ifndef PANEL_TOUCH_LEAVE_LEVEL
#define PANEL_TOUCH_LEAVE_LEVEL 40
#endif
// Palm (CMake options PANEL_PALM_SIZE / PANEL_PALM_CONTACTS, see touch_poll): a contact at least
// this large (the GT911's size units), or this many contacts at once (0: never).
#ifndef PANEL_PALM_SIZE
#define PANEL_PALM_SIZE 165
#endif
#ifndef PANEL_PALM_CONTACTS
#define PANEL_PALM_CONTACTS 3
#endif
_Static_assert(0 < PANEL_TOUCH_LEAVE_LEVEL && PANEL_TOUCH_LEAVE_LEVEL < PANEL_TOUCH_LEVEL && PANEL_TOUCH_LEVEL <= 255,
               "0 < PANEL_TOUCH_LEAVE_LEVEL < PANEL_TOUCH_LEVEL <= 255");

// Serial number: -DPANEL_SN=0x0f05xxxx, else derived from the flash unique ID. Derived SNs use
// 0x0f05f000..0x0f05ffff, away from the range real panels were seen in (0x0f057bxx).
#ifndef PANEL_SN
#define PANEL_SN 0
#endif
#ifndef PANEL_TEMP_OFFSET
#define PANEL_TEMP_OFFSET -6.8f // calibration, added to the measured temperature (board self-heating)
#endif
// Display sleep (see display_poll). CMake options: PANEL_DISPLAY_BRIGHTNESS = backlight while awake
// (percent, limits LED aging and heat); PANEL_DISPLAY_DIM_BRIGHTNESS = backlight while dimmed
// (percent); PANEL_DISPLAY_BLANK 1 = blank DISPLAY_BLANK_AFTER_US after the dimming starts,
// 0 = stay dimmed.
#ifndef PANEL_DISPLAY_BRIGHTNESS
#define PANEL_DISPLAY_BRIGHTNESS 70
#endif
#ifndef PANEL_DISPLAY_DIM_BRIGHTNESS
#define PANEL_DISPLAY_DIM_BRIGHTNESS 5
#endif
#ifndef PANEL_DISPLAY_BLANK
#define PANEL_DISPLAY_BLANK 1
#endif
#define DISPLAY_FADE_US        1000000  // awake -> dimmed
#define DISPLAY_BLANK_AFTER_US 10000000 // dimmed -> blank, counted from the start of the fade
#define ST7701_SLEEP_US        120000   // ST7701: Sleep In -> scan-out stop / Sleep Out, Sleep Out -> Display On
#define BLANK_WAKE_INTERVAL_US 1000     // main loop wake-up while blank: panel_tick() timing (PANEL_GAP_US)
// Tap wake (see tap_poll). CMake options: PANEL_TAP_WAKE 0 = off; PANEL_TAP_PEAK_G2 / PANEL_TAP_QUIET_G2 =
// QMI8658 tap thresholds (squared acceleration, g^2): the peak a knock must exceed, and the level the
// panel must settle below within 100 ms after it (0 < quiet < peak < 63; lower = more sensitive, more
// false wakes).
#ifndef PANEL_TAP_WAKE
#define PANEL_TAP_WAKE 1
#endif
#ifndef PANEL_TAP_PEAK_G2
#define PANEL_TAP_PEAK_G2 0.5f
#endif
#ifndef PANEL_TAP_QUIET_G2
#define PANEL_TAP_QUIET_G2 0.2f
#endif
#define TAP_POLL_US 20000 // QMI8658 STATUS1 read (I2C, shared with the GT911)
// A new firmware on trial (src/firmware_update.c) proves itself by running the main loop this long,
// then reboots to keep it: well inside the bootrom's 16.7 s from its start (boot() takes ~1.3-2.3 s).
#define FIRMWARE_TRIAL_US 5000000
_Static_assert(PANEL_DISPLAY_DIM_BRIGHTNESS >= 0 && PANEL_DISPLAY_DIM_BRIGHTNESS <= PANEL_DISPLAY_BRIGHTNESS &&
                   PANEL_DISPLAY_BRIGHTNESS <= 100,
               "0 <= PANEL_DISPLAY_DIM_BRIGHTNESS <= PANEL_DISPLAY_BRIGHTNESS <= 100 (percent)");

// Run core calls from the main loop without racing the UART IRQ.
#define LOCKED(stmt)                                                 \
    do {                                                             \
        uint32_t _saved_interrupts = save_and_disable_interrupts();  \
        stmt;                                                        \
        restore_interrupts(_saved_interrupts);                       \
    } while (0)

static panel_t s_panel;

// Logging: the core may log from the UART IRQ; lines are printed from the main loop.
#define LOG_LINES 8
typedef struct {
    panel_log_level_t level;
    uint32_t time_ms; // when it was logged
    char message[120];
} log_entry_t;
static log_entry_t s_log[LOG_LINES];
static volatile uint32_t s_log_write, s_log_read;

// RS485 diagnostics (printed on USB every 5 s while something changes)
static volatile uint32_t s_rx_bytes, s_rx_errs, s_tx_frames;
static volatile uint8_t s_rx_last[8];

// Replies leave TX_TURNAROUND_US after the request: the master needs time to release its driver
// (DE). Answering straight from the RX IRQ (~300 us after the last byte) collided with the ESP32
// CLU, which lost the first 1-2 bytes of every reply.
#define TX_TURNAROUND_US 800
static uint8_t s_tx_queue[64];
static volatile size_t s_tx_queue_length;
static volatile bool s_tx_armed;

// Buzzer (PWM, frequency + volume). A timer alarm ends the beep, so its length does not depend on
// what the main loop is busy with (a press redraw used to stretch a 20 ms click to ~30 ms or more).
static alarm_id_t s_beep_alarm;
static uint64_t s_beep_end_us; // only when no alarm slot was free: buzzer_poll() ends the beep

// Temperature: QMI8658 die sensor (fallback: RP2350 internal sensor)
static bool s_have_imu;
static bool s_have_tap; // QMI8658 tap engine configured (PANEL_TAP_WAKE)

// Display sleep (see display_poll)
static bsp_display_interface_t *s_display;
static uint8_t s_backlight_percent = PANEL_DISPLAY_BRIGHTNESS;
static bool s_display_asleep;     // the panel's display is off: dimming / blank
static uint64_t s_asleep_since_us;
static bool s_display_blank;      // backlight off, ST7701 Display Off + Sleep In
static uint64_t s_blank_since_us; // ST7701 Sleep In sent
static bool s_scanout_stopped;    // RGB scan-out (PIO + DMA) stopped while blank
static bool s_swallowing_touch;   // the touch (or the tap) that woke a blank display, or a palm: not passed to the panel
static uint64_t s_last_touch_us;

// Pixel shift (see pixel_shift_poll): the framebuffer has FRAMEBUFFER_MARGIN pixels before and
// after it, so a horizontally shifted row never reads outside the allocation.
#define PIXEL_SHIFT_PX        SCANOUT_SHIFT_MAX
#define PIXEL_SHIFT_PERIOD_US 120000000ull // at most one 1 px step every 2 min, only while dimmed / blank
#define FRAMEBUFFER_MARGIN    PIXEL_SHIFT_PX

// View: press highlight fade-out after release
#define GLOW_FADE_US 260000
static uint64_t s_release_us[PANEL_SLOTS];

// ---------------------------------------------------------------------------------------------
// Touch: up to 5 fingers (GT911), tracked by the controller's track id. The screen is four
// quadrants (slot 0..3, the outer half of the OLED included; a finger starting in the middle of the
// OLED presses nothing, it can only swipe); each finger keeps the quadrant it started on,
// which is pressed while at least one finger holds it. A press is committed only once the finger
// has stayed within DRAG_PX of its start for PRESS_DELAY_US (or lifted earlier: a tap), with the
// touch-down time as its start, so a drag never reaches the CLU. A finger moving DRAG_PX is a drag
// and counts no more; if it was already pressed, the press is released (an ordinary release for
// the CLU). A drag of SWIPE_PX is a gesture (PANEL OnGesture*, by its main axis); sideways it also
// flips the page in page control mode.
// A finger is gone after TOUCH_RELEASE_US without it in the reports (debounce), or when reports
// stop for TOUCH_STALE_US.
// A palm (the GT911's large-touch flag, a contact of PANEL_PALM_SIZE, or PANEL_PALM_CONTACTS
// contacts at once) cancels the fingers' presses and holds button 1 (PALM_BUTTON), on any page, the
// display blank or not, until the touch lifts (as a finger on its field: a quick palm is a click, a
// long one a hold); the rest of that touch presses nothing. Each touch is logged when it ends (its
// largest contact, most contacts at once, the large-touch flag), to tune the palm detection.
// ---------------------------------------------------------------------------------------------
#define FINGERS GT911_LCD_TOUCH_MAX_POINTS
#define PALM_BUTTON 0 // button 1
#define DRAG_PX 24
#define SWIPE_PX 80
#define PRESS_DELAY_US 80000

typedef struct {
    bool used;
    uint8_t track_id;
    int field;            // ui_hit() at touch-down (-1: swipe only); -2 once it became a drag
    bool pressed;         // press committed to the panel
    bool swiped;
    int start_x, start_y; // start position
    uint64_t down_us;     // touch-down time
    uint64_t up_since_us; // 0 = seen in the last report
} finger_t;

static finger_t s_fingers[FINGERS];
static bool s_palm_holding; // this touch's palm holds PALM_BUTTON until it lifts
static struct {             // the current touch, for its log line at the end
    bool active;
    int largest_size;
    int most_contacts;
    bool large_touch;
} s_touch;

// Main loop state: the touch controller, when each periodic step is due next, the UI view, a new
// firmware on trial.
typedef struct {
    bsp_touch_interface_t *touch;
    uint64_t next_temperature_us, next_touch_us, next_tap_us, next_render_us;
    ui_view_t view;
    bool firmware_on_trial;       // not kept yet (pink status dot)
    uint64_t firmware_confirm_us; // when it has proved itself (reboot to keep it); 0: not on trial or done
} main_loop_t;

static main_loop_t s_main_loop;

static void boot(main_loop_t *loop);
static void main_loop_step(main_loop_t *loop);
static void set_cpu_clock(uint32_t mhz);
static void buzzer_init(void);
static uint32_t panel_sn(void);
static void rs485_release_bus(void);
static void rs485_init(void);
static void touch_poll(bsp_touch_interface_t *touch, uint64_t now);
static int largest_contact(const bsp_touch_data_t *touch_data);
static bool swallow_touch(bool touched, bool palm, const bsp_touch_data_t *touch_data, uint64_t now);
static void note_touch(bool touched, const bsp_touch_data_t *touch_data, uint64_t now);
static void tap_poll(uint64_t now);
static void display_poll(uint64_t now);
static void display_set_blank(bool blank);
static void backlight_set(uint8_t percent);
static void pixel_shift_poll(uint64_t now);
static void hold_for_palm(const bsp_touch_data_t *touch_data, uint64_t now);
static void release_palm(uint64_t now);
static void finger_press(finger_t *finger);
static int fingers_on(int field);
static float read_temp(void);
static float read_temp_raw(void);
static void buzzer_beep(uint16_t frequency_hz, uint16_t duration_ms, uint16_t volume);
static void buzzer_poll(uint64_t now);
static void snapshot(ui_view_t *view, uint64_t now);
static void flush_log(void);
static void rs485_stats(uint64_t now);
static void scanout_stats(uint64_t now);
static void loop_step_done(const char *step_name, uint64_t step_start_us);
static void loop_stats(uint64_t now);
static void rs485_irq(void);
static void on_tx(const uint8_t *frame, size_t frame_length, void *context);
static int64_t tx_alarm(alarm_id_t id, void *user_data);
static int64_t buzzer_stop_alarm(alarm_id_t id, void *user_data);
static void buzzer_stop(void);
static void on_log(panel_log_level_t level, const char *message, void *context);

int main(void)
{
    boot(&s_main_loop);
    for (;;) {
        main_loop_step(&s_main_loop);
    }
}

// Everything up to the main loop; sets up its state.
static void boot(main_loop_t *loop)
{
    rs485_release_bus();    // first: the display / touch / IMU init below takes ~1.3 s
    firmware_update_keep(); // a proven new firmware is bought while nothing else runs yet
    stdio_init_all();
    set_cpu_clock(240);
    icons_init();                // mounts the card; before the display init (DMA channel 0)
    firmware_update_from_card(); // before scanout_start: reboots into a new firmware from the card
    bsp_i2c_init();

    // display: the UI framebuffer without the OLED dot area (313 KB; core1 composes the rows through
    // it per scan line), sent by the vendor PIO RGB scan-out in line table mode (src/scanout.c)
    size_t framebuffer_allocation_bytes = (UI_FRAMEBUFFER_PIXELS + 2 * FRAMEBUFFER_MARGIN) * sizeof(uint16_t);
    uint16_t *framebuffer_allocation = malloc(framebuffer_allocation_bytes);
    if (!framebuffer_allocation) {
        panic("framebuffer: out of memory (%u bytes)", (unsigned)framebuffer_allocation_bytes);
    }
    memset(framebuffer_allocation, 0, framebuffer_allocation_bytes);
    ui_init(framebuffer_allocation + FRAMEBUFFER_MARGIN);
    static pio_rgb_info_t rgb_info;
    rgb_info.width = LCD_W;
    rgb_info.height = LCD_H;
    rgb_info.pclk_freq = BSP_LCD_PCLK_FREQ;
    scanout_init(&rgb_info);
    bsp_display_info_t display_info = {.width = LCD_W, .height = LCD_H, .brightness = PANEL_DISPLAY_BRIGHTNESS,
                                       .user_data = &rgb_info};
    bsp_display_new_st7701(&s_display, &display_info);
    s_display->init();
    scanout_start();

    bsp_touch_interface_t *touch;
    bsp_touch_info_t touch_info = {.width = LCD_W, .height = LCD_H, .rotation = 0};
    bsp_touch_new_gt911(&touch, &touch_info);
    touch->init();
    bsp_gt911_set_touch_levels(PANEL_TOUCH_LEVEL, PANEL_TOUCH_LEAVE_LEVEL);

    s_have_imu = bsp_qmi8658_init() != 0;
    if (!s_have_imu) {
        adc_init();
        adc_set_temp_sensor_enabled(true);
    }
    if (s_have_imu && PANEL_TAP_WAKE) {
        s_have_tap = bsp_qmi8658_enable_tap(PANEL_TAP_PEAK_G2, PANEL_TAP_QUIET_G2);
        LOG_INFO("tap", "wake on tap: %s (peak %.2f g^2, quiet %.2f g^2)",
                 s_have_tap ? "on" : "off, the IMU did not accept the tap configuration", (double)PANEL_TAP_PEAK_G2,
               (double)PANEL_TAP_QUIET_G2);
    }
    buzzer_init();

    s_panel.transmit = on_tx;
    s_panel.log = on_log;
    panel_init(&s_panel, panel_sn());
    rs485_init();
    LOG_INFO("main", "SMART_PANEL_FM_4 emulator  SN=0x%08lx (%lu)  hwType 3 fwType 3 fwApiVer 4",
             (unsigned long)s_panel.serial_number, (unsigned long)s_panel.serial_number);
    LOG_INFO("main", "OM.LUA: mm_%lu = OBJECT:new(2, 0x%08lx, 0x03, \"%08lx\")", (unsigned long)s_panel.serial_number,
             (unsigned long)s_panel.serial_number, (unsigned long)s_panel.serial_number);
    loop->touch = touch;
    firmware_update_report();
    loop->firmware_on_trial = firmware_update_on_trial();
    loop->firmware_confirm_us = loop->firmware_on_trial ? time_us_64() + FIRMWARE_TRIAL_US : 0;
}

// One turn of the main loop: panel timing, display sleep, touch (100 Hz), tap (TAP_POLL_US),
// temperature (1 s), buzzer, UI (<= 25 fps), icons, diagnostics, keeping a new firmware on trial
// (FIRMWARE_TRIAL_US); light sleep while blank.
static void main_loop_step(main_loop_t *loop)
{
    uint64_t now = time_us_64();
    LOCKED(panel_tick(&s_panel, now));
    uint64_t step_start_us = now;
    display_poll(now);
    pixel_shift_poll(now);
    loop_step_done("display", step_start_us);

    if (now >= loop->next_touch_us) { // GT911 at 100 Hz
        loop->next_touch_us = now + 10000;
        step_start_us = time_us_64();
        loop->touch->read();
        now = time_us_64(); // after read(): the report stamp must not be newer than `now`
        touch_poll(loop->touch, now);
        loop_step_done("touch", step_start_us);
    }

    if (s_have_tap && now >= loop->next_tap_us) {
        loop->next_tap_us = now + TAP_POLL_US;
        step_start_us = time_us_64();
        tap_poll(now);
        loop_step_done("tap", step_start_us);
    }

    if (now >= loop->next_temperature_us) {
        loop->next_temperature_us = now + 1000000;
        step_start_us = time_us_64();
        float temperature = read_temp();
        if (!isnan(temperature)) {
            LOCKED(panel_set_temp(&s_panel, temperature));
        }
        loop_step_done("temperature", step_start_us);
    }

    if (loop->firmware_confirm_us && now >= loop->firmware_confirm_us) {
        loop->firmware_confirm_us = 0;
        firmware_update_confirm(); // reboots to keep it; returns when it cannot: stays pink until the revert
    }

    uint16_t beep_frequency_hz, beep_duration_ms, beep_volume;
    bool beep;
    LOCKED(beep = panel_take_beep(&s_panel, &beep_frequency_hz, &beep_duration_ms, &beep_volume));
    if (beep) {
        buzzer_beep(beep_frequency_hz, beep_duration_ms, beep_volume);
    }
    buzzer_poll(now);

    if (now >= loop->next_render_us) { // <= 25 fps; LED flash phases need periodic checks
        loop->next_render_us = now + 30000;
        step_start_us = time_us_64();
        snapshot(&loop->view, now);
        loop->view.firmware_on_trial = loop->firmware_on_trial;
        ui_render(&loop->view); // redraws only regions that changed
        loop_step_done("render", step_start_us);
    }
    step_start_us = time_us_64();
    icons_poll();
    loop_step_done("icons", step_start_us);
    step_start_us = time_us_64();
    flush_log();
    loop_step_done("log", step_start_us);
    rs485_stats(now);
    scanout_stats(now);
    loop_stats(now);

    if (s_display_blank) { // light sleep: any interrupt or the timeout wakes the core
        best_effort_wfe_or_timeout(make_timeout_time_us(BLANK_WAKE_INTERVAL_US));
    }
}

// ---------------------------------------------------------------------------------------------
// Init
// ---------------------------------------------------------------------------------------------
static void set_cpu_clock(uint32_t mhz)
{
    set_sys_clock_khz(mhz * 1000, true);
    clock_configure(clk_peri, 0, CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLKSRC_PLL_SYS, mhz * 1000000, mhz * 1000000);
}

static void buzzer_init(void)
{
    gpio_set_function(BUZZER_PIN, GPIO_FUNC_PWM);
    uint slice = pwm_gpio_to_slice_num(BUZZER_PIN);
    pwm_set_chan_level(slice, pwm_gpio_to_channel(BUZZER_PIN), 0);
    pwm_set_enabled(slice, true);
}

static uint32_t panel_sn(void)
{
    if (PANEL_SN) {
        return PANEL_SN;
    }
    pico_unique_board_id_t board_id;
    pico_get_unique_board_id(&board_id);
    uint32_t hash = 2166136261u; // FNV-1a
    for (int i = 0; i < PICO_UNIQUE_BOARD_ID_SIZE_BYTES; i++) {
        hash = (hash ^ board_id.id[i]) * 16777619u;
    }
    return PANEL_SN_PREFIX | 0xf000 | (hash & 0x0fff);
}

/**
 * @brief Hold RS485 TX high (idle) until rs485_init() hands the pin to the UART.
 *
 * After reset the pin is an input with the default pull-down. The auto-direction transceiver
 * drives the bus while TX is low, so the bus stays jammed until the UART takes the pin. Real
 * Grenton modules drop their address on that (the CLU has to re-address all of them), and junk
 * bytes reach the bus when the UART takes over.
 */
static void rs485_release_bus(void)
{
    gpio_init(RS485_TX_PIN);
    gpio_put(RS485_TX_PIN, 1);
    gpio_set_dir(RS485_TX_PIN, GPIO_OUT);
}

static void rs485_init(void)
{
    uart_init(RS485_UART, RS485_BAUD);
    gpio_set_function(RS485_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(RS485_RX_PIN, GPIO_FUNC_UART);
    uart_set_format(RS485_UART, 8, 1, UART_PARITY_NONE);
    uart_set_fifo_enabled(RS485_UART, true);
    irq_set_exclusive_handler(RS485_IRQ, rs485_irq);
    irq_set_priority(RS485_IRQ, 0x40); // above the display DMA
    irq_set_enabled(RS485_IRQ, true);
    uart_set_irq_enables(RS485_UART, true, false); // RX + RX timeout
}

// ---------------------------------------------------------------------------------------------
// Touch
// ---------------------------------------------------------------------------------------------
static void touch_poll(bsp_touch_interface_t *touch, uint64_t now)
{
    bsp_touch_data_t touch_data = {0};
    if (now - bsp_gt911_last_report_us() < TOUCH_STALE_US) {
        touch->get_data(&touch_data); // left empty without a touch
    }
    int point_count = touch_data.points;
    bool palm = touch_data.large_touch || largest_contact(&touch_data) >= PANEL_PALM_SIZE ||
                (PANEL_PALM_CONTACTS > 0 && point_count >= PANEL_PALM_CONTACTS);
    bool touched = point_count > 0 || palm;
    bool swallowed = swallow_touch(touched, palm, &touch_data, now);
    note_touch(touched, &touch_data, now);
    if (swallowed) {
        return;
    }
    bool seen[FINGERS] = {false};

    for (int point = 0; point < point_count; point++) {
        int x = touch_data.coords[point].x, y = touch_data.coords[point].y, finger_index = -1;
        for (int i = 0; i < FINGERS; i++) {
            if (s_fingers[i].used && s_fingers[i].track_id == touch_data.coords[point].id) {
                finger_index = i;
                break;
            }
        }
        if (finger_index < 0) { // new finger
            for (int i = 0; i < FINGERS && finger_index < 0; i++) {
                if (!s_fingers[i].used) {
                    finger_index = i;
                }
            }
            if (finger_index < 0) {
                continue;
            }
            s_fingers[finger_index] = (finger_t){.used = true, .track_id = touch_data.coords[point].id,
                                                 .field = ui_hit(x, y), .start_x = x, .start_y = y, .down_us = now};
        }
        finger_t *finger = &s_fingers[finger_index];
        seen[finger_index] = true;
        finger->up_since_us = 0;
        int move_x = x - finger->start_x, move_y = y - finger->start_y;
        if (finger->field != -2 && move_x * move_x + move_y * move_y > DRAG_PX * DRAG_PX) {
            int dragged_field = finger->field;
            bool was_pressed = finger->pressed;
            finger->field = -2;
            finger->pressed = false;
            if (was_pressed && fingers_on(dragged_field) == 0) {
                LOCKED(panel_touch_cancel(&s_panel, dragged_field, now));
            }
        }
        if (finger->field >= 0 && !finger->pressed && now - finger->down_us >= PRESS_DELAY_US) {
            finger_press(finger);
        }
        if (!finger->swiped && (abs(move_x) > SWIPE_PX || abs(move_y) > SWIPE_PX)) {
            finger->swiped = true;
            panel_gesture_t gesture = abs(move_x) >= abs(move_y)
                                          ? (move_x < 0 ? PANEL_GESTURE_LEFT : PANEL_GESTURE_RIGHT)
                                          : (move_y < 0 ? PANEL_GESTURE_UP : PANEL_GESTURE_DOWN);
            LOCKED(panel_gesture(&s_panel, gesture, now));
        }
    }

    for (int i = 0; i < FINGERS; i++) {
        finger_t *finger = &s_fingers[i];
        if (!finger->used || seen[i]) {
            continue;
        }
        if (!finger->up_since_us) {
            finger->up_since_us = now;
        }
        if (now - finger->up_since_us < TOUCH_RELEASE_US) {
            continue;
        }
        if (finger->field >= 0 && !finger->pressed) {
            finger_press(finger); // tap shorter than PRESS_DELAY_US
        }
        bool was_pressed = finger->pressed;
        finger->used = false;
        if (was_pressed && fingers_on(finger->field) == 0) {
            LOCKED(panel_touch(&s_panel, finger->field, false, now));
            s_release_us[finger->field] = now; // glow fade even if no frame saw the press (short tap)
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Display sleep (LCD image retention). The core puts the display to sleep after ProximityTimeout
// without a touch (OnDisplayOff) and wakes it on a touch, SwitchOnDisplay or an LED / display
// command from the CLU (OnDisplayOn; a touch
// also sends OnProximityDetect: the real panel counts from the last proximity detection, this
// board has only touch). The board shows the sleep in steps:
//   - the backlight fades from PANEL_DISPLAY_BRIGHTNESS to PANEL_DISPLAY_DIM_BRIGHTNESS in DISPLAY_FADE_US;
//     the display stays readable and the buttons keep working;
//   - PANEL_DISPLAY_BLANK 1: DISPLAY_BLANK_AFTER_US after the fade started, backlight off, then
//     ST7701 Display Off (the LCD stops driving the pixels, so the liquid crystal is not biased by
//     a static image either) and Sleep In; ST7701_SLEEP_US later the RGB scan-out (PIO + DMA)
//     stops, and the main loop sleeps between interrupts (power: the TFBUS keeps being answered
//     from the UART IRQ, the GT911 keeps scanning and its INT wakes the loop).
// A wake is immediate, at full brightness; from blank it takes ~ST7701_SLEEP_US (Sleep Out).
// ---------------------------------------------------------------------------------------------

static int largest_contact(const bsp_touch_data_t *touch_data)
{
    int largest = 0;
    for (int point = 0; point < touch_data->points; point++) {
        if (touch_data->coords[point].size > largest) {
            largest = touch_data->coords[point].size;
        }
    }
    return largest;
}

// Any touch on the display: restarts the countdown and wakes the display. On a blank display the
// waking touch is swallowed until all of it lifts (TOUCH_RELEASE_US debounce): the user could not
// see what they tapped. A palm is swallowed the same way; the first palm in it holds PALM_BUTTON,
// released with the end of the swallowing. Returns true while the touch must not reach the panel.
static bool swallow_touch(bool touched, bool palm, const bsp_touch_data_t *touch_data, uint64_t now)
{
    if (touched) {
        bool woke;
        LOCKED(woke = panel_display_touch(&s_panel, now));
        if (woke && s_display_blank) {
            s_swallowing_touch = true;
        }
        if (palm && !s_palm_holding) {
            hold_for_palm(touch_data, now);
            s_palm_holding = true;
            s_swallowing_touch = true;
        }
        s_last_touch_us = now;
    } else if (s_swallowing_touch && now - s_last_touch_us >= TOUCH_RELEASE_US) {
        s_swallowing_touch = false;
        if (s_palm_holding) {
            s_palm_holding = false;
            release_palm(now);
        }
    }
    return s_swallowing_touch;
}

// A touch lasts until nothing was seen for TOUCH_RELEASE_US (s_last_touch_us, kept by
// swallow_touch); logged when it ends.
static void note_touch(bool touched, const bsp_touch_data_t *touch_data, uint64_t now)
{
    if (touched) {
        int size = largest_contact(touch_data);
        s_touch.active = true;
        s_touch.largest_size = size > s_touch.largest_size ? size : s_touch.largest_size;
        s_touch.most_contacts = touch_data->points > s_touch.most_contacts ? touch_data->points : s_touch.most_contacts;
        s_touch.large_touch = s_touch.large_touch || touch_data->large_touch;
    } else if (s_touch.active && now - s_last_touch_us >= TOUCH_RELEASE_US) {
        LOG_INFO("touch", "touch ended: largest contact %d, %d contacts at most, GT911 large touch %d",
                 s_touch.largest_size, s_touch.most_contacts, s_touch.large_touch);
        s_touch.active = false;
        s_touch.largest_size = 0;
        s_touch.most_contacts = 0;
        s_touch.large_touch = false;
    }
}

// Knock on the panel (QMI8658 tap engine): same as a touch, it restarts the countdown and wakes the
// display (the board's stand-in for the real panel's proximity sensor). A tap on the glass of a
// blank display usually comes with a touch: the tap may be seen first, so it starts the wake-touch
// swallowing too (swallow_touch keeps it while a finger stays on, after the ~ST7701_SLEEP_US
// unblank).
static void tap_poll(uint64_t now)
{
    if (!bsp_qmi8658_tap_detected()) {
        return;
    }
    bool woke;
    LOCKED(woke = panel_display_touch(&s_panel, now));
    if (woke && s_display_blank) {
        s_swallowing_touch = true;
        s_last_touch_us = now;
    }
    LOG_INFO("tap", "%s", woke ? "display woken" : "tap");
}

static void display_poll(uint64_t now)
{
    bool display_on;
    LOCKED(display_on = s_panel.display_on);
    if (display_on) {
        s_display_asleep = false;
        display_set_blank(false);
        backlight_set(PANEL_DISPLAY_BRIGHTNESS);
        return;
    }
    if (!s_display_asleep) {
        s_display_asleep = true;
        s_asleep_since_us = now;
    }
    uint64_t asleep_us = now - s_asleep_since_us;
    if (PANEL_DISPLAY_BLANK && asleep_us >= DISPLAY_BLANK_AFTER_US) {
        display_set_blank(true);
        if (!s_scanout_stopped && now - s_blank_since_us >= ST7701_SLEEP_US) {
            s_scanout_stopped = true;
            scanout_set_enabled(false);
        }
        return;
    }
    uint64_t fade_us = asleep_us < DISPLAY_FADE_US ? asleep_us : DISPLAY_FADE_US;
    backlight_set((uint8_t)(PANEL_DISPLAY_BRIGHTNESS -
                            (PANEL_DISPLAY_BRIGHTNESS - PANEL_DISPLAY_DIM_BRIGHTNESS) * fade_us / DISPLAY_FADE_US));
}

// Vendor function (board/bsp/bsp_st7701.c), not declared in bsp_st7701.h. Bit-banged 3-wire SPI:
// ~2 ms per command byte.
void bsp_st7701_spi_tx_cmd(bsp_st7701_cmd_t *cmds, size_t cmd_len);

// Blank: backlight off first, then Display Off + Sleep In (display_poll stops the scan-out
// ST7701_SLEEP_US later). Unblank: scan-out running again, Sleep Out (at least ST7701_SLEEP_US
// after Sleep In), ST7701_SLEEP_US, Display On; the caller sets the backlight. The UART IRQ keeps
// answering the TFBUS while this blocks.
static void display_set_blank(bool blank)
{
    if (blank == s_display_blank) {
        return;
    }
    s_display_blank = blank;
    if (blank) {
        backlight_set(0);
        bsp_st7701_cmd_t blank_commands[] = {{.reg = 0x28}, {.reg = 0x10}}; // Display Off, Sleep In
        bsp_st7701_spi_tx_cmd(blank_commands, 2);
        s_blank_since_us = time_us_64();
        return;
    }
    if (s_scanout_stopped) {
        s_scanout_stopped = false;
        scanout_set_enabled(true);
    }
    uint64_t since_sleep_in_us = time_us_64() - s_blank_since_us;
    if (since_sleep_in_us < ST7701_SLEEP_US) {
        sleep_us(ST7701_SLEEP_US - since_sleep_in_us);
    }
    bsp_st7701_cmd_t unblank_commands[] = {{.reg = 0x11, .delay_ms = ST7701_SLEEP_US / 1000}, // Sleep Out
                                           {.reg = 0x29}};                                   // Display On
    bsp_st7701_spi_tx_cmd(unblank_commands, 2);
}

static void backlight_set(uint8_t percent)
{
    if (percent != s_backlight_percent) {
        s_backlight_percent = percent;
        s_display->set_brightness(percent);
    }
}

// ---------------------------------------------------------------------------------------------
// Pixel shift (LCD image retention of static edges: corner brackets, status and page dots). The
// scan-out sends every row from its own address (line table, src/scanout.c), so a table whose rows
// start dy rows + dx pixels away moves the whole picture on the glass, without a redraw and in
// whole frames (no tearing). The rendering, the touch mapping and the core are not
// affected. A step is taken at most every PIXEL_SHIFT_PERIOD_US and only while the display is
// dimmed or blank (display_poll), never while someone looks at it at full brightness: a step due
// while awake waits for the next dimming. A panel kept awake all the time does not move.
// The start walks the perimeter of a +-PIXEL_SHIFT_PX square, 1 px per step (invisible at
// ~0.15 mm per pixel). A vertical shift shows up to PIXEL_SHIFT_PX black rows at the top or
// bottom; a horizontal one shows the neighbouring stored pixels (background) or, through the OLED
// rows, repeats the row's edge pixels.
// ---------------------------------------------------------------------------------------------
static void pixel_shift_poll(uint64_t now)
{
    static const int8_t k_shift_path[][2] = { // {dx, dy}
        {-2, -2}, {-1, -2}, {0, -2}, {1, -2}, {2, -2}, {2, -1}, {2, 0},   {2, 1},
        {2, 2},   {1, 2},   {0, 2},  {-1, 2}, {-2, 2}, {-2, 1}, {-2, 0}, {-2, -1},
    };
    static uint64_t next_shift_us = PIXEL_SHIFT_PERIOD_US;
    static size_t path_index;
    if (now < next_shift_us || s_backlight_percent > PANEL_DISPLAY_DIM_BRIGHTNESS) { // awake or still fading
        return;
    }
    next_shift_us = now + PIXEL_SHIFT_PERIOD_US;
    const int8_t *shift = k_shift_path[path_index];
    path_index = (path_index + 1) % (sizeof k_shift_path / sizeof k_shift_path[0]);
    scanout_set_shift(shift[0], shift[1]);
}

// The fingers' presses are cancelled (for the CLU an ordinary release) and the fingers forgotten:
// they press nothing more, not even on the lift.
static void hold_for_palm(const bsp_touch_data_t *touch_data, uint64_t now)
{
    for (int i = 0; i < FINGERS; i++) {
        finger_t *finger = &s_fingers[i];
        if (finger->used && finger->pressed) {
            LOCKED(panel_touch_cancel(&s_panel, finger->field, now));
            s_release_us[finger->field] = now;
        }
        finger->used = false;
    }
    LOCKED(panel_button_hold(&s_panel, PALM_BUTTON, true));
    LOG_INFO("touch", "palm (%d contacts, largest %d, GT911 large touch %d): button %d held", touch_data->points,
             largest_contact(touch_data), touch_data->large_touch, PALM_BUTTON + 1);
}

// The field showing PALM_BUTTON fades its glow from now, even if no frame saw it held (a quick palm).
static void release_palm(uint64_t now)
{
    uint32_t saved_interrupts = save_and_disable_interrupts();
    panel_button_hold(&s_panel, PALM_BUTTON, false);
    for (int slot = 0; slot < PANEL_SLOTS; slot++) {
        if (panel_slot_button(&s_panel, slot) == PALM_BUTTON) {
            s_release_us[slot] = now;
        }
    }
    restore_interrupts(saved_interrupts);
    LOG_INFO("touch", "palm lifted: button %d released", PALM_BUTTON + 1);
}

static void finger_press(finger_t *finger)
{
    finger->pressed = true;
    if (fingers_on(finger->field) == 1) {
        LOCKED(panel_touch(&s_panel, finger->field, true, finger->down_us));
    }
}

static int fingers_on(int field)
{
    int count = 0;
    for (int i = 0; i < FINGERS; i++) {
        count += s_fingers[i].used && s_fingers[i].pressed && s_fingers[i].field == field;
    }
    return count;
}

// ---------------------------------------------------------------------------------------------
// Temperature
// ---------------------------------------------------------------------------------------------
// One sample per second: failed / implausible samples are dropped, the reported value is the
// median of the last TEMP_MEDIAN good samples (a single glitch never reaches the CLU).
// Returns NAN until the first good sample.
#define TEMP_MEDIAN 5
static float read_temp(void)
{
    static float history[TEMP_MEDIAN];
    static int history_count, history_write;
    static uint32_t samples, dropped;
    float raw = read_temp_raw();
    bool valid = !isnan(raw) && raw > -30.0f && raw < 85.0f;
    dropped += !valid;
    if (++samples % 30 == 0) {
        LOG_INFO("temp", "raw %.2f, %lu/%lu samples dropped (I2C error / out of range), offset %.2f",
               (double)raw, (unsigned long)dropped, (unsigned long)samples, (double)PANEL_TEMP_OFFSET);
    }
    if (valid) {
        history[history_write] = raw;
        history_write = (history_write + 1) % TEMP_MEDIAN;
        if (history_count < TEMP_MEDIAN) {
            history_count++;
        }
    }
    if (!history_count) {
        return NAN;
    }
    float sorted[TEMP_MEDIAN];
    memcpy(sorted, history, sizeof sorted);
    for (int i = 1; i < history_count; i++) { // insertion sort of history_count <= 5
        float value = sorted[i];
        int j = i - 1;
        while (j >= 0 && sorted[j] > value) {
            sorted[j + 1] = sorted[j];
            j--;
        }
        sorted[j + 1] = value;
    }
    float celsius = sorted[history_count / 2] + PANEL_TEMP_OFFSET;
    return celsius < 0.0f ? 0.0f : celsius; // indoor panel: the offset must not produce negative readings
}

static float read_temp_raw(void)
{
    if (s_have_imu) {
        return bsp_qmi8658_readTemp(); // NAN on a failed I2C transfer
    }
    adc_select_input(ADC_TEMPERATURE_CHANNEL_NUM);
    float voltage = adc_read() * 3.3f / 4096.0f;
    return 27.0f - (voltage - 0.706f) / 0.001721f;
}

// ---------------------------------------------------------------------------------------------
// Buzzer
// ---------------------------------------------------------------------------------------------
static void buzzer_beep(uint16_t frequency_hz, uint16_t duration_ms, uint16_t volume)
{
    if (frequency_hz < 30) {
        frequency_hz = 30;
    } else if (frequency_hz > 5700) {
        frequency_hz = 5700;
    }
    if (volume > 16) {
        volume = 16;
    }
    // First: the previous beep's alarm must not end this one. Once cancel_alarm() returns, that
    // alarm cannot fire any more (if it fired just before, it only stopped the previous beep).
    if (s_beep_alarm > 0) {
        cancel_alarm(s_beep_alarm);
        s_beep_alarm = 0;
    }
    uint slice = pwm_gpio_to_slice_num(BUZZER_PIN);
    float clock_divider = (float)clock_get_hz(clk_sys) / ((float)frequency_hz * 1000.0f);
    if (clock_divider < 1.0f) {
        clock_divider = 1.0f;
    }
    pwm_set_clkdiv(slice, clock_divider);
    pwm_set_wrap(slice, 999);
    pwm_set_chan_level(slice, pwm_gpio_to_channel(BUZZER_PIN), (uint16_t)(500 * volume / 16)); // 50% duty = max
    uint64_t duration_us = (uint64_t)(duration_ms ? duration_ms : 1) * 1000;
    s_beep_alarm = add_alarm_in_us(duration_us, buzzer_stop_alarm, NULL, true);
    s_beep_end_us = s_beep_alarm > 0 ? 0 : time_us_64() + duration_us; // no alarm slot: buzzer_poll() ends it
}

static void buzzer_poll(uint64_t now)
{
    if (s_beep_end_us && now >= s_beep_end_us) {
        buzzer_stop();
        s_beep_end_us = 0;
    }
}

static void buzzer_stop(void)
{
    pwm_set_chan_level(pwm_gpio_to_slice_num(BUZZER_PIN), pwm_gpio_to_channel(BUZZER_PIN), 0);
}

// ---------------------------------------------------------------------------------------------
// View: snapshot of the panel state for the UI (taken with the UART IRQ masked)
// ---------------------------------------------------------------------------------------------
static void snapshot(ui_view_t *view, uint64_t now)
{
    uint32_t saved_interrupts = save_and_disable_interrupts();
    const panel_t *panel = &s_panel;
    scanout_set_oled(panel->oled_shown);
    view->page = panel->page;
    view->pages = PANEL_PAGES;
    view->address = panel->address;
    view->serial_number = panel->serial_number;
    view->link = !panel->address ? 0
                 : (panel->last_poll_us && (int64_t)(now - panel->last_poll_us) < 2000000) ? 2 : 1;
    view->has_temperature = panel->has_temperature;
    view->temperature_deci = (int16_t)(panel->temperature_centi / 10);
    bool down[PANEL_SLOTS];
    char labels[PANEL_SLOTS][17], icon_names[PANEL_SLOTS][17];
    for (int i = 0; i < PANEL_SLOTS; i++) {
        int button = panel_slot_button(panel, i);
        ui_slot_t *slot_view = &view->slot[i];
        down[i] = panel->slot_down[i] || ((panel->held_buttons >> button) & 1); // a field, or the board (palm)
        slot_view->led = panel_slot_led(panel, i, now);
        slot_view->locate = panel->buttons_led_mode == 1;
        memcpy(labels[i], panel->label[button], sizeof labels[i]);
        memcpy(icon_names[i], panel_slot_icon(panel, i), sizeof icon_names[i]);
    }
    restore_interrupts(saved_interrupts);
    for (int i = 0; i < PANEL_SLOTS; i++) {
        // the icon (IconA / IconB by state) in the middle of the button, the Label in its corner
        ui_slot_t *slot_view = &view->slot[i];
        slot_view->icon = icons_find(icon_names[i]);
        panel_to_ascii(slot_view->label, sizeof slot_view->label, labels[i]);
    }
    for (int i = 0; i < PANEL_SLOTS; i++) {
        if (down[i]) {
            s_release_us[i] = now;
            view->slot[i].glow = 255;
        } else {
            uint64_t since_release_us = now - s_release_us[i];
            int glow = since_release_us >= GLOW_FADE_US ? 0 : 255 - (int)(since_release_us * 255 / GLOW_FADE_US);
            view->slot[i].glow = (uint8_t)(glow & ~0x1f); // 8 steps: bounded redraws while fading
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Diagnostics
// ---------------------------------------------------------------------------------------------
static void flush_log(void)
{
    while (s_log_read != s_log_write) {
        const log_entry_t *entry = &s_log[s_log_read % LOG_LINES];
        log_line((char)entry->level, entry->time_ms, "tfbus", "%s", entry->message);
        s_log_read++;
    }
}

static void rs485_stats(uint64_t now)
{
    static uint64_t next_us;
    static uint32_t last_bytes = ~0u;
    if (now < next_us) {
        return;
    }
    next_us = now + 5000000;
    uint32_t bytes = s_rx_bytes;
    if (bytes == last_bytes) {
        return;
    }
    last_bytes = bytes;
    uint8_t last_rx[8];
    for (int i = 0; i < 8; i++) {
        last_rx[i] = s_rx_last[(bytes + i) % 8];
    }
    LOG_INFO("rs485", "rx %lu bytes (%lu errors), frames ok %lu bad %lu, polls %lu, tx %lu (queued %u, armed %d), "
             "addr %u, last rx %02x %02x %02x %02x %02x %02x %02x %02x",
           (unsigned long)bytes, (unsigned long)s_rx_errs, (unsigned long)s_panel.frames_rx,
           (unsigned long)s_panel.frames_bad, (unsigned long)s_panel.polls, (unsigned long)s_tx_frames,
           (unsigned)s_tx_queue_length, s_tx_armed, s_panel.address, last_rx[0], last_rx[1], last_rx[2], last_rx[3],
           last_rx[4], last_rx[5], last_rx[6], last_rx[7]);
}

// Core1 composing an OLED row too late shows the row's previous content for a frame: reported
// (every 5 s at most) so a scan-out timing problem is visible on USB.
static void scanout_stats(uint64_t now)
{
    static uint64_t next_us;
    static uint32_t reported_late_lines;
    if (now < next_us) {
        return;
    }
    next_us = now + 5000000;
    uint32_t late_lines = scanout_late_lines();
    if (late_lines != reported_late_lines) {
        reported_late_lines = late_lines;
        LOG_WARNING("scanout", "%lu OLED rows composed late since boot", (unsigned long)late_lines);
    }
}

// Main loop steps that block it: while one runs, the GT911 is not read, so a tap shorter than the
// step can be missed and the buzzer / panel_tick() timings stretch. The longest step is reported
// (every 5 s at most) when it took LOOP_STALL_REPORT_US or more. "display" includes the intended
// ~ST7701_SLEEP_US wake from blank.
#define LOOP_STALL_REPORT_US 20000
static const char *s_longest_step_name;
static uint64_t s_longest_step_us;

static void loop_step_done(const char *step_name, uint64_t step_start_us)
{
    uint64_t step_duration_us = time_us_64() - step_start_us;
    if (step_duration_us > s_longest_step_us) {
        s_longest_step_us = step_duration_us;
        s_longest_step_name = step_name;
    }
}

static void loop_stats(uint64_t now)
{
    static uint64_t next_us;
    if (now < next_us) {
        return;
    }
    next_us = now + 5000000;
    if (s_longest_step_us >= LOOP_STALL_REPORT_US) {
        LOG_WARNING("loop", "longest step in the last 5 s: %s, %lu ms", s_longest_step_name,
               (unsigned long)(s_longest_step_us / 1000));
    }
    s_longest_step_us = 0;
}

// ---------------------------------------------------------------------------------------------
// IRQ / alarm / core callbacks
// ---------------------------------------------------------------------------------------------
static void rs485_irq(void)
{
    uint8_t bytes[32];
    size_t count = 0;
    while (uart_is_readable(RS485_UART) && count < sizeof bytes) {
        uint32_t data_register = uart_get_hw(RS485_UART)->dr;
        if (data_register & 0xf00) { // framing / parity / break / overrun: wrong baud, A/B swapped, noise
            s_rx_errs++;
        }
        bytes[count++] = (uint8_t)data_register;
        s_rx_last[s_rx_bytes++ % sizeof s_rx_last] = (uint8_t)data_register;
    }
    if (count) {
        panel_rx(&s_panel, bytes, count, time_us_64());
    }
}

static void on_tx(const uint8_t *frame, size_t frame_length, void *context)
{
    (void)context;
    uint32_t saved_interrupts = save_and_disable_interrupts();
    if (s_tx_queue_length + frame_length <= sizeof s_tx_queue) {
        memcpy(s_tx_queue + s_tx_queue_length, frame, frame_length);
        s_tx_queue_length += frame_length;
        s_tx_frames++;
    }
    bool arm_alarm = !s_tx_armed;
    s_tx_armed = true;
    restore_interrupts(saved_interrupts);
    if (arm_alarm && add_alarm_in_us(TX_TURNAROUND_US, tx_alarm, NULL, true) < 0) {
        tx_alarm(0, NULL); // no alarm slot: send now
    }
}

static int64_t tx_alarm(alarm_id_t id, void *user_data)
{
    (void)id, (void)user_data;
    uint32_t saved_interrupts = save_and_disable_interrupts();
    uint8_t frames[sizeof s_tx_queue];
    size_t frames_length = s_tx_queue_length;
    memcpy(frames, s_tx_queue, frames_length);
    s_tx_queue_length = 0;
    s_tx_armed = false;
    restore_interrupts(saved_interrupts);
    uart_write_blocking(RS485_UART, frames, frames_length); // <= 64 bytes, a few FIFO refills at most
    return 0;
}

// The beep's end (buzzer_beep). It does not touch s_beep_alarm: only the main loop writes it, and
// cancelling an alarm that already fired is harmless.
static int64_t buzzer_stop_alarm(alarm_id_t id, void *user_data)
{
    (void)id, (void)user_data;
    buzzer_stop();
    return 0;
}

static void on_log(panel_log_level_t level, const char *message, void *context)
{
    (void)context;
    uint32_t write_index = s_log_write;
    if (write_index - s_log_read >= LOG_LINES) {
        return;
    }
    log_entry_t *entry = &s_log[write_index % LOG_LINES];
    entry->level = level;
    entry->time_ms = (uint32_t)(time_us_64() / 1000);
    strncpy(entry->message, message, sizeof entry->message - 1);
    entry->message[sizeof entry->message - 1] = 0;
    s_log_write = write_index + 1;
}
