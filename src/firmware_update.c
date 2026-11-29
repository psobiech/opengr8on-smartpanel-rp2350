// Firmware update from the SD card. The flash holds a partition table (partition_table.json,
// written once with build/partition_table.uf2) with two partitions A and B for the firmware; the
// bootrom maps the one it boots to the start of XIP, so the same image runs from either.
//
// firmware_update_from_card: 0:/smartpanel.bin (a copy of build/smartpanel.bin) is written into the
// partition the running firmware is not in and renamed to smartpanel.bin.done (installed once),
// then a flash update reboot starts it. Its image is flagged TBYB (try before you buy,
// PICO_CRT0_IMAGE_TYPE_TBYB): the bootrom boots it on trial, under its watchdog (16.7 s), and boots it
// again only once it is bought. Keeping it takes two trial boots:
//   1. the first runs normally; after FIRMWARE_TRIAL_US of main loop (src/main.c) it proves itself
//      (firmware_update_confirm): a keep marker in a watchdog scratch register, then a flash update
//      reboot into itself;
//   2. the second finds the marker and buys at the very start of boot() (firmware_update_keep): one
//      core, no DMA, interrupts off, the buy run from RAM with XIP off (see explicit_buy_with_xip_off).
// A new firmware that crashes or hangs before is never bought, and the next boot starts the
// previous one again. On the buy the bootrom clears the TBYB flag and erases the first sector of the
// previous firmware, so the new one boots from then on whatever the versions (RP2350 datasheet 5.1.17).
// All flash writes happen before core1 starts.
//
// The RS485 TX pin stays high (bus idle) while the image is written (rs485_release_bus runs first);
// the panel does not answer until the new firmware runs.
#include "firmware_update.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "pico.h" // first: boot/picobin.h needs it
#include "boot/picobin.h"
#include "boot/picoboot_constants.h" // REBOOT2_FLAG_*
#include "f_util.h"
#include "ff.h"
#include "hardware/flash.h"
#include "hardware/structs/watchdog.h"
#include "hardware/sync.h"
#include "log.h"
#include "pico/bootrom.h"

#define UPDATE_PATH             "0:/smartpanel.bin"
#define INSTALLED_PATH          "0:/smartpanel.bin.done"
#define ERASE_CHUNK_BYTES       (64 * 1024) // erased per interrupts-off section (one 64 KB block erase)
#define UF2_FIRST_MAGIC         0x0a324655u // "UF2\n": the .uf2 copied instead of the .bin
#define REBOOT_DELAY_MS         100         // the last USB lines go out
#define KEEP_SCRATCH            0           // watchdog scratch register (the bootrom uses 2..7)
#define KEEP_MARKER             0x4b454550u // "KEEP": the firmware on trial proved itself
#define PARTITION_NUMBER_LSB    24          // rom_get_partition_table_info: partition in the top byte

typedef struct {
    uint32_t offset; // from the start of the flash
    uint32_t size;
} flash_region_t;

// One flash sector: the file goes through it; also the bootrom work area (load_partition_table
// needs 3264 bytes, explicit_buy 4 KB).
static uint32_t s_sector[FLASH_SECTOR_SIZE / sizeof(uint32_t)];
static FIL s_file;
static bool s_on_trial;       // booted on trial, not bought (yet)
static int s_buy_result = BOOTROM_OK; // firmware_update_keep: the buy, if it was tried
// What firmware_update_from_card found, printed by firmware_update_report: it runs ~1 s before the
// USB serial port is up, so its own lines would be lost.
static char s_card_report[128];

static bool other_partition(flash_region_t *partition);
static bool write_image(const flash_region_t *partition);
static bool sector_is_image_start(void);
static int explicit_buy_with_xip_off(void);
static void card_report(const char *format, ...);

void firmware_update_from_card(void)
{
    FRESULT result = f_open(&s_file, UPDATE_PATH, FA_READ);
    if (result != FR_OK) {
        if (result == FR_NOT_ENABLED || result == FR_NOT_READY) { // no volume / the boot mount failed
            card_report("no SD card (or it did not answer)");
        } else if (result == FR_NO_FILE) {
            card_report("no %s on the card", UPDATE_PATH);
        } else {
            card_report("%s: %s", UPDATE_PATH, FRESULT_str(result));
        }
        return;
    }
    flash_region_t target;
    bool written = other_partition(&target) && write_image(&target);
    f_close(&s_file);
    if (!written) {
        return;
    }
    f_unlink(INSTALLED_PATH);
    result = f_rename(UPDATE_PATH, INSTALLED_PATH);
    if (result != FR_OK) {
        // the file would be installed on every boot: the new firmware is not started (on a normal boot
        // the bootrom ignores an image on trial that was never bought)
        card_report("%s not renamed (%s): not started", UPDATE_PATH, FRESULT_str(result));
        return;
    }
    LOG_INFO("update", "%s installed: rebooting into it (on trial)", UPDATE_PATH);
    int reboot_result = rom_reboot(REBOOT2_FLAG_REBOOT_TYPE_FLASH_UPDATE | REBOOT2_FLAG_NO_RETURN_ON_SUCCESS,
                                   REBOOT_DELAY_MS, XIP_BASE + target.offset, 0);
    card_report("%s installed, reboot failed (%d): the new firmware starts after a reset", UPDATE_PATH,
                reboot_result);
}

void firmware_update_keep(void)
{
    uint32_t keep_marker = watchdog_hw->scratch[KEEP_SCRATCH];
    watchdog_hw->scratch[KEEP_SCRATCH] = 0;
    if (rom_get_last_boot_type() != BOOT_TYPE_FLASH_UPDATE) {
        return; // a normal boot: nothing on trial (a flash update boot follows an update or a UF2 copy)
    }
    s_on_trial = true;
    if (keep_marker != KEEP_MARKER) {
        return; // the first trial boot: it has to prove itself
    }
    // Core1 is not started yet and nothing else runs: interrupts off is all the flash write needs
    // (rom_explicit_buy would refuse: its flash_safe_execute wants core1's lockout handler). The buy
    // also stops the trial watchdog (bootrom src/main/arm/varm_launch_image.c).
    uint32_t saved_interrupts = save_and_disable_interrupts();
    s_buy_result = explicit_buy_with_xip_off();
    restore_interrupts(saved_interrupts);
    s_on_trial = s_buy_result != BOOTROM_OK;
}

bool firmware_update_on_trial(void)
{
    return s_on_trial;
}

void firmware_update_report(void)
{
    if (s_card_report[0]) {
        LOG_WARNING("update", "%s", s_card_report);
    }
    if (s_buy_result != BOOTROM_OK) {
        LOG_ERROR("update", "explicit buy failed (%d): the previous firmware starts after a reset", s_buy_result);
    } else if (s_on_trial) {
        LOG_INFO("update", "new firmware on trial: kept after it runs for a while");
    } else if (rom_get_last_boot_type() == BOOT_TYPE_FLASH_UPDATE) {
        LOG_INFO("update", "new firmware kept");
    }
}

bool firmware_update_confirm(void)
{
    if (!s_on_trial || s_buy_result != BOOTROM_OK) {
        return false; // nothing on trial, or the buy failed: the bootrom watchdog brings the previous one back
    }
    boot_info_t boot_info;
    uint32_t flash_update_base = rom_get_boot_info(&boot_info) ? boot_info.reboot_params[0] : 0;
    if (!flash_update_base) {
        LOG_ERROR("update", "flash update base unknown: the new firmware is not kept");
        return false;
    }
    LOG_INFO("update", "new firmware proved itself: rebooting to keep it");
    watchdog_hw->scratch[KEEP_SCRATCH] = KEEP_MARKER;
    int reboot_result = rom_reboot(REBOOT2_FLAG_REBOOT_TYPE_FLASH_UPDATE | REBOOT2_FLAG_NO_RETURN_ON_SUCCESS,
                                   REBOOT_DELAY_MS, flash_update_base, 0);
    watchdog_hw->scratch[KEEP_SCRATCH] = 0;
    LOG_ERROR("update", "reboot failed (%d): the new firmware is not kept", reboot_result);
    return false;
}

// The partition the running firmware is not in (A <-> B). False without the A/B partition table.
static bool other_partition(flash_region_t *partition)
{
    int load_result = rom_load_partition_table((uint8_t *)s_sector, sizeof s_sector, false);
    boot_info_t boot_info;
    if (load_result != BOOTROM_OK || !rom_get_boot_info(&boot_info)) {
        card_report("partition table not loaded (%d)", load_result);
        return false;
    }
    int partition_b = rom_get_b_partition(0);
    int running = boot_info.partition; // the partition this firmware was booted from
    if (partition_b < 0 || (running != 0 && running != partition_b)) {
        card_report("%s: no A/B partitions (install build/partition_table.uf2 once): skipped", UPDATE_PATH);
        return false;
    }
    uint32_t other_number = running == 0 ? (uint32_t)partition_b : 0;
    uint32_t partition_info[3]; // flags returned, location and permissions, flags and permissions
    int info_words = rom_get_partition_table_info(partition_info, 3,
                                                  PT_INFO_PARTITION_LOCATION_AND_FLAGS | PT_INFO_SINGLE_PARTITION |
                                                      (other_number << PARTITION_NUMBER_LSB));
    if (info_words != 3 || !(partition_info[0] & PT_INFO_PARTITION_LOCATION_AND_FLAGS)) {
        card_report("partition %lu: no location (%d)", (unsigned long)other_number, info_words);
        return false;
    }
    uint32_t first_sector = (partition_info[1] & PICOBIN_PARTITION_LOCATION_FIRST_SECTOR_BITS) >>
                            PICOBIN_PARTITION_LOCATION_FIRST_SECTOR_LSB;
    uint32_t last_sector = (partition_info[1] & PICOBIN_PARTITION_LOCATION_LAST_SECTOR_BITS) >>
                           PICOBIN_PARTITION_LOCATION_LAST_SECTOR_LSB;
    partition->offset = first_sector * FLASH_SECTOR_SIZE;
    partition->size = (last_sector + 1 - first_sector) * FLASH_SECTOR_SIZE;
    return true;
}

// The open file into the partition, one sector at a time (the last one padded with 0xff). Nothing
// is erased unless the file fits and starts like an image. Core1 is not running yet (it waits in
// the bootrom), so masking interrupts is all flash_range_* needs; flash_safe_execute would refuse
// (core1 never installs its lockout handler: no flash is written while it runs).
static bool write_image(const flash_region_t *partition)
{
    FSIZE_t image_size = f_size(&s_file);
    if (image_size == 0 || image_size > partition->size) {
        card_report("%s: %lu bytes, the partition holds %lu: skipped", UPDATE_PATH, (unsigned long)image_size,
               (unsigned long)partition->size);
        return false;
    }
    uint32_t written_size = ((uint32_t)image_size + FLASH_SECTOR_SIZE - 1) / FLASH_SECTOR_SIZE * FLASH_SECTOR_SIZE;
    LOG_INFO("update", "%s: %lu bytes into flash 0x%06lx", UPDATE_PATH, (unsigned long)image_size,
             (unsigned long)partition->offset);
    for (uint32_t sector_offset = 0; sector_offset < written_size; sector_offset += FLASH_SECTOR_SIZE) {
        uint32_t expected_length = (uint32_t)image_size - sector_offset;
        if (expected_length > FLASH_SECTOR_SIZE) {
            expected_length = FLASH_SECTOR_SIZE;
        }
        UINT read_length = 0;
        FRESULT result = f_read(&s_file, s_sector, FLASH_SECTOR_SIZE, &read_length);
        if (result != FR_OK || read_length != expected_length) {
            // the partial image has no valid block loop: the bootrom never boots it
            card_report("%s: read failed at %lu (%s)", UPDATE_PATH, (unsigned long)sector_offset,
                   FRESULT_str(result));
            return false;
        }
        memset((uint8_t *)s_sector + read_length, 0xff, FLASH_SECTOR_SIZE - read_length);
        if (sector_offset == 0 && !sector_is_image_start()) {
            card_report("%s: not an RP2350 image (build/smartpanel.bin expected): skipped", UPDATE_PATH);
            return false;
        }
        uint32_t saved_interrupts = save_and_disable_interrupts();
        if (sector_offset % ERASE_CHUNK_BYTES == 0) {
            uint32_t erase_length = written_size - sector_offset;
            flash_range_erase(partition->offset + sector_offset,
                              erase_length < ERASE_CHUNK_BYTES ? erase_length : ERASE_CHUNK_BYTES);
        }
        flash_range_program(partition->offset + sector_offset, (const uint8_t *)s_sector, FLASH_SECTOR_SIZE);
        restore_interrupts(saved_interrupts);
    }
    return true;
}

// The first sector of an image holds the start of its block loop (the bootrom looks there).
static bool sector_is_image_start(void)
{
    if (s_sector[0] == UF2_FIRST_MAGIC) {
        return false;
    }
    for (size_t word = 0; word < FLASH_SECTOR_SIZE / sizeof(uint32_t); word++) {
        if (s_sector[word] == PICOBIN_BLOCK_MARKER_START) {
            return true;
        }
    }
    return false;
}

// The bootrom's explicit_buy (src/main/arm/varm_launch_image.c) reads, erases and programs the
// sector with the TBYB flag through raw flash commands (QMI direct mode), without leaving XIP
// first. Our XIP setup (PICO_EMBED_XIP_SETUP, boot2_w25q080) keeps the flash in continuous read
// mode, where it takes no commands: the buy did nothing and the next fetch from flash hung the chip.
// So it is wrapped like the SDK's flash_range_erase, and runs from RAM: no flash is readable until
// flash_start_xip has set the boot XIP mode again (quad read, PICO_FLASH_SPI_CLKDIV).
static int __no_inline_not_in_flash_func(explicit_buy_with_xip_off)(void)
{
    rom_connect_internal_flash_fn rom_connect_flash =
        (rom_connect_internal_flash_fn)rom_func_lookup_inline(ROM_FUNC_CONNECT_INTERNAL_FLASH);
    rom_flash_exit_xip_fn rom_exit_xip = (rom_flash_exit_xip_fn)rom_func_lookup_inline(ROM_FUNC_FLASH_EXIT_XIP);
    rom_flash_flush_cache_fn rom_flush_cache =
        (rom_flash_flush_cache_fn)rom_func_lookup_inline(ROM_FUNC_FLASH_FLUSH_CACHE);
    rom_explicit_buy_fn rom_buy = (rom_explicit_buy_fn)rom_func_lookup_inline(ROM_FUNC_EXPLICIT_BUY);
    rom_connect_flash();
    rom_exit_xip(); // the flash leaves continuous read mode
    int buy_result = rom_buy((uint8_t *)s_sector, sizeof s_sector);
    rom_flush_cache();
    flash_start_xip();
    return buy_result;
}

static void card_report(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(s_card_report, sizeof s_card_report, format, arguments);
    va_end(arguments);
}
