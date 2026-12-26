#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "system_reset.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "mcp_server.h"
#include "lamp_controller.h"
#include "led/single_led.h"
#include "display/oled_display.h"

#include <algorithm>
#include <esp_log.h>
#include <esp_check.h>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#if __has_include("esp_lcd_panel_ssd1306.h")
#include "esp_lcd_panel_ssd1306.h"
#define HAS_ESP_LCD_SSD1306 1
#else
#define HAS_ESP_LCD_SSD1306 0
#endif

#define TAG "ESP32-MarsbearSupport"

#ifndef SH1106_X_OFFSET
#define SH1106_X_OFFSET 2
#endif

// Keep false so it matches OLED_SH1106_INVERT_PIXELS=0 without double-inversion
#ifndef SH1106_INVERT_DISPLAY
#define SH1106_INVERT_DISPLAY false
#endif

class CompactWifiBoard : public WifiBoard {
private:
    Button boot_button_;

    i2c_master_bus_handle_t display_i2c_bus_ = nullptr;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Display* display_ = nullptr;

    static int clamped_x_offset() {
        return std::clamp(SH1106_X_OFFSET, 0, 4);
    }

    static esp_err_t sh1106_send_init_cmds(esp_lcd_panel_io_handle_t io, bool mirror_x, bool mirror_y,
                                            bool invert, bool display_on) {
        const uint8_t clk = 0x80;
        const uint8_t mux = 0x3F;
        const uint8_t off = 0x00;
        const uint8_t dcdc = 0x8B;       // SH1106 internal DC-DC charge pump ON
        const uint8_t com = 0x12;
        const uint8_t contrast = 0x9F;
        const int offset = clamped_x_offset();
        const uint8_t col_low = static_cast<uint8_t>(0x00 | (offset & 0x0F));
        const uint8_t col_high = static_cast<uint8_t>(0x10 | ((offset >> 4) & 0x0F));

        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0xAE, nullptr, 0), TAG, "cmd 0xAE failed");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0xD5, &clk, 1), TAG, "cmd 0xD5 failed");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0xA8, &mux, 1), TAG, "cmd 0xA8 failed");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0xD3, &off, 1), TAG, "cmd 0xD3 failed");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0x40, nullptr, 0), TAG, "cmd 0x40 failed");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0xAD, &dcdc, 1), TAG, "cmd 0xAD failed");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, mirror_x ? 0xA1 : 0xA0, nullptr, 0), TAG, "mirror_x failed");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, mirror_y ? 0xC8 : 0xC0, nullptr, 0), TAG, "mirror_y failed");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0xDA, &com, 1), TAG, "cmd 0xDA failed");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0x81, &contrast, 1), TAG, "contrast failed");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0xB0, nullptr, 0), TAG, "page 0 failed");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, col_low, nullptr, 0), TAG, "col_low failed");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, col_high, nullptr, 0), TAG, "col_high failed");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, invert ? 0xA7 : 0xA6, nullptr, 0), TAG, "invert failed");
        if (display_on) {
            ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0xAF, nullptr, 0), TAG, "cmd 0xAF failed");
        }
        return ESP_OK;
    }

    static void sh1106_clear_gram(esp_lcd_panel_io_handle_t io, int width, int pages) {
        if (io == nullptr || width <= 0 || pages <= 0) {
            return;
        }
        uint8_t zero_page[128] = {0};
        const int offset = clamped_x_offset();
        const uint8_t col_low = static_cast<uint8_t>(0x00 | (offset & 0x0F));
        const uint8_t col_high = static_cast<uint8_t>(0x10 | ((offset >> 4) & 0x0F));
        const size_t write_len = static_cast<size_t>(std::min(width, 128));
        const int clamped_pages = std::min(pages, 8);

        for (int page = 0; page < clamped_pages; page++) {
            const uint8_t page_cmd = static_cast<uint8_t>(0xB0 | (page & 0x07));
            esp_lcd_panel_io_tx_param(io, page_cmd, nullptr, 0);
            esp_lcd_panel_io_tx_param(io, col_low, nullptr, 0);
            esp_lcd_panel_io_tx_param(io, col_high, nullptr, 0);
            esp_lcd_panel_io_tx_color(io, -1, zero_page, write_len);
        }
    }

    void InitializeDisplayI2c() {
        i2c_master_bus_config_t bus_config = {
            .i2c_port = (i2c_port_t)0,
            .sda_io_num = DISPLAY_SDA_PIN,
            .scl_io_num = DISPLAY_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &display_i2c_bus_));
    }

    void InitializeSsd1306Display() {
        esp_lcd_panel_io_i2c_config_t io_config = {
            .dev_addr = 0x3C,
            .scl_speed_hz = 400 * 1000,
            .control_phase_bytes = 1,
            .dc_bit_offset = 6,
            .lcd_cmd_bits = 8,
            .lcd_param_bits = 8,
            .on_color_trans_done = nullptr,
            .user_ctx = nullptr,
            .flags = {
                .dc_low_on_data = 0,
                .disable_control_phase = 0,
            },
        };

        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(display_i2c_bus_, &io_config, &panel_io_));

#if HAS_ESP_LCD_SSD1306
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.bits_per_pixel = 1;

        ESP_ERROR_CHECK(esp_lcd_new_panel_ssd1306(panel_io_, &panel_config, &panel_));
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        if (esp_lcd_panel_init(panel_) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to initialize panel");
            display_ = new NoDisplay();
            return;
        }
        ESP_ERROR_CHECK(esp_lcd_panel_set_gap(panel_, clamped_x_offset(), 0));
        ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel_, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y));

        // Configure SH1106 while OFF, clear GRAM, then turn display ON cleanly
        if (sh1106_send_init_cmds(panel_io_, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y,
                                   SH1106_INVERT_DISPLAY, false) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to send SH1106 init commands");
            display_ = new NoDisplay();
            return;
        }
        const int pages = (DISPLAY_HEIGHT > 0) ? (DISPLAY_HEIGHT / 8) : 8;
        sh1106_clear_gram(panel_io_, DISPLAY_WIDTH, pages);
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));

        ESP_LOGI(TAG, "Creating OledDisplay %dx%d offset=%d mirror=(%d,%d)",
                 DISPLAY_WIDTH, DISPLAY_HEIGHT, clamped_x_offset(),
                 DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        display_ = new OledDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                   DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
#else
        ESP_LOGE(TAG, "esp_lcd_panel_ssd1306.h not available; using NoDisplay");
        display_ = new NoDisplay();
#endif
    }

    void InitializeButtons() {
        gpio_config_t io_conf = {
            .pin_bit_mask = 1ULL << BUILTIN_LED_GPIO,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE
        };
        ESP_ERROR_CHECK(gpio_config(&io_conf));
        gpio_set_level(BUILTIN_LED_GPIO, 0);

        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            gpio_set_level(BUILTIN_LED_GPIO, 1);
            app.ToggleChatState();
        });
    }

    void InitializeTools() {
        static LampController lamp(LAMP_GPIO);
    }

public:
    CompactWifiBoard() : WifiBoard(), boot_button_(BOOT_BUTTON_GPIO) {
        InitializeDisplayI2c();
        InitializeSsd1306Display();
        InitializeButtons();
        InitializeTools();
    }

    virtual AudioCodec* GetAudioCodec() override {
#ifdef AUDIO_I2S_METHOD_SIMPLEX
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT, AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN);
#else
        static NoAudioCodecDuplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN);
#endif
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }
};

DECLARE_BOARD(CompactWifiBoard);
