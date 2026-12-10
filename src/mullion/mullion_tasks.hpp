#pragma once

#include "thread.hpp"
#include "util_env.hpp"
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

  uint64_t
  get_running_threads() {
    return running.load(std::memory_order_relaxed);
  }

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
  std::atomic_uint64_t running = 0;
  uint64_t threads;
  uint64_t max_threads;
};

template <typename Task> task_scheduler<Task>::task_scheduler() {
  max_threads = mullion::thread::hardware_concurrency() * 2;
  /* MULLION_COMPILER_THREADS=N caps the shader/pipeline compiler workers (default 2x cores). */
  {
    auto v = env::getEnvVar("MULLION_COMPILER_THREADS");
    uint64_t n = 0;
    for (char c : v) { if ((unsigned)(c - '0') > 9) break; n = n * 10 + (uint64_t)(c - '0'); }
    if (n > 0) max_threads = n;
  }
  workers_.reserve(max_threads);
  threads = max_threads == 1 ? 1 : 2;

  for (unsigned i = 0; i < threads; i++) {
    workers_.emplace_back([this]() { worker_func(); });
  }
}

template <typename Task> task_scheduler<Task>::~task_scheduler() {
  {
    std::lock_guard<mullion::mutex> lock(worker_mutex_);
    destroyed.store(true);
    // a running task can submit a dependency while the workers are being joined
    max_threads = threads;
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
  {
    auto p = env::getEnvVar("MULLION_COMPILER_PRIORITY");
    int prio = THREAD_PRIORITY_TIME_CRITICAL;
    if (p == "low") prio = THREAD_PRIORITY_BELOW_NORMAL;
    else if (p == "normal") prio = THREAD_PRIORITY_NORMAL;
    SetThreadPriority(GetCurrentThread(), prio);
  }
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
    running.fetch_add(1, std::memory_order_relaxed);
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
    running.fetch_sub(1, std::memory_order_relaxed);
  }
};

template <typename Task>
void
task_scheduler<Task>::submit(Task task) {
  std::unique_lock<mullion::mutex> lock(worker_mutex_);
  task_queue_.push(task);

  if (running.load(std::memory_order_relaxed) == threads && threads < max_threads) {
    workers_.emplace_back([this]() { worker_func(); });
    threads++;
  }

  worker_cond_.notify_one();
}

}; // namespace mullion
