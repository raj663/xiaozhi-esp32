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

#include <unordered_map>
#include <esp_log.h>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>

#define TAG "ESP32-MarsbearSupport"

#ifndef SH1106_X_OFFSET
#define SH1106_X_OFFSET 2
#endif

class CompactWifiBoard : public WifiBoard {
private:
    Button boot_button_;

    i2c_master_bus_handle_t display_i2c_bus_ = nullptr;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Display* display_ = nullptr;

    struct Sh1106Panel {
        esp_lcd_panel_t base;
        esp_lcd_panel_io_handle_t io;
        uint8_t x_offset;
        bool mirror_x;
        bool mirror_y;
        bool invert;
    };

    static std::unordered_map<esp_lcd_panel_t*, Sh1106Panel*>& sh1106_registry() {
        static std::unordered_map<esp_lcd_panel_t*, Sh1106Panel*> map;
        return map;
    }

    static Sh1106Panel* sh1106_get(esp_lcd_panel_t* panel) {
        auto& map = sh1106_registry();
        auto it = map.find(panel);
        return (it != map.end()) ? it->second : nullptr;
    }

    static esp_err_t sh1106_send_init_cmds(esp_lcd_panel_io_handle_t io, bool mirror_x, bool mirror_y, bool invert) {
        uint8_t clk = 0x80;
        uint8_t mux = 0x3F;
        uint8_t off = 0x00;
        uint8_t dcdc = 0x8B;
        uint8_t com = 0x12;
        uint8_t contrast = 0x9F;

        esp_lcd_panel_io_tx_param(io, 0xAE, nullptr, 0);               // Display OFF
        esp_lcd_panel_io_tx_param(io, 0xD5, &clk, 1);                  // Clock divide
        esp_lcd_panel_io_tx_param(io, 0xA8, &mux, 1);                  // Multiplex 1/64
        esp_lcd_panel_io_tx_param(io, 0xD3, &off, 1);                  // Display offset
        esp_lcd_panel_io_tx_param(io, 0x40, nullptr, 0);               // Start line 0
        esp_lcd_panel_io_tx_param(io, 0xAD, &dcdc, 1);                 // SH1106 DC-DC ON
        esp_lcd_panel_io_tx_param(io, mirror_x ? 0xA0 : 0xA1, nullptr, 0);
        esp_lcd_panel_io_tx_param(io, mirror_y ? 0xC0 : 0xC8, nullptr, 0);
        esp_lcd_panel_io_tx_param(io, 0xDA, &com, 1);                  // COM pins
        esp_lcd_panel_io_tx_param(io, 0x81, &contrast, 1);             // Contrast
        esp_lcd_panel_io_tx_param(io, invert ? 0xA7 : 0xA6, nullptr, 0);
        return ESP_OK;
    }

    static esp_err_t sh1106_reset(esp_lcd_panel_t* panel) {
        auto* p = sh1106_get(panel);
        if (!p) return ESP_ERR_INVALID_ARG;
        return esp_lcd_panel_io_tx_param(p->io, 0xAE, nullptr, 0);
    }

    static esp_err_t sh1106_init(esp_lcd_panel_t* panel) {
        auto* p = sh1106_get(panel);
        if (!p) return ESP_ERR_INVALID_ARG;
        return sh1106_send_init_cmds(p->io, p->mirror_x, p->mirror_y, p->invert);
    }

    static esp_err_t sh1106_draw_bitmap(esp_lcd_panel_t* panel, int x_start, int y_start, int x_end, int y_end, const void* color_data) {
        auto* p = sh1106_get(panel);
        if (!p) return ESP_ERR_INVALID_ARG;
        const uint8_t* data = static_cast<const uint8_t*>(color_data);
        int width = x_end - x_start;
        if (width <= 0 || data == nullptr) {
            return ESP_OK;
        }

        int page_start = y_start / 8;
        int page_end = (y_end - 1) / 8;

        for (int page = page_start; page <= page_end; page++) {
            uint8_t col = static_cast<uint8_t>(x_start + p->x_offset);
            uint8_t page_cmd = static_cast<uint8_t>(0xB0 | (page & 0x07));
            uint8_t col_low = static_cast<uint8_t>(0x00 | (col & 0x0F));
            uint8_t col_high = static_cast<uint8_t>(0x10 | ((col >> 4) & 0x0F));

            esp_lcd_panel_io_tx_param(p->io, page_cmd, nullptr, 0);
            esp_lcd_panel_io_tx_param(p->io, col_low, nullptr, 0);
            esp_lcd_panel_io_tx_param(p->io, col_high, nullptr, 0);

            const uint8_t* page_ptr = data + (page - page_start) * width;
            esp_lcd_panel_io_tx_color(p->io, -1, page_ptr, width);
        }
        return ESP_OK;
    }

    static esp_err_t sh1106_disp_on_off(esp_lcd_panel_t* panel, bool on_off) {
        auto* p = sh1106_get(panel);
        if (!p) return ESP_ERR_INVALID_ARG;
        uint8_t cmd = on_off ? 0xAF : 0xAE;
        return esp_lcd_panel_io_tx_param(p->io, cmd, nullptr, 0);
    }

    static esp_err_t sh1106_invert_color(esp_lcd_panel_t* panel, bool invert_color_data) {
        auto* p = sh1106_get(panel);
        if (!p) return ESP_ERR_INVALID_ARG;
        p->invert = invert_color_data;
        return esp_lcd_panel_io_tx_param(p->io, invert_color_data ? 0xA7 : 0xA6, nullptr, 0);
    }

    static esp_err_t sh1106_mirror(esp_lcd_panel_t* panel, bool mirror_x, bool mirror_y) {
        auto* p = sh1106_get(panel);
        if (!p) return ESP_ERR_INVALID_ARG;
        p->mirror_x = mirror_x;
        p->mirror_y = mirror_y;
        esp_lcd_panel_io_tx_param(p->io, mirror_x ? 0xA0 : 0xA1, nullptr, 0);
        esp_lcd_panel_io_tx_param(p->io, mirror_y ? 0xC0 : 0xC8, nullptr, 0);
        return ESP_OK;
    }

    static esp_err_t sh1106_swap_xy(esp_lcd_panel_t* panel, bool swap_axes) {
        (void)panel;
        (void)swap_axes;
        return ESP_OK;
    }

    static esp_err_t sh1106_set_gap(esp_lcd_panel_t* panel, int x_gap, int y_gap) {
        auto* p = sh1106_get(panel);
        if (!p) return ESP_ERR_INVALID_ARG;
        (void)y_gap;
        p->x_offset = static_cast<uint8_t>(x_gap);
        return ESP_OK;
    }

    static esp_err_t sh1106_del(esp_lcd_panel_t* panel) {
        auto& map = sh1106_registry();
        auto it = map.find(panel);
        if (it != map.end()) {
            Sh1106Panel* p = it->second;
            map.erase(it);
            delete p;
        }
        return ESP_OK;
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

        Sh1106Panel* sh = new Sh1106Panel();
        sh->io = panel_io_;
        sh->x_offset = SH1106_X_OFFSET;
        sh->mirror_x = DISPLAY_MIRROR_X;
        sh->mirror_y = DISPLAY_MIRROR_Y;
        sh->invert = false;

        sh->base.reset = sh1106_reset;
        sh->base.init = sh1106_init;
        sh->base.draw_bitmap = sh1106_draw_bitmap;
        sh->base.disp_on_off = sh1106_disp_on_off;
        sh->base.invert_color = sh1106_invert_color;
        sh->base.mirror = sh1106_mirror;
        sh->base.swap_xy = sh1106_swap_xy;
        sh->base.set_gap = sh1106_set_gap;
        sh->base.del = sh1106_del;

        panel_ = &sh->base;
        sh1106_registry()[panel_] = sh;

        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        if (esp_lcd_panel_init(panel_) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to initialize SH1106 display");
            display_ = new NoDisplay();
            return;
        }

        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));

        display_ = new OledDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
    }

    void InitializeButtons() {
        gpio_config_t io_conf = {
            .pin_bit_mask = 1ULL << BUILTIN_LED_GPIO,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE
        };
        gpio_config(&io_conf);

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
