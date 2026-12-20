#pragma once

#include "mullion_qos.hpp"
#include "thread.hpp"
#include <mutex>
#include <queue>
#include <unordered_map>
#include <vector>

namespace mullion {

// keep waits between compiler workers out of Wine's per-thread alerts.
class CompilerMutex {
  enum State : uint64_t { Free, Held, Contended };
  static_assert(sizeof(std::atomic<State>) == sizeof(uint64_t) && std::atomic<State>::is_always_lock_free);
  alignas(8) std::atomic<State> state_{Free};

public:
  void lock() {
    auto expected = Free;
    if (state_.compare_exchange_strong(expected, Held, std::memory_order_acquire, std::memory_order_relaxed))
      return;
    while (state_.exchange(Contended, std::memory_order_acquire) != Free)
      WMTWaitForCPUValue(&state_, Contended);
  }

  void unlock() {
    if (state_.exchange(Free, std::memory_order_release) == Contended)
      WMTWakeCPUWaiters(&state_);
  }
};

class Completion {
  enum State : uint64_t { Pending, Waiting, Ready };
  static_assert(sizeof(std::atomic<State>) == sizeof(uint64_t) && std::atomic<State>::is_always_lock_free);
  alignas(8) std::atomic<State> state_{Pending};

public:
  bool ready() const { return state_.load(std::memory_order_acquire) == Ready; }

  void wait() {
    auto expected = Pending;
    if (state_.compare_exchange_strong(expected, Waiting, std::memory_order_acquire) || expected == Waiting)
      while (!ready())
        WMTWaitForCPUValue(&state_, Waiting);
  }

  void signal() {
    if (state_.exchange(Ready, std::memory_order_release) == Waiting)
      WMTWakeCPUWaiters(&state_);
  }
};

class ThreadpoolWork {
public:
  virtual ~ThreadpoolWork() = default;
  virtual ThreadpoolWork *RunThreadpoolWork() = 0;
  bool GetIsDone() const { return ready_.ready(); }
  void SetDone() { ready_.signal(); }
  void WaitDone() {
    if (!GetIsDone())
      pipeline_waits::Time([&] { ready_.wait(); });
  }

private:
  Completion ready_;
};

class PipelineCompiler {
  struct Idle {
    Completion ready;
    Idle *next;
  };

  CompilerMutex mutex_;
  Idle *idle_ = nullptr;
  bool stopping_ = false;
  std::queue<ThreadpoolWork *> tasks_, resumed_;
  std::unordered_multimap<ThreadpoolWork *, ThreadpoolWork *> blocked_;
  std::vector<thread> workers_;

  // the waiting worker owns the node until it regains the queue lock.
  void wake() {
    if (idle_) {
      auto worker = idle_;
      idle_ = worker->next;
      worker->ready.signal();
    }
  }

  void stop() {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
      while (idle_)
        wake();
    }
    for (auto &worker : workers_)
      worker.join();
  }

  void run() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    qos::Compile();
    std::unique_lock lock(mutex_);
    while (!stopping_) {
      if (tasks_.empty() && resumed_.empty()) {
        Idle worker{{}, idle_};
        idle_ = &worker;
        lock.unlock();
        worker.ready.wait();
        lock.lock();
        continue;
      }

      auto &queue = resumed_.empty() ? tasks_ : resumed_;
      auto task = queue.front();
      queue.pop();
      while (!stopping_) {
        lock.unlock();
        auto dependency = task->RunThreadpoolWork();
        lock.lock();
        if (dependency != task) {
          if (dependency->GetIsDone())
            continue;
          blocked_.emplace(dependency, task);
          break;
        }

        task->SetDone();
        auto [first, last] = blocked_.equal_range(task);
        // this worker takes the first ready pipeline itself.
        for (auto entry = first; entry != last; ++entry) {
          resumed_.push(entry->second);
          if (entry != first)
            wake();
        }
        blocked_.erase(first, last);
        break;
      }
    }
  }

public:
  PipelineCompiler() {
    auto cores = thread::hardware_concurrency();
    auto count = cores > 1 ? cores - 1 : 1;
    workers_.reserve(count);
    try {
      for (uint32_t i = 0; i < count; ++i)
        workers_.emplace_back([this] { run(); });
    } catch (...) {
      stop();
      throw;
    }
  }

  ~PipelineCompiler() { stop(); }

  void submit(ThreadpoolWork *task) {
    std::lock_guard lock(mutex_);
    tasks_.push(task);
    wake();
  }
};

} // namespace mullion
