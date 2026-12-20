#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <esp_timer.h>

#include "lcd_display.h"
#include "walle_spectrum.h"
#include "walle_weather.h"

// Upstream's SPI LCD face display plus Wall-E extras. Everything visual that is not a
// plain emotion lives here: held emotions, the idle clock, the status dot, the blank
// nap screen, the orientation test pattern and the diagnostics color flash.
class WalleDisplay : public SpiLcdDisplay {
public:
    enum class Dot { kAmber, kGreen, kRed };

    WalleDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                 int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y,
                 bool swap_xy);

    // Upstream hooks
    void SetupUI() override;
    void UpdateStatusBar(bool update_all = false) override;  // also keeps the Wi-Fi bars up to date
    void SetEmotion(const char* emotion) override;  // automatic emotions (wait during a hold)
    // Jarvis's words only (the user's transcript is dropped). Each sentence clears itself a
    // few seconds after being shown, instead of sitting there scrolling indefinitely until the
    // next one arrives.
    void SetChatMessage(const char* role, const char* content) override;
    // Setting subtitle_style: 0 = the stock single line that scrolls from right to left, 1 = chat style: in the SAME one-line band (same bar, same height)
    // the words wrap and roll through it from top to bottom, one line at a time, as the sentences of the answer are spoken.
    void SetSubtitleStyle(int style);
    // A single take_photo/diagnostics capture shows the real picture, fit into the screen and
    // centred, for 3.5 s (upstream default: 5 s). look_around's
    // per-frame shots stay suppressed via SuppressNextPreview(), unaffected by this.
    void SetPreviewImage(std::unique_ptr<LvglImage> image) override;

    // Shows an emotion for hold_ms, then returns to the latest automatic emotion.
    void HoldEmotion(const std::string& emotion, int hold_ms);
    const std::string& auto_emotion() const { return auto_emotion_; }
    // A copy taken under the lock, for other tasks (the talking movements pick their style by it).
    std::string AutoEmotionCopy() {
        std::lock_guard<std::mutex> lock(emotion_mutex_);
        return auto_emotion_;
    }
    // True while music or radio is playing (the "tts start" mark); Jarvis stays still then.
    bool MusicPlaying() const { return music_visual_.load(); }

    // The next camera preview is dropped (the surprised face is the photo cue).
    void SuppressNextPreview(bool on = true) { suppress_preview_ = on; }

    // Screen redraws per second (counts LVGL render cycles that actually drew something), averaged
    // over the time since the previous call. Static screens read 0.
    int Fps();

    // Audit counters since boot (cumulative, /api/status): the time LVGL spent rendering and how many renders, the screen area (pixels) and number of
    // invalidations, and the time and number of calls of the music bars' update. Differences between two readings show where the screen's time goes.
    struct UiStats {
        uint64_t render_us;
        uint32_t renders;
        uint64_t inv_px;
        uint32_t invs;
        uint64_t bars_us;
        uint32_t bars_n;
    };
    UiStats Stats() const {
        return {render_us_.load(), render_n_.load(), inv_px_.load(), inv_n_.load(), bars_us_.load(), bars_n_.load()};
    }

    void SetBlank(bool blank);  // nap: panel off, backlight stays on (wired to 3V3)
    bool IsBlank() const { return blank_; }

    void SetStatusDot(Dot dot);
    // Small red crossed-out microphone at the top left, slowly blinking, while the microphone is muted; on the eyes and on the idle clock,
    // level with the status dot (on the eyes just right of the Wi-Fi icon).
    void SetMuteIcon(bool on);

    // The eyes look towards the user's face: the whole eye picture slides dx / dy pixels (right / down are positive, 0 / 0 = looking straight ahead), gliding there
    // in a third of a second. Safe from any task. Every other screen (the clock, a photo, the music picture) is unaffected; the offset applies to the eyes only.
    void SetGaze(int dx, int dy);
    // The eyes in one colour (0xrrggbb; the eye shapes are tinted flat, like the surprised face), or -1 for the eyes' own colours. Kept by the setting eye_color.
    void SetEyeColor(int32_t rgb);
    // True while the eyes are what the screen shows (not the clock, the QR page, the music picture, a photo or the nap screen).
    bool EyesVisible();

    // Idle clock: big HH:MM, date, optional weather line and the wake word hint.
    void ShowIdleClock(bool show);
    bool IsIdleClockShown() const { return clock_shown_; }
    void RefreshIdleClock();  // call about once per second while shown
    void SetWeatherLine(const std::string& line);
    // Setting clock_face: 0 = base (the big seven-segment clock), 1 = weather (a weather-station face: city, a rotating line with wind / min-max /
    // feels like / rain, big two-colour HH MM, weather picture, condition, seconds, date and weekday, temperature and humidity bars, a small wave),
    // 2 = flip (HH:MM on four flip cards, the weekday and the date, the seconds on two smaller flip cards),
    // 3 = city (two big flip cards HH and MM between a green city skyline with wind turbines, the date above them).
    void SetClockFace(int face);
    // The weather for that face, handed over about once a second while the clock shows; only what changed is redrawn.
    void SetClockWeather(const ClockWeather& weather);

    // QR page: a full-screen white page with a QR code, a title and the address under it, drawn over
    // everything (like the idle clock). Hidden by HideQr(), and automatically by ShowIdleClock(false),
    // which every wake-up goes through.
    struct QrPage {
        std::string title;
        std::string url;
    };
    void ShowQr(const QrPage& page, int index, int count);
    void HideQr();
    bool IsQrShown() const { return qr_shown_; }

    void ShowTestPattern(int duration_ms);
    void FlashColors();  // red, green, blue, white, 400 ms each

    // Level bars between the face and the subtitle: Wall-E's voice while speaking,
    // the microphone while listening, hidden otherwise. While speaking, visualizer_mode
    // (see below) can replace the plain bars with the 32-band spectrum instead.
    enum class Ribbon { kOff, kOutput, kInput };
    void SetLevelSources(std::function<int()> output_rms, std::function<int()> input_rms);
    void SetRibbon(Ribbon mode) { ribbon_mode_ = mode; }

    // Winamp-style spectrum in place of the ribbon while speaking (self.display.set_visualizer /
    // setting visualizer_mode). kOff leaves the plain RMS ribbon exactly as it was.
    void SetSpectrumSource(std::function<walle_spectrum::Frame()> source) {
        spectrum_source_ = std::move(source);
    }
    void SetVisualizerMode(walle_spectrum::Mode mode) { visualizer_mode_ = mode; }
    // While music or radio plays (the server marks its "tts start"), the classic Winamp bars show whatever visualizer_mode is: the setting only picks
    // the look for Jarvis's own voice.
    // The same mark also swaps the eyes for a headphones picture (setting music_icon: 0 = music icon 1, 1 = music icon 2) while the speaking audio is music.
    void SetMusicVisual(bool on) override {
        music_visual_ = on;
        if (music_hook_) {
            music_hook_(on);
        }
    }
    void SetMusicIcon(int icon) { music_icon_ = icon; }
    // Setting music_visualizer: off = no bars (and no spectrum analysis) while music plays; the music picture stays.
    void SetMusicBars(bool on) { music_bars_ = on; }
    bool MusicVisual() const { return music_visual_.load(); }
    // While the music screen shows, the status line at the top ("Speaking") stays blank.
    void SetStatus(const char* status) override;
    // While an alarm rings and the microphone listens for "stop", the top line keeps showing the timer's text instead of Connecting / Listening.
    void SetStatusQuiet(bool quiet) { status_quiet_ = quiet; }
    // Called when the music mark changes, so the board can switch the microphone's spectrum analysis on even if the speaking visualizer is off.
    void SetMusicHook(std::function<void(bool)> hook) { music_hook_ = std::move(hook); }

    // Tic-tac-toe screen: the voice server posts the whole board to the robot (POST /api/game, see walle_web.cc) after every move and the board is drawn over the eyes.
    // SetGame() only stores the new state (any task); the drawing happens in the display's own timer. on = false closes the screen; it also closes by itself after 20 minutes of silence.
    struct GameView {
        bool on = false;
        char board[10] = {'.', '.', '.', '.', '.', '.', '.', '.', '.', 0};   // 9 squares: 'X' (you), 'O' (Jarvis) or '.'
        int8_t last = -1;                                                   // the square played last (highlighted), -1 = none
        int8_t win[3] = {-1, -1, -1};                                       // the three squares of a winning line, -1 = none
        char kind = 't';                                                    // 't' your turn, 'w' you won, 'l' Jarvis won, 'd' draw
        char title[24] = {0};                                               // the headline ("YOUR TURN"), plain ASCII
        char names[3][12] = {{0}, {0}, {0}};                                // the three score labels: you, draws, Jarvis
        int score[3] = {0, 0, 0};
    };
    void SetGame(const GameView& view);

    // Cover wallpaper: the voice server's Spotify cover (POST /api/cover, see walle_web.cc), a full-screen picture under the Wi-Fi icon, the mute icon and the status dot, so only the
    // background changes. It stays through a wake-up (only a state line shows at the top; no clock, no nap, no QR page, no game, no music screen) and goes by itself when the voice server stops
    // renewing it (CoverKeep). The web task fills CoverStage() (240 x 240, RGB565, little endian = kCoverBytes) and calls CoverShow(), which copies it under the display lock.
    static constexpr size_t kCoverBytes = 240 * 240 * 2;
    uint8_t* CoverStage();     // the staging buffer (PSRAM, allocated on first use), nullptr when there is no memory
    bool CoverShow();          // the staging buffer holds a complete new picture: take it over and show it
    void CoverKeep();          // the same picture goes on for another while
    void CoverClear();         // the picture is over
    bool CoverUp() const { return cover_shown_.load(); }
    // Radar sweep over the cover (firmware 151): a green line turning clockwise around (cx, cy) with a fading trail, drawn by the robot over the picture, so the voice server's
    // live plane radar looks alive without sending pictures many times a second (it sends a new picture every few seconds for the plane positions). r = length of the line in
    // pixels, period_ms = one turn. Set with POST /api/cover?sweep=cx,cy,r,period_ms together with the picture; a picture without it, ?clear=1 and the end of the cover stop it.
    void CoverSweep(int cx, int cy, int r, int period_ms);
    bool CoverSweepOn() const { return sweep_spec_.load() != 0; }

    // Station cover (POST /api/radiocover, see walle_web.cc and setup/radiocover.py in the backend): while the RADIO plays and the setting music_icon is "station cover", the radio
    // station's logo fills the whole screen behind the music screen (the Wi-Fi icon, the status dot, the mute icon and the Winamp bars lie over it). It is its own slot: it never touches
    // the Spotify cover's rules, and it is only ever shown while the music screen is up. The picture lives in the same two buffers as the Spotify cover (no extra memory); whichever
    // source sent last owns them, and the Spotify cover is told "no" while the station cover is held. kStationIcon is the music_icon value of "station cover".
    static constexpr int kStationIcon = 4;
    bool RadioShow();                                   // the staging buffer (CoverStage) holds a complete station picture: take it over
    void RadioClear();                                  // the station picture is over
    bool RadioArt() const { return radio_valid_.load(); }   // a station picture is held (the status page's radio_art)
    bool RadioUp() const { return radio_shown_.load(); }
    bool MusicScreenUp() const { return music_screen_shown_.load(); }
    int MusicIcon() const { return music_icon_.load(); }
    // The song title line over the station cover (POST /api/radiotitle): the voice server sends "Artist - Title" (or the station name), it scrolls along the bottom of the picture.
    void SetRadioTitle(const std::string& text);   // empty = no line
    std::string RadioTitle();                      // what the line says now (the status page's radio_title; the sender compares it to know it arrived)

    // Ticker (POST /api/ticker, see walle_web.cc): one line of text that scrolls along the bottom of the idle screen (the prices of the watchlist in the voice server's panel).
    // Shown only while the robot is in Standby and nothing else owns the screen (a cover, the game, the music screen, a QR page, the blank screen); over the idle clock too.
    // The same text again only renews the time; the text goes by itself when nothing renews it for ttl_s seconds (the voice server renews it every 5 minutes).
    void SetTicker(const std::string& text, int ttl_s);
    void ClearTicker();
    bool HasCover() const { return cover_valid_.load() && esp_timer_get_time() < cover_until_us_.load(); }   // a picture is held and has not run out

    // The cover beats the idle clock: while a cover is held the clock does not come up (the board asks DeferClockForCover when its idle timer fires), a clock that is already up gives way
    // to a cover that arrives, and once the cover has been gone for 4 seconds (a song change is over by then) the clock that was held back comes up. The hook runs on the application
    // task (the board's lambda): true = show the clock, false = take it away (the cover takes over).
    void SetClockHook(std::function<void(bool)> hook) { clock_hook_ = std::move(hook); }
    bool DeferClockForCover();   // the idle clock is due: true = a cover is held, so it is kept back (it comes later), false = show it now
    void SetClockPending(bool pending) { clock_pending_ = pending; }
    // What keeps the cover off, as bits (the status page's "cover_dbg"): 1 a picture is held, 2 idle (not in a conversation), 4 screen blank, 8 clock up, 16 QR, 32 game, 64 music screen, 128 clock held back.
    uint32_t CoverDebug() const {
        const int64_t now = esp_timer_get_time();
        return (HasCover() ? 1u : 0u) | ((!conv_busy_.load() && now - conv_idle_us_.load() > 1500 * 1000LL) ? 2u : 0u) | (blank_ ? 4u : 0u) | (clock_shown_ ? 8u : 0u) |
               (qr_shown_.load() ? 16u : 0u) | (game_shown_.load() ? 32u : 0u) | (music_screen_shown_.load() ? 64u : 0u) | (clock_pending_.load() ? 128u : 0u);
    }

    static constexpr const char* kListeningEmotion = "relaxed";

private:
    void UpdateGameScreen();   // LVGL timer: shows, redraws and closes the game screen
    bool EnsureGameCanvas();
    void DrawGame(const GameView& view, const int8_t* fresh, int fresh_n, int age_ms, int pulse);
    void ApplyEyeCover();      // the eyes and the status line are hidden while the music screen or the game screen covers them
    static constexpr int kRibbonBars = 20;
    void CreateRibbon();
    void UpdateRibbon();  // LVGL timer, ~25 fps; also drives the spectrum bars when active
    void UpdateSpectrumBars();
    // The other speaking visualizers (scope, mouth, radial, vu, orb). kOff/kWinamp hide them all.
    void CreateVisuals();
    void UpdateMusicScreen(bool want);  // eyes out, headphones picture in (and back)
    bool EnsureMusicCanvas();
    void DrawMusicIcon(int icon, bool big);   // big = music bars off: the picture fills the screen above the text bar
    void UpdateVisual(walle_spectrum::Mode mode);
    bool EnsureCanvasBuffer();
    void DrawRadial();
    void DrawVu();
    void DrawOrb();
    void CreateClock();
    void SetDigit(int index, int value);
    void RemoveOverlayLater(lv_obj_t* obj, int delay_ms);
    // "surprised" gets a fresh random tint each time it's shown (the GIF's real alpha
    // transparency means recoloring only tints the eye shape, not the black background);
    // every other emotion clears the tint so its own baked color shows unmodified.
    void ApplyEmotionRecolor(const std::string& emotion);
    // Boot screen: boot.gif (made by tools/make_boot_gif.py, not in git, built into the app) plays full screen, on top of everything, from the end of
    // SetupUI - right after power-on - until Jarvis shows its first real face: at least kBootMinMs, at most kBootMaxMs, once per power-up.
    // Without a boot.gif in the build nothing changes.
    void ShowBootSplash();
    void HideBootSplash();
    static constexpr int kBootMinMs = 3800;    // one full pulse of the eye
    static constexpr int kBootMaxMs = 15000;   // never longer (no Wi-Fi: the setup screen must show)
    std::unique_ptr<LvglGif> boot_gif_;
    lv_obj_t* boot_img_ = nullptr;
    bool boot_done_ = false;
    int64_t boot_min_until_us_ = 0;
    esp_timer_handle_t boot_timer_ = nullptr;

    std::atomic<uint32_t> frame_count_{0};
    std::atomic<uint64_t> render_us_{0};
    std::atomic<uint32_t> render_n_{0};
    int64_t render_began_us_ = 0;   // LVGL task only
    std::atomic<uint64_t> inv_px_{0};
    std::atomic<uint32_t> inv_n_{0};
    std::atomic<uint64_t> bars_us_{0};
    std::atomic<uint32_t> bars_n_{0};
    // What the bars were last drawn with, so a bar that did not change costs the screen nothing (-1 = not drawn yet)
    int bar_h_[walle_spectrum::kBands];
    int peak_y_[walle_spectrum::kBands];
    uint32_t bar_color_[walle_spectrum::kBands];
    uint32_t bars_tick_ = 0;        // music: the bars move every second tick of the 40 ms timer (12.5 per second)
    std::mutex fps_mutex_;
    int64_t fps_last_us_ = 0;
    uint32_t fps_last_count_ = 0;
    int fps_value_ = 0;

    std::mutex emotion_mutex_;
    std::string auto_emotion_ = "neutral";
    int64_t hold_until_us_ = 0;
    esp_timer_handle_t hold_timer_ = nullptr;
    // WALL-E: clears the subtitle a few seconds after each sentence, rather than leaving it
    // scrolling on screen until the next one supersedes it (or forever, after the last one).
    int64_t subtitle_generation_ = 0;
    std::atomic<int> subtitle_style_{0};
    std::string chat_text_;                // the sentences of the answer shown so far (chat style)
    int64_t chat_last_us_ = 0;
    int32_t subtitle_bar_h_ = 0;           // the stock single-line bar, remembered the first time the style is applied
    lv_opa_t subtitle_bar_opa_ = LV_OPA_COVER;
    lv_dir_t subtitle_scroll_dir_ = LV_DIR_ALL;
    void ApplySubtitleStyle();             // re-dresses the bottom bar and label for the current style (needs the UI)
    void ShowChatSentence(const char* sentence);
    void StopSubtitlePages();
    static void SubtitlePageTick(lv_timer_t* timer);
    std::vector<std::string> subtitle_pages_;   // the lines of the current sentence (chat style = subtitles)
    size_t subtitle_page_ = 0;
    lv_timer_t* subtitle_timer_ = nullptr;
    int64_t subtitle_total_ms_ = 0;
    void ClearSubtitle();
    esp_timer_handle_t subtitle_clear_timer_ = nullptr;
    std::atomic<bool> suppress_preview_{false};
    bool blank_ = false;

    lv_obj_t* status_dot_ = nullptr;
    lv_obj_t* mute_icon_ = nullptr;
    lv_obj_t* clock_wifi_ = nullptr;
    // The Wi-Fi icon: five bars like a phone's, drawn from boxes (no font, no background), on the eyes' top bar and again on the clock.
    static constexpr int kWifiBars = 5;
    lv_obj_t* wifi_bars_[kWifiBars] = {};
    lv_obj_t* clock_wifi_bars_[kWifiBars] = {};
    // The cover wallpaper (see CoverShow): a full-screen box on the top layer with the picture and a copy of the Wi-Fi icon, under the mute icon and the status dot.
    void CreateCover();
    void UpdateCoverScreen();   // LVGL timer: shows and hides the cover
    void UpdateSweep();         // LVGL timer: turns the radar sweep while the cover is up (see CoverSweep), redrawing only the area the sweep covered and covers now
    static void SweepDrawCb(lv_event_t* e);   // draws the sweep on its transparent layer (LV_EVENT_DRAW_MAIN)
    void CreateRadioArt();      // created before the ribbon and the bars, so they lie over the station picture
    void UpdateRadioArt();      // LVGL timer: shows and hides the station cover, drops it when the music screen has been gone for a while
    bool EnsureCoverBuf();      // the screen's copy of the picture (allocated on first use), shared by the Spotify cover and the station cover
    lv_obj_t* radio_root_ = nullptr;
    lv_obj_t* radio_img_ = nullptr;
    lv_obj_t* radio_wifi_ = nullptr;
    lv_obj_t* radio_bar_ = nullptr;     // the dark strip behind the title
    lv_obj_t* radio_title_ = nullptr;
    std::mutex radio_title_mutex_;      // guards the two members below only
    std::string radio_title_text_;
    std::atomic<bool> radio_title_dirty_{false};
    lv_obj_t* radio_wifi_bars_[kWifiBars] = {};
    std::atomic<bool> radio_valid_{false};
    std::atomic<bool> radio_shown_{false};
    int64_t radio_music_off_us_ = 0;   // (LVGL timer only) since when the music screen is gone while a station picture is held
    void CreateTicker();
    void UpdateTickerScreen();  // LVGL timer: shows and hides the ticker, puts a new text in
    lv_obj_t* ticker_root_ = nullptr;
    lv_obj_t* ticker_label_ = nullptr;
    std::mutex ticker_mutex_;                      // guards ticker_text_ only
    std::string ticker_text_;                      // the newest text (set by the web task)
    std::atomic<bool> ticker_dirty_{false};        // ticker_text_ has a text the label does not have yet
    std::atomic<int64_t> ticker_until_us_{0};      // the text runs out at this time
    bool ticker_up_ = false;                       // (LVGL timer only) the strip is on screen
    lv_obj_t* cover_root_ = nullptr;
    lv_obj_t* cover_img_ = nullptr;
    lv_obj_t* cover_wifi_ = nullptr;
    lv_obj_t* cover_status_ = nullptr;   // the listening / thinking / speaking state at the top of the cover (hidden in Standby)
    std::mutex cover_status_mutex_;      // guards only the two members below; nothing else is done while it is held
    std::string cover_status_text_;
    std::atomic<bool> cover_status_dirty_{false};
    lv_obj_t* cover_wifi_bars_[kWifiBars] = {};
    uint8_t* cover_stage_ = nullptr;   // filled by the web task
    uint8_t* cover_buf_ = nullptr;     // what the screen draws from (copied under the display lock)
    lv_image_dsc_t cover_dsc_ = {};
    std::atomic<bool> cover_valid_{false};
    std::atomic<bool> cover_shown_{false};
    std::atomic<int64_t> cover_until_us_{0};
    lv_obj_t* sweep_obj_ = nullptr;           // the sweep's transparent full-screen layer in the cover, over the picture and under the Wi-Fi icon and the state line
    std::atomic<uint64_t> sweep_spec_{0};     // set by the web task: cx | cy << 16 | r << 32 | period_ms << 48; 0 = no sweep
    int sweep_cx_ = 0, sweep_cy_ = 0, sweep_r_ = 0, sweep_period_ms_ = 0;   // (LVGL timer only) the sweep being drawn
    int sweep_deg10_ = -1;                    // (LVGL timer only) the leading line's angle in tenths of a degree (0 = up, clockwise); -1 = not drawn
    lv_area_t sweep_area_ = {};               // (LVGL timer only) the area the sweep covered when it was drawn last
    std::atomic<bool> conv_busy_{false};        // the robot is listening, thinking or speaking (any status but Standby)
    std::atomic<int64_t> conv_idle_us_{0};      // since when it is in Standby again
    std::function<void(bool)> clock_hook_;
    std::atomic<bool> clock_pending_{false};    // the idle clock is due but a cover holds it back
    bool cover_held_prev_ = false;              // (LVGL timer only) a cover was held at the last look
    int64_t cover_gone_us_ = 0;                 // since when no cover is held
    bool clock_hook_sent_ = false;              // (LVGL timer only) the clock was asked to go (cover arrived) and has not gone yet
    int wifi_level_ = 0;         // bars lit: 0 (no link) .. kWifiBars
    int wifi_rssi_avg_ = 0;       // smoothed signal strength in dBm, 0 = none yet
    int64_t wifi_read_us_ = 0;
    int wifi_dx_ = 0;             // how far the icon is drawn from where the top bar's layout puts it (up and left, to sit in the corner)
    int wifi_dy_ = 0;
    void CreateWifiBars(lv_obj_t* holder, lv_obj_t** bars);
    void PlaceWifiCorner();       // works out wifi_dx_ / wifi_dy_ from where the layout put the eyes' icon, and moves it (display lock held)
    void PaintWifiBars();         // colours the bars for wifi_level_ (display lock held)
    void UpdateWifiBars();        // reads the signal (at most every 4 s) and repaints on a change
    bool mute_on_ = false;
    // The gaze glide: the eye picture's offset runs from (from_x, from_y) to (to_x, to_y) while the animation value goes 0..256 (display lock held).
    int gaze_x_ = 0, gaze_y_ = 0;
    int gaze_from_x_ = 0, gaze_from_y_ = 0;
    int gaze_to_x_ = 0, gaze_to_y_ = 0;
    static void GazeStep(void* var, int32_t value);
    std::atomic<int32_t> eye_color_{-1};
    void CreateMuteIcon();
    void PlaceMuteIcon();  // left edge on the clock, right of the Wi-Fi icon on the eyes; on top of the layer
    lv_obj_t* ribbon_ = nullptr;
    lv_obj_t* ribbon_bars_[kRibbonBars] = {};
    int ribbon_history_[kRibbonBars] = {};
    std::atomic<Ribbon> ribbon_mode_{Ribbon::kOff};
    bool ribbon_visible_ = false;
    std::function<int()> output_rms_;
    std::function<int()> input_rms_;

    std::atomic<walle_spectrum::Mode> visualizer_mode_{walle_spectrum::Mode::kOff};
    std::atomic<bool> music_visual_{false};
    std::atomic<bool> music_bars_{true};
    std::atomic<int> music_icon_{0};
    std::function<void(bool)> music_hook_;
    lv_obj_t* music_bg_ = nullptr;
    lv_obj_t* music_canvas_ = nullptr;
    uint8_t* music_buf_ = nullptr;  // PSRAM, allocated the first time music plays
    int music_icon_drawn_ = -1;
    bool music_big_drawn_ = false;
    std::atomic<bool> music_screen_shown_{false};
    std::atomic<bool> status_quiet_{false};   // SetStatus is ignored (an alarm rings and listens for "stop")
    bool eyes_covered_ = false;            // the music screen or the game screen covers the eyes (ApplyEyeCover)
    bool eyes_hidden_by_cover_ = false;
    bool status_hidden_by_cover_ = false;
    // game screen (tic-tac-toe)
    std::mutex game_mutex_;                // protects game_, game_gen_ and game_seen_us_ (SetGame runs in the web server's task)
    GameView game_;
    uint32_t game_gen_ = 0;
    int64_t game_seen_us_ = 0;
    lv_obj_t* game_bg_ = nullptr;
    lv_obj_t* game_canvas_ = nullptr;
    uint8_t* game_buf_ = nullptr;          // PSRAM, allocated the first time a game is shown
    std::atomic<bool> game_shown_{false};
    GameView game_drawn_;                  // the state on the screen now (LVGL task only from here down)
    uint32_t game_drawn_gen_ = 0;
    char game_prev_board_[10] = {0};
    int8_t game_fresh_[4] = {-1, -1, -1, -1};   // squares that got a mark with the last update, drawn one after the other
    int game_fresh_n_ = 0;
    int64_t game_anim_us_ = 0;
    int game_drawn_frame_ = -1;
    walle_spectrum::Mode EffectiveVisualMode() const {
        return music_visual_.load() ? walle_spectrum::Mode::kWinamp : visualizer_mode_.load();
    }
    std::function<walle_spectrum::Frame()> spectrum_source_;
    lv_obj_t* spectrum_root_ = nullptr;
    lv_obj_t* spectrum_bars_[walle_spectrum::kBands] = {};
    lv_obj_t* spectrum_peaks_[walle_spectrum::kBands] = {};
    bool spectrum_visible_ = false;
    // The Winamp bars are painted by ONE object in its draw event (64 small objects with a height, a position and a colour each took about 33 ms of
    // property changes per frame and about 1,100 redraw requests a second, in LVGL's slow memory). The rainbow strip still uses the objects above.
    lv_obj_t* spectrum_draw_ = nullptr;
    bool spectrum_draw_visible_ = false;
    walle_spectrum::Frame draw_frame_{};
    bool draw_frame_valid_ = false;
    void DrawSpectrum(lv_layer_t* layer);
    int spectrum_height_ = 26;  // becomes 50 on first use (winamp and rainbow; grows upward, same baseline)

    lv_obj_t* scope_line_ = nullptr;
    lv_point_precise_t scope_points_[walle_spectrum::kWavePoints] = {};
    lv_obj_t* mouth_root_ = nullptr;
    lv_obj_t* mouth_teeth_[4] = {};
    lv_obj_t* viz_canvas_ = nullptr;  // radial / vu / orb, square, over the eyes
    uint8_t* viz_canvas_buf_ = nullptr;  // PSRAM, allocated the first time it's needed
    float viz_bands_[walle_spectrum::kBands] = {};
    float viz_level_ = 0.0f;  // 0..1, smoothed speaker level
    float vu_needle_ = 0.0f;

    lv_obj_t* clock_root_ = nullptr;
    lv_obj_t* clock_date_ = nullptr;
    lv_obj_t* clock_weather_ = nullptr;
    lv_obj_t* clock_segments_[4][7] = {};
    lv_obj_t* clock_colon_[2] = {};
    bool clock_shown_ = false;
    int clock_last_minute_ = -1;
    std::string weather_line_;

    // The weather clock face (clock_face = weather): a full-screen box inside clock_root_, over the base face, under the Wi-Fi copy.
    void CreateWeatherClock();
    void RefreshWeatherClock(time_t now);      // every call: the seconds and the rotating line; the rest when it changed
    void PaintClockWeather();                   // the weather parts from wclock_weather_
    void DrawWeatherIcon(int kind, bool day);   // the weather picture, built from plain shapes (kind: see the .cc)
    void UpdateWaveTimer();                     // runs the wave only while the weather face shows
    static void WaveStep(lv_timer_t* timer);
    int clock_face_ = 0;
    lv_obj_t* wclock_root_ = nullptr;
    lv_obj_t* wclock_city_ = nullptr;
    lv_obj_t* wclock_info_ = nullptr;
    lv_obj_t* wclock_segments_[4][7] = {};
    lv_obj_t* wclock_icon_ = nullptr;
    lv_obj_t* wclock_cond_box_ = nullptr;
    lv_obj_t* wclock_cond_ = nullptr;
    lv_obj_t* wclock_sec_ = nullptr;
    lv_obj_t* wclock_date_ = nullptr;
    lv_obj_t* wclock_wday_ = nullptr;
    lv_obj_t* wclock_temp_fill_ = nullptr;
    lv_obj_t* wclock_temp_text_ = nullptr;
    lv_obj_t* wclock_hum_fill_ = nullptr;
    lv_obj_t* wclock_hum_text_ = nullptr;
    lv_obj_t* wclock_wave_[10] = {};
    lv_timer_t* wclock_wave_timer_ = nullptr;
    int wclock_wave_phase_ = 0;
    ClockWeather wclock_weather_;
    std::string wclock_sig_;          // what the weather parts were last drawn from
    int wclock_icon_kind_ = -2;
    bool wclock_icon_day_ = true;
    int wclock_last_minute_ = -2;
    int wclock_info_index_ = -1;

    // The flip clock face (clock_face = flip), built the same way.
    void CreateFlipClock();
    void RefreshFlipClock(time_t now);
    lv_obj_t* fclock_root_ = nullptr;
    lv_obj_t* fclock_segments_[6][7] = {};   // H H M M, then the two seconds digits
    lv_obj_t* fclock_wday_ = nullptr;
    lv_obj_t* fclock_date_ = nullptr;
    int fclock_last_minute_ = -2;
    int fclock_last_second_ = -2;

    // The city clock face (clock_face = city).
    void CreateCityClock();
    void RefreshCityClock(time_t now);
    lv_obj_t* cclock_root_ = nullptr;
    lv_obj_t* cclock_segments_[4][7] = {};
    lv_obj_t* cclock_date_ = nullptr;
    int cclock_last_minute_ = -2;

    void CreateQr();  // lazily, the first time a QR page is shown (the code canvas needs memory)
    bool DrawQr(const std::string& text);  // false if the text is too long for a version-10 code
    uint8_t* qr_buf_ = nullptr;            // PSRAM canvas buffer for the code
    lv_obj_t* qr_root_ = nullptr;
    lv_obj_t* qr_title_ = nullptr;
    lv_obj_t* qr_code_ = nullptr;
    lv_obj_t* qr_url_ = nullptr;
    std::atomic<bool> qr_shown_{false};
};
