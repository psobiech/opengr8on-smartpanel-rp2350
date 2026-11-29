// Host tests for the SD card firmware update (src/firmware_update.c, included: its functions are
// static). The flash (two 128 KB partitions A and B), the bootrom calls and FatFS (one file) are
// fakes. Covered: the image written into the partition the firmware does not run from (A -> B,
// B -> A), padding, 64 KB erase chunks, flash writes only with interrupts off, the file renamed
// before the flash update reboot, every refusal (no card / file, no A/B partition table, too large,
// not an image, a .uf2, read error, rename error) and keeping a new firmware: the keep marker and
// the reboot after it proved itself, then the explicit buy at the start of the next boot.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "../../src/firmware_update.c"

static int failures;

// ---- fake flash and partition table ---------------------------------------------------------
#define PARTITION_A_OFFSET 0x2000u
#define PARTITION_B_OFFSET 0x22000u
#define PARTITION_SIZE     0x20000u
#define FAKE_FLASH_BYTES   (PARTITION_B_OFFSET + PARTITION_SIZE)
#define OLD_CONTENT        0x5a // flash content before a test

static uint8_t g_flash[FAKE_FLASH_BYTES];
static int g_erases, g_programs, g_flash_writes_with_interrupts_on;
static int g_interrupts_disabled_depth;
static int g_load_result;                  // rom_load_partition_table
static bool g_has_ab_partitions;           // rom_get_b_partition
static int8_t g_running_partition;         // boot_info.partition
static int g_partition_info_words;         // rom_get_partition_table_info: words returned
static int g_last_boot_type;
static int g_buy_result, g_buys;
static char g_flash_calls[128]; // the buy's flash call order
static int g_buys_with_interrupts_on;
static int g_xip_restores, g_xip_restores_with_interrupts_on;
static int g_buys_at_xip_restore;
static uint32_t g_flash_update_base; // boot_info.reboot_params[0]
watchdog_hw_t g_fake_watchdog_hw;
static int g_reboots;
static uint32_t g_reboot_flags, g_reboot_delay_ms, g_reboot_address;
static uint32_t g_keep_marker_at_reboot;

// ---- fake card: one file ----------------------------------------------------------------------
static uint8_t g_file_data[PARTITION_SIZE + 1];
static size_t g_file_size;
static FRESULT g_open_result;
static FSIZE_t g_read_fails_at; // f_read starting at this position fails (0: never)
static FRESULT g_rename_result;
static bool g_renamed, g_unlinked_installed, g_file_closed;

static void test_nothing_to_install(void);
static void test_update_from_a(void);
static void test_update_from_b(void);
static void test_refused_files(void);
static void test_no_ab_partitions(void);
static void test_read_and_rename_errors(void);
static void test_confirm(void);
static void check(const char *name, int condition);
static void reset(void);
static void record_flash_call(const char *call_name);
static void put_image(size_t image_size);
static bool flash_holds_file(uint32_t partition_offset);
static bool flash_is(uint32_t offset, size_t length, uint8_t value);

int main(void)
{
    test_nothing_to_install();
    test_update_from_a();
    test_update_from_b();
    test_refused_files();
    test_no_ab_partitions();
    test_read_and_rename_errors();
    test_confirm();
    check("interrupts restored after every flash write", g_interrupts_disabled_depth == 0);
    printf("\n%s (%d failures)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}

// ---- tests -----------------------------------------------------------------------------------
static void test_nothing_to_install(void)
{
    reset();
    g_open_result = FR_NOT_ENABLED;
    firmware_update_from_card();
    check("no card: nothing erased, no reboot", g_erases == 0 && g_reboots == 0);
    check("no card: reported at the end of boot", strcmp(s_card_report, "no SD card (or it did not answer)") == 0);
    reset();
    g_open_result = FR_NOT_READY; // the boot mount failed: FatFS tries again and fails the same way
    firmware_update_from_card();
    check("card not answering: reported as no card", strcmp(s_card_report, "no SD card (or it did not answer)") == 0);
    reset();
    g_open_result = FR_NO_FILE;
    firmware_update_from_card();
    check("no smartpanel.bin: nothing erased, no reboot", g_erases == 0 && g_reboots == 0 && !g_renamed);
    check("no smartpanel.bin: reported", strcmp(s_card_report, "no 0:/smartpanel.bin on the card") == 0);
    reset();
    g_open_result = FR_DISK_ERR;
    firmware_update_from_card();
    check("card error: nothing erased, no reboot", g_erases == 0 && g_reboots == 0);
}

static void test_update_from_a(void)
{
    reset();
    g_running_partition = 0;
    put_image(10000);
    firmware_update_from_card();
    check("from A: the image in B", flash_holds_file(PARTITION_B_OFFSET));
    check("from A: last sector padded with 0xff", flash_is(PARTITION_B_OFFSET + 10000, 12288 - 10000, 0xff));
    check("from A: only the sectors the image needs erased",
          g_erases == 1 && flash_is(PARTITION_B_OFFSET + 12288, PARTITION_SIZE - 12288, OLD_CONTENT));
    check("from A: A (the running firmware) untouched", flash_is(PARTITION_A_OFFSET, PARTITION_SIZE, OLD_CONTENT));
    check("from A: flash written with interrupts off only", g_programs == 3 && g_flash_writes_with_interrupts_on == 0);
    check("from A: file closed, an old smartpanel.bin.done removed, the file renamed",
          g_file_closed && g_unlinked_installed && g_renamed);
    check("from A: flash update reboot into B",
          g_reboots == 1 && g_reboot_flags == (REBOOT2_FLAG_REBOOT_TYPE_FLASH_UPDATE | REBOOT2_FLAG_NO_RETURN_ON_SUCCESS) &&
              g_reboot_address == XIP_BASE + PARTITION_B_OFFSET && g_reboot_delay_ms == REBOOT_DELAY_MS);
}

static void test_update_from_b(void)
{
    reset();
    g_running_partition = 1;
    put_image(70000); // 18 sectors: one 64 KB erase chunk and one of 8 KB
    firmware_update_from_card();
    check("from B: the image in A", flash_holds_file(PARTITION_A_OFFSET));
    check("from B: erased in 64 KB chunks", g_erases == 2 && g_programs == 18);
    check("from B: the rest of A untouched", flash_is(PARTITION_A_OFFSET + 73728, PARTITION_SIZE - 73728, OLD_CONTENT));
    check("from B: B (the running firmware) untouched", flash_is(PARTITION_B_OFFSET, PARTITION_SIZE, OLD_CONTENT));
    check("from B: flash update reboot into A", g_reboots == 1 && g_reboot_address == XIP_BASE + PARTITION_A_OFFSET);

    reset();
    g_running_partition = 1;
    put_image(PARTITION_SIZE);
    firmware_update_from_card();
    check("image as large as the partition: installed", flash_holds_file(PARTITION_A_OFFSET) && g_reboots == 1);
}

static void test_refused_files(void)
{
    reset();
    put_image(PARTITION_SIZE + 1);
    firmware_update_from_card();
    check("larger than the partition: nothing erased, not renamed", g_erases == 0 && !g_renamed && g_reboots == 0);
    reset();
    put_image(0);
    firmware_update_from_card();
    check("empty file: nothing erased", g_erases == 0 && g_reboots == 0);
    reset();
    put_image(10000);
    memset(g_file_data, 0, 4096); // no block marker in the first sector
    firmware_update_from_card();
    check("not an image: nothing erased, not renamed", g_erases == 0 && !g_renamed && g_reboots == 0 && g_file_closed);
    check("not an image: reported", strstr(s_card_report, "not an RP2350 image") != NULL);
    reset();
    put_image(10000);
    memcpy(g_file_data, "UF2\n", 4); // a .uf2 holds the image's bytes, block marker included
    firmware_update_from_card();
    check("a .uf2: nothing erased", g_erases == 0 && g_reboots == 0);
}

static void test_no_ab_partitions(void)
{
    reset();
    g_has_ab_partitions = false;
    put_image(10000);
    firmware_update_from_card();
    check("no A/B partition table: nothing erased, not renamed", g_erases == 0 && !g_renamed && g_reboots == 0);
    check("no A/B partition table: reported", strstr(s_card_report, "no A/B partitions") != NULL);
    reset();
    g_running_partition = -1; // booted without a partition
    put_image(10000);
    firmware_update_from_card();
    check("firmware not in a partition: nothing erased", g_erases == 0 && g_reboots == 0);
    reset();
    g_load_result = -4;
    put_image(10000);
    firmware_update_from_card();
    check("partition table not loaded: nothing erased", g_erases == 0 && g_reboots == 0);
    reset();
    g_partition_info_words = -17;
    put_image(10000);
    firmware_update_from_card();
    check("no location for the other partition: nothing erased", g_erases == 0 && g_reboots == 0);
}

static void test_read_and_rename_errors(void)
{
    reset();
    put_image(10000);
    g_read_fails_at = 4096;
    firmware_update_from_card();
    check("read error: stopped (a partial image, no block loop end), not renamed, no reboot",
          g_programs == 1 && !g_renamed && g_reboots == 0 && g_file_closed);
    reset();
    put_image(10000);
    g_rename_result = FR_WRITE_PROTECTED;
    firmware_update_from_card();
    check("not renamed (installed on every boot): no reboot", flash_holds_file(PARTITION_B_OFFSET) && g_reboots == 0);
}

// Keeping a new firmware: the first trial boot proves itself and reboots with the keep marker, the
// second one buys at the start of boot().
static void test_confirm(void)
{
    reset();
    g_last_boot_type = BOOT_TYPE_NORMAL;
    g_fake_watchdog_hw.scratch[KEEP_SCRATCH] = KEEP_MARKER; // stale
    firmware_update_keep();
    check("normal boot: not on trial, no buy, a stale keep marker cleared",
          !firmware_update_on_trial() && g_buys == 0 && g_fake_watchdog_hw.scratch[KEEP_SCRATCH] == 0);
    check("normal boot: nothing to confirm", !firmware_update_confirm() && g_reboots == 0);

    reset();
    g_last_boot_type = BOOT_TYPE_FLASH_UPDATE;
    firmware_update_keep();
    check("first trial boot: on trial, not bought yet", firmware_update_on_trial() && g_buys == 0);
    firmware_update_confirm();
    check("proved itself: keep marker set, flash update reboot into itself",
          g_keep_marker_at_reboot == KEEP_MARKER && g_reboots == 1 &&
              g_reboot_flags == (REBOOT2_FLAG_REBOOT_TYPE_FLASH_UPDATE | REBOOT2_FLAG_NO_RETURN_ON_SUCCESS) &&
              g_reboot_address == XIP_BASE + PARTITION_B_OFFSET);

    check("reboot returned (failed): keep marker cleared", g_fake_watchdog_hw.scratch[KEEP_SCRATCH] == 0);
    // the second trial boot (the marker survives the watchdog reboot)
    g_fake_watchdog_hw.scratch[KEEP_SCRATCH] = g_keep_marker_at_reboot;
    g_reboots = 0;
    firmware_update_keep();
    check("second trial boot: bought with interrupts off, marker cleared",
          g_buys == 1 && g_buys_with_interrupts_on == 0 && g_fake_watchdog_hw.scratch[KEEP_SCRATCH] == 0);
    check("second trial boot: the flash leaves continuous read mode before the buy, boot XIP mode after",
          strcmp(g_flash_calls, "connect; exit_xip; buy; flush_cache; start_xip; ") == 0);
    check("second trial boot: XIP mode restored after the buy, interrupts off",
          g_xip_restores == 1 && g_buys_at_xip_restore == 1 && g_xip_restores_with_interrupts_on == 0);
    check("second trial boot: kept (normal status dot)", !firmware_update_on_trial());
    check("kept: no further reboot", !firmware_update_confirm() && g_reboots == 0);
    check("kept: no flash written by the firmware (the bootrom erases the previous one)",
          g_erases == 0 && g_programs == 0);

    reset();
    g_last_boot_type = BOOT_TYPE_FLASH_UPDATE;
    g_fake_watchdog_hw.scratch[KEEP_SCRATCH] = KEEP_MARKER;
    g_buy_result = -4;
    firmware_update_keep();
    check("buy failed: still on trial, XIP mode restored all the same",
          firmware_update_on_trial() && g_buys == 1 && g_xip_restores == 1);
    check("buy failed: no reboot loop (the bootrom watchdog brings the previous firmware back)",
          !firmware_update_confirm() && g_reboots == 0);

    reset();
    g_last_boot_type = BOOT_TYPE_FLASH_UPDATE;
    g_flash_update_base = 0;
    firmware_update_keep();
    check("flash update base unknown: not rebooted, no marker",
          !firmware_update_confirm() && g_reboots == 0 && g_fake_watchdog_hw.scratch[KEEP_SCRATCH] == 0);
}

// ---- helpers ---------------------------------------------------------------------------------
static void check(const char *name, int condition)
{
    printf("%s %s\n", condition ? "ok  " : "FAIL", name);
    failures += !condition;
}

static void reset(void)
{
    memset(g_flash, OLD_CONTENT, sizeof g_flash);
    g_erases = g_programs = g_flash_writes_with_interrupts_on = 0;
    g_load_result = BOOTROM_OK;
    g_has_ab_partitions = true;
    g_running_partition = 0;
    g_partition_info_words = 3;
    g_last_boot_type = BOOT_TYPE_NORMAL;
    g_buy_result = BOOTROM_OK;
    g_buys = 0;
    g_flash_calls[0] = 0;
    g_buys_with_interrupts_on = 0;
    g_xip_restores = g_xip_restores_with_interrupts_on = g_buys_at_xip_restore = 0;
    g_flash_update_base = XIP_BASE + PARTITION_B_OFFSET;
    g_fake_watchdog_hw.scratch[KEEP_SCRATCH] = 0;
    s_on_trial = false;
    s_buy_result = BOOTROM_OK;
    s_card_report[0] = 0;
    g_reboots = 0;
    g_reboot_flags = g_reboot_delay_ms = g_reboot_address = g_keep_marker_at_reboot = 0;
    g_file_size = 0;
    g_open_result = FR_OK;
    g_read_fails_at = 0;
    g_rename_result = FR_OK;
    g_renamed = g_unlinked_installed = g_file_closed = false;
}

// An image of image_size bytes: a pattern with a block marker in its first sector.
static void put_image(size_t image_size)
{
    for (size_t i = 0; i < image_size; i++) {
        g_file_data[i] = (uint8_t)(i * 7 + 1);
    }
    uint32_t marker = PICOBIN_BLOCK_MARKER_START;
    if (image_size >= 0x104) {
        memcpy(g_file_data + 0x100, &marker, sizeof marker);
    }
    g_file_size = image_size;
}

static bool flash_holds_file(uint32_t partition_offset)
{
    return memcmp(g_flash + partition_offset, g_file_data, g_file_size) == 0;
}

static bool flash_is(uint32_t offset, size_t length, uint8_t value)
{
    for (size_t i = 0; i < length; i++) {
        if (g_flash[offset + i] != value) {
            return false;
        }
    }
    return true;
}

// ---- fakes: flash, bootrom -------------------------------------------------------------------
uint32_t save_and_disable_interrupts(void)
{
    g_interrupts_disabled_depth++;
    return 0;
}

void restore_interrupts(uint32_t status)
{
    (void)status;
    g_interrupts_disabled_depth--;
}

void flash_range_erase(uint32_t flash_offs, size_t count)
{
    g_erases++;
    g_flash_writes_with_interrupts_on += g_interrupts_disabled_depth == 0;
    if (flash_offs % FLASH_SECTOR_SIZE || count % FLASH_SECTOR_SIZE || flash_offs + count > sizeof g_flash) {
        printf("FAIL flash_range_erase 0x%x +0x%zx: not sector aligned or outside the flash\n", flash_offs, count);
        exit(EXIT_FAILURE);
    }
    memset(g_flash + flash_offs, 0xff, count);
}

void flash_range_program(uint32_t flash_offs, const uint8_t *data, size_t count)
{
    g_programs++;
    g_flash_writes_with_interrupts_on += g_interrupts_disabled_depth == 0;
    if (flash_offs % 256 || count % 256 || flash_offs + count > sizeof g_flash ||
        !flash_is(flash_offs, count, 0xff)) {
        printf("FAIL flash_range_program 0x%x +0x%zx: not page aligned, outside the flash or not erased\n",
               flash_offs, count);
        exit(EXIT_FAILURE);
    }
    memcpy(g_flash + flash_offs, data, count);
}

void flash_start_xip(void)
{
    record_flash_call("start_xip");
    g_xip_restores++;
    g_xip_restores_with_interrupts_on += g_interrupts_disabled_depth == 0;
    g_buys_at_xip_restore = g_buys;
}

static void record_flash_call(const char *call_name)
{
    size_t length = strlen(g_flash_calls);
    snprintf(g_flash_calls + length, sizeof g_flash_calls - length, "%s; ", call_name);
}

static void fake_connect_internal_flash(void)
{
    record_flash_call("connect");
}

static void fake_flash_exit_xip(void)
{
    record_flash_call("exit_xip");
}

static void fake_flash_flush_cache(void)
{
    record_flash_call("flush_cache");
}

int rom_reboot(uint32_t flags, uint32_t delay_ms, uint32_t p0, uint32_t p1)
{
    (void)p1;
    g_reboots++;
    g_reboot_flags = flags;
    g_reboot_delay_ms = delay_ms;
    g_reboot_address = p0;
    g_keep_marker_at_reboot = g_fake_watchdog_hw.scratch[KEEP_SCRATCH];
    return BOOTROM_OK; // the real one does not return (REBOOT2_FLAG_NO_RETURN_ON_SUCCESS)
}

static int fake_explicit_buy(uint8_t *buffer, uint32_t buffer_size)
{
    g_buys++;
    g_buys_with_interrupts_on += g_interrupts_disabled_depth == 0;
    record_flash_call("buy");
    return buffer && buffer_size >= 4096 ? g_buy_result : -4;
}

void *rom_func_lookup_inline(uint32_t code)
{
    switch (code) {
    case ROM_FUNC_EXPLICIT_BUY:
        return (void *)fake_explicit_buy;
    case ROM_FUNC_CONNECT_INTERNAL_FLASH:
        return (void *)fake_connect_internal_flash;
    case ROM_FUNC_FLASH_EXIT_XIP:
        return (void *)fake_flash_exit_xip;
    case ROM_FUNC_FLASH_FLUSH_CACHE:
        return (void *)fake_flash_flush_cache;
    default:
        return NULL;
    }
}

int rom_load_partition_table(uint8_t *workarea_base, uint32_t workarea_size, bool force_reload)
{
    (void)force_reload;
    return workarea_base && workarea_size >= 3264 ? g_load_result : -4;
}

int rom_get_boot_info(boot_info_t *info)
{
    memset(info, 0, sizeof *info);
    info->partition = g_running_partition;
    info->reboot_params[0] = g_flash_update_base;
    return true;
}

int rom_get_b_partition(uint pi_a)
{
    return g_has_ab_partitions && pi_a == 0 ? 1 : -17;
}

int rom_get_partition_table_info(uint32_t *out_buffer, uint32_t out_buffer_word_size, uint32_t partition_and_flags)
{
    uint32_t partition = partition_and_flags >> PARTITION_NUMBER_LSB;
    uint32_t flags = partition_and_flags & 0xffffu;
    if (g_partition_info_words != 3 || out_buffer_word_size < 3 ||
        flags != (PT_INFO_PARTITION_LOCATION_AND_FLAGS | PT_INFO_SINGLE_PARTITION) || partition > 1) {
        return g_partition_info_words != 3 ? g_partition_info_words : -4;
    }
    uint32_t first_sector = (partition ? PARTITION_B_OFFSET : PARTITION_A_OFFSET) / FLASH_SECTOR_SIZE;
    uint32_t last_sector = first_sector + PARTITION_SIZE / FLASH_SECTOR_SIZE - 1;
    out_buffer[0] = PT_INFO_PARTITION_LOCATION_AND_FLAGS;
    out_buffer[1] = (first_sector << PICOBIN_PARTITION_LOCATION_FIRST_SECTOR_LSB) |
                    (last_sector << PICOBIN_PARTITION_LOCATION_LAST_SECTOR_LSB);
    out_buffer[2] = 0;
    return 3;
}

int rom_get_last_boot_type(void)
{
    return g_last_boot_type;
}

// ---- fakes: FatFS ----------------------------------------------------------------------------
FRESULT f_open(FIL *file, const char *path, BYTE mode)
{
    (void)mode;
    if (g_open_result != FR_OK) {
        return g_open_result;
    }
    if (strcmp(path, UPDATE_PATH) || g_renamed) {
        return FR_NO_FILE;
    }
    file->data = g_file_data;
    file->size = g_file_size;
    file->position = 0;
    g_file_closed = false;
    return FR_OK;
}

FRESULT f_read(FIL *file, void *buffer, UINT bytes_to_read, UINT *bytes_read)
{
    if (g_read_fails_at && file->position == g_read_fails_at) {
        *bytes_read = 0;
        return FR_DISK_ERR;
    }
    FSIZE_t remaining = file->size - file->position;
    UINT length = remaining < bytes_to_read ? (UINT)remaining : bytes_to_read;
    memcpy(buffer, file->data + file->position, length);
    file->position += length;
    *bytes_read = length;
    return FR_OK;
}

FRESULT f_close(FIL *file)
{
    (void)file;
    g_file_closed = true;
    return FR_OK;
}

FRESULT f_unlink(const char *path)
{
    g_unlinked_installed |= strcmp(path, INSTALLED_PATH) == 0;
    return FR_NO_FILE;
}

FRESULT f_rename(const char *old_path, const char *new_path)
{
    if (!g_file_closed) {
        printf("FAIL f_rename: the file is still open\n");
        exit(EXIT_FAILURE);
    }
    if (g_rename_result != FR_OK) {
        return g_rename_result;
    }
    g_renamed = strcmp(old_path, UPDATE_PATH) == 0 && strcmp(new_path, INSTALLED_PATH) == 0;
    return FR_OK;
}

const char *FRESULT_str(FRESULT result)
{
    static char text[24];
    snprintf(text, sizeof text, "FRESULT %d", result);
    return text;
}

// log.h timestamps: the boot time does not matter here
uint64_t time_us_64(void)
{
    return 0;
}
