
#include "nand_commit.h"

#include "host_file.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <cstdlib>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

// Defined in nand_fs.cpp.
void LogNandError(const char* func, const char* fmt, ...);
std::string HostPathText(const std::filesystem::path& path);

namespace NandCommit {
namespace {

// NANDResult values (nand_internal.h).
constexpr int32_t kResultOk = 0;
constexpr int32_t kResultUnknown = -64;

bool RemoveFile(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::remove(path, ec) && !ec;
}


// Replace `targetPath` with `tempPath` in one step. Either the old or the new contents
// survive a crash; there is no window where the target is truncated or partial. (Except on the
// Switch 2 card, which can't rename over a file: see RuntimeHostFile::RenameReplacing.)
bool AtomicReplaceHostFile(const char* who, const std::filesystem::path& tempPath,
                           const std::filesystem::path& targetPath) {
#ifdef _WIN32
    if (MoveFileExW(tempPath.c_str(), targetPath.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return true;
    }
    LogNandError(who, "ERROR: MoveFileEx('%s' -> '%s') failed (err=%lu)",
            HostPathText(tempPath).c_str(), HostPathText(targetPath).c_str(),
            static_cast<unsigned long>(GetLastError()));
    return false;
#else
    std::error_code ec;
    RuntimeHostFile::RenameReplacing(tempPath, targetPath, ec);
    if (ec) {
        LogNandError(who, "ERROR: rename('%s' -> '%s') failed",
                HostPathText(tempPath).c_str(), HostPathText(targetPath).c_str());
        return false;
    }
    // Durably record the directory entry so the rename itself survives a crash.
    const std::string directory = targetPath.parent_path().string();
    const int dirFd = open(directory.c_str(), O_RDONLY);
    if (dirFd >= 0) {
        fsync(dirFd);
        close(dirFd);
    }
    return true;
#endif
}

struct Job {
    Request request;
    std::shared_ptr<Pending> pending;
};

struct Worker {
    std::mutex mutex;
    std::condition_variable work;
    std::condition_variable idle;
    std::deque<Job> jobs;
    std::atomic<size_t> outstanding{0}; // submitted, not finished
    bool stopping = false;               // StopWorker: end once the queue is empty
    std::thread thread;
};

// Leaked: the detached worker outlives static destruction.
Worker& TheWorker() {
    static Worker* worker = new Worker;
    return *worker;
}

void WorkerMain(Worker* worker) {
    for (;;) {
        Job job;
        {
            std::unique_lock lock(worker->mutex);
            worker->work.wait(lock, [worker] { return !worker->jobs.empty() || worker->stopping; });
            if (worker->jobs.empty()) {
                return;  // stopping, with nothing left to commit
            }
            job = std::move(worker->jobs.front());
            worker->jobs.pop_front();
        }
        job.pending->result = CommitNow(job.request);
        job.pending->done.store(true, std::memory_order_release);
        {
            std::lock_guard lock(worker->mutex);
            worker->outstanding.fetch_sub(1, std::memory_order_acq_rel);
        }
        worker->idle.notify_all();
    }
}

void DrainAtExit() { WaitForPendingCommits(); }

bool StartWorker() {
    static const bool started = [] {
        try {
            TheWorker().thread = std::thread(WorkerMain, &TheWorker());
        } catch (const std::system_error&) {
            return false;
        }
        std::atexit(DrainAtExit); // exit() paths; ExitProcess callers drain themselves
        return true;
    }();
    return started;
}

} // namespace

// Push the CRT buffer out and then force the OS to put it on the platter, so the data is
// durable before the rename that publishes it.
bool FlushFileToDisk(FILE* file) {
    if (!file) {
        return false;
    }
    if (std::fflush(file) != 0) {
        return false;
    }
#ifdef _WIN32
    const int osFd = _fileno(file);
    if (osFd < 0) {
        return false;
    }
    return _commit(osFd) == 0;
#else
    const int osFd = fileno(file);
    if (osFd < 0) {
        return false;
    }
    return fsync(osFd) == 0;
#endif
}

int32_t CommitNow(const Request& request) noexcept {
    const bool needsCommit = !request.commitPath.empty();

    // Only writable handles get the fsync: _commit/FlushFileBuffers fails on a handle that
    // was opened read-only.
    const bool flushed = request.writable ? FlushFileToDisk(request.file) : true;
    if (request.file) {
        std::fclose(request.file);
    }

    if (!needsCommit) {
        if (!flushed) {
            LogNandError(request.who, "ERROR: flush of '%s' failed", HostPathText(request.path).c_str());
            return kResultUnknown;
        }
        return kResultOk;
    }

    if (!flushed) {
        LogNandError(request.who, "ERROR: flush of '%s' failed, discarding it and leaving '%s' untouched",
                HostPathText(request.path).c_str(), HostPathText(request.commitPath).c_str());
        RemoveFile(request.path);
        return kResultUnknown;
    }

    if (!AtomicReplaceHostFile(request.who, request.path, request.commitPath)) {
        RemoveFile(request.path);
        return kResultUnknown;
    }

    return kResultOk;
}

std::shared_ptr<Pending> CommitAsync(Request request) {
    auto pending = std::make_shared<Pending>();
    // A handle that only read has nothing to flush or publish: closing it is just fclose, so it
    // completes here, as IOS would. Sent to the worker, its callback could miss the pump that was
    // meant to run it: SC's SYSCONF read (open, read, close, then "loaded") was still waiting on
    // the worker when OSInit's SCCheckStatus looked, so the game booted with the default country
    // and showed Europe online (0.5.1, 2026-12-15).
    if (!request.writable && request.commitPath.empty()) {
        pending->result = CommitNow(request);
        pending->done.store(true, std::memory_order_release);
        return pending;
    }
    if (!StartWorker()) {
        pending->result = CommitNow(request);
        pending->done.store(true, std::memory_order_release);
        return pending;
    }
    Worker& worker = TheWorker();
    {
        std::lock_guard lock(worker.mutex);
        if (worker.stopping) {  // after StopWorker: commit here
            pending->result = CommitNow(request);
            pending->done.store(true, std::memory_order_release);
            return pending;
        }
        worker.jobs.push_back({std::move(request), pending});
        worker.outstanding.fetch_add(1, std::memory_order_acq_rel);
    }
    worker.work.notify_one();
    return pending;
}

void StopWorker() noexcept {
    Worker& worker = TheWorker();
    if (!worker.thread.joinable()) {
        return;
    }
    {
        std::lock_guard lock(worker.mutex);
        worker.stopping = true;
    }
    worker.work.notify_all();
    worker.thread.join();  // commits still queued finish first
}

void WaitForPendingCommits() noexcept {
    Worker& worker = TheWorker();
    if (worker.outstanding.load(std::memory_order_acquire) == 0) {
        return;
    }
    std::unique_lock lock(worker.mutex);
    worker.idle.wait(lock, [&worker] { return worker.outstanding.load(std::memory_order_acquire) == 0; });
}

} // namespace NandCommit
