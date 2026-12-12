#include "PeriodicSync.h"

#include <chrono>
#include <utility>

namespace emberstore::detail
{
PeriodicSyncWorker::PeriodicSyncWorker(eacp::Time::MS intervalToUse,
                                       std::function<void()> onSyncToUse)
    : interval(intervalToUse)
    , onSync(std::move(onSyncToUse))
    , worker([this] { runUntilStopped(); })
{
}

PeriodicSyncWorker::~PeriodicSyncWorker()
{
    {
        const auto guard = std::lock_guard {mutex};
        isStopping = true;
    }
    wake.notify_one();
    worker.join();
}

void PeriodicSyncWorker::requestSync()
{
    {
        const auto guard = std::lock_guard {mutex};
        isSyncRequested = true;
    }
    wake.notify_one();
}

void PeriodicSyncWorker::cancelRequest()
{
    const auto guard = std::lock_guard {mutex};
    isSyncRequested = false;
}

void PeriodicSyncWorker::runUntilStopped()
{
    const auto waitDuration = std::chrono::milliseconds {interval.count};
    auto guard = std::unique_lock {mutex};
    for (;;)
    {
        wake.wait(guard, [this] { return isSyncRequested || isStopping; });
        if (isStopping)
            break;

        wake.wait_for(guard, waitDuration, [this] { return isStopping; });
        if (isStopping)
            break;
        syncIfRequested(guard);
    }
    syncIfRequested(guard);
}

void PeriodicSyncWorker::syncIfRequested(std::unique_lock<std::mutex>& guard)
{
    if (!isSyncRequested)
        return;
    isSyncRequested = false;
    guard.unlock();
    onSync();
    guard.lock();
}
} // namespace emberstore::detail
