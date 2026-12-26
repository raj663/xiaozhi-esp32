#ifndef OLED_DISPLAY_H
#define OLED_DISPLAY_H

#include "lvgl_display.h"

#include <cstdint>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>

#ifndef SH1106_X_OFFSET
#define SH1106_X_OFFSET 2
#endif

#ifndef OLED_SH1106_DIRECT_FLUSH
#define OLED_SH1106_DIRECT_FLUSH 1
#endif

#ifndef OLED_SH1106_PX_HEADER_BYTES
#define OLED_SH1106_PX_HEADER_BYTES 8
#endif

// 0 = MSB-first per byte, 1 = LSB-first per byte (flip only if dots/stripes remain)
#ifndef OLED_SH1106_I1_LSB_FIRST
#define OLED_SH1106_I1_LSB_FIRST 0
#endif

#ifndef OLED_SH1106_INVERT_PIXELS
#define OLED_SH1106_INVERT_PIXELS 0
#endif

class OledDisplay : public LvglDisplay {
private:
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;

    bool mirror_x_ = false;
    bool mirror_y_ = false;

    lv_obj_t* top_bar_ = nullptr;
    lv_obj_t* status_bar_ = nullptr;
    lv_obj_t* content_ = nullptr;
    lv_obj_t* content_left_ = nullptr;
    lv_obj_t* content_right_ = nullptr;
    lv_obj_t* container_ = nullptr;
    lv_obj_t* side_bar_ = nullptr;
    lv_obj_t* emotion_label_ = nullptr;
    lv_obj_t* chat_message_label_ = nullptr;

    virtual bool Lock(int timeout_ms = 0) override;
    virtual void Unlock() override;

    void SetupUI_128x64();
    void SetupUI_128x32();

    void StopEmotionAnimation();
    void StartHeartbeatAnimation(uint32_t period_ms = 760);

public:
    OledDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                int height, bool mirror_x, bool mirror_y);
    ~OledDisplay();

    virtual void SetupUI() override;
    virtual void SetChatMessage(const char* role, const char* content) override;
    virtual void RemoveChatMessage(const char* role, const char* content) override;
    virtual bool SetEmotion(const char* emotion) override;
    virtual void SetTheme(Theme* theme) override;
    virtual bool IsMonochrome() const override { return true; }
    void SetPowerSaveMode(bool on) override;
};

#endif  // OLED_DISPLAY_H
