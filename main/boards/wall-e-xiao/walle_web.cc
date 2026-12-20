// videodev2.h must come before esp_video.h (via walle_camera.h): see walle_camera.cc for why.
#include "linux/videodev2.h"

#include "walle_web.h"
#include "walle_net.h"
#include "freeze_guard.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

#include <cJSON.h>
#include <esp_core_dump.h>
#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <driver/usb_serial_jtag.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <lwip/sockets.h>
#include <esp_pm.h>
#include <esp_wifi.h>
#include <esp_system.h>
#include <freertos/task.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"
#include "config.h"
#include "system_info.h"
#include "wall_e_board.h"
#include "walle_camera.h"
#include "walle_health.h"
#include "walle_revision.h"
#include "walle_server.h"
#include "walle_settings.h"
#include "walle_track.h"
#include "wifi_manager.h"

#define TAG "WalleWeb"

// Embedded by CMakeLists.txt (boards/<dir>/web/*.html), same EMBED_FILES mechanism as sounds.
extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

namespace walle_web {

namespace {

httpd_handle_t s_server = nullptr;
std::string s_url;

const char* KindName(WalleSettings::Kind kind) {
    switch (kind) {
        case WalleSettings::Kind::kInt: return "int";
        case WalleSettings::Kind::kBool: return "bool";
        case WalleSettings::Kind::kHundredths: return "hundredths";
        case WalleSettings::Kind::kTimeOfDay: return "time";
        case WalleSettings::Kind::kLogLevel: return "enum";
        case WalleSettings::Kind::kVisualizerMode: return "enum";
        case WalleSettings::Kind::kMusicIcon: return "enum";
        case WalleSettings::Kind::kSubtitleStyle: return "enum";
        case WalleSettings::Kind::kClockFace: return "enum";
        case WalleSettings::Kind::kClaudeLayout: return "enum";
        case WalleSettings::Kind::kText: return "text";
    }
    return "int";
}

// A UI step hint per key: small enough to reach every value, big enough to be usable on a
// touch slider. Purely cosmetic; the server still validates whatever value arrives.
int StepFor(const std::string& key, WalleSettings::Kind kind) {
    if (kind == WalleSettings::Kind::kHundredths) return 1;  // page sends fractions of 0.01
    if (key == "turn_ms_per_90" || key == "soft_start_ms") return 10;
    return 1;
}

cJSON* SettingToJson(const WalleSettings::Def& def) {
    auto& settings = WalleSettings::GetInstance();
    cJSON* item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "key", def.key);
    cJSON_AddStringToObject(item, "kind", KindName(def.kind));
    cJSON_AddStringToObject(item, "help", def.help);

    switch (def.kind) {
        case WalleSettings::Kind::kInt:
            cJSON_AddNumberToObject(item, "min", def.min);
            cJSON_AddNumberToObject(item, "max", def.max);
            cJSON_AddNumberToObject(item, "step", StepFor(def.key, def.kind));
            cJSON_AddNumberToObject(item, "value", settings.GetInt(def.key));
            break;
        case WalleSettings::Kind::kHundredths:
            cJSON_AddNumberToObject(item, "min", def.min / 100.0);
            cJSON_AddNumberToObject(item, "max", def.max / 100.0);
            cJSON_AddNumberToObject(item, "step", 0.01);
            cJSON_AddNumberToObject(item, "value", settings.GetHundredths(def.key));
            break;
        case WalleSettings::Kind::kBool:
            cJSON_AddBoolToObject(item, "value", settings.GetBool(def.key));
            break;
        case WalleSettings::Kind::kTimeOfDay: {
            const int minutes = settings.GetInt(def.key);
            if (minutes < 0) {
                cJSON_AddNullToObject(item, "value");
            } else {
                char buf[16];  // minutes is stored as an int; oversize so -Wformat-truncation is happy
                snprintf(buf, sizeof(buf), "%02d:%02d", minutes / 60, minutes % 60);
                cJSON_AddStringToObject(item, "value", buf);
            }
            break;
        }
        case WalleSettings::Kind::kLogLevel: {
            cJSON_AddStringToObject(item, "value", settings.FormatCurrent(def).c_str());
            cJSON* options = cJSON_AddArrayToObject(item, "options");
            for (const char* level : {"error", "warn", "info", "debug"}) {
                cJSON_AddItemToArray(options, cJSON_CreateString(level));
            }
            break;
        }
        case WalleSettings::Kind::kVisualizerMode: {
            cJSON_AddStringToObject(item, "value", settings.FormatCurrent(def).c_str());
            cJSON* options = cJSON_AddArrayToObject(item, "options");
            for (const char* mode : walle_spectrum::kModeNames) {
                cJSON_AddItemToArray(options, cJSON_CreateString(mode));
            }
            break;
        }
        case WalleSettings::Kind::kMusicIcon: {
            cJSON_AddStringToObject(item, "value", settings.FormatCurrent(def).c_str());
            cJSON* options = cJSON_AddArrayToObject(item, "options");
            for (const char* icon : {"music icon 1", "music icon 2", "music icon 3", "music icon 4", "station cover"}) {
                cJSON_AddItemToArray(options, cJSON_CreateString(icon));
            }
            break;
        }
        case WalleSettings::Kind::kSubtitleStyle: {
            cJSON_AddStringToObject(item, "value", settings.FormatCurrent(def).c_str());
            cJSON* options = cJSON_AddArrayToObject(item, "options");
            for (const char* style : {"line", "chat"}) {
                cJSON_AddItemToArray(options, cJSON_CreateString(style));
            }
            break;
        }
        case WalleSettings::Kind::kClockFace: {
            cJSON_AddStringToObject(item, "value", settings.FormatCurrent(def).c_str());
            cJSON* options = cJSON_AddArrayToObject(item, "options");
            for (const char* face : {"base", "weather", "flip", "city"}) {
                cJSON_AddItemToArray(options, cJSON_CreateString(face));
            }
            break;
        }
        case WalleSettings::Kind::kClaudeLayout: {
            cJSON_AddStringToObject(item, "value", settings.FormatCurrent(def).c_str());
            cJSON* options = cJSON_AddArrayToObject(item, "options");
            for (const char* layout : {"cards", "gauge", "meter", "panel", "tokens"}) {
                cJSON_AddItemToArray(options, cJSON_CreateString(layout));
            }
            break;
        }
        case WalleSettings::Kind::kText:
            cJSON_AddNumberToObject(item, "max_length", def.max);
            cJSON_AddStringToObject(item, "value", settings.GetText(def.key).c_str());
            break;
    }
    return item;
}

esp_err_t SendJson(httpd_req_t* req, cJSON* root) {
    char* text = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, text ? text : "{}");
    cJSON_free(text);
    cJSON_Delete(root);
    return err;
}

esp_err_t IndexHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, index_html_start,
                           static_cast<ssize_t>(index_html_end - index_html_start));
}

esp_err_t GetSettingsHandler(httpd_req_t* req) {
    cJSON* array = cJSON_CreateArray();
    for (const auto& def : WalleSettings::GetInstance().Defs()) {
        cJSON_AddItemToArray(array, SettingToJson(def));
    }
    return SendJson(req, array);
}

// CPU load in percent over the time since the previous call (the page polls every second): 100
// minus the share of run time spent in the two idle tasks (FreeRTOS run-time stats are on).
int CpuLoadPercent() {
    static std::mutex mutex;
    static uint32_t last_idle = 0, last_total = 0;
    static int last_value = 0;
    std::lock_guard<std::mutex> lock(mutex);
    const UBaseType_t capacity = uxTaskGetNumberOfTasks() + 4;
    auto* tasks = static_cast<TaskStatus_t*>(
        heap_caps_malloc(capacity * sizeof(TaskStatus_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (tasks == nullptr) {
        return last_value;
    }
    uint32_t total = 0;
    const UBaseType_t count = uxTaskGetSystemState(tasks, capacity, &total);
    uint32_t idle = 0;
    for (UBaseType_t i = 0; i < count; ++i) {
        if (strncmp(tasks[i].pcTaskName, "IDLE", 4) == 0) {
            idle += tasks[i].ulRunTimeCounter;
        }
    }
    heap_caps_free(tasks);
    const uint32_t d_total = total - last_total;  // unsigned wrap-around is fine
    const uint32_t d_idle = idle - last_idle;
    if (d_total >= 200000) {  // at least ~0.2 s of run time, else keep the last reading
        const double cores = CONFIG_FREERTOS_NUMBER_OF_CORES;
        const double load = 100.0 - 100.0 * d_idle / (d_total * cores);
        last_value = static_cast<int>(std::clamp(load, 0.0, 100.0) + 0.5);
        last_total = total;
        last_idle = idle;
    }
    return last_value;
}

// Short, stable names (they are matched by the backend panel and the phone app).
static const char* ResetReasonName(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_POWERON: return "power on";
        case ESP_RST_SW: return "software restart";
        case ESP_RST_PANIC: return "crash";
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT: return "watchdog";
        case ESP_RST_DEEPSLEEP: return "woke from deep sleep";
        case ESP_RST_BROWNOUT: return "brownout (power dip)";
        case ESP_RST_USB: return "USB reset";
        case ESP_RST_EXT: return "reset button";
        default: return "other";
    }
}

// The last crash, read from the core dump in flash (revision 147 and newer), so a crash on battery can be read over Wi-Fi without the USB cable.
// The dump stays until the next crash overwrites it: crash_elf tells which build it came from (the first 16 characters of the app ELF SHA-256,
// as esptool image-info shows them); decode crash_bt with addr2line and that build's xiaozhi.elf. Read once, by a short-lived task of its own
// (Start() runs on the Wi-Fi event task and the status on the web server's 4 KB task: neither has stack to spare for the flash read).
struct CrashSummary {
    std::atomic<bool> done{false};   // the status shows the fields only once the reading task has finished
    bool read = false;
    std::string dump = "not read", task, reason, pc, bt, vaddr, elf;
    int cause = -1;
    bool old = false;    // the dump came from another firmware build (an older crash, already looked at): not this build's
    bool fresh = false;  // this boot was caused by a crash (panic or watchdog), so the dump is from just before it
};
static CrashSummary s_crash;

static void ReadCrashSummary() {
    auto& c = s_crash;
    if (!c.read) {
        c.read = true;
        auto* s = static_cast<esp_core_dump_summary_t*>(heap_caps_calloc(1, sizeof(esp_core_dump_summary_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        const esp_err_t check = esp_core_dump_image_check();
        if (check == ESP_ERR_NOT_FOUND || check == ESP_ERR_INVALID_SIZE) {
            c.dump = "none";
        } else if (check != ESP_OK) {
            c.dump = std::string("unreadable: ") + esp_err_to_name(check);
        } else if (s == nullptr) {
            c.dump = "unreadable: no memory";
        } else if (esp_err_t err = esp_core_dump_get_summary(s); err != ESP_OK) {
            c.dump = std::string("unreadable: ") + esp_err_to_name(err);
        } else {
            c.dump = "ok";
            c.task = std::string(s->exc_task, strnlen(s->exc_task, sizeof(s->exc_task)));
            char buf[160] = {};
            if (esp_core_dump_get_panic_reason(buf, sizeof(buf)) == ESP_OK) {
                c.reason = buf;
            }
            char hex[16];
            snprintf(hex, sizeof(hex), "0x%08lx", (unsigned long)s->exc_pc);
            c.pc = hex;
            const uint32_t depth = std::min<uint32_t>(s->exc_bt_info.depth, 16);
            for (uint32_t i = 0; i < depth; ++i) {
                snprintf(hex, sizeof(hex), "%s0x%08lx", i ? "," : "", (unsigned long)s->exc_bt_info.bt[i]);
                c.bt += hex;
            }
            if (s->exc_bt_info.corrupted) {
                c.bt += " (corrupted)";
            }
            c.cause = (int)s->ex_info.exc_cause;
            snprintf(hex, sizeof(hex), "0x%08lx", (unsigned long)s->ex_info.exc_vaddr);
            c.vaddr = hex;
            c.elf = std::string(reinterpret_cast<const char*>(s->app_elf_sha256), strnlen(reinterpret_cast<const char*>(s->app_elf_sha256), sizeof(s->app_elf_sha256)));
            char me[APP_ELF_SHA256_SZ] = {};
            esp_app_get_elf_sha256(me, sizeof(me));
            c.old = !c.elf.empty() && strncmp(me, c.elf.c_str(), c.elf.size()) != 0;
            const esp_reset_reason_t why = esp_reset_reason();
            c.fresh = why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT || why == ESP_RST_WDT;
            ESP_LOGW("WalleWeb", "Last crash%s: task %s, %s, pc %s, backtrace %s, build %s", c.old ? " (older build)" : "", c.task.c_str(), c.reason.c_str(), c.pc.c_str(), c.bt.c_str(), c.elf.c_str());
        }
        heap_caps_free(s);
    }
    c.done = true;
}

static void AddCrashSummary(cJSON* root) {
    const auto& c = s_crash;
    if (!c.done) {
        cJSON_AddStringToObject(root, "crash_dump", "not read yet");
        return;
    }
    cJSON_AddStringToObject(root, "crash_dump", c.dump.c_str());   // none, ok, or why it could not be read
    if (c.dump == "ok") {
        cJSON_AddStringToObject(root, "crash_task", c.task.c_str());
        cJSON_AddStringToObject(root, "crash_reason", c.reason.c_str());
        cJSON_AddStringToObject(root, "crash_pc", c.pc.c_str());
        cJSON_AddStringToObject(root, "crash_bt", c.bt.c_str());
        cJSON_AddNumberToObject(root, "crash_cause", c.cause);   // Xtensa EXCCAUSE (e.g. 28 = load from a bad address, 29 = store to a bad address)
        cJSON_AddStringToObject(root, "crash_vaddr", c.vaddr.c_str());
        cJSON_AddStringToObject(root, "crash_elf", c.elf.c_str());
        cJSON_AddBoolToObject(root, "crash_old", c.old);       // true = from another firmware build than the one running now
        cJSON_AddBoolToObject(root, "crash_fresh", c.fresh);   // true = this boot came right after that crash
    }
}

esp_err_t GetStatusHandler(httpd_req_t* req) {
    auto& board = WallEBoard::Get();
    auto& wifi = WifiManager::GetInstance();
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "board", SystemInfo::GetUserAgent().c_str());
    cJSON_AddNumberToObject(root, "revision", WALLE_REVISION);
    cJSON_AddStringToObject(root, "board_name", "ESP32 S3 Sense");
    auto* camera = board.walle_camera();
    cJSON_AddBoolToObject(root, "camera_detected", camera != nullptr && camera->Detected());
    cJSON_AddStringToObject(root, "camera_sensor", camera != nullptr ? camera->SensorName().c_str() : "");
    cJSON_AddStringToObject(root, "camera_af", camera != nullptr ? camera->AutofocusState() : "none");   // none (not an OV5640), off, loading, on, failed
    // Camera stream audit: "on" or "off" (stopped while idle), how often it was started and stopped, and how long it has run in total.
    cJSON_AddStringToObject(root, "camera_stream", camera != nullptr ? camera->StreamState() : "none");
    cJSON_AddNumberToObject(root, "camera_stream_starts", camera != nullptr ? camera->StreamStarts() : 0);
    cJSON_AddNumberToObject(root, "camera_stream_stops", camera != nullptr ? camera->StreamStops() : 0);
    cJSON_AddNumberToObject(root, "camera_stream_on_s", camera != nullptr ? camera->StreamOnSeconds() : 0);
    // Camera work since boot (cumulative; the live stats window turns the differences into "per second"): frames taken out of the camera's queue
    // (pictures for the vision model count here too), pictures that became a JPEG (web, app, looks; not the vision photos), pictures that failed,
    // and the follow/face looks that the server answered, with the ones that had a face in them. Revision 108 and newer.
    cJSON_AddNumberToObject(root, "camera_frames", camera != nullptr ? camera->FramesTaken() : 0);
    cJSON_AddNumberToObject(root, "camera_jpegs", camera != nullptr ? camera->JpegsMade() : 0);
    cJSON_AddNumberToObject(root, "camera_jpeg_failed", camera != nullptr ? camera->JpegsFailed() : 0);
    cJSON_AddNumberToObject(root, "follow_looks", walle_track::Looks());
    cJSON_AddNumberToObject(root, "follow_looks_found", walle_track::LooksFound());
    cJSON_AddStringToObject(root, "ssid", wifi.GetSsid().c_str());
    cJSON_AddStringToObject(root, "ip", wifi.GetIpAddress().c_str());
    cJSON_AddStringToObject(root, "mac", SystemInfo::GetMacAddress().c_str());
    cJSON_AddNumberToObject(root, "rssi", wifi.GetRssi());
    {   // how the Wi-Fi radio really runs (revision 122 and newer): "none" = full power (a conversation, music, notifications, updates or the remote control), "min" or "max" = it sleeps between beacons (idle)
        wifi_ps_type_t ps = WIFI_PS_NONE;
        if (esp_wifi_get_ps(&ps) == ESP_OK) {
            cJSON_AddStringToObject(root, "wifi_ps", ps == WIFI_PS_NONE ? "none" : (ps == WIFI_PS_MIN_MODEM ? "min" : "max"));
        }
        cJSON_AddBoolToObject(root, "radio_forced", board.RadioForced());   // true while the remote control holds the radio awake
    }
    cJSON_AddNumberToObject(root, "uptime_s", esp_timer_get_time() / 1000000);
    cJSON_AddStringToObject(root, "reset_reason", ResetReasonName(esp_reset_reason()));  // why this run started (the backend's robot-health card shows it)
    // Freeze reports of the main task (firmware 145 and newer, see freeze_guard.h): count since first use, the last report in plain words and its backtrace (addresses for addr2line).
    cJSON_AddNumberToObject(root, "freeze_count", freeze_guard::FreezeCount());
    cJSON_AddStringToObject(root, "last_freeze", freeze_guard::LastReport().c_str());
    cJSON_AddStringToObject(root, "last_freeze_bt", freeze_guard::LastBacktrace().c_str());
    AddCrashSummary(root);
    if (auto* codec = board.walle_codec(); codec != nullptr) {
        cJSON_AddBoolToObject(root, "muted", codec->mic_muted());   // the Mute button of the page and the app
    }
    cJSON_AddNumberToObject(root, "wifi_disconnects", walle_health::WifiDisconnects());   // since boot, and why the last one happened
    cJSON_AddNumberToObject(root, "wifi_last_reason", walle_health::LastDisconnectReason());
    {   // music and radio, since boot: gaps in a stream, the longest one (ms), and packets dropped because the robot's buffer was full
        auto& audio = Application::GetInstance().GetAudioService();
        cJSON_AddNumberToObject(root, "audio_underruns", audio.Underruns());
        cJSON_AddNumberToObject(root, "audio_worst_gap_ms", audio.WorstGapMs());
        cJSON_AddNumberToObject(root, "audio_dropped", audio.DroppedPackets());
    }
    if (const float temp = walle_health::ChipTempC(); !std::isnan(temp)) {
        cJSON_AddNumberToObject(root, "chip_temp_c", std::round(static_cast<double>(temp) * 10.0) / 10.0);   // the die, not the room
    }
    if (auto* mic = board.walle_codec(); mic != nullptr) {   // the microphone over the last minute: peak level and samples at full scale (clipping)
        const auto m = mic->mic_minute();
        cJSON_AddNumberToObject(root, "mic_peak_dbfs", std::round(static_cast<double>(m.peak_dbfs) * 10.0) / 10.0);
        cJSON_AddNumberToObject(root, "mic_rms_dbfs", std::round(static_cast<double>(m.rms_dbfs) * 10.0) / 10.0);
        cJSON_AddNumberToObject(root, "mic_clipped", m.clipped);
        cJSON_AddNumberToObject(root, "mic_clipped_total", static_cast<double>(m.clipped_total));
    }
    cJSON_AddNumberToObject(root, "state",
                            static_cast<int>(Application::GetInstance().GetDeviceState()));
    cJSON_AddBoolToObject(root, "napping", board.IsNapping());
    // true only while the audio is music, a radio station or a podcast (the server marked that turn); false while Jarvis speaks. The status line of the page and the app says "Music mode" from it (firmware 109 and newer).
    cJSON_AddBoolToObject(root, "music", board.walle_display() != nullptr && board.walle_display()->MusicPlaying());
    cJSON_AddBoolToObject(root, "cover", board.walle_display() != nullptr && board.walle_display()->CoverUp());   // the Spotify cover wallpaper is on the screen now (firmware 125 and newer)
    cJSON_AddNumberToObject(root, "cover_dbg", board.walle_display() != nullptr ? board.walle_display()->CoverDebug() : 0);   // bits: what keeps the cover off (see WalleDisplay::CoverDebug)
    // The station cover (firmware 143 and newer): radio_art = a station picture is held, music_screen = the music screen is up, music_icon = the picture setting (4 = "station cover"). The voice server reads these to know what to send.
    cJSON_AddBoolToObject(root, "radio_art", board.walle_display() != nullptr && board.walle_display()->RadioArt());
    cJSON_AddBoolToObject(root, "music_screen", board.walle_display() != nullptr && board.walle_display()->MusicScreenUp());
    cJSON_AddStringToObject(root, "radio_title", board.walle_display() != nullptr ? board.walle_display()->RadioTitle().c_str() : "");   // the song title line over the station cover (firmware 144 and newer)
    cJSON_AddNumberToObject(root, "music_icon", board.walle_display() != nullptr ? board.walle_display()->MusicIcon() : 0);
    cJSON_AddBoolToObject(root, "follow", WalleSettings::GetInstance().GetBool("follow_mode"));   // follow mode: the toggle of the page and the app
    cJSON_AddBoolToObject(root, "eyes", WalleSettings::GetInstance().GetBool("eyes_follow"));     // eyes follow: its own toggle next to it (firmware build 94 and newer)
    cJSON_AddNumberToObject(root, "cpu_load", CpuLoadPercent());
    cJSON_AddNumberToObject(root, "fps", board.walle_display() != nullptr ? board.walle_display()->Fps() : 0);
    if (auto* display = board.walle_display(); display != nullptr) {   // audit counters since boot (cumulative): differences between two readings show where the screen's time goes
        const auto s = display->Stats();
        cJSON_AddNumberToObject(root, "ui_render_us", static_cast<double>(s.render_us));
        cJSON_AddNumberToObject(root, "ui_renders", s.renders);
        cJSON_AddNumberToObject(root, "ui_inv_px", static_cast<double>(s.inv_px));
        cJSON_AddNumberToObject(root, "ui_invs", s.invs);
        cJSON_AddNumberToObject(root, "ui_bars_us", static_cast<double>(s.bars_us));
        cJSON_AddNumberToObject(root, "ui_bars_n", s.bars_n);
    }
    if (auto* mic = board.walle_codec(); mic != nullptr) {
        cJSON_AddNumberToObject(root, "fft_us", static_cast<double>(mic->spectrum_us()));
        cJSON_AddNumberToObject(root, "fft_n", mic->spectrum_windows());
    }
    cJSON_AddNumberToObject(
        root, "heap_largest_kb",
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024);
    if (auto* codec = board.GetAudioCodec(); codec != nullptr) {
        cJSON_AddNumberToObject(root, "audio_in_hz", codec->input_sample_rate());
        cJSON_AddNumberToObject(root, "audio_out_hz", codec->output_sample_rate());
    }
    // The speaker plays at min(requested volume, limit). There is no user-set cap any more: the limit is 100, or 40 during
    // quiet hours. Report what is playing, what was asked for, and the limit.
    if (auto* wc = board.walle_codec(); wc != nullptr) {
        cJSON_AddNumberToObject(root, "volume", wc->output_volume());
        cJSON_AddNumberToObject(root, "volume_requested", wc->requested_volume());
        cJSON_AddNumberToObject(root, "volume_cap", wc->volume_cap());
    }
    // A USB host (the PC console) sending SOF packets means USB is plugged in. Online without it
    // can only mean the battery. A power-only charger has no host, so it also reads "battery".
    cJSON_AddStringToObject(root, "power", usb_serial_jtag_is_connected() ? "console" : "battery");

    // WALL-E: live device stats for the settings page (polled every 1 s). SetCpuMhz() always sets
    // min == max, pinning the clock rather than letting PM/DFS vary it, so the configured max is
    // the actual running frequency, not just a ceiling - no need for esp_clk_cpu_freq()'s private
    // header.
    esp_pm_config_t pm_config = {};
    esp_pm_get_configuration(&pm_config);
    // Which voice server the robot uses: the xiaozhi.me cloud (default) or an own server.
    cJSON_AddStringToObject(root, "server", walle_server::OtaUrl().c_str());
    cJSON_AddBoolToObject(root, "server_custom", walle_server::IsCustom());
    cJSON_AddStringToObject(root, "panel_url", walle_server::PanelUrl().c_str());  // "" on the cloud
    cJSON_AddNumberToObject(root, "cpu_mhz", pm_config.max_freq_mhz);
    cJSON_AddNumberToObject(root, "ram_free_kb", heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    cJSON_AddNumberToObject(root, "ram_total_kb", heap_caps_get_total_size(MALLOC_CAP_INTERNAL) / 1024);
    cJSON_AddNumberToObject(root, "psram_free_kb", heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    cJSON_AddNumberToObject(root, "ram_min_kb", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024);   // the lowest internal RAM has been since the start
    cJSON_AddNumberToObject(root, "ram_largest_kb", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024);
#ifdef CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP
    cJSON_AddBoolToObject(root, "net_in_psram", true);   // TEST build 100: the Wi-Fi and lwIP buffers are in PSRAM
#endif
    cJSON_AddNumberToObject(root, "psram_total_kb", heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024);
    return SendJson(req, root);
}

// The settings page polls this a few times a second to show a live LAN round-trip time; kept to
// an empty body so the measurement reflects request/response overhead, not payload transfer time.
esp_err_t GetPingHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, nullptr, 0);
}

// Remote control from the landing page. POST /api/drive?l=-100..100&r=-100..100 drives each wheel
// for 500 ms, replacing the previous command, so the page re-sends it every 150 ms while an arrow
// is held; when commands stop (button released, WiFi dropped, tab closed) the wheels stop on
// their own. l=0&r=0 stops at once.
esp_err_t PostDriveHandler(httpd_req_t* req) {
    char query[32] = {};
    char value[8] = {};
    int left = 0;
    int right = 0;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "l", value, sizeof(value)) == ESP_OK) left = atoi(value);
        if (httpd_query_key_value(query, "r", value, sizeof(value)) == ESP_OK) right = atoi(value);
    }
    left = std::clamp(left, -100, 100);
    right = std::clamp(right, -100, 100);
    auto& board = WallEBoard::Get();
    // The Wi-Fi radio sleeps while the robot is idle and wakes about once a second: held open here so the next commands arrive at once
    // (without it a command could wait up to a second, and the wheels, which run 500 ms per command, stopped and started again).
    board.KeepRadioAwake();
    char flag[4] = {};
    if (httpd_query_key_value(query, "awake", flag, sizeof(flag)) == ESP_OK) {   // /api/drive?awake=1: only keeps the radio awake, no motor command
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_send(req, nullptr, 0);
    }
    if (left == 0 && right == 0) {
        board.motors().Stop();
    } else {
        if (board.IsNapping()) {
            Application::GetInstance().Schedule([]() { WallEBoard::Get().ExitNap(); });
        }
        board.motors().Run({{left, right, 500}}, false);
    }
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, nullptr, 0);
}

// Debug: read and write camera sensor registers over the LAN, for trying colour settings without a new build.
// POST /api/camreg?r=5581:1e,5382,... : "reg:value" writes, a plain "reg" reads (all hex); the answer lists every register as read back.
esp_err_t PostCamRegHandler(httpd_req_t* req) {
    auto* camera = WallEBoard::Get().walle_camera();
    char query[256] = {};
    char list[200] = {};
    if (camera == nullptr || httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "r", list, sizeof(list)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "r=reg[:value],... in hex");
    }
    cJSON* root = cJSON_CreateObject();
    char* save = nullptr;
    for (char* item = strtok_r(list, ",", &save); item != nullptr; item = strtok_r(nullptr, ",", &save)) {
        const char* colon = strchr(item, ':');
        const uint16_t reg = static_cast<uint16_t>(strtoul(item, nullptr, 16));
        if (colon != nullptr) {
            camera->WriteSensorReg(reg, static_cast<uint8_t>(strtoul(colon + 1, nullptr, 16)));
        }
        uint8_t value = 0;
        char key[8];
        char text[8] = "??";
        snprintf(key, sizeof(key), "%04x", reg);
        if (camera->ReadSensorReg(reg, &value)) {
            snprintf(text, sizeof(text), "%02x", value);
        }
        cJSON_AddStringToObject(root, key, text);
    }
    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_sendstr(req, json != nullptr ? json : "{}");
    cJSON_free(json);
    return err;
}

// Reads the whole request body (settings payloads are a few dozen bytes; refuse anything odd).
bool ReadBody(httpd_req_t* req, std::string& out) {
    const size_t len = req->content_len;
    if (len == 0 || len > 512) {
        return false;
    }
    out.resize(len);
    size_t received = 0;
    while (received < len) {
        const int n = httpd_req_recv(req, out.data() + received, len - received);
        if (n <= 0) {
            return false;
        }
        received += n;
    }
    return true;
}

esp_err_t PostSettingsHandler(httpd_req_t* req) {
    std::string body;
    if (!ReadBody(req, body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request body");
        return ESP_FAIL;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    const cJSON* key = root ? cJSON_GetObjectItem(root, "key") : nullptr;
    const cJSON* value = root ? cJSON_GetObjectItem(root, "value") : nullptr;
    if (!cJSON_IsString(key) || !cJSON_IsString(value)) {
        if (root) cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "expected {\"key\":.., \"value\":..}");
        return ESP_FAIL;
    }

    // Apply on the main task, like every other settings write (voice, console).
    struct Pending {
        std::string key, value;
        std::expected<std::string, std::string> result{std::string()};
        bool done = false;
    };
    auto pending = std::make_shared<Pending>();
    pending->key = key->valuestring;
    pending->value = value->valuestring;
    cJSON_Delete(root);

    Application::GetInstance().Schedule([pending]() {
        pending->result = WalleSettings::GetInstance().Set(pending->key, pending->value);
        pending->done = true;
    });
    for (int waited = 0; !pending->done && waited < 2000; waited += 10) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    cJSON* out = cJSON_CreateObject();
    if (!pending->done) {
        cJSON_AddBoolToObject(out, "ok", false);
        cJSON_AddStringToObject(out, "message", "timed out applying the setting");
    } else if (pending->result) {
        cJSON_AddBoolToObject(out, "ok", true);
        cJSON_AddStringToObject(out, "message", pending->result->c_str());
        cJSON_AddItemToArray(cJSON_AddArrayToObject(out, "settings"),
                             SettingToJson(*WalleSettings::GetInstance().Find(pending->key)));
    } else {
        cJSON_AddBoolToObject(out, "ok", false);
        cJSON_AddStringToObject(out, "message", pending->result.error().c_str());
    }
    return SendJson(req, out);
}

// POST /api/power?action=nap|wake|deepsleep[&minutes=0..1440]. Nap and wake need the main task
// (the screen and power code live there), so they are scheduled and the page gets its answer at
// once; deep sleep starts about 2 s later, after the answer is out. minutes = 0 means "until the
// BOOT button is pressed".
esp_err_t PostPowerHandler(httpd_req_t* req) {
    char query[64] = {};
    char action[16] = "";
    char minutes_param[8] = "0";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "action", action, sizeof(action));
        httpd_query_key_value(query, "minutes", minutes_param, sizeof(minutes_param));
    }
    cJSON* out = cJSON_CreateObject();
    if (strcmp(action, "nap") == 0) {
        Application::GetInstance().Schedule([]() { WallEBoard::Get().RequestNapNow(); });
        cJSON_AddBoolToObject(out, "ok", true);
        cJSON_AddStringToObject(out, "message", "Napping.");
    } else if (strcmp(action, "wake") == 0) {
        Application::GetInstance().Schedule([]() { WallEBoard::Get().ExitNap(); });
        cJSON_AddBoolToObject(out, "ok", true);
        cJSON_AddStringToObject(out, "message", "Waking up.");
    } else if (strcmp(action, "silence") == 0) {
        const bool was_ringing = WallEBoard::Get().IsRinging();
        Application::GetInstance().Schedule([]() { WallEBoard::Get().StopRinging(); });
        cJSON_AddBoolToObject(out, "ok", was_ringing);
        cJSON_AddStringToObject(out, "message", was_ringing ? "Alarm silenced." : "No alarm is ringing.");
    } else if (strcmp(action, "mute") == 0 || strcmp(action, "unmute") == 0) {
        const bool on = action[0] == 'm';
        Application::GetInstance().Schedule([on]() {
            if (auto* c = WallEBoard::Get().walle_codec(); c != nullptr) {
                c->SetMicMuted(on);
            }
        });
        cJSON_AddBoolToObject(out, "ok", true);
        cJSON_AddStringToObject(out, "message", on ? "Muted: the microphone is off until you unmute." : "Unmuted: listening again.");
    } else if (strcmp(action, "follow_on") == 0 || strcmp(action, "follow_off") == 0) {
        const bool on = strcmp(action, "follow_on") == 0;
        if (on && !walle_server::IsCustom()) {
            cJSON_AddBoolToObject(out, "ok", false);
            cJSON_AddStringToObject(out, "message", "Follow mode needs your own voice server.");
        } else {
            WalleSettings::GetInstance().Set("follow_mode", on ? "1" : "0");
            cJSON_AddBoolToObject(out, "ok", true);
            cJSON_AddStringToObject(out, "message", on ? "Follow mode on: Jarvis turns towards your face." : "Follow mode off.");
        }
    } else if (strcmp(action, "eyes_on") == 0 || strcmp(action, "eyes_off") == 0) {
        const bool on = strcmp(action, "eyes_on") == 0;
        if (on && !walle_server::IsCustom()) {
            cJSON_AddBoolToObject(out, "ok", false);
            cJSON_AddStringToObject(out, "message", "Eyes that follow you need your own voice server.");
        } else {
            WalleSettings::GetInstance().Set("eyes_follow", on ? "1" : "0");
            cJSON_AddBoolToObject(out, "ok", true);
            cJSON_AddStringToObject(out, "message", on ? "Eyes on: Jarvis looks at you with its eyes and stays where it is." : "Eyes off.");
        }
    } else if (strcmp(action, "face") == 0) {
        if (!walle_server::IsCustom()) {
            cJSON_AddBoolToObject(out, "ok", false);
            cJSON_AddStringToObject(out, "message", "Turning to your face needs your own voice server.");
        } else {
            Application::GetInstance().Schedule([]() {
                WallEBoard::Get().ExitNap();   // main task
                walle_track::FaceMeLater();
            });
            cJSON_AddBoolToObject(out, "ok", true);
            cJSON_AddStringToObject(out, "message", "Looking for your face.");
        }
    } else if (strcmp(action, "deepsleep") == 0) {
        const int minutes = atoi(minutes_param);
        if (minutes < 0 || minutes > 1440) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "minutes must be 0 to 1440");
            cJSON_Delete(out);
            return ESP_FAIL;
        }
        // RequestDeepSleep touches the timers and board state: run it on the main task, and
        // answer now - the robot goes to sleep ~2 s later.
        Application::GetInstance().Schedule([minutes]() {
            auto result = WallEBoard::Get().RequestDeepSleepNow(minutes);
            if (!result) {
                ESP_LOGW(TAG, "Deep sleep from the page refused: %s", result.error().c_str());
            }
        });
        cJSON_AddBoolToObject(out, "ok", true);
        cJSON_AddStringToObject(out, "message", minutes > 0 ? "Deep sleep in 2 s." : "Deep sleep in 2 s, until the BOOT button.");
    } else {
        cJSON_Delete(out);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "action must be nap, wake, deepsleep, silence, mute, unmute, follow_on, follow_off, eyes_on, eyes_off or face");
        return ESP_FAIL;
    }
    return SendJson(req, out);
}

// POST /api/volume?value=0..100: the requested speaker volume (the same one "turn the volume up" sets,
// saved). The speaker plays at min(value, night-mode limit); the reply says what that works out to.
esp_err_t PostVolumeHandler(httpd_req_t* req) {
    char query[32] = {};
    char value[8] = {};
    int volume = -1;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "value", value, sizeof(value)) == ESP_OK) {
        volume = atoi(value);
    }
    if (volume < 0 || volume > 100) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "value must be 0 to 100");
        return ESP_FAIL;
    }
    auto* codec = WallEBoard::Get().walle_codec();
    const int cap = codec != nullptr ? codec->volume_cap() : 100;
    Application::GetInstance().Schedule([volume]() {
        if (auto* c = WallEBoard::Get().walle_codec(); c != nullptr) {
            c->SetOutputVolume(volume);
        }
    });
    cJSON* out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "ok", true);
    cJSON_AddNumberToObject(out, "volume_requested", volume);
    cJSON_AddNumberToObject(out, "volume", std::min(volume, cap));
    cJSON_AddNumberToObject(out, "volume_cap", cap);
    return SendJson(req, out);
}

// GET /api/net: what the robot has sent and received over Wi-Fi since it started (packets and bytes; 32 bit counters that wrap, t_ms = the robot's clock).
// A few dozen bytes, so the backend can ask it three times a second; the reader works out the rates from two readings.
esp_err_t GetNetHandler(httpd_req_t* req) {
    const walle_net::Counters c = walle_net::Read();
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "{\"tx_pkts\":%lu,\"rx_pkts\":%lu,\"tx_bytes\":%lu,\"rx_bytes\":%lu,\"t_ms\":%lu}", static_cast<unsigned long>(c.tx_pkts),
                     static_cast<unsigned long>(c.rx_pkts), static_cast<unsigned long>(c.tx_bytes), static_cast<unsigned long>(c.rx_bytes), static_cast<unsigned long>(c.t_ms));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, buf, n);
}

// POST /api/stop: stops what Jarvis is saying or playing (a song, a radio stream) at once: the same as pressing the button while it speaks. The landing page's Stop button.
esp_err_t PostStopHandler(httpd_req_t* req) {
    Application::GetInstance().Schedule([]() {
        auto& app = Application::GetInstance();
        if (app.GetDeviceState() == kDeviceStateSpeaking) {
            app.GetAudioService().ResetDecoder();
            app.AbortSpeaking(kAbortReasonNone);
        }
    });
    cJSON* out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "ok", true);
    return SendJson(req, out);
}

// POST /api/photo: one picture from the camera as a JPEG (the page's Camera button). A POST, so that another web page cannot show it by pointing an
// <img> at the robot (it could not read the answer of a POST either). The screen shows the picture for 3.5 s as for any photo (not for ?live=1); no shutter sound.
esp_err_t SendPhotoError(httpd_req_t* req, const char* message) {  // IDF has no HTTPD_503 constant: set the status text ourselves
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, message, HTTPD_RESP_USE_STRLEN);
}

// The picture is taken in a task of its own (httpd's async API): the web server handles one request at a time, and a capture takes one to two seconds, during
// which the page's drive keep-alive (/api/drive every ~200 ms, the wheels stop 500 ms after the last one) would not get through and the robot would stutter.
// POST /api/photo?live=1 is the page's live view: smaller JPEG, and no preview on the robot's own screen.
struct PhotoJob {
    httpd_req_t* req;
    bool live;
};
std::atomic<bool> s_photo_busy{false};

void PhotoTask(void* arg) {
    std::unique_ptr<PhotoJob> job(static_cast<PhotoJob*>(arg));
    auto& board = WallEBoard::Get();
    auto* camera = board.walle_camera();
    uint8_t* jpeg = nullptr;
    size_t jpeg_len = 0;
    if (job->live) {
        board.walle_display()->SuppressNextPreview();  // no picture over the robot's face for every frame
    }
    const bool ok = camera != nullptr && camera->CaptureJpeg(job->live ? 55 : 75, &jpeg, &jpeg_len, job->live ? 1 : 3, !job->live);
    if (job->live) {
        board.walle_display()->SuppressNextPreview(false);  // a failed capture must not swallow the next real preview
    }
    if (!ok) {
        std::string why = "the camera did not deliver a picture";
        if (camera != nullptr && camera->CaptureError()[0] != '\0') {
            why += std::string(": ") + camera->CaptureError();
        }
        httpd_resp_send_err(job->req, HTTPD_500_INTERNAL_SERVER_ERROR, why.c_str());
    } else {
        httpd_resp_set_type(job->req, "image/jpeg");
        httpd_resp_set_hdr(job->req, "Cache-Control", "no-store");
        httpd_resp_send(job->req, reinterpret_cast<const char*>(jpeg), jpeg_len);
        heap_caps_free(jpeg);
    }
    httpd_req_async_handler_complete(job->req);
    s_photo_busy = false;
    vTaskDelete(nullptr);
}

esp_err_t PostPhotoHandler(httpd_req_t* req) {
    auto& board = WallEBoard::Get();
    auto* camera = board.walle_camera();
    if (camera == nullptr || !camera->Detected()) {
        return SendPhotoError(req, "no camera found");
    }
    if (board.IsNapping()) {
        return SendPhotoError(req, "Jarvis is napping: wake it first");
    }
    bool live = false;
    char query[32] = {};
    char value[8] = {};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK && httpd_query_key_value(query, "live", value, sizeof(value)) == ESP_OK) {
        live = atoi(value) == 1;
    }
    {   // who asks for pictures (the app, the panel's greeter, the page): for finding what takes the camera's memory
        sockaddr_storage peer = {};
        socklen_t peer_len = sizeof(peer);
        char who[24] = "?";
        if (getpeername(httpd_req_to_sockfd(req), reinterpret_cast<sockaddr*>(&peer), &peer_len) == 0) {
            const uint8_t* ip4 = nullptr;
            if (peer.ss_family == AF_INET) {
                ip4 = reinterpret_cast<const uint8_t*>(&reinterpret_cast<sockaddr_in*>(&peer)->sin_addr);
            } else if (peer.ss_family == AF_INET6) {
                ip4 = reinterpret_cast<sockaddr_in6*>(&peer)->sin6_addr.s6_addr + 12;   // an IPv4 address inside an IPv6 socket
            }
            if (ip4 != nullptr) {
                snprintf(who, sizeof(who), "%u.%u.%u.%u", ip4[0], ip4[1], ip4[2], ip4[3]);
            }
        }
        ESP_LOGI(TAG, "/api/photo live=%d asked by %s", live ? 1 : 0, who);
    }
    bool expected = false;
    if (!s_photo_busy.compare_exchange_strong(expected, true)) {
        return SendPhotoError(req, "the camera is busy with another picture");
    }
    httpd_req_t* async_req = nullptr;
    if (httpd_req_async_handler_begin(req, &async_req) != ESP_OK) {
        s_photo_busy = false;
        return SendPhotoError(req, "cannot take the picture now");
    }
    auto* job = new PhotoJob{async_req, live};
    if (xTaskCreate(PhotoTask, "photo", 6144, job, 4, nullptr) != pdPASS) {
        delete job;
        SendPhotoError(async_req, "not enough memory for a picture");
        httpd_req_async_handler_complete(async_req);
        s_photo_busy = false;
    }
    return ESP_OK;
}

// POST /api/game: the voice server's tic-tac-toe screen. Body (at most 512 bytes), for example
//   {"g":"ttt","on":1,"b":"X.O......","l":4,"w":"","k":"turn","t":"YOUR TURN","n":["YOU","DRAW","JARVIS"],"s":[2,1,0]}      or      {"g":"ttt","on":0}
//   b = the nine squares (X = you, O = Jarvis, . = empty), l = the square played last (-1 = none), w = the three squares of a winning line ("" = none),
//   k = turn | win | lose | draw, t = the headline, n = the three score labels, s = the three scores. Every field is checked; a bad one answers 400 and changes nothing.
void CopyAscii(char* out, size_t size, const char* in) {
    size_t n = 0;
    for (; in != nullptr && in[n] != 0 && n + 1 < size; ++n) {
        const unsigned char c = static_cast<unsigned char>(in[n]);
        out[n] = (c >= 0x20 && c <= 0x7e) ? static_cast<char>(c) : '?';
    }
    out[n] = 0;
}

esp_err_t PostGameHandler(httpd_req_t* req) {
    std::string body;
    if (!ReadBody(req, body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request body");
        return ESP_FAIL;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not JSON");
        return ESP_FAIL;
    }
    auto fail = [&](const char* why) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, why);
        return ESP_FAIL;
    };
    const cJSON* game = cJSON_GetObjectItem(root, "g");
    if (!cJSON_IsString(game) || strcmp(game->valuestring, "ttt") != 0) {
        return fail("unknown game");
    }
    WalleDisplay::GameView view;
    const cJSON* on = cJSON_GetObjectItem(root, "on");
    view.on = cJSON_IsTrue(on) || (cJSON_IsNumber(on) && on->valueint != 0);
    if (view.on) {
        const cJSON* b = cJSON_GetObjectItem(root, "b");
        if (!cJSON_IsString(b) || strlen(b->valuestring) != 9) {
            return fail("b must be nine squares");
        }
        for (int i = 0; i < 9; ++i) {
            const char c = b->valuestring[i];
            if (c != 'X' && c != 'O' && c != '.') {
                return fail("b may only hold X, O and .");
            }
            view.board[i] = c;
        }
        const cJSON* last = cJSON_GetObjectItem(root, "l");
        if (last != nullptr) {
            if (!cJSON_IsNumber(last) || last->valueint < -1 || last->valueint > 8) {
                return fail("l must be -1 to 8");
            }
            view.last = static_cast<int8_t>(last->valueint);
        }
        const cJSON* win = cJSON_GetObjectItem(root, "w");
        if (cJSON_IsString(win) && win->valuestring[0] != 0) {
            if (strlen(win->valuestring) != 3) {
                return fail("w must be three squares");
            }
            for (int j = 0; j < 3; ++j) {
                const char c = win->valuestring[j];
                if (c < '0' || c > '8') {
                    return fail("w squares are 0 to 8");
                }
                view.win[j] = static_cast<int8_t>(c - '0');
            }
        }
        const cJSON* kind = cJSON_GetObjectItem(root, "k");
        if (cJSON_IsString(kind)) {
            if (strcmp(kind->valuestring, "turn") == 0) view.kind = 't';
            else if (strcmp(kind->valuestring, "win") == 0) view.kind = 'w';
            else if (strcmp(kind->valuestring, "lose") == 0) view.kind = 'l';
            else if (strcmp(kind->valuestring, "draw") == 0) view.kind = 'd';
            else return fail("k must be turn, win, lose or draw");
        }
        const cJSON* title = cJSON_GetObjectItem(root, "t");
        if (cJSON_IsString(title)) {
            CopyAscii(view.title, sizeof(view.title), title->valuestring);
        }
        const cJSON* names = cJSON_GetObjectItem(root, "n");
        if (cJSON_IsArray(names) && cJSON_GetArraySize(names) == 3) {
            for (int i = 0; i < 3; ++i) {
                const cJSON* item = cJSON_GetArrayItem(names, i);
                CopyAscii(view.names[i], sizeof(view.names[i]), cJSON_IsString(item) ? item->valuestring : "");
            }
        }
        const cJSON* scores = cJSON_GetObjectItem(root, "s");
        if (cJSON_IsArray(scores) && cJSON_GetArraySize(scores) == 3) {
            for (int i = 0; i < 3; ++i) {
                const cJSON* item = cJSON_GetArrayItem(scores, i);
                view.score[i] = cJSON_IsNumber(item) ? std::clamp(item->valueint, 0, 99999) : 0;
            }
        }
    }
    cJSON_Delete(root);
    WalleDisplay* display = WallEBoard::Get().walle_display();
    cJSON* out = cJSON_CreateObject();
    if (display == nullptr) {
        cJSON_AddBoolToObject(out, "ok", false);
        cJSON_AddStringToObject(out, "message", "no screen");
    } else {
        display->SetGame(view);   // only stores the state; the screen's own timer draws it
        cJSON_AddBoolToObject(out, "ok", true);
    }
    return SendJson(req, out);
}

// POST /api/ticker: the voice server's scrolling ticker (the prices of the watchlist). JSON body (512 bytes at most):
//   {"text": "Nvidia 114.38 -14.0%   |   ASML 1,168 -9.6%", "ttl": 1200}   the text scrolls along the bottom of the idle screen; the same text again only renews the time (ttl seconds)
//   {"off": true}                                                              the ticker goes
// It shows while the robot is in Standby and nothing else owns the screen. Answer {"ok": true}.
esp_err_t PostTickerHandler(httpd_req_t* req) {
    std::string body;
    if (!ReadBody(req, body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request body");
        return ESP_FAIL;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not JSON");
        return ESP_FAIL;
    }
    WalleDisplay* display = WallEBoard::Get().walle_display();
    cJSON* out = cJSON_CreateObject();
    if (display == nullptr) {
        cJSON_AddBoolToObject(out, "ok", false);
        cJSON_AddStringToObject(out, "message", "no screen");
    } else if (cJSON_IsTrue(cJSON_GetObjectItem(root, "off"))) {
        display->ClearTicker();
        cJSON_AddBoolToObject(out, "ok", true);
    } else {
        const cJSON* text = cJSON_GetObjectItem(root, "text");
        const cJSON* ttl = cJSON_GetObjectItem(root, "ttl");
        if (!cJSON_IsString(text) || text->valuestring[0] == 0) {
            cJSON_Delete(root);
            cJSON_Delete(out);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "text is needed");
            return ESP_FAIL;
        }
        display->SetTicker(text->valuestring, cJSON_IsNumber(ttl) ? ttl->valueint : 1200);
        cJSON_AddBoolToObject(out, "ok", true);
    }
    cJSON_Delete(root);
    return SendJson(req, out);
}

// POST /api/cover: the voice server's cover wallpaper (the Spotify cover of the song that plays, see docs/spotify.md in the backend). Three forms:
//   POST /api/cover            body = 240 x 240 pixels, RGB565, little endian (115,200 bytes): the new picture, shown full screen under the Wi-Fi and mute icons
//   POST /api/cover?keep=1     no body: the picture goes on (it goes by itself 45 s after the last picture or keep); answers {"ok": false, "message": "no picture"} when the robot has none, so the
//                              sender knows to send the picture again (after a restart of the robot, or when the picture was cleared)
//   POST /api/cover?clear=1    no body: the music stopped, the picture goes
//   POST /api/cover?sweep=cx,cy,r,period_ms   body = the picture, as above, plus a green radar sweep the robot turns over it by itself (one turn per period_ms, line length r,
//                              around the pixel cx, cy; firmware 151 and newer, the answer then has "sweep": true). The live plane radar of the voice server (setup/planes.py) sends a
//                              new picture every few seconds with the same sweep, which keeps turning without a jump. A picture without it, or ?clear=1, stops the sweep.
// The picture only shows while the robot is idle (not in a conversation, no clock, no nap, no game, no music screen). Answer {"ok": true, "shown": bool}.
esp_err_t PostCoverHandler(httpd_req_t* req) {
    WalleDisplay* display = WallEBoard::Get().walle_display();
    cJSON* out = cJSON_CreateObject();
    if (display == nullptr) {
        cJSON_AddBoolToObject(out, "ok", false);
        cJSON_AddStringToObject(out, "message", "no screen");
        return SendJson(req, out);
    }
    char query[48] = {};
    httpd_req_get_url_query_str(req, query, sizeof(query));
    char val[4] = {};
    int sweep[4] = {0, 0, 0, 3000};   // cx, cy, r, period_ms (r 0 = no sweep)
    {
        char sv[32] = {};
        if (httpd_query_key_value(query, "sweep", sv, sizeof(sv)) == ESP_OK &&
            sscanf(sv, "%d,%d,%d,%d", &sweep[0], &sweep[1], &sweep[2], &sweep[3]) < 3) {
            sweep[2] = 0;
        }
    }
    if (httpd_query_key_value(query, "clear", val, sizeof(val)) == ESP_OK) {
        display->CoverClear();
        cJSON_AddBoolToObject(out, "ok", true);
        return SendJson(req, out);
    }
    if (httpd_query_key_value(query, "keep", val, sizeof(val)) == ESP_OK) {
        if (display->RadioArt()) {   // the station cover owns the screen while the radio plays: nothing to renew, and no picture to send again
            cJSON_AddBoolToObject(out, "ok", true);
            cJSON_AddBoolToObject(out, "shown", false);
            return SendJson(req, out);
        }
        if (display->HasCover()) {
            display->CoverKeep();
            cJSON_AddBoolToObject(out, "ok", true);
            cJSON_AddBoolToObject(out, "shown", display->CoverUp());
        } else {
            cJSON_AddBoolToObject(out, "ok", false);
            cJSON_AddStringToObject(out, "message", "no picture");
        }
        return SendJson(req, out);
    }
    if (req->content_len != WalleDisplay::kCoverBytes) {
        cJSON_Delete(out);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "the body must be 240 x 240 RGB565 (115200 bytes)");
        return ESP_FAIL;
    }
    uint8_t* stage = display->CoverStage();
    if (stage == nullptr) {
        cJSON_AddBoolToObject(out, "ok", false);
        cJSON_AddStringToObject(out, "message", "no memory");
        return SendJson(req, out);
    }
    size_t received = 0;
    int stalls = 0;
    while (received < WalleDisplay::kCoverBytes) {
        const int n = httpd_req_recv(req, reinterpret_cast<char*>(stage) + received, WalleDisplay::kCoverBytes - received);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++stalls >= 3) {   // nothing arrived for three receive timeouts (about 15 s): the sender is gone, so the web server must not wait for it for ever
                ESP_LOGW(TAG, "Cover upload stalled at %u of %u bytes: dropped", (unsigned)received, (unsigned)WalleDisplay::kCoverBytes);
                cJSON_Delete(out);
                return ESP_FAIL;
            }
            continue;
        }
        stalls = 0;
        if (n <= 0) {
            cJSON_Delete(out);
            return ESP_FAIL;
        }
        received += n;
    }
    if (display->RadioArt()) {   // the station cover owns the screen while the radio plays: the picture is dropped, not an error
        cJSON_AddBoolToObject(out, "ok", true);
        cJSON_AddBoolToObject(out, "shown", false);
        return SendJson(req, out);
    }
    const bool ok = display->CoverShow();
    cJSON_AddBoolToObject(out, "ok", ok);
    if (ok) {
        display->CoverSweep(sweep[0], sweep[1], sweep[2], sweep[2] > 0 ? sweep[3] : 0);   // a picture without ?sweep stops it
        cJSON_AddBoolToObject(out, "shown", display->CoverUp());
        cJSON_AddBoolToObject(out, "sweep", display->CoverSweepOn());
    }
    return SendJson(req, out);
}

// POST /api/radiocover: the radio station's logo as the music screen's background (the voice server's module setup/radiocover.py, docs/radiocover.md in the backend). Firmware 143 and newer.
//   POST /api/radiocover          body = 240 x 240 pixels, RGB565, little endian (115,200 bytes): the station picture. Only taken while the music screen is up; otherwise
//                                 {"ok": false, "message": "no music screen"} and the sender tries again later. It shows when the setting music_icon is "station cover".
//   POST /api/radiocover?clear=1  no body: the radio stopped, the picture goes
// The picture goes by itself when the music screen has been gone for 20 s. Answer {"ok": true, "shown": bool}. Own route, own rules: the Spotify cover (/api/cover) is left alone.
esp_err_t PostRadioCoverHandler(httpd_req_t* req) {
    WalleDisplay* display = WallEBoard::Get().walle_display();
    cJSON* out = cJSON_CreateObject();
    if (display == nullptr) {
        cJSON_AddBoolToObject(out, "ok", false);
        cJSON_AddStringToObject(out, "message", "no screen");
        return SendJson(req, out);
    }
    char query[32] = {};
    httpd_req_get_url_query_str(req, query, sizeof(query));
    char val[4] = {};
    if (httpd_query_key_value(query, "clear", val, sizeof(val)) == ESP_OK) {
        display->RadioClear();
        cJSON_AddBoolToObject(out, "ok", true);
        return SendJson(req, out);
    }
    if (req->content_len != WalleDisplay::kCoverBytes) {
        cJSON_Delete(out);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "the body must be 240 x 240 RGB565 (115200 bytes)");
        return ESP_FAIL;
    }
    uint8_t* stage = display->CoverStage();
    if (stage == nullptr) {
        cJSON_AddBoolToObject(out, "ok", false);
        cJSON_AddStringToObject(out, "message", "no memory");
        return SendJson(req, out);
    }
    size_t received = 0;
    int stalls = 0;
    while (received < WalleDisplay::kCoverBytes) {
        const int n = httpd_req_recv(req, reinterpret_cast<char*>(stage) + received, WalleDisplay::kCoverBytes - received);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++stalls >= 3) {   // the sender is gone: the web server must not wait for it for ever
                ESP_LOGW(TAG, "Radio cover upload stalled at %u of %u bytes: dropped", (unsigned)received, (unsigned)WalleDisplay::kCoverBytes);
                cJSON_Delete(out);
                return ESP_FAIL;
            }
            continue;
        }
        stalls = 0;
        if (n <= 0) {
            cJSON_Delete(out);
            return ESP_FAIL;
        }
        received += n;
    }
    const bool ok = display->RadioShow();
    cJSON_AddBoolToObject(out, "ok", ok);
    if (ok) {
        cJSON_AddBoolToObject(out, "shown", display->MusicIcon() == WalleDisplay::kStationIcon);
    } else {
        cJSON_AddStringToObject(out, "message", display->MusicScreenUp() ? "no memory" : "no music screen");
    }
    return SendJson(req, out);
}

// POST /api/radiotitle  body {"text": "Artist - Title"}: the song title line over the station cover (the voice server sends what the station's stream says plays; empty text = no line).
// Printable ASCII only, at most 120 characters. Answer {"ok": true}. Firmware 144 and newer.
esp_err_t PostRadioTitleHandler(httpd_req_t* req) {
    WalleDisplay* display = WallEBoard::Get().walle_display();
    std::string body;
    if (display == nullptr || !ReadBody(req, body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request body");
        return ESP_FAIL;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    const cJSON* text_item = root ? cJSON_GetObjectItem(root, "text") : nullptr;
    std::string text;
    if (cJSON_IsString(text_item) && text_item->valuestring != nullptr) {
        for (const char* p = text_item->valuestring; *p != 0 && text.size() < 120; ++p) {
            const unsigned char c = static_cast<unsigned char>(*p);
            if (c >= 32 && c < 127 && c != 0x22 && c != 0x5c) {
                text += static_cast<char>(c);
            }
        }
    }
    if (root) cJSON_Delete(root);
    display->SetRadioTitle(text);
    cJSON* out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "ok", true);
    return SendJson(req, out);
}

// POST /api/call  body {"text": "Good morning, Alex. It's 7:42 currently.", "face": true}: the robot wakes up and says the text (the greeter in the panel asks for this when it
// sees you). With "face": true it first turns to the face (Face me, which only turns when the face is off centre) and speaks only when it ended facing it.
// Only when the robot is idle: not napping, not ringing, not in a conversation (answer {"ok": false, "message": why}). The voice server speaks the text and keeps it in the
// conversation, so the answer to it is understood. The text goes into a JSON line as it is, so quotes, backslashes and control characters are dropped here.
esp_err_t PostCallHandler(httpd_req_t* req) {
    std::string body;
    if (!ReadBody(req, body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request body");
        return ESP_FAIL;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    const cJSON* text_item = root ? cJSON_GetObjectItem(root, "text") : nullptr;
    const bool face_first = root != nullptr && cJSON_IsTrue(cJSON_GetObjectItem(root, "face"));
    std::string text;
    if (cJSON_IsString(text_item) && text_item->valuestring != nullptr) {
        for (const char* p = text_item->valuestring; *p != '\0' && text.size() < 200; ++p) {
            const unsigned char c = static_cast<unsigned char>(*p);
            if (c >= 32 && c != '"' && c != '\\') {
                text += static_cast<char>(c);
            }
        }
    }
    if (root) cJSON_Delete(root);
    if (text.empty()) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "expected {\"text\": \"what to say\"}");
        return ESP_FAIL;
    }
    auto& board = WallEBoard::Get();
    const char* why = nullptr;
    if (!walle_server::IsCustom()) {
        why = "this needs your own voice server";
    } else if (board.IsNapping()) {
        why = "napping";
    } else if (board.IsRinging()) {
        why = "ringing";
    } else if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
        why = "busy (not idle)";
    } else if (face_first && walle_track::Busy()) {
        why = "busy (already turning)";
    } else if (face_first) {
        walle_track::FaceMeThenCall(text);
    } else if (!Application::GetInstance().DeviceCall(text)) {
        why = "busy (not idle)";
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "ok", why == nullptr);
    cJSON_AddStringToObject(out, "message", why != nullptr ? why : face_first ? "Turning to you, then speaking." : "Speaking.");
    return SendJson(req, out);
}

// POST /api/server  body {"server": "192.168.1.20" | "name.local" | "host:port" | "default"}.
// Saves the voice server and reboots the robot ~1.5 s after the answer is out. From the page only
// LAN addresses or "default" (cloud) are accepted - see walle_server.h for why.
esp_err_t PostServerHandler(httpd_req_t* req) {
    std::string body;
    if (!ReadBody(req, body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request body");
        return ESP_FAIL;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    const cJSON* server = root ? cJSON_GetObjectItem(root, "server") : nullptr;
    if (!cJSON_IsString(server)) {
        if (root) cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "expected {\"server\": \"192.168.x.y\" or \"default\"}");
        return ESP_FAIL;
    }
    const std::string value = server->valuestring;
    cJSON_Delete(root);

    auto result = walle_server::Set(value, true);
    cJSON* out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "ok", result.has_value());
    if (result) {
        cJSON_AddStringToObject(out, "message", (*result + " Restarting in 2 s.").c_str());
        cJSON_AddStringToObject(out, "server", walle_server::OtaUrl().c_str());
        cJSON_AddBoolToObject(out, "server_custom", walle_server::IsCustom());
        ESP_LOGW(TAG, "Voice server changed from the page: %s", result->c_str());
        Application::GetInstance().Schedule([]() {
            vTaskDelay(pdMS_TO_TICKS(1500));
            Application::GetInstance().Reboot();
        });
    } else {
        cJSON_AddStringToObject(out, "message", result.error().c_str());
    }
    return SendJson(req, out);
}

esp_err_t PostResetHandler(httpd_req_t* req) {
    auto done = std::make_shared<std::atomic<bool>>(false);
    Application::GetInstance().Schedule([done]() {
        WalleSettings::GetInstance().ResetAll();
        *done = true;
    });
    for (int waited = 0; !done->load() && waited < 2000; waited += 10) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "ok", done->load());
    cJSON_AddStringToObject(out, "message", done->load() ? "All settings reset to defaults."
                                                         : "Timed out resetting settings.");
    return SendJson(req, out);
}

}  // namespace

void Start() {
    walle_net::Start();  // the packet counters begin as soon as Wi-Fi is up (and keep counting when this server restarts)
    if (s_server != nullptr) {
        return;
    }
    static bool crash_task_started = false;
    if (!crash_task_started) {
        crash_task_started = true;
        xTaskCreate([](void*) { ReadCrashSummary(); vTaskDelete(nullptr); }, "crash_read", 6144, nullptr, 2, nullptr);
    }
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.max_uri_handlers = 22;
    config.lru_purge_enable = true;
    if (httpd_start(&s_server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start the LAN settings page");
        s_server = nullptr;
        return;
    }
    // Only the first 4 fields are set; later ones (e.g. is_websocket) exist only when
    // CONFIG_HTTPD_WS_SUPPORT is on and default to zero either way.
    static const httpd_uri_t kRoutes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = IndexHandler, .user_ctx = nullptr},
        {.uri = "/api/settings", .method = HTTP_GET, .handler = GetSettingsHandler, .user_ctx = nullptr},
        {.uri = "/api/settings", .method = HTTP_POST, .handler = PostSettingsHandler, .user_ctx = nullptr},
        {.uri = "/api/reset", .method = HTTP_POST, .handler = PostResetHandler, .user_ctx = nullptr},
        {.uri = "/api/status", .method = HTTP_GET, .handler = GetStatusHandler, .user_ctx = nullptr},
        {.uri = "/api/ping", .method = HTTP_GET, .handler = GetPingHandler, .user_ctx = nullptr},
        {.uri = "/api/drive", .method = HTTP_POST, .handler = PostDriveHandler, .user_ctx = nullptr},
        {.uri = "/api/power", .method = HTTP_POST, .handler = PostPowerHandler, .user_ctx = nullptr},
        {.uri = "/api/call", .method = HTTP_POST, .handler = PostCallHandler, .user_ctx = nullptr},
        {.uri = "/api/server", .method = HTTP_POST, .handler = PostServerHandler, .user_ctx = nullptr},
        {.uri = "/api/volume", .method = HTTP_POST, .handler = PostVolumeHandler, .user_ctx = nullptr},
        {.uri = "/api/photo", .method = HTTP_POST, .handler = PostPhotoHandler, .user_ctx = nullptr},
        {.uri = "/api/stop", .method = HTTP_POST, .handler = PostStopHandler, .user_ctx = nullptr},
        {.uri = "/api/net", .method = HTTP_GET, .handler = GetNetHandler, .user_ctx = nullptr},
        {.uri = "/api/camreg", .method = HTTP_POST, .handler = PostCamRegHandler, .user_ctx = nullptr},
        {.uri = "/api/game", .method = HTTP_POST, .handler = PostGameHandler, .user_ctx = nullptr},
        {.uri = "/api/cover", .method = HTTP_POST, .handler = PostCoverHandler, .user_ctx = nullptr},
        {.uri = "/api/radiocover", .method = HTTP_POST, .handler = PostRadioCoverHandler, .user_ctx = nullptr},
        {.uri = "/api/radiotitle", .method = HTTP_POST, .handler = PostRadioTitleHandler, .user_ctx = nullptr},
        {.uri = "/api/ticker", .method = HTTP_POST, .handler = PostTickerHandler, .user_ctx = nullptr},
    };
    for (const auto& route : kRoutes) {
        httpd_register_uri_handler(s_server, &route);
    }
    s_url = "http://" + WifiManager::GetInstance().GetIpAddress() + "/";
    ESP_LOGI(TAG, "LAN settings page: %s", s_url.c_str());
}

void Stop() {
    if (s_server != nullptr) {
        httpd_stop(s_server);
        s_server = nullptr;
    }
    s_url.clear();
}

const char* Url() { return s_url.c_str(); }

}  // namespace walle_web
