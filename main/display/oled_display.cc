#include "oled_display.h"
#include "assets/lang_config.h"
#include "lvgl_font.h"
#include "lvgl_theme.h"
#include "settings.h"

#include <algorithm>
#include <cstring>
#include <string>

#include <esp_err.h>
#include <esp_log.h>
#include <esp_lvgl_port.h>
#include <material_symbols.h>
#include <noto_emoji.h>

#define TAG "OledDisplay"

#ifndef SH1106_X_OFFSET
#define SH1106_X_OFFSET 2
#endif

#ifndef OLED_SH1106_DIRECT_FLUSH
#define OLED_SH1106_DIRECT_FLUSH 1
#endif

#ifndef OLED_SH1106_PX_HEADER_BYTES
#define OLED_SH1106_PX_HEADER_BYTES 8
#endif

// LVGL v9 I1 is MSB-first per byte by default
#ifndef OLED_SH1106_I1_LSB_FIRST
#define OLED_SH1106_I1_LSB_FIRST 0
#endif

#ifndef OLED_SH1106_INVERT_PIXELS
#define OLED_SH1106_INVERT_PIXELS 0
#endif

LV_FONT_DECLARE(BUILTIN_TEXT_FONT);
LV_FONT_DECLARE(BUILTIN_ICON_FONT);
LV_FONT_DECLARE(font_material_symbols_30_1);
LV_FONT_DECLARE(font_noto_emoji_30_1);

namespace {

struct Sh1106FlushCtx {
    esp_lcd_panel_io_handle_t io = nullptr;
    int x_offset = SH1106_X_OFFSET;
    int width = 128;
    int height = 64;
    bool mirror_x = false;
    bool mirror_y = false;
};

static Sh1106FlushCtx g_sh1106_ctx;

static void sh1106_write_page(esp_lcd_panel_io_handle_t io, int page, int col_start,
                              const uint8_t* data, size_t len) {
    if (io == nullptr || data == nullptr || len == 0) {
        return;
    }
    const int col = std::max(0, col_start + g_sh1106_ctx.x_offset);
    const uint8_t page_cmd = static_cast<uint8_t>(0xB0 | (page & 0x07));
    const uint8_t col_low = static_cast<uint8_t>(0x00 | (col & 0x0F));
    const uint8_t col_high = static_cast<uint8_t>(0x10 | ((col >> 4) & 0x0F));

    esp_lcd_panel_io_tx_param(io, page_cmd, nullptr, 0);
    esp_lcd_panel_io_tx_param(io, col_low, nullptr, 0);
    esp_lcd_panel_io_tx_param(io, col_high, nullptr, 0);
    esp_lcd_panel_io_tx_color(io, -1, data, len);
}

#if OLED_SH1106_DIRECT_FLUSH
static inline bool read_i1_pixel(const uint8_t* src, size_t src_size, int stride, int x, int y) {
    if (src == nullptr || stride <= 0 || x < 0 || y < 0) {
        return false;
    }
    const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(stride) +
                       static_cast<size_t>(x >> 3);
    if (idx >= src_size) {
        return false;
    }
    const uint8_t byte = src[idx];
#if OLED_SH1106_I1_LSB_FIRST
    bool on = ((byte >> (x & 7)) & 0x01) != 0;
#else
    bool on = ((byte >> (7 - (x & 7))) & 0x01) != 0;
#endif
#if OLED_SH1106_INVERT_PIXELS
    on = !on;
#endif
    return on;
}

static void sh1106_lvgl_flush_cb(lv_display_t* disp, const lv_area_t* area, uint8_t* px_map) {
    if (area == nullptr || px_map == nullptr || g_sh1106_ctx.io == nullptr) {
        if (disp != nullptr) {
            lv_display_flush_ready(disp);
        }
        return;
    }

    const int width = std::clamp(g_sh1106_ctx.width, 1, 128);
    const int height = std::clamp(g_sh1106_ctx.height, 8, 64);
    const int max_page = (height / 8) - 1;

    const int x1 = std::max(0, static_cast<int>(area->x1));
    const int y1 = std::max(0, static_cast<int>(area->y1));
    const int x2 = std::min(width - 1, static_cast<int>(area->x2));
    const int y2 = std::min(height - 1, static_cast<int>(area->y2));

    if (x1 > x2 || y1 > y2) {
        lv_display_flush_ready(disp);
        return;
    }

    const int area_w = x2 - x1 + 1;
    const int area_h = y2 - y1 + 1;

    lv_color_format_t cf = (disp != nullptr) ? lv_display_get_color_format(disp)
                                             : LV_COLOR_FORMAT_I1;
    int stride = lv_draw_buf_width_to_stride(static_cast<uint32_t>(area_w), cf);
    if (stride <= 0) {
        stride = (area_w + 7) / 8;
    }

    const int full_stride = (width + 7) / 8;
    const bool full_width_area = (x1 == 0 && area_w == width);
    const int use_stride = full_width_area ? full_stride : stride;
    const size_t expected_pixel_bytes =
        static_cast<size_t>(use_stride) * static_cast<size_t>(area_h);

    static bool logged = false;
    if (!logged) {
        logged = true;
        ESP_LOGI(TAG, "disp cf=%d stride=%d area=(%d,%d)-(%d,%d) px=%02X %02X %02X %02X %02X %02X %02X %02X",
                 static_cast<int>(cf), use_stride, x1, y1, x2, y2,
                 px_map[0], px_map[1], px_map[2], px_map[3],
                 px_map[4], px_map[5], px_map[6], px_map[7]);
    }

    const uint8_t* src = px_map;
    size_t src_size = expected_pixel_bytes;
#if OLED_SH1106_PX_HEADER_BYTES >= 8
    // Skip 8-byte palette/header only when buffer has explicit LVGL header signature
    if (expected_pixel_bytes > 16 &&
        px_map[0] == 0x00 && px_map[1] == 0x00 && px_map[2] == 0x00 && px_map[3] == 0x00 &&
        px_map[4] == 0xFF && px_map[5] == 0xFF && px_map[6] == 0xFF && px_map[7] == 0xFF) {
        src = px_map + 8;
    }
#endif

    const int page_start = y1 / 8;
    const int page_end = y2 / 8;

    for (int page = page_start; page <= page_end; page++) {
        uint8_t page_buf[128] = {0};
        const int page_y0 = page * 8;

        for (int dx = 0; dx < area_w; dx++) {
            uint8_t col_bits = 0;
            for (int bit = 0; bit < 8; bit++) {
                const int py = page_y0 + bit;
                if (py < y1 || py > y2) {
                    continue;
                }
                const int local_y = py - y1;
                if (local_y >= area_h) {
                    continue;
                }
                if (read_i1_pixel(src, src_size, use_stride, dx, local_y)) {
                    col_bits |= static_cast<uint8_t>(1u << bit);
                }
            }
            const int dst_x = g_sh1106_ctx.mirror_x ? ((width - 1) - (x1 + dx)) : (x1 + dx);
            if (dst_x >= 0 && dst_x < width) {
                page_buf[dst_x] = col_bits;
            }
        }

        const int out_page = g_sh1106_ctx.mirror_y ? (max_page - page) : page;
        sh1106_write_page(g_sh1106_ctx.io, out_page, 0, page_buf, static_cast<size_t>(width));
    }

    lv_display_flush_ready(disp);
}
#endif

static void heartbeat_scale_anim_cb(void* var, int32_t value) {
    auto* obj = static_cast<lv_obj_t*>(var);
    if (obj != nullptr) {
        lv_obj_set_style_transform_scale(obj, value, 0);
    }
}

}  // namespace

void OledDisplay::StopEmotionAnimation() {
    if (emotion_label_ == nullptr) {
        return;
    }
    lv_anim_delete(emotion_label_, heartbeat_scale_anim_cb);
    lv_obj_set_style_transform_scale(emotion_label_, 256, 0);
}

void OledDisplay::StartHeartbeatAnimation(uint32_t period_ms) {
    if (emotion_label_ == nullptr) {
        return;
    }
    lv_anim_delete(emotion_label_, heartbeat_scale_anim_cb);
    lv_obj_set_style_transform_pivot_x(emotion_label_, lv_pct(50), 0);
    lv_obj_set_style_transform_pivot_y(emotion_label_, lv_pct(50), 0);

    lv_anim_t anim;
    lv_anim_init(&anim);
    lv_anim_set_var(&anim, emotion_label_);
    lv_anim_set_exec_cb(&anim, heartbeat_scale_anim_cb);
    lv_anim_set_values(&anim, 232, 300);
    lv_anim_set_duration(&anim, period_ms / 2);
    lv_anim_set_playback_duration(&anim, period_ms / 2);
    lv_anim_set_repeat_count(&anim, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_path_cb(&anim, lv_anim_path_ease_in_out);
    lv_anim_start(&anim);
}

OledDisplay::OledDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                         int width, int height, bool mirror_x, bool mirror_y)
    : panel_io_(panel_io), panel_(panel), mirror_x_(mirror_x), mirror_y_(mirror_y) {
    width_ = width;
    height_ = height;

    g_sh1106_ctx.io = panel_io_;
    g_sh1106_ctx.x_offset = SH1106_X_OFFSET;
    g_sh1106_ctx.width = width_;
    g_sh1106_ctx.height = height_;
    g_sh1106_ctx.mirror_x = mirror_x;
    g_sh1106_ctx.mirror_y = mirror_y;

    auto text_font = std::make_shared<LvglBuiltInFont>(&BUILTIN_TEXT_FONT);
    auto icon_font = std::make_shared<LvglBuiltInFont>(&BUILTIN_ICON_FONT);
    auto large_icon_font = std::make_shared<LvglBuiltInFont>(&font_material_symbols_30_1);
    auto emoji_font = std::make_shared<LvglBuiltInFont>(&font_noto_emoji_30_1);

    auto dark_theme = new LvglTheme("dark");
    dark_theme->set_text_font(text_font);
    dark_theme->set_icon_font(icon_font);
    dark_theme->set_large_icon_font(large_icon_font);
    dark_theme->set_emoji_font(emoji_font);

    auto& theme_manager = LvglThemeManager::GetInstance();
    theme_manager.RegisterTheme("dark", dark_theme);
    current_theme_ = dark_theme;

    ESP_LOGI(TAG, "Initialize LVGL");
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_priority = 1;
    port_cfg.task_stack = 6144;
#if CONFIG_SOC_CPU_CORES_NUM > 1
    port_cfg.task_affinity = 1;
#endif
    lvgl_port_init(&port_cfg);

    ESP_LOGI(TAG, "Adding OLED display");
    const lvgl_port_display_cfg_t display_cfg = {
        .io_handle = panel_io_,
        .panel_handle = panel_,
        .control_handle = nullptr,
        .buffer_size = static_cast<uint32_t>(width_ * height_),
        .double_buffer = false,
        .trans_size = 0,
        .hres = static_cast<uint32_t>(width_),
        .vres = static_cast<uint32_t>(height_),
        .monochrome = true,
        .rotation =
            {
                .swap_xy = false,
                .mirror_x = mirror_x,
                .mirror_y = mirror_y,
            },
        .flags =
            {
                .buff_dma = 1,
                .buff_spiram = 0,
                .sw_rotate = 0,
                .full_refresh = 0,
                .direct_mode = 0,
            },
    };

    display_ = lvgl_port_add_disp(&display_cfg);
    if (display_ == nullptr) {
        ESP_LOGE(TAG, "Failed to add display");
        return;
    }

#if OLED_SH1106_DIRECT_FLUSH
    lv_display_set_flush_cb(display_, sh1106_lvgl_flush_cb);
#endif
}

void OledDisplay::SetupUI() {
    if (setup_ui_called_) {
        ESP_LOGW(TAG, "SetupUI() called multiple times, skipping duplicate call");
        return;
    }

    Display::SetupUI();
    if (height_ == 64) {
        SetupUI_128x64();
    } else {
        SetupUI_128x32();
    }
}

OledDisplay::~OledDisplay() {
    StopEmotionAnimation();

    if (content_ != nullptr) {
        lv_obj_del(content_);
    }

    bool is_128x64_layout = (top_bar_ != nullptr);
    if (status_bar_ != nullptr && is_128x64_layout) {
        status_label_ = nullptr;
        notification_label_ = nullptr;
        lv_obj_del(status_bar_);
    }
    if (top_bar_ != nullptr) {
        network_label_ = nullptr;
        mute_label_ = nullptr;
        battery_label_ = nullptr;
        lv_obj_del(top_bar_);
    }
    if (side_bar_ != nullptr) {
        if (!is_128x64_layout) {
            status_label_ = nullptr;
            notification_label_ = nullptr;
            network_label_ = nullptr;
            mute_label_ = nullptr;
            battery_label_ = nullptr;
        }
        lv_obj_del(side_bar_);
    }
    if (container_ != nullptr) {
        lv_obj_del(container_);
    }

    if (panel_ != nullptr) {
        esp_lcd_panel_del(panel_);
    }
    if (panel_io_ != nullptr) {
        esp_lcd_panel_io_del(panel_io_);
    }
    lvgl_port_deinit();
}

bool OledDisplay::Lock(int timeout_ms) { return lvgl_port_lock(timeout_ms); }

void OledDisplay::Unlock() { lvgl_port_unlock(); }

void OledDisplay::SetChatMessage(const char* role, const char* content) {
    DisplayLockGuard lock(this);
    if (chat_message_label_ == nullptr) {
        return;
    }

    std::string content_str = (content != nullptr) ? content : "";
    std::replace(content_str.begin(), content_str.end(), '\n', ' ');
    if (role != nullptr && std::strcmp(role, "love") == 0 && !content_str.empty()) {
        content_str = "♥ " + content_str;
    }

    lv_anim_delete(chat_message_label_, nullptr);
    if (content_right_ == nullptr) {
        lv_label_set_text(chat_message_label_, content_str.c_str());
    } else {
        if (content_str.empty()) {
            lv_obj_add_flag(content_right_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_label_set_text(chat_message_label_, content_str.c_str());
            lv_obj_remove_flag(content_right_, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void OledDisplay::RemoveChatMessage(const char* role, const char* content) {
    (void)role;
    DisplayLockGuard lock(this);
    if (chat_message_label_ == nullptr || content == nullptr) {
        return;
    }
    std::string content_str = content;
    std::replace(content_str.begin(), content_str.end(), '\n', ' ');
    if (content_str != lv_label_get_text(chat_message_label_)) {
        return;
    }
    lv_anim_delete(chat_message_label_, nullptr);
    lv_label_set_text(chat_message_label_, "");
    if (content_right_ != nullptr) {
        lv_obj_add_flag(content_right_, LV_OBJ_FLAG_HIDDEN);
    }
}

void OledDisplay::SetupUI_128x64() {
    DisplayLockGuard lock(this);

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();
    auto large_icon_font = lvgl_theme->large_icon_font()->font();

    auto screen = lv_screen_active();
    lv_obj_set_style_text_font(screen, text_font, 0);
    lv_obj_set_style_text_color(screen, lv_color_black(), 0);

    container_ = lv_obj_create(screen);
    lv_obj_set_size(container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_flex_flow(container_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(container_, 0, 0);
    lv_obj_set_style_border_width(container_, 0, 0);
    lv_obj_set_style_pad_row(container_, 0, 0);

    top_bar_ = lv_obj_create(container_);
    lv_obj_set_size(top_bar_, LV_HOR_RES, 16);
    lv_obj_set_style_radius(top_bar_, 0, 0);
    lv_obj_set_style_bg_opa(top_bar_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(top_bar_, 0, 0);
    lv_obj_set_style_pad_all(top_bar_, 0, 0);
    lv_obj_set_flex_flow(top_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_bar_, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(top_bar_, LV_SCROLLBAR_MODE_OFF);

    network_label_ = lv_label_create(top_bar_);
    lv_label_set_text(network_label_, "");
    lv_obj_set_style_text_font(network_label_, icon_font, 0);

    lv_obj_t* right_icons = lv_obj_create(top_bar_);
    lv_obj_set_size(right_icons, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(right_icons, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(right_icons, 0, 0);
    lv_obj_set_style_pad_all(right_icons, 0, 0);
    lv_obj_set_flex_flow(right_icons, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right_icons, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    mute_label_ = lv_label_create(right_icons);
    lv_label_set_text(mute_label_, "");
    lv_obj_set_style_text_font(mute_label_, icon_font, 0);

    battery_label_ = lv_label_create(right_icons);
    lv_label_set_text(battery_label_, "");
    lv_obj_set_style_text_font(battery_label_, icon_font, 0);

    status_bar_ = lv_obj_create(screen);
    lv_obj_set_size(status_bar_, LV_HOR_RES, 16);
    lv_obj_set_style_radius(status_bar_, 0, 0);
    lv_obj_set_style_bg_opa(status_bar_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(status_bar_, 0, 0);
    lv_obj_set_style_pad_all(status_bar_, 0, 0);
    lv_obj_set_scrollbar_mode(status_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(status_bar_, LV_LAYOUT_NONE, 0);
    lv_obj_align(status_bar_, LV_ALIGN_TOP_MID, 0, 0);

    notification_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(notification_label_, LV_HOR_RES);
    lv_obj_set_style_text_align(notification_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(notification_label_, "");
    lv_obj_align(notification_label_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);

    status_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(status_label_, LV_HOR_RES);
    lv_label_set_long_mode(status_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(status_label_, Lang::Strings::INITIALIZING);
    lv_obj_align(status_label_, LV_ALIGN_CENTER, 0, 0);

    content_ = lv_obj_create(container_);
    lv_obj_set_scrollbar_mode(content_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_radius(content_, 0, 0);
    lv_obj_set_style_pad_all(content_, 0, 0);
    lv_obj_set_width(content_, LV_HOR_RES);
    lv_obj_set_flex_grow(content_, 1);
    lv_obj_set_flex_flow(content_, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_flex_main_place(content_, LV_FLEX_ALIGN_CENTER, 0);

    content_left_ = lv_obj_create(content_);
    lv_obj_set_size(content_left_, 32, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(content_left_, 0, 0);
    lv_obj_set_style_border_width(content_left_, 0, 0);

    emotion_label_ = lv_label_create(content_left_);
    lv_obj_set_style_text_font(emotion_label_, large_icon_font, 0);
    lv_label_set_text(emotion_label_, MATERIAL_SYMBOLS_ROBOT_2);
    lv_obj_center(emotion_label_);
    lv_obj_set_style_pad_top(emotion_label_, 8, 0);

    content_right_ = lv_obj_create(content_);
    lv_obj_set_size(content_right_, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(content_right_, 0, 0);
    lv_obj_set_style_border_width(content_right_, 0, 0);
    lv_obj_set_flex_grow(content_right_, 1);
    lv_obj_add_flag(content_right_, LV_OBJ_FLAG_HIDDEN);

    chat_message_label_ = lv_label_create(content_right_);
    lv_label_set_text(chat_message_label_, "");
    lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_width(chat_message_label_, width_ - 32);
    lv_obj_set_style_pad_top(chat_message_label_, 14, 0);

    static lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_delay(&a, 1000);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_obj_set_style_anim(chat_message_label_, &a, LV_PART_MAIN);
    lv_obj_set_style_anim_duration(chat_message_label_, lv_anim_speed_clamped(60, 300, 60000),
                                   LV_PART_MAIN);

    low_battery_popup_ = lv_obj_create(screen);
    lv_obj_set_scrollbar_mode(low_battery_popup_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(low_battery_popup_, LV_HOR_RES * 0.9, text_font->line_height * 2);
    lv_obj_align(low_battery_popup_, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(low_battery_popup_, lv_color_black(), 0);
    lv_obj_set_style_radius(low_battery_popup_, 10, 0);
    low_battery_label_ = lv_label_create(low_battery_popup_);
    lv_label_set_text(low_battery_label_, Lang::Strings::BATTERY_NEED_CHARGE);
    lv_obj_set_style_text_color(low_battery_label_, lv_color_white(), 0);
    lv_obj_center(low_battery_label_);
    lv_obj_add_flag(low_battery_popup_, LV_OBJ_FLAG_HIDDEN);
}

void OledDisplay::SetupUI_128x32() {
    DisplayLockGuard lock(this);

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();
    auto large_icon_font = lvgl_theme->large_icon_font()->font();

    auto screen = lv_screen_active();
    lv_obj_set_style_text_font(screen, text_font, 0);

    container_ = lv_obj_create(screen);
    lv_obj_set_size(container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_flex_flow(container_, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_all(container_, 0, 0);
    lv_obj_set_style_border_width(container_, 0, 0);
    lv_obj_set_style_pad_column(container_, 0, 0);

    content_ = lv_obj_create(container_);
    lv_obj_set_size(content_, 32, 32);
    lv_obj_set_style_pad_all(content_, 0, 0);
    lv_obj_set_style_border_width(content_, 0, 0);
    lv_obj_set_style_radius(content_, 0, 0);

    emotion_label_ = lv_label_create(content_);
    lv_obj_set_style_text_font(emotion_label_, large_icon_font, 0);
    lv_label_set_text(emotion_label_, MATERIAL_SYMBOLS_ROBOT_2);
    lv_obj_center(emotion_label_);

    side_bar_ = lv_obj_create(container_);
    lv_obj_set_size(side_bar_, width_ - 32, 32);
    lv_obj_set_flex_flow(side_bar_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(side_bar_, 0, 0);
    lv_obj_set_style_border_width(side_bar_, 0, 0);
    lv_obj_set_style_radius(side_bar_, 0, 0);
    lv_obj_set_style_pad_row(side_bar_, 0, 0);

    status_bar_ = lv_obj_create(side_bar_);
    lv_obj_set_size(status_bar_, width_ - 32, 16);
    lv_obj_set_style_radius(status_bar_, 0, 0);
    lv_obj_set_flex_flow(status_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_all(status_bar_, 0, 0);
    lv_obj_set_style_border_width(status_bar_, 0, 0);
    lv_obj_set_style_pad_column(status_bar_, 0, 0);

    status_label_ = lv_label_create(status_bar_);
    lv_obj_set_flex_grow(status_label_, 1);
    lv_obj_set_style_pad_left(status_label_, 2, 0);
    lv_label_set_text(status_label_, Lang::Strings::INITIALIZING);

    notification_label_ = lv_label_create(status_bar_);
    lv_obj_set_flex_grow(notification_label_, 1);
    lv_obj_set_style_pad_left(notification_label_, 2, 0);
    lv_label_set_text(notification_label_, "");
    lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);

    mute_label_ = lv_label_create(status_bar_);
    lv_label_set_text(mute_label_, "");
    lv_obj_set_style_text_font(mute_label_, icon_font, 0);

    network_label_ = lv_label_create(status_bar_);
    lv_label_set_text(network_label_, "");
    lv_obj_set_style_text_font(network_label_, icon_font, 0);

    battery_label_ = lv_label_create(status_bar_);
    lv_label_set_text(battery_label_, "");
    lv_obj_set_style_text_font(battery_label_, icon_font, 0);

    chat_message_label_ = lv_label_create(side_bar_);
    lv_obj_set_size(chat_message_label_, width_ - 32, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_left(chat_message_label_, 2, 0);
    lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(chat_message_label_, "");

    static lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_delay(&a, 1000);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_obj_set_style_anim(chat_message_label_, &a, LV_PART_MAIN);
    lv_obj_set_style_anim_duration(chat_message_label_, lv_anim_speed_clamped(60, 300, 60000),
                                   LV_PART_MAIN);
}

bool OledDisplay::SetEmotion(const char* emotion) {
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    const char* emotion_name = (emotion != nullptr) ? emotion : "";
    const bool is_love = (std::strcmp(emotion_name, "love") == 0 ||
                          std::strcmp(emotion_name, "heart") == 0 ||
                          std::strcmp(emotion_name, "heartbeat") == 0);

    const char* utf8 = is_love ? "♥" : noto_emoji_get_utf8(emotion_name);
    const lv_font_t* emotion_font = is_love ? lvgl_theme->text_font()->font()
                                            : lvgl_theme->emoji_font()->font();
    if (utf8 == nullptr) {
        utf8 = material_symbols_get_utf8(emotion_name);
        emotion_font = lvgl_theme->large_icon_font()->font();
    }

    DisplayLockGuard lock(this);
    if (emotion_label_ == nullptr) {
        return false;
    }
    if (utf8 != nullptr) {
        lv_obj_set_style_text_font(emotion_label_, emotion_font, 0);
        lv_label_set_text(emotion_label_, utf8);
        if (is_love) {
            StartHeartbeatAnimation(760);
        } else {
            StopEmotionAnimation();
        }
        return true;
    }
    StopEmotionAnimation();
    lv_obj_set_style_text_font(emotion_label_, lvgl_theme->emoji_font()->font(), 0);
    lv_label_set_text(emotion_label_, NOTO_EMOJI_NEUTRAL);
    return false;
}

void OledDisplay::SetTheme(Theme* theme) {
    DisplayLockGuard lock(this);

    auto lvgl_theme = static_cast<LvglTheme*>(theme);
    auto text_font = lvgl_theme->text_font()->font();

    auto screen = lv_screen_active();
    lv_obj_set_style_text_font(screen, text_font, 0);
}

void OledDisplay::SetPowerSaveMode(bool on) {
    if (panel_) {
        static constexpr char kPowerSaveDisplayOffKey[] = "ps_display_off";
        static_assert(sizeof(kPowerSaveDisplayOffKey) <= NVS_KEY_NAME_MAX_SIZE,
                      "NVS key name must fit in 15 characters");
        Settings settings("wifi", false);
        if (settings.GetBool(kPowerSaveDisplayOffKey, false)) {
            esp_lcd_panel_disp_on_off(panel_, !on);
        }
    }
    LvglDisplay::SetPowerSaveMode(on);
}
