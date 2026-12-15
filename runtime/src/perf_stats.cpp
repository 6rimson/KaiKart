#include "perf_stats.h"

#include "guest_abi/guest_region.h"
#include "gx_worker.h"
#include "memory.h"
#include "runtime_log.h"

#include <aurora/gfx.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>

#if defined(_WIN32)
#include <intrin.h>
#include <windows.h>
#endif

#if defined(HBX_SWITCH2)
#include <aurora/gfx.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <utility>
#include <vector>

extern std::atomic<uint64_t> aurora_hbx_skipped_draws;
extern std::atomic<uint64_t> aurora_hbx_tex_misses;
extern std::atomic<uint64_t> aurora_hbx_tex_zero;
extern std::atomic<uint64_t> g_hbxMemorySlowCalls;
extern std::atomic<uint64_t> g_hbxTimeBaseReads;
extern std::atomic<uint64_t> aurora_hbx_gpu_wait_us;
extern std::atomic<uint64_t> aurora_hbx_render_cb_us;
extern std::atomic<uint64_t> aurora_hbx_gpu_done_us;
extern std::atomic<uint64_t> aurora_hbx_gpu_done_count;
extern std::atomic<uint64_t> aurora_hbx_drain_us;
extern std::atomic<uint64_t> aurora_hbx_drain_count;
extern "C" uint64_t hbxl_syscall_counts[512] __attribute__((weak));
extern "C" void hbxl_storage_perf() __attribute__((weak));
extern "C" int g_gxFrameCount;
extern "C" volatile long hbxl_net_inflight_call __attribute__((weak));
extern "C" volatile long hbxl_net_inflight_fd __attribute__((weak));
extern "C" volatile int hbxl_net_resolving __attribute__((weak));
extern "C" void hbxl_logf(const char* format, ...) __attribute__((weak));
#endif

namespace PerfStats {
namespace {

using Clock = std::chrono::steady_clock;

#if defined(HBX_SWITCH2)
constexpr size_t kWindow = 60; // a report every few seconds even at low frame rates
#else
constexpr size_t kWindow = 240;
#endif
constexpr size_t kSiteCount = static_cast<size_t>(WaitSite::Count);
constexpr std::array<const char*, kSiteCount> kSiteNames{
    "Other", "GXDrawDone", "GXGetVtx", "EndFrameSync",
    "BeginFrameSync", "FrameSlot", "VI", "AudioJoin", "GxRingBackpressure", "Events", "AudioOutput",
};

// The per-frame columns of this port's "frames" log line: each wait site counts as one of these.
enum class WaitKind { Pacing, Audio, Gx, Other, Count };
constexpr WaitKind KindOf(WaitSite site) noexcept {
    switch (site) {
    case WaitSite::VI: return WaitKind::Pacing;
    case WaitSite::AudioJoin:
    case WaitSite::AudioOutput: return WaitKind::Audio;
    case WaitSite::GXDrawDone:
    case WaitSite::GXGetVtx:
    case WaitSite::EndFrameSync:
    case WaitSite::BeginFrameSync:
    case WaitSite::FrameSlot:
    case WaitSite::GxRingBackpressure: return WaitKind::Gx;
    default: return WaitKind::Other;
    }
}

thread_local Clock::duration t_wait{};
thread_local std::array<Clock::duration, static_cast<size_t>(WaitKind::Count)> t_waitKind{};
thread_local Clock::duration t_idle{};

struct SiteTotals {
    std::atomic<uint64_t> count{0};
    std::atomic<int64_t> ns{0};
};
std::array<SiteTotals, kSiteCount> g_sites;

// Last GX worker ThreadCpuTicks(), or -1 before its first frame.
std::atomic<int64_t> g_gxWorkerCpuTicks{-1};

struct FrameWindow {
    Clock::time_point last{};
    std::array<double, kWindow> busyMs{};
    std::array<float, kWindow> frameMs{};
    std::array<float, kWindow> idleMs{};
    std::array<uint8_t, kWindow> ticks{};
    std::array<std::array<float, static_cast<size_t>(WaitKind::Count)>, kWindow> waitMs{};
    size_t count = 0;
    Clock::time_point start{};
    Clock::duration waited{};
    Clock::time_point logged{};
    int64_t loggedTsc = 0;
    int64_t gameCpuTicks = -1;
    int64_t gxWorkerCpuTicks = -1;
};

FrameWindow g_window;

#if defined(HBX_SWITCH2)
std::atomic<int64_t> g_lastFrameMs{0};
std::atomic<float> g_cpuMhzNow{0.0f};
std::atomic<bool> g_watchdogStop{false}, g_watchdogRunning{false};

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

// Says what the console is doing when frames stop. It writes to the launcher's log as well as the
// file server's, so a stuck connection to the file server can't hide the report.
void FreezeWatchdog() {
    constexpr uint32_t kRunningThreadAddr = 0x800000E4u;
    const uint32_t kSchedulerDisableAddr = MKW_GADDR(80386918);
    constexpr int kMaxReports = 20;
    std::array<uint64_t, 512> previous{};
    int reports = 0;
    for (;;) {
        for (int tenth = 0; tenth < 10 && !g_watchdogStop.load(std::memory_order_relaxed); ++tenth) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (g_watchdogStop.load(std::memory_order_relaxed)) {
            g_watchdogRunning.store(false, std::memory_order_release);
            return;  // closed at a return (kaihen_platform.c, __wrap_pthread_detach)
        }
        {
            // A short version of MeasureCpuMhz, to catch the clock changing during play.
            constexpr uint64_t kOps = 400000;
            const auto start = Clock::now();
            uint64_t value = 1;
            for (uint64_t i = 0; i < kOps; ++i) {
                value = value * 3 + 1;
                __asm__ volatile("" : "+r"(value));
            }
            const double ns = std::chrono::duration<double, std::nano>(Clock::now() - start).count() / kOps;
            g_cpuMhzNow.store(static_cast<float>(2000.0 / ns), std::memory_order_relaxed);
        }
        int topCall[3] = {};
        uint64_t topDelta[3] = {};
        if (hbxl_syscall_counts != nullptr) {
            for (int i = 0; i < 512; ++i) {
                const uint64_t count = __atomic_load_n(&hbxl_syscall_counts[i], __ATOMIC_RELAXED);
                uint64_t delta = count - previous[i];
                int call = i;
                previous[i] = count;
                for (int slot = 0; slot < 3; ++slot) {
                    if (delta > topDelta[slot]) {
                        std::swap(delta, topDelta[slot]);
                        std::swap(call, topCall[slot]);
                    }
                }
            }
        }
        const int64_t age = NowMs() - g_lastFrameMs.load(std::memory_order_relaxed);
        if (age < 3000) {
            reports = 0;
            continue;
        }
        if (reports >= kMaxReports) {
            continue;
        }
        ++reports;
        const uint32_t thread = Memory::Read32(kRunningThreadAddr);
        const bool validThread = Memory::Contains(thread + 0x2C8u, 0x20u);
        char line[256];
        std::snprintf(line, sizeof(line),
                      "watchdog: no frame for %lld ms; net call %ld fd %ld, lookups %d; guest thread 0x%x "
                      "state %u queue 0x%x, scheduler off %u; syscalls/s %d:%llu %d:%llu %d:%llu",
                      static_cast<long long>(age), &hbxl_net_inflight_call != nullptr ? hbxl_net_inflight_call : 0L,
                      &hbxl_net_inflight_fd != nullptr ? hbxl_net_inflight_fd : 0L,
                      &hbxl_net_resolving != nullptr ? hbxl_net_resolving : 0, thread,
                      validThread ? Memory::Read16(thread + 0x2C8u) : 0u,
                      validThread ? Memory::Read32(thread + 0x2DCu) : 0u, Memory::Read32(kSchedulerDisableAddr),
                      topCall[0], static_cast<unsigned long long>(topDelta[0]), topCall[1],
                      static_cast<unsigned long long>(topDelta[1]), topCall[2],
                      static_cast<unsigned long long>(topDelta[2]));
        if (hbxl_logf != nullptr) {
            hbxl_logf("hbxl: %s", line);
        }
        RT_LOGF("perf", "%s\n", line);
    }
}
#endif

std::atomic_bool g_overlayEnabled{false};

// Guest frame history for the debug overlay. Written by the game thread, read by the overlay.
std::mutex g_historyMutex;
std::array<FrameSample, kFrameHistorySize> g_history{};
size_t g_historyWriteIndex = 0;
size_t g_historyCount = 0;
Clock::time_point g_historyLast{};

bool LoggingEnabled() noexcept {
    static const bool enabled = [] {
        const char* value = std::getenv("MKW_PERF_STATS");
        return value != nullptr && std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

// Wait time per site since the previous guest frame, summed over every thread (frame trace only).
std::array<std::atomic<int64_t>, kSiteCount> g_frameSiteNs{};
std::array<Clock::duration, static_cast<size_t>(Phase::Count)> g_phases{};

struct FrameTrace {
    std::FILE* frames = nullptr;
    std::FILE* presents = nullptr;
    Clock::time_point start{};
    uint64_t frameIndex = 0;
    uint64_t lastPresentNanos = 0;
    // Cumulative interpolation counters at the previous row; rows hold the deltas.
    uint64_t lateSkips = 0;
    uint64_t admitRefused = 0;
    uint64_t lateSealDrops = 0;
    uint64_t lowMatch = 0;
    uint64_t replayUnsafe = 0;
    // Rows are formatted here and written by a writer thread: file writes can block for 100+ ms.
    std::string framesBuf;
    std::string presentsBuf;
    std::mutex queueMutex;
    std::condition_variable queueReady;
    std::string pendingFrames;
    std::string pendingPresents;
    std::mutex fileMutex;
};

void Appendf(std::string& out, const char* format, ...) noexcept {
    char line[512];
    va_list args;
    va_start(args, format);
    const int length = std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (length > 0) {
        out.append(line, std::min(static_cast<size_t>(length), sizeof(line) - 1));
    }
}

void HandOff(FrameTrace& trace) noexcept {
    {
        std::lock_guard lock(trace.queueMutex);
        trace.pendingFrames += trace.framesBuf;
        trace.pendingPresents += trace.presentsBuf;
    }
    trace.framesBuf.clear();
    trace.presentsBuf.clear();
    trace.queueReady.notify_one();
}

void WritePending(FrameTrace& trace) noexcept {
    std::lock_guard fileLock(trace.fileMutex);
    std::string frames;
    std::string presents;
    {
        std::lock_guard lock(trace.queueMutex);
        frames.swap(trace.pendingFrames);
        presents.swap(trace.pendingPresents);
    }
    std::fwrite(frames.data(), 1, frames.size(), trace.frames);
    std::fwrite(presents.data(), 1, presents.size(), trace.presents);
    std::fflush(trace.frames);
    std::fflush(trace.presents);
}

void WriterMain(FrameTrace* trace) noexcept {
    for (;;) {
        {
            std::unique_lock lock(trace->queueMutex);
            trace->queueReady.wait(
                lock, [trace] { return !trace->pendingFrames.empty() || !trace->pendingPresents.empty(); });
        }
        WritePending(*trace);
    }
}

FrameTrace* Trace() noexcept {
    static FrameTrace* trace = []() -> FrameTrace* {
        const char* prefix = std::getenv("MKW_FRAME_TRACE");
        if (prefix == nullptr || *prefix == '\0') {
            return nullptr;
        }
        // Leaked: the writer thread outlives static destruction.
        static FrameTrace& state = *new FrameTrace;
        const std::string base(prefix);
        state.frames = std::fopen((base + ".frames.csv").c_str(), "w");
        state.presents = std::fopen((base + ".presents.csv").c_str(), "w");
        if (state.frames == nullptr || state.presents == nullptr) {
            RT_LOGF("perf", "MKW_FRAME_TRACE: could not open %s.*.csv\n", prefix);
            for (std::FILE* file : {state.frames, state.presents}) {
                if (file != nullptr) {
                    std::fclose(file);
                }
            }
            return nullptr;
        }
        state.start = Clock::now();
        // Absolute steady_clock origin of t_ms, so external samplers on the same clock can be aligned.
        if (std::FILE* origin = std::fopen((base + ".origin.txt").c_str(), "w")) {
            std::fprintf(origin, "%lld\n",
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                    state.start.time_since_epoch())
                                                    .count()));
            std::fclose(origin);
        }
        std::fprintf(state.frames, "frame,t_ms,interval_ms,busy_ms,retraces,paced,slack_ms,endframe_ms,pace_late_ms");
        for (const char* name : kSiteNames) {
            std::fprintf(state.frames, ",w_%s", name);
        }
        std::fprintf(state.frames, ",slot_target,skip_due,skip_admit,late_drop,low_match,unsafe,vblank_ms,refresh_ms\n");
        std::fprintf(state.presents, "t_ms,interval_ms,wait_ms,interpolated,late_ms,slack_ms,wake_late_ms,acquire_ms,call_ms,acq_start_ms,content_ms\n");
        std::thread(WriterMain, &state).detach();
        return &state;
    }();
    return trace;
}

bool TraceEnabled() noexcept { return Trace() != nullptr; }

double MsSince(Clock::time_point start, uint64_t nanos) noexcept {
    const auto startNanos = std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count();
    return static_cast<double>(static_cast<int64_t>(nanos) - startNanos) / 1e6;
}

void WriteTrace(Clock::time_point now, double intervalMs, double busyMs, const FrameTiming& timing) noexcept {
    FrameTrace& trace = *Trace();
    const double t = std::chrono::duration<double, std::milli>(now - trace.start).count();
    Appendf(trace.framesBuf, "%llu,%.3f,%.3f,%.3f,%u,%d,%.3f,%.3f,%.3f",
            static_cast<unsigned long long>(trace.frameIndex++), t, intervalMs, busyMs, timing.retracesElapsed,
            timing.paced ? 1 : 0, timing.slackMs, timing.endFrameMs, timing.paceLateMs);
    for (auto& site : g_frameSiteNs) {
        Appendf(trace.framesBuf, ",%.3f", static_cast<double>(site.exchange(0, std::memory_order_relaxed)) / 1e6);
    }
    AuroraFrameInterpolationDiagnostics diag{};
    aurora_get_frame_interpolation_diagnostics(&diag);
    // Counters restart from zero when the interpolation FPS changes.
    const auto delta = [](uint64_t now, uint64_t& last) {
        const uint64_t d = now >= last ? now - last : now;
        last = now;
        return static_cast<unsigned long long>(d);
    };
    uint64_t vblankNanos = 0;
    uint64_t periodNanos = 0;
    aurora_get_display_vblank(&vblankNanos, &periodNanos);
    Appendf(trace.framesBuf, ",%u,%llu,%llu,%llu,%llu,%llu,%.4f,%.5f\n", diag.activeSamples,
            delta(aurora_get_late_interpolation_slots(), trace.lateSkips),
            delta(aurora_get_admit_refused_interpolation_slots(), trace.admitRefused),
            delta(diag.lateSealDrops, trace.lateSealDrops),
            delta(diag.framesLowMatch, trace.lowMatch), delta(diag.framesReplayUnsafe, trace.replayUnsafe),
            vblankNanos != 0 ? MsSince(trace.start, vblankNanos) : 0.0, static_cast<double>(periodNanos) / 1e6);

    // Enough for a multi-frame stall at 360 FPS; the trace drops rows past this.
    static std::array<AuroraPresentSample, 256> presents{};
    const uint32_t count = aurora_get_present_history(presents.data(), static_cast<uint32_t>(presents.size()));
    for (uint32_t i = 0; i < count; ++i) {
        const auto& present = presents[i];
        if (present.presentedAtNanos <= trace.lastPresentNanos) {
            continue;
        }
        trace.lastPresentNanos = present.presentedAtNanos;
        Appendf(trace.presentsBuf, "%.3f,%.3f,%.3f,%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f\n",
                MsSince(trace.start, present.presentedAtNanos), present.intervalMs, present.waitMs,
                present.interpolated, present.lateMs, present.slackMs, present.wakeLateMs, present.acquireMs,
                present.presentCallNanos != 0 ? MsSince(trace.start, present.presentCallNanos) : 0.0,
                present.acquireStartNanos != 0 ? MsSince(trace.start, present.acquireStartNanos) : 0.0,
                present.contentNanos != 0 ? MsSince(trace.start, present.contentNanos) : 0.0);
    }
    if ((trace.frameIndex & 63) == 0) {
        HandOff(trace);
    }
}

void RecordHistory(Clock::time_point now, Clock::duration wait, const FrameTiming& timing) noexcept {
    std::lock_guard lock(g_historyMutex);
    if (g_historyLast != Clock::time_point{}) {
        const auto interval = now - g_historyLast;
        g_history[g_historyWriteIndex] = {
            .intervalMs = std::chrono::duration<float, std::milli>(interval).count(),
            .busyMs = std::chrono::duration<float, std::milli>(interval - std::min(wait, interval)).count(),
            .missedRetrace = timing.missedRetrace,
            .slackMs = timing.slackMs,
        };
        g_historyWriteIndex = (g_historyWriteIndex + 1) % g_history.size();
        g_historyCount = std::min(g_historyCount + 1, g_history.size());
    }
    g_historyLast = now;
}

// CPU time used by the calling thread, or -1 if unavailable: TSC cycles on Windows (GetThreadTimes
// only charges whole scheduler ticks, too coarse for one window), nanoseconds elsewhere.
int64_t ThreadCpuTicks() noexcept {
#if defined(_WIN32)
    ULONG64 cycles = 0;
    return QueryThreadCycleTime(GetCurrentThread(), &cycles) ? static_cast<int64_t>(cycles) : -1;
#elif defined(HBX_SWITCH2)
    return -1;  // the console's libc has no per-thread CPU clock
#else
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) {
        return -1;
    }
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
#endif
}

// ThreadCpuTicks per millisecond over the window ending now, or 0 when not yet known.
double TicksPerMs(Clock::time_point now) noexcept {
#if defined(_WIN32)
    const int64_t tsc = static_cast<int64_t>(__rdtsc());
    const double ms = std::chrono::duration<double, std::milli>(now - g_window.logged).count();
    const double rate = g_window.logged != Clock::time_point{} && ms > 0 ? (tsc - g_window.loggedTsc) / ms : 0;
    g_window.logged = now;
    g_window.loggedTsc = tsc;
    return rate;
#else
    (void)now;
    return 1e6;
#endif
}

// Milliseconds per frame since the previous sample; negative when either sample is missing.
double CpuMsPerFrame(int64_t& previous, int64_t now, double ticksPerMs) noexcept {
    const bool valid = ticksPerMs > 0 && previous >= 0 && now >= previous;
    const double ms = valid ? static_cast<double>(now - previous) / ticksPerMs / kWindow : -1;
    previous = now;
    return ms;
}

void LogWindowExtras(Clock::time_point now) noexcept {
    char waits[512];
    int length = 0;
    for (size_t i = 0; i < kSiteCount; ++i) {
        const uint64_t count = g_sites[i].count.exchange(0, std::memory_order_relaxed);
        const int64_t ns = g_sites[i].ns.exchange(0, std::memory_order_relaxed);
        // A wait on another thread can land between the two exchanges, splitting its count and time
        // across windows, so report a site when either is nonzero.
        if ((count == 0 && ns == 0) || length >= static_cast<int>(sizeof(waits))) {
            continue;
        }
        length += std::snprintf(waits + length, sizeof(waits) - length, " %s %.2fx %.3fms", kSiteNames[i],
                                static_cast<double>(count) / kWindow, static_cast<double>(ns) / 1e6 / kWindow);
    }
    if (length > 0) {
        RT_LOGF("perf", "waits/frame:%s\n", waits);
    }
    const double ticksPerMs = TicksPerMs(now);
    const double gameMs = CpuMsPerFrame(g_window.gameCpuTicks, ThreadCpuTicks(), ticksPerMs);
    const double gxMs =
        CpuMsPerFrame(g_window.gxWorkerCpuTicks, g_gxWorkerCpuTicks.load(std::memory_order_relaxed), ticksPerMs);
    if (gameMs >= 0 && gxMs >= 0) {
        RT_LOGF("perf", "cpu ms/frame: game %.3f gx-worker %.3f\n", gameMs, gxMs);
    } else if (gameMs >= 0) {
        RT_LOGF("perf", "cpu ms/frame: game %.3f\n", gameMs);
    }
}

} // namespace

void AddIdle(Clock::duration idle) noexcept { t_idle += idle; }

void AddPhase(Phase phase, Clock::duration time) noexcept { g_phases[static_cast<size_t>(phase)] += time; }

#if defined(HBX_SWITCH2)
void StopFreezeWatchdog() noexcept {
    g_watchdogStop.store(true, std::memory_order_relaxed);
    for (int waited = 0; waited < 30 && g_watchdogRunning.load(std::memory_order_acquire); ++waited) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}
#endif

void FlushTrace() noexcept {
    if (FrameTrace* trace = Trace()) {
        HandOff(*trace);
        WritePending(*trace);
    }
}

bool Enabled() noexcept {
    return LoggingEnabled() || TraceEnabled() || g_overlayEnabled.load(std::memory_order_relaxed);
}

void SetOverlayEnabled(bool enabled) noexcept {
    if (g_overlayEnabled.exchange(enabled, std::memory_order_relaxed) == enabled || enabled) {
        return;
    }
    // Drop the stale history so re-enabling does not graph a gap as one huge frame.
    std::lock_guard lock(g_historyMutex);
    g_historyCount = 0;
    g_historyWriteIndex = 0;
    g_historyLast = {};
}

size_t CopyFrameHistory(FrameSample* samples, size_t capacity) noexcept {
    if (samples == nullptr || capacity == 0) {
        return 0;
    }
    std::lock_guard lock(g_historyMutex);
    const size_t count = std::min(capacity, g_historyCount);
    const size_t size = g_history.size();
    const size_t first = (g_historyWriteIndex + size - count) % size;
    for (size_t i = 0; i < count; ++i) {
        samples[i] = g_history[(first + i) % size];
    }
    return count;
}

void AddWait(WaitSite site, Clock::duration wait) noexcept {
    if (site != WaitSite::Events) {
        t_wait += wait;
        t_waitKind[static_cast<size_t>(KindOf(site))] += wait;
    }
    SiteTotals& totals = g_sites[static_cast<size_t>(site)];
    totals.count.fetch_add(1, std::memory_order_relaxed);
    const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(wait).count();
    totals.ns.fetch_add(ns, std::memory_order_relaxed);
    if (TraceEnabled()) {
        g_frameSiteNs[static_cast<size_t>(site)].fetch_add(ns, std::memory_order_relaxed);
    }
}

void OnGxWorkerFrame() noexcept {
    if (LoggingEnabled()) {
        g_gxWorkerCpuTicks.store(ThreadCpuTicks(), std::memory_order_relaxed);
    }
}

void OnFramePresented(const FrameTiming& timing) noexcept {
    if (!Enabled()) {
        return;
    }
#if defined(HBX_SWITCH2)
    // MKW_TEST_FRAME_SPIN_US=N burns N microseconds of game-thread time per frame during races, so
    // a fast test machine sits as close to the frame budget as the console does.
    static const long s_spinUs = [] {
        const char* value = std::getenv("MKW_TEST_FRAME_SPIN_US");
        return value != nullptr ? std::atol(value) : 0L;
    }();
    if (s_spinUs > 0 && Memory::Contains(Memory::Read32(MKW_GADDR(809BD730)), 4)) {
        const auto until = Clock::now() + std::chrono::microseconds(s_spinUs);
        while (Clock::now() < until) {
        }
    }
#endif
#if defined(HBX_SWITCH2)
    if (g_lastFrameMs.exchange(NowMs(), std::memory_order_relaxed) == 0) {
        g_watchdogRunning.store(true, std::memory_order_relaxed);
        std::thread(FreezeWatchdog).detach();
    }
#endif
    const auto now = Clock::now();
    const Clock::duration wait = t_wait;
    t_wait = {};
    const Clock::duration idle = t_idle;
    t_idle = {};
    const auto waitKinds = t_waitKind;
    t_waitKind = {};
    if (g_overlayEnabled.load(std::memory_order_relaxed)) {
        RecordHistory(now, wait, timing);
    }
    if (TraceEnabled()) {
        static Clock::time_point last{};
        if (last != Clock::time_point{}) {
            const auto interval = now - last;
            WriteTrace(now, std::chrono::duration<double, std::milli>(interval).count(),
                       std::chrono::duration<double, std::milli>(interval - std::min(wait, interval)).count(), timing);
        }
        last = now;
    }
    if (!LoggingEnabled()) {
        return;
    }
    if (g_window.last == Clock::time_point{}) {
        g_window.last = now;
        return;
    }
    if (g_window.count == 0) {
        g_window.start = g_window.last;
        g_window.waited = {};
    }
    g_window.waited += wait;
    const auto busy = (now - g_window.last) - wait;
    g_window.frameMs[g_window.count] = std::chrono::duration<float, std::milli>(now - g_window.last).count();
    g_window.idleMs[g_window.count] = std::chrono::duration<float, std::milli>(idle).count();
#if defined(HBX_SWITCH2)
    {
        static uint32_t s_lastTick = 0;
        const uint32_t raceinfo = Memory::Read32(MKW_GADDR(809BD730));
        const uint32_t tick = Memory::Contains(raceinfo + 0x20, 4) ? Memory::Read32(raceinfo + 0x20) : 0;
        const uint32_t delta = tick - s_lastTick;
        g_window.ticks[g_window.count] = static_cast<uint8_t>(delta < 9 ? delta : 9);
        s_lastTick = tick;
    }
#endif
    for (size_t kind = 0; kind < waitKinds.size(); ++kind) {
        g_window.waitMs[g_window.count][kind] = std::chrono::duration<float, std::milli>(waitKinds[kind]).count();
    }
    g_window.last = now;
    g_window.busyMs[g_window.count++] = std::chrono::duration<double, std::milli>(busy).count();
    if (g_window.count < kWindow) {
        return;
    }
#if defined(HBX_SWITCH2)
    {
        // Each frame's total and idle ms, for windows that missed 60, so a run of slow frames shows
        // as a pattern rather than an average.
        static int s_frameReports = 0;
        const auto windowMs = std::chrono::duration<double, std::milli>(now - g_window.start).count();
        // MKW_FRAME_TRACE=1 reports every window, for test runs, plus each frame's busy time and
        // end time in microseconds so a CPU sample can be matched to its frame.
        static const bool s_traceAll = std::getenv("MKW_FRAME_TRACE") != nullptr;
        if (s_traceAll) {
            long long endUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                  g_window.last.time_since_epoch())
                                  .count();
            for (size_t i = kWindow; i-- > 0;) {
                RT_LOGF("perf", "frameend %lld %.0f\n", endUs, g_window.busyMs[i] * 1000.0);
                endUs -= static_cast<long long>(g_window.frameMs[i] * 1000.0f);
            }
        }
        size_t ticksInWindow = 0;
        for (const uint8_t ticks : g_window.ticks) ticksInWindow += ticks;
        if (s_traceAll || (windowMs > kWindow * 17.6 && ticksInWindow > 0 && s_frameReports < 150)) {
            ++s_frameReports;
            char line[kWindow * 28];
            size_t used = 0;
            for (size_t i = 0; i < kWindow && used + 28 < sizeof(line); ++i) {
                const auto& waits = g_window.waitMs[i];
                used += static_cast<size_t>(std::snprintf(
                    line + used, sizeof(line) - used, " %.0f/%.0f/%.0f/%.0f/%.0f/%.0f/%u",
                    static_cast<double>(g_window.frameMs[i]),
                    static_cast<double>(waits[static_cast<size_t>(WaitKind::Pacing)]),
                    static_cast<double>(waits[static_cast<size_t>(WaitKind::Audio)]),
                    static_cast<double>(waits[static_cast<size_t>(WaitKind::Gx)]),
                    static_cast<double>(waits[static_cast<size_t>(WaitKind::Other)]),
                    static_cast<double>(g_window.idleMs[i]), static_cast<unsigned>(g_window.ticks[i])));
            }
            RT_LOGF("perf", "frames ms total/pacing/audio/gx/other/idle/ticks, cpu %.0f MHz:%s\n",
                    static_cast<double>(g_cpuMhzNow.load(std::memory_order_relaxed)), line);
        }
    }
#endif
#if defined(HBX_SWITCH2)
    if (GxWorker::Active()) {
        const GxWorker::Stats gx = GxWorker::TakeStats();
        RT_LOGF("perf", "gx worker %s /frame: %.0f records, %.0f KiB, %.0f value writes, %.1f syncs, %.1f ms replay\n",
                GxWorker::RaceDeferring() ? "on" : "off", static_cast<double>(gx.records) / kWindow,
                static_cast<double>(gx.ringBytes) / 1024.0 / kWindow, static_cast<double>(gx.fifoWrites) / kWindow,
                static_cast<double>(gx.syncs) / kWindow, static_cast<double>(gx.replayUs) / 1000.0 / kWindow);
    }
    {
        // Whether the game runs more logic than it draws: Raceinfo counts race ticks at +0x20.
        const uint32_t raceinfo = Memory::Read32(MKW_GADDR(809BD730));
        if (Memory::Contains(raceinfo + 0x20, 4)) {
            static uint32_t s_lastTicks = 0;
            const uint32_t ticks = Memory::Read32(raceinfo + 0x20);
            const double seconds = std::chrono::duration<double>(now - g_window.start).count();
            static int s_lastCopies = 0;
            RT_LOGF("perf", "race ticks %u (+%d) in %.2f s, drawn %zu, display copies +%d\n", ticks,
                    static_cast<int>(ticks - s_lastTicks), seconds, kWindow, g_gxFrameCount - s_lastCopies);
            s_lastCopies = g_gxFrameCount;
            // Retro Rewind's main loop state: RKSystem +104..+108 and the display's frame interval.
            const uint32_t system = MKW_GADDR(802A4080);
            const uint32_t display = Memory::Read32(system + 76);
            RT_LOGF("perf", "rr loop %u %u %u %u %u, display %08x interval %u, low %x %x %x %x %x\n",
                    Memory::Read8(system + 104), Memory::Read8(system + 105), Memory::Read8(system + 106),
                    Memory::Read8(system + 107), Memory::Read8(system + 108), display,
                    Memory::Contains(display + 8, 1) ? Memory::Read8(display + 8) : 0u, Memory::Read32(0x80001628u),
                    Memory::Read32(0x8000162Cu), Memory::Read32(0x80001630u), Memory::Read32(0x80001634u),
                    Memory::Read32(0x80001638u));
            s_lastTicks = ticks;
        }
    }
#endif
    std::array<double, kWindow> sorted = g_window.busyMs;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0;
    for (const double ms : sorted) {
        sum += ms;
    }
    RT_LOGF("perf", "busy ms/frame over %zu frames: avg %.3f median %.3f p95 %.3f max %.3f\n", kWindow,
            sum / kWindow, sorted[kWindow / 2], sorted[kWindow * 95 / 100], sorted[kWindow - 1]);
#if defined(HBX_SWITCH2)
    const double seconds = std::chrono::duration<double>(now - g_window.start).count();
    const double waitedMs = std::chrono::duration<double, std::milli>(g_window.waited).count();
    const AuroraStats* stats = aurora_get_stats();
    RT_LOGF("perf",
            "%.1f fps, waiting on GX/pacing/audio %.1f ms/frame; last frame %u draws; pipelines queued %u built %u, "
            "skipped draws %llu; textures uploaded %llu, all-zero %llu\n",
            kWindow / seconds, waitedMs / kWindow, stats->drawCallCount, stats->queuedPipelines,
            stats->createdPipelines, static_cast<unsigned long long>(aurora_hbx_skipped_draws.load()),
            static_cast<unsigned long long>(aurora_hbx_tex_misses.load()),
            static_cast<unsigned long long>(aurora_hbx_tex_zero.load()));
    static uint64_t lastSlow = 0;
    const uint64_t slow = g_hbxMemorySlowCalls.load(std::memory_order_relaxed);
    RT_LOGF("perf", "memory slow-path calls/frame %llu\n",
            static_cast<unsigned long long>((slow - lastSlow) / kWindow));
    lastSlow = slow;
    {
        const auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count() / kWindow; };
        static uint64_t lastGpuWait = 0, lastRender = 0, lastDone = 0, lastDoneCount = 0;
        const uint64_t gpuWait = aurora_hbx_gpu_wait_us.load(), render = aurora_hbx_render_cb_us.load();
        const uint64_t done = aurora_hbx_gpu_done_us.load(), doneCount = aurora_hbx_gpu_done_count.load();
        const uint64_t frames = doneCount - lastDoneCount;
        RT_LOGF("perf",
                "stages ms/frame: end %.1f events %.1f begin %.1f | gpu-progress wait %.1f, render/present %.1f, "
                "submit-to-GPU-done %.1f (%llu frames)\n",
                ms(g_phases[0]), ms(g_phases[1]), ms(g_phases[2]), (gpuWait - lastGpuWait) / 1000.0 / kWindow,
                (render - lastRender) / 1000.0 / kWindow, frames ? (done - lastDone) / 1000.0 / frames : 0.0,
                static_cast<unsigned long long>(frames));
        {
            // Present spacing: on a 60 Hz screen each present should come about 16.7 ms after the last.
            // Pairs (one under 8 ms after another) mean the screen showed only one of the two.
            static std::array<AuroraPresentSample, 128> presents{};
            static uint64_t lastPresentNanos = 0;
            const uint32_t count = aurora_get_present_history(presents.data(), static_cast<uint32_t>(presents.size()));
            unsigned shown = 0, paired = 0, steady = 0, gaps = 0;
            double waitMs = 0;
            for (uint32_t i = 0; i < count; ++i) {
                const auto& present = presents[i];
                if (present.presentedAtNanos <= lastPresentNanos) {
                    continue;
                }
                lastPresentNanos = present.presentedAtNanos;
                ++shown;
                waitMs += present.waitMs;
                if (present.intervalMs < 8.0f) {
                    ++paired;
                } else if (present.intervalMs <= 25.0f) {
                    ++steady;
                } else {
                    ++gaps;
                }
            }
            RT_LOGF("perf", "presents %u: paired %u, steady %u, gaps %u, present wait %.1f ms\n", shown, paired,
                    steady, gaps, shown ? waitMs / shown : 0.0);
        }
        static uint64_t lastDrain = 0, lastDrainCount = 0;
        const uint64_t drain = aurora_hbx_drain_us.load(), drainCount = aurora_hbx_drain_count.load();
        RT_LOGF("perf", "game thread waiting on GX FIFO %.1f ms/frame over %.1f waits/frame\n",
                (drain - lastDrain) / 1000.0 / kWindow, static_cast<double>(drainCount - lastDrainCount) / kWindow);
        lastDrain = drain;
        lastDrainCount = drainCount;
        lastGpuWait = gpuWait;
        lastRender = render;
        lastDone = done;
        lastDoneCount = doneCount;
        g_phases = {};
    }
    static uint64_t lastReads = 0;
    const uint64_t reads = g_hbxTimeBaseReads.load(std::memory_order_relaxed);
    const auto clockStart = Clock::now();
    for (int i = 0; i < 1000; ++i) {
        (void)Clock::now();
    }
    const double clockNs = std::chrono::duration<double, std::nano>(Clock::now() - clockStart).count() / 1000.0;
    RT_LOGF("perf", "game time-base reads/frame %llu; one clock read costs %.0f ns\n",
            static_cast<unsigned long long>((reads - lastReads) / kWindow), clockNs);
    lastReads = reads;
    if (hbxl_storage_perf) hbxl_storage_perf();
    if (hbxl_syscall_counts != nullptr) {
        static uint64_t lastCounts[512];
        uint64_t top[5] = {};
        int topId[5] = {-1, -1, -1, -1, -1};
        uint64_t total = 0;
        for (int i = 0; i < 512; ++i) {
            const uint64_t now = __atomic_load_n(&hbxl_syscall_counts[i], __ATOMIC_RELAXED);
            uint64_t delta = now - lastCounts[i];
            lastCounts[i] = now;
            total += delta;
            int id = i;
            for (int k = 0; k < 5; ++k) {
                if (delta > top[k]) {
                    std::swap(delta, top[k]);
                    std::swap(id, topId[k]);
                }
            }
        }
        RT_LOGF("perf", "syscalls/frame %llu; top %d:%llu %d:%llu %d:%llu %d:%llu %d:%llu\n",
                static_cast<unsigned long long>(total / kWindow), topId[0],
                static_cast<unsigned long long>(top[0] / kWindow), topId[1],
                static_cast<unsigned long long>(top[1] / kWindow), topId[2],
                static_cast<unsigned long long>(top[2] / kWindow), topId[3],
                static_cast<unsigned long long>(top[3] / kWindow), topId[4],
                static_cast<unsigned long long>(top[4] / kWindow));
    }
#endif
    LogWindowExtras(now);
    g_window.count = 0;
}

} // namespace PerfStats

#if defined(HBX_SWITCH2)
namespace PerfStats {
namespace {
double NsPer(uint64_t count, std::chrono::steady_clock::time_point start) {
    const std::chrono::duration<double, std::nano> elapsed = std::chrono::steady_clock::now() - start;
    return elapsed.count() / static_cast<double>(count);
}

uint64_t ReadStride(const uint8_t* base, size_t mask, uint64_t count) {
    uint64_t sum = 0;
    size_t at = 0;
    for (uint64_t i = 0; i < count; ++i) {
        sum += base[at];
        at = (at + 4099u * 64u) & mask;
    }
    return sum;
}

void CalibrateThisThread(const char* who, const uint8_t* guestRam, size_t size) {
    constexpr uint64_t kAlu = 100000000;
    auto start = std::chrono::steady_clock::now();
    uint64_t value = 1;
    for (uint64_t i = 0; i < kAlu; ++i) {
        value = value * 3 + 1;
        __asm__ volatile("" : "+r"(value));
    }
    const double alu = NsPer(kAlu, start);

    std::vector<uint8_t> local(32u << 20, 1);
    constexpr uint64_t kLoads = 4000000;
    start = std::chrono::steady_clock::now();
    uint64_t sum = ReadStride(local.data(), local.size() - 1, kLoads);
    const double hostMemory = NsPer(kLoads, start);

    size_t guestSize = size_t{1} << 20;
    while (guestSize * 2 <= size && guestSize < (32u << 20)) {
        guestSize *= 2;
    }
    start = std::chrono::steady_clock::now();
    sum += ReadStride(guestRam, guestSize - 1, kLoads);
    const double guestMemory = NsPer(kLoads, start);
    RT_LOGF("perf", "calibration %s: integer op %.2f ns, host memory load %.1f ns, guest memory load %.1f ns (%llu)\n",
            who, alu, hostMemory, guestMemory, static_cast<unsigned long long>(sum & 1));
}
} // namespace

float MeasureCpuMhz() {
    constexpr uint64_t kOps = 20000000;
    const auto start = std::chrono::steady_clock::now();
    uint64_t value = 1;
    for (uint64_t i = 0; i < kOps; ++i) {
        value = value * 3 + 1;
        __asm__ volatile("" : "+r"(value));
    }
    return static_cast<float>(2000.0 / NsPer(kOps, start));
}


void LogCoreCalibration(const uint8_t* guestRam, size_t size) {
    CalibrateThisThread("main thread", guestRam, size);
    for (int i = 0; i < 5; ++i) {
        std::thread([=] { CalibrateThisThread("new thread", guestRam, size); }).join();
    }
}
} // namespace PerfStats
#endif
