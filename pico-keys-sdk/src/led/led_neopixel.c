#include "pico_keys.h"
#ifdef ESP_PLATFORM
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static spi_device_handle_t spi;
static uint8_t last_color = 255;

static void lcd_cmd(uint8_t c) {
    gpio_set_level(6, 0);
    spi_transaction_t t = {.length = 8, .tx_buffer = &c, .flags = SPI_TRANS_USE_TXDATA};
    t.tx_data[0] = c;
    spi_device_polling_transmit(spi, &t);
}

static void lcd_data(const uint8_t *d, int len) {
    if (len <= 0) return;
    gpio_set_level(6, 1);
    spi_transaction_t t = {.length = len * 8, .tx_buffer = d};
    spi_device_polling_transmit(spi, &t);
}

static void lcd_fill(uint16_t color) {
    uint8_t win[4] = {0x00, 0x00, 0x00, 0x83}; // 0 ~ 131 (完整覆蓋 128x128 含偏移邊界)
    lcd_cmd(0x2a); lcd_data(win, 4);
    lcd_cmd(0x2b); lcd_data(win, 4);
    lcd_cmd(0x2c);
    uint8_t buf[264];
    for (int i = 0; i < 132; i++) { buf[i*2] = color >> 8; buf[i*2+1] = color & 0xff; }
    for (int y = 0; y < 132; y++) lcd_data(buf, 264);
}

void led_driver_init_neopixel() {
    gpio_set_direction(1, GPIO_MODE_OUTPUT); gpio_set_direction(6, GPIO_MODE_OUTPUT);
    gpio_set_direction(10, GPIO_MODE_OUTPUT); gpio_set_level(10, 0);
    gpio_set_level(1, 0); vTaskDelay(pdMS_TO_TICKS(50)); gpio_set_level(1, 1); vTaskDelay(pdMS_TO_TICKS(120));
    spi_bus_config_t buscfg = {.mosi_io_num = 2, .sclk_io_num = 3, .miso_io_num = -1, .max_transfer_sz = 4096};
    spi_device_interface_config_t devcfg = {.clock_speed_hz = 20000000, .mode = 0, .spics_io_num = 5, .queue_size = 7};
    spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO);
    spi_bus_add_device(SPI2_HOST, &devcfg, &spi);
    uint8_t mad = 0x08; uint8_t pix = 0x05;
    lcd_cmd(0x11); vTaskDelay(pdMS_TO_TICKS(120));
    lcd_cmd(0x36); lcd_data(&mad, 1);
    lcd_cmd(0x3a); lcd_data(&pix, 1);
    lcd_cmd(0x21); lcd_cmd(0x29);
    lcd_fill(0x001F);
}

void led_driver_color_neopixel(uint8_t color, uint32_t brightness, float progress) {
    (void)brightness;
    if (progress < 0.3f) color = 0;
    if (color == last_color) return;
    last_color = color;
    static const uint16_t pal[8] = {
        0x0000, // 0: 黑色 (關閉)
        0xF800, // 1: 紅色 (錯誤)
        0x07E0, // 2: 綠色 (就緒)
        0x001F, // 3: 藍色 (待機)
        0xFFE0, // 4: 黃色 (等待按鍵確認)
        0xF81F, // 5: 洋紅色
        0x07FF, // 6: 青色
        0xFFFF  // 7: 白色
    };
    lcd_fill(pal[color & 7]);
}

led_driver_t led_driver_neopixel = {.init = led_driver_init_neopixel, .set_color = led_driver_color_neopixel};

#endif
