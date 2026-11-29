// Host stand-in for the Pico SDK headers the firmware sources include (src/main.c, src/scanout.c,
// src/icons.c, src/firmware_update.c and the board headers they pull in). Only declarations: each
// host test defines the functions it needs as fakes that record the calls (test_main.c,
// test_scanout.c, test_icons.c, test_firmware_update.c).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef unsigned int uint;

#define __not_in_flash(group)
#define __not_in_flash_func(function_name) function_name
#define __no_inline_not_in_flash_func(function_name) function_name

// pico/time.h
typedef int32_t alarm_id_t;
typedef int64_t (*alarm_callback_t)(alarm_id_t id, void *user_data);
typedef struct {
    uint64_t _private_us_since_boot;
} absolute_time_t;
uint64_t time_us_64(void);
void sleep_us(uint64_t delay_us);
void sleep_ms(uint32_t delay_ms);
alarm_id_t add_alarm_in_us(uint64_t delay_us, alarm_callback_t callback, void *user_data, bool fire_if_past);
bool cancel_alarm(alarm_id_t alarm_id);
absolute_time_t make_timeout_time_us(uint64_t delay_us);
bool best_effort_wfe_or_timeout(absolute_time_t timeout_timestamp);

// pico/stdlib.h, pico/platform
bool stdio_init_all(void);
void panic(const char *format, ...);
void __sev(void);
void __wfe(void);

// hardware/clocks.h
enum clock_index { clk_gpout0 = 0, clk_ref, clk_sys, clk_peri };
#define CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLKSRC_PLL_SYS 1
bool set_sys_clock_khz(uint32_t frequency_khz, bool required);
bool clock_configure(enum clock_index clock, uint32_t source, uint32_t auxiliary_source, uint32_t source_frequency,
                     uint32_t frequency);
uint32_t clock_get_hz(enum clock_index clock);

// hardware/gpio.h
enum gpio_function { GPIO_FUNC_UART = 2, GPIO_FUNC_I2C = 3, GPIO_FUNC_PWM = 4 };
#define GPIO_OUT 1
void gpio_init(uint gpio);
void gpio_put(uint gpio, bool value);
void gpio_set_dir(uint gpio, bool out);
void gpio_set_function(uint gpio, enum gpio_function function);

// hardware/pwm.h
uint pwm_gpio_to_slice_num(uint gpio);
uint pwm_gpio_to_channel(uint gpio);
void pwm_set_chan_level(uint slice, uint channel, uint16_t level);
void pwm_set_enabled(uint slice, bool enabled);
void pwm_set_clkdiv(uint slice, float divider);
void pwm_set_wrap(uint slice, uint16_t wrap);

// hardware/uart.h
typedef struct {
    uint32_t dr;
} uart_hw_t;
typedef struct uart_inst uart_inst_t;
extern uart_inst_t *const uart1;
enum uart_parity { UART_PARITY_NONE };
#define UART1_IRQ 34
uint uart_init(uart_inst_t *uart, uint baudrate);
void uart_set_format(uart_inst_t *uart, uint data_bits, uint stop_bits, enum uart_parity parity);
void uart_set_fifo_enabled(uart_inst_t *uart, bool enabled);
void uart_set_irq_enables(uart_inst_t *uart, bool rx_has_data, bool tx_needs_data);
bool uart_is_readable(uart_inst_t *uart);
uart_hw_t *uart_get_hw(uart_inst_t *uart);
void uart_write_blocking(uart_inst_t *uart, const uint8_t *source, size_t length);

// hardware/irq.h
typedef void (*irq_handler_t)(void);
void irq_set_exclusive_handler(uint irq, irq_handler_t handler);
void irq_set_priority(uint irq, uint8_t priority);
void irq_set_enabled(uint irq, bool enabled);

// hardware/sync.h
typedef volatile uint32_t spin_lock_t;
uint32_t save_and_disable_interrupts(void);
void restore_interrupts(uint32_t status);
int spin_lock_claim_unused(bool required);
spin_lock_t *spin_lock_init(uint lock_number);
uint32_t spin_lock_blocking(spin_lock_t *lock);
void spin_unlock(spin_lock_t *lock, uint32_t saved_interrupts);

// hardware/adc.h
#define ADC_TEMPERATURE_CHANNEL_NUM 8
void adc_init(void);
void adc_set_temp_sensor_enabled(bool enable);
void adc_select_input(uint input);
uint16_t adc_read(void);

// hardware/i2c.h
typedef struct i2c_inst i2c_inst_t;
extern i2c_inst_t *const i2c1;
uint i2c_init(i2c_inst_t *i2c, uint baudrate);
int i2c_write_timeout_us(i2c_inst_t *i2c, uint8_t address, const uint8_t *source, size_t length, bool nostop,
                         uint timeout_us);
int i2c_read_timeout_us(i2c_inst_t *i2c, uint8_t address, uint8_t *destination, size_t length, bool nostop,
                        uint timeout_us);

// hardware/gpio.h (inputs, interrupts)
#define GPIO_IN 0
enum gpio_irq_level { GPIO_IRQ_LEVEL_LOW = 1, GPIO_IRQ_LEVEL_HIGH = 2, GPIO_IRQ_EDGE_FALL = 4, GPIO_IRQ_EDGE_RISE = 8 };
typedef void (*gpio_irq_callback_t)(uint gpio, uint32_t event_mask);
void gpio_pull_up(uint gpio);
bool gpio_get(uint gpio);
void gpio_set_irq_enabled_with_callback(uint gpio, uint32_t event_mask, bool enabled, gpio_irq_callback_t callback);

// pico/unique_id.h
#define PICO_UNIQUE_BOARD_ID_SIZE_BYTES 8
typedef struct {
    uint8_t id[PICO_UNIQUE_BOARD_ID_SIZE_BYTES];
} pico_unique_board_id_t;
void pico_get_unique_board_id(pico_unique_board_id_t *board_id);

// pico/multicore.h
void multicore_launch_core1(void (*entry)(void));

// hardware/structs/watchdog.h
typedef struct {
    volatile uint32_t scratch[8];
} watchdog_hw_t;
extern watchdog_hw_t g_fake_watchdog_hw;
#define watchdog_hw (&g_fake_watchdog_hw)

// hardware/flash.h
#define FLASH_SECTOR_SIZE (1u << 12)
void flash_range_erase(uint32_t flash_offs, size_t count);
void flash_range_program(uint32_t flash_offs, const uint8_t *data, size_t count);
void flash_start_xip(void);

// pico/bootrom.h, boot/picobin.h, boot/picoboot_constants.h (as src/firmware_update.c uses them)
#define XIP_BASE                                     0x10000000u
#define BOOTROM_OK                                   0
#define BOOT_TYPE_NORMAL                             0
#define BOOT_TYPE_FLASH_UPDATE                       4
#define REBOOT2_FLAG_REBOOT_TYPE_FLASH_UPDATE        0x4
#define REBOOT2_FLAG_NO_RETURN_ON_SUCCESS            0x100
#define PT_INFO_PARTITION_LOCATION_AND_FLAGS         0x0010
#define PT_INFO_SINGLE_PARTITION                     0x8000
#define PICOBIN_BLOCK_MARKER_START                   0xffffded3u
#define PICOBIN_PARTITION_LOCATION_FIRST_SECTOR_LSB  0
#define PICOBIN_PARTITION_LOCATION_FIRST_SECTOR_BITS 0x00001fffu
#define PICOBIN_PARTITION_LOCATION_LAST_SECTOR_LSB   13
#define PICOBIN_PARTITION_LOCATION_LAST_SECTOR_BITS  0x03ffe000u
typedef struct {
    int8_t diagnostic_partition_index;
    uint8_t boot_type;
    int8_t partition;
    uint8_t tbyb_and_update_info;
    uint32_t boot_diagnostic;
    uint32_t reboot_params[2];
} boot_info_t;
int rom_reboot(uint32_t flags, uint32_t delay_ms, uint32_t p0, uint32_t p1);
int rom_explicit_buy(uint8_t *buffer, uint32_t buffer_size);
int rom_load_partition_table(uint8_t *workarea_base, uint32_t workarea_size, bool force_reload);
int rom_get_boot_info(boot_info_t *info);
int rom_get_b_partition(uint pi_a);
int rom_get_partition_table_info(uint32_t *out_buffer, uint32_t out_buffer_word_size, uint32_t partition_and_flags);
int rom_get_last_boot_type(void);
#define ROM_FUNC_EXPLICIT_BUY           0x4245u
#define ROM_FUNC_CONNECT_INTERNAL_FLASH 0x4649u
#define ROM_FUNC_FLASH_EXIT_XIP         0x5845u
#define ROM_FUNC_FLASH_FLUSH_CACHE      0x4346u
typedef int (*rom_explicit_buy_fn)(uint8_t *buffer, uint32_t buffer_size);
typedef void (*rom_connect_internal_flash_fn)(void);
typedef void (*rom_flash_exit_xip_fn)(void);
typedef void (*rom_flash_flush_cache_fn)(void);
void *rom_func_lookup_inline(uint32_t code);
