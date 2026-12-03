#include "pico_keys.h"
#ifdef ESP_PLATFORM
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lcd_font_ui.h"

extern int oath_get_totp_display(int index, char *name_out, size_t name_max, uint32_t *code_out, uint8_t *digits_out, uint8_t *remain_sec_out);
extern bool picok_board_button_read(void);
extern uint32_t board_millis(void);

typedef enum {
    UI_READY = 0,
    UI_CONFIRM,
    UI_RESULT_OK,
    UI_RESULT_ERR,
    UI_TOTP,
    UI_SLEEP
} ui_state_t;

static spi_device_handle_t spi;
static ui_state_t ui_state = UI_READY;
static int totp_index = 0;
static int marquee_tick = 0;
static int64_t last_activity_ms = 0;
static int64_t result_expire_ms = 0;
static int64_t last_render_ms = 0;
static bool backlight_on = true;

// 按鍵狀態追蹤
static bool btn_prev = false;
static int64_t btn_down_ms = 0;
static bool long_press_handled = false;

static int64_t now_ms(void) {
    return (int64_t)board_millis();
}

static void lcd_set_backlight(bool on) {
    if (backlight_on == on) return;
    backlight_on = on;
    gpio_set_level(10, on ? 0 : 1); // 低電位點亮
}

static void lcd_cmd(uint8_t c) {
    gpio_set_level(6, 0);
    spi_transaction_t t = {.length = 8, .flags = SPI_TRANS_USE_TXDATA};
    t.tx_data[0] = c;
    spi_device_polling_transmit(spi, &t);
}

static void lcd_data(const uint8_t *d, int len) {
    if (len <= 0) return;
    gpio_set_level(6, 1);
    spi_transaction_t t = {.length = len * 8, .tx_buffer = d};
    spi_device_polling_transmit(spi, &t);
}

static void lcd_flush_fb(void) {
    uint8_t win[4] = {0x00, 0x00, 0x00, 0x83};
    lcd_cmd(0x2a); lcd_data(win, 4);
    lcd_cmd(0x2b); lcd_data(win, 4);
    lcd_cmd(0x2c);

    // 每次傳送 8 列 (8 * 132 * 2 = 2112 bytes)，遠小於 4096 bytes 安全上限
    static uint8_t chunk[8 * 132 * 2];
    for (int y0 = 0; y0 < 132; y0 += 8) {
        int rows = (y0 + 8 <= 132) ? 8 : (132 - y0);
        int idx = 0;
        for (int r = 0; r < rows; r++) {
            int y = y0 + r;
            int fy = (y < 2) ? 0 : (y >= 130 ? 127 : y - 2);
            for (int x = 0; x < 132; x++) {
                int fx = (x < 2) ? 0 : (x >= 130 ? 127 : x - 2);
                uint16_t c = fb[fy * 128 + fx];
                chunk[idx++] = c >> 8;
                chunk[idx++] = c & 0xFF;
            }
        }
        lcd_data(chunk, idx);
    }
}

static void ui_render(void) {
    fb_clear(C_BLACK);

    if (ui_state == UI_READY) {
        fb_rect(1, 1, 126, 126, C_BLUE, false);
        fb_rect(2, 2, 124, 124, C_DBLUE, false);
        fb_draw_str_center(10, "PICO-FIDO2", C_CYAN, 1, 2);
        fb_icon32(48, 34, icon_shield, C_BLUE);
        fb_draw_str_center(74, "READY", C_GREEN, 2, 2);
        fb_draw_str_center(102, "[Press] TOTP", C_GRAY, 1, 1);
    }
    else if (ui_state == UI_CONFIRM) {
        fb_rect(0, 0, 128, 128, C_YELLOW, false);
        fb_rect(1, 1, 126, 126, C_YELLOW, false);
        fb_rect(2, 2, 124, 124, C_YELLOW, false);
        fb_draw_str_center(10, "CONFIRM REQ", C_YELLOW, 1, 2);
        fb_icon32(48, 34, icon_touch, C_YELLOW);
        fb_draw_str_center(74, "FIDO2 / PGP", C_WHITE, 1, 2);
        fb_rect(6, 98, 116, 20, C_YELLOW, true);
        fb_draw_str_center(104, ">> PRESS BOOT <<", C_BLACK, 1, 1);
    }
    else if (ui_state == UI_RESULT_OK) {
        fb_rect(1, 1, 126, 126, C_GREEN, false);
        fb_rect(2, 2, 124, 124, C_GREEN, false);
        fb_icon32(48, 30, icon_check, C_GREEN);
        fb_draw_str_center(76, "VERIFIED", C_GREEN, 2, 2);
    }
    else if (ui_state == UI_RESULT_ERR) {
        fb_rect(1, 1, 126, 126, C_RED, false);
        fb_rect(2, 2, 124, 124, C_RED, false);
        fb_icon32(48, 28, icon_cross, C_RED);
        fb_draw_str_center(72, "TIMEOUT", C_RED, 2, 2);
        fb_draw_str_center(96, "OR ERROR", C_GRAY, 1, 1);
    }
    else if (ui_state == UI_TOTP) {
        fb_rect(0, 0, 128, 128, C_CYAN, false);
        char name[32] = {0};
        uint32_t code = 0;
        uint8_t digits = 6, remain = 0;
        int total = oath_get_totp_display(totp_index, name, sizeof(name), &code, &digits, &remain);

        if (total == 0) {
            fb_draw_str_center(36, "NO TOTP", C_YELLOW, 2, 2);
            fb_draw_str_center(68, "Add via ykman", C_GRAY, 1, 1);
            fb_draw_str_center(106, "[Hold] Back", C_GRAY, 1, 1);
        } else {
            if (totp_index >= total) totp_index = 0;
            char page_str[32];
            snprintf(page_str, sizeof(page_str), "TOTP %d/%d", totp_index + 1, total);
            fb_draw_str(8, 7, page_str, C_CYAN, 1, 1);
            fb_rect(4, 18, 120, 1, C_DBLUE, true);

            // 拆分「服務名稱 : 帳號」：名稱小字(1x2)，帳號大字(2x2)且支援跑馬燈
            char issuer[24] = {0};
            char account[64] = {0};
            char *colon = strchr(name, ':');
            if (colon) {
                size_t ilen = (size_t)(colon - name);
                if (ilen > 19) ilen = 19;
                memcpy(issuer, name, ilen);
                issuer[ilen] = '\0';
                strncpy(account, colon + 1, sizeof(account) - 1);
            } else {
                strncpy(issuer, "ACCOUNT", sizeof(issuer) - 1);
                strncpy(account, name, sizeof(account) - 1);
            }
            fb_draw_str_center(18, issuer, C_YELLOW, 1, 2);
            if (account[0]) {
                int alen = (int)strlen(account);
                int text_w = alen * 6 - 1; // 1x2 字寬 (6px)
                if (text_w <= 120) {
                    fb_draw_str_center(39, account, C_WHITE, 1, 2);
                } else {
                    int max_scroll = text_w - 116;
                    int pause = 8; // 頭尾各停頓 8 拍 (~0.8秒)
                    int scroll_steps = (max_scroll + 1) / 2;
                    int cycle = scroll_steps + pause * 2;
                    int pos = marquee_tick % cycle;
                    int offset = (pos < pause) ? 0 : ((pos - pause >= scroll_steps) ? max_scroll : ((pos - pause) * 2));
                    fb_draw_str_clip(6 - offset, 39, account, C_WHITE, 1, 2, 4, 124);
                }
            }

            if (remain == 0) {
                fb_rect(8, 60, 112, 30, C_YELLOW, false);
                fb_draw_str_center(68, "SYNC TIME", C_YELLOW, 2, 2);
                fb_draw_str_center(100, "Run ykman once", C_GRAY, 1, 1);
            } else {
                char code_str[16];
                snprintf(code_str, sizeof(code_str), "%03lu %03lu", (unsigned long)(code / 1000), (unsigned long)(code % 1000));
                uint16_t code_col = (remain <= 5) ? C_RED : C_GREEN;
                fb_draw_str_center(61, code_str, code_col, 2, 3);

                // 30 秒倒數進度條
                fb_rect(8, 92, 112, 9, C_GRAY, false);
                int bar_w = (108 * remain) / 30;
                if (bar_w > 0) fb_rect(10, 94, bar_w, 5, code_col, true);

                char sec_str[32];
                snprintf(sec_str, sizeof(sec_str), "%ds  [Hold:Exit]", remain);
                fb_draw_str_center(109, sec_str, C_GRAY, 1, 1);
            }
        }
    }

    lcd_flush_fb();
}

// 供 main.c 在按鍵確認完成或逾時後呼叫
void lcd_ui_notify_result(bool success) {
    last_activity_ms = now_ms();
    result_expire_ms = last_activity_ms + 1500;
    ui_state = success ? UI_RESULT_OK : UI_RESULT_ERR;
    lcd_set_backlight(true);
    ui_render();
}

static bool first_render_done = false;

void led_driver_init_neopixel(void) {
    gpio_set_direction(1, GPIO_MODE_OUTPUT);
    gpio_set_direction(6, GPIO_MODE_OUTPUT);
    gpio_set_direction(10, GPIO_MODE_OUTPUT);
    gpio_set_level(10, 0);
    gpio_set_level(1, 0); vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(1, 1); vTaskDelay(pdMS_TO_TICKS(120));

    spi_bus_config_t buscfg = {.mosi_io_num = 2, .sclk_io_num = 3, .miso_io_num = -1, .max_transfer_sz = 4096};
    spi_device_interface_config_t devcfg = {.clock_speed_hz = 20000000, .mode = 0, .spics_io_num = 5, .queue_size = 7};
    spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO);
    spi_bus_add_device(SPI2_HOST, &devcfg, &spi);

    uint8_t mad = 0x08, pix = 0x05;
    lcd_cmd(0x11); vTaskDelay(pdMS_TO_TICKS(120));
    lcd_cmd(0x36); lcd_data(&mad, 1);
    lcd_cmd(0x3a); lcd_data(&pix, 1);
    lcd_cmd(0x21); lcd_cmd(0x29);

    last_activity_ms = now_ms();
    ui_state = UI_READY;
    first_render_done = false;
}

void led_driver_color_neopixel(uint8_t color, uint32_t brightness, float progress) {
    (void)brightness; (void)progress;
    int64_t t = now_ms();
    bool need_render = false;

    if (!first_render_done) {
        first_render_done = true;
        last_activity_ms = t;
        need_render = true;
    }


    // 最高優先權：color == 4 代表 FIDO2 / OpenPGP 等待按鍵確認 (MODE_BUTTON)
    if (color == 4) {
        if (ui_state != UI_CONFIRM) {
            ui_state = UI_CONFIRM;
            last_activity_ms = t;
            lcd_set_backlight(true);
            need_render = true;
        }
    }

    // 結果提示畫面 (1.5秒) 到期自動回待機
    if ((ui_state == UI_RESULT_OK || ui_state == UI_RESULT_ERR) && t >= result_expire_ms) {
        ui_state = UI_READY;
        last_activity_ms = t;
        need_render = true;
    }

    // 非確認與非結果模式下處理單鍵交互 (短按 < 800ms / 長按 >= 800ms)
    if (ui_state != UI_CONFIRM && ui_state != UI_RESULT_OK && ui_state != UI_RESULT_ERR) {
        bool btn = picok_board_button_read();
        if (btn && !btn_prev) {
            btn_down_ms = t;
            long_press_handled = false;
            last_activity_ms = t;
        } else if (btn && btn_prev) {
            if (!long_press_handled && (t - btn_down_ms >= 800)) {
                long_press_handled = true;
                if (ui_state == UI_TOTP) {
                    ui_state = UI_READY;
                    lcd_set_backlight(true);
                    need_render = true;
                }
            }
        } else if (!btn && btn_prev) {
            last_activity_ms = t;
            if (!long_press_handled && (t - btn_down_ms >= 30)) {
                if (ui_state == UI_SLEEP) {
                    ui_state = UI_READY;
                    lcd_set_backlight(true);
                    need_render = true;
                } else if (ui_state == UI_READY) {
                    ui_state = UI_TOTP;
                    totp_index = 0;
                    lcd_set_backlight(true);
                    need_render = true;
                } else if (ui_state == UI_TOTP) {
                    totp_index++; marquee_tick = 0;
                    need_render = true;
                }
            }
        }
        btn_prev = btn;
    }

    // TOTP 畫面每秒自動更新倒數條與驗證碼；閒置 30 秒返回待機
    if (ui_state == UI_TOTP) {
        if (t - last_activity_ms >= 30000) {
            ui_state = UI_READY;
            need_render = true;
        } else if (t - last_render_ms >= 100) {
            last_render_ms = t;
            marquee_tick++;
            need_render = true;
        }
    }

    // 待機閒置 60 秒自動關閉背光休眠
    if (ui_state == UI_READY && (t - last_activity_ms >= 60000)) {
        ui_state = UI_SLEEP;
        lcd_set_backlight(false);
    }

    if (need_render) {
        last_render_ms = t;
        ui_render();
    }
}

led_driver_t led_driver_neopixel = {.init = led_driver_init_neopixel, .set_color = led_driver_color_neopixel};
#endif