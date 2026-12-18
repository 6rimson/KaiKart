// More room for the game's sound effects, for custom sound archives.
//
// The audio manager creates its sound heap once, in EGG::SimpleAudioMgr::Initialize, inside a
// 6 MB heap made just for it. Sound groups load into it, the race's sound effects (group 14:
// countdown, drifts, boosts, items) among them. Retro Rewind 6.14.3 reserves two more streams (its
// star and mega music) in the same heap, and a custom revo_kart.brsar whose race effects are bigger
// than the stock 2 MB no longer fits: the group fails to load without an error, and races lose
// every sound effect while music and voices still play. So both heaps grow by about 2 MB, each only
// when the heap it comes from can spare it; otherwise they stay as the game made them.

#include "abi_bridge.h"
#include "guest_abi/guest_region.h"
#include "guest_function_imports.h"
#include "memory.h"
#include "ppc_runtime.h"
#include "runtime_log.h"

#include <cstdint>

namespace {
constexpr uint32_t kWantedExtra = 2u << 20;
constexpr uint32_t kMinimumExtra = 768u << 10;  // Retro Rewind 6.14.3 with a big custom brsar is 0.66 MB short
constexpr uint32_t kParentMargin = 256u << 10;  // left in the parent heap for whatever comes next
constexpr uint32_t kArgParentHeap = 0x00;       // EGG::Heap*
constexpr uint32_t kArgHeapSize = 0x1C;         // read as "lwz r5,0x1c(arg)" before CreateSoundHeap
constexpr uint32_t kExpHeapSignature = 0x45585048u;  // "EXPH"

// The largest block the parent heap can still give, or 0 when it can't be read.
uint32_t ParentAllocatable(CpuContext* ctx, uint32_t parent) {
    if (!Memory::Contains(parent + 0x10, 4)) return 0;
    const uint32_t rvl = Memory::Read32(parent + 0x10);  // EGG::Heap::rvlHeap
    if (!Memory::Contains(rvl, 4) || Memory::Read32(rvl) != kExpHeapSignature) return 0;
    const uint32_t saved3 = ctx->gpr[3], saved4 = ctx->gpr[4];
    ctx->gpr[3] = rvl;
    ctx->gpr[4] = 0x20;
    MKW_GUEST_FUNC(80199180)(ctx);  // MEMGetAllocatableSizeForExpHeapEx
    const uint32_t allocatable = ctx->gpr[3];
    ctx->gpr[3] = saved3;
    ctx->gpr[4] = saved4;
    return allocatable;
}
}  // namespace

// The heap the sound heap lives in. Each scene's audio setup (the same code in every scene class;
// PAL 0x80542AE0 is the first) calls Audio::Manager::CreateInstance, then creates an ExpHeap of
// (audio heap size + 0x100) from its parent, reading the size from a global (PAL 0x808A1FA8,
// 6 MB) with "lis r4,hi" at +0x28 and "lwz r4,lo(r4)" at +0x34. That heap is all the sound heap
// can use, so it grows first, by as much as the scene's parent heap can spare.
namespace {
constexpr uint32_t kStockAudioHeap = 0x600000u;
constexpr uint32_t kParentGrowth = kWantedExtra + kParentMargin + (256u << 10);
uint32_t g_audioHeapSizeAddress = 0;

uint32_t AudioHeapSizeAddress() {
    if (g_audioHeapSizeAddress != 0) return g_audioHeapSizeAddress;
    const uint32_t code = MKW_GADDR(80542AE0);
    const uint32_t hi = Memory::Read32(code + 0x28), lo = Memory::Read32(code + 0x34);
    if ((hi & 0xFFFF0000u) != 0x3C800000u || (lo & 0xFFFF0000u) != 0x80840000u) return 0;
    const uint32_t address = ((hi & 0xFFFFu) << 16) + static_cast<uint32_t>(static_cast<int16_t>(lo & 0xFFFFu));
    const uint32_t value = Memory::Read32(address);
    if (value != kStockAudioHeap && value != kStockAudioHeap + kParentGrowth) return 0;
    g_audioHeapSizeAddress = address;
    return address;
}
}  // namespace

// Audio::Manager::CreateInstance(), called with the scene still in r31.
extern "C" void Audio_Manager_CreateInstance_80716e2c(CpuContext* ctx) {
    const uint32_t address = AudioHeapSizeAddress();
    if (address != 0) {
        const uint32_t scene = ctx->gpr[31];
        const uint32_t parent = Memory::Contains(scene + 0x34, 4) ? Memory::Read32(scene + 0x34) : 0;
        const uint32_t allocatable = ParentAllocatable(ctx, parent);
        const bool room = allocatable >= kStockAudioHeap + 0x100 + kParentGrowth + (1u << 20);
        Memory::Write32(address, room ? kStockAudioHeap + kParentGrowth : kStockAudioHeap);
        RT_LOGF("sound", "audio heap: scene parent can give %.2f MB, audio heap %.2f MB\n", allocatable / 1048576.0,
                (room ? kStockAudioHeap + kParentGrowth : kStockAudioHeap) / 1048576.0);
    } else {
        RT_LOGF("sound", "audio heap: size global not found, left as it is\n");
    }
    MKW_GUEST_NEXT(80716E2C)(ctx);
}
REGISTER_NATIVE_WRAPPER_AS(0x80716E2C, Audio_Manager_CreateInstance_80716e2c, "Audio_Manager_CreateInstance_80716e2c");

// EGG::SimpleAudioMgr::Initialize(this, arg): grows the heap only by what its parent can spare.
extern "C" void EGG_SimpleAudioMgr_Initialize_8021347c(CpuContext* ctx) {
    const uint32_t arg = ctx->gpr[4];
    uint32_t size = 0, allocatable = 0, extra = 0;
    if (Memory::Contains(arg, kArgHeapSize + 4)) {
        size = Memory::Read32(arg + kArgHeapSize);
        allocatable = ParentAllocatable(ctx, Memory::Read32(arg + kArgParentHeap));
        if (size >= (1u << 20) && size <= (32u << 20) && allocatable > size + kParentMargin) {
            extra = allocatable - size - kParentMargin;
            if (extra > kWantedExtra) extra = kWantedExtra;
            if (extra < kMinimumExtra) extra = 0;
            extra &= ~0x1Fu;
        }
        if (extra != 0) Memory::Write32(arg + kArgHeapSize, size + extra);
    }
    RT_LOGF("sound", "sound heap: game asks for %.2f MB, parent can give %.2f MB, %.2f MB more given\n",
            size / 1048576.0, allocatable / 1048576.0, extra / 1048576.0);
    MKW_GUEST_NEXT(8021347C)(ctx);
}
REGISTER_NATIVE_WRAPPER_AS(0x8021347C, EGG_SimpleAudioMgr_Initialize_8021347c, "EGG_SimpleAudioMgr_Initialize_8021347c");
