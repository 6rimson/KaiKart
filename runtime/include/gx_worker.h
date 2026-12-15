#pragma once

#include "perf_stats.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

// Dedicated GX thread (Dolphin "dual core"): the game thread records GX HLE calls in order and
// the worker executes them. While active, GX work runs on the worker except inside inline scopes,
// which run on the game thread after the worker has caught up.
namespace GxWorker {

namespace detail {
inline constexpr size_t kAlign = 16;

// Both threads poll these flags. Keep the whole line free of per-command writes.
struct alignas(64) WorkerFlags {
    std::atomic<bool> active{false};
    std::atomic<bool> stop{false};
    std::atomic<bool> abandon{false};
    std::atomic<bool> exited{false};
};
inline constinit WorkerFlags g_flags;
inline constexpr auto& g_active = g_flags.active;
extern std::atomic<bool> g_deferring;
extern std::atomic<bool> g_raceDeferring;
extern constinit thread_local bool t_onWorker;
extern constinit thread_local int t_inlineDepth;

void* Reserve(size_t payloadSize, void (*run)(void*));
void Commit();
} // namespace detail

// Starts the worker unless [video] gx_worker disables it. Call once Aurora is up.
void Start();
void Stop();
// Stops without running queued work; bounded, for fatal exits.
void Abandon();

inline bool Active() noexcept { return detail::g_active.load(std::memory_order_relaxed); }
inline bool OnWorker() noexcept { return detail::t_onWorker; }
// True when a GX entry point on this thread must be recorded instead of executed.
inline bool ShouldDefer() noexcept {
    return Active() && detail::g_deferring.load(std::memory_order_relaxed) && !detail::t_onWorker &&
           detail::t_inlineDepth == 0;
}

template <typename F>
void Submit(F&& fn) {
    using Fn = std::decay_t<F>;
    static_assert(alignof(Fn) <= detail::kAlign, "over-aligned GX command");
    void* storage = detail::Reserve(sizeof(Fn), [](void* p) {
        struct Destroy {
            Fn* f;
            ~Destroy() { f->~Fn(); }
        } guard{static_cast<Fn*>(p)};
        (*guard.f)();
    });
    new (storage) Fn(std::forward<F>(fn));
    detail::Commit();
}

// Records fn when deferring, otherwise runs it now. Read call-time guest memory before calling.
template <typename F>
void Run(F&& fn) {
    if (ShouldDefer()) {
        Submit(std::forward<F>(fn));
    } else {
        fn();
    }
}

// Gather-pipe writes, coalesced into one record per run of consecutive writes and replayed
// with their original sizes.
void FifoWrite(uint32_t value, uint32_t sizeBytes);
void FifoBurst(const uint8_t* data, uint32_t sizeBytes);

// Called about every millisecond while the game thread waits in Sync.
void SetWaitCallback(void (*callback)());

// Blocks until every recorded command has executed; MKW_PERF_STATS attributes the wait to site.
void Sync(PerfStats::WaitSite site = PerfStats::WaitSite::Other);

// Totals since the last call, for the perf log.
struct Stats {
    uint64_t records = 0;
    uint64_t ringBytes = 0;
    uint64_t fifoWrites = 0;
    uint64_t syncs = 0;
    uint64_t replayUs = 0;
};
Stats TakeStats();

// While off, GX entry points run on the game thread and the worker sits idle. Call between frames.
// Replays read guest memory late, which breaks art that menus rewrite as they draw it.
void SetDeferring(bool deferring);
// The Minus menu's race switch: whether SetDeferring is used during races at all.
inline bool Deferring() noexcept { return detail::g_deferring.load(std::memory_order_relaxed); }
inline bool RaceDeferring() noexcept { return detail::g_raceDeferring.load(std::memory_order_relaxed); }
inline void SetRaceDeferring(bool on) noexcept { detail::g_raceDeferring.store(on, std::memory_order_relaxed); }

// GX entry points run inline on the game thread while inside (after a Sync), for work whose
// results the guest needs immediately.
void BeginInline(PerfStats::WaitSite site = PerfStats::WaitSite::Other);
void EndInline();

class InlineScope {
public:
    explicit InlineScope(PerfStats::WaitSite site = PerfStats::WaitSite::Other) : m_skip(false) {
        BeginInline(site);
    }
    // skip: run nothing inline and leave the worker as it is.
    explicit InlineScope(bool skip) : m_skip(skip) {
        if (!m_skip) BeginInline(PerfStats::WaitSite::Other);
    }
    ~InlineScope() {
        if (!m_skip) EndInline();
    }
    InlineScope(const InlineScope&) = delete;
    InlineScope& operator=(const InlineScope&) = delete;

private:
    bool m_skip;
};

} // namespace GxWorker

// Records the enclosing call for the GX worker and returns, or falls through when it should run
// here (worker thread, inline scope, worker disabled).
#define GX_DEFER_CALL(fn, ...)                                                                     \
    do {                                                                                           \
        if (GxWorker::ShouldDefer()) {                                                             \
            GxWorker::Submit([=] { fn(__VA_ARGS__); });                                            \
            return;                                                                                \
        }                                                                                          \
    } while (false)

#define GX_DEFER_CALL0(fn)                                                                         \
    do {                                                                                           \
        if (GxWorker::ShouldDefer()) {                                                             \
            GxWorker::Submit([] { fn(); });                                                        \
            return;                                                                                \
        }                                                                                          \
    } while (false)

// Runs the rest of the enclosing function on this thread once the worker has caught up. Takes an
// optional PerfStats::WaitSite for the catch-up wait.
#define GX_SYNC_INLINE(...) GxWorker::InlineScope gxInlineScope_{__VA_ARGS__}
#define GX_SYNC_INLINE_UNLESS(skip) GxWorker::InlineScope gxInlineScope_{skip}
