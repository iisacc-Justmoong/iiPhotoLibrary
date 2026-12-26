#pragma once

#include <QFuture>
#include <QJsonObject>
#include <QMetaObject>
#include <QObject>
#include <QPromise>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace iiPhotoLibrary::detail {

// Posting and owner destruction serialize; queued callbacks recheck the gate.
class CallbackGate final : public std::enable_shared_from_this<CallbackGate> {
public:
    explicit CallbackGate(QObject *owner) : owner_(owner) {}
    void close() { std::lock_guard lock(mutex_); owner_ = nullptr; }
    template<class F> void post(F callback) {
        std::lock_guard lock(mutex_);
        if (!owner_) return;
        auto gate = shared_from_this();
        QMetaObject::invokeMethod(owner_, [gate, callback = std::move(callback)]() mutable {
            { std::lock_guard guard(gate->mutex_); if (!gate->owner_) return; }
            // A subscriber's exception belongs to this notification. The
            // gate may already have been closed by the subscriber itself.
            gate->observe(callback);
        }, Qt::QueuedConnection);
    }
    // The caller holds a strong gate reference across direct delivery.
    // No gate lock may be held while a receiver can destroy its owner.
    template<class F> bool observe(F &&callback) noexcept {
        try { std::forward<F>(callback)(); return true; }
        catch (...) { ++failed_; return false; }
    }
    // Accounting is independent of the receiver and safe after close().
    [[nodiscard]] std::size_t failures() const noexcept { return failed_.load(); }
private:
    std::atomic_size_t failed_ = 0;
    std::mutex mutex_;
    QObject *owner_;
};

// A store has one serial writer. During final shutdown only the active task
// may outlive the owner; it holds its own store and callback gate by value.
class PhotoWorker final {
    // Rejected and retired jobs also own a reply. Completion and destruction
    // of captures must be outside the mutex because either can run user code.
    struct Task {
        std::shared_ptr<QPromise<QJsonObject>> reply;
        std::function<QJsonObject()> operation;
    };
    struct State {
        std::mutex mutex;
        std::condition_variable changed, idle;
        std::deque<Task> tasks;
        std::thread::id writer;
        bool active = false, stopping = false;
    };
public:
    PhotoWorker() : state_(std::make_shared<State>()), thread_([state = state_] { run(state); }) {}
    ~PhotoWorker() { shutdown(false); }

    // One terminal reply per request, including admission after shutdown.
    QFuture<QJsonObject> submit(std::function<QJsonObject()> operation) {
        Task task{std::make_shared<QPromise<QJsonObject>>(), std::move(operation)};
        task.reply->start();
        auto future = task.reply->future();
        {
            std::lock_guard lock(state_->mutex);
            if (!state_->stopping) {
                state_->tasks.push_back(std::move(task));
                state_->changed.notify_one();
                return future;
            }
        }
        complete(std::move(task), false);
        return future;
    }
    // The current writer cannot wait for its own completion.
    void waitForDone() {
        std::unique_lock lock(state_->mutex);
        if (state_->writer == std::this_thread::get_id()) return;
        state_->idle.wait(lock, [state = state_] { return !state->active && state->tasks.empty(); });
    }
    // The owner serializes retirement. A detached writer retains State but
    // has no pointer back to this object or to the retired controller.
    void shutdown(bool detachActive) {
        if (!thread_.joinable()) return;
        std::deque<Task> abandoned;
        {
            std::lock_guard lock(state_->mutex);
            state_->stopping = true;
            if (detachActive) abandoned.swap(state_->tasks);
        }
        state_->changed.notify_one();
        if (detachActive || thread_.get_id() == std::this_thread::get_id()) thread_.detach();
        else thread_.join();
        for (auto &task : abandoned) complete(std::move(task), false);
    }
private:
    // Convert provider failures to a local reply. On a broken promise or a
    // throwing continuation its destructor retires the future without a value.
    static void complete(Task task, bool accepted) noexcept {
        try {
            QJsonObject result;
            try {
                if (accepted) result = task.operation();
                else result = {{"ok", false}, {"error", QStringLiteral("photo_worker_stopped")}};
            } catch (const std::exception &error) {
                result = {{"ok", false}, {"error", QString::fromUtf8(error.what())}};
            } catch (...) {
                result = {{"ok", false}, {"error", QStringLiteral("photo_worker_failed")}};
            }
            task.reply->addResult(std::move(result));
            task.reply->finish();
        } catch (...) { /* The controller handles a failed or empty promise. */ }
    }

    // The queue holds no active task while callbacks are running. Release
    // its captures before idle publication so waiters can safely reopen files.
    static void run(const std::shared_ptr<State> &state) {
        std::unique_lock lock(state->mutex);
        state->writer = std::this_thread::get_id();
        for (;;) {
            state->changed.wait(lock, [&] { return state->stopping || !state->tasks.empty(); });
            if (state->tasks.empty() && state->stopping) break;
            auto task = std::move(state->tasks.front());
            state->tasks.pop_front(); state->active = true;
            lock.unlock();
            complete(std::move(task), true);
            lock.lock();
            state->active = false;
            state->idle.notify_all();
        }
        state->writer = {};
        state->idle.notify_all();
    }
    std::shared_ptr<State> state_;
    std::thread thread_;
};
} // namespace iiPhotoLibrary::detail
