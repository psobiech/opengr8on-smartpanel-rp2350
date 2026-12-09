// Host tests for the SMART_PANEL_FM_4 emulation core. Every frame the panel sends is also parsed
// with the CLU-side parser of the ESP32 CLU (external/clu-esp32/components/clu_proto), and the expected
// replies come from a real panel on a real CLU ("clu firmware/tfbus_capture_20261014_*.log").
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "panel_core.h"
#include "tfbus_frame.h"

static int failures;

// ---- captured panel output -------------------------------------------------------------------
static char s_tx_hex[4096];
static size_t s_tx_hex_length;
static int s_tx_frames, s_tx_unparsable;

static uint64_t now;

static int replay(const char *path);
static void check(const char *name, int condition);
static void check_tx(const char *name, const char *expected);
static void tx_reset(void);
static void on_tx(const uint8_t *frame, size_t frame_length, void *context);
static void on_log(panel_log_level_t level, const char *message, void *context);
static void frame(panel_t *panel, uint8_t dest, uint8_t type, const uint8_t *payload, size_t payload_length);
static void bus(panel_t *panel, const char *hex);
static void idle_bus(panel_t *panel, uint64_t duration_us);
static void poll(panel_t *panel, uint8_t address);
static size_t unhex(uint8_t *out, const char *hex);
static bool panel_oled_buffer_pixel(const uint8_t *buffer, int x, int y);
static void test_bus_robustness(void);
static void test_unicast_frames(void);
static void test_clu_restart(void);
static void test_press_across_page_change(void);
static void test_button_hold(void);
static void test_negative_temperature(void);
static void test_led_flash_during_flash(void);
static void test_display_commands_wake(void);
static void test_gesture_text_centred(void);
static void test_to_ascii(void);
static void addressed_panel(panel_t *panel);

int main(int argc, char **argv)
{
    if (argc > 1) {
        replay(argv[1]);
        printf("\n%s (%d failures)\n", failures ? "FAILED" : "PASSED", failures);
        return failures ? EXIT_FAILURE : EXIT_SUCCESS;
    }
    static panel_t test_panel = {.transmit = on_tx, .log = on_log};
    panel_t *panel = &test_panel;
    panel_init(panel, 0x0f057b79); // SN of the panel at 0x12 in the real capture
    now = 1000000;

    // ---- discovery (real capture sequence) ----
    tx_reset();
    bus(panel, "aaff0752");              // RESET
    bus(panel, "aaff2a7f");              // SEEK -> ACK
    check_tx("RESET silent, SEEK ack", "aa0001ab ");
    tx_reset();
    bus(panel, "aaff085d");              // DISCOVER while unaddressed -> SN hwType fwType fwApiVer, delayed
    check_tx("DISCOVER: no immediate reply", "");
    idle_bus(panel, 435000);
    check_tx("DISCOVER: still waiting 436 ms later", "");
    idle_bus(panel, 10000);
    check_tx("DISCOVER reply after this SN's 1st-attempt slot (445 ms): SN LE, 03 03 04", "aa0008797b050f030304ae ");
    {
        const uint8_t *payload;
        size_t payload_length;
        tfbus_ident_t ident = {0};
        const uint8_t reply[] = {0xaa, 0x00, 0x08, 0x79, 0x7b, 0x05, 0x0f, 0x03, 0x03, 0x04, 0xae};
        check("CLU parses DISCOVER reply", tfbus_parse_response(reply, sizeof reply, &payload, &payload_length) &&
                                               tfbus_parse_discover(payload, payload_length, &ident) &&
                                               ident.sn == 0x0f057b79 && ident.hw_type == 3 && ident.fw_type == 3 &&
                                               ident.fw_api_ver == 4);
    }
    // 2nd DISCOVER (195 ms slot): another module answers at 100 ms -> ours still goes out at 195 ms
    // (the real CLU addresses every module that answered within its ~1 s window)
    tx_reset();
    bus(panel, "aaff085d");
    idle_bus(panel, 100000);
    frame(panel, 0x00, 0x08, (const uint8_t[]){0x0b, 0xfb, 0x5e, 0x87, 0x15, 0x02, 0x02}, 7);
    idle_bus(panel, 85000);
    check_tx("DISCOVER: another module's reply does not drop ours", "");
    idle_bus(panel, 10000);
    check_tx("DISCOVER: reply in its slot after another module's reply", "aa0008797b050f030304ae ");
    // 3rd DISCOVER (420 ms slot): a frame is arriving when the slot comes -> sent once the bus is idle
    tx_reset();
    bus(panel, "aaff085d");
    idle_bus(panel, 418000);
    panel_rx(panel, (const uint8_t[]){0xaa, 0x00, 0x08, 0x0b}, 4, now);
    idle_bus(panel, 1000);
    check_tx("DISCOVER: no reply while the bus is busy", "");
    panel_rx(panel, (const uint8_t[]){0xfb, 0x5e, 0x87, 0x15, 0x02, 0x02, 0x9e}, 7, now);
    idle_bus(panel, 1000);
    check_tx("DISCOVER: still none within the idle gap", "");
    idle_bus(panel, 2000);
    check_tx("DISCOVER: reply once the bus is idle", "aa0008797b050f030304ae ");
    // 4th DISCOVER (420 ms slot): the master's ADDR_ASSIGN to another module comes first -> dropped
    tx_reset();
    bus(panel, "aaff085d");
    idle_bus(panel, 5000);
    bus(panel, "aaff02b3a9ab1302f7");
    idle_bus(panel, 1000000);
    check_tx("DISCOVER reply dropped: the master sent a frame first", "");
    tx_reset();
    bus(panel, "aaff02b3a9ab1302f7");    // ADDR_ASSIGN other module -> silent
    bus(panel, "aaff02797b050f124d");    // ADDR_ASSIGN 0x0f057b79 -> 0x12, ACK
    check_tx("own ADDR_ASSIGN ack", "aa0001ab ");
    check("address 0x12 taken", panel->address == 0x12);
    tx_reset();
    bus(panel, "aaff085d");              // DISCOVER once addressed: silent
    check_tx("DISCOVER ignored once addressed", "");

    // DISCOVER slots stay clear of a real module's reply (~577 ms) and inside the real CLU's ~1 s window
    {
        static panel_t slot_panel = {.transmit = on_tx};
        panel_init(&slot_panel, 0x0f057b79);
        int misplaced_replies = 0;
        for (int attempt = 0; attempt < 64; attempt++) {
            tx_reset();
            uint64_t discover_us = now;
            bus(&slot_panel, "aaff085d");
            while (s_tx_frames == 0 && now - discover_us < 1000000) {
                idle_bus(&slot_panel, 1000);
            }
            uint64_t reply_delay_ms = (now - discover_us) / 1000;
            if (s_tx_frames == 0 || (reply_delay_ms > 520 && reply_delay_ms < 625) || reply_delay_ms > 880) {
                printf("  attempt %d: reply after %llu ms\n", attempt, (unsigned long long)reply_delay_ms);
                misplaced_replies++;
            }
        }
        check("DISCOVER slots: 20..520 ms or 625..875 ms", misplaced_replies == 0);
    }

    // RX IRQ chunking on the board: FIFO threshold 4 bytes, the tail arrives with the RX timeout
    // ~540 us later. The frame must still be assembled (was dropped as truncated with a 400 us gap).
    tx_reset();
    {
        uint8_t split_frame[7] = {0xaa, 0x12, 0x17, 0x01, 0x00, 0x00, 0};
        split_frame[6] = tfbus_xor(split_frame, 6);
        panel_rx(panel, split_frame, 4, now);
        now += 540;
        panel_rx(panel, split_frame + 4, 3, now);
        now += 1000;
        panel_tick(panel, now);
    }
    check_tx("7-byte frame split 4 + 3 bytes (540 us apart) -> ACK", "aa0001ab ");

    // Main loop reads the clock, then an RX IRQ lands before panel_tick(): the tick's `now` is older
    // than the RX stamp. Must not count as an idle gap (unsigned wrap flushed half frames).
    tx_reset();
    {
        uint8_t split_frame[7] = {0xaa, 0x12, 0x17, 0x01, 0x00, 0x00, 0};
        split_frame[6] = tfbus_xor(split_frame, 6);
        uint64_t loop_now = now;
        panel_rx(panel, split_frame, 4, now + 50);
        panel_tick(panel, loop_now); // older than rx_last_us
        panel_rx(panel, split_frame + 4, 3, now + 540);
        now += 2000;
        panel_tick(panel, now);
    }
    check_tx("panel_tick with a clock older than the last RX keeps the partial frame", "aa0001ab ");

    tx_reset();
    bus(panel, "aa12f9e1");              // VERSION_QUERY: real panel does not answer
    bus(panel, "aa1304bd");              // poll of another panel: silent
    check_tx("VERSION_QUERY and foreign poll unanswered", "");

    // ---- display sleep: ProximityTimeout (default 5000 ms) after the last touch. Display record as the
    // ESP32 CLU driver decodes it: ext 0x80, byte 3 = 1 OnDisplayOn / 0 OnDisplayOff, all else 0 ----
    // discovery above took seconds: the display fell asleep unpolled. Start from a fresh touch; that
    // touch wakes it and queues OnProximityDetect, so drain it with a poll before the checks below.
    panel_display_touch(panel, now);
    uint64_t touch_us = now;
    poll(panel, 0x12);
    tx_reset();
    poll(panel, 0x12);
    idle_bus(panel, touch_us + 4990000 - now);
    poll(panel, 0x12);
    check_tx("display: nothing reported before ProximityTimeout", "aa0001ab aa0001ab ");
    check("display: awake before ProximityTimeout", panel->display_on);
    idle_bus(panel, 20000);
    check("display: asleep after ProximityTimeout without a touch", !panel->display_on);
    tx_reset();
    poll(panel, 0x12);
    poll(panel, 0x12);
    check_tx("display: OnDisplayOff record once, then bare ACK", "aa000e0000000000000000000080000024 aa0001ab ");
    check("display touch: wakes a sleeping display", panel_display_touch(panel, now));
    check("display touch: no wake on an awake display", !panel_display_touch(panel, now));
    tx_reset();
    poll(panel, 0x12);
    poll(panel, 0x12);
    poll(panel, 0x12);
    check_tx("display: a waking touch sends OnDisplayOn, then OnProximityDetect (ext 01), then ACK",
             "aa000e0100000000000000000080000025 aa000e00000000000000000000010000a5 aa0001ab ");
    idle_bus(panel, 5000000);
    tx_reset();
    poll(panel, 0x12);
    check_tx("display: asleep again 5 s after the touch", "aa000e0000000000000000000080000024 ");
    tx_reset();
    frame(panel, 0x12, 0x31, (const uint8_t[22]){0x00}, 22); // SwitchOnDisplay -> TFBUS_CMD 0x00
    poll(panel, 0x12);
    poll(panel, 0x12);
    check_tx("SwitchOnDisplay: ACK, then OnDisplayOn record, no proximity",
             "aa0001ab aa000e0100000000000000000080000025 aa0001ab ");
    frame(panel, 0x12, 0x31, (const uint8_t[22]){0x02, 0xe8, 0x03}, 22); // ProximityTimeout 1000 ms
    idle_bus(panel, 1000000);
    tx_reset();
    poll(panel, 0x12);
    check_tx("ProximityTimeout 1000 ms from the CLU: asleep after 1 s", "aa000e0000000000000000000080000024 ");
    // the display stays asleep (and reported) for the tests below: panel_touch() does not wake it,
    // the CLU init sequence does (SetPageNr)

    // ---- status: sensor frame (temperature in 0.1 C at bytes 7-8) on change, bare ACK otherwise ----
    panel_set_temp(panel, 23.20f);
    tx_reset();
    poll(panel, 0x12);
    poll(panel, 0x12);
    check_tx("poll after ADDR_ASSIGN: sensor frame 23.2 C, then bare ACK",
             "aa000e00000000e800000000000000004c aa0001ab ");
    tx_reset();
    panel_set_temp(panel, 23.25f);       // same 0.1 C step as shown on the screen
    poll(panel, 0x12);
    panel_set_temp(panel, 23.31f);
    poll(panel, 0x12);
    check_tx("temperature: no frame within the same 0.1 C, nor before Sensitivity (1000 ms) has passed",
             "aa0001ab aa0001ab ");
    now += 1000000;
    tx_reset();
    poll(panel, 0x12);
    check_tx("temperature: sensor frame once the period has passed", "aa000e00000000e900000000000000004d ");

    // ---- Sensitivity from the CLU (class frame 0x16 [sensor 00, ms / 100, Threshold x 10 LE16]): 5000 ms ----
    frame(panel, 0x12, 0x16, (const uint8_t[]){0x00, 0x32, 0x01, 0x00}, 4);
    panel_set_temp(panel, 23.20f);
    now += 3900000;
    tx_reset();
    poll(panel, 0x12);
    check_tx("Sensitivity 5000 ms: no temperature report after 4 s", "aa0001ab ");
    now += 1100000;
    tx_reset();
    poll(panel, 0x12);
    check_tx("Sensitivity 5000 ms: reported after 5 s", "aa000e00000000e800000000000000004c ");
    frame(panel, 0x12, 0x16, (const uint8_t[]){0x00, 0x0a, 0x01, 0x00}, 4); // back to 1000 ms
    panel_set_temp(panel, 23.31f);
    now += 5000000;
    poll(panel, 0x12); // 23.3 C reported again for the tests below

    // ---- real CLU init sequence for this panel: everything ACKed, nothing unknown ----
    static const char *init_frames[] = {
        "aa1217010000ae", "aa1230000a000000000000000000000000000000000000000082",
        "aa12300000000000000000000000000000000000000000000088", "aa12300001000000000000000000000000000000000000000089",
        "aa123000037269676874000000000075700000000000000000ee", "aa12300005646f776e0000000000000500000000000000881301",
        "aa1231010500000000000000000000000000000000000000008d", "aa12310288130000000000000000000000000000000000000010",
        "aa12310c01000000000000000000000000000000000000000084", "aa12310d03000000000000000000000000000000000000000087",
        "aa12310e02000000000000000000000000000000000000000085", "aa12311001000000000000000000000000000000000000000098",
        "aa12311100000000000000000000000000000000000000000098", "aa1231140100000000000000000000000000000000000000009c",
        "aa1231150100000000000000000000000000000000000000009d", "aa1231160100000000000000000000000000000000000000009e",
        "aa121600010200ad", "aa1216000a0200a6", "aa121601010a00a4", "aa1216010a0a00af",
        "aa1231120103020000000000000000000000000000000000009b", "aa12311a0c02000000000000000000000000000000000000009d",
        "aa1218000002a2",
    };
    tx_reset();
    uint32_t unknown_before = panel->frames_unknown, bad_before = panel->frames_bad;
    for (size_t i = 0; i < sizeof init_frames / sizeof init_frames[0]; i++) {
        bus(panel, init_frames[i]);
    }
    int acks = 0;
    for (const char *cursor = s_tx_hex; (cursor = strstr(cursor, "aa0001ab ")); cursor++) {
        acks++;
    }
    check("real CLU init frames: all ACKed", acks == (int)(sizeof init_frames / sizeof init_frames[0]));
    check("real CLU init frames: none unknown / malformed",
          panel->frames_unknown == unknown_before && panel->frames_bad == bad_before);
    check("ProximityTimeout 5000 / buzzer on from init", panel->proximity_timeout_ms == 5000 && panel->buzzer_on);
    // init's LED_CMD 18 00 00 02 has mask 0x0000 (LED_CMD byte 0 is a button mask, docs: btn4 = 0x08)
    check("LED_CMD from init with empty mask: no LED change", panel->led[0] == LEDS_OFF);
    tx_reset();
    poll(panel, 0x12);
    check_tx("real CLU init: SetPageNr 1 wakes the display (OnDisplayOn)", "aa000e0100000000000000000080000025 ");
    idle_bus(panel, 5000000);
    tx_reset();
    poll(panel, 0x12);
    check_tx("then asleep again after ProximityTimeout", "aa000e0000000000000000000080000024 ");
    // the display stays asleep for the tests below until the page commands wake it

    // ---- framing: back-to-back frames, split bytes, foreign traffic, garbage ----
    tx_reset();
    {
        uint8_t stream[128];
        size_t stream_length =
            unhex(stream, "13 37 aa0204ac aa000f0300010100010101000202106709d9 aa1204bc aa05f0080116030000032969 aa1204bc");
        for (size_t i = 0; i < stream_length; i++) { // byte by byte, no gaps
            panel_rx(panel, stream + i, 1, now);
            now += 87;
        }
        now += 1000;
        panel_tick(panel, now);
    }
    check("byte stream with foreign frames: two polls answered", s_tx_frames == 2);
    tx_reset();
    bus(panel, "aa1204bd");              // bad XOR
    check_tx("bad XOR ignored", "");

    // ---- touch: one Value change per poll in the state frame (changed mask, Value mask, temp) ----
    // state frame: aa 00 0e | changed LE16 | values LE16 | temp 23.3 C (e9 00) | 0 x7 | xor
    tx_reset();
    panel_touch(panel, 2, true, now);    // bottom-left = button 2
    now += 200000;
    panel_touch(panel, 2, false, now);   // tap shorter than a poll: still 1 then 0
    poll(panel, 0x12);
    poll(panel, 0x12);
    poll(panel, 0x12);
    check_tx("tap on button 2: Value 1, Value 0, then bare ACK",
             "aa000e04000400e900000000000000004d aa000e04000000e9000000000000000049 aa0001ab ");
    {
        const uint8_t *payload;
        size_t payload_length;
        const uint8_t reply[] = {0xaa, 0x00, 0x0e, 0x04, 0x00, 0x04, 0x00, 0xe9, 0x00,
                                 0, 0, 0, 0, 0, 0, 0, 0x4d};
        check("CLU-side framing accepts the state frame", tfbus_parse_response(reply, sizeof reply, &payload, &payload_length));
    }

    tx_reset();
    panel_touch(panel, 0, true, now);
    poll(panel, 0x12);
    now += 2600000;
    poll(panel, 0x12);                   // still held: Value stays 1, nothing new
    panel_touch(panel, 0, false, now);
    poll(panel, 0x12);
    check_tx("hold button 0: Value 1 while held, 0 on release",
             "aa000e01000100e900000000000000004d aa0001ab aa000e01000000e900000000000000004c ");

    // ---- press turned into a swipe: an ordinary release for the CLU ----
    tx_reset();
    panel_touch(panel, 1, true, now);
    now += 100000;
    panel_touch_cancel(panel, 1, now);
    poll(panel, 0x12);
    poll(panel, 0x12);
    check_tx("cancel: Value 1 then 0", "aa000e02000200e900000000000000004d aa000e02000000e900000000000000004f ");
    check("cancel releases the field", !panel->slot_down[1]);

    // ---- button Mode (class 0x17 [mask16, mode]): bistable toggles on press, locked is silent ----
    tx_reset();
    frame(panel, 0x12, 0x17, (const uint8_t[]){0x08, 0x00, BUTTON_MODE_BISTABLE}, 3); // button 3
    check_tx("0x17 button config acked", "aa0001ab ");
    check("0x17 mask 0x0008 mode 1 -> button 3 bistable, others unchanged",
          panel->button_mode[3] == BUTTON_MODE_BISTABLE && panel->button_mode[2] == BUTTON_MODE_MONOSTABLE);
    tx_reset();
    panel_touch(panel, 3, true, now);
    panel_touch(panel, 3, false, now);
    poll(panel, 0x12);
    poll(panel, 0x12);
    check_tx("bistable 1st press: Value 1, kept after release", "aa000e08000800e900000000000000004d aa0001ab ");
    check("bistable ON without LED_CMD: LED green", panel_slot_led(panel, 3, now) == LEDS_GREEN);
    tx_reset();
    panel_touch(panel, 3, true, now);
    panel_touch_cancel(panel, 3, now);
    poll(panel, 0x12);
    poll(panel, 0x12);
    check_tx("bistable 2nd press: Value 0", "aa000e08000000e9000000000000000045 aa0001ab ");
    check("bistable OFF: LED off", panel_slot_led(panel, 3, now) == LEDS_OFF);
    tx_reset();
    panel_touch(panel, 3, true, now);    // on again, then back to monostable: Value dropped
    panel_touch(panel, 3, false, now);
    frame(panel, 0x12, 0x17, (const uint8_t[]){0x08, 0x00, BUTTON_MODE_MONOSTABLE}, 3);
    check("bistable -> monostable drops the toggled Value", !(panel->button_values & 0x0008));
    tx_reset();
    poll(panel, 0x12);
    poll(panel, 0x12);
    poll(panel, 0x12);
    check_tx("Value 1 then 0 reported for button 3",
             "aa000e08000800e900000000000000004d aa000e08000000e9000000000000000045 aa0001ab ");
    frame(panel, 0x12, 0x17, (const uint8_t[]){0x08, 0x00, BUTTON_MODE_LOCKED}, 3);
    tx_reset();
    panel_touch(panel, 3, true, now);
    panel_touch(panel, 3, false, now);
    poll(panel, 0x12);
    check_tx("locked: no Value change", "aa0001ab ");
    frame(panel, 0x12, 0x17, (const uint8_t[]){0x08, 0x00, BUTTON_MODE_MONOSTABLE}, 3);

    // ---- change queue full: the current Values still go out ----
    for (int i = 0; i < PANEL_CHANGE_QUEUE_SIZE / 2 + 1; i++) {
        panel_touch(panel, 2, true, now);
        panel_touch(panel, 2, false, now);
    }
    panel_touch(panel, 2, true, now);    // dropped from the full queue, Value now 1
    for (int i = 0; i < PANEL_CHANGE_QUEUE_SIZE; i++) {
        poll(panel, 0x12);
    }
    tx_reset();
    poll(panel, 0x12);
    poll(panel, 0x12);
    check_tx("queue overflow: Value 1 reported from the current state",
             "aa000e04000400e900000000000000004d aa0001ab ");
    panel_touch(panel, 2, false, now);
    poll(panel, 0x12);

    // ---- gestures: swipe left -> page 2 (slot 0 = button 4), ext flag 08 rides on the next state frame ----
    panel_gesture(panel, PANEL_GESTURE_LEFT, now);
    check("swipe left: next page", panel->page == 2 && panel_slot_button(panel, 0) == 4);
    check("swipe left: \"Left\" on the OLED", panel->oled_mode == OLED_GESTURE);
    panel_tick(panel, now + 999999);
    check("gesture shown for 1 s", panel->oled_mode == OLED_GESTURE);
    panel_tick(panel, now + 1000000);
    check("then back to the buttons", panel->oled_mode == OLED_BUTTONS);
    panel_touch(panel, 0, true, now);
    tx_reset();
    poll(panel, 0x12);
    poll(panel, 0x12);
    check_tx("page 2 slot 0 -> button 4 Value 1, OnGestureLeft (08) once",
             "aa000e10001000e9000000000008000045 aa0001ab ");
    panel_touch(panel, 0, false, now);
    poll(panel, 0x12);
    panel_gesture(panel, PANEL_GESTURE_RIGHT, now);
    check("swipe right: previous page", panel->page == 1);
    tx_reset();
    poll(panel, 0x12);
    check_tx("swipe right: state frame with OnGestureRight (10) alone", "aa000e00000000e900000000001000005d ");
    panel_gesture(panel, PANEL_GESTURE_UP, now);
    check("swipe up: page unchanged", panel->page == 1);
    tx_reset();
    poll(panel, 0x12);
    check_tx("swipe up: OnGestureUp (02)", "aa000e00000000e900000000000200004f ");
    {
        uint8_t gesture_display_off[22] = {0x16, 0};
        frame(panel, 0x12, 0x31, gesture_display_off, sizeof gesture_display_off);
        panel_tick(panel, now + 2000000);
        panel_gesture(panel, PANEL_GESTURE_DOWN, now + 2000000);
        check("GestureDisplayMode 0: not shown", panel->oled_mode == OLED_BUTTONS);
        uint8_t gesture_display_on[22] = {0x16, 1};
        frame(panel, 0x12, 0x31, gesture_display_on, sizeof gesture_display_on);
        poll(panel, 0x12);
    }

    // ---- page commands from the real CLU (capture 2026-11-26): 0x17 next, 0x18 prev, 0x10 [n] PageNr ----
    {
        uint32_t unknown_before = panel->frames_unknown;
        uint8_t next_page_command[22] = {0x17}, previous_page_command[22] = {0x18};
        uint8_t page_number_command[22] = {0x10, 4};
        frame(panel, 0x12, 0x31, next_page_command, sizeof next_page_command);
        check("SetNextPage -> page 2", panel->page == 2 && panel_slot_button(panel, 0) == 4);
        frame(panel, 0x12, 0x31, previous_page_command, sizeof previous_page_command);
        frame(panel, 0x12, 0x31, previous_page_command, sizeof previous_page_command);
        check("SetPrevPage x2 -> wraps to page 4", panel->page == 4);
        frame(panel, 0x12, 0x31, page_number_command, sizeof page_number_command);
        page_number_command[1] = 3;
        frame(panel, 0x12, 0x31, page_number_command, sizeof page_number_command);
        check("SetPageNr 3 -> page 3", panel->page == 3 && panel_slot_button(panel, 0) == 8);
        page_number_command[1] = 0;
        frame(panel, 0x12, 0x31, page_number_command, sizeof page_number_command);
        check("PageNr 0 (init pass 2) -> page kept", panel->page == 3);
        panel->page_control_mode = 0;
        frame(panel, 0x12, 0x31, next_page_command, sizeof next_page_command);
        check("SetNextPage works in PageControlMode Command", panel->page == 4);
        panel->page_control_mode = 1;
        page_number_command[1] = 1;
        frame(panel, 0x12, 0x31, page_number_command, sizeof page_number_command);
        check("page commands: none unknown", panel->frames_unknown == unknown_before && panel->page == 1);
    }

    // ---- SetLabel (real CLU: 0x30 [button, 0x0a, text]): corner label only, OLED untouched ----
    {
        uint8_t label_block[22] = {0x00, 0x0a, 'a', 'a', 'a', 'a'};
        frame(panel, 0x12, 0x30, label_block, sizeof label_block);
        bool oled_lit = false;
        for (int y = 0; y < OLED_H; y++) {
            for (int x = 0; x < OLED_W; x++) {
                oled_lit |= panel_oled_pixel(panel, x, y);
            }
        }
        check("SetLabel: label stored, nothing drawn on the OLED",
              strcmp(panel->label[0], "aaaa") == 0 && !oled_lit);
    }

    // ---- IconA / IconB (0x30 [button, 00 / 01, name]): shown on the button by state, not on the OLED ----
    {
        uint8_t icon_a_block[22] = {0x01, 0x00, 'l', 'a', 'm', 'p', '_', 'o', 'f', 'f'};
        uint8_t icon_b_block[22] = {0x01, 0x01, 'l', 'a', 'm', 'p', '_', 'o', 'n'};
        frame(panel, 0x12, 0x30, icon_a_block, sizeof icon_a_block);
        frame(panel, 0x12, 0x30, icon_b_block, sizeof icon_b_block);
        bool oled_lit = false;
        for (int y = 0; y < OLED_H; y++) {
            for (int x = 0; x < OLED_W; x++) {
                oled_lit |= panel_oled_pixel(panel, x, y);
            }
        }
        check("IconA / IconB stored, nothing drawn on the OLED",
              strcmp(panel->icon_a[1], "lamp_off") == 0 && strcmp(panel->icon_b[1], "lamp_on") == 0 && !oled_lit);
        check("monostable, released: IconA", strcmp(panel_slot_icon(panel, 1), "lamp_off") == 0);
        panel_touch(panel, 1, true, now);
        check("monostable, held (Value 1): still IconA", strcmp(panel_slot_icon(panel, 1), "lamp_off") == 0);
        panel_touch(panel, 1, false, now);
        frame(panel, 0x12, 0x17, (const uint8_t[]){0x02, 0x00, BUTTON_MODE_BISTABLE}, 3); // button 1
        panel_touch(panel, 1, true, now);
        panel_touch(panel, 1, false, now);
        check("bistable ON: IconB", strcmp(panel_slot_icon(panel, 1), "lamp_on") == 0);
        panel_touch(panel, 1, true, now);
        panel_touch(panel, 1, false, now);
        check("bistable OFF: IconA", strcmp(panel_slot_icon(panel, 1), "lamp_off") == 0);
        icon_b_block[2] = 0; // IconB cleared
        frame(panel, 0x12, 0x30, icon_b_block, sizeof icon_b_block);
        panel_touch(panel, 1, true, now);
        panel_touch(panel, 1, false, now);
        check("bistable ON without IconB: IconA", strcmp(panel_slot_icon(panel, 1), "lamp_off") == 0);
        frame(panel, 0x12, 0x17, (const uint8_t[]){0x02, 0x00, BUTTON_MODE_MONOSTABLE}, 3);
        for (int i = 0; i < 8; i++) { // report every queued Value change before the next checks
            poll(panel, 0x12);
        }
        tx_reset();
    }

    // ---- LEDs ----
    frame(panel, 0x12, 0x18, (const uint8_t[]){0x08, 0x00, 0x10}, 3);        // RedLedSwitchOn btn 3 (mask 0x08)
    check("RedLedSwitchOn", panel_slot_led(panel, 3, now) == LEDS_RED);
    frame(panel, 0x12, 0x18, (const uint8_t[]){0x08, 0x00, 0x00}, 3);        // ShowOK btn 3: flash green, then back to red
    check("ShowOK flashes green",
          panel_slot_led(panel, 3, now) == LEDS_GREEN || panel_slot_led(panel, 3, now) == LEDS_OFF);
    now += 2100000;
    panel_tick(panel, now);
    check("ShowOK ends, previous state restored", panel_slot_led(panel, 3, now) == LEDS_RED);
    frame(panel, 0x12, 0x18, (const uint8_t[]){0x08, 0x00, 0x04}, 3);
    check("LedSwitchOff", panel_slot_led(panel, 3, now) == LEDS_OFF);

    // ---- display: PrintText + DRAW (ESP32 CLU driver frames) ----
    {
        uint8_t print_text[22] = {0x0a, 10, 20, 1, 'H', 'i'}, frame_buffer[32];
        size_t frame_length = tfbus_cmd(frame_buffer, sizeof frame_buffer, 0x12, print_text[0], print_text + 1, 21);
        panel_rx(panel, frame_buffer, frame_length, now);
        now += 1000;
        frame_length = tfbus_cmd(frame_buffer, sizeof frame_buffer, 0x12, 0x19, NULL, 0);
        panel_rx(panel, frame_buffer, frame_length, now);
        now += 1000;
        panel_tick(panel, now);
        // 'H' column 0 = 0x7F: pixels (10, 20..26) on, (10, 27) off
        check("PrintText + DRAW -> pixels shown", panel->oled_mode == OLED_FREEDRAW &&
                                                     panel_oled_pixel(panel, 10, 20) &&
                                                     panel_oled_pixel(panel, 10, 26) && !panel_oled_pixel(panel, 10, 27));
        // second line: the first one stays until ClearScreen
        uint8_t second_line[22] = {0x0a, 10, 40, 1, 'H'};
        frame_length = tfbus_cmd(frame_buffer, sizeof frame_buffer, 0x12, second_line[0], second_line + 1, 21);
        panel_rx(panel, frame_buffer, frame_length, now);
        now += 1000;
        frame_length = tfbus_cmd(frame_buffer, sizeof frame_buffer, 0x12, 0x09, NULL, 0); // DisplayContent
        panel_rx(panel, frame_buffer, frame_length, now);
        now += 1000;
        panel_tick(panel, now);
        check("second PrintText + DisplayContent keeps the first line", panel_oled_pixel(panel, 10, 20) &&
                                                               panel_oled_pixel(panel, 10, 40));
        frame_length = tfbus_cmd(frame_buffer, sizeof frame_buffer, 0x12, 0x04, NULL, 0);
        panel_rx(panel, frame_buffer, frame_length, now);
        now += 1000;
        panel_tick(panel, now);
        bool cleared_lit = false;
        for (int y = 0; y < OLED_H; y++) {
            for (int x = 0; x < OLED_W; x++) {
                cleared_lit |= panel_oled_pixel(panel, x, y);
            }
        }
        check("ClearScreen blanks the freedraw screen", !cleared_lit && panel->oled_mode == OLED_FREEDRAW);
        frame_length = tfbus_cmd(frame_buffer, sizeof frame_buffer, 0x12, 0x0a, (const uint8_t[]){0, 0, 2, 'X'}, 4);
        panel_rx(panel, frame_buffer, frame_length, now);
        now += 1100000;
        panel_tick(panel, now);
        check("draw without DisplayContent -> ! TIMEOUT !", panel->oled_mode == OLED_TIMEOUT);

        // BUZZER_BEEP 1000 Hz 100 ms vol 8 (ESP32 driver SetBeep frame)
        uint16_t frequency_hz, duration_ms, volume;
        panel_take_beep(panel, &frequency_hz, &duration_ms, &volume);
        frame_length = tfbus_cmd(frame_buffer, sizeof frame_buffer, 0x12, 0x0f,
                                 (const uint8_t[]){0xe8, 0x03, 100, 0, 8, 0, 0}, 7);
        panel_rx(panel, frame_buffer, frame_length, now);
        now += 1000;
        panel_tick(panel, now);
        check("SetBeep", panel_take_beep(panel, &frequency_hz, &duration_ms, &volume) && frequency_hz == 1000 &&
                             duration_ms == 100 && volume == 8);
        uint8_t buzzer_command[22] = {0x0c, 0};
        frame(panel, 0x12, 0x31, buzzer_command, sizeof buzzer_command); // BuzzerValue 0
        panel_rx(panel, frame_buffer, frame_length, now);
        now += 1000;
        panel_tick(panel, now);
        check("BuzzerValue 0 mutes", !panel_take_beep(panel, &frequency_hz, &duration_ms, &volume));
    }

    // ---- RESET drops the address ----
    bus(panel, "aaff0752");
    tx_reset();
    poll(panel, 0x12);
    check("after RESET: no address, poll unanswered", panel->address == 0 && s_tx_frames == 0);

    test_bus_robustness();
    test_unicast_frames();
    test_clu_restart();
    test_press_across_page_change();
    test_button_hold();
    test_negative_temperature();
    test_led_flash_during_flash();
    test_display_commands_wake();
    test_gesture_text_centred();
    test_to_ascii();

    check("every frame sent parses on the CLU side", s_tx_unparsable == 0);

    printf("\n%s (%d failures)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}

// Noise, broken and unknown frames on the bus: counted, dropped, and the next good frame is
// answered (a module that stops answering after line noise drops off the CLU).
static void test_bus_robustness(void)
{
    static panel_t robust_panel = {.transmit = on_tx};
    panel_t *panel = &robust_panel;
    addressed_panel(panel);

    tx_reset();
    bus(panel, "0102aa1204bc");
    check_tx("noise before the start byte skipped, poll answered", "aa0001ab ");

    tx_reset();
    uint32_t bad_before = panel->frames_bad;
    bus(panel, "aa120400");
    idle_bus(panel, 2000);
    check_tx("bad checksum: no reply", "");
    check("bad checksum: counted", panel->frames_bad == bad_before + 1);
    poll(panel, 0x12);
    check_tx("bad checksum: the next poll answered", "aa0001ab ");

    tx_reset();
    bad_before = panel->frames_bad;
    bus(panel, "aa55aa1204bc");
    idle_bus(panel, 2000);
    check_tx("start byte of a broken frame: resync to the next one inside it", "aa0001ab ");
    check("broken frame counted", panel->frames_bad == bad_before + 1);

    tx_reset();
    bad_before = panel->frames_bad;
    bus(panel, "aa1231000102");
    idle_bus(panel, 2000);
    check_tx("truncated TFBUS_CMD: no reply", "");
    check("truncated frame: counted, buffer cleared", panel->frames_bad == bad_before + 1 && panel->rx_length == 0);

    tx_reset();
    bus(panel, "aa12");
    idle_bus(panel, 2000);
    check("1-2 stray bytes before a gap: dropped", panel->rx_length == 0);
    poll(panel, 0x12);
    check_tx("stray bytes: the next poll answered", "aa0001ab ");

    tx_reset();
    bad_before = panel->frames_bad;
    uint8_t long_burst[41] = {0xaa, 0x12, 0x77};
    panel_rx(panel, long_burst, sizeof long_burst, now);
    check("unknown type longer than the RX buffer: dropped", panel->frames_bad >= bad_before + 1 &&
                                                                panel->rx_length < sizeof panel->rx_buffer);
    idle_bus(panel, 2000);
    check("long burst: buffer cleared on idle", panel->rx_length == 0);
    poll(panel, 0x12);
    check_tx("long burst: the next poll answered", "aa0001ab ");

    tx_reset();
    bad_before = panel->frames_bad;
    uint8_t unknown_burst[36] = {0xaa, 0x12, 0x77};
    unknown_burst[35] = tfbus_xor(unknown_burst, 35);
    panel_rx(panel, unknown_burst, sizeof unknown_burst, now);
    idle_bus(panel, 2000);
    check_tx("unknown type, 36-byte burst ending on idle (> 32): no reply", "");
    check("unknown type, 36-byte burst: counted, buffer cleared", panel->frames_bad == bad_before + 1 &&
                                                                     panel->rx_length == 0);

    // a frame cut by a gap with no tick in between: the next chunk flushes it first
    bad_before = panel->frames_bad;
    panel_rx(panel, (const uint8_t[]){0xaa, 0x12, 0x31, 0x00}, 4, now);
    now += PANEL_GAP_US + 500;
    panel_rx(panel, (const uint8_t[]){0xaa, 0x12, 0x04, 0xbc}, 4, now);
    check("gap inside panel_rx: the cut frame dropped", panel->frames_bad == bad_before + 1);
    check_tx("gap inside panel_rx: the following poll answered", "aa0001ab ");

    tx_reset();
    uint32_t unknown_before = panel->frames_unknown;
    frame(panel, 0x12, 0x77, (const uint8_t[]){0x01}, 1);
    idle_bus(panel, 2000);
    check_tx("unknown frame type (ends on idle): ACK", "aa0001ab ");
    check("unknown frame type: counted", panel->frames_unknown == unknown_before + 1);

    static const struct {
        uint8_t type;
        size_t payload_length;
        const char *name;
    } k_fixed_length_frames[] = {
        {0x09, 1, "type 0x09 (5 bytes): ACK"},
        {0x13, 5, "type 0x13 (9 bytes): ACK"},
        {0xfb, 21, "type 0xfb (25 bytes): ACK"},
        {0x1e, 0, "type 0x1e (4 bytes): ACK"},
        {0xf0, 2, "type 0xf0 (length byte): ACK"},
    };
    for (size_t i = 0; i < sizeof k_fixed_length_frames / sizeof k_fixed_length_frames[0]; i++) {
        uint8_t payload[24] = {0};
        if (k_fixed_length_frames[i].type == 0xf0) {
            payload[0] = 2; // length byte: 4 + 2 bytes
        }
        tx_reset();
        frame(panel, 0x12, k_fixed_length_frames[i].type, payload, k_fixed_length_frames[i].payload_length);
        check_tx(k_fixed_length_frames[i].name, "aa0001ab ");
    }

    tx_reset();
    bus(panel, "aaff0a55");
    check_tx("unknown broadcast: no reply", "");
}

// Unicast frames the panel answers differently from ACK, and settings it rejects.
static void test_unicast_frames(void)
{
    static panel_t unicast_panel = {.transmit = on_tx, .log = on_log};
    panel_t *panel = &unicast_panel;
    addressed_panel(panel);

    tx_reset();
    frame(panel, 0x12, 0xf9, NULL, 0);
    check_tx("VERSION_QUERY: no reply (like the real panel)", "");

    tx_reset();
    frame(panel, 0x12, 0x18, (const uint8_t[]){0x01, 0x00, LED_GREEN}, 3);
    check("LED_CMD green", panel->led[0] == LEDS_GREEN && panel->led[1] == LEDS_OFF);
    frame(panel, 0x12, 0x18, (const uint8_t[]){0x01, 0x00, 0x55}, 3);
    check("LED_CMD unknown command: LED kept", panel->led[0] == LEDS_GREEN);
    check_tx("LED_CMD: ACK either way", "aa0001ab aa0001ab ");

    frame(panel, 0x12, 0x17, (const uint8_t[]){0x01, 0x00, 0x07}, 3);
    check("button mode 7 unknown: mode kept", panel->button_mode[0] == BUTTON_MODE_MONOSTABLE);

    tx_reset();
    uint32_t unknown_before = panel->frames_unknown;
    uint8_t tfbus_command[22] = {0x7e, 1, 2, 3, 4};
    frame(panel, 0x12, 0x31, tfbus_command, sizeof tfbus_command);
    check("unknown TFBUS_CMD: counted, ACK", panel->frames_unknown == unknown_before + 1 &&
                                                 strcmp(s_tx_hex, "aa0001ab ") == 0);

    panel_touch(panel, PANEL_SLOTS, true, now);
    panel_touch(panel, -1, true, now);
    check("touch on a slot outside 0..3: ignored", panel->button_values == 0);

    tx_reset();
    frame(panel, 0x12, 0x07, NULL, 0);
    check_tx("unicast RESET: no reply", "");
    check("unicast RESET: address released", panel->address == 0 && panel->last_poll_us == 0);
    poll(panel, 0x12);
    check_tx("unicast RESET: polls no longer answered", "");
}

// CLU restart: broadcast RESET + ADDR_ASSIGN again. Queued changes from before are dropped, a
// bistable button that is ON is reported again (the CLU starts from all Values 0).
static void test_clu_restart(void)
{
    static panel_t restart_panel = {.transmit = on_tx, .log = on_log};
    panel_t *panel = &restart_panel;
    addressed_panel(panel);
    frame(panel, 0x12, 0x17, (const uint8_t[]){0x01, 0x00, BUTTON_MODE_BISTABLE}, 3);
    panel_touch(panel, 0, true, now);
    panel_touch(panel, 0, false, now);
    poll(panel, 0x12);
    panel_touch(panel, 1, true, now); // monostable tap, not polled before the restart
    panel_touch(panel, 1, false, now);

    tx_reset();
    bus(panel, "aaff2a7f");
    check_tx("SEEK while addressed: no reply", "");

    bus(panel, "aaff0752"); // RESET
    check("RESET: queued changes dropped", panel->change_queue_length == 0);
    tx_reset();
    bus(panel, "aaff02797b050f124d"); // ADDR_ASSIGN 0x0f057b79 -> 0x12
    poll(panel, 0x12);
    poll(panel, 0x12);
    check_tx("re-addressed: bistable ON reported again, the dropped tap not",
             "aa0001ab aa000e01000100000000000000000000a4 aa0001ab ");

    tx_reset();
    frame(panel, 0x12, 0x16, (const uint8_t[]){0x01, 0x32, 0x01, 0x00}, 4); // light sensor, 5000 ms
    check("light Sensitivity: temperature period kept", panel->temperature_period_ms == 1000);
    check_tx("light Sensitivity: ACK", "aa0001ab ");
}

// A press keeps its button when the page changes under the finger: the release goes to it.
static void test_press_across_page_change(void)
{
    static panel_t page_panel = {.transmit = on_tx, .log = on_log};
    panel_t *panel = &page_panel;
    addressed_panel(panel);
    panel_touch(panel, 0, true, now); // page 1 slot 0 = button 0
    uint8_t next_page[22] = {0x17};
    frame(panel, 0x12, 0x31, next_page, sizeof next_page); // SetNextPage
    check("page changed while held", panel->page == 2 && panel_slot_button(panel, 0) == 4);
    panel_touch(panel, 0, false, now);
    check("release after the page change: button 0 released, button 4 untouched", panel->button_values == 0);
    tx_reset();
    poll(panel, 0x12);
    poll(panel, 0x12);
    poll(panel, 0x12);
    check_tx("button 0 Value 1, then 0", "aa000e01000100000000000000000000a4 aa000e01000000000000000000000000a5 aa0001ab ");
}

// A button held wherever it is shown (the board's palm), on any page: a monostable one is 1 until
// the release, a bistable one toggles on the press, a locked one stays; a field still holding it
// keeps it.
static void test_button_hold(void)
{
    static panel_t hold_panel = {.transmit = on_tx, .log = on_log};
    panel_t *panel = &hold_panel;
    addressed_panel(panel);
    panel->page = 2; // button 0 is not shown
    uint16_t frequency_hz, duration_ms, volume;
    panel_take_beep(panel, &frequency_hz, &duration_ms, &volume);
    panel_button_hold(panel, 0, true);
    check("hold: key click", panel_take_beep(panel, &frequency_hz, &duration_ms, &volume) && frequency_hz == 2700);
    check("hold: monostable 1 while held", panel->button_values == 1 && panel->held_buttons == 1);
    uint32_t version = panel->version;
    panel_button_hold(panel, 0, true);
    check("hold: pressed again, nothing",
          panel->version == version && !panel_take_beep(panel, &frequency_hz, &duration_ms, &volume));
    tx_reset();
    poll(panel, 0x12);
    poll(panel, 0x12);
    check_tx("hold on page 2: button 0 Value 1, then nothing while held",
             "aa000e01000100000000000000000000a4 aa0001ab ");
    panel_button_hold(panel, 0, false);
    check("hold: released, back to 0", panel->button_values == 0 && panel->held_buttons == 0);
    tx_reset();
    poll(panel, 0x12);
    check_tx("hold released: button 0 Value 0", "aa000e01000000000000000000000000a5 ");
    version = panel->version;
    panel_button_hold(panel, 0, false);
    check("hold: released again, nothing", panel->version == version);

    panel->page = 1;
    panel_button_hold(panel, 0, true);
    panel_touch(panel, 0, true, now);
    panel_touch(panel, 0, false, now);
    check("hold: a field released while the board holds the button: still 1", panel->button_values == 1);
    panel_touch(panel, 0, true, now);
    panel_button_hold(panel, 0, false);
    check("hold: released while a field still holds it: 1", panel->button_values == 1 && panel->slot_down[0]);
    panel_touch(panel, 0, false, now);
    check("hold: then the field released: 0", panel->button_values == 0);

    panel->button_mode[1] = BUTTON_MODE_BISTABLE;
    panel_button_hold(panel, 1, true);
    panel_button_hold(panel, 1, false);
    check("hold: bistable toggled on, kept on the release", panel->button_values == 2);
    panel_button_hold(panel, 1, true);
    panel_button_hold(panel, 1, false);
    check("hold: bistable toggled off", panel->button_values == 0);
    panel->button_mode[2] = BUTTON_MODE_LOCKED;
    panel_button_hold(panel, 2, true);
    check("hold: locked kept", panel->button_values == 0);
    panel_button_hold(panel, 2, false);

    version = panel->version;
    panel_button_hold(panel, -1, true);
    panel_button_hold(panel, PANEL_BUTTONS, true);
    check("hold: no such button, nothing", panel->version == version && panel->held_buttons == 0);
}

// Temperature in 0.1 C, two's complement LE16.
static void test_negative_temperature(void)
{
    static panel_t cold_panel = {.transmit = on_tx, .log = on_log};
    panel_t *panel = &cold_panel;
    addressed_panel(panel);
    panel_set_temp(panel, -5.3f);
    tx_reset();
    poll(panel, 0x12);
    check_tx("-5.3 C: cb ff", "aa000e00000000cbff0000000000000090 ");
}

// ShowOK during a ShowError flash: after the flash the LED goes back to the state before both.
static void test_led_flash_during_flash(void)
{
    static panel_t led_panel = {.transmit = on_tx, .log = on_log};
    panel_t *panel = &led_panel;
    addressed_panel(panel);
    frame(panel, 0x12, 0x18, (const uint8_t[]){0x01, 0x00, LED_RED}, 3);
    frame(panel, 0x12, 0x18, (const uint8_t[]){0x01, 0x00, LED_SHOW_ERROR}, 3);
    check("ShowError flashes red", panel->led[0] == LEDS_FLASH_RED &&
                                       (panel_slot_led(panel, 0, now) == LEDS_RED || panel_slot_led(panel, 0, now) == LEDS_OFF));
    now += 500000;
    frame(panel, 0x12, 0x18, (const uint8_t[]){0x01, 0x00, LED_SHOW_OK}, 3);
    check("ShowOK during ShowError: flashes green", panel->led[0] == LEDS_FLASH_GREEN);
    now += 2100000;
    panel_tick(panel, now);
    check("both flashes over: red again", panel_slot_led(panel, 0, now) == LEDS_RED);
}

// LED and display commands from the CLU wake a sleeping display like SwitchOnDisplay (OnDisplayOn,
// no OnProximityDetect); settings, gesture icons and commands that change nothing do not.
static void test_display_commands_wake(void)
{
    static panel_t wake_panel = {.transmit = on_tx, .log = on_log};
    panel_t *panel = &wake_panel;
    addressed_panel(panel);
    static const struct {
        const char *name;
        uint8_t type;
        uint8_t payload[22];
        size_t payload_length;
        bool wakes;
    } k_commands[] = {
        {"LED_CMD green", 0x18, {0x01, 0x00, LED_GREEN}, 3, true},
        {"LED_CMD ShowOK", 0x18, {0x01, 0x00, LED_SHOW_OK}, 3, true},
        {"LED_CMD ShowError", 0x18, {0x01, 0x00, LED_SHOW_ERROR}, 3, true},
        {"LED_CMD empty mask", 0x18, {0x00, 0x00, LED_GREEN}, 3, false},
        {"LED_CMD unknown command", 0x18, {0x01, 0x00, 0x55}, 3, false},
        {"PrintText", 0x31, {0x0a, 0, 0, 1, 'X'}, 22, true},
        {"Draw", 0x31, {0x19}, 22, true},
        {"DisplayContent", 0x31, {0x09}, 22, true},
        {"ClearScreen", 0x31, {0x04}, 22, true},
        {"SetNextPage", 0x31, {0x17}, 22, true},
        {"SetPrevPage", 0x31, {0x18}, 22, true},
        {"SetPageNr 2", 0x31, {0x10, 2}, 22, true},
        {"PageNr 0 (init pass 2)", 0x31, {0x10, 0}, 22, false},
        {"SetLabel", 0x30, {0x00, 0x0a, 'a'}, 22, true},
        {"SetLabel unchanged", 0x30, {0x00, 0x0a, 'a'}, 22, false},
        {"IconA", 0x30, {0x00, 0x00, 'x'}, 22, true},
        {"IconB", 0x30, {0x00, 0x01, 'y'}, 22, true},
        {"GestureIconUp", 0x30, {0x00, 0x04, 'u'}, 22, false},
        {"BuzzerValue", 0x31, {0x0c, 1}, 22, false},
        {"GestureDisplayMode", 0x31, {0x16, 1}, 22, false},
        {"BUZZER_BEEP", 0x31, {0x0f, 0xe8, 0x03, 100, 0, 8, 0}, 22, false},
    };
    for (size_t i = 0; i < sizeof k_commands / sizeof k_commands[0]; i++) {
        panel->display_on = false;
        panel->reported_display_on = false;
        frame(panel, 0x12, k_commands[i].type, k_commands[i].payload, k_commands[i].payload_length);
        char name[64];
        snprintf(name, sizeof name, "%s: %s", k_commands[i].name,
                 k_commands[i].wakes ? "wakes the display" : "display kept asleep");
        check(name, panel->display_on == k_commands[i].wakes);
    }

    panel->display_on = false;
    panel->reported_display_on = false;
    frame(panel, 0x12, 0x18, (const uint8_t[]){0x02, 0x00, LED_RED}, 3);
    uint64_t woken_us = panel->display_activity_us;
    tx_reset();
    poll(panel, 0x12);
    poll(panel, 0x12);
    check_tx("woken by LED_CMD: OnDisplayOn, no OnProximityDetect", "aa000e0100000000000000000080000025 aa0001ab ");
    panel_tick(panel, woken_us + 4990000);
    check("woken by LED_CMD: awake until ProximityTimeout", panel->display_on);
    panel_tick(panel, woken_us + 5000000);
    check("woken by LED_CMD: asleep after ProximityTimeout", !panel->display_on);
}

// Gesture icon text centred by its drawn width: a Polish letter is one glyph, not two bytes.
static void test_gesture_text_centred(void)
{
    static panel_t gesture_panel = {.transmit = on_tx, .log = on_log};
    panel_t *panel = &gesture_panel;
    addressed_panel(panel);
    uint8_t icon_up[22] = {0x00, 0x04, 'G', 0xc3, 0xb3, 'r', 'a'}; // GestureIconUp "Góra"
    frame(panel, 0x12, 0x30, icon_up, sizeof icon_up);
    panel_gesture(panel, PANEL_GESTURE_UP, now);
    static uint8_t expected[OLED_W * OLED_H / 8];
    panel_oled_text(expected, 64 - 4 * 12 / 2, 24, 2, "Gora");
    check("\"Góra\" centred as 4 glyphs", memcmp(panel->oled_shown, expected, sizeof expected) == 0);

    uint8_t icon_down[22] = {0x00, 0x05}; // GestureIconDown: 8 Polish letters (16 bytes) + "ab"
    memcpy(icon_down + 2, "\xc5\x81\xc3\xb3\xc5\x81\xc3\xb3\xc5\x81\xc3\xb3\xc5\x81\xc3\xb3", 16);
    frame(panel, 0x12, 0x30, icon_down, sizeof icon_down);
    panel_tick(panel, now + 2000000);
    panel_gesture(panel, PANEL_GESTURE_DOWN, now + 2000000);
    static uint8_t expected_long[OLED_W * OLED_H / 8];
    panel_oled_text(expected_long, 64 - 8 * 12 / 2, 24, 2, "LoLoLoLo");
    check("16-byte UTF-8 gesture name: all 8 glyphs, centred", memcmp(panel->oled_shown, expected_long, sizeof expected_long) == 0);
}

static void test_to_ascii(void)
{
    char ascii[32];
    check("UTF-8 Polish letters lose their diacritics",
          panel_to_ascii(ascii, sizeof ascii, "Łódź ĄĆĘŃŚŹŻ ąćęńśźż") == 20 &&
              strcmp(ascii, "Lodz ACENSZZ acenszz") == 0);
    panel_to_ascii(ascii, sizeof ascii, "21\xc2\xb0" "C 21\xb0" "C");
    check("degree sign (UTF-8 and Latin-1) = 0x7f", strcmp(ascii, "21\x7f" "C 21\x7f" "C") == 0);
    panel_to_ascii(ascii, sizeof ascii, "\xe2\x82\xac \x80 \t");
    check("other characters, lone continuation bytes and controls = '?'", strcmp(ascii, "? ? ?") == 0);
    check("output cut at the buffer size", panel_to_ascii(ascii, 4, "abcdef") == 3 && strcmp(ascii, "abc") == 0);
    panel_to_ascii(ascii, sizeof ascii, "\xc5");
    check("truncated UTF-8 sequence at the end = '?'", strcmp(ascii, "?") == 0);

    static uint8_t size_zero[OLED_W * OLED_H / 8], size_one[OLED_W * OLED_H / 8];
    static uint8_t size_nine[OLED_W * OLED_H / 8], size_three[OLED_W * OLED_H / 8];
    panel_oled_text(size_zero, 0, 0, 0, "Ab");
    panel_oled_text(size_one, 0, 0, 1, "Ab");
    panel_oled_text(size_nine, 0, 0, 9, "Ab");
    panel_oled_text(size_three, 0, 0, 3, "Ab");
    check("font size clamped to 1..3", memcmp(size_zero, size_one, sizeof size_one) == 0 &&
                                           memcmp(size_nine, size_three, sizeof size_three) == 0);
    static uint8_t clipped[OLED_W * OLED_H / 8];
    panel_oled_text(clipped, OLED_W - 3, OLED_H - 3, 3, "WWWW");
    panel_oled_text(clipped, -20, -20, 3, "WWWW");
    // 'W' = 7f 20 18 20 7f. Bottom-right at size 3: column 0 row 0 lights (125..127, 61..63). Top-left,
    // 20 px off both edges: row 6 (y -2..0) of the 2nd 'W' lights column 0 (x -2..0), not column 1 (x 1..3)
    check("text past the OLED edges is clipped, the visible part drawn",
          panel_oled_buffer_pixel(clipped, OLED_W - 1, OLED_H - 1) && panel_oled_buffer_pixel(clipped, 0, 0) &&
              !panel_oled_buffer_pixel(clipped, 1, 0));
}

// Fresh panel at address 0x12, polled by the CLU.
static void addressed_panel(panel_t *panel)
{
    panel_init(panel, 0x0f057b79);
    panel->address = 0x12;
    panel->last_poll_us = now;
    panel->display_activity_us = now + 3600000000ull; // no display sleep (display record) during the test
}

// Replay a whole real bus capture (CLU frames + every module's replies) into a panel with the
// SN of the capture's panel at 0x12: it must answer exactly the frames addressed to it.
static int replay(const char *path)
{
    FILE *file = fopen(path, "r");
    if (!file) {
        printf("cannot open %s\n", path);
        return 1;
    }
    static panel_t replay_panel = {.transmit = on_tx};
    panel_init(&replay_panel, 0x0f057b79);
    char line[512];
    uint64_t time_us = 1000000;
    int frames_to_me = 0, polls_to_me = 0;
    tx_reset();
    int frames = 0;
    while (fgets(line, sizeof line, file)) {
        char *raw = strstr(line, "raw: ");
        if (!raw) {
            continue;
        }
        uint8_t bytes[64];
        size_t count = unhex(bytes, raw + 5);
        if (count >= 4 && bytes[1] == replay_panel.address && replay_panel.address) {
            frames_to_me++;
            polls_to_me += bytes[2] == 0x04;
        }
        panel_rx(&replay_panel, bytes, count, time_us);
        time_us += 600; // inter-frame gap
        panel_tick(&replay_panel, time_us);
        frames++;
        if (s_tx_hex_length > sizeof s_tx_hex - 256) {
            s_tx_hex_length = 0;
        }
    }
    fclose(file);
    printf("     replayed %d frames: %d to the panel (%d polls), panel sent %d, bad %u, unknown %u\n", frames,
           frames_to_me, polls_to_me, s_tx_frames, replay_panel.frames_bad, replay_panel.frames_unknown);
    check("replay: addressed by the capture's ADDR_ASSIGN", replay_panel.address == 0x12 || frames_to_me > 0);
    check("replay: one reply per frame addressed to the panel (+ SEEK/ADDR_ASSIGN acks)",
          s_tx_frames >= frames_to_me && s_tx_frames <= frames_to_me + 4);
    check("replay: no unknown frame types", replay_panel.frames_unknown == 0);
    check("replay: every reply parses on the CLU side", s_tx_unparsable == 0);
    return 0;
}

static void check(const char *name, int condition)
{
    printf("%s %s\n", condition ? "ok  " : "FAIL", name);
    failures += !condition;
}

static void check_tx(const char *name, const char *expected)
{
    int matches = strcmp(s_tx_hex, expected) == 0;
    check(name, matches);
    if (!matches) {
        printf("  got  %s\n  want %s\n", s_tx_hex, expected);
    }
}

static void tx_reset(void)
{
    s_tx_hex_length = 0;
    s_tx_hex[0] = 0;
    s_tx_frames = 0;
}

static void on_tx(const uint8_t *frame, size_t frame_length, void *context)
{
    (void)context;
    for (size_t i = 0; i < frame_length; i++) {
        s_tx_hex_length += sprintf(s_tx_hex + s_tx_hex_length, "%02x", frame[i]);
    }
    s_tx_hex[s_tx_hex_length++] = ' ';
    s_tx_hex[s_tx_hex_length] = 0;
    s_tx_frames++;
    // what the CLU sees: its streaming parser + response validation. Like drv_smart_panel_fm4.c
    // on_status, a 13-byte payload is the positional state frame, anything else must be TLV.
    enum { STATE_FRAME_PAYLOAD_LENGTH = 13 };
    const uint8_t *payload;
    size_t payload_length;
    tfbus_ident_t ident;
    if (!tfbus_parse_response(frame, frame_length, &payload, &payload_length) ||
        (payload_length && payload_length != STATE_FRAME_PAYLOAD_LENGTH &&
         tfbus_parse_tlv(payload, payload_length, (tfbus_tlv_t[8]){0}, 8) < 0 &&
         !(tfbus_parse_discover(payload, payload_length, &ident) && ident.hw_type == PANEL_HW_TYPE))) {
        s_tx_unparsable++;
    }
}

static void on_log(panel_log_level_t level, const char *message, void *context)
{
    (void)context;
    printf("     log: %c %s\n", (char)level, message);
}

static void frame(panel_t *panel, uint8_t dest, uint8_t type, const uint8_t *payload, size_t payload_length)
{
    uint8_t frame_buffer[32];
    size_t frame_length = tfbus_build(frame_buffer, sizeof frame_buffer, dest, type, payload, payload_length);
    panel_rx(panel, frame_buffer, frame_length, now);
    now += 1000;
    panel_tick(panel, now);
}

// CLU frame on the bus, followed by an idle gap
static void bus(panel_t *panel, const char *hex)
{
    uint8_t bytes[64];
    size_t count = unhex(bytes, hex);
    panel_rx(panel, bytes, count, now);
    now += 1000;
    panel_tick(panel, now);
}

// Quiet bus for duration_us, with the main loop ticking every 1 ms
static void idle_bus(panel_t *panel, uint64_t duration_us)
{
    for (uint64_t end_us = now + duration_us; now < end_us;) {
        now += 1000;
        panel_tick(panel, now);
    }
}

static void poll(panel_t *panel, uint8_t address)
{
    uint8_t poll_frame[4] = {0xaa, address, 0x04, 0};
    poll_frame[3] = tfbus_xor(poll_frame, 3);
    panel_rx(panel, poll_frame, 4, now);
    now += 1000;
    panel_tick(panel, now);
}

static size_t unhex(uint8_t *out, const char *hex)
{
    size_t count = 0;
    for (; hex[0] && hex[1]; hex += 2) {
        if (*hex == ' ') {
            hex--;
            continue;
        }
        unsigned byte_value;
        sscanf(hex, "%2x", &byte_value);
        out[count++] = (uint8_t)byte_value;
    }
    return count;
}

// Pixel of a 1 bpp OLED buffer (row-major, MSB = leftmost), like panel_oled_pixel
static bool panel_oled_buffer_pixel(const uint8_t *buffer, int x, int y)
{
    return (buffer[y * (OLED_W / 8) + x / 8] >> (7 - (x & 7))) & 1;
}
