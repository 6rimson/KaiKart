// DVDConvertPathToEntrynum in native code.
//
// The SDK's lookup of a disc path: walk the file table one directory level at a time, comparing each
// name without regard to case. Retro Rewind calls it thousands of times when a race starts (a restart
// too), on a file table much larger than the plain game's: walking it name by name took about half a
// second of the freeze before the race, even in native code. So each folder's names are indexed once,
// folded with the game's own case table, keeping the first entry the walk would find (and the first
// folder, for a path that goes on). The rules are the game's: "." and "..", files skipped while
// looking for a folder. Every answer is checked against the name in memory, and the table the index
// was built from is compared with the live one every few lookups (rebuilt if it changed), so it
// returns what the game's code returns. It only reads; any surprise hands the call back to the game.
//
// Checked word for word against the PAL routine before answering. Short (8.3) names only, the game's
// own code: it reports names that break them.

#include "abi_bridge.h"
#include "guest_function_imports.h"
#include "memory.h"
#include "ppc_runtime.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace {
constexpr uint32_t kAddress = 0x8015DF4Cu;
// stwu r1,-48(r1) ... lwz r29,-0x65D8(r13) ... lis r31,0x8027; addi r31,r31,0x1148; lis r30,0x8029; lbz r0,0(r26)
constexpr uint32_t kHead[] = {0x9421FFD0u, 0x7C0802A6u, 0x90010034u, 0x39610030u, 0x4BEC3639u, 0x7C7A1B78u,
                              0x3FE08027u, 0x83AD9A28u, 0x7F5CD378u, 0x3BFF1148u, 0x3FC08029u, 0x881A0000u};
// The directory walk: lwz r8,-0x65C0(r13) (the table), lwz r4,-0x65C4(r13) (its names), lwz r12,0x38(r31)
constexpr uint32_t kWalkAddress = 0x8015E0ECu;
constexpr uint32_t kWalk[] = {0x88780000u, 0x1C1D000Cu, 0x810D9A40u, 0x7D3AC050u, 0x7C660774u, 0x808D9A3Cu,
                              0x7CA600D0u, 0x7C680214u, 0x819F0038u, 0x7CA03378u, 0x80A30008u, 0x54000FFEu};
constexpr int32_t kCurrentDir = -0x65D8;   // r13-relative
constexpr int32_t kFstStart = -0x65C0;
constexpr int32_t kFstStrings = -0x65C4;
constexpr int32_t kLongNames = -0x7348;
constexpr uint32_t kLocale = 0x80271148u;  // its +0x38 points at the ctype data, whose +0x10 is the lower-case table
constexpr uint32_t kMaxName = 1024;

bool CodeMatches() noexcept {
    static const bool matches = [] {
        for (uint32_t i = 0; i < sizeof(kHead) / 4; ++i) {
            if (!Memory::Contains(kAddress + i * 4, 4) || Memory::Read32(kAddress + i * 4) != kHead[i]) return false;
        }
        for (uint32_t i = 0; i < sizeof(kWalk) / 4; ++i) {
            if (!Memory::Contains(kWalkAddress + i * 4, 4) || Memory::Read32(kWalkAddress + i * 4) != kWalk[i]) {
                return false;
            }
        }
        return true;
    }();
    return matches;
}

int32_t SignedByte(uint32_t address) { return static_cast<int8_t>(Memory::Read8(address)); }

// A name as the game compares it: each letter through the case table (negative chars stay as they are).
using FoldedName = std::u16string;
char16_t FoldChar(const uint8_t* lower, int32_t c) {
    return c < 0 ? static_cast<char16_t>(0x100 | (c & 0xFF)) : static_cast<char16_t>(lower[c]);
}

constexpr uint32_t kNone = 0xFFFFFFFFu;
constexpr uint32_t kCheckEvery = 32;  // lookups between full comparisons of the table

struct Index {
    uint32_t fst = 0, strings = 0, entries = 0, lowerAddress = 0;
    std::vector<uint8_t> table, names;  // the copies it was built from
    uint8_t lower[256] = {};
    struct Hit {
        uint32_t any = kNone;  // the first entry of that name in the folder
        uint32_t dir = kNone;  // the first folder of that name
    };
    std::unordered_map<std::u16string, Hit> byName;  // key: the folder's index (2 chars), then the name
    uint32_t sinceCheck = 0;
    bool valid = false;
};

std::mutex g_lock;
Index g_index;

uint32_t Word(const uint8_t* table, uint32_t index, uint32_t field) {
    const uint8_t* p = table + size_t{index} * 12 + field;
    return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3];
}

std::u16string Key(uint32_t dir, const char16_t* name, size_t length) {
    std::u16string key;
    key.reserve(length + 2);
    key.push_back(static_cast<char16_t>(dir >> 16));
    key.push_back(static_cast<char16_t>(dir & 0xFFFF));
    key.append(name, length);
    return key;
}

// The table, its names and the case table as the game has them now, or false if they can't be read.
bool Snapshot(uint32_t r13, uint32_t& fst, uint32_t& strings, uint32_t& entries, uint32_t& lowerAddress) {
    fst = Memory::Read32(r13 + kFstStart);
    strings = Memory::Read32(r13 + kFstStrings);
    if (!Memory::Contains(fst, 12)) return false;
    entries = Memory::Read32(fst + 8);  // the root's "next": every entry
    if (entries == 0 || entries > (64u << 20) / 12 || !Memory::Contains(fst, size_t{entries} * 12)) return false;
    const uint32_t ctype = Memory::Contains(kLocale + 0x38, 4) ? Memory::Read32(kLocale + 0x38) : 0;
    lowerAddress = Memory::Contains(ctype + 0x10, 4) ? Memory::Read32(ctype + 0x10) : 0;
    return Memory::Contains(lowerAddress, 256);
}

bool Build(Index& index, uint32_t fst, uint32_t strings, uint32_t entries, uint32_t lowerAddress) {
    const auto started = std::chrono::steady_clock::now();
    index = Index{};
    index.fst = fst;
    index.strings = strings;
    index.entries = entries;
    index.lowerAddress = lowerAddress;
    const uint8_t* table = Memory::GetPointer(fst, size_t{entries} * 12);
    index.table.assign(table, table + size_t{entries} * 12);
    std::memcpy(index.lower, Memory::GetPointer(lowerAddress, 256), 256);

    // Every name the table uses, as one block from the start of the names to the end of the last one.
    uint32_t namesEnd = 0;
    for (uint32_t i = 0; i < entries; ++i) {
        const uint32_t at = Word(table, i, 0) & 0x00FFFFFFu;
        uint32_t length = 0;
        while (true) {
            if (!Memory::Contains(strings + at + length, 1)) return false;
            if (Memory::Read8(strings + at + length) == 0) break;
            if (++length > kMaxName) return false;
        }
        namesEnd = std::max(namesEnd, at + length + 1);
    }
    if (!Memory::Contains(strings, namesEnd)) return false;
    const uint8_t* names = Memory::GetPointer(strings, namesEnd);
    index.names.assign(names, names + namesEnd);

    // Each folder's children in the order the game's walk visits them: a folder's contents are
    // stepped over through its "next".
    size_t visits = 0;
    std::u16string folded;
    for (uint32_t dir = 0; dir < entries; ++dir) {
        if (dir != 0 && (Word(table, dir, 0) & 0xFF000000u) == 0) continue;
        const uint32_t end = Word(table, dir, 8);
        if (end > entries) return false;
        for (uint32_t i = dir + 1; i < end;) {
            if (++visits > size_t{entries} * 4) return false;  // not a table the walk could finish either
            const uint32_t w0 = Word(table, i, 0);
            const bool isDir = (w0 & 0xFF000000u) != 0;
            folded.clear();
            for (const uint8_t* c = names + (w0 & 0x00FFFFFFu); *c != 0; ++c) {
                folded.push_back(FoldChar(index.lower, static_cast<int8_t>(*c)));
            }
            Index::Hit& hit = index.byName[Key(dir, folded.data(), folded.size())];
            if (hit.any == kNone) hit.any = i;
            if (isDir && hit.dir == kNone) hit.dir = i;
            const uint32_t next = isDir ? Word(table, i, 8) : i + 1;
            if (next <= i) return false;
            i = next;
        }
    }
    index.valid = true;
    const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    std::fprintf(stderr, "[dvd] path index: %u entries, %zu names, built in %.1f ms\n", entries, index.byName.size(), ms);
    return true;
}

// The index for the table the game has now: rebuilt when the table moved or changed.
Index* Current(uint32_t r13) {
    uint32_t fst, strings, entries, lowerAddress;
    if (!Snapshot(r13, fst, strings, entries, lowerAddress)) return nullptr;
    Index& index = g_index;
    bool same = index.valid && index.fst == fst && index.strings == strings && index.entries == entries &&
                index.lowerAddress == lowerAddress &&
                std::memcmp(index.lower, Memory::GetPointer(lowerAddress, 256), 256) == 0;
    if (same && ++index.sinceCheck >= kCheckEvery) {
        index.sinceCheck = 0;
        same = std::memcmp(index.table.data(), Memory::GetPointer(fst, index.table.size()), index.table.size()) == 0 &&
               Memory::Contains(strings, index.names.size()) &&
               std::memcmp(index.names.data(), Memory::GetPointer(strings, index.names.size()), index.names.size()) == 0;
    }
    if (!same) {
        // A table that couldn't be indexed is tried again only now and then: the game's code answers.
        static uint32_t s_failedFst = 0, s_failedStrings = 0, s_failedEntries = 0, s_skipped = 0;
        if (fst == s_failedFst && strings == s_failedStrings && entries == s_failedEntries && ++s_skipped % 1024 != 0) {
            return nullptr;
        }
        if (!Build(index, fst, strings, entries, lowerAddress)) {
            index.valid = false;
            s_failedFst = fst;
            s_failedStrings = strings;
            s_failedEntries = entries;
            if (s_skipped == 0) {
                std::fprintf(stderr, "[dvd] path index: this file table can't be indexed; the game's lookup is used\n");
            }
            return nullptr;
        }
    }
    return &index;
}

// The walk, answered from the index, or nothing when anything is out of the ordinary: the game's
// code then answers.
std::optional<int32_t> Lookup(uint32_t r13, uint32_t path) {
    std::lock_guard<std::mutex> guard(g_lock);
    Index* index = Current(r13);
    if (index == nullptr) return std::nullopt;
    const uint8_t* table = index->table.data();
    const uint32_t entries = index->entries;

    uint32_t dir = Memory::Read32(r13 + kCurrentDir);
    uint32_t p = path;
    char16_t name[kMaxName];
    for (;;) {
        if (dir >= entries) return std::nullopt;
        const int32_t c0 = SignedByte(p);
        if (c0 == 0) return static_cast<int32_t>(dir);
        if (c0 == '/') {
            dir = 0;
            ++p;
            continue;
        }
        if (c0 == '.') {
            const int32_t c1 = SignedByte(p + 1);
            if (c1 == '.') {
                const int32_t c2 = SignedByte(p + 2);
                if (c2 == '/') {
                    dir = Word(table, dir, 4);
                    p += 3;
                    continue;
                }
                if (c2 == 0) return static_cast<int32_t>(Word(table, dir, 4));
            } else if (c1 == '/') {
                p += 2;
                continue;
            } else if (c1 == 0) {
                return static_cast<int32_t>(dir);
            }
        }
        // One level of the path, up to the next '/' or the end, folded as the game folds it.
        uint32_t length = 0;
        int32_t c = 0;
        while ((c = SignedByte(p + length)) != 0 && c != '/') {
            if (length == kMaxName) return std::nullopt;
            name[length++] = FoldChar(index->lower, c);
        }
        const bool wantDir = c != 0;
        if (dir != 0 && (Word(table, dir, 0) & 0xFF000000u) == 0) return std::nullopt;  // a file as a folder

        const auto found = index->byName.find(Key(dir, name, length));
        const uint32_t i = found == index->byName.end() ? kNone : wantDir ? found->second.dir : found->second.any;
        if (i == kNone) return -1;
        // The answer, checked against the entry and name the game has for it now.
        const uint32_t liveWord = Memory::Read32(index->fst + i * 12);
        if (liveWord != Word(table, i, 0)) return std::nullopt;
        const uint32_t entryName = index->strings + (liveWord & 0x00FFFFFFu);
        for (uint32_t k = 0; k <= length; ++k) {
            const int32_t s = SignedByte(entryName + k);
            if (k == length ? s != 0 : (s == 0 || FoldChar(index->lower, s) != name[k])) return std::nullopt;
        }
        if (!wantDir) return static_cast<int32_t>(i);
        dir = i;
        p += length + 1;
    }
}
} // namespace

extern "C" void DVDConvertPathToEntrynum_8015df4c(CpuContext* ctx) {
    const uint32_t r13 = ctx->gpr[13];
    if (CodeMatches() && Memory::Contains(r13 + kLongNames, 4) && Memory::Read32(r13 + kLongNames) != 0 &&
        Memory::Contains(r13 + kCurrentDir, 4) && Memory::Contains(r13 + kFstStart, 4) &&
        Memory::Contains(r13 + kFstStrings, 4)) {
        try {
            if (const std::optional<int32_t> entry = Lookup(r13, ctx->gpr[3])) {
                ctx->gpr[3] = static_cast<uint32_t>(*entry);
                return;
            }
        } catch (const Memory::AccessViolation&) {
            // an unreadable path or table: the game's own code meets it
        }
    }
    MKW_GUEST_NEXT(8015DF4C)(ctx);
}
REGISTER_NATIVE_WRAPPER_AS(0x8015DF4C, DVDConvertPathToEntrynum_8015df4c, "DVDConvertPathToEntrynum_8015df4c");
