#pragma once

#include "isa/big_endian.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace DvdFstContract {

struct RegisteredFile {
    std::filesystem::path hostPath;
    std::string dvdPath;
    uint32_t size = 0;
    uint32_t discOffsetWords = 0;
};

struct IndexedEntry {
    std::filesystem::path hostPath;
    std::string dvdPath;
    uint32_t size = 0;
    uint32_t discOffsetWords = 0;
    uint32_t parentIndex = 0;
    uint32_t subtreeEnd = 0;
    bool isDirectory = false;
};

struct Image {
    std::vector<IndexedEntry> entries;
    std::map<std::string, int32_t> pathToEntry;
    std::vector<uint8_t> bytes;
};

struct GuestPlacement {
    uint32_t address = 0;
    uint32_t reservedArenaHi = 0;
};

inline std::string CanonicalizePath(const std::string& input) {
    std::string path = input;
    std::replace(path.begin(), path.end(), '\\', '/');

    std::vector<std::string> components;
    size_t cursor = 0;
    while (cursor < path.size()) {
        while (cursor < path.size() && path[cursor] == '/') {
            ++cursor;
        }
        const size_t start = cursor;
        while (cursor < path.size() && path[cursor] != '/') {
            ++cursor;
        }
        if (start == cursor) {
            continue;
        }

        std::string component = path.substr(start, cursor - start);
        if (component == ".") {
            continue;
        }
        if (component == "..") {
            if (!components.empty()) {
                components.pop_back();
            }
            continue;
        }
        components.push_back(std::move(component));
    }

    std::string canonical = "/";
    for (size_t i = 0; i < components.size(); ++i) {
        if (i != 0) {
            canonical.push_back('/');
        }
        canonical += components[i];
    }
    return canonical;
}

inline std::string NormalizeLookupPath(const std::string& input) {
    std::string path = CanonicalizePath(input);
    std::transform(path.begin(), path.end(), path.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return path;
}

namespace Detail {

struct TreeNode {
    std::string name;
    std::map<std::string, std::unique_ptr<TreeNode>> children;
    std::optional<RegisteredFile> file;
};

inline std::vector<std::string> Components(const std::string& canonicalPath) {
    std::vector<std::string> result;
    size_t cursor = canonicalPath == "/" ? canonicalPath.size() : 1;
    while (cursor < canonicalPath.size()) {
        const size_t slash = canonicalPath.find('/', cursor);
        const size_t end = slash == std::string::npos ? canonicalPath.size() : slash;
        result.push_back(canonicalPath.substr(cursor, end - cursor));
        cursor = end + 1;
    }
    return result;
}

inline std::string Lowercase(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

inline uint32_t EmitTree(const TreeNode& directory,
                         uint32_t directoryIndex,
                         const std::string& directoryPath,
                         Image& image,
                         std::vector<std::string>& names) {
    for (const auto& [lookupName, childPointer] : directory.children) {
        (void)lookupName;
        const TreeNode& child = *childPointer;
        const std::string childPath = directoryPath == "/"
            ? "/" + child.name
            : directoryPath + "/" + child.name;
        const uint32_t index = static_cast<uint32_t>(image.entries.size());

        if (!child.children.empty()) {
            if (child.file.has_value()) {
                throw std::runtime_error("DVD FST path is both a file and a directory: " + childPath);
            }
            image.entries.push_back({{}, childPath, 0, 0, directoryIndex, 0, true});
            names.push_back(child.name);
            image.pathToEntry.emplace(NormalizeLookupPath(childPath), static_cast<int32_t>(index));
            image.entries[index].subtreeEnd = EmitTree(child, index, childPath, image, names);
            continue;
        }

        if (!child.file.has_value()) {
            throw std::runtime_error("DVD FST contains an empty implicit node: " + childPath);
        }
        const RegisteredFile& file = *child.file;
        image.entries.push_back({file.hostPath, childPath, file.size, file.discOffsetWords,
                                 directoryIndex, index + 1, false});
        names.push_back(child.name);
        image.pathToEntry.emplace(NormalizeLookupPath(childPath), static_cast<int32_t>(index));
    }
    return static_cast<uint32_t>(image.entries.size());
}

} // namespace Detail

inline Image BuildImage(const std::vector<RegisteredFile>& registrations) {
    // Overlay scanning deliberately registers later mappings last. Collapse those
    // mappings before assigning FST indices so one guest path has one stable entry.
    std::map<std::string, RegisteredFile> filesByPath;
    for (RegisteredFile file : registrations) {
        file.dvdPath = CanonicalizePath(file.dvdPath);
        if (file.dvdPath == "/") {
            throw std::runtime_error("DVD FST cannot register the root as a file");
        }
        filesByPath[NormalizeLookupPath(file.dvdPath)] = std::move(file);
    }

    Detail::TreeNode root;
    for (const auto& [lookupPath, file] : filesByPath) {
        (void)lookupPath;
        Detail::TreeNode* node = &root;
        const std::vector<std::string> components = Detail::Components(file.dvdPath);
        for (const std::string& component : components) {
            const std::string key = Detail::Lowercase(component);
            auto& child = node->children[key];
            if (!child) {
                child = std::make_unique<Detail::TreeNode>();
                child->name = component;
            }
            node = child.get();
        }
        node->name = components.back();
        node->file = file;
    }

    Image image;
    image.entries.push_back({{}, "/", 0, 0, 0, 0, true});
    image.pathToEntry.emplace("/", 0);
    std::vector<std::string> names(1);
    image.entries[0].subtreeEnd = Detail::EmitTree(root, 0, "/", image, names);

    if (image.entries.size() > std::numeric_limits<uint32_t>::max() / 12u) {
        throw std::runtime_error("DVD FST contains too many entries");
    }

    const size_t entriesSize = image.entries.size() * 12u;
    std::vector<uint8_t> stringTable(1, 0);
    std::vector<uint32_t> nameOffsets(image.entries.size(), 0);
    for (size_t i = 1; i < names.size(); ++i) {
        if (stringTable.size() > 0x00FFFFFFu) {
            throw std::runtime_error("DVD FST name table exceeds the Wii 24-bit offset limit");
        }
        nameOffsets[i] = static_cast<uint32_t>(stringTable.size());
        stringTable.insert(stringTable.end(), names[i].begin(), names[i].end());
        stringTable.push_back(0);
    }

    image.bytes.assign(entriesSize + stringTable.size(), 0);
    for (size_t i = 0; i < image.entries.size(); ++i) {
        const IndexedEntry& entry = image.entries[i];
        const uint32_t typeAndName = (entry.isDirectory ? 0x01000000u : 0u) | nameOffsets[i];
        const uint32_t word1 = entry.isDirectory ? entry.parentIndex : entry.discOffsetWords;
        const uint32_t word2 = entry.isDirectory ? entry.subtreeEnd : entry.size;
        BigEndian::Write32(image.bytes.data(), i * 12u + 0u, typeAndName);
        BigEndian::Write32(image.bytes.data(), i * 12u + 4u, word1);
        BigEndian::Write32(image.bytes.data(), i * 12u + 8u, word2);
    }
    std::copy(stringTable.begin(), stringTable.end(), image.bytes.begin() + entriesSize);
    return image;
}

inline std::optional<GuestPlacement> ReserveBelowArena(uint32_t arenaLo,
                                                        uint32_t arenaHi,
                                                        size_t byteCount) {
    constexpr uint32_t kAlignment = 32;
    if (byteCount == 0 || byteCount > std::numeric_limits<uint32_t>::max() || arenaHi <= arenaLo) {
        return std::nullopt;
    }
    const uint32_t size = static_cast<uint32_t>(byteCount);
    if (size > arenaHi - arenaLo) {
        return std::nullopt;
    }
    const uint32_t unaligned = arenaHi - size;
    const uint32_t address = unaligned & ~(kAlignment - 1u);
    if (address < arenaLo || static_cast<uint64_t>(address) + size > arenaHi) {
        return std::nullopt;
    }
    return GuestPlacement{address, address};
}

} // namespace DvdFstContract

namespace DvdReadContract {

inline constexpr int32_t kInterruptTransferComplete = 1;
inline constexpr int32_t kInterruptDriveError = 2;

struct LowReadCompletion {
    int32_t returnValue;
    int32_t callbackResult;
};

inline constexpr LowReadCompletion CompletionFor(bool succeeded) noexcept {
    return succeeded ? LowReadCompletion{1, kInterruptTransferComplete}
                     : LowReadCompletion{0, kInterruptDriveError};
}

enum class HostReadFailure : uint8_t {
    None,
    MissingFile,
    BadOffset,
    ShortRead,
};

inline constexpr const char* Describe(HostReadFailure failure) noexcept {
    switch (failure) {
    case HostReadFailure::None:
        return "no error";
    case HostReadFailure::MissingFile:
        return "host file is missing or cannot be opened";
    case HostReadFailure::BadOffset:
        return "read offset is outside the host file";
    case HostReadFailure::ShortRead:
        return "host file did not contain the complete requested range";
    }
    return "unknown host read error";
}

// Read into private storage first and publish it only after the complete host
// range has been obtained. Callers can therefore leave a guest DMA destination
// untouched for every failure, including a host file truncated after indexing.
#if defined(MKW_KAIHEN)
// kaiHEN: game files on the microSD card. Opening one takes about 60 ms, and the card reads about
// 16 MB/s, so the menu videos (THP), read straight through a few MB at a time, cost the game
// 75-200 ms every half second: all its threads wait on a disc read. So:
// - the last few game files stay open, with their size;
// - a file read straight through (a read that starts where the last one ended) gets its next
//   piece read ahead by a background thread, and the game's next read takes it from memory;
// - recent reads stay in memory (up to kMaxCached), so the next race start, which asks for the same
//   pieces again (Retro Rewind's sound groups and voices, about 8 MB of scattered reads), doesn't wait
//   on the card or open a file. Music streams and videos, read straight through and only once,
//   aren't kept;
// - music that will come next is opened ahead by the background thread (PreOpenNextMusic): a race's
//   final-lap music when its normal music starts, the finish fanfares, then the results music. Opening
//   it when the game asks cost a hitch at lap 3 and at the finish. Its first kHeadBytes are read too:
//   a stream's start is about ten reads in a row, 45 ms on the card. These stay open (pinned) until used.
// The disc's files never change while the game runs.
namespace OpenGameFiles {
inline constexpr size_t kMaxOpen = 8;  // card handles are few on purpose: past a limit the console froze (HBLauncher)
// A read of up to 8 MB is kept: Retro Rewind reads 7.5 MB of its sound archive in one go at each
// "Next race". The total stays 64 MB: the free memory can't be read here (malloc is mimalloc, built in
// without its statistics), so it isn't raised blind.
inline constexpr uint64_t kMaxCached = 64ull * 1024 * 1024;
inline constexpr uint32_t kMaxCachedRead = 8u * 1024 * 1024;
inline constexpr size_t kBufferBytes = 64 * 1024;
inline constexpr uint64_t kMinAhead = 256 * 1024;
inline constexpr uint64_t kMaxAhead = 8 * 1024 * 1024;

struct File {
    std::string path;
    std::FILE* file = nullptr;
    uint64_t size = 0;
    uint64_t lastUse = 0;
    uint64_t lastEnd = UINT64_MAX;  // where the last read ended
    bool pinned = false;            // opened ahead and not read yet: closed last
    std::vector<uint8_t> head;      // the file's start, read ahead with it
};
inline constexpr size_t kMaxPinned = 4;
inline constexpr uint64_t kHeadBytes = 1024 * 1024;

// One piece being read ahead, or read: for the file that is being read straight through.
struct Ahead {
    enum class State { Empty, Wanted, Reading, Ready } state = State::Empty;
    std::string path;
    uint64_t offset = 0;
    uint64_t length = 0;
    std::vector<uint8_t> data;
};

// Recent reads, the least recently used first out.
struct Cached {
    std::string key;
    std::vector<uint8_t> data;
};

struct Shared {
    std::mutex lock;
    std::condition_variable changed;
    std::vector<File> files;
    std::vector<std::string> preOpen;  // paths for the background thread to open
    std::list<Cached> cached;  // most recently used at the front
    std::unordered_map<std::string, std::list<Cached>::iterator> cachedByKey;
    uint64_t cachedBytes = 0;
    struct {
        uint64_t hits = 0, hitBytes = 0, misses = 0, dropped = 0, nextStep = 0;
        std::chrono::steady_clock::time_point lastLog{};
        uint64_t loggedHits = 0, loggedMisses = 0;
    } stats;
    Ahead ahead;
    bool workerStarted = false;
    bool workerStop = false;     // StopWorker: the worker ends
    bool workerRunning = false;  // until it has
    bool preOpenStarted = false;   // the thread that opens files ahead (PreOpenWorker)
    bool preOpenRunning = false;
};

inline Shared& State() {
    static Shared shared;
    return shared;
}

inline std::FILE* OpenBuffered(const std::string& path, uint64_t& size) {
    std::FILE* handle = std::fopen(path.c_str(), "rb");
    if (!handle) {
        return nullptr;
    }
    std::setvbuf(handle, nullptr, _IOFBF, kBufferBytes);
    const off_t end = fseeko(handle, 0, SEEK_END) == 0 ? ftello(handle) : -1;
    if (end < 0) {
        std::fclose(handle);
        return nullptr;
    }
    size = static_cast<uint64_t>(end);
    return handle;
}

// Under the lock: whether a read is worth keeping, and its key.
inline bool Cacheable(const std::string& path, uint32_t length) {
    if (length == 0 || length > kMaxCachedRead) {
        return false;
    }
    const auto endsWith = [&](const char* suffix) {
        const size_t n = std::char_traits<char>::length(suffix);
        if (path.size() < n) return false;
        for (size_t i = 0; i < n; ++i) {
            if (std::tolower(static_cast<unsigned char>(path[path.size() - n + i])) != suffix[i]) return false;
        }
        return true;
    };
    return !endsWith(".brstm") && !endsWith(".thp");
}

inline std::string CacheKey(const std::string& path, uint64_t offset, uint32_t length) {
    return path + '\n' + std::to_string(offset) + '\n' + std::to_string(length);
}

// Under the lock: a line about the kept reads, when the cache passes each 8 MB,
// starts letting reads go, or every 20 seconds while it is used.
inline void LogCache(bool force) {
    Shared& shared = State();
    auto& stats = shared.stats;
    const auto now = std::chrono::steady_clock::now();
    const bool changed = stats.hits != stats.loggedHits || stats.misses != stats.loggedMisses;
    if (!force && !(changed && now - stats.lastLog >= std::chrono::seconds(20))) {
        return;
    }
    stats.lastLog = now;
    stats.loggedHits = stats.hits;
    stats.loggedMisses = stats.misses;
    std::fprintf(stderr,
                 "[dvd] read cache: %.1f MB in %zu reads; %llu hits (%.1f MB from memory), %llu card reads, "
                 "%llu let go\n",
                 shared.cachedBytes / 1048576.0, shared.cached.size(), (unsigned long long)stats.hits,
                 stats.hitBytes / 1048576.0, (unsigned long long)stats.misses, (unsigned long long)stats.dropped);
}

// Under the lock: a copy of a read kept earlier, if there is one.
inline bool TakeCached(const std::string& key, std::vector<uint8_t>& out) {
    Shared& shared = State();
    const auto found = shared.cachedByKey.find(key);
    if (found == shared.cachedByKey.end()) {
        return false;
    }
    shared.cached.splice(shared.cached.begin(), shared.cached, found->second);
    out = found->second->data;
    ++shared.stats.hits;
    shared.stats.hitBytes += out.size();
    LogCache(false);
    return true;
}

// Under the lock: keeps a copy of a read, letting the oldest go past the limit.
inline void KeepCached(std::string key, const std::vector<uint8_t>& data) {
    Shared& shared = State();
    if (shared.cachedByKey.count(key) != 0) {
        return;
    }
    shared.cached.push_front(Cached{std::move(key), data});
    shared.cachedByKey[shared.cached.front().key] = shared.cached.begin();
    shared.cachedBytes += data.size();
    ++shared.stats.misses;
    bool force = false;
    if (shared.cachedBytes >= shared.stats.nextStep) {
        shared.stats.nextStep = (shared.cachedBytes / (8u << 20) + 1) * (8u << 20);
        force = true;
    }
    while (shared.cachedBytes > kMaxCached && !shared.cached.empty()) {
        Cached& oldest = shared.cached.back();
        shared.cachedBytes -= oldest.data.size();
        shared.cachedByKey.erase(oldest.key);
        shared.cached.pop_back();
        force = force || shared.stats.dropped == 0;
        ++shared.stats.dropped;
    }
    LogCache(force);
}

// Under the lock: closes the least recently used file if kMaxOpen are open, one opened ahead last.
inline void MakeRoom() {
    std::vector<File>& files = State().files;
    if (files.size() < kMaxOpen) {
        return;
    }
    auto oldest = std::min_element(files.begin(), files.end(), [](const File& a, const File& b) {
        return a.pinned != b.pinned ? !a.pinned : a.lastUse < b.lastUse;
    });
    std::fclose(oldest->file);
    files.erase(oldest);
}

// Under the lock: the open file for a path, opened (and the least recently used one closed) if needed.
inline File* Get(const std::filesystem::path& hostPath) {
    static uint64_t uses = 0;
    std::vector<File>& files = State().files;
    const std::string path = hostPath.string();
    for (File& file : files) {
        if (file.path == path) {
            file.lastUse = ++uses;
            file.pinned = false;
            return &file;
        }
    }
    uint64_t size = 0;
    std::FILE* handle = OpenBuffered(path, size);
    if (!handle) {
        return nullptr;
    }
    MakeRoom();
    files.push_back(File{path, handle, size, ++uses});
    return &files.back();
}

// The read-ahead thread, with handles of its own so it never moves the game's file positions. It
// reads without the lock, so the game's other reads go on meanwhile.
inline void Worker() {
    Shared& shared = State();
    std::string openPath;
    std::FILE* handle = nullptr;
    std::unique_lock<std::mutex> lock(shared.lock);
    for (;;) {
        shared.changed.wait(lock, [&] { return shared.workerStop || shared.ahead.state == Ahead::State::Wanted; });
        if (shared.workerStop) {
            if (handle) {
                std::fclose(handle);
            }
            shared.workerRunning = false;
            shared.changed.notify_all();
            return;  // closed at a return (kaihen_platform.c, __wrap_pthread_detach)
        }
        Ahead& ahead = shared.ahead;
        ahead.state = Ahead::State::Reading;
        const std::string path = ahead.path;
        const uint64_t offset = ahead.offset;
        const uint64_t length = ahead.length;
        lock.unlock();
        std::vector<uint8_t> data(length);
        bool ok = true;
        if (path != openPath) {
            if (handle) {
                std::fclose(handle);
            }
            uint64_t size = 0;
            handle = OpenBuffered(path, size);
            openPath = handle ? path : std::string();
        }
        ok = handle && fseeko(handle, static_cast<off_t>(offset), SEEK_SET) == 0 &&
             std::fread(data.data(), 1, length, handle) == length;
        if (handle && !ok) {
            std::clearerr(handle);
        }
        lock.lock();
        if (ahead.state == Ahead::State::Reading && ahead.path == path && ahead.offset == offset) {
            if (ok) {
                ahead.data = std::move(data);
                ahead.state = Ahead::State::Ready;
            } else {
                ahead.state = Ahead::State::Empty;
            }
        }
        shared.changed.notify_all();
    }
}

// The thread that opens files ahead (and reads their start), apart from the read-ahead thread: a
// stream waiting for its next piece never waits behind it.
inline void PreOpenWorker() {
    Shared& shared = State();
    std::unique_lock<std::mutex> lock(shared.lock);
    for (;;) {
        shared.changed.wait(lock, [&] { return shared.workerStop || !shared.preOpen.empty(); });
        if (shared.workerStop) {
            shared.preOpenRunning = false;
            shared.changed.notify_all();
            return;
        }
            const std::string path = shared.preOpen.front();
            shared.preOpen.erase(shared.preOpen.begin());
            const auto isOpen = [&] {
                return std::any_of(shared.files.begin(), shared.files.end(),
                                   [&](const File& file) { return file.path == path; });
            };
            if (isOpen()) {
                continue;
            }
            lock.unlock();
            uint64_t size = 0;
            std::FILE* opened = OpenBuffered(path, size);  // a name that isn't there just fails
            std::vector<uint8_t> head;
            if (opened != nullptr) {
                head.resize(std::min(size, kHeadBytes));
                if (fseeko(opened, 0, SEEK_SET) != 0 || std::fread(head.data(), 1, head.size(), opened) != head.size()) {
                    std::clearerr(opened);
                    head.clear();
                }
            }
            lock.lock();
            if (opened == nullptr) {
                continue;
            }
            if (isOpen()) {
                std::fclose(opened);
                continue;
            }
            // At most kMaxPinned wait for their turn: the oldest of them goes back to normal.
            std::vector<File>& files = shared.files;
            if (std::count_if(files.begin(), files.end(), [](const File& f) { return f.pinned; }) >=
                static_cast<std::ptrdiff_t>(kMaxPinned)) {
                auto oldest = files.end();
                for (auto it = files.begin(); it != files.end(); ++it) {
                    if (it->pinned && (oldest == files.end() || it->lastUse < oldest->lastUse)) oldest = it;
                }
                oldest->pinned = false;
            }
            MakeRoom();
            files.push_back(File{path, opened, size, 0});
            files.back().pinned = true;
            files.back().head = std::move(head);
            continue;
    }
}

inline void StartWorker() {
    Shared& shared = State();
    if (!shared.workerStarted) {
        shared.workerStarted = true;
        shared.workerRunning = true;
        std::thread(Worker).detach();
    }
}

// Under the lock: asks the background thread to open a file before the game asks for it.
inline void PreOpen(const std::string& path) {
    Shared& shared = State();
    for (const File& file : shared.files) {
        if (file.path == path) return;
    }
    if (std::find(shared.preOpen.begin(), shared.preOpen.end(), path) != shared.preOpen.end()) return;
    shared.preOpen.push_back(path);
    if (!shared.preOpenStarted) {
        shared.preOpenStarted = true;
        shared.preOpenRunning = true;
        std::thread(PreOpenWorker).detach();
    }
    shared.changed.notify_all();
}

// Under the lock, at the start of a music stream: opens the music likely to come next. A race's
// "X_n" music is followed by its final-lap "X_f" (or "X_F"), then a finish fanfare; a fanfare by the
// results music. Those are looked for next to the race's start jingle (o_Start32_fan), which is in the
// game's own music folder; names that aren't there are skipped.
inline void PreOpenNextMusic(const std::string& path) {
    static std::string s_musicFolder;
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) return;
    const std::string folder = path.substr(0, slash + 1);
    const std::string name = path.substr(slash + 1);
    const auto lower = [](std::string text) {
        for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return text;
    };
    const std::string low = lower(name);
    if (low == "o_start32_fan.brstm" || low == "o_start2_32_fan.brstm") {
        s_musicFolder = folder;
        return;
    }
    if (low.size() > 8 && low.compare(low.size() - 8, 8, "_n.brstm") == 0) {
        const std::string stem = name.substr(0, name.size() - 8);
        PreOpen(folder + stem + "_f.brstm");
        PreOpen(folder + stem + "_F.brstm");
        if (!s_musicFolder.empty()) {
            PreOpen(s_musicFolder + "o_FanfareGP1_32.brstm");
            PreOpen(s_musicFolder + "o_FanfareGP2_32.brstm");
            PreOpen(s_musicFolder + "o_FanfareGPdame_32.brstm");
        }
        return;
    }
    if (low.rfind("o_fanfare", 0) == 0 && !s_musicFolder.empty()) {
        PreOpen(s_musicFolder + "o_hyousyou_normal.brstm");
        PreOpen(s_musicFolder + "o_hyousyou_lose.brstm");
    }
}

// Under the lock: asks for the piece after a read of a file being read straight through.
inline void ReadAhead(const File& file, uint64_t length) {
    Shared& shared = State();
    if (file.lastEnd >= file.size) {
        return;
    }
    const uint64_t want = std::min(std::max<uint64_t>(length, kMinAhead), kMaxAhead);
    Ahead& ahead = shared.ahead;
    if (ahead.state == Ahead::State::Reading) {
        return;  // one at a time; the next read asks again
    }
    ahead.state = Ahead::State::Wanted;
    ahead.path = file.path;
    ahead.offset = file.lastEnd;
    ahead.length = std::min(want, file.size - file.lastEnd);
    ahead.data.clear();
    StartWorker();
    shared.changed.notify_all();
}

// Under the lock: copies [offset, offset + length) out of the piece read ahead, waiting for it if
// it is still being read. False when the piece doesn't hold the whole range.
inline bool TakeAhead(std::unique_lock<std::mutex>& lock, const std::string& path, uint64_t offset,
                      uint32_t length, std::vector<uint8_t>& out) {
    Shared& shared = State();
    Ahead& ahead = shared.ahead;
    const auto covers = [&] {
        return ahead.state != Ahead::State::Empty && ahead.path == path && offset >= ahead.offset &&
               offset + length <= ahead.offset + ahead.length;
    };
    if (!covers()) {
        return false;
    }
    shared.changed.wait(lock, [&] {
        return ahead.state == Ahead::State::Ready || ahead.state == Ahead::State::Empty || !covers();
    });
    if (ahead.state != Ahead::State::Ready || !covers()) {
        return false;
    }
    const auto begin = ahead.data.begin() + static_cast<std::ptrdiff_t>(offset - ahead.offset);
    out.assign(begin, begin + length);
    return true;
}
// Ends the read-ahead thread (waiting at most a second), for a return to hbmenu: a thread left
// waiting on `changed` would still be a waiter at that address when the game is loaded again in
// the same process, and could take the next launch's wake-up and lock.
inline void StopWorker() {
    Shared& shared = State();
    std::unique_lock<std::mutex> lock(shared.lock);
    if (!shared.workerRunning && !shared.preOpenRunning) {
        return;
    }
    shared.workerStop = true;
    shared.changed.notify_all();
    shared.changed.wait_for(lock, std::chrono::seconds(1),
                            [&] { return !shared.workerRunning && !shared.preOpenRunning; });
}

} // namespace OpenGameFiles
#endif

inline bool ReadExact(const std::filesystem::path& hostPath,
                      uint64_t offset,
                      uint32_t length,
                      std::vector<uint8_t>& destination,
                      HostReadFailure& failure) {
    failure = HostReadFailure::None;
#if defined(MKW_KAIHEN)
    {
        OpenGameFiles::Shared& shared = OpenGameFiles::State();
        std::unique_lock<std::mutex> lock(shared.lock);
        // A read kept from before: same file, place and length, so already checked against the file.
        const std::string hostText = hostPath.string();
        const bool cacheable = OpenGameFiles::Cacheable(hostText, length);
        const std::string key = cacheable ? OpenGameFiles::CacheKey(hostText, offset, length) : std::string();
        if (cacheable) {
            std::vector<uint8_t> kept;
            if (OpenGameFiles::TakeCached(key, kept)) {
                destination = std::move(kept);
                return true;
            }
        }
        OpenGameFiles::File* file = OpenGameFiles::Get(hostPath);
        if (!file) {
            failure = HostReadFailure::MissingFile;
            return false;
        }
        if (offset == 0 && hostText.size() > 6 && hostText.compare(hostText.size() - 6, 6, ".brstm") == 0) {
            OpenGameFiles::PreOpenNextMusic(hostText);  // only queues: `file` stays valid
        }
        if (offset >= file->size) {
            failure = HostReadFailure::BadOffset;
            return false;
        }
        if (static_cast<uint64_t>(length) > file->size - offset) {
            failure = HostReadFailure::ShortRead;
            return false;
        }
        const std::string path = file->path;
        const bool straight = offset == file->lastEnd;
        std::vector<uint8_t> staged;
        if (!file->head.empty()) {
            if (offset + length <= file->head.size()) {
                // From the start read ahead with the file; the read-ahead takes over before its end.
                const auto begin = file->head.begin() + static_cast<std::ptrdiff_t>(offset);
                staged.assign(begin, begin + length);
                file->lastEnd = offset + length;
                if (straight && length != 0 && file->lastEnd + OpenGameFiles::kMinAhead > file->head.size()) {
                    OpenGameFiles::ReadAhead(*file, length);
                }
                destination = std::move(staged);
                return true;
            }
            if (offset >= file->head.size()) {
                std::vector<uint8_t>().swap(file->head);  // past it: let it go
            }
        }
        const auto waitStart = std::chrono::steady_clock::now();
        const bool fromAhead = OpenGameFiles::TakeAhead(lock, path, offset, length, staged);
        if (const auto waited = std::chrono::steady_clock::now() - waitStart; waited > std::chrono::milliseconds(50)) {
            std::fprintf(stderr, "[dvd] waited %lld ms for the read-ahead of %s\n",
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(waited).count()),
                         path.c_str());
        }
        if (!fromAhead) {
            // The lock was let go while waiting: the open file may have been closed meanwhile.
            file = OpenGameFiles::Get(hostPath);
            if (!file) {
                failure = HostReadFailure::MissingFile;
                return false;
            }
            staged.resize(length);
            if (fseeko(file->file, static_cast<off_t>(offset), SEEK_SET) != 0) {
                failure = HostReadFailure::BadOffset;
                return false;
            }
            if (length != 0 && std::fread(staged.data(), 1, length, file->file) != length) {
                std::clearerr(file->file);
                failure = HostReadFailure::ShortRead;
                return false;
            }
        } else {
            file = OpenGameFiles::Get(hostPath);
            if (!file) {
                failure = HostReadFailure::MissingFile;
                return false;
            }
        }
        file->lastEnd = offset + length;
        if (straight && length != 0) {
            OpenGameFiles::ReadAhead(*file, length);
        }
        if (cacheable) {
            OpenGameFiles::KeepCached(key, staged);
        }
        destination = std::move(staged);
        return true;
    }
#endif

    std::ifstream file(hostPath, std::ios::binary);
    if (!file.is_open()) {
        failure = HostReadFailure::MissingFile;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < 0 ||
        offset > static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max()) ||
        offset >= static_cast<uint64_t>(fileSize)) {
        failure = HostReadFailure::BadOffset;
        return false;
    }

    const uint64_t remaining = static_cast<uint64_t>(fileSize) - offset;
    if (static_cast<uint64_t>(length) > remaining) {
        failure = HostReadFailure::ShortRead;
        return false;
    }

    std::vector<uint8_t> staged(length);
    file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!file) {
        failure = HostReadFailure::BadOffset;
        return false;
    }

    if (length != 0) {
        file.read(reinterpret_cast<char*>(staged.data()),
                  static_cast<std::streamsize>(length));
        if (file.gcount() != static_cast<std::streamsize>(length)) {
            failure = HostReadFailure::ShortRead;
            return false;
        }
    }

    destination = std::move(staged);
    return true;
}

} // namespace DvdReadContract
