/*
 * SPDX-FileCopyrightText: 2022 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include "waveshare_rgb_lcd_port.h"

#include "freertos/semphr.h"

static const char *TAG = "example";

/*
 * Board I2C bus (GPIO8/9), new i2c_master driver. The legacy driver
 * (driver/i2c.h) was replaced: its ISR can get stuck re-entering when an
 * interrupt arrives after a timed-out transfer, which tripped the interrupt
 * watchdog. Do not mix in legacy i2c calls (ESP-IDF aborts on the conflict).
 */
static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_ch422g_system;   /* 0x24 */
static i2c_master_dev_handle_t s_ch422g_output;   /* 0x38 */
static i2c_master_dev_handle_t s_ch422g_input;    /* 0x26 */
/* EXIO1 touch reset released, EXIO2 backlight on, EXIO3/EXIO4 (SD CS)
   high, EXIO0/EXIO5 low. */
static uint8_t s_exio_output = 0x1E;
static SemaphoreHandle_t s_exio_mutex;

static esp_err_t add_device(uint16_t addr, i2c_master_dev_handle_t *dev)
{
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = I2C_MASTER_FREQ_HZ,
    };
    return i2c_master_bus_add_device(s_i2c_bus, &cfg, dev);
}

/**
 * @brief I2C master initialization (idempotent)
 */
static esp_err_t board_i2c_init(void)
{
    if (s_i2c_bus != NULL) {
        return ESP_OK;
    }

    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_MASTER_NUM,
        .sda_io_num = I2C_MASTER_SDA_IO,
        .scl_io_num = I2C_MASTER_SCL_IO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    if (s_exio_mutex == NULL) {
        s_exio_mutex = xSemaphoreCreateMutex();
    }
    esp_err_t ret = i2c_new_master_bus(&bus_cfg, &s_i2c_bus);
    if (ret != ESP_OK) {
        s_i2c_bus = NULL;
        return ret;
    }
    if ((ret = add_device(0x24, &s_ch422g_system)) != ESP_OK ||
        (ret = add_device(0x38, &s_ch422g_output)) != ESP_OK ||
        (ret = add_device(0x26, &s_ch422g_input)) != ESP_OK) {
        return ret;
    }
    return ESP_OK;
}

esp_err_t waveshare_ch422g_write(uint8_t cmd_addr, uint8_t value, int timeout_ms)
{
    i2c_master_dev_handle_t dev = cmd_addr == 0x24 ? s_ch422g_system :
                                  cmd_addr == 0x38 ? s_ch422g_output : NULL;
    if (dev == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return i2c_master_transmit(dev, &value, 1, timeout_ms);
}

uint8_t waveshare_exio_output(void)
{
    return s_exio_output;
}

esp_err_t waveshare_exio_set_output(uint8_t value)
{
    s_exio_output = value;
    return waveshare_ch422g_write(0x38, value, I2C_MASTER_TIMEOUT_MS);
}

bool waveshare_exio_lock(int timeout_ms)
{
    return s_exio_mutex != NULL &&
           xSemaphoreTake(s_exio_mutex, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void waveshare_exio_unlock(void)
{
    xSemaphoreGive(s_exio_mutex);
}

i2c_master_bus_handle_t waveshare_i2c_bus(void)
{
    return s_i2c_bus;
}

esp_err_t waveshare_ch422g_read_input(uint8_t *value, int timeout_ms)
{
    if (s_ch422g_input == NULL || value == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_receive(s_ch422g_input, value, 1, timeout_ms);
}

#if CONFIG_EXAMPLE_LCD_TOUCH_CONTROLLER_GT911

// GPIO initialization
void gpio_init(void)
{
    // Zero-initialize the config structure
    gpio_config_t io_conf = {};
    // Disable interrupt
    io_conf.intr_type = GPIO_INTR_DISABLE;
    // Bit mask of the pins, use GPIO4 here
    io_conf.pin_bit_mask = GPIO_INPUT_PIN_SEL;
    // Set as input mode
    io_conf.mode = GPIO_MODE_OUTPUT;

    gpio_config(&io_conf);
}

// Reset the touch screen
static void waveshare_esp32_s3_touch_reset(void)
{
    waveshare_ch422g_write(0x24, 0x01, I2C_MASTER_TIMEOUT_MS);

    // Reset the touch screen. It is recommended to reset the touch screen before using it.
    waveshare_ch422g_write(0x38, 0x2C, I2C_MASTER_TIMEOUT_MS);
    esp_rom_delay_us(100 * 1000);
    gpio_set_level(GPIO_INPUT_IO_4, 0);
    esp_rom_delay_us(100 * 1000);
    waveshare_ch422g_write(0x38, 0x2E, I2C_MASTER_TIMEOUT_MS);
    esp_rom_delay_us(200 * 1000);
}

#endif

// Initialize RGB LCD
esp_err_t waveshare_esp32_s3_rgb_lcd_init(uint8_t frame_buffer_count,
                                          esp_lcd_panel_handle_t *panel_handle,
                                          esp_lcd_touch_handle_t *touch_handle)
{
    if (panel_handle == NULL || touch_handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *panel_handle = NULL;
    *touch_handle = NULL;

    ESP_LOGI(TAG, "Install RGB LCD panel driver"); // Log the start of the RGB LCD panel driver installation
    esp_lcd_rgb_panel_config_t panel_config = {
        .clk_src = LCD_CLK_SRC_DEFAULT, // Set the clock source for the panel
        .timings = {
            .pclk_hz = EXAMPLE_LCD_PIXEL_CLOCK_HZ, // Pixel clock frequency
            .h_res = EXAMPLE_LCD_H_RES,            // Horizontal resolution
            .v_res = EXAMPLE_LCD_V_RES,            // Vertical resolution
#if ESP_PANEL_USE_1024_600_LCD
            .hsync_back_porch = 145, // Horizontal sync pulse width
            .hsync_front_porch = 170, // Horizontal back porch
            .hsync_pulse_width = 30, // Horizontal front porch
            .vsync_back_porch = 23,  // Vertical sync pulse width
            .vsync_front_porch = 12,  // Vertical back porch
            .vsync_pulse_width = 2,  // Vertical front porch
#else
            .hsync_pulse_width = 4, // Horizontal sync pulse width
            .hsync_back_porch = 8,  // Horizontal back porch
            .hsync_front_porch = 8, // Horizontal front porch
            .vsync_pulse_width = 4, // Vertical sync pulse width
            .vsync_back_porch = 8,  // Vertical back porch
            .vsync_front_porch = 8, // Vertical front porch
#endif
            .flags = {
                .pclk_active_neg = 1, // Active low pixel clock
            },
        },
        .data_width = EXAMPLE_RGB_DATA_WIDTH,                    // Data width for RGB
        .bits_per_pixel = EXAMPLE_RGB_BIT_PER_PIXEL,             // Bits per pixel
        .num_fbs = frame_buffer_count,                           // Number of frame buffers
        .bounce_buffer_size_px = EXAMPLE_RGB_BOUNCE_BUFFER_SIZE, // Bounce buffer size in pixels
        .sram_trans_align = 4,                                   // SRAM transaction alignment
        .psram_trans_align = 64,                                 // PSRAM transaction alignment
        .hsync_gpio_num = EXAMPLE_LCD_IO_RGB_HSYNC,              // GPIO number for horizontal sync
        .vsync_gpio_num = EXAMPLE_LCD_IO_RGB_VSYNC,              // GPIO number for vertical sync
        .de_gpio_num = EXAMPLE_LCD_IO_RGB_DE,                    // GPIO number for data enable
        .pclk_gpio_num = EXAMPLE_LCD_IO_RGB_PCLK,                // GPIO number for pixel clock
        .disp_gpio_num = EXAMPLE_LCD_IO_RGB_DISP,                // GPIO number for display
        .data_gpio_nums = {
            EXAMPLE_LCD_IO_RGB_DATA0,
            EXAMPLE_LCD_IO_RGB_DATA1,
            EXAMPLE_LCD_IO_RGB_DATA2,
            EXAMPLE_LCD_IO_RGB_DATA3,
            EXAMPLE_LCD_IO_RGB_DATA4,
            EXAMPLE_LCD_IO_RGB_DATA5,
            EXAMPLE_LCD_IO_RGB_DATA6,
            EXAMPLE_LCD_IO_RGB_DATA7,
            EXAMPLE_LCD_IO_RGB_DATA8,
            EXAMPLE_LCD_IO_RGB_DATA9,
            EXAMPLE_LCD_IO_RGB_DATA10,
            EXAMPLE_LCD_IO_RGB_DATA11,
            EXAMPLE_LCD_IO_RGB_DATA12,
            EXAMPLE_LCD_IO_RGB_DATA13,
            EXAMPLE_LCD_IO_RGB_DATA14,
            EXAMPLE_LCD_IO_RGB_DATA15,
        },
        .flags = {
            .fb_in_psram = 1, // Use PSRAM for framebuffer
        },
    };

    // Create a new RGB panel with the specified configuration
    ESP_ERROR_CHECK(esp_lcd_new_rgb_panel(&panel_config, panel_handle));

    ESP_LOGI(TAG, "Initialize RGB LCD panel");         // Log the initialization of the RGB LCD panel
    ESP_ERROR_CHECK(esp_lcd_panel_init(*panel_handle)); // Initialize the LCD panel

#if CONFIG_EXAMPLE_LCD_TOUCH_CONTROLLER_GT911
    ESP_LOGI(TAG, "Initialize I2C bus");   // Log the initialization of the I2C bus
    ESP_ERROR_CHECK(board_i2c_init());     // Initialize the I2C master
    ESP_LOGI(TAG, "Initialize GPIO");      // Log GPIO initialization
    gpio_init();                           // Initialize GPIO pins
    ESP_LOGI(TAG, "Initialize Touch LCD"); // Log touch LCD initialization
    waveshare_esp32_s3_touch_reset();      // Reset the touch panel

    esp_lcd_panel_io_handle_t tp_io_handle = NULL;                                          // Declare a handle for touch panel I/O
    esp_lcd_panel_io_i2c_config_t tp_io_config = ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG(); // Configure I2C for GT911 touch controller
    tp_io_config.scl_speed_hz = I2C_MASTER_FREQ_HZ;  // required by the i2c_master driver

    ESP_LOGI(TAG, "Initialize I2C panel IO");                                                                          // Log I2C panel I/O initialization
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(s_i2c_bus, &tp_io_config, &tp_io_handle)); // Create new I2C panel I/O

    ESP_LOGI(TAG, "Initialize touch controller GT911"); // Log touch controller initialization
    const esp_lcd_touch_config_t tp_cfg = {
        .x_max = EXAMPLE_LCD_H_RES,                // Set maximum X coordinate
        .y_max = EXAMPLE_LCD_V_RES,                // Set maximum Y coordinate
        .rst_gpio_num = EXAMPLE_PIN_NUM_TOUCH_RST, // GPIO number for reset
        .int_gpio_num = EXAMPLE_PIN_NUM_TOUCH_INT, // GPIO number for interrupt
        .levels = {
            .reset = 0,     // Reset level
            .interrupt = 0, // Interrupt level
        },
        .flags = {
            .swap_xy = 0,  // No swap of X and Y
            .mirror_x = 0, // No mirroring of X
            .mirror_y = 0, // No mirroring of Y
        },
    };
    ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_gt911(tp_io_handle, &tp_cfg, touch_handle)); // Create new I2C GT911 touch controller
#endif                                                                                 // CONFIG_EXAMPLE_LCD_TOUCH_CONTROLLER_GT911

    return ESP_OK; // Return success
}

/******************************* Turn on the screen backlight **************************************/
esp_err_t waveshare_rgb_lcd_backlight_on(void)
{
    // Configure CH422G to output mode
    ESP_ERROR_CHECK(board_i2c_init());
    ESP_ERROR_CHECK(waveshare_ch422g_write(0x24, 0x01, I2C_MASTER_TIMEOUT_MS));

    // Pull the backlight pin high to light the screen backlight
    ESP_ERROR_CHECK(waveshare_exio_set_output(s_exio_output));
    return ESP_OK;
}
