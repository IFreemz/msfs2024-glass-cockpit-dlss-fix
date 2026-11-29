// How the sim itself runs (performance.cpp), for the log and the performance test: its real frames, its threads' CPU time,
// its video memory and memory. All of it is read from outside: nothing is hooked for it, and nothing in the sim changes.
#pragma once
#include <string>

struct _LUID;

namespace glass::perf {
// What it needs from the fix.
struct Host {
    void (*log)(const char* format, ...) = nullptr;
    bool (*overlay)() = nullptr;           // the fix is on
    void (*set_overlay)(bool on) = nullptr; // for the performance test: not saved to the settings
    bool (*adapter)(_LUID& luid) = nullptr; // the sim's GPU; false: not known
    double (*gpu_ms)() = nullptr;          // the fix's GPU time per upscaler call when last measured; negative: not known
    std::string (*sizes)() = nullptr;      // how large the fix's own tables are (the health line)
    void (*tick)() = nullptr;              // the fix's own small background work, a few times a second
};
// Starts the thread that writes the perf and health lines and runs the performance test (the first call only).
void start(const Host& host);
// Every call of the sim's upscaler (also while the fix is off): the real frames are told from frame generation's repeated
// calls by the camera jitter.
void upscaler_call(float jitter_x, float jitter_y, unsigned output_w, unsigned output_h) noexcept;
// Every call of DLSS Frame Generation (one per generated frame).
void frame_generation_call() noexcept;

// The performance test: the fix on and off in turn, each measured, the numbers in the log. The fix is left as it was.
void request_test();
// "": never run; else its progress or result, for the tab, the settings window and the status file.
std::string test_text();
// While it runs: whether the fix was on before (what the settings file says meanwhile); -1: not running.
int overlay_before_test();
// The user switched the fix: the test stops and leaves it at that.
void user_switched();
// Offline test: short phases.
void set_test_times(unsigned settle_ms, unsigned measure_ms);
}
