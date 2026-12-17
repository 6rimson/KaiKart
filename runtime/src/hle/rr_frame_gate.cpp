#include "hle/rr_frame_gate.h"

#include "abi_bridge.h"
#include "memory.h"
#include "ppc_runtime.h"

#include <atomic>
#include <cstdlib>
#include <cstring>

#if defined(HBX_SWITCH2)
// Retro Rewind's main loop calls this before each frame. It compares the real clock with the frames
// produced and returns 0 in r25 to run logic without drawing, which is how a slow console keeps full
// game speed. The loop's own result is what skips the draw, so answering "draw" turns skipping off.
//
// The helper's entry moves with each Retro Rewind release (6.13.4: 0x81806904; 6.13.5: 0x818068FC,
// where the old body follows two register moves; 6.14.0: 0x818075A8). Its first three instructions
// are checked before answering, so a build meeting other code runs that code unchanged.
//
// Skipping the helper silences races in 6.14.0: it also keeps the race's timing state up to date,
// and without it every sound stops a second into the race. 6.13.5 never reached the old address, so
// its races always ran the helper. The helper now runs by default; on the console it rarely skips a
// draw. MKW_FRAME_SKIP=0 skips it again, for testing only.

extern "C" void rr_kamek_818075A8(CpuContext* ctx) __attribute__((weak));  // only in Retro Rewind builds
bool VI_HLE_InRaceSection();

namespace {
// On by default: Retro Rewind's own helper decides. MKW_FRAME_SKIP=0 starts with the menu's switch off.
bool FrameSkipDefault() noexcept {
    const char* value = std::getenv("MKW_FRAME_SKIP");
    return value == nullptr || std::strcmp(value, "0") != 0;
}
std::atomic<bool> g_frameSkip{FrameSkipDefault()};
constexpr uint32_t kGateAddress = 0x818075A8u;
// mr r3,r21; mr r4,r25; stwu r1,-40(r1)
constexpr uint32_t kGateWords[] = {0x7EA3AB78u, 0x7F24CB78u, 0x9421FFD8u};
constexpr uint32_t kCr0Mask = 0xF0000000u;
constexpr uint32_t kCr0Greater = 0x40000000u;

bool GateCodeMatches() noexcept {
    static const bool matches = [] {
        for (uint32_t i = 0; i < 3; ++i) {
            if (Memory::Read32(kGateAddress + i * 4) != kGateWords[i]) {
                return false;
            }
        }
        return true;
    }();
    return matches;
}
} // namespace

bool RetroRewindFrameSkip() noexcept { return g_frameSkip.load(std::memory_order_relaxed); }
void SetRetroRewindFrameSkip(bool on) noexcept { g_frameSkip.store(on, std::memory_order_relaxed); }

extern "C" void RetroRewindFrameGate_818075A8(CpuContext* ctx) {
    // Only races: outside them the helper also drives the game's loading and screen changes.
    if (g_frameSkip.load(std::memory_order_relaxed) || !VI_HLE_InRaceSection() || !GateCodeMatches()) {
        if (rr_kamek_818075A8 != nullptr) {
            rr_kamek_818075A8(ctx);
        }
        return;
    }
    ctx->gpr[25] = 1;
    ctx->cr = (ctx->cr & ~kCr0Mask) | kCr0Greater;
}
REGISTER_NATIVE_WRAPPER_AS(0x818075A8, RetroRewindFrameGate_818075A8, "RetroRewindFrameGate");
#endif
