#pragma once

#include "thread.hpp"
#include "util_win32_compat.h"
#include <atomic>
#include <queue>
#include <unordered_map>
#include "mullion_qos.hpp"

namespace mullion {

template <typename Task> struct task_trait {
  Task run_task(Task task);
  bool get_done(Task task);
  void set_done(Task task);
};

template <typename Task> class task_scheduler {
public:
  void submit(Task task);

  task_scheduler();
  ~task_scheduler();

private:
  void worker_func();

  mullion::mutex worker_mutex_;
  mullion::condition_variable worker_cond_;
  std::queue<Task> task_queue_;
  std::queue<Task> task_continuation_queue_;

  mullion::mutex deps_mutex_;
  std::unordered_multimap<Task, Task> task_continuation_;

  std::vector<mullion::thread> workers_;

  std::atomic_bool destroyed = false;
};

// one worker per core but one, made with the scheduler: the D3D12 compile pool's shape (d3d12_deferred_pipeline.hpp).
// the core left over goes to the threads that create and draw
template <typename Task> task_scheduler<Task>::task_scheduler() {
  auto count = std::max<uint32_t>(1, mullion::thread::hardware_concurrency() - 1);
  workers_.reserve(count);
  for (uint32_t i = 0; i < count; i++) {
    workers_.emplace_back([this]() { worker_func(); });
  }
}

template <typename Task> task_scheduler<Task>::~task_scheduler() {
  {
    std::lock_guard<mullion::mutex> lock(worker_mutex_);
    destroyed.store(true);
  }
  worker_cond_.notify_all();

  for (auto &worker : workers_) {
    if (worker.joinable())
      worker.join();
  }

  workers_.clear();
}

template <typename Task>
void
task_scheduler<Task>::worker_func() {
  struct task_trait<Task> task_trait;
  std::vector<Task> continuation_buffer;
  // below normal, so the threads that create and draw keep theirs (d3d12_deferred_pipeline.hpp)
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  // its one use compiles D3D11 pipelines (d3d11_pipeline_cache.cpp)
  qos::Compile();
  while (!destroyed.load()) {
    Task task;
    {
      std::unique_lock<mullion::mutex> lock(worker_mutex_);

      if (task_queue_.empty() && task_continuation_queue_.empty()) {
        worker_cond_.wait(lock, [this]() {
          return task_queue_.size() || task_continuation_queue_.size() || destroyed.load();
        });
      }

      if (!task_continuation_queue_.empty()) {
        task = task_continuation_queue_.front();
        task_continuation_queue_.pop();
      } else if (!task_queue_.empty()) {
        task = task_queue_.front();
        task_queue_.pop();
      } else {
        break;
      }
    }
    while (true) {
      Task continuation = task_trait.run_task(task);
      if (continuation == task) {
        {
          std::unique_lock<mullion::mutex> lock(deps_mutex_);
          auto range = task_continuation_.equal_range(continuation);
          for (auto itr = range.first; itr != range.second; ++itr) {
            continuation_buffer.push_back(itr->second);
          }
          task_continuation_.erase(range.first, range.second);
          task_trait.set_done(continuation);
        }
        {
          std::unique_lock<mullion::mutex> lock(worker_mutex_);
          for (auto &task : continuation_buffer) {
            task_continuation_queue_.push(task);
          }
        }
        worker_cond_.notify_all();
        continuation_buffer.clear();
      } else {
        std::unique_lock<mullion::mutex> lock(deps_mutex_);
        // spurious dependency
        if (task_trait.get_done(continuation)) {
          continue;
        }
        task_continuation_.insert({continuation, task});
      }
      break;
    }
  }
};

template <typename Task>
void
task_scheduler<Task>::submit(Task task) {
  std::unique_lock<mullion::mutex> lock(worker_mutex_);
  task_queue_.push(task);
  worker_cond_.notify_one();
}

}; // namespace mullion
