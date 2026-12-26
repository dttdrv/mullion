#pragma once

#include "mullion_qos.hpp"
#include "thread.hpp"
#include "util_cpu_fence.hpp"
#include <mutex>
#include <queue>
#include <unordered_map>
#include <vector>

namespace mullion {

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

  CpuMutex mutex_;
  Idle *idle_ = nullptr;
  bool stopping_ = false;
  std::queue<ThreadpoolWork *> tasks_, resumed_;
  std::unordered_multimap<ThreadpoolWork *, ThreadpoolWork *> blocked_;
  std::vector<thread> workers_;
  size_t busy_ = 0, reserved_ = 1;

  // the waiting worker owns the node until it regains the queue lock.
  void wake() {
    if (idle_) {
      auto worker = idle_;
      idle_ = worker->next;
      worker->ready.signal();
    }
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
      // the last available worker opens one more slot. keep thread creation off the submitting thread and
      // outside the queue lock, including when a deferred context submits the first draw.
      if (++busy_ == reserved_ && reserved_ < workers_.size()) {
        auto &slot = workers_[reserved_++];
        lock.unlock();
        try {
          slot = thread([this] { run(); });
        } catch (const std::exception &error) {
          // leave the slot reserved so this device keeps its working pool without retrying on each task.
          WARN("Cannot expand the shader compiler pool: ", error.what());
        }
        lock.lock();
      }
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
      --busy_;
    }
  }

public:
  PipelineCompiler() {
    auto cores = thread::hardware_concurrency();
    workers_.resize(cores > 1 ? cores - 1 : 1);
    workers_.front() = thread([this] { run(); });
  }

  ~PipelineCompiler() {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
      while (idle_)
        wake();
    }
    // slots never move. a worker only starts a later slot, so join its creator before reading each handle.
    for (auto &worker : workers_)
      if (worker.joinable())
        worker.join();
  }

  void submit(ThreadpoolWork *task) {
    std::lock_guard lock(mutex_);
    tasks_.push(task);
    wake();
  }
};

} // namespace mullion
