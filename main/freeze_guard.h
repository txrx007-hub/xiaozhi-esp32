#pragma once

#include <string>

// WALL-E: freeze report for the main task.
//
// The main task is watched by the task watchdog (90 s, then a panic that should save a core dump). On 4 Dec 2026 that core
// dump never got written (the robot reset part-way, only the first flash sector was erased), so a freeze left no trace at
// all. This guard does not depend on the panic path: a small monitor task on the main task's own core notices when the
// main task has not come round its loop for 75 s, and then, while the system still runs normally, writes a plain report to
// NVS - what the main task was doing (the last "step" it announced), how long, the device state, Wi-Fi signal, free memory
// and the main task's backtrace (addresses, to decode with addr2line and that build's ELF). The 90 s watchdog then restarts
// the robot as before. The last report and a freeze counter are read back at boot and shown in /api/status.
namespace freeze_guard {

// Call once from the main task (Application::Run) before its loop: remembers the main task, loads the last report and
// starts the monitor task.
void Start();

// The main task came round its loop (call next to esp_task_wdt_reset()).
void Fed();

// What the main task is about to do, in a few plain words. `what` must be a string literal (only the pointer is kept).
void Step(const char* what);

// Same, for a name that is not a literal (an MCP tool name): copied into a small buffer, prefixed with `prefix`.
void StepCopy(const char* prefix, const char* name);

// The last saved report ("" when there never was a freeze), its backtrace as "0x...,0x..." and how many freezes were seen.
std::string LastReport();
std::string LastBacktrace();
int FreezeCount();

}  // namespace freeze_guard
