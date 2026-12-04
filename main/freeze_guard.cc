#include "freeze_guard.h"

#include "application.h"
#include "device_state_machine.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>

#include <esp_cpu.h>
#include <esp_cpu_utils.h>
#include <esp_debug_helpers.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_memory_utils.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/freertos_debug.h>
#include <freertos/task.h>
#include <nvs.h>
#include <xtensa_context.h>

#define TAG "FreezeGuard"

namespace freeze_guard {
namespace {

constexpr int64_t kReportAfterUs = 75LL * 1000 * 1000;   // the task watchdog restarts at 90 s: report well before that
constexpr int kMaxFrames = 16;
constexpr const char* kNvsNamespace = "freeze";

TaskHandle_t s_main = nullptr;
std::atomic<int64_t> s_fed_us{0};
std::atomic<const char*> s_step{"starting"};
std::atomic<int64_t> s_step_us{0};
char s_step_buf[2][48] = {};
std::atomic<int> s_step_buf_idx{0};

std::mutex s_report_mutex;   // the monitor task writes the report, the web server reads it
std::string s_last_report;
std::string s_last_bt;
int s_count = 0;

// The main task's backtrace from its saved context. Runs on the main task's own core at a higher priority, so the main task
// is not running while its stack is read (it is blocked, or was preempted by this task: either way its frame is saved).
int MainBacktrace(uint32_t* out, int max) {
    TaskSnapshot_t snap = {};
    vTaskSuspendAll();
    const bool ok = vTaskGetSnapshot(s_main, &snap) == pdTRUE && snap.pxTopOfStack != nullptr;
    int n = 0;
    if (ok && esp_ptr_internal(snap.pxTopOfStack)) {
        const uint32_t* top = reinterpret_cast<const uint32_t*>(snap.pxTopOfStack);
        esp_backtrace_frame_t frame = {};
        if (top[0] != 0) {
            // interrupt (exception) frame: the task was preempted
            const XtExcFrame* exc = reinterpret_cast<const XtExcFrame*>(top);
            frame.pc = exc->pc;
            frame.sp = exc->a1;
            frame.next_pc = exc->a0;
        } else {
            // solicited frame: the task gave up the CPU itself (blocked on a queue, semaphore, delay ...)
            const XtSolFrame* sol = reinterpret_cast<const XtSolFrame*>(top);
            frame.pc = sol->pc;
            frame.sp = sol->a1;
            frame.next_pc = sol->a0;
        }
        out[n++] = esp_cpu_process_stack_pc(frame.pc);
        bool sane = esp_stack_ptr_is_sane(frame.sp);
        while (sane && frame.next_pc != 0 && n < max) {
            sane = esp_backtrace_get_next_frame(&frame);
            out[n++] = esp_cpu_process_stack_pc(frame.pc);
        }
    }
    xTaskResumeAll();
    return n;
}

void SaveReport(const std::string& report, const std::string& bt) {
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        ESP_LOGE(TAG, "Cannot open NVS to save the freeze report");
        return;
    }
    uint32_t count = 0;
    nvs_get_u32(handle, "count", &count);
    ++count;
    nvs_set_u32(handle, "count", count);
    nvs_set_str(handle, "report", report.c_str());
    nvs_set_str(handle, "bt", bt.c_str());
    nvs_commit(handle);
    nvs_close(handle);
    std::lock_guard<std::mutex> lock(s_report_mutex);
    s_count = (int)count;
    s_last_report = report;
    s_last_bt = bt;
}

void LoadReport() {
    nvs_handle_t handle;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return;   // never written: no freeze so far
    }
    uint32_t count = 0;
    if (nvs_get_u32(handle, "count", &count) == ESP_OK) {
        s_count = (int)count;
    }
    char buf[400];
    size_t len = sizeof(buf);
    if (nvs_get_str(handle, "report", buf, &len) == ESP_OK) {
        s_last_report = buf;
    }
    len = sizeof(buf);
    if (nvs_get_str(handle, "bt", buf, &len) == ESP_OK) {
        s_last_bt = buf;
    }
    nvs_close(handle);
}

void Report(int64_t stuck_us) {
    uint32_t pcs[kMaxFrames];
    const int frames = MainBacktrace(pcs, kMaxFrames);
    std::string bt;
    for (int i = 0; i < frames; ++i) {
        char hex[12];
        snprintf(hex, sizeof(hex), "%s0x%08lx", i ? "," : "", (unsigned long)pcs[i]);
        bt += hex;
    }

    char when[32] = "clock not set";
    const time_t now = time(nullptr);
    if (now > 1700000000) {   // the clock has been set (SNTP)
        struct tm tm_now;
        localtime_r(&now, &tm_now);
        strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm_now);
    }
    wifi_ap_record_t ap = {};
    const int rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
    const DeviceState state = Application::GetInstance().GetDeviceState();
    const char* step = s_step.load();
    const int64_t step_age_s = (esp_timer_get_time() - s_step_us.load()) / 1000000;

    char text[300];
    snprintf(text, sizeof(text),
             "%s, up %lld s: main task stuck %lld s, last step '%s' (%lld s ago), state %s, Wi-Fi %d dBm, free RAM %u KB (largest %u KB)",
             when, (long long)(esp_timer_get_time() / 1000000), (long long)(stuck_us / 1000000), step ? step : "?",
             (long long)step_age_s, DeviceStateMachine::GetStateName(state), rssi,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
    ESP_LOGE(TAG, "FREEZE: %s", text);
    ESP_LOGE(TAG, "FREEZE backtrace: %s", bt.c_str());
    SaveReport(text, bt);
}

void MonitorTask(void*) {
    bool reported = false;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        const int64_t stuck_us = esp_timer_get_time() - s_fed_us.load();
        if (stuck_us < kReportAfterUs) {
            if (reported) {
                ESP_LOGW(TAG, "Main task is running again");
            }
            reported = false;
            continue;
        }
        if (!reported) {
            reported = true;
            Report(stuck_us);
        }
    }
}

}  // namespace

void Start() {
    s_main = xTaskGetCurrentTaskHandle();
    s_fed_us = esp_timer_get_time();
    s_step_us = esp_timer_get_time();
    LoadReport();
    if (s_count > 0) {
        ESP_LOGW(TAG, "Freezes so far: %d. Last: %s", s_count, s_last_report.c_str());
        ESP_LOGW(TAG, "Last freeze backtrace: %s", s_last_bt.c_str());
    }
    // Same core as the main task, higher priority: the main task never runs while the monitor reads its stack, and a
    // main task spinning without blocking cannot starve the monitor.
    const BaseType_t core = xTaskGetCoreID(s_main);
    const BaseType_t pinned = (core == 0 || core == 1) ? core : tskNO_AFFINITY;
    if (xTaskCreatePinnedToCore(MonitorTask, "freeze_guard", 4096, nullptr, 12, nullptr, pinned) != pdPASS) {
        ESP_LOGE(TAG, "Cannot start the freeze guard");
    } else {
        ESP_LOGI(TAG, "Freeze guard on: report after %lld s", (long long)(kReportAfterUs / 1000000));
    }
}

void Fed() {
    s_fed_us = esp_timer_get_time();
}

void Step(const char* what) {
    s_step = what;
    s_step_us = esp_timer_get_time();
}

void StepCopy(const char* prefix, const char* name) {
    const int idx = 1 - s_step_buf_idx.load();   // write the buffer the monitor is not pointed at
    snprintf(s_step_buf[idx], sizeof(s_step_buf[idx]), "%s%s", prefix ? prefix : "", name ? name : "");
    s_step_buf_idx = idx;
    Step(s_step_buf[idx]);
}

std::string LastReport() {
    std::lock_guard<std::mutex> lock(s_report_mutex);
    return s_last_report;
}

std::string LastBacktrace() {
    std::lock_guard<std::mutex> lock(s_report_mutex);
    return s_last_bt;
}

int FreezeCount() {
    std::lock_guard<std::mutex> lock(s_report_mutex);
    return s_count;
}

}  // namespace freeze_guard
