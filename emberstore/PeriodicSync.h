#pragma once

#include <eacp/Core/Utils/Time.h>

#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace emberstore::detail
{
// Runs a sync callback on a dedicated background thread at most once per
// interval, flushing any pending request cleanly on destruction.
class PeriodicSyncWorker
{
public:
    PeriodicSyncWorker(eacp::Time::MS intervalToUse,
                       std::function<void()> onSyncToUse);
    ~PeriodicSyncWorker();

    PeriodicSyncWorker(const PeriodicSyncWorker&) = delete;
    PeriodicSyncWorker& operator=(const PeriodicSyncWorker&) = delete;

    void requestSync();
    void cancelRequest();

private:
    void runUntilStopped();
    void syncIfRequested(std::unique_lock<std::mutex>& guard);

    eacp::Time::MS interval;
    std::function<void()> onSync;
    std::mutex mutex;
    std::condition_variable wake;
    bool isSyncRequested = false;
    bool isStopping = false;
    std::thread worker;
};
} // namespace emberstore::detail
