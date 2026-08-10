#pragma once
/**
 * Get recursive build-directory teardown OFF the main thread.
 *
 * Measured (whole-graph mock dispatch, llc per-edge, 9,897 spawns): `_GI_unlinkat`
 * is 6.9% of wall, and every sampled stack is identical --
 *
 *   unlinkat <- std::filesystem::remove_all <- AutoDelete::deletePath
 *            <- DerivationBuilderImpl::unprepareBuild <- Goal::work <- main
 *
 * i.e. it runs SYNCHRONOUSLY ON THE MAIN THREAD inside the goal, so it does not
 * merely cost 6.9% -- it blocks the event loop while it unlinks a build tree entry
 * by entry, serialising against all other goal progress. That is verbatim the
 * behaviour upstream describes in NixOS/nix#15611 ("blocked on derivation sandbox
 * setup and teardown"). Our builders make it worse by populating the build dir with
 * symlink farms and overlay dirs, so there are thousands of entries to unlink.
 *
 * Strategy: `rename()` the directory aside (one syscall, O(1) within a filesystem)
 * and let a single background thread do the recursive unlink. The main thread pays a
 * rename instead of a tree walk.
 *
 * Gated by NIX_PROTO_DEFER_RM=1, default OFF, so the A/B is one env var.
 *
 * Caveats, deliberately accepted for a prototype: trash directories survive a crash
 * (they are named distinctively so they are easy to sweep), and deferring deletion
 * means peak disk usage rises to whatever the reaper is behind by. Do NOT use this
 * for paths inside the store itself -- a stray entry there is visible to the GC and
 * to path scanning; build directories live outside it.
 */
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

#include "nix/util/file-system.hh"

namespace nix {

class DeferredDeleter
{
    std::mutex mtx;
    std::condition_variable cv;
    std::deque<std::filesystem::path> queue;
    bool stopping = false;
    bool started = false;
    std::thread worker;
    std::atomic<uint64_t> seq{0};

    void drainLoop()
    {
        while (true) {
            std::filesystem::path p;
            {
                std::unique_lock<std::mutex> lk(mtx);
                cv.wait(lk, [&] { return stopping || !queue.empty(); });
                if (queue.empty()) {
                    if (stopping)
                        return;
                    continue;
                }
                p = std::move(queue.front());
                queue.pop_front();
            }
            std::error_code ec;
            std::filesystem::remove_all(p, ec); // best-effort: this is trash already
        }
    }

public:
    static DeferredDeleter & get()
    {
        static DeferredDeleter d;
        return d;
    }

    static bool enabled()
    {
        static const bool on = [] {
            auto * e = std::getenv("NIX_PROTO_DEFER_RM");
            return e && std::string(e) == "1";
        }();
        return on;
    }

    /**
     * Rename `path` aside and queue the recursive delete. Returns false if the
     * rename failed (e.g. a cross-device build dir), in which case the caller must
     * fall back to deleting synchronously -- silently skipping the delete would leak
     * the directory.
     */
    bool enqueue(const std::filesystem::path & path)
    {
        std::error_code ec;
        auto parent = path.parent_path();
        if (parent.empty())
            return false;
        auto trash = parent / (".nix-deferred-rm-" + std::to_string(seq.fetch_add(1, std::memory_order_relaxed)));
        std::filesystem::rename(path, trash, ec);
        if (ec) {
            fellBack.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        {
            std::unique_lock<std::mutex> lk(mtx);
            queue.push_back(std::move(trash));
            if (!started) {
                started = true;
                worker = std::thread([this] { drainLoop(); });
            }
        }
        cv.notify_one();
        deferred.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    std::atomic<uint64_t> deferred{0};  ///< renamed aside and queued
    std::atomic<uint64_t> fellBack{0};  ///< rename failed -> deleted synchronously

    /**
     * Reports whether this path was taken AT ALL. The first attempt at this lever
     * patched a site that the workload never reaches (`cleanupBuild`'s build dir) and
     * measured a clean null result -- indistinguishable from "deferral does not help"
     * without a count of how often it fired.
     */
    void report() const
    {
        std::fprintf(
            stderr,
            "PROTO_DEFER_RM deferred=%llu fell_back=%llu\n",
            (unsigned long long) deferred.load(std::memory_order_relaxed),
            (unsigned long long) fellBack.load(std::memory_order_relaxed));
        std::fflush(stderr);
    }

    ~DeferredDeleter()
    {
        if (enabled())
            report();
        {
            std::unique_lock<std::mutex> lk(mtx);
            stopping = true;
        }
        cv.notify_all();
        /* Join rather than detach: the queue must be drained before exit, otherwise a
           run leaves its build directories behind and the next measurement starts
           against a dirtier filesystem than the last. */
        if (worker.joinable())
            worker.join();
    }
};

/**
 * Deferred when NIX_PROTO_DEFER_RM=1 and the rename succeeds; otherwise falls back to
 * the ordinary synchronous recursive delete.
 */
inline void deferredDeletePath(const std::filesystem::path & path)
{
    if (DeferredDeleter::enabled() && DeferredDeleter::get().enqueue(path))
        return;
    deletePath(path);
}

} // namespace nix
