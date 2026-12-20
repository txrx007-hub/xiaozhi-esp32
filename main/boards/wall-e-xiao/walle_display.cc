#include "walle_display.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_lcd_panel_ops.h>
#include <esp_random.h>

#include "application.h"
#include "assets/lang_config.h"
#include "config.h"
#include "lvgl_theme.h"
#include "wifi_manager.h"

#ifdef WALLE_BOOT_GIF   // boot.gif, built into the app by main/CMakeLists.txt when the file is there
extern const uint8_t boot_gif_start[] asm("_binary_boot_gif_start");
extern const uint8_t boot_gif_end[] asm("_binary_boot_gif_end");
#endif

#define TAG "WalleDisplay"

// The stock top bar's icon font: compiled in and never swapped (unlike the theme's text font), so the clock's Wi-Fi icon may use it.
LV_FONT_DECLARE(BUILTIN_ICON_FONT);
LV_FONT_DECLARE(walle_euro_font);   // walle_euro_font.c: Montserrat 14 plus the euro sign (neither Montserrat nor Noto Sans has it)

namespace {

// Idle clock palette (port of the polunzh idle-clock idea to 240x240)
constexpr uint32_t kClockBg = 0x061418;
constexpr uint32_t kClockOn = 0x2ee6d6;
constexpr uint32_t kClockGhost = 0x0d2a2c;
constexpr uint32_t kClockText = 0x7ee7df;

// Wi-Fi bars: a lit bar has its own colour, smallest to tallest red, orange, dark orange, green, bright green (a full, good signal);
// an unlit one is the dark grey of the example picture (it stands out from the black screen)
constexpr uint32_t kWifiLit[] = {0xe53935, 0xff9800, 0xe65100, 0x43a047, 0x22ee66};
constexpr uint32_t kWifiOff = 0x4b4b4b;
// Where the icon's top left corner sits on the screen: the top bar's padding (8 px left, 4 px and the row's slack above) wasted pixels
constexpr int kWifiLeft = 2;
constexpr int kWifiTop = 2;

// 7-segment layout: digit box and segment thickness
constexpr int kDigitW = 44;
constexpr int kDigitH = 84;
constexpr int kSegT = 9;
constexpr int kDigitsTop = 70;
// x of the four digits: [d0] 8 [d1] 24 (colon) [d2] 8 [d3], centred on 240 px
constexpr int kDigitX[4] = {12, 64, 132, 184};

// Segments a..g as bits 0..6
constexpr uint8_t kDigitSegments[10] = {
    0x3F,  // 0: a b c d e f
    0x06,  // 1: b c
    0x5B,  // 2: a b d e g
    0x4F,  // 3: a b c d g
    0x66,  // 4: b c f g
    0x6D,  // 5: a c d f g
    0x7D,  // 6: a c d e f g
    0x07,  // 7: a b c
    0x7F,  // 8: all
    0x6F,  // 9: a b c d f g
};

lv_obj_t* MakeBox(lv_obj_t* parent, int x, int y, int w, int h, uint32_t color, int radius) {
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    return obj;
}

lv_obj_t* MakeLabel(lv_obj_t* parent, const lv_font_t* font, uint32_t color, const char* text) {
    lv_obj_t* label = lv_label_create(parent);
    // A null font (e.g. the theme's font asset hadn't finished loading yet when this label was
    // created) must never reach LVGL: on a style-stripped parent like lv_layer_top()'s boxes,
    // there's no cascaded font to fall back on, and a later full-layout relayout (e.g. entering
    // power save) crashes jumping through the null font's glyph-dispatch table (PC=0 panic).
    lv_obj_set_style_text_font(label, font != nullptr ? font : LV_FONT_DEFAULT, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    lv_label_set_text(label, text);
    return label;
}

void DeleteObjTimer(lv_timer_t* timer) {
    auto* obj = static_cast<lv_obj_t*>(lv_timer_get_user_data(timer));
    if (obj != nullptr) {
        lv_obj_delete(obj);
    }
    lv_timer_delete(timer);
}

// Classic Winamp EQ coloring: green for most of the range, yellow near the top, red only right at
// the peak - not a smooth gradient the whole way, which reads as muddy on a strip this short.
lv_color_t WinampBandColor(uint8_t value) {
    if (value >= 224) {
        return lv_color_hex(0xff0000);
    }
    if (value >= 160) {
        return lv_color_hex(0xffff00);
    }
    return lv_color_hex(0x00ff00);
}

// Speaking visualizer geometry. The strip modes (winamp, scope, mouth) sit where the level bars
// are, between the eyes and the subtitle bar; the canvas modes cover the eyes with a square,
// leaving the status line on top and the subtitle bar at the bottom visible.
constexpr int kStripCenterY = 240 - 57;
constexpr int kScopeWidth = 192;
constexpr int kScopeHeight = 34;
constexpr int kMouthWidth = 110;
constexpr int kCanvasSize = 176;
constexpr int kCanvasTop = 28;
constexpr int kCanvasCenter = kCanvasSize / 2;
constexpr uint32_t kVizCyan = 0x20e0e0;
constexpr float kPi = 3.14159265f;

void SetShown(lv_obj_t* obj, bool shown) {
    if (obj == nullptr || lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN) == !shown) {
        return;
    }
    if (shown) {
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

void DrawLine(lv_layer_t* layer, lv_draw_line_dsc_t* dsc, float x1, float y1, float x2, float y2) {
    dsc->p1.x = static_cast<int32_t>(lroundf(x1));
    dsc->p1.y = static_cast<int32_t>(lroundf(y1));
    dsc->p2.x = static_cast<int32_t>(lroundf(x2));
    dsc->p2.y = static_cast<int32_t>(lroundf(y2));
    lv_draw_line(layer, dsc);
}

// Filled circle (an arc as wide as its radius) or a ring (thinner width).
void DrawCircle(lv_layer_t* layer, int cx, int cy, int radius, int width, uint32_t color,
                int start_deg = 0, int end_deg = 360) {
    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.center.x = cx;
    arc.center.y = cy;
    arc.radius = static_cast<uint16_t>(std::max(1, radius));
    arc.width = std::max(1, width);
    arc.start_angle = start_deg;
    arc.end_angle = end_deg;
    arc.color = lv_color_hex(color);
    lv_draw_arc(layer, &arc);
}

// Music icons 3 and 4 are two ready-made pictures (148 x 148, RGB565) from walle_music_art.inc, made by tools/make_music_art.py. That file is not in git: without it
// those two choices show the drawn icons 1 and 2 instead, and everything else builds as before.
#if __has_include("walle_music_art.inc")
#include "walle_music_art.inc"
#define WALLE_HAS_MUSIC_ART 1
#endif

// Music screen (the eyes are replaced by a headphones picture while music or radio plays). The picture is drawn here, shape by shape, into a 204 x 148 canvas (a 176 x 128 design, scaled):
// two looks, "music icon 1" (one warm colour) and "music icon 2" (colour gradients).
constexpr float kMusicScale = 1.16f;                 // the pictures are designed on a 176 x 128 grid and drawn this much larger
constexpr int kMusicW = 204;                          // 176 * 1.16
constexpr int kMusicH = 148;                          // 128 * 1.16
constexpr int kMusicBufW = 240;                       // the picture buffer holds the biggest picture: "music bars off" enlarges it to fill the screen above the text bar
constexpr int kMusicBufH = 204;
constexpr int kMusicTop = 4;                       // the status line is blank while the music screen shows, so the picture may use that band too
constexpr int kMusicBgTop = 28;                       // the black cover starts below the top bar: its Wi-Fi icon and the dot at the right stay visible
constexpr int kMusicBgBottom = 200;  // black cover down to just above the Winamp strip's bottom / the subtitle bar
constexpr uint32_t kMusicPeach = 0xf3d3b4;

uint32_t Lerp(uint32_t a, uint32_t b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    auto ch = [&](int shift) {
        const float ca = static_cast<float>((a >> shift) & 0xff);
        const float cb = static_cast<float>((b >> shift) & 0xff);
        return static_cast<uint32_t>(lroundf(ca + (cb - ca) * t)) & 0xff;
    };
    return (ch(16) << 16) | (ch(8) << 8) | ch(0);
}

void FillRect(lv_layer_t* layer, int x0, int y0, int x1, int y1, uint32_t color, int radius = 0) {
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = lv_color_hex(color);
    d.radius = radius;
    lv_area_t a = {x0, y0, x1, y1};
    lv_draw_rect(layer, &d, &a);
}

// A rectangle filled row by row with a three-colour vertical gradient (top, middle, bottom); the end rows are rounded off by narrowing them.
void FillGradient(lv_layer_t* layer, int x0, int y0, int x1, int y1, uint32_t top, uint32_t mid, uint32_t bottom, int round_px) {
    const int h = y1 - y0 + 1;
    for (int y = 0; y < h; ++y) {
        const float t = h > 1 ? static_cast<float>(y) / (h - 1) : 0.0f;
        const uint32_t c = t < 0.5f ? Lerp(top, mid, t * 2.0f) : Lerp(mid, bottom, (t - 0.5f) * 2.0f);
        const int edge = y < round_px ? round_px - y : (y >= h - round_px ? y - (h - round_px) + 1 : 0);
        FillRect(layer, x0 + edge / 2, y0 + y, x1 - edge / 2, y0 + y, c);
    }
}

void DrawText(lv_layer_t* layer, const char* text, int x0, int y0, int x1, int y1, uint32_t color, lv_text_align_t align) {
    lv_draw_label_dsc_t label;
    lv_draw_label_dsc_init(&label);
    label.text = text;
    label.font = LV_FONT_DEFAULT;
    label.color = lv_color_hex(color);
    label.align = align;
    label.letter_space = 2;
    for (int dx = 0; dx <= 1; ++dx) {  // drawn twice, one pixel apart: a bolder letter than the small built-in font gives
        lv_area_t area = {x0 + dx, y0, x1 + dx, y1};
        lv_draw_label(layer, &label, &area);
    }
}

}  // namespace

WalleDisplay::WalleDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                           int width, int height, int offset_x, int offset_y, bool mirror_x,
                           bool mirror_y, bool swap_xy)
    : SpiLcdDisplay(panel_io, panel, width, height, offset_x, offset_y, mirror_x, mirror_y,
                    swap_xy) {
    esp_timer_create_args_t args = {};
    args.callback = [](void* arg) {
        auto* self = static_cast<WalleDisplay*>(arg);
        // Emotion changes touch LVGL images; run them in the main task, not the timer task.
        Application::GetInstance().Schedule([self]() {
            std::string emotion;
            {
                std::lock_guard<std::mutex> lock(self->emotion_mutex_);
                if (esp_timer_get_time() < self->hold_until_us_) {
                    return;  // a newer hold is still running
                }
                self->hold_until_us_ = 0;
                emotion = self->auto_emotion_;
            }
            self->ApplyEmotionRecolor(emotion);
            self->SpiLcdDisplay::SetEmotion(emotion.c_str());
        });
    };
    args.arg = this;
    args.name = "emotion_hold";
    esp_timer_create(&args, &hold_timer_);

    {
        DisplayLockGuard lock(this);   // until SetupUI the screen stays black (LVGL's default screen is white)
        lv_obj_set_style_bg_color(lv_screen_active(), lv_color_black(), 0);
        lv_obj_set_style_bg_opa(lv_screen_active(), LV_OPA_COVER, 0);
    }

    esp_timer_create_args_t boot_args = {};
    boot_args.callback = [](void* arg) {
        auto* self = static_cast<WalleDisplay*>(arg);
        Application::GetInstance().Schedule([self]() { self->HideBootSplash(); });   // LVGL work on the main task
    };
    boot_args.arg = this;
    boot_args.name = "boot_splash";
    esp_timer_create(&boot_args, &boot_timer_);

    esp_timer_create_args_t subtitle_args = {};
    subtitle_args.callback = [](void* arg) {
        auto* self = static_cast<WalleDisplay*>(arg);
        const int64_t generation = self->subtitle_generation_;
        // SetChatMessage touches LVGL; run the actual clear on the main task.
        Application::GetInstance().Schedule([self, generation]() {
            if (generation == self->subtitle_generation_) {
                self->ClearSubtitle();
            }
        });
    };
    subtitle_args.arg = this;
    subtitle_args.name = "subtitle_clear";
    esp_timer_create(&subtitle_args, &subtitle_clear_timer_);
}

void WalleDisplay::SetupUI() {
    // One lock for the whole set-up, so no frame is drawn half-way: the stock UI starts in the light theme (a white flash before the dark eyes).
    DisplayLockGuard lock(this);
    SpiLcdDisplay::SetupUI();
    // The eye GIFs (recolored Otto set) are drawn on black, so start in the dark theme,
    // as upstream's Otto board does.
    if (auto* dark = LvglThemeManager::GetInstance().GetTheme("dark"); dark != nullptr) {
        SetTheme(dark);
    }
    // Frame counter for the settings page's FPS: LV_EVENT_RENDER_START fires once per refresh
    // cycle that has something to draw (REFR_READY would also count idle cycles).
    lv_display_add_event_cb(
        lv_display_get_default(),
        [](lv_event_t* e) {
            static_cast<WalleDisplay*>(lv_event_get_user_data(e))->frame_count_.fetch_add(1);
        },
        LV_EVENT_RENDER_START, this);
    // Audit counters (see Stats()): how long each render takes and how much of the screen is marked for redrawing.
    lv_display_add_event_cb(
        lv_display_get_default(),
        [](lv_event_t* e) { static_cast<WalleDisplay*>(lv_event_get_user_data(e))->render_began_us_ = esp_timer_get_time(); },
        LV_EVENT_RENDER_START, this);
    lv_display_add_event_cb(
        lv_display_get_default(),
        [](lv_event_t* e) {
            auto* self = static_cast<WalleDisplay*>(lv_event_get_user_data(e));
            self->render_us_.fetch_add(static_cast<uint64_t>(esp_timer_get_time() - self->render_began_us_));
            self->render_n_.fetch_add(1);
        },
        LV_EVENT_RENDER_READY, this);
    lv_display_add_event_cb(
        lv_display_get_default(),
        [](lv_event_t* e) {
            auto* self = static_cast<WalleDisplay*>(lv_event_get_user_data(e));
            if (const auto* a = static_cast<const lv_area_t*>(lv_event_get_param(e))) {
                self->inv_px_.fetch_add(static_cast<uint64_t>(lv_area_get_width(a)) * static_cast<uint64_t>(lv_area_get_height(a)));
                self->inv_n_.fetch_add(1);
            }
        },
        LV_EVENT_INVALIDATE_AREA, this);
    // Order matters on the top layer: bars under the clock, status dot above everything.
    CreateRadioArt();   // the station cover first: the bars, the icons and the clock all lie over it
    CreateRibbon();
    CreateVisuals();
    CreateWifiBars(network_label_, wifi_bars_);   // over the stock font icon, which stays in place as an invisible spacer
    PlaceWifiCorner();
    CreateCover();   // under the clock (which is created next and lies over it), over the music and game screens' boxes
    CreateClock();
    CreateTicker();   // after the clock, so the strip lies over the idle clock too (the boot splash, created last, still lies over it)
    ApplySubtitleStyle();   // the saved spoken-text style, now that the bottom bar and its label exist
    status_dot_ = MakeBox(lv_layer_top(), width_ - 16, 6, 10, 10, 0xf59e0b, LV_RADIUS_CIRCLE);
    CreateMuteIcon();
    lv_timer_create(
        [](lv_timer_t* t) { static_cast<WalleDisplay*>(lv_timer_get_user_data(t))->UpdateRibbon(); },
        40, this);
    ShowBootSplash();   // last, so it lies over everything on the top layer (the status dot too)
}

void WalleDisplay::CreateWifiBars(lv_obj_t* holder, lv_obj_t** bars) {
    if (holder == nullptr || network_label_ == nullptr) {
        return;
    }
    // As tall as the stock icon's line, so the top bar keeps its height; proportions of the example picture (bar about 0.19 of the height, gap about 0.09, heights 1/5 .. 5/5)
    const lv_font_t* font = lv_obj_get_style_text_font(network_label_, LV_PART_MAIN);
    const int line = std::clamp(font != nullptr ? static_cast<int>(lv_font_get_line_height(font)) : 16, 12, 24);
    const int h_20 = (line * 4 + 2) / 5;   // 20% smaller than the stock icon's line (a 16 px line gives 13 px)
    const int bar_w = std::max(2, (h_20 + 2) / 5);   // width and gaps stay as they were at that height ...
    const int gap = std::max(1, (h_20 + 5) / 10);
    const int h = (h_20 * 9 + 5) / 10;     // ... and the height is 10% less again (13 px gives 12 px)
    const int total_w = kWifiBars * bar_w + (kWifiBars - 1) * gap;
    lv_label_set_long_mode(holder, LV_LABEL_LONG_CLIP);
    lv_obj_set_size(holder, total_w, h);
    lv_obj_set_style_text_opa(holder, LV_OPA_TRANSP, 0);   // the stock glyph is still written into the label by the status bar; it must not show
    lv_obj_remove_flag(holder, LV_OBJ_FLAG_SCROLLABLE);
    for (int i = 0; i < kWifiBars; ++i) {
        const int bar_h = std::max(2, h * (i + 1) / kWifiBars);
        bars[i] = MakeBox(holder, i * (bar_w + gap), h - bar_h, bar_w, bar_h, kWifiOff, 0);
    }
}

void WalleDisplay::PlaceWifiCorner() {
    if (network_label_ == nullptr) {
        return;
    }
    // The top bar pads its icons (8 px from the left edge, 4 px from the top, plus the row's slack above a bar shorter than the row) and the row grows or
    // shrinks when the icons on its right change: draw the eyes' icon up and left by the difference, so that its smallest bar starts kWifiLeft px from the left
    // edge and its tallest kWifiTop px from the top. translate only moves the drawing, the layout (and what is placed relative to the icon's box) stays as it was.
    // Done again with every status bar update, so the icon stays in the corner when the row changes; the clock's copy is put at the same screen place from
    // the same reading, so the two cannot drift apart.
    lv_obj_set_style_translate_x(network_label_, 0, 0);
    lv_obj_set_style_translate_y(network_label_, 0, 0);
    lv_obj_update_layout(network_label_);
    lv_area_t a;
    lv_obj_get_coords(network_label_, &a);
    wifi_dx_ = kWifiLeft - a.x1;
    wifi_dy_ = kWifiTop - a.y1;
    lv_obj_set_style_translate_x(network_label_, wifi_dx_, 0);
    lv_obj_set_style_translate_y(network_label_, wifi_dy_, 0);
    if (clock_wifi_ != nullptr && clock_root_ != nullptr) {
        lv_area_t r;
        lv_obj_get_coords(clock_root_, &r);
        lv_obj_set_style_translate_x(clock_wifi_, 0, 0);
        lv_obj_set_style_translate_y(clock_wifi_, 0, 0);
        lv_obj_set_pos(clock_wifi_, kWifiLeft - r.x1, kWifiTop - r.y1);
    }
    if (cover_wifi_ != nullptr && cover_root_ != nullptr) {   // and the cover wallpaper's copy, at the same screen place
        lv_area_t r;
        lv_obj_get_coords(cover_root_, &r);
        lv_obj_set_style_translate_x(cover_wifi_, 0, 0);
        lv_obj_set_style_translate_y(cover_wifi_, 0, 0);
        lv_obj_set_pos(cover_wifi_, kWifiLeft - r.x1, kWifiTop - r.y1);
    }
    if (radio_wifi_ != nullptr && radio_root_ != nullptr) {   // and the station cover's copy
        lv_area_t r;
        lv_obj_get_coords(radio_root_, &r);
        lv_obj_set_style_translate_x(radio_wifi_, 0, 0);
        lv_obj_set_style_translate_y(radio_wifi_, 0, 0);
        lv_obj_set_pos(radio_wifi_, kWifiLeft - r.x1, kWifiTop - r.y1);
    }
}

void WalleDisplay::PaintWifiBars() {
    for (int i = 0; i < kWifiBars; ++i) {
        const lv_color_t colour = lv_color_hex(wifi_level_ > i ? kWifiLit[i] : kWifiOff);
        if (wifi_bars_[i] != nullptr) {
            lv_obj_set_style_bg_color(wifi_bars_[i], colour, 0);
        }
        if (clock_wifi_bars_[i] != nullptr) {
            lv_obj_set_style_bg_color(clock_wifi_bars_[i], colour, 0);
        }
        if (cover_wifi_bars_[i] != nullptr) {
            lv_obj_set_style_bg_color(cover_wifi_bars_[i], colour, 0);
        }
        if (radio_wifi_bars_[i] != nullptr) {
            lv_obj_set_style_bg_color(radio_wifi_bars_[i], colour, 0);
        }
    }
}

void WalleDisplay::UpdateWifiBars() {
    const int64_t now = esp_timer_get_time();
    if (wifi_read_us_ != 0 && now - wifi_read_us_ < 4 * 1000000LL) {
        return;
    }
    wifi_read_us_ = now;
    auto& wifi = WifiManager::GetInstance();
    int level = 0;
    if (wifi.IsConfigMode()) {
        level = kWifiBars;   // like the stock icon, which showed the full one while the set-up network is open
        wifi_rssi_avg_ = 0;
    } else if (wifi.IsConnected()) {
        const int rssi = wifi.GetRssi();
        wifi_rssi_avg_ = wifi_rssi_avg_ == 0 ? rssi : (wifi_rssi_avg_ * 3 + rssi) / 4;   // a little smoothing: the signal jumps a few dB from one reading to the next
        level = wifi_rssi_avg_ >= -55 ? 5 : wifi_rssi_avg_ >= -65 ? 4 : wifi_rssi_avg_ >= -72 ? 3 : wifi_rssi_avg_ >= -80 ? 2 : 1;
    } else {
        wifi_rssi_avg_ = 0;
    }
    if (level == wifi_level_) {
        return;
    }
    DisplayLockGuard lock(this);
    wifi_level_ = level;
    PaintWifiBars();
}

void WalleDisplay::UpdateStatusBar(bool update_all) {
    SpiLcdDisplay::UpdateStatusBar(update_all);
    UpdateWifiBars();
    {
        DisplayLockGuard lock(this);
        PlaceWifiCorner();
    }
}

int WalleDisplay::Fps() {
    std::lock_guard<std::mutex> lock(fps_mutex_);
    const int64_t now = esp_timer_get_time();
    const uint32_t count = frame_count_.load();
    const int64_t elapsed = now - fps_last_us_;
    if (elapsed >= 800 * 1000) {  // shorter gaps (a second client, a retry) keep the last value
        fps_value_ = static_cast<int>((count - fps_last_count_) * 1000000LL / elapsed);
        fps_last_us_ = now;
        fps_last_count_ = count;
    }
    return fps_value_;
}

void WalleDisplay::SetLevelSources(std::function<int()> output_rms,
                                   std::function<int()> input_rms) {
    output_rms_ = std::move(output_rms);
    input_rms_ = std::move(input_rms);
}

void WalleDisplay::CreateRibbon() {
    constexpr int kBarPitch = 9;  // 6 px bar + 3 px gap
    constexpr int kRibbonHeight = 26;
    const int total_width = kRibbonBars * kBarPitch - 3;
    ribbon_ = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(ribbon_);
    // Between the face and the subtitle bar (which takes the bottom ~34 px).
    lv_obj_set_pos(ribbon_, (width_ - total_width) / 2, height_ - 57 - kRibbonHeight / 2);
    lv_obj_set_size(ribbon_, total_width, kRibbonHeight);
    lv_obj_remove_flag(ribbon_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(ribbon_, LV_OBJ_FLAG_CLICKABLE);
    for (int i = 0; i < kRibbonBars; ++i) {
        ribbon_bars_[i] = MakeBox(ribbon_, i * kBarPitch, kRibbonHeight / 2 - 2, 6, 4, 0x2ee6d6, 2);
    }
    lv_obj_add_flag(ribbon_, LV_OBJ_FLAG_HIDDEN);

    // Same strip, same vertical position: 32 classic-Winamp-style bars (grow up from the bottom,
    // not mirrored around the center - and colored green/yellow/red by how loud each band is,
    // not a single flat color) + peak-hold dots, shown instead of the plain ribbon while speaking
    // when visualizer_mode is winamp (see UpdateRibbon).
    constexpr int kSpectrumBarWidth = 4;
    constexpr int kSpectrumPitch = 6;  // 4 px bar + 2 px gap
    constexpr int kSpectrumWidth = walle_spectrum::kBands * kSpectrumPitch - 2;
    constexpr int kPeakHeight = 2;
    spectrum_root_ = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(spectrum_root_);
    lv_obj_set_pos(spectrum_root_, (width_ - kSpectrumWidth) / 2, height_ - 57 - kRibbonHeight / 2);
    lv_obj_set_size(spectrum_root_, kSpectrumWidth, kRibbonHeight);
    lv_obj_remove_flag(spectrum_root_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(spectrum_root_, LV_OBJ_FLAG_CLICKABLE);
    for (int i = 0; i < walle_spectrum::kBands; ++i) {
        spectrum_bars_[i] = MakeBox(spectrum_root_, i * kSpectrumPitch, kRibbonHeight - 2,
                                    kSpectrumBarWidth, 2, 0x00ff00, 1);
        spectrum_peaks_[i] =
            MakeBox(spectrum_root_, i * kSpectrumPitch, kRibbonHeight - kPeakHeight,
                   kSpectrumBarWidth, kPeakHeight, 0xffffff, 1);
    }
    lv_obj_add_flag(spectrum_root_, LV_OBJ_FLAG_HIDDEN);

    // The Winamp bars as one object (see DrawSpectrum): the same place and size as the strip above.
    spectrum_draw_ = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(spectrum_draw_);
    lv_obj_set_pos(spectrum_draw_, (width_ - kSpectrumWidth) / 2, height_ - 57 - kRibbonHeight / 2);
    lv_obj_set_size(spectrum_draw_, kSpectrumWidth, kRibbonHeight);
    lv_obj_remove_flag(spectrum_draw_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(spectrum_draw_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(
        spectrum_draw_,
        [](lv_event_t* e) { static_cast<WalleDisplay*>(lv_event_get_user_data(e))->DrawSpectrum(lv_event_get_layer(e)); },
        LV_EVENT_DRAW_MAIN, this);
    lv_obj_add_flag(spectrum_draw_, LV_OBJ_FLAG_HIDDEN);
    for (int i = 0; i < walle_spectrum::kBands; ++i) {   // nothing drawn yet: the first frame sets every bar
        bar_h_[i] = -1;
        peak_y_[i] = -1;
        bar_color_[i] = 0xFFFFFFFFu;
    }
}

// Paints the Winamp bars and their peak dots (the draw event of spectrum_draw_): the same look as the objects had, one 4 px bar every 6 px,
// green / yellow / red by how loud the band is, a white 2 px dot at the peak.
void WalleDisplay::DrawSpectrum(lv_layer_t* layer) {
    constexpr int kBarWidth = 4;
    constexpr int kPitch = 6;
    constexpr int kPeakHeight = 2;
    if (!draw_frame_valid_ || layer == nullptr) {
        return;
    }
    lv_area_t box;
    lv_obj_get_coords(spectrum_draw_, &box);
    const int strip_h = spectrum_height_;
    for (int i = 0; i < walle_spectrum::kBands; ++i) {
        const int h = std::max(2, draw_frame_.bands[i] * strip_h / 255);
        const int x = box.x1 + i * kPitch;
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.radius = 1;
        d.bg_color = WinampBandColor(draw_frame_.bands[i]);
        lv_area_t bar = {x, box.y1 + strip_h - h, x + kBarWidth - 1, box.y1 + strip_h - 1};
        lv_draw_rect(layer, &d, &bar);
        const int peak_h = draw_frame_.peaks[i] * strip_h / 255;
        const int peak_y = std::clamp(strip_h - peak_h - kPeakHeight, 0, strip_h - kPeakHeight);
        d.bg_color = lv_color_hex(0xffffff);
        lv_area_t dot = {x, box.y1 + peak_y, x + kBarWidth - 1, box.y1 + peak_y + kPeakHeight - 1};
        lv_draw_rect(layer, &d, &dot);
    }
}

void WalleDisplay::UpdateSpectrumBars() {
    constexpr int kStripHeight = 50;   // winamp and rainbow (the plain ribbon below stays 26 px)
    constexpr int kRibbonBaseHeight = 26;
    constexpr int kPeakHeight = 2;
    if (!spectrum_source_) {
        return;
    }
    const bool rainbow = EffectiveVisualMode() == walle_spectrum::Mode::kRainbow;
    // The spectrum strips are 50 px tall (the plain level ribbon is 26). They keep the same
    // baseline - just above the subtitle bar - so the taller strip grows upward into the lower
    // part of the eyes.
    const int strip_h = kStripHeight;
    if (strip_h != spectrum_height_) {
        spectrum_height_ = strip_h;
        const int baseline = height_ - 57 + kRibbonBaseHeight / 2;
        lv_obj_set_height(spectrum_root_, strip_h);
        lv_obj_set_y(spectrum_root_, baseline - strip_h);
        lv_obj_set_height(spectrum_draw_, strip_h);
        lv_obj_set_y(spectrum_draw_, baseline - strip_h);
    }
    const walle_spectrum::Frame frame = spectrum_source_();
    if (!rainbow) {   // winamp: one object paints the bars; it is redrawn (one redraw request) only when a bar or a peak dot moved
        if (!draw_frame_valid_ || std::memcmp(frame.bands, draw_frame_.bands, sizeof(frame.bands)) != 0 ||
            std::memcmp(frame.peaks, draw_frame_.peaks, sizeof(frame.peaks)) != 0) {
            draw_frame_ = frame;
            draw_frame_valid_ = true;
            lv_obj_invalidate(spectrum_draw_);
        }
        return;
    }
    // Only what changed since the last frame is handed to LVGL: every setter marks the bar's area for redrawing, so a bar that stays put costs nothing.
    for (int i = 0; i < walle_spectrum::kBands; ++i) {
        const int h = std::max(2, frame.bands[i] * strip_h / 255);
        if (h != bar_h_[i]) {
            lv_obj_set_height(spectrum_bars_[i], h);
            lv_obj_set_y(spectrum_bars_[i], strip_h - h);  // grows up from the bottom, not mirrored
            bar_h_[i] = h;
        }
        if (rainbow) {
            // Same bars and peak-hold as winamp, but every bar keeps its own hue, sweeping once
            // around the wheel from green (bar 0) through cyan, blue, violet, magenta, red,
            // orange, yellow and lime - brighter at the bottom, dimmer at the top, with a pale
            // tint of the bar's own color as the peak dot (like the classic rainbow equalizer).
            const uint16_t hue = static_cast<uint16_t>((120 + i * 360 / walle_spectrum::kBands) % 360);
            const uint32_t key = 0x01000000u | hue;
            if (bar_color_[i] != key) {
                lv_obj_set_style_bg_color(spectrum_bars_[i], lv_color_hsv_to_rgb(hue, 100, 50), 0);
                lv_obj_set_style_bg_grad_color(spectrum_bars_[i], lv_color_hsv_to_rgb(hue, 100, 100), 0);
                lv_obj_set_style_bg_grad_dir(spectrum_bars_[i], LV_GRAD_DIR_VER, 0);
                lv_obj_set_style_bg_color(spectrum_peaks_[i], lv_color_hsv_to_rgb(hue, 35, 100), 0);
                bar_color_[i] = key;
            }
        } else {
            const lv_color_t color = WinampBandColor(frame.bands[i]);
            const uint32_t key = lv_color_to_u32(color) & 0x00FFFFFFu;
            if (bar_color_[i] != key) {
                lv_obj_set_style_bg_color(spectrum_bars_[i], color, 0);
                lv_obj_set_style_bg_grad_dir(spectrum_bars_[i], LV_GRAD_DIR_NONE, 0);
                lv_obj_set_style_bg_color(spectrum_peaks_[i], lv_color_hex(0xffffff), 0);
                bar_color_[i] = key;
            }
        }

        const int peak_h = frame.peaks[i] * strip_h / 255;
        const int peak_y = std::clamp(strip_h - peak_h - kPeakHeight, 0, strip_h - kPeakHeight);
        if (peak_y != peak_y_[i]) {
            lv_obj_set_y(spectrum_peaks_[i], peak_y);
            peak_y_[i] = peak_y;
        }
    }
}

void WalleDisplay::UpdateRibbon() {
    constexpr int kRibbonHeight = 26;
    const Ribbon mode = ribbon_mode_.load();
    UpdateGameScreen();   // the tic-tac-toe board (a no-op while no game is on)
    UpdateCoverScreen();  // the Spotify cover wallpaper (a no-op while the voice server sends none)
    UpdateSweep();        // the radar sweep over the cover (a no-op while none is asked for)
    UpdateTickerScreen(); // the scrolling ticker (a no-op while the voice server sends none)
    const bool game_up = game_shown_.load();
    if (ribbon_ == nullptr || spectrum_root_ == nullptr) {
        return;
    }
    UpdateMusicScreen(music_visual_.load() && mode == Ribbon::kOutput && !blank_ && !clock_shown_ && !game_up);
    UpdateRadioArt();     // the radio station's logo over the music screen (after it, so the music screen's state is current)
    if (mode == Ribbon::kOff || blank_ || clock_shown_ || game_up || (music_visual_.load() && !music_bars_.load())) {
        if (ribbon_visible_) {
            lv_obj_add_flag(ribbon_, LV_OBJ_FLAG_HIDDEN);
            ribbon_visible_ = false;
            for (auto& h : ribbon_history_) {
                h = 2;
            }
        }
        if (spectrum_visible_) {
            lv_obj_add_flag(spectrum_root_, LV_OBJ_FLAG_HIDDEN);
            spectrum_visible_ = false;
        }
        if (spectrum_draw_visible_) {
            lv_obj_add_flag(spectrum_draw_, LV_OBJ_FLAG_HIDDEN);
            spectrum_draw_visible_ = false;
        }
        UpdateVisual(walle_spectrum::Mode::kOff);
        return;
    }

    // Teal on the light theme, cyan on the dark one; the plain ribbon's color. The Winamp
    // spectrum bars use their own green/yellow/red coloring instead (see WinampBandColor), so
    // switching visualizer_mode changes the strip's look on purpose.
    auto* theme = static_cast<LvglTheme*>(current_theme_);
    const bool dark_background =
        theme != nullptr && lv_color_brightness(theme->background_color()) < 128;
    const lv_color_t color = lv_color_hex(dark_background ? 0x2ee6d6 : 0x1d9e75);

    const walle_spectrum::Mode visual_mode = EffectiveVisualMode();
    if (mode == Ribbon::kOutput && visual_mode != walle_spectrum::Mode::kOff) {
        if (ribbon_visible_) {
            lv_obj_add_flag(ribbon_, LV_OBJ_FLAG_HIDDEN);
            ribbon_visible_ = false;
        }
        const bool strip = visual_mode == walle_spectrum::Mode::kWinamp ||
                           visual_mode == walle_spectrum::Mode::kRainbow;
        // While music plays the bars move every second tick (12.5 times a second): half the redraws, and the screen no longer competes with the audio for the CPU.
        if (strip && (!music_visual_.load() || (bars_tick_++ & 1u) == 0)) {
            const int64_t began = esp_timer_get_time();
            UpdateSpectrumBars();
            bars_us_.fetch_add(static_cast<uint64_t>(esp_timer_get_time() - began));
            bars_n_.fetch_add(1);
        }
        const bool objects = strip && visual_mode == walle_spectrum::Mode::kRainbow;   // the rainbow strip is made of objects, the Winamp bars are painted
        const bool painted = strip && !objects;
        if (objects != spectrum_visible_) {
            SetShown(spectrum_root_, objects);
            spectrum_visible_ = objects;
        }
        if (painted != spectrum_draw_visible_) {
            SetShown(spectrum_draw_, painted);
            spectrum_draw_visible_ = painted;
        }
        UpdateVisual(visual_mode);
        return;
    }
    if (spectrum_visible_) {
        lv_obj_add_flag(spectrum_root_, LV_OBJ_FLAG_HIDDEN);
        spectrum_visible_ = false;
    }
    if (spectrum_draw_visible_) {
        lv_obj_add_flag(spectrum_draw_, LV_OBJ_FLAG_HIDDEN);
        spectrum_draw_visible_ = false;
    }
    UpdateVisual(walle_spectrum::Mode::kOff);

    int rms = 0;
    if (mode == Ribbon::kOutput && output_rms_) {
        rms = output_rms_();
    } else if (mode == Ribbon::kInput && input_rms_) {
        rms = input_rms_();
    }
    const float db = rms > 0 ? 20.0f * log10f(rms / 32768.0f) : -90.0f;
    int height = static_cast<int>((db + 55.0f) * kRibbonHeight / 45.0f);
    height = height < 2 ? 2 : (height > kRibbonHeight ? kRibbonHeight : height);

    // Scroll left: the newest level enters on the right.
    for (int i = 0; i < kRibbonBars - 1; ++i) {
        ribbon_history_[i] = ribbon_history_[i + 1];
    }
    ribbon_history_[kRibbonBars - 1] = height;

    for (int i = 0; i < kRibbonBars; ++i) {
        const int h = ribbon_history_[i] < 2 ? 2 : ribbon_history_[i];
        lv_obj_set_height(ribbon_bars_[i], h);
        lv_obj_set_y(ribbon_bars_[i], (kRibbonHeight - h) / 2);
        lv_obj_set_style_bg_color(ribbon_bars_[i], color, 0);
    }
    if (!ribbon_visible_) {
        lv_obj_remove_flag(ribbon_, LV_OBJ_FLAG_HIDDEN);
        ribbon_visible_ = true;
    }
}

void WalleDisplay::CreateVisuals() {
    // Oscilloscope: one polyline across the strip.
    scope_line_ = lv_line_create(lv_layer_top());
    lv_obj_set_pos(scope_line_, (width_ - kScopeWidth) / 2, kStripCenterY - kScopeHeight / 2);
    lv_obj_set_style_line_width(scope_line_, 2, 0);
    lv_obj_set_style_line_color(scope_line_, lv_color_hex(kVizCyan), 0);
    lv_obj_set_style_line_rounded(scope_line_, true, 0);
    for (int j = 0; j < walle_spectrum::kWavePoints; ++j) {
        scope_points_[j].x = j * (kScopeWidth - 1) / (walle_spectrum::kWavePoints - 1);
        scope_points_[j].y = kScopeHeight / 2;
    }
    lv_line_set_points(scope_line_, scope_points_, walle_spectrum::kWavePoints);
    lv_obj_remove_flag(scope_line_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(scope_line_, LV_OBJ_FLAG_HIDDEN);

    // Robot mouth: an outlined pill under the eyes that opens with the voice, with 4 teeth.
    mouth_root_ = MakeBox(lv_layer_top(), (width_ - kMouthWidth) / 2, kStripCenterY - 3,
                          kMouthWidth, 6, kVizCyan, LV_RADIUS_CIRCLE);
    lv_obj_set_style_bg_opa(mouth_root_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(mouth_root_, 4, 0);
    lv_obj_set_style_border_color(mouth_root_, lv_color_hex(kVizCyan), 0);
    lv_obj_set_style_clip_corner(mouth_root_, true, 0);
    for (int k = 0; k < 4; ++k) {
        mouth_teeth_[k] = MakeBox(mouth_root_, (k + 1) * kMouthWidth / 5 - 1, 0, 2, 2, kVizCyan, 0);
    }
    lv_obj_add_flag(mouth_root_, LV_OBJ_FLAG_HIDDEN);

    // Square canvas for radial / vu / orb; its pixel buffer is allocated on first use.
    viz_canvas_ = lv_canvas_create(lv_layer_top());
    lv_obj_set_pos(viz_canvas_, (width_ - kCanvasSize) / 2, kCanvasTop);
    lv_obj_remove_flag(viz_canvas_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(viz_canvas_, LV_OBJ_FLAG_HIDDEN);
}

void WalleDisplay::SetStatus(const char* status) {
    // The stock status bar writes the time ("14:05") into the status while idle: that is still Standby, not a conversation.
    const bool is_clock = status != nullptr && strlen(status) == 5 && status[2] == ':';
    if (status != nullptr && !is_clock) {   // the cover wallpaper gives way to the eyes while the robot listens, thinks or speaks
        const bool standby = strcmp(status, Lang::Strings::STANDBY) == 0;
        if (standby && conv_busy_.load()) {
            conv_idle_us_ = esp_timer_get_time();
        }
        conv_busy_ = !standby;
        {   // the state line on the cover: handed to the display's own timer (UpdateCoverScreen), so no other task ever waits for the display lock here
            std::lock_guard<std::mutex> g(cover_status_mutex_);
            cover_status_text_ = standby ? "" : status;
            cover_status_dirty_ = true;
        }
    }
    if (status_quiet_.load()) {
        return;
    }
    SpiLcdDisplay::SetStatus(status);  // keeps the text current, so it is right when the music screen or the game screen closes
    if (music_screen_shown_.load() || game_shown_.load() || cover_shown_.load()) {
        DisplayLockGuard lock(this);
        if (status_label_ != nullptr) {
            lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
            status_hidden_by_cover_ = true;
        }
    }
}

bool WalleDisplay::EnsureMusicCanvas() {
    if (music_buf_ != nullptr) {
        return true;
    }
    const size_t size = LV_CANVAS_BUF_SIZE(kMusicBufW, kMusicBufH, 32, LV_DRAW_BUF_STRIDE_ALIGN);   // ARGB: transparent where nothing is drawn, so the top bar shows through
    music_buf_ = static_cast<uint8_t*>(heap_caps_aligned_alloc(LV_DRAW_BUF_ALIGN, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (music_buf_ == nullptr) {
        ESP_LOGE(TAG, "No memory for the %u byte music picture", (unsigned)size);
        return false;
    }
    music_bg_ = MakeBox(lv_layer_top(), 0, kMusicBgTop, width_, kMusicBgBottom - kMusicBgTop, 0x000000, 0);
    music_canvas_ = lv_canvas_create(lv_layer_top());
    lv_obj_set_pos(music_canvas_, (width_ - kMusicW) / 2, kMusicTop);
    lv_canvas_set_buffer(music_canvas_, music_buf_, kMusicW, kMusicH, LV_COLOR_FORMAT_ARGB8888);
    lv_obj_remove_flag(music_canvas_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(music_bg_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(music_canvas_, LV_OBJ_FLAG_HIDDEN);
    // Behind the Winamp bars, which sit just below the picture and must stay visible.
    lv_obj_move_background(music_canvas_);
    lv_obj_move_background(music_bg_);
    return true;
}

void WalleDisplay::UpdateMusicScreen(bool want) {
    const int icon = music_icon_.load();
    const bool big = !music_bars_.load();   // music bars off: the picture fills the screen down to the text bar
    if (want == music_screen_shown_ && (!want || (icon == music_icon_drawn_ && big == music_big_drawn_))) {
        return;
    }
    if (want) {
        if (!EnsureMusicCanvas()) {
            return;
        }
        if (icon != music_icon_drawn_ || big != music_big_drawn_) {
            DrawMusicIcon(icon == kStationIcon ? 0 : icon, big);   // "station cover": the drawn icon 1 stays underneath, it shows while there is no station picture
            music_icon_drawn_ = icon;
            music_big_drawn_ = big;
        }
        // the black cover: down to just above the Winamp strip, or (no bars) down to the text bar
        const int bar_h = subtitle_bar_h_ > 0 ? subtitle_bar_h_ : 34;
        lv_obj_set_height(music_bg_, (big ? height_ - 2 - bar_h : kMusicBgBottom) - kMusicBgTop);
        SetShown(music_bg_, true);
        SetShown(music_canvas_, true);
        music_screen_shown_ = true;
        ApplyEyeCover();   // eyes and status line out (shared with the game screen)
    } else {
        SetShown(music_bg_, false);
        SetShown(music_canvas_, false);
        music_screen_shown_ = false;
        ApplyEyeCover();   // and back, unless the game screen still covers them
    }
}

void WalleDisplay::DrawMusicIcon(int icon, bool big) {
    // Size and place of the picture. Normal: 204 x 148 near the top (the Winamp bars sit under it). big (music bars off): the picture fills the screen from the top down to the
    // text bar: the ready-made pictures (square) as large as the height allows, the drawn icons (176 x 128 grid) as large as the width allows.
    const int area_h = height_ - 2 - (subtitle_bar_h_ > 0 ? subtitle_bar_h_ : 34);
    float scale = kMusicScale;
    int w = kMusicW, h = kMusicH, px = (width_ - kMusicW) / 2, py = kMusicTop;
#ifdef WALLE_HAS_MUSIC_ART
    const bool art = icon >= 2;
#else
    const bool art = false;
    icon &= 1;   // no picture file in this build: icons 3 and 4 show the drawn icons 1 and 2
#endif
    if (big) {
        if (art) {
            w = h = std::min(area_h, kMusicBufH);
            px = (width_ - w) / 2;
            py = 0;
        } else {
            scale = std::min(static_cast<float>(width_) / 176.0f, static_cast<float>(area_h) / 128.0f);
            w = std::min<int>(kMusicBufW, static_cast<int>(lroundf(176.0f * scale)));
            h = std::min<int>(kMusicBufH, static_cast<int>(lroundf(128.0f * scale)));
            px = (width_ - w) / 2;
            py = (area_h - h) / 2;
        }
    }
    lv_canvas_set_buffer(music_canvas_, music_buf_, w, h, LV_COLOR_FORMAT_ARGB8888);
    lv_obj_set_pos(music_canvas_, px, py);
    lv_canvas_fill_bg(music_canvas_, lv_color_black(), LV_OPA_TRANSP);   // see-through: the black cover behind it does the covering, below the top bar only
#ifdef WALLE_HAS_MUSIC_ART
    if (art) {   // a ready-made picture, written straight into the canvas memory in one go
        // (lv_canvas_set_px per pixel asks the screen to redraw 21,904 times; that took the display lock for a moment and made the radio skip when the picture changed)
        const int64_t began = esp_timer_get_time();
        const uint16_t* pic = icon == 2 ? kMusicArt3 : kMusicArt4;
        auto rgb = [](uint32_t v, uint32_t& r, uint32_t& g, uint32_t& bl) {   // RGB565 -> 8 bit per colour (the 5/6 bit values stretched)
            r = (v >> 8) & 0xF8; r |= r >> 5;
            g = (v >> 3) & 0xFC; g |= g >> 6;
            bl = (v << 3) & 0xF8; bl |= bl >> 5;
        };
        lv_draw_buf_t* buf = lv_canvas_get_draw_buf(music_canvas_);
        if (!big) {
            const int x0 = (w - kMusicArtSize) / 2;
            for (int y = 0; y < kMusicArtSize; ++y) {
                uint32_t* row = reinterpret_cast<uint32_t*>(buf->data + static_cast<size_t>(y) * buf->header.stride) + x0;
                const uint16_t* src = pic + y * kMusicArtSize;
                for (int x = 0; x < kMusicArtSize; ++x) {
                    uint32_t r, g, bl;
                    rgb(src[x], r, g, bl);
                    row[x] = 0xFF000000u | (r << 16) | (g << 8) | bl;   // ARGB8888
                }
            }
        } else {
            // enlarged to w x w with bilinear smoothing (16.16 fixed point; the x positions and weights are worked out once)
            static_assert(kMusicBufW >= 204 && kMusicBufH >= 204, "the buffer must hold the enlarged picture");
            std::vector<uint32_t> xs(w), xf(w);
            for (int x = 0; x < w; ++x) {
                const uint32_t pos = static_cast<uint32_t>((static_cast<uint64_t>(x) * (kMusicArtSize - 1) << 16) / std::max(1, w - 1));
                xs[x] = std::min<uint32_t>(pos >> 16, kMusicArtSize - 2);
                xf[x] = pos - (xs[x] << 16);
                if (xf[x] > 65536) xf[x] = 65536;
            }
            for (int y = 0; y < h; ++y) {
                const uint32_t pos = static_cast<uint32_t>((static_cast<uint64_t>(y) * (kMusicArtSize - 1) << 16) / std::max(1, h - 1));
                const uint32_t y0 = std::min<uint32_t>(pos >> 16, kMusicArtSize - 2);
                uint32_t fy = pos - (y0 << 16);
                if (fy > 65536) fy = 65536;
                const uint16_t* r0 = pic + y0 * kMusicArtSize;
                const uint16_t* r1 = r0 + kMusicArtSize;
                uint32_t* row = reinterpret_cast<uint32_t*>(buf->data + static_cast<size_t>(y) * buf->header.stride);
                for (int x = 0; x < w; ++x) {
                    const uint32_t a = xs[x], fx = xf[x];
                    uint32_t c[4][3];
                    rgb(r0[a], c[0][0], c[0][1], c[0][2]);
                    rgb(r0[a + 1], c[1][0], c[1][1], c[1][2]);
                    rgb(r1[a], c[2][0], c[2][1], c[2][2]);
                    rgb(r1[a + 1], c[3][0], c[3][1], c[3][2]);
                    uint32_t out = 0xFF000000u;
                    for (int ch = 0; ch < 3; ++ch) {
                        const uint64_t top = (static_cast<uint64_t>(c[0][ch]) * (65536 - fx) + static_cast<uint64_t>(c[1][ch]) * fx) >> 16;
                        const uint64_t bot = (static_cast<uint64_t>(c[2][ch]) * (65536 - fx) + static_cast<uint64_t>(c[3][ch]) * fx) >> 16;
                        const uint32_t v = static_cast<uint32_t>((top * (65536 - fy) + bot * fy) >> 16);
                        out |= std::min<uint32_t>(v, 255) << (16 - 8 * ch);
                    }
                    row[x] = out;
                }
            }
        }
        lv_obj_invalidate(music_canvas_);
        ESP_LOGI(TAG, "Music icon %d drawn in %d ms%s", icon + 1, static_cast<int>((esp_timer_get_time() - began) / 1000), big ? " (enlarged, no bars)" : "");
        return;
    }
#endif
    lv_layer_t layer;
    lv_canvas_init_layer(music_canvas_, &layer);
    // The two pictures are designed on a 176 x 128 grid; every position, size and line width goes through k() so they can be drawn larger without redoing the design.
    auto k = [scale](int v) { return static_cast<int>(lroundf(static_cast<float>(v) * scale)); };
    auto kw = [&](int v) { return std::max(1, k(v)); };   // a line never gets thinner than one pixel
    auto rect = [&](int x0, int y0, int x1, int y1, uint32_t color, int radius) { FillRect(&layer, k(x0), k(y0), k(x1), k(y1), color, k(radius)); };
    auto ring = [&](int cx, int cy, int radius, int width, uint32_t color, int a0 = 0, int a1 = 360) { DrawCircle(&layer, k(cx), k(cy), k(radius), kw(width), color, a0, a1); };
    constexpr int cx = 88;   // the middle of the 176 grid
    if (icon == 0) {
        // Music icon 1: peach headphones around a dashed play button, "music player" underneath.
        ring(cx, 56, 48, 10, kMusicPeach, 180, 360);                       // the band
        rect(34, 50, 56, 98, kMusicPeach, 10);                              // left cup
        rect(120, 50, 142, 98, kMusicPeach, 10);                            // right cup
        FillRect(&layer, k(50), k(60), k(52), k(90), 0x000000, 1);          // the slit on the inner edge of each cup
        FillRect(&layer, k(124), k(60), k(126), k(90), 0x000000, 1);
        for (int j = 0; j < 12; ++j) {                                      // the dashed ring, open at the top and the bottom
            ring(cx, 76, 27, 3, kMusicPeach, j * 30 + 7, j * 30 + 23);
        }
        ring(cx, 49, 3, 3, kMusicPeach);
        ring(cx, 103, 3, 3, kMusicPeach);
        lv_draw_triangle_dsc_t tri;
        lv_draw_triangle_dsc_init(&tri);
        tri.color = lv_color_hex(kMusicPeach);
        tri.p[0] = {k(cx - 6), k(64)};
        tri.p[1] = {k(cx - 6), k(88)};
        tri.p[2] = {k(cx + 12), k(76)};
        lv_draw_triangle(&layer, &tri);
        DrawText(&layer, "music player", 0, k(106), w - 1, k(124), kMusicPeach, LV_TEXT_ALIGN_CENTER);
    } else {
        // Music icon 2: a ring that runs from orange through pink to violet, headphones with orange cushions, a play button, "MUSIC PLAYER".
        constexpr uint32_t kStops[4] = {0xe9692f, 0xe6609a, 0xd264b8, 0xa466c8};  // left, top, right, bottom
        for (int j = 0; j < 36; ++j) {
            const int a = j * 10;  // 0 = right, 90 = bottom, 180 = left, 270 = top
            const float pos = static_cast<float>((a + 5 + 180) % 360) / 90.0f;  // 0 at the left, 1 at the top, 2 at the right, 3 at the bottom
            const int i0 = static_cast<int>(pos) % 4;
            ring(cx, 53, 51, 5, Lerp(kStops[i0], kStops[(i0 + 1) % 4], pos - std::floor(pos)), a, (a + 11) % 360);
        }
        ring(cx, 46, 37, 5, 0x3c3c4e, 180, 360);                            // the band
        ring(cx, 46, 37, 2, 0xf29a3a, 200, 270);                            // its coloured edge
        ring(cx, 46, 37, 2, 0xe6609a, 270, 340);
        // left side: lilac outer pad, dark cup, orange cushion; the right side mirrors it
        rect(53, 52, 57, 74, 0x8e7aa8, 2);
        rect(57, 46, 65, 80, 0x2a2a3a, 2);
        FillGradient(&layer, k(65), k(44), k(73), k(82), 0xf9a833, 0xf0582a, 0xb02a5a, k(4));
        rect(119, 52, 123, 74, 0x8e7aa8, 2);
        rect(111, 46, 119, 80, 0x2a2a3a, 2);
        FillGradient(&layer, k(103), k(44), k(111), k(82), 0xf9a833, 0xf0582a, 0xb02a5a, k(4));
        ring(cx, 63, 14, 14, 0x23232f);                                     // the play button
        ring(cx, 63, 14, 1, 0x7a62a8, 200, 340);
        lv_draw_triangle_dsc_t tri;
        lv_draw_triangle_dsc_init(&tri);
        tri.color = lv_color_hex(0xf0582a);
        tri.p[0] = {k(cx - 5), k(55)};
        tri.p[1] = {k(cx - 5), k(71)};
        tri.p[2] = {k(cx + 8), k(63)};
        lv_draw_triangle(&layer, &tri);
        DrawText(&layer, "MUSIC", 0, k(108), k(cx - 4), k(124), 0x56b8d8, LV_TEXT_ALIGN_RIGHT);
        DrawText(&layer, "PLAYER", k(cx + 4), k(108), w - 1, k(124), 0xe0607a, LV_TEXT_ALIGN_LEFT);
    }
    lv_canvas_finish_layer(music_canvas_, &layer);
}

// ---------------------------------------------------------------------------------------------------------------------------- tic-tac-toe screen
// The voice server posts the whole board after every move (POST /api/game). The board is drawn over the eyes, in the same band the music screen uses: a dark panel from
// below the top bar down to the subtitle bar, so Jarvis's spoken words stay visible underneath. Marks draw themselves in (your X first, then Jarvis's O), the last
// move has an amber frame, a won game shows a glowing line through the three squares, and a row of pills keeps the score.
namespace {

constexpr int kGameW = 240;
constexpr int kGameCanvasY = 4;        // the canvas starts in the title band (the top bar's corner icons stay free: the title is centred) and ends at the subtitle bar
constexpr int kGameCanvasH = 200;
constexpr int kGameBgTop = 28;         // the dark panel: from below the top bar ...
constexpr int kGameBgBottom = 204;     // ... to just above the subtitle bar
constexpr int kGameBoardX = 46;        // canvas coordinates (the canvas is at screen y 4)
constexpr int kGameBoardY = 30;
constexpr int kGameBoardS = 148;
constexpr int kGameCellSize = 44;
constexpr int kGameGap = 4;
constexpr int kGamePad = 4;
constexpr int kGameChipY = 182;
constexpr int kGameMarkMs = 240;       // one mark draws itself in this long; a second one (Jarvis's reply) follows right after
constexpr int kGameLineMs = 480;       // the winning line appears when the marks are in
constexpr int64_t kGameExpireUs = 20LL * 60 * 1000 * 1000;   // the screen closes itself when the server has been silent this long
constexpr uint32_t kGBgTop = 0x070b14;
constexpr uint32_t kGBgBottom = 0x101c3a;
constexpr uint32_t kGPanelEdge = 0x2a3a66;
constexpr uint32_t kGPanel = 0x0c1428;
constexpr uint32_t kGCellFill = 0x16213d;
constexpr uint32_t kGCellEdge = 0x26365f;
constexpr uint32_t kGNumber = 0x4f6194;
constexpr uint32_t kGX = 0xff5a5f;       // your mark: coral
constexpr uint32_t kGXCore = 0xffd9db;
constexpr uint32_t kGO = 0x29e0d0;       // Jarvis's mark: teal
constexpr uint32_t kGOCore = 0xcffffa;
constexpr uint32_t kGAmber = 0xffb020;
constexpr uint32_t kGDraw = 0xa9b8e6;

const lv_font_t* GameTitleFont() {
#if defined(LV_FONT_MONTSERRAT_20) && LV_FONT_MONTSERRAT_20
    return &lv_font_montserrat_20;
#else
    return LV_FONT_DEFAULT;
#endif
}

void GBox(lv_layer_t* layer, int x0, int y0, int x1, int y1, uint32_t fill, int radius, uint32_t edge = 0, int edge_w = 0, lv_opa_t opa = LV_OPA_COVER) {
    lv_draw_rect_dsc_t d;
    lv_draw_rect_dsc_init(&d);
    d.bg_color = lv_color_hex(fill);
    d.bg_opa = opa;
    d.radius = radius;
    if (edge_w > 0) {
        d.border_color = lv_color_hex(edge);
        d.border_width = edge_w;
        d.border_opa = opa;
    }
    lv_area_t area = {x0, y0, x1, y1};
    lv_draw_rect(layer, &d, &area);
}

void GLine(lv_layer_t* layer, float x1, float y1, float x2, float y2, int width, uint32_t color, lv_opa_t opa) {
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.color = lv_color_hex(color);
    d.width = width;
    d.opa = opa;
    d.round_start = 1;
    d.round_end = 1;
    DrawLine(layer, &d, x1, y1, x2, y2);
}

void GRing(lv_layer_t* layer, int cx, int cy, int radius, int width, uint32_t color, lv_opa_t opa, int start_deg, int end_deg, bool rounded) {
    lv_draw_arc_dsc_t d;
    lv_draw_arc_dsc_init(&d);
    d.center.x = cx;
    d.center.y = cy;
    d.radius = static_cast<uint16_t>(radius);
    d.width = width;
    d.start_angle = start_deg;
    d.end_angle = end_deg;
    d.color = lv_color_hex(color);
    d.opa = opa;
    d.rounded = rounded ? 1 : 0;
    lv_draw_arc(layer, &d);
}

void GText(lv_layer_t* layer, const char* text, const lv_font_t* font, int x0, int y0, int x1, int y1, uint32_t color, lv_text_align_t align) {
    lv_draw_label_dsc_t l;
    lv_draw_label_dsc_init(&l);
    l.text = text;
    l.font = font;
    l.color = lv_color_hex(color);
    l.align = align;
    l.letter_space = 1;
    // LVGL draws on a canvas layer later (in lv_canvas_finish_layer), not when lv_draw_label is called: a text that lives in a local buffer (the square numbers) would be gone by
    // then and every square would show whatever is left on the stack. Let LVGL keep its own copy.
    l.text_local = 1;
    l.text_length = static_cast<uint32_t>(strlen(text));
    for (int dx = 0; dx <= 1; ++dx) {   // drawn twice, one pixel apart: a bolder letter, like the other texts on this screen
        lv_area_t area = {x0 + dx, y0, x1 + dx, y1};
        lv_draw_label(layer, &l, &area);
    }
}

lv_opa_t Scale(lv_opa_t opa, int percent) {
    return static_cast<lv_opa_t>(std::clamp(static_cast<int>(opa) * percent / 100, 0, 255));
}

// p = 0..1: how much of the X is drawn (the first stroke, then the second).
void GMarkX(lv_layer_t* layer, int cx, int cy, float p, lv_opa_t opa) {
    const float h = 11.0f;
    const float q1 = std::clamp(p * 2.0f, 0.0f, 1.0f);
    const float q2 = std::clamp(p * 2.0f - 1.0f, 0.0f, 1.0f);
    for (int pass = 0; pass < 3; ++pass) {   // soft glow, body, bright core
        const int width = pass == 0 ? 13 : (pass == 1 ? 7 : 2);
        const uint32_t color = pass == 2 ? kGXCore : kGX;
        const lv_opa_t o = pass == 0 ? Scale(opa, 35) : (pass == 2 ? Scale(opa, 80) : opa);
        if (q1 > 0.0f) {
            GLine(layer, cx - h, cy - h, cx - h + 2 * h * q1, cy - h + 2 * h * q1, width, color, o);
        }
        if (q2 > 0.0f) {
            GLine(layer, cx + h, cy - h, cx + h - 2 * h * q2, cy - h + 2 * h * q2, width, color, o);
        }
    }
}

// p = 0..1: how much of the ring is drawn, clockwise from the top.
void GMarkO(lv_layer_t* layer, int cx, int cy, float p, lv_opa_t opa) {
    const int sweep = static_cast<int>(lroundf(360.0f * std::clamp(p, 0.0f, 1.0f)));
    if (sweep <= 0) {
        return;
    }
    for (int pass = 0; pass < 3; ++pass) {   // soft glow band, body ring, bright core (outer radius and width of each)
        const int radius = pass == 0 ? 17 : (pass == 1 ? 14 : 12);
        const int width = pass == 0 ? 10 : (pass == 1 ? 7 : 2);   // the glow is a halo around the ring (it stops at the ring's inner edge), the centre stays empty
        const uint32_t color = pass == 2 ? kGOCore : kGO;
        const lv_opa_t o = pass == 0 ? Scale(opa, 35) : (pass == 2 ? Scale(opa, 80) : opa);
        if (sweep >= 360) {
            GRing(layer, cx, cy, radius, width, color, o, 0, 360, false);
        } else {
            GRing(layer, cx, cy, radius, width, color, o, 270, (270 + sweep) % 360, true);
        }
    }
}

bool SameGameView(const WalleDisplay::GameView& a, const WalleDisplay::GameView& b) {
    return a.on == b.on && std::memcmp(a.board, b.board, 9) == 0 && a.last == b.last && std::memcmp(a.win, b.win, 3) == 0 && a.kind == b.kind &&
           std::strncmp(a.title, b.title, sizeof(a.title)) == 0 && std::strncmp(a.names[0], b.names[0], sizeof(a.names[0])) == 0 &&
           std::strncmp(a.names[1], b.names[1], sizeof(a.names[1])) == 0 && std::strncmp(a.names[2], b.names[2], sizeof(a.names[2])) == 0 &&
           std::memcmp(a.score, b.score, sizeof(a.score)) == 0;
}

}  // namespace

void WalleDisplay::SetGame(const GameView& view) {
    std::lock_guard<std::mutex> lock(game_mutex_);
    game_ = view;
    game_seen_us_ = esp_timer_get_time();
    ++game_gen_;
}

// Eyes and status line are hidden while the music screen or the game screen covers them, and come back when neither does.
void WalleDisplay::ApplyEyeCover() {
    const bool cover = music_screen_shown_.load() || game_shown_.load() || cover_shown_.load();
    if (cover && !eyes_covered_) {
        if (emoji_box_ != nullptr && !lv_obj_has_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
            eyes_hidden_by_cover_ = true;
        }
        if (status_label_ != nullptr && !lv_obj_has_flag(status_label_, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
            status_hidden_by_cover_ = true;
        }
        eyes_covered_ = true;
    } else if (!cover && eyes_covered_) {
        if (eyes_hidden_by_cover_ && emoji_box_ != nullptr) {
            lv_obj_remove_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        }
        eyes_hidden_by_cover_ = false;
        if (status_hidden_by_cover_ && status_label_ != nullptr &&
            (notification_label_ == nullptr || lv_obj_has_flag(notification_label_, LV_OBJ_FLAG_HIDDEN))) {
            lv_obj_remove_flag(status_label_, LV_OBJ_FLAG_HIDDEN);
        }
        status_hidden_by_cover_ = false;
        eyes_covered_ = false;
    }
}

bool WalleDisplay::EnsureGameCanvas() {
    if (game_buf_ != nullptr) {
        return true;
    }
    static bool reported = false;
    const size_t size = LV_CANVAS_BUF_SIZE(kGameW, kGameCanvasH, 32, LV_DRAW_BUF_STRIDE_ALIGN);
    game_buf_ = static_cast<uint8_t*>(heap_caps_aligned_alloc(LV_DRAW_BUF_ALIGN, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (game_buf_ == nullptr) {
        if (!reported) {
            ESP_LOGE(TAG, "No memory for the %u byte game screen", (unsigned)size);
            reported = true;
        }
        return false;
    }
    game_bg_ = MakeBox(lv_layer_top(), 0, kGameBgTop, width_, kGameBgBottom - kGameBgTop, kGBgTop, 0);
    lv_obj_set_style_bg_grad_color(game_bg_, lv_color_hex(kGBgBottom), 0);
    lv_obj_set_style_bg_grad_dir(game_bg_, LV_GRAD_DIR_VER, 0);
    game_canvas_ = lv_canvas_create(lv_layer_top());
    lv_canvas_set_buffer(game_canvas_, game_buf_, kGameW, kGameCanvasH, LV_COLOR_FORMAT_ARGB8888);
    lv_obj_set_pos(game_canvas_, 0, kGameCanvasY);
    lv_obj_remove_flag(game_canvas_, LV_OBJ_FLAG_CLICKABLE);
    lv_canvas_fill_bg(game_canvas_, lv_color_black(), LV_OPA_TRANSP);
    lv_obj_add_flag(game_bg_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(game_canvas_, LV_OBJ_FLAG_HIDDEN);
    // Behind the Wi-Fi bars, the clock and the status dot, like the music screen.
    lv_obj_move_background(game_canvas_);
    lv_obj_move_background(game_bg_);
    return true;
}

void WalleDisplay::UpdateGameScreen() {
    GameView view;
    uint32_t gen;
    int64_t seen;
    {
        std::lock_guard<std::mutex> lock(game_mutex_);
        view = game_;
        gen = game_gen_;
        seen = game_seen_us_;
    }
    const int64_t now = esp_timer_get_time();
    const bool want = view.on && !blank_ && !clock_shown_ && !qr_shown_.load() && now - seen < kGameExpireUs;
    if (!want) {
        if (game_shown_.load()) {
            SetShown(game_bg_, false);
            SetShown(game_canvas_, false);
            game_shown_ = false;
            ApplyEyeCover();
        }
        return;
    }
    if (!EnsureGameCanvas()) {
        return;
    }
    bool first = false;
    if (!game_shown_.load()) {
        first = true;
        SetShown(game_bg_, true);
        SetShown(game_canvas_, true);
        game_shown_ = true;
        ApplyEyeCover();
    }
    if (first || gen != game_drawn_gen_) {
        game_drawn_gen_ = gen;
        if (first || !SameGameView(view, game_drawn_)) {
            // which squares got a mark since the last picture? Your X first, then Jarvis's O: they are drawn in one after the other.
            game_fresh_n_ = 0;
            if (!first) {
                bool consistent = true;   // marks only ever get added; anything else (a new game) is shown without the draw-in
                int8_t xs[9], os[9];
                int nx = 0, no = 0;
                for (int i = 0; i < 9; ++i) {
                    if (game_prev_board_[i] != '.' && game_prev_board_[i] != view.board[i]) {
                        consistent = false;
                    } else if (game_prev_board_[i] == '.' && view.board[i] == 'X') {
                        xs[nx++] = static_cast<int8_t>(i);
                    } else if (game_prev_board_[i] == '.' && view.board[i] == 'O') {
                        os[no++] = static_cast<int8_t>(i);
                    }
                }
                if (consistent && nx + no >= 1 && nx + no <= 4) {
                    for (int i = 0; i < nx && game_fresh_n_ < 4; ++i) game_fresh_[game_fresh_n_++] = xs[i];
                    for (int i = 0; i < no && game_fresh_n_ < 4; ++i) game_fresh_[game_fresh_n_++] = os[i];
                }
            }
            std::memcpy(game_prev_board_, view.board, 10);
            game_drawn_ = view;
            game_anim_us_ = now;
            game_drawn_frame_ = -1;
        }
    }
    const int age_ms = static_cast<int>((now - game_anim_us_) / 1000);
    const bool decided = game_drawn_.kind == 'w' || game_drawn_.kind == 'l';
    const bool animating = game_fresh_n_ > 0 || decided;
    int frame;
    int pulse = 1;
    if (animating && age_ms < 700) {
        frame = age_ms / 80;   // marks drawing themselves in, then the winning line
        pulse = 0;
    } else if (decided && age_ms < 9000) {
        frame = 100 + (age_ms - 700) / 450;   // the winning line breathes for a few seconds
        pulse = frame & 1;
    } else {
        frame = 200;   // still
    }
    if (frame != game_drawn_frame_) {
        game_drawn_frame_ = frame;
        DrawGame(game_drawn_, game_fresh_, game_fresh_n_, age_ms, pulse);
    }
}

void WalleDisplay::DrawGame(const GameView& v, const int8_t* fresh, int fresh_n, int age_ms, int pulse) {
    lv_canvas_fill_bg(game_canvas_, lv_color_black(), LV_OPA_TRANSP);
    lv_layer_t layer;
    lv_canvas_init_layer(game_canvas_, &layer);

    const bool won_or_lost = v.kind == 'w' || v.kind == 'l';
    const bool show_line = won_or_lost && age_ms >= kGameLineMs && v.win[0] >= 0;
    const uint32_t title_color = v.kind == 'w' ? 0x6bff9e : (v.kind == 'l' ? 0xff7b82 : (v.kind == 'd' ? kGDraw : 0x7fd8ff));

    // headline (Montserrat 20 where the build has it)
    if (v.title[0] != 0) {
        GText(&layer, v.title, GameTitleFont(), 26, 1, kGameW - 27, 25, title_color, LV_TEXT_ALIGN_CENTER);
    }

    // board panel
    GBox(&layer, kGameBoardX - 2, kGameBoardY - 2, kGameBoardX + kGameBoardS + 1, kGameBoardY + kGameBoardS + 1, 0x16244d, 16, 0, 0, LV_OPA_50);   // faint halo
    GBox(&layer, kGameBoardX, kGameBoardY, kGameBoardX + kGameBoardS - 1, kGameBoardY + kGameBoardS - 1, kGPanel, 14, kGPanelEdge, 2);

    int centre_x[9], centre_y[9];
    for (int i = 0; i < 9; ++i) {
        const int r = i / 3, c = i % 3;
        const int x0 = kGameBoardX + kGamePad + c * (kGameCellSize + kGameGap);
        const int y0 = kGameBoardY + kGamePad + r * (kGameCellSize + kGameGap);
        const int cx = x0 + kGameCellSize / 2;
        const int cy = y0 + kGameCellSize / 2;
        centre_x[i] = cx;
        centre_y[i] = cy;
        const char mark = v.board[i];
        const bool in_line = show_line && (v.win[0] == i || v.win[1] == i || v.win[2] == i);

        // how far this mark has drawn itself in (1 = complete)
        float p = 1.0f;
        for (int k = 0; k < fresh_n; ++k) {
            if (fresh[k] == i) {
                p = std::clamp(static_cast<float>(age_ms - k * kGameMarkMs) / kGameMarkMs, 0.0f, 1.0f);
            }
        }
        uint32_t fill = kGCellFill, edge = kGCellEdge;
        int edge_w = 1;
        if (in_line) {
            const bool mine = v.kind == 'w';
            fill = mine ? (pulse ? 0x17573a : 0x123d2b) : (pulse ? 0x6a1f2c : 0x4a1822);
            edge = mine ? 0x3ddc84 : 0xff5a5f;
            edge_w = 2;
        } else if (i == v.last && mark != '.' && v.kind == 't') {
            edge = kGAmber;   // the last move
            edge_w = 2;
        }
        GBox(&layer, x0, y0, x0 + kGameCellSize - 1, y0 + kGameCellSize - 1, fill, 9, edge, edge_w);

        if (mark == '.' || p <= 0.0f) {   // an empty square shows its number, the one you can say
            char num[2] = {static_cast<char>('1' + i), 0};
            GText(&layer, num, LV_FONT_DEFAULT, x0, cy - 8, x0 + kGameCellSize - 1, cy + 8, kGNumber, LV_TEXT_ALIGN_CENTER);
        } else {
            const lv_opa_t opa = (show_line && !in_line) ? 80 : LV_OPA_COVER;   // the squares that did not win step back
            if (mark == 'X') {
                GMarkX(&layer, cx, cy, p, opa);
            } else {
                GMarkO(&layer, cx, cy, p, opa);
            }
        }
    }

    // the winning line: a glowing stroke through the three squares, a little past both ends
    if (show_line) {
        const int a = v.win[0], b = v.win[2];
        float dx = static_cast<float>(centre_x[b] - centre_x[a]), dy = static_cast<float>(centre_y[b] - centre_y[a]);
        const float len = sqrtf(dx * dx + dy * dy);
        if (len > 1.0f) {
            dx /= len;
            dy /= len;
            const float x1 = centre_x[a] - dx * 14.0f, y1 = centre_y[a] - dy * 14.0f, x2 = centre_x[b] + dx * 14.0f, y2 = centre_y[b] + dy * 14.0f;
            const uint32_t strike = v.kind == 'w' ? 0x7dffb0 : 0xff9aa0;
            GLine(&layer, x1, y1, x2, y2, 20, strike, pulse ? 110 : 50);
            GLine(&layer, x1, y1, x2, y2, 8, strike, LV_OPA_COVER);
            GLine(&layer, x1, y1, x2, y2, 2, 0xffffff, 200);
        }
    }

    // score pills: you, draws, Jarvis
    if (v.names[0][0] != 0) {
        static const uint32_t kChipColor[3] = {kGX, kGDraw, kGO};
        char text[3][28];
        int width[3];
        int total = 16;   // the gaps
        for (int i = 0; i < 3; ++i) {
            snprintf(text[i], sizeof(text[i]), "%s %d", v.names[i], v.score[i]);
            lv_point_t size = {0, 0};
            lv_text_get_size(&size, text[i], LV_FONT_DEFAULT, 1, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            width[i] = size.x + 18;
            total += width[i];
        }
        int x = (kGameW - total) / 2;
        for (int i = 0; i < 3; ++i) {
            GBox(&layer, x, kGameChipY, x + width[i] - 1, kGameChipY + 17, 0x111a33, 9, 0x26365f, 1);
            GText(&layer, text[i], LV_FONT_DEFAULT, x, kGameChipY + 1, x + width[i] - 1, kGameChipY + 17, kChipColor[i], LV_TEXT_ALIGN_CENTER);
            x += width[i] + 8;
        }
    }
    lv_canvas_finish_layer(game_canvas_, &layer);
}

bool WalleDisplay::EnsureCanvasBuffer() {
    if (viz_canvas_buf_ != nullptr) {
        return true;
    }
    const size_t size =
        LV_CANVAS_BUF_SIZE(kCanvasSize, kCanvasSize, 16, LV_DRAW_BUF_STRIDE_ALIGN);
    viz_canvas_buf_ = static_cast<uint8_t*>(
        heap_caps_aligned_alloc(LV_DRAW_BUF_ALIGN, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (viz_canvas_buf_ == nullptr) {
        ESP_LOGE(TAG, "No memory for the %u byte visualizer canvas", (unsigned)size);
        return false;
    }
    lv_canvas_set_buffer(viz_canvas_, viz_canvas_buf_, kCanvasSize, kCanvasSize,
                         LV_COLOR_FORMAT_RGB565);
    return true;
}

void WalleDisplay::UpdateVisual(walle_spectrum::Mode mode) {
    using walle_spectrum::Mode;
    const bool canvas_mode = mode == Mode::kRadial || mode == Mode::kVu || mode == Mode::kOrb;
    const bool canvas_ok = canvas_mode && EnsureCanvasBuffer();
    SetShown(scope_line_, mode == Mode::kScope);
    SetShown(mouth_root_, mode == Mode::kMouth);
    SetShown(viz_canvas_, canvas_ok);
    if (mode == Mode::kOff || mode == Mode::kWinamp || mode == Mode::kRainbow ||
        (canvas_mode && !canvas_ok)) {
        viz_level_ = 0.0f;
        vu_needle_ = 0.0f;
        for (auto& b : viz_bands_) {
            b = 0.0f;
        }
        return;
    }

    // Inputs: the 32 bands (fast attack, slower fall) and the overall speaker level, -50..-5 dBFS
    // mapped to 0..1 (same idea as the plain ribbon's scale).
    walle_spectrum::Frame frame;
    if (spectrum_source_) {
        frame = spectrum_source_();
    }
    for (int i = 0; i < walle_spectrum::kBands; ++i) {
        const float v = frame.bands[i];
        viz_bands_[i] = v > viz_bands_[i] ? v : viz_bands_[i] * 0.8f + v * 0.2f;
    }
    const int rms = output_rms_ ? output_rms_() : 0;
    const float db = rms > 0 ? 20.0f * log10f(rms / 32768.0f) : -90.0f;
    const float target = std::clamp((db + 50.0f) / 45.0f, 0.0f, 1.0f);
    viz_level_ += (target - viz_level_) * (target > viz_level_ ? 0.6f : 0.2f);

    switch (mode) {
        case Mode::kScope:
            for (int j = 0; j < walle_spectrum::kWavePoints; ++j) {
                scope_points_[j].y = kScopeHeight / 2 - frame.wave[j] * (kScopeHeight / 2 - 1) / 127;
            }
            lv_line_set_points(scope_line_, scope_points_, walle_spectrum::kWavePoints);
            break;
        case Mode::kMouth: {
            const int h = 6 + static_cast<int>(viz_level_ * 26.0f);
            lv_obj_set_height(mouth_root_, h);
            lv_obj_set_y(mouth_root_, kStripCenterY - h / 2);
            for (auto* tooth : mouth_teeth_) {
                SetShown(tooth, h > 14);
                lv_obj_set_height(tooth, std::max(2, h - 8));
            }
            break;
        }
        case Mode::kRadial:
            DrawRadial();
            break;
        case Mode::kVu:
            DrawVu();
            break;
        case Mode::kOrb:
            DrawOrb();
            break;
        default:
            break;
    }
}

void WalleDisplay::DrawRadial() {
    lv_canvas_fill_bg(viz_canvas_, lv_color_black(), LV_OPA_COVER);
    lv_layer_t layer;
    lv_canvas_init_layer(viz_canvas_, &layer);
    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.width = 3;
    line.round_start = 1;
    line.round_end = 1;
    constexpr int kSpokes = walle_spectrum::kBands * 2;  // mirrored: low bands at the top and bottom
    for (int i = 0; i < kSpokes; ++i) {
        const int band = i < walle_spectrum::kBands ? i : kSpokes - 1 - i;
        const float b = viz_bands_[band] / 255.0f;
        const float a = i * 2.0f * kPi / kSpokes - kPi / 2.0f;
        const float r0 = 30.0f;
        const float r1 = r0 + 4.0f + b * 50.0f;
        line.color = lv_color_hex(i % 2 ? kVizCyan : 0x20a8e0);
        DrawLine(&layer, &line, kCanvasCenter + cosf(a) * r0, kCanvasCenter + sinf(a) * r0,
                 kCanvasCenter + cosf(a) * r1, kCanvasCenter + sinf(a) * r1);
    }
    const int core = 12 + static_cast<int>(viz_level_ * 12.0f);
    DrawCircle(&layer, kCanvasCenter, kCanvasCenter, core, core, kVizCyan);
    lv_canvas_finish_layer(viz_canvas_, &layer);
}

void WalleDisplay::DrawVu() {
    // Classic analog meter: cream face, scale arc with a red zone, ticks, a needle with ballistics
    // (rises quickly, falls slowly). LVGL angles: 0 = right, clockwise; 270 = straight up.
    constexpr int kPivotX = kCanvasCenter;
    constexpr int kPivotY = 150;
    constexpr int kStartDeg = 215;
    constexpr int kSweepDeg = 110;
    vu_needle_ += (viz_level_ - vu_needle_) * (viz_level_ > vu_needle_ ? 0.35f : 0.12f);

    lv_canvas_fill_bg(viz_canvas_, lv_color_hex(0x0b0b0b), LV_OPA_COVER);
    lv_layer_t layer;
    lv_canvas_init_layer(viz_canvas_, &layer);

    lv_draw_rect_dsc_t face;
    lv_draw_rect_dsc_init(&face);
    face.bg_color = lv_color_hex(0xe8dcb0);
    face.radius = 12;
    lv_area_t face_area = {8, 22, kCanvasSize - 9, 140};
    lv_draw_rect(&layer, &face, &face_area);

    DrawCircle(&layer, kPivotX, kPivotY, 104, 2, 0x222222, kStartDeg, kStartDeg + kSweepDeg);
    DrawCircle(&layer, kPivotX, kPivotY, 104, 5, 0xc02020, kStartDeg + 85, kStartDeg + kSweepDeg);

    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.width = 2;
    for (int k = 0; k <= 10; ++k) {
        const float a = (kStartDeg + k * kSweepDeg / 10.0f) * kPi / 180.0f;
        const float r_in = k % 5 == 0 ? 86.0f : 92.0f;
        line.color = lv_color_hex(k >= 8 ? 0xc02020 : 0x222222);
        DrawLine(&layer, &line, kPivotX + cosf(a) * r_in, kPivotY + sinf(a) * r_in,
                 kPivotX + cosf(a) * 100.0f, kPivotY + sinf(a) * 100.0f);
    }

    lv_draw_label_dsc_t label;
    lv_draw_label_dsc_init(&label);
    label.text = "VU";
    label.font = LV_FONT_DEFAULT;
    label.color = lv_color_hex(0x222222);
    label.align = LV_TEXT_ALIGN_CENTER;
    lv_area_t label_area = {kPivotX - 30, 104, kPivotX + 30, 124};
    lv_draw_label(&layer, &label, &label_area);

    const float a = (kStartDeg + vu_needle_ * kSweepDeg) * kPi / 180.0f;
    line.width = 3;
    line.round_end = 1;
    line.color = lv_color_hex(0x111111);
    DrawLine(&layer, &line, kPivotX, kPivotY, kPivotX + cosf(a) * 108.0f,
             kPivotY + sinf(a) * 108.0f);
    DrawCircle(&layer, kPivotX, kPivotY, 8, 8, 0x333333);
    lv_canvas_finish_layer(viz_canvas_, &layer);
}

void WalleDisplay::DrawOrb() {
    // Three wobbling rings, outer (dim) to inner (bright); each ring's radius follows a different
    // slice of the spectrum, scaled by how loud Jarvis is right now.
    static constexpr uint32_t kRingColors[3] = {0x0c4048, 0x1aa8b8, kVizCyan};
    constexpr int kSegments = 48;
    const float t = esp_timer_get_time() / 1000000.0f;
    lv_canvas_fill_bg(viz_canvas_, lv_color_black(), LV_OPA_COVER);
    lv_layer_t layer;
    lv_canvas_init_layer(viz_canvas_, &layer);
    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.width = 3;
    line.round_start = 1;
    line.round_end = 1;
    for (int ring = 0; ring < 3; ++ring) {
        const int k = 2 - ring;  // k = 2 is the outermost
        line.color = lv_color_hex(kRingColors[ring]);
        float prev_x = 0.0f, prev_y = 0.0f;
        for (int q = 0; q <= kSegments; ++q) {
            const float a = q * 2.0f * kPi / kSegments;
            const float band = viz_bands_[(q + k * 5) % walle_spectrum::kBands] / 255.0f;
            float r = 30.0f + k * 16.0f + band * 18.0f * (0.4f + viz_level_) +
                      sinf(a * 3.0f + t * (2.0f + k)) * 3.0f;
            r = std::min(r, kCanvasCenter - 3.0f);
            const float x = kCanvasCenter + cosf(a) * r;
            const float y = kCanvasCenter + sinf(a) * r;
            if (q > 0) {
                DrawLine(&layer, &line, prev_x, prev_y, x, y);
            }
            prev_x = x;
            prev_y = y;
        }
    }
    lv_canvas_finish_layer(viz_canvas_, &layer);
}

void WalleDisplay::ApplyEmotionRecolor(const std::string& emotion) {
    if (emoji_image_ == nullptr) {
        return;
    }
    DisplayLockGuard lock(this);
    const int32_t chosen = eye_color_.load();
    LvglGif::SetTint(chosen);   // the faces are tinted per pixel in the GIF player: black stays black (LVGL's image recolor turned a solid black background into the colour too)
    if (gif_controller_) {
        gif_controller_->RefreshTint();   // the face on the screen: at once
        lv_image_set_src(emoji_image_, gif_controller_->image_dsc());
    }
    if (chosen >= 0) {   // the user's colour, for every face (it also wins over the random colour of the surprised face)
        lv_obj_set_style_image_recolor_opa(emoji_image_, LV_OPA_TRANSP, 0);   // no second tint on top
    } else if (emotion == "surprised") {
        static constexpr uint32_t kSurprisedColors[] = {
            0xff3b30,  // red
            0xff9500,  // orange
            0xffcc00,  // yellow
            0x34c759,  // green
            0x00c7be,  // teal
            0x007aff,  // blue
            0xaf52de,  // purple
            0xff2d92,  // pink
            0xffffff,  // white
        };
        constexpr size_t kCount = sizeof(kSurprisedColors) / sizeof(kSurprisedColors[0]);
        const uint32_t color = kSurprisedColors[esp_random() % kCount];
        lv_obj_set_style_image_recolor(emoji_image_, lv_color_hex(color), 0);
        lv_obj_set_style_image_recolor_opa(emoji_image_, LV_OPA_COVER, 0);
    } else {
        lv_obj_set_style_image_recolor_opa(emoji_image_, LV_OPA_TRANSP, 0);
    }
}

void WalleDisplay::SetEyeColor(int32_t rgb) {
    eye_color_ = rgb;
    std::string emotion;
    {
        std::lock_guard<std::mutex> lock(emotion_mutex_);
        emotion = auto_emotion_;
    }
    ApplyEmotionRecolor(emotion);   // the face on the screen now changes at once (the next faces get it when they are shown)
}

void WalleDisplay::SetEmotion(const char* emotion) {
    // "robot_2" is the application's own start-up face (set when the assets are loaded): the boot screen stays over it
    if (boot_img_ != nullptr && !(emotion != nullptr && strcmp(emotion, "robot_2") == 0)) {
        // Jarvis moved on: the boot screen goes as soon as it has played its minimum time
        const int64_t left_us = boot_min_until_us_ - esp_timer_get_time();
        esp_timer_stop(boot_timer_);
        if (left_us <= 0) {
            HideBootSplash();
        } else {
            esp_timer_start_once(boot_timer_, static_cast<uint64_t>(left_us));
        }
    }
    {
        std::lock_guard<std::mutex> lock(emotion_mutex_);
        auto_emotion_ = emotion != nullptr ? emotion : "neutral";
        if (esp_timer_get_time() < hold_until_us_) {
            return;
        }
    }
    ApplyEmotionRecolor(auto_emotion_);
    SpiLcdDisplay::SetEmotion(emotion);
}

void WalleDisplay::ShowBootSplash() {
    if (boot_done_) {
        return;
    }
    boot_done_ = true;
#ifndef WALLE_BOOT_GIF
    return;   // no boot.gif in this build: the normal start-up screen
#else
    static LvglRawImage image(const_cast<uint8_t*>(boot_gif_start), static_cast<size_t>(boot_gif_end - boot_gif_start));
    DisplayLockGuard lock(this);
    boot_gif_ = std::make_unique<LvglGif>(image.image_dsc());
    if (!boot_gif_->IsLoaded()) {
        ESP_LOGE(TAG, "boot.gif could not be loaded");
        boot_gif_.reset();
        return;
    }
    boot_img_ = lv_image_create(lv_layer_top());   // the top layer covers everything, the status bar included
    lv_obj_set_size(boot_img_, LV_PCT(100), LV_PCT(100));
    lv_obj_set_pos(boot_img_, 0, 0);
    lv_obj_set_style_bg_color(boot_img_, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(boot_img_, LV_OPA_COVER, 0);
    lv_image_set_inner_align(boot_img_, LV_IMAGE_ALIGN_CENTER);
    lv_image_set_src(boot_img_, boot_gif_->image_dsc());
    boot_gif_->SetFrameCallback([this]() {
        if (boot_img_ != nullptr && boot_gif_) lv_image_set_src(boot_img_, boot_gif_->image_dsc());
    });
    boot_gif_->Start();
    boot_min_until_us_ = esp_timer_get_time() + static_cast<int64_t>(kBootMinMs) * 1000;
    esp_timer_start_once(boot_timer_, static_cast<uint64_t>(kBootMaxMs) * 1000);
    ESP_LOGI(TAG, "Boot screen on");
#endif
}

void WalleDisplay::HideBootSplash() {
    if (boot_img_ == nullptr) {
        return;
    }
    esp_timer_stop(boot_timer_);
    DisplayLockGuard lock(this);
    if (boot_gif_) {
        boot_gif_->Stop();
        boot_gif_.reset();
    }
    lv_obj_delete(boot_img_);
    boot_img_ = nullptr;
    ESP_LOGI(TAG, "Boot screen off");
}

void WalleDisplay::HoldEmotion(const std::string& emotion, int hold_ms) {
    {
        std::lock_guard<std::mutex> lock(emotion_mutex_);
        hold_until_us_ = esp_timer_get_time() + static_cast<int64_t>(hold_ms) * 1000;
    }
    ApplyEmotionRecolor(emotion);
    SpiLcdDisplay::SetEmotion(emotion.c_str());
    esp_timer_stop(hold_timer_);
    esp_timer_start_once(hold_timer_, static_cast<uint64_t>(hold_ms) * 1000);
}

namespace {
// Chat style = movie subtitles: the stock bar (same height, lifted kChatLift px), one centred line at a time. A sentence is cut into lines that fit the bar; each line stays
// on screen about as long as the voice needs for it, then the next one replaces it (no scrolling). The last line stays a moment (kSubtitleTailMs), then the bar clears.
constexpr int kChatLift = 2;           // px the bar sits above the bottom edge of the screen in chat style
constexpr int kSubtitleMsPerChar = 66; // the voice needs about 70 ms a character
constexpr int kSubtitleMinMs = 1000;   // a line stays at least this long
constexpr int kSubtitleTailMs = 1500;  // the last line of a sentence stays this long after its time is up
}  // namespace

void WalleDisplay::SetSubtitleStyle(int style) {
    subtitle_style_ = (style == 1) ? 1 : 0;
    ApplySubtitleStyle();
}

void WalleDisplay::ApplySubtitleStyle() {
    DisplayLockGuard lock(this);
    if (bottom_bar_ == nullptr || chat_message_label_ == nullptr) {
        return;   // SetupUI applies the style once the bar exists
    }
    if (subtitle_bar_h_ == 0) {   // remember how the stock single-line bar is dressed
        subtitle_bar_h_ = lv_obj_get_height(bottom_bar_);
        subtitle_bar_opa_ = lv_obj_get_style_bg_opa(bottom_bar_, LV_PART_MAIN);
        subtitle_scroll_dir_ = lv_obj_get_scroll_dir(bottom_bar_);
    }
    StopSubtitlePages();
    lv_anim_delete(chat_message_label_, nullptr);
    chat_text_.clear();
    if (subtitle_style_.load() == 1) {
        // The stock bar, lifted kChatLift px: one centred line of text at a time, no scrolling (the lines come one after the other, see ShowChatSentence).
        lv_obj_set_height(bottom_bar_, subtitle_bar_h_);
        lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, -kChatLift);
        lv_obj_set_style_pad_top(bottom_bar_, 0, 0);
        lv_obj_set_style_pad_bottom(bottom_bar_, 0, 0);
        lv_obj_scroll_to_y(bottom_bar_, 0, LV_ANIM_OFF);
        lv_obj_set_scroll_dir(bottom_bar_, LV_DIR_NONE);
        lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_line_space(chat_message_label_, 0, 0);
        lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(chat_message_label_, LV_ALIGN_CENTER, 0, 0);
    } else {
        lv_obj_set_style_text_line_space(chat_message_label_, 0, 0);
        lv_obj_set_height(bottom_bar_, subtitle_bar_h_);
        lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_obj_set_style_bg_opa(bottom_bar_, subtitle_bar_opa_, LV_PART_MAIN);
        lv_obj_set_style_pad_top(bottom_bar_, 0, 0);
        lv_obj_set_style_pad_bottom(bottom_bar_, 0, 0);
        lv_obj_scroll_to_y(bottom_bar_, 0, LV_ANIM_OFF);
        lv_obj_set_scroll_dir(bottom_bar_, subtitle_scroll_dir_);
        lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(chat_message_label_, LV_ALIGN_CENTER, 0, 0);
    }
    lv_label_set_text(chat_message_label_, "");
    lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);   // shown again by the next sentence
}

void WalleDisplay::StopSubtitlePages() {   // call with the display lock held
    if (subtitle_timer_ != nullptr) {
        lv_timer_delete(subtitle_timer_);
        subtitle_timer_ = nullptr;
    }
    subtitle_pages_.clear();
    subtitle_page_ = 0;
}

// Time one subtitle line stays on screen.
static int64_t SubtitlePageMs(const std::string& page) {
    return std::max<int64_t>(kSubtitleMinMs, static_cast<int64_t>(kSubtitleMsPerChar) * static_cast<int64_t>(page.size()));
}

void WalleDisplay::SubtitlePageTick(lv_timer_t* timer) {   // runs in the LVGL task (display lock held)
    auto* self = static_cast<WalleDisplay*>(lv_timer_get_user_data(timer));
    if (self->subtitle_page_ + 1 >= self->subtitle_pages_.size()) {
        lv_timer_delete(timer);   // the last line stays; the clear timer takes it away
        self->subtitle_timer_ = nullptr;
        return;
    }
    ++self->subtitle_page_;
    lv_label_set_text(self->chat_message_label_, self->subtitle_pages_[self->subtitle_page_].c_str());
    lv_timer_set_period(timer, static_cast<uint32_t>(SubtitlePageMs(self->subtitle_pages_[self->subtitle_page_])));
    lv_timer_reset(timer);
}

// Chat style = movie subtitles: the sentence is cut into lines that fit the bar (by words); the first line shows at once, the next ones follow at the speaking pace.
// A new sentence replaces whatever is left of the previous one (the voice has moved on).
void WalleDisplay::ShowChatSentence(const char* sentence) {
    DisplayLockGuard lock(this);
    StopSubtitlePages();
    if (bottom_bar_ == nullptr || chat_message_label_ == nullptr) {
        SpiLcdDisplay::SetChatMessage("assistant", sentence);
        return;
    }
    const lv_font_t* font = lv_obj_get_style_text_font(chat_message_label_, LV_PART_MAIN);
    lv_obj_update_layout(bottom_bar_);
    const int32_t max_w = std::max<int32_t>(40, lv_obj_get_content_width(chat_message_label_));
    auto fits = [&](const std::string& t) {
        lv_point_t size;
        lv_text_get_size(&size, t.c_str(), font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        return size.x <= max_w;
    };
    std::vector<std::string> pages;
    std::string line;
    const std::string text(sentence);
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && text[i] == ' ') ++i;
        size_t j = text.find(' ', i);
        if (j == std::string::npos) j = text.size();
        std::string word = text.substr(i, j - i);
        i = j;
        if (word.empty()) continue;
        std::string trial = line.empty() ? word : line + " " + word;
        if (fits(trial)) {
            line = trial;
            continue;
        }
        if (!line.empty()) {
            pages.push_back(line);
            line.clear();
        }
        // a single word wider than the bar: cut it (at a UTF-8 character boundary)
        while (!fits(word) && word.size() > 1) {
            std::string head = word;
            while (head.size() > 1 && !fits(head)) {
                size_t c2 = head.size() - 1;
                while (c2 > 1 && (static_cast<unsigned char>(head[c2]) & 0xC0) == 0x80) --c2;
                head.resize(c2);
            }
            pages.push_back(head);
            word.erase(0, head.size());
        }
        line = word;
    }
    if (!line.empty()) pages.push_back(line);
    if (pages.empty()) {
        return;
    }
    subtitle_total_ms_ = 0;
    for (const auto& pg : pages) subtitle_total_ms_ += SubtitlePageMs(pg);
    subtitle_pages_ = std::move(pages);
    subtitle_page_ = 0;
    SpiLcdDisplay::SetChatMessage("assistant", subtitle_pages_[0].c_str());   // sets the text and shows the bar
    if (subtitle_pages_.size() > 1) {
        subtitle_timer_ = lv_timer_create(SubtitlePageTick, static_cast<uint32_t>(SubtitlePageMs(subtitle_pages_[0])), this);
    }
}

void WalleDisplay::ClearSubtitle() {
    {
        DisplayLockGuard lock(this);
        chat_text_.clear();
        StopSubtitlePages();
    }
    SpiLcdDisplay::SetChatMessage("assistant", "");
}

void WalleDisplay::SetChatMessage(const char* role, const char* content) {
    // Only Jarvis's words show under the face; the user's transcript is not shown.
    if (role != nullptr && strcmp(role, "user") == 0) {
        SpiLcdDisplay::SetChatMessage(role, "");
        return;
    }
    const bool assistant = role != nullptr && strcmp(role, "assistant") == 0;
    if (assistant && subtitle_style_.load() == 1 && content != nullptr && content[0] != '\0') {
        ShowChatSentence(content);   // chat style: the sentence joins the answer in the panel
    } else {
        if (assistant) {
            chat_text_.clear();
            DisplayLockGuard lock(this);
            StopSubtitlePages();   // a clear (or a plain line) ends any subtitle lines still waiting
        }
        SpiLcdDisplay::SetChatMessage(role, content);
    }

    // WALL-E: each sentence clears itself a little after it would have been read, instead of
    // sitting there (scrolling, if it doesn't fit) until the next one arrives or forever after
    // the last one. Scoped to "assistant" only; system status text manages itself elsewhere.
    ++subtitle_generation_;
    esp_timer_stop(subtitle_clear_timer_);
    const size_t length = (role != nullptr && strcmp(role, "assistant") == 0 && content != nullptr)
                             ? strlen(content)
                             : 0;
    if (length > 0) {
        int64_t duration_ms = std::clamp<int64_t>(70LL * static_cast<int64_t>(length), 2500, 9000);
        if (subtitle_style_.load() == 1) {
            duration_ms = subtitle_total_ms_ + kSubtitleTailMs;   // subtitles: all the lines, then the last one stays a moment
        }
        esp_timer_start_once(subtitle_clear_timer_, duration_ms * 1000);
    }
}

void WalleDisplay::SetPreviewImage(std::unique_ptr<LvglImage> image) {
    // WALL-E: hiding the preview (nullptr) is plain cleanup; reuse upstream's version of that
    // regardless of source (look_around's own suppression already returns before this point).
    if (image == nullptr) {
        SpiLcdDisplay::SetPreviewImage(nullptr);
        return;
    }
    if (suppress_preview_.exchange(false)) {
        return;  // one of look_around's 4 per-frame shots: no flash, only the final description
    }
    DisplayLockGuard lock(this);
    if (preview_image_ == nullptr) {
        return;
    }
    preview_image_cached_ = std::move(image);
    auto img_dsc = preview_image_cached_->image_dsc();
    lv_image_set_src(preview_image_, img_dsc);
    if (img_dsc->header.w > 0 && img_dsc->header.h > 0) {
        // 24 Nov 2026: fill the whole screen like the music picture (cover wallpaper): scale by whichever axis is LOOSER, so the shorter side of the photo
        // reaches the screen edge and a 4:3 photo is cropped left and right (about 12 % each) instead of leaving black bars above and below (it was
        // 240x180 before). The object is centred and the screen edge does the cropping.
        const int box_w = width_;
        const int box_h = height_;
        const int zoom_w = 256 * box_w / img_dsc->header.w;
        const int zoom_h = 256 * box_h / img_dsc->header.h;
        lv_image_set_scale(preview_image_, std::max(zoom_w, zoom_h));
    }
    if (gif_controller_) {
        gif_controller_->Stop();
    }
    lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_align(preview_image_, LV_ALIGN_CENTER, 0, 0);
    esp_timer_stop(preview_timer_);
    esp_timer_start_once(preview_timer_, 5000 * 1000);  // 5 s (was 3.5 s from rev 114 to 139)
}

void WalleDisplay::SetBlank(bool blank) {
    if (blank == blank_) {
        return;
    }
    DisplayLockGuard lock(this);
    if (blank) {
        esp_lcd_panel_disp_on_off(panel_, false);
        esp_lcd_panel_disp_sleep(panel_, true);
    } else {
        esp_lcd_panel_disp_sleep(panel_, false);
        vTaskDelay(pdMS_TO_TICKS(10));
        esp_lcd_panel_disp_on_off(panel_, true);
        lv_obj_invalidate(lv_screen_active());
        lv_obj_invalidate(lv_layer_top());
    }
    blank_ = blank;
    ESP_LOGI(TAG, "Screen %s", blank ? "blank (nap)" : "on");
}

void WalleDisplay::SetStatusDot(Dot dot) {
    static constexpr uint32_t kColors[] = {0xf59e0b, 0x22c55e, 0xef4444};
    DisplayLockGuard lock(this);
    if (status_dot_ != nullptr) {
        lv_obj_set_style_bg_color(status_dot_, lv_color_hex(kColors[static_cast<int>(dot)]), 0);
    }
}

void WalleDisplay::CreateMuteIcon() {
    // Drawn from boxes and lines, no font: the theme's icon font can be swapped out later (see CreateClock()).
    // 16x16, centred on the status dot's line (dot: y 6..16): a microphone with a slash, the slash on a black edge so it reads over the capsule.
    constexpr uint32_t kRed = 0xef4444;
    mute_icon_ = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(mute_icon_);
    lv_obj_set_size(mute_icon_, 16, 16);
    lv_obj_remove_flag(mute_icon_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(mute_icon_, LV_OBJ_FLAG_CLICKABLE);
    MakeBox(mute_icon_, 5, 0, 6, 10, kRed, 3);   // capsule
    MakeBox(mute_icon_, 7, 11, 2, 3, kRed, 0);   // stem
    MakeBox(mute_icon_, 4, 14, 8, 2, kRed, 1);   // foot
    static const lv_point_precise_t kSlash[] = {{1, 1}, {15, 15}};
    for (int pass = 0; pass < 2; ++pass) {
        lv_obj_t* line = lv_line_create(mute_icon_);
        lv_line_set_points(line, kSlash, 2);
        lv_obj_set_style_line_width(line, pass == 0 ? 4 : 2, 0);
        lv_obj_set_style_line_color(line, lv_color_hex(pass == 0 ? 0x000000 : kRed), 0);
        lv_obj_set_style_line_rounded(line, true, 0);
    }
    // slow blink: fades out and back in, 1.2 s each way
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, mute_icon_);
    lv_anim_set_values(&a, LV_OPA_COVER, LV_OPA_10);
    lv_anim_set_duration(&a, 1200);
    lv_anim_set_reverse_duration(&a, 1200);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_exec_cb(&a, [](void* obj, int32_t v) { lv_obj_set_style_opa(static_cast<lv_obj_t*>(obj), v, 0); });
    lv_anim_start(&a);
    lv_obj_add_flag(mute_icon_, LV_OBJ_FLAG_HIDDEN);
}

void WalleDisplay::PlaceMuteIcon() {
    if (mute_icon_ == nullptr) {
        return;
    }
    int x = 6;
    if (network_label_ != nullptr) {   // just right of the Wi-Fi icon (the stock top bar's on the eyes, its copy on the clock)
        lv_area_t a;
        lv_obj_get_coords(network_label_, &a);
        if (a.x2 > 0 && a.x2 < width_ / 2) {
            x = a.x2 + wifi_dx_ + 6;   // the icon is drawn wifi_dx_ left of its box
        }
    }
    lv_obj_set_pos(mute_icon_, x, 3);
    lv_obj_move_foreground(mute_icon_);
}

void WalleDisplay::SetMuteIcon(bool on) {
    DisplayLockGuard lock(this);
    mute_on_ = on;
    if (mute_icon_ == nullptr) {
        return;
    }
    if (on) {
        PlaceMuteIcon();
        lv_obj_remove_flag(mute_icon_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(mute_icon_, LV_OBJ_FLAG_HIDDEN);
    }
}

// The eye picture (emoji_box_) is translated, which moves it without touching the layout; the GIFs are drawn on black, so the slid picture shows no edge.
void WalleDisplay::GazeStep(void* var, int32_t value) {
    auto* self = static_cast<WalleDisplay*>(var);
    self->gaze_x_ = self->gaze_from_x_ + (self->gaze_to_x_ - self->gaze_from_x_) * value / 256;
    self->gaze_y_ = self->gaze_from_y_ + (self->gaze_to_y_ - self->gaze_from_y_) * value / 256;
    if (self->emoji_box_ != nullptr) {
        lv_obj_set_style_translate_x(self->emoji_box_, self->gaze_x_, 0);
        lv_obj_set_style_translate_y(self->emoji_box_, self->gaze_y_, 0);
    }
}

void WalleDisplay::SetGaze(int dx, int dy) {
    DisplayLockGuard lock(this);
    if (emoji_box_ == nullptr) {
        return;
    }
    const bool centre = dx == 0 && dy == 0;
    if (dx == gaze_to_x_ && dy == gaze_to_y_) {
        return;
    }
    if (!centre && std::abs(dx - gaze_to_x_) <= 1 && std::abs(dy - gaze_to_y_) <= 1) {
        return;   // a pixel of jitter is not a new direction
    }
    gaze_from_x_ = gaze_x_;
    gaze_from_y_ = gaze_y_;
    gaze_to_x_ = dx;
    gaze_to_y_ = dy;
    lv_anim_delete(this, GazeStep);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, this);
    lv_anim_set_values(&a, 0, 256);
    lv_anim_set_duration(&a, 380);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, GazeStep);
    lv_anim_start(&a);
}

bool WalleDisplay::EyesVisible() {
    DisplayLockGuard lock(this);
    return emoji_box_ != nullptr && !blank_ && !clock_shown_ && !qr_shown_.load() && !music_screen_shown_.load() &&
           !lv_obj_has_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
}

void WalleDisplay::CreateClock() {
    // Deliberately NOT theme->text_font(): that raw lv_font_t* can be swapped out from under us
    // later (LvglDisplay::SetTextFont() rebinds every style IT tracks when the font changes, but
    // these clock labels live outside that system) - the resulting dangling pointer, next
    // dereferenced by a full relayout (e.g. entering power save), is what caused a real
    // "PC: 0x00000000" panic in lv_font_get_glyph_width. LV_FONT_DEFAULT is a static compiled-in
    // font that's never swapped or freed, so it can't go stale.
    const lv_font_t* text_font = LV_FONT_DEFAULT;

    clock_root_ = MakeBox(lv_layer_top(), 0, 0, width_, height_, kClockBg, 0);

    clock_date_ = MakeLabel(clock_root_, text_font, kClockText, "");
    lv_obj_align(clock_date_, LV_ALIGN_TOP_MID, 0, 28);

    for (int d = 0; d < 4; ++d) {
        const int x = kDigitX[d];
        const int y = kDigitsTop;
        const int half = kDigitH / 2;
        const int vertical = half - kSegT - kSegT / 2;
        struct {
            int x, y, w, h;
        } seg[7] = {
            {x + kSegT, y, kDigitW - 2 * kSegT, kSegT},                        // a
            {x + kDigitW - kSegT, y + kSegT, kSegT, vertical},                 // b
            {x + kDigitW - kSegT, y + half + kSegT / 2, kSegT, vertical},      // c
            {x + kSegT, y + kDigitH - kSegT, kDigitW - 2 * kSegT, kSegT},      // d
            {x, y + half + kSegT / 2, kSegT, vertical},                        // e
            {x, y + kSegT, kSegT, vertical},                                   // f
            {x + kSegT, y + half - kSegT / 2, kDigitW - 2 * kSegT, kSegT},     // g
        };
        for (int s = 0; s < 7; ++s) {
            clock_segments_[d][s] =
                MakeBox(clock_root_, seg[s].x, seg[s].y, seg[s].w, seg[s].h, kClockGhost, 3);
        }
    }
    const int colon_x = kDigitX[1] + kDigitW + (kDigitX[2] - kDigitX[1] - kDigitW - kSegT) / 2;
    clock_colon_[0] = MakeBox(clock_root_, colon_x, kDigitsTop + 22, kSegT, kSegT, kClockOn, 2);
    clock_colon_[1] =
        MakeBox(clock_root_, colon_x, kDigitsTop + kDigitH - 22 - kSegT, kSegT, kSegT, kClockOn, 2);

    clock_weather_ = MakeLabel(clock_root_, text_font, kClockText, "");
    lv_obj_align(clock_weather_, LV_ALIGN_TOP_MID, 0, 170);
    lv_obj_add_flag(clock_weather_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* hint = MakeLabel(clock_root_, text_font, 0x5fd3c9, "Say \"" WAKE_WORD_NAME "\"");
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -10);

    // The two other faces (setting clock_face), each a full-screen box over the base face; the Wi-Fi copy below stays on top of them.
    CreateWeatherClock();
    CreateFlipClock();   // all start hidden
    CreateCityClock();   // the board picks the face from the setting right after the display is made

    // The eyes' Wi-Fi icon, repeated on the clock in the same place (placed while the clock shows; the bars are repainted with the eyes' ones)
    clock_wifi_ = MakeLabel(clock_root_, &BUILTIN_ICON_FONT, 0xffffff, "");
    CreateWifiBars(clock_wifi_, clock_wifi_bars_);
    PaintWifiBars();
    PlaceWifiCorner();

    lv_obj_add_flag(clock_root_, LV_OBJ_FLAG_HIDDEN);
}

void WalleDisplay::SetDigit(int index, int value) {
    const uint8_t bits = (value >= 0 && value <= 9) ? kDigitSegments[value] : 0x40;  // "-"
    for (int s = 0; s < 7; ++s) {
        lv_obj_set_style_bg_color(clock_segments_[index][s],
                                  lv_color_hex((bits >> s) & 1 ? kClockOn : kClockGhost), 0);
    }
}

// ---------------------------------------------------------------------------------------------- idle clock faces: weather and flip (setting clock_face)
namespace {
constexpr uint32_t kFaceBg = 0x000000;
constexpr uint32_t kFaceGreen = 0x8be38a;
constexpr uint32_t kFaceHours = 0xffb020;
constexpr uint32_t kFaceMinutes = 0xff4a3a;
constexpr uint32_t kFaceBlue = 0x3d9bff;
constexpr uint32_t kFaceBarBg = 0x262b36;
constexpr int kBarX = 28;
constexpr int kBarW = 92;
constexpr int kWaveDots = 9;
constexpr uint32_t kWaveColors[kWaveDots] = {0xff3b30, 0xff8a00, 0xffd60a, 0x5be35b, 0x2ee6d6, 0x3d9bff, 0x7a5cff, 0xd05cff, 0xff4fa3};
constexpr const char* kWeekdayNames[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};

// A seven-segment digit made of boxes, like the base clock's but of any size; unlit segments are hidden (no ghost segments on these faces).
void MakeSegDigit(lv_obj_t* parent, int x, int y, int w, int h, int t, uint32_t color, lv_obj_t* out[7]) {
    const int half = h / 2;
    const int vertical = half - t - t / 2;
    const int seg[7][4] = {
        {x + t, y, w - 2 * t, t},                    // a
        {x + w - t, y + t, t, vertical},             // b
        {x + w - t, y + half + t / 2, t, vertical},  // c
        {x + t, y + h - t, w - 2 * t, t},            // d
        {x, y + half + t / 2, t, vertical},          // e
        {x, y + t, t, vertical},                     // f
        {x + t, y + half - t / 2, w - 2 * t, t},     // g
    };
    for (int s = 0; s < 7; ++s) {
        out[s] = MakeBox(parent, seg[s][0], seg[s][1], seg[s][2], seg[s][3], color, t / 3 + 1);
    }
}

void SetSegDigit(lv_obj_t* const seg[7], int value) {
    const uint8_t bits = (value >= 0 && value <= 9) ? kDigitSegments[value] : 0x40;  // "-"
    for (int s = 0; s < 7; ++s) {
        if (seg[s] == nullptr) {
            continue;
        }
        if ((bits >> s) & 1) {
            lv_obj_remove_flag(seg[s], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(seg[s], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

// WMO weather code -> 0 clear, 1 partly cloudy, 2 cloudy, 3 fog, 4 rain (drizzle, showers), 5 snow, 6 thunder; -1 unknown.
int WeatherKind(int code) {
    if (code < 0) return -1;
    if (code <= 1) return 0;
    if (code == 2) return 1;
    if (code == 3) return 2;
    if (code == 45 || code == 48) return 3;
    if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82)) return 4;
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return 5;
    if (code >= 95) return 6;
    return 2;
}

const char* WeatherWord(int code) {
    if (code < 0) return "";
    if (code <= 1) return "Clear";
    if (code == 2) return "Partly";
    if (code == 3) return "Cloudy";
    if (code == 45 || code == 48) return "Fog";
    if (code >= 51 && code <= 57) return "Drizzle";
    if (code >= 61 && code <= 67) return "Rain";
    if (code >= 71 && code <= 77) return "Snow";
    if (code >= 80 && code <= 82) return "Showers";
    if (code == 85 || code == 86) return "Snow";
    if (code >= 95) return "Storm";
    return "Cloudy";
}

// The lightning bolt (lv_line keeps a pointer to its points, so they live here).
const lv_point_precise_t kBoltPoints[] = {{36, 28}, {28, 38}, {35, 38}, {29, 47}};
}  // namespace

void WalleDisplay::CreateWeatherClock() {
    const lv_font_t* small = LV_FONT_DEFAULT;  // static compiled-in fonts only (see CreateClock)
    const lv_font_t* big = &lv_font_montserrat_20;
    lv_obj_t* root = MakeBox(clock_root_, 0, 0, width_, height_, kFaceBg, 0);
    wclock_root_ = root;

    wclock_city_ = MakeLabel(root, big, kFaceGreen, "");
    lv_label_set_long_mode(wclock_city_, LV_LABEL_LONG_DOT);
    lv_obj_set_size(wclock_city_, 170, lv_font_get_line_height(big));   // one line: a long name ends in "..." instead of running into the line below
    lv_obj_set_style_text_align(wclock_city_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(wclock_city_, LV_ALIGN_TOP_MID, 0, 6);

    wclock_info_ = MakeLabel(root, small, 0xffffff, "");
    lv_label_set_long_mode(wclock_info_, LV_LABEL_LONG_DOT);
    lv_obj_set_size(wclock_info_, 224, lv_font_get_line_height(small));
    lv_obj_set_style_text_align(wclock_info_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(wclock_info_, LV_ALIGN_TOP_MID, 0, 34);

    const int digit_x[4] = {6, 46, 90, 130};
    for (int d = 0; d < 4; ++d) {
        MakeSegDigit(root, digit_x[d], 60, 34, 68, 8, d < 2 ? kFaceHours : kFaceMinutes, wclock_segments_[d]);
    }

    wclock_icon_ = MakeBox(root, 170, 50, 66, 48, kFaceBg, 0);
    wclock_cond_box_ = MakeBox(root, 168, 102, 68, 20, 0xffffff, 4);
    wclock_cond_ = MakeLabel(wclock_cond_box_, small, 0x000000, "");
    lv_obj_center(wclock_cond_);
    wclock_sec_ = MakeLabel(root, big, kFaceBlue, "--");
    lv_obj_set_pos(wclock_sec_, 190, 128);

    wclock_date_ = MakeLabel(root, big, 0xffffff, "");
    lv_obj_set_pos(wclock_date_, 8, 142);
    wclock_wday_ = MakeLabel(root, big, kFaceGreen, "");
    lv_obj_set_pos(wclock_wday_, 124, 142);

    // thermometer, bar and temperature
    MakeBox(root, 12, 171, 6, 16, 0xff5a4a, 3);
    MakeBox(root, 9, 183, 12, 12, 0xff5a4a, 6);
    MakeBox(root, kBarX, 180, kBarW, 10, kFaceBarBg, 5);
    wclock_temp_fill_ = MakeBox(root, kBarX, 180, 1, 10, 0xffa030, 5);
    wclock_temp_text_ = MakeLabel(root, big, 0xffffff, "--");
    lv_obj_set_pos(wclock_temp_text_, 126, 174);
    // drop, bar and humidity
    MakeBox(root, 13, 201, 6, 9, kFaceBlue, 3);
    MakeBox(root, 10, 205, 12, 12, kFaceBlue, 6);
    MakeBox(root, kBarX, 207, kBarW, 10, kFaceBarBg, 5);
    wclock_hum_fill_ = MakeBox(root, kBarX, 207, 1, 10, kFaceBlue, 5);
    wclock_hum_text_ = MakeLabel(root, big, 0xffffff, "--");
    lv_obj_set_pos(wclock_hum_text_, 126, 201);

    // the little rainbow wave in the corner (moved by WaveStep only while this face shows)
    for (int i = 0; i < kWaveDots; ++i) {
        wclock_wave_[i] = MakeBox(root, 192 + i * 5, 206, 5, 5, kWaveColors[i], 3);
    }
    wclock_wave_timer_ = lv_timer_create(WaveStep, 100, this);
    lv_timer_pause(wclock_wave_timer_);

    lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);
    PaintClockWeather();
}

void WalleDisplay::WaveStep(lv_timer_t* timer) {
    auto* self = static_cast<WalleDisplay*>(lv_timer_get_user_data(timer));
    self->wclock_wave_phase_ = (self->wclock_wave_phase_ + 1) % 360;
    for (int i = 0; i < kWaveDots; ++i) {
        if (self->wclock_wave_[i] != nullptr) {
            const float a = self->wclock_wave_phase_ * 0.35f + i * 0.7f;
            lv_obj_set_y(self->wclock_wave_[i], 205 + static_cast<int>(13.0f * sinf(a)));
        }
    }
}

void WalleDisplay::UpdateWaveTimer() {
    if (wclock_wave_timer_ == nullptr) {
        return;
    }
    if (clock_shown_ && clock_face_ == 1) {
        lv_timer_resume(wclock_wave_timer_);
    } else {
        lv_timer_pause(wclock_wave_timer_);
    }
}

void WalleDisplay::DrawWeatherIcon(int kind, bool day) {
    if (wclock_icon_ == nullptr || (kind == wclock_icon_kind_ && day == wclock_icon_day_)) {
        return;
    }
    wclock_icon_kind_ = kind;
    wclock_icon_day_ = day;
    lv_obj_t* box = wclock_icon_;
    lv_obj_clean(box);
    if (kind < 0) {
        return;
    }
    auto sun = [&](int x, int y, int d) {
        if (!day) {  // a crescent moon: a pale disc with a background disc over its upper right
            MakeBox(box, x, y, d, d, 0xf0e6aa, LV_RADIUS_CIRCLE);
            MakeBox(box, x + d / 3, y - d / 6, d * 9 / 10, d * 9 / 10, kFaceBg, LV_RADIUS_CIRCLE);
            return;
        }
        const int cx = x + d / 2, cy = y + d / 2, r = d * 3 / 4;
        for (int i = 0; i < 8; ++i) {  // rays as dots around the disc
            const float a = i * 0.785398f;
            MakeBox(box, cx + static_cast<int>(r * cosf(a)) - 2, cy + static_cast<int>(r * sinf(a)) - 2, 4, 4, 0xffc83c, 2);
        }
        MakeBox(box, x, y, d, d, 0xffc83c, LV_RADIUS_CIRCLE);
    };
    auto cloud = [&](int x, int y, uint32_t col) {
        MakeBox(box, x, y + 12, 22, 22, col, LV_RADIUS_CIRCLE);
        MakeBox(box, x + 12, y, 28, 28, col, LV_RADIUS_CIRCLE);
        MakeBox(box, x + 28, y + 8, 24, 24, col, LV_RADIUS_CIRCLE);
        MakeBox(box, x + 10, y + 18, 34, 16, col, 8);
    };
    switch (kind) {
        case 0:
            sun(day ? 18 : 16, day ? 9 : 8, day ? 30 : 32);
            break;
        case 1:
            sun(day ? 10 : 8, day ? 6 : 4, day ? 22 : 24);
            cloud(12, 12, 0xdfe6ee);
            break;
        case 2:
            cloud(7, 6, 0xdfe6ee);
            break;
        case 3:
            cloud(7, 0, 0x9aa4ae);
            for (int i = 0; i < 3; ++i) MakeBox(box, 9, 30 + i * 6, 48, 3, 0xc8d0da, 2);
            break;
        case 4:
            cloud(7, 0, 0xaab2c0);
            for (int i = 0; i < 3; ++i) MakeBox(box, 18 + i * 12, 37, 3, 9, kFaceBlue, 2);
            break;
        case 5:
            cloud(7, 0, 0xeef2f7);
            for (int i = 0; i < 3; ++i) MakeBox(box, 17 + i * 12, 39 + (i % 2) * 3, 5, 5, 0xffffff, 3);
            break;
        case 6: {
            cloud(7, 0, 0x7d8592);
            lv_obj_t* bolt = lv_line_create(box);
            lv_line_set_points(bolt, kBoltPoints, 4);
            lv_obj_set_style_line_width(bolt, 3, 0);
            lv_obj_set_style_line_color(bolt, lv_color_hex(0xffd60a), 0);
            lv_obj_set_style_line_rounded(bolt, true, 0);
            break;
        }
        default:
            break;
    }
}

void WalleDisplay::PaintClockWeather() {
    if (wclock_root_ == nullptr) {
        return;
    }
    const ClockWeather& w = wclock_weather_;
    char text[48];
    if (!w.ok) {
        lv_label_set_text(wclock_city_, "Weather");
        lv_obj_add_flag(wclock_cond_box_, LV_OBJ_FLAG_HIDDEN);
        DrawWeatherIcon(-1, true);
        lv_obj_set_width(wclock_temp_fill_, 1);
        lv_obj_set_width(wclock_hum_fill_, 1);
        lv_label_set_text(wclock_temp_text_, "--");
        lv_label_set_text(wclock_hum_text_, "--");
        return;
    }
    lv_label_set_text(wclock_city_, w.place.c_str());
    lv_label_set_text(wclock_cond_, WeatherWord(w.code));
    lv_obj_center(wclock_cond_);
    lv_obj_remove_flag(wclock_cond_box_, LV_OBJ_FLAG_HIDDEN);
    DrawWeatherIcon(WeatherKind(w.code), w.is_day);
    const int temp_w = std::clamp(static_cast<int>((w.temperature + 10.0f) / 45.0f * kBarW), 1, kBarW);   // -10 .. 35 C fills the bar
    lv_obj_set_width(wclock_temp_fill_, temp_w);
    snprintf(text, sizeof(text), "%.0f\xC2\xB0" "C", w.temperature);
    lv_label_set_text(wclock_temp_text_, text);
    lv_obj_set_width(wclock_hum_fill_, std::clamp(w.humidity * kBarW / 100, 1, kBarW));
    snprintf(text, sizeof(text), "%d%%", w.humidity);
    lv_label_set_text(wclock_hum_text_, text);
}

void WalleDisplay::SetClockWeather(const ClockWeather& weather) {
    char sig[160];
    snprintf(sig, sizeof(sig), "%d|%s|%.0f|%.0f|%.0f|%.0f|%.0f|%d|%d|%d|%d", weather.ok, weather.place.c_str(), weather.temperature, weather.feels_like,
             weather.today_min, weather.today_max, weather.wind_kmh, weather.humidity, weather.code, weather.rain_chance, weather.is_day);
    DisplayLockGuard lock(this);
    if (wclock_sig_ == sig) {
        return;
    }
    wclock_sig_ = sig;
    wclock_weather_ = weather;
    wclock_info_index_ = -1;   // the rotating line is rebuilt on the next refresh
    PaintClockWeather();
}

void WalleDisplay::RefreshWeatherClock(time_t now) {
    struct tm local;
    localtime_r(&now, &local);
    const bool synced = local.tm_year >= 2025 - 1900;
    DisplayLockGuard lock(this);
    char text[48];
    if (synced) {
        snprintf(text, sizeof(text), "%02d", local.tm_sec);
    } else {
        snprintf(text, sizeof(text), "--");
    }
    lv_label_set_text(wclock_sec_, text);

    const int minute_of_day = synced ? local.tm_hour * 60 + local.tm_min : -1;
    if (minute_of_day != wclock_last_minute_) {
        wclock_last_minute_ = minute_of_day;
        const int digits[4] = {synced ? local.tm_hour / 10 : -1, synced ? local.tm_hour % 10 : -1, synced ? local.tm_min / 10 : -1, synced ? local.tm_min % 10 : -1};
        for (int d = 0; d < 4; ++d) {
            SetSegDigit(wclock_segments_[d], digits[d]);
        }
        if (synced) {
            snprintf(text, sizeof(text), "%02d-%02d-%04d", local.tm_mday, local.tm_mon + 1, local.tm_year + 1900);
            lv_label_set_text(wclock_date_, text);
            lv_label_set_text(wclock_wday_, kWeekdayNames[local.tm_wday % 7]);
        } else {
            lv_label_set_text(wclock_date_, "waiting for time");
            lv_label_set_text(wclock_wday_, "");
        }
    }

    // The line under the city changes every 4 seconds: wind, today's range, feels like, chance of rain.
    const ClockWeather& w = wclock_weather_;
    std::string lines[4];
    int n = 0;
    if (w.ok) {
        snprintf(text, sizeof(text), "Wind %.0f km/h", w.wind_kmh);
        lines[n++] = text;
        snprintf(text, sizeof(text), "Min %.0f\xC2\xB0  Max %.0f\xC2\xB0", w.today_min, w.today_max);
        lines[n++] = text;
        snprintf(text, sizeof(text), "Feels like %.0f\xC2\xB0", w.feels_like);
        lines[n++] = text;
        if (w.rain_chance >= 0) {
            snprintf(text, sizeof(text), "Rain today %d%%", w.rain_chance);
            lines[n++] = text;
        }
    } else {
        lines[n++] = "Set a weather city";
    }
    const int index = static_cast<int>((now / 4) % n);
    if (index != wclock_info_index_) {
        wclock_info_index_ = index;
        lv_label_set_text(wclock_info_, lines[index].c_str());
    }
}

void WalleDisplay::CreateFlipClock() {
    const lv_font_t* big = &lv_font_montserrat_20;
    lv_obj_t* root = MakeBox(clock_root_, 0, 0, width_, height_, kFaceBg, 0);
    fclock_root_ = root;
    // One flip card: a dark card with a lighter top half, the digit, and the black split line (with its two notches) over it.
    auto card = [&](int x, int y, int w, int h, int index, int dw, int dh, int t) {
        MakeBox(root, x, y, w, h, 0x2a2a2a, 6);
        MakeBox(root, x, y, w, h / 2, 0x363636, 6);
        MakeSegDigit(root, x + (w - dw) / 2, y + (h - dh) / 2, dw, dh, t, 0xf2f2f2, fclock_segments_[index]);
        MakeBox(root, x, y + h / 2 - 1, w, 2, kFaceBg, 0);
        MakeBox(root, x - 1, y + h / 2 - 3, 4, 6, kFaceBg, 1);
        MakeBox(root, x + w - 3, y + h / 2 - 3, 4, 6, kFaceBg, 1);
    };
    const int top_x[4] = {6, 60, 130, 184};
    for (int d = 0; d < 4; ++d) {
        card(top_x[d], 34, 50, 76, d, 30, 54, 7);
    }
    MakeBox(root, 116, 58, 7, 7, 0xf2f2f2, 2);   // the colon
    MakeBox(root, 116, 82, 7, 7, 0xf2f2f2, 2);
    card(130, 136, 46, 72, 4, 28, 50, 6);         // seconds
    card(182, 136, 46, 72, 5, 28, 50, 6);
    fclock_wday_ = MakeLabel(root, big, 0x5be35b, "");
    lv_obj_set_pos(fclock_wday_, 26, 146);
    fclock_date_ = MakeLabel(root, big, 0xffffff, "");
    lv_obj_set_pos(fclock_date_, 8, 180);
    lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);
}

void WalleDisplay::RefreshFlipClock(time_t now) {
    struct tm local;
    localtime_r(&now, &local);
    const bool synced = local.tm_year >= 2025 - 1900;
    DisplayLockGuard lock(this);
    const int second = synced ? local.tm_sec : -1;
    if (second != fclock_last_second_) {
        fclock_last_second_ = second;
        SetSegDigit(fclock_segments_[4], synced ? second / 10 : -1);
        SetSegDigit(fclock_segments_[5], synced ? second % 10 : -1);
    }
    const int minute_of_day = synced ? local.tm_hour * 60 + local.tm_min : -1;
    if (minute_of_day == fclock_last_minute_) {
        return;
    }
    fclock_last_minute_ = minute_of_day;
    SetSegDigit(fclock_segments_[0], synced ? local.tm_hour / 10 : -1);
    SetSegDigit(fclock_segments_[1], synced ? local.tm_hour % 10 : -1);
    SetSegDigit(fclock_segments_[2], synced ? local.tm_min / 10 : -1);
    SetSegDigit(fclock_segments_[3], synced ? local.tm_min % 10 : -1);
    char text[48];
    if (synced) {
        snprintf(text, sizeof(text), "%02d-%02d-%04d", local.tm_mday, local.tm_mon + 1, local.tm_year + 1900);
        lv_label_set_text(fclock_date_, text);
        lv_label_set_text(fclock_wday_, kWeekdayNames[local.tm_wday % 7]);
    } else {
        lv_label_set_text(fclock_date_, "waiting for time");
        lv_label_set_text(fclock_wday_, "");
    }
}

// ---------------------------------------------------------------------------------------------- the city clock face (clock_face = city)
// With walle_city_art.inc (made by tools/make_city_art.py, not in git) the face lies on Seeed's SenseCAP Indicator clock background (Apache-2.0), shrunk to
// 240 x 240; without it the skylines are drawn here in the same colours.
#if __has_include("walle_city_art.inc")
#include "walle_city_art.inc"
#define WALLE_HAS_CITY_ART 1
#endif
namespace {
constexpr uint32_t kCityNight = 0x0a1f2b;      // the dark middle
constexpr uint32_t kCitySkyTop = 0x9cea7b;     // the light green sky over the top skyline
constexpr uint32_t kCitySkyLow = 0x3fae62;
constexpr uint32_t kCityShadow = 0x0c2b2c;     // the top skyline's dark buildings
constexpr uint32_t kCityCard = 0x123c55;
constexpr uint32_t kCityCardTop = 0x174a68;
constexpr uint32_t kCityDigit = 0xf2f6f8;
// A wind turbine's blades in a 24 x 24 box with the hub in the middle (lv_line keeps pointers to its points, so they live here).
const lv_point_precise_t kBladeA[] = {{12, 0}, {12, 12}, {23, 18}};
const lv_point_precise_t kBladeB[] = {{12, 12}, {1, 18}};

void Turbine(lv_obj_t* parent, int x, int base_y, int height, uint32_t color) {
    MakeBox(parent, x - 1, base_y - height, 2, height, color, 0);
    for (const auto* pts : {kBladeA, kBladeB}) {
        lv_obj_t* line = lv_line_create(parent);
        lv_line_set_points(line, pts, pts == kBladeA ? 3 : 2);
        lv_obj_set_style_line_width(line, 2, 0);
        lv_obj_set_style_line_color(line, lv_color_hex(color), 0);
        lv_obj_set_style_line_rounded(line, true, 0);
        lv_obj_set_pos(line, x - 12, base_y - height - 12);
    }
}
}  // namespace

void WalleDisplay::CreateCityClock() {
    const lv_font_t* small = LV_FONT_DEFAULT;
    lv_obj_t* root = MakeBox(clock_root_, 0, 0, width_, height_, kCityNight, 0);
    cclock_root_ = root;
    int date_y = 90, cards_y = 110;
#ifdef WALLE_HAS_CITY_ART
    static lv_image_dsc_t art;   // the picture stays in flash; LVGL draws it straight from there
    memset(&art, 0, sizeof(art));
    art.header.magic = LV_IMAGE_HEADER_MAGIC;
    art.header.cf = LV_COLOR_FORMAT_RGB565;
    art.header.w = kCityArtSize;
    art.header.h = kCityArtSize;
    art.header.stride = kCityArtSize * 2;
    art.data_size = sizeof(kCityArtData);
    art.data = kCityArtData;
    lv_obj_t* bg = lv_image_create(root);
    lv_image_set_src(bg, &art);
    lv_obj_set_pos(bg, (width_ - kCityArtSize) / 2, (height_ - kCityArtSize) / 2);
    lv_obj_set_style_bg_color(root, lv_color_hex(0x000000), 0);
    date_y = 64;
    cards_y = 86;
#else
    // the top: a green sky with a dark skyline standing on its lower edge, cranes and turbines
    lv_obj_t* sky = MakeBox(root, 0, 0, width_, 82, kCitySkyTop, 0);
    lv_obj_set_style_bg_grad_color(sky, lv_color_hex(kCitySkyLow), 0);
    lv_obj_set_style_bg_grad_dir(sky, LV_GRAD_DIR_VER, 0);
    const int top_buildings[][3] = {{0, 18, 22}, {16, 14, 34}, {30, 20, 26}, {50, 10, 48}, {60, 18, 30}, {78, 24, 40}, {102, 12, 56}, {114, 20, 34},
                                    {134, 16, 44}, {150, 26, 28}, {176, 14, 38}, {190, 22, 24}, {212, 12, 32}, {224, 16, 20}};
    for (const auto& b : top_buildings) {   // x, width, height
        MakeBox(root, b[0], 82 - b[2], b[1], b[2], kCityShadow, 0);
    }
    MakeBox(root, 106, 82 - 66, 4, 10, kCityShadow, 1);   // a spire
    MakeBox(root, 150, 82 - 52, 34, 3, kCityShadow, 0);   // a crane: jib and mast
    MakeBox(root, 156, 82 - 52, 3, 24, kCityShadow, 0);
    Turbine(root, 196, 82 - 24, 30, kCityShadow);
    Turbine(root, 226, 82 - 20, 24, kCityShadow);
#endif

    cclock_date_ = MakeLabel(root, small, 0xffffff, "");
    lv_obj_set_pos(cclock_date_, 10, date_y);

    // two big flip cards: HH and MM
    for (int c = 0; c < 2; ++c) {
        const int x = c == 0 ? 6 : 124;
        const int y = cards_y;
        MakeBox(root, x, y, 110, 72, kCityCard, 7);
        MakeBox(root, x, y, 110, 36, kCityCardTop, 7);
        for (int d = 0; d < 2; ++d) {
            MakeSegDigit(root, x + 14 + d * 46, y + 10, 36, 52, 7, kCityDigit, cclock_segments_[c * 2 + d]);
        }
        MakeBox(root, x, y + 35, 110, 2, kCityNight, 0);   // the split line
    }
    MakeBox(root, 118, cards_y + 20, 4, 4, kCityDigit, 2);   // the colon
    MakeBox(root, 118, cards_y + 46, 4, 4, kCityDigit, 2);
#ifndef WALLE_HAS_CITY_ART
    // the bottom: a green skyline in three shades with turbines
    const int low_buildings[][4] = {{0, 20, 26, 0x2f9e57}, {18, 14, 40, 0x4cc46a}, {32, 24, 30, 0x2f9e57}, {56, 12, 48, 0x7fdc7a}, {68, 20, 34, 0x4cc46a},
                                    {88, 16, 24, 0x2f9e57}, {104, 22, 44, 0x4cc46a}, {126, 12, 30, 0x7fdc7a}, {138, 26, 38, 0x2f9e57}, {164, 14, 26, 0x4cc46a},
                                    {178, 20, 42, 0x7fdc7a}, {198, 16, 30, 0x2f9e57}, {214, 26, 22, 0x4cc46a}};
    for (const auto& b : low_buildings) {   // x, width, height, colour
        MakeBox(root, b[0], height_ - b[2], b[1], b[2], b[3], 0);
    }
    Turbine(root, 46, height_ - 30, 26, 0x9be8a0);
    Turbine(root, 156, height_ - 38, 22, 0x9be8a0);
    Turbine(root, 232, height_ - 22, 26, 0x9be8a0);
#endif
    lv_obj_add_flag(root, LV_OBJ_FLAG_HIDDEN);
}

void WalleDisplay::RefreshCityClock(time_t now) {
    struct tm local;
    localtime_r(&now, &local);
    const bool synced = local.tm_year >= 2025 - 1900;
    const int minute_of_day = synced ? local.tm_hour * 60 + local.tm_min : -1;
    if (minute_of_day == cclock_last_minute_) {
        return;
    }
    cclock_last_minute_ = minute_of_day;
    DisplayLockGuard lock(this);
    SetSegDigit(cclock_segments_[0], synced ? local.tm_hour / 10 : -1);
    SetSegDigit(cclock_segments_[1], synced ? local.tm_hour % 10 : -1);
    SetSegDigit(cclock_segments_[2], synced ? local.tm_min / 10 : -1);
    SetSegDigit(cclock_segments_[3], synced ? local.tm_min % 10 : -1);
    static constexpr const char* kDayNames[7] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    char text[64];
    if (synced) {
        snprintf(text, sizeof(text), "%s, %02d-%02d-%04d", kDayNames[local.tm_wday % 7], local.tm_mday, local.tm_mon + 1, local.tm_year + 1900);
    } else {
        snprintf(text, sizeof(text), "waiting for time");
    }
    lv_label_set_text(cclock_date_, text);
}

void WalleDisplay::SetClockFace(int face) {
    DisplayLockGuard lock(this);
    clock_face_ = (face >= 0 && face <= 3) ? face : 0;
    if (wclock_root_ != nullptr) {
        if (clock_face_ == 1) lv_obj_remove_flag(wclock_root_, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(wclock_root_, LV_OBJ_FLAG_HIDDEN);
    }
    if (fclock_root_ != nullptr) {
        if (clock_face_ == 2) lv_obj_remove_flag(fclock_root_, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(fclock_root_, LV_OBJ_FLAG_HIDDEN);
    }
    if (cclock_root_ != nullptr) {
        if (clock_face_ == 3) lv_obj_remove_flag(cclock_root_, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(cclock_root_, LV_OBJ_FLAG_HIDDEN);
    }
    cclock_last_minute_ = -2;
    clock_last_minute_ = -1;
    wclock_last_minute_ = -2;
    fclock_last_minute_ = -2;
    fclock_last_second_ = -2;
    wclock_info_index_ = -1;
    UpdateWaveTimer();
}

// Nayuki's qrcodegen, linked in by the esp_emote_gfx component (its header is not on our include path,
// and these three functions are all we need; C ABI, enums are plain ints). Error correction 0 = LOW,
// mask -1 = automatic. A QR version 10 symbol is the biggest we allow: 57 x 57 modules, 408 bytes.
extern "C" {
bool qrcodegen_encodeText(const char* text, uint8_t tempBuffer[], uint8_t qrcode[], int ecl,
                          int minVersion, int maxVersion, int mask, bool boostEcl);
int qrcodegen_getSize(const uint8_t qrcode[]);
bool qrcodegen_getModule(const uint8_t qrcode[], int x, int y);
}

namespace {
constexpr int kQrSize = 164;      // canvas width and height in pixels
constexpr int kQrBufLen = 410;    // >= ((10 * 4 + 17)^2 + 7) / 8 + 1
}  // namespace

bool WalleDisplay::DrawQr(const std::string& text) {
    if (qr_buf_ == nullptr) {
        return false;
    }
    uint8_t temp[kQrBufLen];
    uint8_t code[kQrBufLen];
    if (!qrcodegen_encodeText(text.c_str(), temp, code, 0, 1, 10, -1, true)) {
        return false;  // text too long for version 10
    }
    const int modules = qrcodegen_getSize(code);
    const int scale = std::max(1, kQrSize / modules);
    const int offset = (kQrSize - modules * scale) / 2;
    const lv_color_t dark = lv_color_hex(0x000000);
    lv_canvas_fill_bg(qr_code_, lv_color_hex(0xffffff), LV_OPA_COVER);
    for (int y = 0; y < modules; ++y) {
        for (int x = 0; x < modules; ++x) {
            if (!qrcodegen_getModule(code, x, y)) {
                continue;
            }
            for (int dy = 0; dy < scale; ++dy) {
                for (int dx = 0; dx < scale; ++dx) {
                    lv_canvas_set_px(qr_code_, offset + x * scale + dx, offset + y * scale + dy, dark, LV_OPA_COVER);
                }
            }
        }
    }
    return true;
}

void WalleDisplay::CreateQr() {
    // Static compiled-in font, same reasoning as CreateClock(): never the theme's swappable one.
    const lv_font_t* font = LV_FONT_DEFAULT;
    qr_root_ = MakeBox(lv_layer_top(), 0, 0, width_, height_, 0xffffff, 0);
    qr_title_ = MakeLabel(qr_root_, font, 0x101010, "");
    lv_obj_align(qr_title_, LV_ALIGN_TOP_MID, 0, 8);
    // LVGL's own QR widget is not used: the esp_emote_gfx component already links the same
    // qrcodegen library, and enabling both gives duplicate symbols. We draw the code onto a canvas.
    qr_code_ = lv_canvas_create(qr_root_);
    const size_t size = LV_CANVAS_BUF_SIZE(kQrSize, kQrSize, 16, LV_DRAW_BUF_STRIDE_ALIGN);
    qr_buf_ = static_cast<uint8_t*>(
        heap_caps_aligned_alloc(LV_DRAW_BUF_ALIGN, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (qr_buf_ == nullptr) {
        ESP_LOGE(TAG, "No memory for the %u byte QR canvas", (unsigned)size);
    } else {
        lv_canvas_set_buffer(qr_code_, qr_buf_, kQrSize, kQrSize, LV_COLOR_FORMAT_RGB565);
        lv_canvas_fill_bg(qr_code_, lv_color_hex(0xffffff), LV_OPA_COVER);
    }
    lv_obj_align(qr_code_, LV_ALIGN_TOP_MID, 0, 34);
    qr_url_ = MakeLabel(qr_root_, font, 0x101010, "");
    lv_obj_set_width(qr_url_, width_ - 8);
    lv_obj_set_style_text_align(qr_url_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(qr_url_, LV_ALIGN_BOTTOM_MID, 0, -10);
    lv_obj_add_flag(qr_root_, LV_OBJ_FLAG_HIDDEN);
}

void WalleDisplay::ShowQr(const QrPage& page, int index, int count) {
    DisplayLockGuard lock(this);
    if (qr_root_ == nullptr) {
        CreateQr();
    }
    char title[96];
    if (count > 1) {
        snprintf(title, sizeof(title), "%d/%d  %s", index + 1, count, page.title.c_str());
    } else {
        snprintf(title, sizeof(title), "%s", page.title.c_str());
    }
    lv_label_set_text(qr_title_, title);
    lv_label_set_text(qr_url_, page.url.c_str());
    if (!DrawQr(page.url)) {
        ESP_LOGW(TAG, "QR code for %s could not be drawn", page.url.c_str());
    }
    lv_obj_remove_flag(qr_root_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(qr_root_);
    if (status_dot_ != nullptr) {
        lv_obj_move_foreground(status_dot_);
    }
    qr_shown_ = true;
}

void WalleDisplay::HideQr() {
    if (!qr_shown_ || qr_root_ == nullptr) {
        return;
    }
    DisplayLockGuard lock(this);
    lv_obj_add_flag(qr_root_, LV_OBJ_FLAG_HIDDEN);
    qr_shown_ = false;
}

// ------------------------------------------------------------------------------------------------------ cover wallpaper (the voice server's Spotify cover)
namespace {
constexpr int64_t kCoverKeepUs = 45 * 1000000LL;   // the picture goes when nothing renews it for this long (the voice server renews it every 15 s)
constexpr int64_t kCoverIdleUs = 1500 * 1000LL;    // after a conversation the cover comes back this long after the robot is in Standby again
}  // namespace

void WalleDisplay::CreateCover() {
    cover_root_ = MakeBox(lv_layer_top(), 0, 0, width_, height_, 0x000000, 0);
    cover_img_ = lv_image_create(cover_root_);
    lv_obj_set_pos(cover_img_, 0, 0);
    lv_obj_remove_flag(cover_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(cover_img_, LV_OBJ_FLAG_SCROLLABLE);
    // The radar sweep's layer (see CoverSweep): over the picture, under the Wi-Fi icon and the state line made next. Transparent, hidden until a sweep is asked for.
    sweep_obj_ = lv_obj_create(cover_root_);
    lv_obj_remove_style_all(sweep_obj_);
    lv_obj_set_pos(sweep_obj_, 0, 0);
    lv_obj_set_size(sweep_obj_, width_, height_);
    lv_obj_remove_flag(sweep_obj_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(sweep_obj_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(sweep_obj_, SweepDrawCb, LV_EVENT_DRAW_MAIN, this);
    lv_obj_add_flag(sweep_obj_, LV_OBJ_FLAG_HIDDEN);
    cover_wifi_ = MakeLabel(cover_root_, &BUILTIN_ICON_FONT, 0xffffff, "");   // the Wi-Fi icon again, over the picture
    CreateWifiBars(cover_wifi_, cover_wifi_bars_);
    PaintWifiBars();
    PlaceWifiCorner();
    // The robot's state (Listening..., Thinking..., Speaking...) stays on the cover while a conversation runs: only this line shows, the picture does not go away.
    cover_status_ = MakeLabel(cover_root_, LV_FONT_DEFAULT, 0xffffff, "");
    lv_obj_set_width(cover_status_, 130);
    lv_label_set_long_mode(cover_status_, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(cover_status_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(cover_status_, LV_ALIGN_TOP_MID, 0, 8);
    lv_obj_add_flag(cover_status_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(cover_root_, LV_OBJ_FLAG_HIDDEN);
}

// ------------------------------------------------------------------------------------------------------ radar sweep over the cover (firmware 151)
namespace {
// The leading line plus four bands of fading green behind it: from / to in tenths of a degree behind the line, and the band's opacity. Each band is one triangle from the
// middle (its outer edge a chord: for the widest band, 16 degrees at r = 110, at most 1 px inside the circle).
struct SweepBand {
    int from10;
    int to10;
    lv_opa_t opa;
};
constexpr SweepBand kSweepBands[] = {{0, 60, 120}, {60, 140, 78}, {140, 260, 44}, {260, 420, 20}};
constexpr int kSweepEdges10[] = {0, 60, 140, 260, 420};
constexpr int kSweepInner = 7;   // the bright line starts this far out, so the home dot in the middle stays visible
constexpr int kSweepPad = 3;     // anti-aliasing and line width around the drawn shapes

void SweepPoint(int cx, int cy, int r, int deg10, lv_point_precise_t* p) {   // deg10: 0 = up, clockwise
    const float a = static_cast<float>(deg10) * (3.14159265f / 1800.0f);
    p->x = static_cast<lv_value_precise_t>(lroundf(static_cast<float>(cx) + static_cast<float>(r) * sinf(a)));
    p->y = static_cast<lv_value_precise_t>(lroundf(static_cast<float>(cy) - static_cast<float>(r) * cosf(a)));
}

// The box around everything the sweep draws with its leading line at deg10 (the shapes lie inside the hull of these points).
lv_area_t SweepArea(int cx, int cy, int r, int deg10) {
    lv_area_t a = {cx - kSweepPad, cy - kSweepPad, cx + kSweepPad, cy + kSweepPad};
    for (const int e : kSweepEdges10) {
        lv_point_precise_t p;
        SweepPoint(cx, cy, r, deg10 - e, &p);
        a.x1 = std::min<int32_t>(a.x1, static_cast<int32_t>(p.x) - kSweepPad);
        a.y1 = std::min<int32_t>(a.y1, static_cast<int32_t>(p.y) - kSweepPad);
        a.x2 = std::max<int32_t>(a.x2, static_cast<int32_t>(p.x) + kSweepPad);
        a.y2 = std::max<int32_t>(a.y2, static_cast<int32_t>(p.y) + kSweepPad);
    }
    return a;
}
}  // namespace

void WalleDisplay::CoverSweep(int cx, int cy, int r, int period_ms) {
    if (r <= 0 || period_ms <= 0) {
        sweep_spec_ = 0;
        return;
    }
    cx = std::clamp(cx, 0, 239);
    cy = std::clamp(cy, 0, 239);
    r = std::clamp(r, 10, 340);
    period_ms = std::clamp(period_ms, 800, 30000);
    sweep_spec_ = static_cast<uint64_t>(cx) | (static_cast<uint64_t>(cy) << 16) | (static_cast<uint64_t>(r) << 32) | (static_cast<uint64_t>(period_ms) << 48);
}

// Called from the display's 40 ms timer: the sweep turns with the clock (so a new picture does not restart it), and only the box it covered before and the box it covers
// now are drawn again, about 100 x 80 pixels a step instead of the whole screen.
void WalleDisplay::UpdateSweep() {
    if (sweep_obj_ == nullptr) {
        return;
    }
    const uint64_t spec = sweep_spec_.load();
    if (spec == 0 || !cover_shown_.load()) {
        if (sweep_deg10_ >= 0 || !lv_obj_has_flag(sweep_obj_, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(sweep_obj_, LV_OBJ_FLAG_HIDDEN);   // (hiding it draws the picture clean again)
            sweep_deg10_ = -1;
        }
        return;
    }
    const int cx = static_cast<int>(spec & 0xffff);
    const int cy = static_cast<int>((spec >> 16) & 0xffff);
    const int r = static_cast<int>((spec >> 32) & 0xffff);
    const int period = std::max(1, static_cast<int>((spec >> 48) & 0xffff));
    const int64_t ms = esp_timer_get_time() / 1000;
    const int deg10 = static_cast<int>((ms % period) * 3600 / period);
    const bool moved_centre = cx != sweep_cx_ || cy != sweep_cy_ || r != sweep_r_;
    if (deg10 == sweep_deg10_ && !moved_centre) {
        return;
    }
    const bool fresh = sweep_deg10_ < 0 || moved_centre;
    sweep_cx_ = cx;
    sweep_cy_ = cy;
    sweep_r_ = r;
    sweep_period_ms_ = period;
    const lv_area_t now_area = SweepArea(cx, cy, r, deg10);
    if (fresh) {
        sweep_deg10_ = deg10;
        sweep_area_ = now_area;
        if (lv_obj_has_flag(sweep_obj_, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_remove_flag(sweep_obj_, LV_OBJ_FLAG_HIDDEN);   // (showing it draws the whole layer once)
        } else {
            lv_obj_invalidate(sweep_obj_);
        }
        return;
    }
    lv_area_t both = sweep_area_;
    both.x1 = std::min(both.x1, now_area.x1);
    both.y1 = std::min(both.y1, now_area.y1);
    both.x2 = std::max(both.x2, now_area.x2);
    both.y2 = std::max(both.y2, now_area.y2);
    sweep_deg10_ = deg10;
    sweep_area_ = now_area;
    lv_obj_invalidate_area(sweep_obj_, &both);
}

void WalleDisplay::SweepDrawCb(lv_event_t* e) {
    auto* self = static_cast<WalleDisplay*>(lv_event_get_user_data(e));
    if (self == nullptr || self->sweep_deg10_ < 0) {
        return;
    }
    lv_layer_t* layer = lv_event_get_layer(e);
    const int cx = self->sweep_cx_;
    const int cy = self->sweep_cy_;
    const int r = self->sweep_r_;
    const int lead = self->sweep_deg10_;
    lv_draw_triangle_dsc_t tri;
    lv_draw_triangle_dsc_init(&tri);
    tri.color = lv_color_hex(0x22e05a);
    for (const auto& band : kSweepBands) {
        tri.opa = band.opa;
        tri.p[0].x = cx;
        tri.p[0].y = cy;
        SweepPoint(cx, cy, r, lead - band.from10, &tri.p[1]);
        SweepPoint(cx, cy, r, lead - band.to10, &tri.p[2]);
        lv_draw_triangle(layer, &tri);
    }
    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.color = lv_color_hex(0x8dffad);
    line.width = 2;
    line.opa = LV_OPA_COVER;
    SweepPoint(cx, cy, kSweepInner, lead, &line.p1);
    SweepPoint(cx, cy, r, lead, &line.p2);
    lv_draw_line(layer, &line);
}

uint8_t* WalleDisplay::CoverStage() {
    if (cover_stage_ == nullptr) {
        cover_stage_ = static_cast<uint8_t*>(heap_caps_malloc(kCoverBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (cover_stage_ == nullptr) {
            ESP_LOGE(TAG, "No memory for the %u byte cover picture", (unsigned)kCoverBytes);
        }
    }
    return cover_stage_;
}

// The screen's copy of the picture, made on first use and shared by the Spotify cover and the station cover (display lock held).
bool WalleDisplay::EnsureCoverBuf() {
    if (cover_buf_ != nullptr) {
        return true;
    }
    cover_buf_ = static_cast<uint8_t*>(heap_caps_aligned_alloc(LV_DRAW_BUF_ALIGN, kCoverBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (cover_buf_ == nullptr) {
        ESP_LOGE(TAG, "No memory for the cover picture");
        return false;
    }
    cover_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
    cover_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
    cover_dsc_.header.w = 240;
    cover_dsc_.header.h = 240;
    cover_dsc_.header.stride = 240 * 2;
    cover_dsc_.data_size = kCoverBytes;
    cover_dsc_.data = cover_buf_;
    lv_image_set_src(cover_img_, &cover_dsc_);
    if (radio_img_ != nullptr) {
        lv_image_set_src(radio_img_, &cover_dsc_);
    }
    return true;
}

bool WalleDisplay::CoverShow() {
    if (cover_stage_ == nullptr || cover_img_ == nullptr || width_ != 240 || height_ != 240) {
        return false;
    }
    if (radio_valid_.load()) {
        return false;   // the station cover owns the picture buffers (the radio plays); the Spotify cover is sent again when it is gone
    }
    DisplayLockGuard lock(this);
    if (!EnsureCoverBuf()) {
        return false;
    }
    memcpy(cover_buf_, cover_stage_, kCoverBytes);
    lv_obj_invalidate(cover_img_);
    cover_valid_ = true;
    cover_until_us_ = esp_timer_get_time() + kCoverKeepUs;
    return true;
}

void WalleDisplay::CoverKeep() {
    if (cover_valid_.load()) {
        cover_until_us_ = esp_timer_get_time() + kCoverKeepUs;
    }
}

void WalleDisplay::CoverClear() {
    sweep_spec_ = 0;
    if (radio_valid_.load()) {
        return;   // the picture in the buffers is the station's, not the Spotify cover that is being cleared
    }
    cover_valid_ = false;
    cover_until_us_ = 0;
}

// ------------------------------------------------------------------------------------------------------ station cover (the radio station's logo as the music screen's background)
namespace {
constexpr int64_t kRadioMusicOffGraceUs = 20 * 1000000LL;   // the music screen may blink off (the radio ducks while Jarvis speaks) this long before the picture is dropped
}  // namespace

// Before the ribbon and the bars are made, so they lie over the picture. Same parts as the cover wallpaper: the picture and the Wi-Fi icon again (the stock top bar is under the picture).
void WalleDisplay::CreateRadioArt() {
    radio_root_ = MakeBox(lv_layer_top(), 0, 0, width_, height_, 0x000000, 0);
    radio_img_ = lv_image_create(radio_root_);
    lv_obj_set_pos(radio_img_, 0, 0);
    lv_obj_remove_flag(radio_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(radio_img_, LV_OBJ_FLAG_SCROLLABLE);
    radio_wifi_ = MakeLabel(radio_root_, &BUILTIN_ICON_FONT, 0xffffff, "");
    CreateWifiBars(radio_wifi_, radio_wifi_bars_);
    // The song title: a dark strip with a line that scrolls when it is too long, where the bottom bar's text used to be (the picture covers the bottom bar).
    radio_bar_ = MakeBox(radio_root_, 0, height_ - 30, width_, 24, 0x000000, 0);
    lv_obj_set_style_bg_opa(radio_bar_, LV_OPA_60, 0);
    radio_title_ = MakeLabel(radio_root_, LV_FONT_DEFAULT, 0xffffff, "");
    lv_obj_set_width(radio_title_, width_ - 16);
    lv_label_set_long_mode(radio_title_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(radio_title_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(radio_title_, 8, height_ - 26);
    lv_obj_add_flag(radio_bar_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(radio_title_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(radio_root_, LV_OBJ_FLAG_HIDDEN);
}

bool WalleDisplay::RadioShow() {
    if (cover_stage_ == nullptr || radio_img_ == nullptr || width_ != 240 || height_ != 240) {
        return false;
    }
    if (!music_screen_shown_.load()) {
        return false;   // the radio picture only goes into the buffers while the music screen is up (a Spotify cover may still be using them); the sender tries again
    }
    DisplayLockGuard lock(this);
    if (!EnsureCoverBuf()) {
        return false;
    }
    memcpy(cover_buf_, cover_stage_, kCoverBytes);
    lv_obj_invalidate(radio_img_);
    cover_valid_ = false;   // whichever source sent last wins: a Spotify cover that was still held is gone, the buffer is the station's now
    cover_until_us_ = 0;
    radio_music_off_us_ = 0;
    radio_valid_ = true;
    return true;
}

void WalleDisplay::SetRadioTitle(const std::string& text) {
    std::lock_guard<std::mutex> g(radio_title_mutex_);
    if (text != radio_title_text_) {
        radio_title_text_ = text;
        radio_title_dirty_ = true;
    }
}

std::string WalleDisplay::RadioTitle() {
    std::lock_guard<std::mutex> g(radio_title_mutex_);
    return radio_title_text_;
}

void WalleDisplay::RadioClear() {
    radio_valid_ = false;
    SetRadioTitle("");
}

// LVGL timer (display lock held). The station cover shows only over the music screen, with the setting "station cover"; with another music picture chosen it stays held
// (so changing the setting back shows it at once); it is dropped when the music screen has been gone for a while, which also makes the sender bring it again.
void WalleDisplay::UpdateRadioArt() {
    if (radio_root_ == nullptr) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (radio_valid_.load()) {
        if (music_screen_shown_.load()) {
            radio_music_off_us_ = 0;
        } else if (radio_music_off_us_ == 0) {
            radio_music_off_us_ = now;
        } else if (now - radio_music_off_us_ > kRadioMusicOffGraceUs) {
            radio_valid_ = false;
            radio_music_off_us_ = 0;
            SetRadioTitle("");   // the picture is gone, so is its title (the sender brings both again)
        }
    }
    if (radio_title_dirty_.exchange(false) && radio_title_ != nullptr) {   // a new song title (set by the web task, put into the label here, under the display lock)
        std::string text;
        {
            std::lock_guard<std::mutex> g(radio_title_mutex_);
            text = radio_title_text_;
        }
        lv_label_set_text(radio_title_, text.c_str());
        SetShown(radio_title_, !text.empty());
        SetShown(radio_bar_, !text.empty());
    }
    const bool want = radio_valid_.load() && music_screen_shown_.load() && music_icon_.load() == kStationIcon && !blank_ && !clock_shown_ &&
                      !qr_shown_.load() && !game_shown_.load();
    if (want == radio_shown_.load()) {
        return;
    }
    radio_shown_ = want;
    if (want) {
        PlaceWifiCorner();
        PaintWifiBars();
        SetShown(radio_root_, true);
        if (status_dot_ != nullptr) {
            lv_obj_move_foreground(status_dot_);
        }
        if (mute_on_) {
            PlaceMuteIcon();
        }
    } else {
        SetShown(radio_root_, false);
    }
}

// LVGL timer (display lock held). The cover shows while the robot is idle and has a fresh picture, and never over the clock, the nap screen, a QR page, the game or the music screen.
void WalleDisplay::UpdateCoverScreen() {
    if (cover_root_ == nullptr) {
        return;
    }
    if (cover_status_dirty_.exchange(false) && cover_status_ != nullptr) {   // the state line on the cover: shown while a conversation runs, hidden in Standby
        std::string text;
        {
            std::lock_guard<std::mutex> g(cover_status_mutex_);
            text = cover_status_text_;
        }
        lv_label_set_text(cover_status_, text.c_str());
        if (text.empty()) {
            lv_obj_add_flag(cover_status_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(cover_status_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    const int64_t now = esp_timer_get_time();
    const bool idle = !conv_busy_.load() && now - conv_idle_us_.load() > kCoverIdleUs;
    // The cover beats the idle clock (see DeferClockForCover): the clock gives way to a cover, and returns 4 s after the cover is gone.
    const bool held = HasCover();
    if (held) {
        cover_held_prev_ = true;
    } else if (cover_held_prev_) {
        cover_held_prev_ = false;
        cover_gone_us_ = now;
    }
    if (!clock_shown_) {
        clock_hook_sent_ = false;
    }
    if (clock_hook_) {
        if (held && idle && clock_shown_ && !clock_hook_sent_) {
            clock_hook_sent_ = true;
            clock_hook_(false);   // the clock goes, the cover takes its place, and the clock is held back for later
        } else if (!held && !cover_held_prev_ && clock_pending_.load() && idle && !clock_shown_ && now - cover_gone_us_ > 4000 * 1000LL) {
            clock_pending_ = false;
            clock_hook_(true);   // the cover has been gone for 4 seconds: the clock it held back comes up and stays until the robot is woken
        }
    }
    // Not tied to Standby any more: the cover stays through a wake-up (only the state line shows on it) and flips to the next song's cover by itself; it goes only when the voice
    // server clears it ("stop tracking Spotify", the music stopped) or stops renewing it.
    const bool want = cover_valid_.load() && now < cover_until_us_.load() && !blank_ && !clock_shown_ && !qr_shown_.load() &&
                      !game_shown_.load() && !music_screen_shown_.load();
    if (want == cover_shown_.load()) {
        return;
    }
    cover_shown_ = want;
    if (want) {
        PlaceWifiCorner();   // the icon exactly where the eyes have it, in the same colours
        PaintWifiBars();
        SetShown(cover_root_, true);
        if (status_dot_ != nullptr) {
            lv_obj_move_foreground(status_dot_);
        }
        if (mute_on_) {
            PlaceMuteIcon();
        }
    } else {
        SetShown(cover_root_, false);
    }
    ApplyEyeCover();   // the eyes and the status line step aside, and come back with the cover gone
}

// ------------------------------------------------------------------------------------------------------ ticker (the voice server's watchlist prices)
namespace {
constexpr int kTickerH = 20;                        // the strip's height at the bottom edge
constexpr int kTickerMaxChars = 460;
}  // namespace

void WalleDisplay::CreateTicker() {
    ticker_root_ = MakeBox(lv_layer_top(), 0, height_ - kTickerH, width_, kTickerH, 0x000000, 0);
    lv_obj_set_style_bg_opa(ticker_root_, LV_OPA_80, 0);   // the eyes or the clock stay faintly visible behind the strip
    lv_obj_remove_flag(ticker_root_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(ticker_root_, LV_OBJ_FLAG_SCROLLABLE);
    ticker_label_ = MakeLabel(ticker_root_, &walle_euro_font, 0xe6e8ee, "");   // Montserrat 14 + the euro sign
    lv_obj_set_width(ticker_label_, width_);
    lv_label_set_long_mode(ticker_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);   // one label, so the screen only redraws this strip while it moves
    lv_obj_align(ticker_label_, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_add_flag(ticker_root_, LV_OBJ_FLAG_HIDDEN);
}

void WalleDisplay::SetTicker(const std::string& text, int ttl_s) {
    ttl_s = std::clamp(ttl_s, 30, 3600);
    std::string clean = text.substr(0, kTickerMaxChars);
    {
        std::lock_guard<std::mutex> g(ticker_mutex_);
        if (clean != ticker_text_) {
            ticker_text_ = clean;
            ticker_dirty_ = true;
        }
    }
    ticker_until_us_ = esp_timer_get_time() + static_cast<int64_t>(ttl_s) * 1000000LL;
}

void WalleDisplay::ClearTicker() {
    ticker_until_us_ = 0;
    std::lock_guard<std::mutex> g(ticker_mutex_);
    ticker_text_.clear();
    ticker_dirty_ = true;
}

// LVGL timer (display lock held). The strip shows while there is a text that has not run out, the robot is in Standby again for a moment and nothing else owns the screen. While it is
// hidden the label holds no text, so its scroll animation does not run at all.
void WalleDisplay::UpdateTickerScreen() {
    if (ticker_root_ == nullptr || ticker_label_ == nullptr) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    std::string text;
    {
        std::lock_guard<std::mutex> g(ticker_mutex_);
        text = ticker_text_;
    }
    const bool idle = !conv_busy_.load() && now - conv_idle_us_.load() > kCoverIdleUs;
    const bool want = !text.empty() && now < ticker_until_us_.load() && idle && !blank_ && !cover_shown_.load() && !game_shown_.load() && !music_screen_shown_.load() &&
                      !qr_shown_.load();
    if (want) {
        if (!ticker_up_ || ticker_dirty_.exchange(false)) {
            lv_label_set_text(ticker_label_, text.c_str());   // a new text, or the strip coming back: the scroll starts from the left
            lv_obj_align(ticker_label_, LV_ALIGN_LEFT_MID, 0, 0);
        }
        if (!ticker_up_) {
            ticker_up_ = true;
            lv_obj_remove_flag(ticker_root_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(ticker_root_);
        }
    } else if (ticker_up_) {
        ticker_up_ = false;
        lv_label_set_text(ticker_label_, "");
        lv_obj_add_flag(ticker_root_, LV_OBJ_FLAG_HIDDEN);
    } else {
        ticker_dirty_ = false;   // hidden: the next time it comes up it takes the newest text anyway
    }
}

bool WalleDisplay::DeferClockForCover() {
    if (!HasCover()) {
        return false;
    }
    clock_pending_ = true;
    return true;
}

void WalleDisplay::ShowIdleClock(bool show) {
    if (!show) {
        HideQr();  // every wake-up leaves the idle screen through here, so it also ends a QR page
        clock_pending_ = false;   // a wake-up ends the wait for the cover (the board sets it again right after when a cover takes the clock's place)
    }
    if (clock_root_ == nullptr || show == clock_shown_) {
        return;
    }
    {
        DisplayLockGuard lock(this);
        if (show) {
            PlaceWifiCorner();   // exactly where the eyes have it (the clock's copy is put at the same screen place)
            PaintWifiBars();     // and in the same colours
            lv_obj_remove_flag(clock_root_, LV_OBJ_FLAG_HIDDEN);
            if (status_dot_ != nullptr) {
                lv_obj_move_foreground(status_dot_);
            }
        } else {
            lv_obj_add_flag(clock_root_, LV_OBJ_FLAG_HIDDEN);
        }
        clock_shown_ = show;
        UpdateWaveTimer();   // the weather face's wave runs only while the clock shows
        if (mute_on_) {
            PlaceMuteIcon();   // over the clock too, and back beside the Wi-Fi icon on the eyes
        }
    }
    clock_last_minute_ = -1;
    wclock_last_minute_ = -2;
    fclock_last_minute_ = -2;
    fclock_last_second_ = -2;
    cclock_last_minute_ = -2;
    if (show) {
        RefreshIdleClock();
    }
}

void WalleDisplay::RefreshIdleClock() {
    if (!clock_shown_) {
        return;
    }
    time_t now = time(nullptr);
    if (clock_face_ == 1 && wclock_root_ != nullptr) {
        RefreshWeatherClock(now);
        return;
    }
    if (clock_face_ == 2 && fclock_root_ != nullptr) {
        RefreshFlipClock(now);
        return;
    }
    if (clock_face_ == 3 && cclock_root_ != nullptr) {
        RefreshCityClock(now);
        return;
    }
    struct tm local;
    localtime_r(&now, &local);
    const bool synced = local.tm_year >= 2025 - 1900;
    const int minute_of_day = synced ? local.tm_hour * 60 + local.tm_min : -2;
    if (minute_of_day == clock_last_minute_) {
        return;
    }
    clock_last_minute_ = minute_of_day;

    DisplayLockGuard lock(this);
    if (synced) {
        SetDigit(0, local.tm_hour / 10);
        SetDigit(1, local.tm_hour % 10);
        SetDigit(2, local.tm_min / 10);
        SetDigit(3, local.tm_min % 10);
        char date[32];
        strftime(date, sizeof(date), "%a %d %b", &local);
        lv_label_set_text(clock_date_, date);
    } else {
        for (int d = 0; d < 4; ++d) {
            SetDigit(d, -1);
        }
        lv_label_set_text(clock_date_, "waiting for time");
    }
    if (weather_line_.empty()) {
        lv_obj_add_flag(clock_weather_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_label_set_text(clock_weather_, weather_line_.c_str());
        lv_obj_remove_flag(clock_weather_, LV_OBJ_FLAG_HIDDEN);
    }
}

void WalleDisplay::SetWeatherLine(const std::string& line) {
    weather_line_ = line;
    clock_last_minute_ = -1;  // redraw on the next refresh
    RefreshIdleClock();
}

void WalleDisplay::RemoveOverlayLater(lv_obj_t* obj, int delay_ms) {
    lv_timer_t* timer = lv_timer_create(DeleteObjTimer, delay_ms, obj);
    lv_timer_set_repeat_count(timer, -1);  // deleted by the callback itself
}

void WalleDisplay::ShowTestPattern(int duration_ms) {
    DisplayLockGuard lock(this);
    // See CreateClock(): theme->text_font() can go stale later and must not be cached in a
    // long-lived (or even short-lived, on lv_layer_top()) label outside the theme's own tracking.
    const lv_font_t* font = LV_FONT_DEFAULT;

    lv_obj_t* root = MakeBox(lv_layer_top(), 0, 0, width_, height_, 0x000000, 0);
    lv_obj_set_style_border_color(root, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_border_width(root, 1, 0);

    struct Corner {
        lv_align_t align;
        uint32_t color;
        const char* text;
        uint32_t text_color;
    } corners[] = {
        {LV_ALIGN_TOP_LEFT, 0xff0000, "RED", 0xffffff},
        {LV_ALIGN_TOP_RIGHT, 0x00ff00, "GREEN", 0x000000},
        {LV_ALIGN_BOTTOM_LEFT, 0x0000ff, "BLUE", 0xffffff},
        {LV_ALIGN_BOTTOM_RIGHT, 0xffffff, "WHITE", 0x000000},
    };
    for (const auto& corner : corners) {
        lv_obj_t* box = MakeBox(root, 0, 0, 72, 44, corner.color, 0);
        lv_obj_align(box, corner.align, 0, 0);
        lv_obj_t* label = MakeLabel(box, font, corner.text_color, corner.text);
        lv_obj_center(label);
    }
    lv_obj_t* up = MakeLabel(root, font, 0xffffff, "^ UP ^");
    lv_obj_align(up, LV_ALIGN_TOP_MID, 0, 56);
    lv_obj_t* info = MakeLabel(root, font, 0xffffff, "TOP-LEFT = RED");
    lv_obj_align(info, LV_ALIGN_CENTER, 0, 0);

    RemoveOverlayLater(root, duration_ms);
}

void WalleDisplay::FlashColors() {
    DisplayLockGuard lock(this);
    lv_obj_t* root = MakeBox(lv_layer_top(), 0, 0, width_, height_, 0xff0000, 0);
    lv_obj_set_user_data(root, reinterpret_cast<void*>(0));
    lv_timer_t* timer = lv_timer_create(
        [](lv_timer_t* t) {
            static constexpr uint32_t kSequence[] = {0x00ff00, 0x0000ff, 0xffffff};
            auto* obj = static_cast<lv_obj_t*>(lv_timer_get_user_data(t));
            auto step = reinterpret_cast<intptr_t>(lv_obj_get_user_data(obj));
            if (step >= 3) {
                lv_obj_delete(obj);
                lv_timer_delete(t);
                return;
            }
            lv_obj_set_style_bg_color(obj, lv_color_hex(kSequence[step]), 0);
            lv_obj_set_user_data(obj, reinterpret_cast<void*>(step + 1));
        },
        400, root);
    (void)timer;
}
