// How the sim itself runs, and the performance test (see performance.hpp).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <dxgi1_6.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "performance.hpp"

using Microsoft::WRL::ComPtr;

namespace {
glass::perf::Host host;
std::atomic<bool> started{false}, test_requested{false}, test_running{false}, switched{false};
std::atomic<int> before_test{-1}; // while the test runs: whether the fix was on
std::mutex text_mutex;
std::string test_message;
std::atomic<unsigned> test_settle_ms{6000}, test_measure_ms{10000};
constexpr int test_phases = 6; // on, off, on, off, on, off

void say(const char* format, ...) {
    char text[512];
    va_list args; va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    std::lock_guard lock(text_mutex);
    test_message = text;
}

// The real frames, at their first upscaler call: when each came, the last `kept` of them.
constexpr size_t kept = 4096;
std::array<std::atomic<int64_t>, kept> frame_times{};
std::atomic<uint64_t> frame_count{0}, call_count{0}, generation_count{0}, last_jitter{~0ull}, main_area{0}, main_area_seen{0};
std::atomic<uint32_t> upscaler_thread{0};

int64_t clock_now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
double clock_ms(int64_t ticks) {
    static const double per_tick = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return 1000.0 / double(f.QuadPart); }();
    return double(ticks) * per_tick;
}
uint64_t filetime(const FILETIME& t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; } // 100 ns

// The sim's window: its largest visible one. Its thread is the sim's main thread.
HWND sim_window() {
    struct Search { DWORD process; HWND window; int64_t area; } search{GetCurrentProcessId(), nullptr, 0};
    EnumWindows([](HWND window, LPARAM parameter) -> BOOL {
        auto& s = *reinterpret_cast<Search*>(parameter);
        DWORD process = 0;
        GetWindowThreadProcessId(window, &process);
        RECT r{};
        if (process != s.process || !IsWindowVisible(window) || GetWindow(window, GW_OWNER) || !GetClientRect(window, &r)) return TRUE;
        if (const int64_t area = int64_t(r.right) * r.bottom; area > s.area) s.area = area, s.window = window;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.window;
}
// A thread's CPU time (100 ns; 0: not readable) and, if asked for, its name.
uint64_t thread_cpu(DWORD id, std::string* name = nullptr) {
    const HANDLE thread = id ? OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, id) : nullptr;
    if (!thread) return 0;
    FILETIME created{}, exited{}, kernel{}, user{};
    const uint64_t cpu = GetThreadTimes(thread, &created, &exited, &kernel, &user) ? filetime(kernel) + filetime(user) : 0;
    PWSTR description = nullptr;
    if (name && SUCCEEDED(GetThreadDescription(thread, &description)) && description) {
        char text[96]{};
        WideCharToMultiByte(CP_UTF8, 0, description, -1, text, sizeof(text) - 1, nullptr, nullptr);
        *name = text;
        LocalFree(description);
    }
    CloseHandle(thread);
    return cpu;
}
uint64_t process_cpu() {
    FILETIME created{}, exited{}, kernel{}, user{};
    return GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user) ? filetime(kernel) + filetime(user) : 0;
}
// Every thread's CPU time: only for the performance test, which the user asks for.
std::vector<std::pair<DWORD, uint64_t>> all_threads() {
    std::vector<std::pair<DWORD, uint64_t>> threads;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return threads;
    THREADENTRY32 entry{sizeof(entry)};
    const DWORD process = GetCurrentProcessId();
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry))
        if (entry.th32OwnerProcessID == process)
            if (const uint64_t cpu = thread_cpu(entry.th32ThreadID)) threads.emplace_back(entry.th32ThreadID, cpu);
    CloseHandle(snapshot);
    return threads;
}
// Video memory this process uses and what Windows lets it have, in MB (0: not known).
std::pair<uint64_t, uint64_t> video_memory() {
    static auto& adapter = *new ComPtr<IDXGIAdapter3>; // not released when the process exits: dxgi may be gone by then
    LUID luid{};
    if (!adapter && host.adapter && host.adapter(luid)) {
        ComPtr<IDXGIFactory4> factory;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter));
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (!adapter || FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) return {};
    return {info.CurrentUsage >> 20, info.Budget >> 20};
}
uint64_t private_mb() {
    PROCESS_MEMORY_COUNTERS_EX memory{};
    memory.cb = sizeof(memory);
    return GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory)) ? memory.PrivateUsage >> 20 : 0;
}

// What a measurement starts from.
struct Start {
    int64_t at = 0;
    uint64_t frames = 0, calls = 0, generated = 0, process = 0, window = 0, upscaler = 0;
    DWORD window_thread = 0, upscaler_thread = 0;
    bool overlay = false;
    std::vector<std::pair<DWORD, uint64_t>> threads; // the performance test only
};
struct Result {
    bool overlay = false;
    double seconds = 0, fps = 0, average = 0, median = 0, p95 = 0, worst = 0; // the frames, in ms
    double calls = 0, generated = 0, window = 0, upscaler = 0, process = 0; // upscaler calls, and CPU ms of threads and process, per real frame
    uint64_t frames = 0;
    std::string busiest;
};
Start begin(bool every_thread) {
    Start s;
    DWORD process = 0;
    if (const HWND window = sim_window()) s.window_thread = GetWindowThreadProcessId(window, &process);
    s.upscaler_thread = upscaler_thread.load(std::memory_order_relaxed);
    s.overlay = host.overlay();
    if (every_thread) s.threads = all_threads();
    s.process = process_cpu();
    s.window = thread_cpu(s.window_thread);
    s.upscaler = thread_cpu(s.upscaler_thread);
    s.calls = call_count.load(); s.generated = generation_count.load(); s.frames = frame_count.load();
    s.at = clock_now();
    return s;
}
Result finish(const Start& s) {
    Result r;
    const int64_t at = clock_now();
    const uint64_t frames = frame_count.load(), calls = call_count.load(), generated = generation_count.load();
    const uint64_t window = thread_cpu(s.window_thread), upscaler = thread_cpu(s.upscaler_thread), process = process_cpu();
    std::vector<std::pair<DWORD, uint64_t>> threads;
    if (!s.threads.empty()) threads = all_threads();
    r.overlay = s.overlay;
    r.seconds = clock_ms(at - s.at) / 1000;
    r.frames = frames - s.frames;
    if (!r.frames || r.seconds <= 0) return r;
    const double n = double(r.frames), per_frame = 1.0 / 10000 / n; // 100 ns -> ms per frame
    r.fps = n / r.seconds;
    r.calls = double(calls - s.calls) / n;
    r.generated = double(generated - s.generated) / n;
    r.window = window > s.window ? double(window - s.window) * per_frame : 0;
    r.upscaler = upscaler > s.upscaler ? double(upscaler - s.upscaler) * per_frame : 0;
    r.process = process > s.process ? double(process - s.process) * per_frame : 0;
    std::vector<double> ms;
    for (uint64_t f = std::max<uint64_t>(s.frames + 1, frames > kept - 2 ? frames - (kept - 2) : 0); f < frames; ++f)
        if (f) ms.push_back(clock_ms(frame_times[f % kept].load(std::memory_order_relaxed) - frame_times[(f - 1) % kept].load(std::memory_order_relaxed)));
    if (!ms.empty()) {
        for (const double v : ms) r.average += v / double(ms.size());
        std::sort(ms.begin(), ms.end());
        r.median = ms[ms.size() / 2]; r.p95 = ms[size_t(double(ms.size() - 1) * 0.95)]; r.worst = ms.back();
    }
    // The busiest threads (the performance test).
    std::vector<std::pair<uint64_t, DWORD>> busy;
    for (const auto& [id, cpu] : threads) {
        const auto before = std::find_if(s.threads.begin(), s.threads.end(), [id = id](const auto& t) { return t.first == id; });
        if (before != s.threads.end() && cpu > before->second) busy.emplace_back(cpu - before->second, id);
    }
    std::sort(busy.rbegin(), busy.rend());
    for (size_t i = 0; i < busy.size() && i < 5; ++i) {
        std::string name;
        thread_cpu(busy[i].second, &name);
        char text[160];
        snprintf(text, sizeof(text), "%s%s(%lu)%s=%.2f", i ? ", " : "", name.empty() ? "thread" : name.c_str(), busy[i].second,
            busy[i].second == s.window_thread ? "[window]" : busy[i].second == s.upscaler_thread ? "[upscaler]" : "", double(busy[i].first) * per_frame);
        r.busiest += text;
    }
    return r;
}
std::string line(const Result& r) {
    const auto [used, budget] = video_memory();
    char text[640];
    snprintf(text, sizeof(text), "fps=%.1f (%llu real frames in %.1f s) frame_ms avg=%.2f median=%.2f p95=%.2f max=%.1f upscaler_calls_per_frame=%.2f frame_generation_calls_per_frame=%.2f cpu_ms_per_frame window_thread=%.2f upscaler_thread=%.2f process=%.1f vram_mb=%llu/%llu private_mb=%llu",
        r.fps, r.frames, r.seconds, r.average, r.median, r.p95, r.worst, r.calls, r.generated, r.window, r.upscaler, r.process, used, budget, private_mb());
    return text;
}

void pause(unsigned ms) { Sleep(ms); host.tick(); }

// The performance test, on its own thread: the fix on and off in turn. Stops when something else switches the fix.
bool hold(bool overlay, unsigned ms) { // false: switched by something else meanwhile
    const uint64_t until = GetTickCount64() + ms;
    while (GetTickCount64() < until) {
        pause(50);
        if (switched || host.overlay() != overlay) return false;
    }
    return true;
}
void run_test() {
    const bool before = host.overlay();
    before_test = before;
    switched = false;
    const unsigned settle = test_settle_ms, measure = test_measure_ms;
    host.log("performance test started (the fix was %s): on and off in turn, %d times %.1f s after %.1f s to settle", before ? "on" : "off", test_phases, measure / 1000.0, settle / 1000.0);
    std::array<std::vector<double>, 2> frame_ms, window_ms, process_ms; // [on]
    double gpu = -1;
    const char* stopped = nullptr;
    for (int phase = 0; phase < test_phases && !stopped; ++phase) {
        const bool on = phase % 2 == 0;
        say("Performance test %d/%d (fix %s): keep the view still...", phase + 1, test_phases, on ? "on" : "off");
        host.set_overlay(on);
        if (!hold(on, settle)) { stopped = "the fix was switched on or off meanwhile"; switched = true; break; }
        const Start start = begin(true);
        if (!hold(on, measure)) { stopped = "the fix was switched on or off meanwhile"; switched = true; break; }
        const Result r = finish(start);
        const double gpu_call = on ? host.gpu_ms() : -1, gpu_now = gpu_call < 0 ? -1 : gpu_call * r.calls; // per real frame, as the frame times
        host.log("performance test %d/%d fix=%s %s fix_gpu_ms_per_frame=%.3f busiest threads: %s", phase + 1, test_phases, on ? "on" : "off", line(r).c_str(), gpu_now, r.busiest.c_str());
        if (r.frames < 10) { stopped = "the sim drew almost no frames (paused, or in the menus?)"; break; }
        frame_ms[on].push_back(r.median); window_ms[on].push_back(r.window); process_ms[on].push_back(r.process);
        if (on) gpu = gpu_now;
    }
    if (!switched) host.set_overlay(before);
    before_test = -1;
    if (stopped) {
        host.log("performance test stopped: %s", stopped);
        say("Performance test stopped: %s.", stopped);
        return;
    }
    const auto mean = [](const std::vector<double>& v) { double s = 0; for (const double x : v) s += x / double(v.size()); return s; };
    const auto spread = [](const std::vector<double>& v) { return *std::max_element(v.begin(), v.end()) - *std::min_element(v.begin(), v.end()); };
    const double on = mean(frame_ms[1]), off = mean(frame_ms[0]), noise = std::max(spread(frame_ms[1]), spread(frame_ms[0]));
    host.log("performance test result: frame time with the fix %.2f ms, without %.2f ms: %+.2f ms (%+.1f %%); runs of the same kind differ by up to %.2f ms%s. CPU per frame: window thread %+.2f ms, whole sim %+.2f ms. The fix's own GPU passes: %.3f ms per real frame. (A frame rate limit or vsync hides any difference.)",
        on, off, on - off, off > 0 ? (on - off) * 100 / off : 0, noise, std::fabs(on - off) <= noise ? ", so this difference is within the noise" : "",
        mean(window_ms[1]) - mean(window_ms[0]), mean(process_ms[1]) - mean(process_ms[0]), gpu);
    say("Performance test done: fix on %.2f ms, off %.2f ms per frame (the same again differs by up to %.2f ms). Details are in the log.", on, off, noise);
}

// A perf line a minute (5 seconds measured, while the sim draws), a health line every ten minutes.
void monitor() {
    SetThreadDescription(GetCurrentThread(), L"Glass cockpit fix: performance");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const uint64_t first = GetTickCount64();
    uint64_t next = first + 20000, next_health = first + 60000;
    for (;;) {
        pause(250);
        if (test_requested.exchange(false)) {
            run_test();
            test_running = false;
            next = GetTickCount64() + 60000;
            continue;
        }
        const uint64_t now = GetTickCount64();
        if (now >= next_health) {
            next_health = now + 600000;
            DWORD handles = 0;
            GetProcessHandleCount(GetCurrentProcess(), &handles);
            const auto [used, budget] = video_memory();
            host.log("health minutes=%llu vram_mb=%llu/%llu private_mb=%llu handles=%lu %s", (now - first) / 60000, used, budget, private_mb(), handles, host.sizes().c_str());
        }
        if (now < next) continue;
        const Start start = begin(false);
        while (GetTickCount64() < now + 5000 && !test_requested) pause(100);
        const Result r = finish(start);
        if (test_requested || r.frames < 10 || host.overlay() != start.overlay) { next = now + 10000; continue; } // paused, in the menus, or switched meanwhile
        next = now + 60000;
        host.log("perf overlay=%d %s", int(r.overlay), line(r).c_str());
    }
}
}

void glass::perf::start(const Host& h) {
    if (started.exchange(true)) return;
    host = h;
    std::thread(monitor).detach();
}
void glass::perf::upscaler_call(float jitter_x, float jitter_y, unsigned output_w, unsigned output_h) noexcept {
    // The sim's main view: the call with the largest output (a second view has calls of its own).
    const uint64_t area = uint64_t(output_w) * output_h, tick = GetTickCount64();
    if (area < main_area.load(std::memory_order_relaxed) && tick - main_area_seen.load(std::memory_order_relaxed) < 2000) return;
    main_area.store(area, std::memory_order_relaxed);
    main_area_seen.store(tick, std::memory_order_relaxed);
    call_count.fetch_add(1, std::memory_order_relaxed);
    const uint64_t jitter = (uint64_t(std::bit_cast<uint32_t>(jitter_x)) << 32) | std::bit_cast<uint32_t>(jitter_y);
    if (last_jitter.exchange(jitter, std::memory_order_relaxed) == jitter) return; // the same frame again
    upscaler_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    frame_times[frame_count.load(std::memory_order_relaxed) % kept].store(clock_now(), std::memory_order_relaxed);
    frame_count.fetch_add(1, std::memory_order_release);
}
void glass::perf::frame_generation_call() noexcept { generation_count.fetch_add(1, std::memory_order_relaxed); }
void glass::perf::request_test() {
    if (!started.load()) { say("The performance test needs a flight: the sim's upscaler (DLSS or FSR) hasn't run yet."); return; }
    if (test_running.exchange(true)) return;
    say("Performance test: starting...");
    test_requested = true;
}
std::string glass::perf::test_text() {
    std::lock_guard lock(text_mutex);
    return test_message;
}
int glass::perf::overlay_before_test() { return before_test.load(); }
void glass::perf::user_switched() {
    if (test_running) switched = true, before_test = -1;
}
void glass::perf::set_test_times(unsigned settle_ms, unsigned measure_ms) { test_settle_ms = settle_ms; test_measure_ms = measure_ms; }
