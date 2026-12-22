// Work that other threads hand to the window's thread. The window message
// that announces it carries no data: any process can post messages to the
// window, so a pointer inside one cannot be trusted.
#pragma once

#include <deque>
#include <functional>
#include <mutex>
#include <utility>

namespace vitool {

class TaskQueue {
public:
    void Push(std::function<void()> task) {
        const std::lock_guard lock(mutex_);
        tasks_.push_back(std::move(task));
    }

    // Runs what is waiting. Without tasks it does nothing.
    void Run() {
        for (;;) {
            std::function<void()> task;
            {
                const std::lock_guard lock(mutex_);
                if (tasks_.empty()) return;
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
            task();
        }
    }

private:
    std::mutex mutex_;
    std::deque<std::function<void()>> tasks_;
};

}  // namespace vitool
