// Firmware update from the SD card into the A/B flash partitions (partition_table.json).
#pragma once

#include <stdbool.h>

// After icons_init (it mounts the card), before scanout_start (core1 must not run yet): installs
// 0:/smartpanel.bin into the partition the running firmware is not in, renames it to
// smartpanel.bin.done and reboots into it, on trial. Returns when there is nothing to install or
// the update failed (the running firmware stays; the reason goes to USB).
void firmware_update_from_card(void);
// First thing in boot(), before anything else runs (one core, no DMA): the second trial boot of a
// new firmware (after firmware_update_confirm) keeps it (explicit buy; the bootrom then erases the
// previous one).
void firmware_update_keep(void);
// True while this firmware runs on trial (after an update or a UF2 copy, not kept yet). A failed buy
// stays on trial: the bootrom watchdog (16.7 s from the start) brings the previous firmware back.
bool firmware_update_on_trial(void);
// End of boot(), once the USB serial port is up: what the SD card update found, and the trial state.
void firmware_update_report(void);
// The firmware on trial proved itself (main loop, within the bootrom's 16.7 s): reboots into it to keep
// it (firmware_update_keep). Returns only when that is not possible (false).
bool firmware_update_confirm(void);
