// Retro Rewind's StaticR.rel check, in native code.
//
// At the start of every race Retro Rewind checks that StaticR.rel hasn't been modified: it reads all
// 4.9 MB of it in 32 KB pieces and passes each piece to this CRC32 routine. The routine goes one byte
// at a time and stores the running value back to memory after every byte: about 0.4 s of the wait
// before every race start (a restart too) in translated code. Plain Mario Kart Wii has no such check.
// This does the same arithmetic with the same table from the game's memory, so the check gets the
// same result and passes or fails exactly as before, in a few milliseconds.
//
// The routine is checked word for word before answering; any other code at this address (a later
// Retro Rewind) runs unchanged. The first pieces of each launch are also run through the game's own
// routine and compared: on any difference the game's routine is used from then on.

#include "abi_bridge.h"
#include "memory.h"
#include "ppc_runtime.h"

#include <cstdint>
#include <cstdio>

#if defined(HBX_SWITCH2)
extern "C" void rr_kamek_818703F8(CpuContext* ctx) __attribute__((weak));  // only in Retro Rewind builds

namespace {
constexpr uint32_t kAddress = 0x818703F8u;
constexpr uint32_t kTable = 0x8187DA90u;  // lis r6,0x8188; addi r6,r6,-0x2570
// The routine as Retro Rewind 6.14.3 has it: update *r3 with the r5 bytes at r4.
constexpr uint32_t kCode[] = {
    0x3CC08188u, 0x38C6DA90u, 0x7CA903A6u, 0x2C050000u,  // lis, addi, mtctr r5, cmpwi r5,0
    0x4C810020u,                                          // blelr
    0x80E30000u, 0x88040000u, 0x38840001u, 0x54E5063Eu,  // lwz r7,0(r3); lbz r0,0(r4); addi; clrlwi r5,r7,24
    0x54E7C23Eu, 0x7CA00278u, 0x5400103Au, 0x7C06002Eu,  // srwi r7,r7,8; xor r0,r5,r0; slwi r0,r0,2; lwzx r0,r6,r0
    0x7CE00278u, 0x90030000u, 0x4200FFD8u, 0x4E800020u,  // xor r0,r7,r0; stw r0,0(r3); bdnz; blr
};
constexpr uint32_t kCr0Mask = 0xF0000000u;
constexpr int kCompared = 8;  // pieces run both ways at each launch
int g_compared = 0;
bool g_mismatch = false;

bool CodeMatches() noexcept {
    static const bool matches = [] {
        for (uint32_t i = 0; i < sizeof(kCode) / sizeof(kCode[0]); ++i) {
            if (!Memory::Contains(kAddress + i * 4, 4) || Memory::Read32(kAddress + i * 4) != kCode[i]) {
                return false;
            }
        }
        return true;
    }();
    return matches;
}

void RunOriginal(CpuContext* ctx) {
    if (rr_kamek_818703F8 != nullptr) {
        rr_kamek_818703F8(ctx);
    }
}
} // namespace

extern "C" void RetroRewindStaticCrc_818703F8(CpuContext* ctx) {
    if (g_mismatch || !CodeMatches()) {
        RunOriginal(ctx);
        return;
    }
    const uint32_t state = ctx->gpr[3];
    const uint32_t buffer = ctx->gpr[4];
    const int32_t length = static_cast<int32_t>(ctx->gpr[5]);
    if (length > 0 && (!Memory::Contains(state, 4) || !Memory::Contains(kTable, 256 * 4) ||
                       !Memory::Contains(buffer, static_cast<size_t>(length)))) {
        RunOriginal(ctx);  // let the game's own code meet whatever is wrong
        return;
    }

    // cmpwi r5,0 (with the summary overflow bit), and the registers the routine leaves behind.
    const uint32_t so = (ctx->xer >> 31) & 1u;
    const uint32_t field = (length < 0 ? 8u : length > 0 ? 4u : 2u) | so;
    ctx->cr = (ctx->cr & ~kCr0Mask) | (field << 28);
    ctx->gpr[6] = kTable;
    if (length <= 0) {
        ctx->ctr = static_cast<uint32_t>(length);
        return;
    }

    uint32_t table[256];
    for (uint32_t i = 0; i < 256; ++i) {
        table[i] = Memory::Read32(kTable + i * 4);
    }
    const uint8_t* bytes = Memory::GetPointer(buffer, static_cast<size_t>(length));
    uint32_t crc = Memory::Read32(state);
    uint32_t previous = crc;
    for (int32_t i = 0; i < length; ++i) {
        previous = crc;
        crc = table[(previous ^ bytes[i]) & 0xFFu] ^ (previous >> 8);
    }

    if (g_compared < kCompared && rr_kamek_818703F8 != nullptr) {
        // The game's own routine on the same piece (it leaves the same registers), then compared.
        ++g_compared;
        ctx->gpr[4] = buffer;
        ctx->gpr[5] = static_cast<uint32_t>(length);
        RunOriginal(ctx);
        const bool same = Memory::Read32(state) == crc && ctx->gpr[0] == crc &&
                          ctx->gpr[4] == buffer + static_cast<uint32_t>(length) &&
                          ctx->gpr[5] == (previous & 0xFFu) && ctx->gpr[7] == (previous >> 8) && ctx->ctr == 0;
        if (!same) {
            g_mismatch = true;
            std::fprintf(stderr, "[rr] StaticR check: the native CRC differs from the game's (%08X vs %08X); "
                                 "the game's own routine is used from now on\n", crc, Memory::Read32(state));
        } else if (g_compared == kCompared) {
            std::fprintf(stderr, "[rr] StaticR check: the native CRC matched the game's on %d pieces\n", kCompared);
        }
        return;  // the game's routine has already left its result
    }
    Memory::Write32(state, crc);

    ctx->gpr[0] = crc;
    ctx->gpr[4] = buffer + static_cast<uint32_t>(length);
    ctx->gpr[5] = previous & 0xFFu;
    ctx->gpr[7] = previous >> 8;
    ctx->ctr = 0;
}
REGISTER_NATIVE_WRAPPER_AS(0x818703F8, RetroRewindStaticCrc_818703F8, "RetroRewindStaticCrc");
#endif
