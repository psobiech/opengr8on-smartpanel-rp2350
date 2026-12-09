#include "bsp_gt911.h"
#include "bsp_i2c.h"
#include "pico/time.h"

static bsp_touch_info_t *g_touch_info;
static bool g_gt911_irq_flag = false;

static void bsp_gt911_print_config(void);


bool bsp_gt911_reg_read_byte(uint16_t reg_addr, uint8_t *data, size_t len)
{
    return bsp_i2c_read_reg16(GT911_DEVICE_ADDR, reg_addr, data, len);
}

void bsp_gt911_reg_write_byte(uint16_t reg_addr, uint8_t *data, size_t len)
{
    bsp_i2c_write_reg16(GT911_DEVICE_ADDR, reg_addr, data, len);
}

static void bsp_gt911_get_rotation(uint16_t *rotation)
{
    *rotation = g_touch_info->rotation;
}


static void bsp_gt911_set_rotation(uint16_t rotation)
{
    uint16_t swap;

    if (rotation == 1 || rotation == 3)
    {
        if (g_touch_info->width < g_touch_info->height)
        {
            swap = g_touch_info->width;
            g_touch_info->width = g_touch_info->height;
            g_touch_info->height = swap;
        }
    }
    else
    {
        if (g_touch_info->width > g_touch_info->height)
        {
            swap = g_touch_info->width;
            g_touch_info->width = g_touch_info->height;
            g_touch_info->height = swap;
        }
    }
    g_touch_info->rotation = rotation;
}


static bool bsp_gt911_get_touch_data(bsp_touch_data_t *data)
{
    
    // opengr8on: the large-touch flag alone (a palm, no points) is a touch too
    if ((g_touch_info->data.points == 0 && !g_touch_info->data.large_touch) || data == NULL)
        return false;

    data->points = g_touch_info->data.points;
    data->large_touch = g_touch_info->data.large_touch;
    for (int i = 0; i < data->points; i++)
    {
        switch (g_touch_info->rotation)
        {
        case 1:
            data->coords[i].x = g_touch_info->data.coords[i].y;
            data->coords[i].y = g_touch_info->height - 1 - g_touch_info->data.coords[i].x;
            break;
        case 2:
            data->coords[i].x = g_touch_info->width - 1 - g_touch_info->data.coords[i].x;
            data->coords[i].y = g_touch_info->height - 1 - g_touch_info->data.coords[i].y;
            break;
        case 3:
            data->coords[i].x = g_touch_info->width - 1 - g_touch_info->data.coords[i].y; // opengr8on: was width - y (x = width for y = 0)
            data->coords[i].y = g_touch_info->data.coords[i].x;
            break;
        default:
            data->coords[i].x = g_touch_info->data.coords[i].x;
            data->coords[i].y = g_touch_info->data.coords[i].y;
            break;
        }
        data->coords[i].size = g_touch_info->data.coords[i].size;
        data->coords[i].id = g_touch_info->data.coords[i].id;
    }
    return true;
}

static volatile uint64_t g_gt911_report_us;

uint64_t bsp_gt911_last_report_us(void)
{
    return g_gt911_report_us;
}

// opengr8on: no new interrupt / buffer not ready means "no new report", not "finger lifted".
// The vendor code reported 0 points then, so a held finger polled faster than the GT911 report
// rate looked like press/release bursts. Keep the last report; a real release is a report with
// 0 points (the caller also times out if reports stop).
void bsp_gt911_read(void)
{
    uint8_t buffer[41];
    if (g_gt911_irq_flag == false)
    {
        return;
    }
    g_gt911_irq_flag = false;

    if (!bsp_gt911_reg_read_byte(GT911_EREG_READ_XY, buffer, 1))
    {
        g_gt911_irq_flag = true; // retry next poll
        return;
    }
    if ((buffer[0] & 0x80) == 0)
    {
        return;
    }
    bsp_gt911_reg_write_byte(GT911_EREG_READ_XY, (uint8_t[]){0x00}, 1);
    g_gt911_report_us = time_us_64();
    uint8_t n = buffer[0] & 0x0f;
    n = n > GT911_LCD_TOUCH_MAX_POINTS ? GT911_LCD_TOUCH_MAX_POINTS : n;
    if (n && !bsp_gt911_reg_read_byte(GT911_EREG_READ_XY + 1, &buffer[1], 8 * n))
    {
        return; // keep the last report
    }
    g_touch_info->data.points = n;
    g_touch_info->data.large_touch = (buffer[0] & 0x40) != 0; // opengr8on: large touch (palm)
    
    for (int i = 0; i < g_touch_info->data.points; i++)
    {
        g_touch_info->data.coords[i].x = ((uint16_t)buffer[(i * 8) + 3] << 8) + buffer[(i * 8) + 2];
        g_touch_info->data.coords[i].y = (((uint16_t)buffer[(i * 8) + 5] << 8) + buffer[(i * 8) + 4]);
        g_touch_info->data.coords[i].size = (((uint16_t)buffer[(i * 8) + 7] << 8) + buffer[(i * 8) + 6]);
        g_touch_info->data.coords[i].id = buffer[(i * 8) + 1];
    }
}

static void touch_irq_callbac(uint gpio, uint32_t event_mask)
{
    if (event_mask == GPIO_IRQ_EDGE_FALL)
    {
        g_gt911_irq_flag = true;
    }
}

void bsp_gt911_reset(void)
{
    gpio_put(BSP_GT911_RST_PIN, 1);
    sleep_ms(50);
    gpio_put(BSP_GT911_RST_PIN, 0);
    sleep_ms(50);
    gpio_put(BSP_GT911_RST_PIN, 1);
    sleep_ms(250);
}

void bsp_gt911_init(void)
{
    uint8_t data[4] = {0};
    gpio_init(BSP_GT911_RST_PIN);
    gpio_set_dir(BSP_GT911_RST_PIN, GPIO_OUT);

    gpio_init(BSP_GT911_INT_PIN);
    gpio_set_dir(BSP_GT911_INT_PIN, GPIO_OUT);
    gpio_put(BSP_GT911_INT_PIN, 0);
    bsp_gt911_reset();

    do
    {
        bsp_gt911_reg_read_byte(GT911_REG_PRODUCT_ID, data, 4);

        if (strstr((char *)data, "911"))
        {
            printf("GT911_ID:%s\r\n", data);
            bsp_gt911_print_config();
            break;
        }
        else
            printf("Not found GT911!!\r\n");

        sleep_ms(1000);
    } while (1);
    
    gpio_set_dir(BSP_GT911_INT_PIN, GPIO_IN);
    gpio_pull_up(BSP_GT911_INT_PIN);
    gpio_set_irq_enabled_with_callback(BSP_GT911_INT_PIN, GPIO_IRQ_EDGE_FALL, true, touch_irq_callbac);
}

// opengr8on diagnostics: the config fields that decide which touches the GT911 reports (read only).
// Offsets from GT911_REG_CONFIG per the GT911 programming guide.
static void bsp_gt911_print_config(void)
{
    uint8_t config[16]; // 0x8047..0x8056
    if (!bsp_gt911_reg_read_byte(GT911_REG_CONFIG, config, sizeof config))
    {
        printf("[gt911] config read failed\n");
        return;
    }
    printf("[gt911] config version 0x%02x, module switch1 0x%02x, shake count 0x%02x, filter 0x%02x, "
           "large touch %u, noise reduction %u, touch level %u, leave level %u, refresh rate %u (%u ms)\n",
           config[0], config[6], config[8], config[9], config[10], config[11], config[12], config[13],
           config[15], 5 + (config[15] & 0x0f));
}

// Config block 0x8047..0x80FE, then its checksum (0x80FF: two's complement of the byte sum) and
// Config_Fresh (0x8100 = 1: apply). The config version (first byte) is kept: the GT911 refuses
// a lower one.
#define GT911_CONFIG_LENGTH       184
#define GT911_CONFIG_TOUCH_LEVEL  12 // 0x8053
#define GT911_CONFIG_LEAVE_LEVEL  13 // 0x8054

bool bsp_gt911_set_touch_levels(uint8_t touch_level, uint8_t leave_level)
{
    uint8_t config[GT911_CONFIG_LENGTH + 2];
    if (!bsp_gt911_reg_read_byte(GT911_REG_CONFIG, config, GT911_CONFIG_LENGTH))
    {
        printf("[gt911] config read failed, touch levels not set\n");
        return false;
    }
    uint8_t old_touch_level = config[GT911_CONFIG_TOUCH_LEVEL], old_leave_level = config[GT911_CONFIG_LEAVE_LEVEL];
    if (old_touch_level == touch_level && old_leave_level == leave_level)
    {
        return true;
    }
    config[GT911_CONFIG_TOUCH_LEVEL] = touch_level;
    config[GT911_CONFIG_LEAVE_LEVEL] = leave_level;
    uint8_t checksum = 0;
    for (int i = 0; i < GT911_CONFIG_LENGTH; i++)
    {
        checksum += config[i];
    }
    config[GT911_CONFIG_LENGTH] = (uint8_t)(~checksum + 1);
    config[GT911_CONFIG_LENGTH + 1] = 1;
    bool written = bsp_i2c_write_reg16(GT911_DEVICE_ADDR, GT911_REG_CONFIG, config, sizeof config);
    printf("[gt911] touch level %u -> %u, leave level %u -> %u%s\n", old_touch_level, touch_level, old_leave_level,
           leave_level, written ? "" : ": write failed");
    sleep_ms(100); // the GT911 stores and applies the new config
    return written;
}

bool bsp_touch_new_gt911(bsp_touch_interface_t **interface, bsp_touch_info_t *info)
{
    if (info == NULL)
        return false;

    static bsp_touch_interface_t touch_if;
    static bsp_touch_info_t touch_info;

    memcpy(&touch_info, info, sizeof(bsp_touch_info_t));

    touch_if.init = bsp_gt911_init;
    touch_if.reset = bsp_gt911_reset;
    touch_if.read = bsp_gt911_read;
    touch_if.get_data = bsp_gt911_get_touch_data;
    touch_if.get_rotation = bsp_gt911_get_rotation;
    touch_if.set_rotation = bsp_gt911_set_rotation;

    *interface = &touch_if;
    g_touch_info = &touch_info;
    return true;
}
