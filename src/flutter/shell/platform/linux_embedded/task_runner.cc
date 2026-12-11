// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter/shell/platform/linux_embedded/task_runner.h"

#include "flutter/shell/platform/linux_embedded/runtime_options.h"

#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <utility>

#ifdef USE_VULKAN
#include "flutter/shell/platform/linux_embedded/vulkan_trace.h"
#endif

namespace flutter {

TaskRunner::TaskRunner(std::thread::id main_thread_id,
                       CurrentTimeProc get_current_time,
                       const TaskExpiredCallback& on_task_expired)
    : main_thread_id_(main_thread_id),
      get_current_time_(get_current_time),
      on_task_expired_(std::move(on_task_expired)) {
  if (DeadlineEventLoopEnabled()) {
    wakeup_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeup_fd_ < 0) {
      std::cerr << "Task wakeup eventfd failed; using bounded polling." << std::endl;
    }
  }
}

TaskRunner::~TaskRunner() {
  if (wakeup_fd_ >= 0) close(wakeup_fd_);
}

bool TaskRunner::RunsTasksOnCurrentThread() const {
  return std::this_thread::get_id() == main_thread_id_;
}

void TaskRunner::PostFlutterTask(FlutterTask flutter_task,
                                 uint64_t flutter_target_time_nanos) {
  Task task;
  task.fire_time = TimePointFromFlutterTime(flutter_target_time_nanos);
  task.variant = flutter_task;
  EnqueueTask(std::move(task));
}

void TaskRunner::PostTask(TaskClosure closure) {
  Task task;
  task.fire_time = TaskTimePoint::clock::now();
  task.variant = std::move(closure);
  EnqueueTask(std::move(task));
}

void TaskRunner::EnqueueTask(Task task) {
  static std::atomic_uint64_t sGlobalTaskOrder(0);

  task.order = ++sGlobalTaskOrder;

  std::lock_guard<std::mutex> lock(task_queue_mutex_);
  const bool earlier = task_queue_.empty() ||
                       task.fire_time < task_queue_.top().fire_time;
  task_queue_.push(task);
#ifdef USE_VULKAN
  if (vulkan_trace::Enabled()) {
    vulkan_trace::Record("task_post", 0, task.order,
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            task.fire_time.time_since_epoch()).count(),
        std::holds_alternative<FlutterTask>(task.variant));
  }
#endif
  // Only a new earliest deadline can invalidate the platform thread's wait.
  // The queue mutex also serializes publication with notification consumption.
  if (earlier && wakeup_fd_ >= 0) {
    const uint64_t value = 1;
    ssize_t result;
    do {
      result = write(wakeup_fd_, &value, sizeof(value));
    } while (result < 0 && errno == EINTR);
    if (result < 0 && errno != EAGAIN) {
      std::cerr << "Task wakeup signal failed." << std::endl;
    }
  }
}

std::chrono::nanoseconds TaskRunner::ProcessTasks() {
  const TaskTimePoint now = TaskTimePoint::clock::now();

  std::vector<Task> expired_tasks;

  // Process expired tasks.
  {
    std::lock_guard<std::mutex> lock(task_queue_mutex_);
    if (wakeup_fd_ >= 0) {
      uint64_t value;
      ssize_t result;
      do {
        result = read(wakeup_fd_, &value, sizeof(value));
      } while (result < 0 && errno == EINTR);
      if (result < 0 && errno != EAGAIN) {
        std::cerr << "Task wakeup drain failed." << std::endl;
      }
    }
    while (!task_queue_.empty()) {
      const auto& top = task_queue_.top();
      // If this task (and all tasks after this) has not yet expired, there is
      // nothing more to do. Quit iterating.
      if (top.fire_time > now) {
        break;
      }

      // Make a record of the expired task. Do NOT service the task here
      // because we are still holding onto the task queue mutex. We don't want
      // other threads to block on posting tasks onto this thread till we are
      // done processing expired tasks.
      expired_tasks.push_back(task_queue_.top());

      // Remove the tasks from the delayed tasks queue.
      task_queue_.pop();
    }
  }

  // Fire expired tasks.
  {
    // Flushing tasks here without holing onto the task queue mutex.
    for (const auto& task : expired_tasks) {
#ifdef USE_VULKAN
      if (vulkan_trace::Enabled()) {
        vulkan_trace::Record("task_run", 0, task.order,
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                task.fire_time.time_since_epoch()).count(),
            std::holds_alternative<FlutterTask>(task.variant));
      }
#endif
      if (auto flutter_task = std::get_if<FlutterTask>(&task.variant)) {
        on_task_expired_(flutter_task);
      } else if (auto closure = std::get_if<TaskClosure>(&task.variant))
        (*closure)();
    }
  }

  // Calculate duration to sleep for on next iteration.
  {
    std::lock_guard<std::mutex> lock(task_queue_mutex_);
    if (task_queue_.empty()) {
      return TaskTimePoint::max().time_since_epoch();
    }
    const auto next_wake = task_queue_.top().fire_time;
    if (wakeup_fd_ >= 0) {
      // Time spent executing callbacks must not extend the next deadline.
      return std::max(std::chrono::nanoseconds::zero(),
                      std::chrono::duration_cast<std::chrono::nanoseconds>(
                          next_wake - TaskTimePoint::clock::now()));
    }
    return std::min(next_wake - now, std::chrono::nanoseconds::max());
  }
}

TaskRunner::TaskTimePoint TaskRunner::TimePointFromFlutterTime(
    uint64_t flutter_target_time_nanos) const {
  const auto now = TaskTimePoint::clock::now();
  const auto flutter_duration = flutter_target_time_nanos - get_current_time_();
  return now + std::chrono::nanoseconds(flutter_duration);
}

}  // namespace flutter
