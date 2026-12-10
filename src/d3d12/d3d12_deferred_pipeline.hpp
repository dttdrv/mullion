#pragma once

#include "mullion_qos.hpp"
#include "thread.hpp"
#include "util_env.hpp"
#include <atomic>
#include <deque>
#include <functional>
#include <memory>

namespace mullion {

// a graphics pipeline's Metal pipeline, made on a compile thread. Creating a D3D12 pipeline converts its shaders, which
// is where what is wrong with them shows, and leaves to these threads Metal's own compile of the pipeline, the most of
// its cost, which a game creating its pipelines before it starts (an engine's pipeline precompile) waits on otherwise.
// The first draw of the pipeline waits for it, or makes it itself when no compile thread has begun it.
// MULLION_D3D12_DEFER_PIPELINES, read once: 0 makes them when the pipeline is created, for A/B runs; draw leaves them
// to the first draw of each, with no compile threads (d3d12_deferred_pipelines)
class DeferredPipeline : public std::enable_shared_from_this<DeferredPipeline> {
public:
  explicit DeferredPipeline(std::function<void()> make) : make_(std::move(make)) {}

  // the Metal pipeline is made: made now on this thread when no compile thread has begun it
  void
  Wait() {
    if (done_.load(std::memory_order_acquire))
      return;
    if (pipeline_waits::Enabled()) {
      auto start = std::chrono::steady_clock::now();
      WaitSlow();
      pipeline_waits::Waited(std::chrono::steady_clock::now() - start);
      return;
    }
    WaitSlow();
  }

  // true when the Metal pipeline is made. With MULLION_ASYNC_PSO=1, false when it is
  // still compiling (left queued or running for the compile pool) instead of waiting:
  // the draw is then skipped and shows up a frame or two later. Ported from DXMT owfix patch 01.
  bool
  TryWait() {
    if (done_.load(std::memory_order_acquire))
      return true;
    if (!AsyncEnabled()) {
      Wait();
      return true;
    }
    {
      std::lock_guard lock(mutex_);
      if (state_ == State::Done)
        return true;
      if (queued_.load(std::memory_order_acquire))
        return false; // queued or running on the compile pool: skip this draw, it shows up when ready
    }
    // never queued (its key is in the archive, so Defer left it to the first draw): queue it for the compile
    // pool and skip this draw, so even the archive lookup happens off the draw thread
    if (Mode() == "draw") {
      Wait();
      return true;
    }
    Queue(shared_from_this());
    return false;
  }

private:
  void
  WaitSlow() {
    std::unique_lock lock(mutex_);
    if (state_ == State::Queued) {
      state_ = State::Running;
      lock.unlock();
      Make();
      return;
    }
    made_.wait(lock, [&] { return state_ == State::Done; });
  }

public:
  // the pipeline it makes goes: a compile that has not begun is dropped, and one under way finished
  void
  Cancel() {
    std::unique_lock lock(mutex_);
    if (state_ == State::Queued) {
      state_ = State::Done;
      make_ = nullptr;
      done_.store(true, std::memory_order_release);
      return;
    }
    made_.wait(lock, [&] { return state_ == State::Done; });
  }

  // a compile thread's turn: nothing when a draw has taken it already, or the pipeline is gone
  void
  Run() {
    {
      std::lock_guard lock(mutex_);
      if (state_ != State::Queued)
        return;
      state_ = State::Running;
    }
    Make();
  }

  static bool
  Enabled() {
    return Mode() != "0";
  }

  // MULLION_ASYNC_PSO=1: draws skip pipelines that are still compiling instead of waiting (TryWait)
  static bool
  AsyncEnabled() {
    static const bool on = env::getEnvVar("MULLION_ASYNC_PSO") == "1";
    return on;
  }

  // what a queued pipeline is for: one a draw will wait for (the application's), or one nothing waits for, which the
  // compile threads take only when no other is queued, MULLION_BACKGROUND_COMPILE_THREADS (1) at a time, at background
  // priority (a MULLION_SPECIALIZE pipeline). What a background compile queues itself is background too
  enum class Priority { Normal, Background };

  // queue it for the compile threads: one fewer than the CPUs, below normal priority, so the threads that create and
  // draw keep theirs
  static void
  Queue(std::shared_ptr<DeferredPipeline> pipeline, Priority priority = Priority::Normal) {
    if (Mode() == "draw")
      return;
    if (InBackground())
      priority = Priority::Background;
    auto &pool = Pool::Get();
    pipeline->queued_.store(true, std::memory_order_release);
    {
      std::lock_guard lock(pool.mutex);
      (priority == Priority::Background ? pool.background : pool.queue).push_back(std::move(pipeline));
    }
    pool.queued.notify_one();
  }

private:
  enum class State { Queued, Running, Done };

  static const std::string &
  Mode() {
    static const std::string mode = env::getEnvVar("MULLION_D3D12_DEFER_PIPELINES");
    return mode;
  }

  static bool &
  InBackground() {
    static thread_local bool background = false;
    return background;
  }

  void
  Make() {
    make_();
    // what it holds (the pipeline object it makes the Metal pipeline of) goes with it
    make_ = nullptr;
    {
      std::lock_guard lock(mutex_);
      state_ = State::Done;
    }
    done_.store(true, std::memory_order_release);
    made_.notify_all();
  }

  struct Pool {
    mullion::mutex mutex;
    mullion::condition_variable queued;
    std::deque<std::shared_ptr<DeferredPipeline>> queue, background;
    std::vector<mullion::thread> threads;
    // background compiles under way, and how many may be
    uint32_t background_running = 0, background_threads = 1;

    bool
    Ready() const {
      return !queue.empty() || (!background.empty() && background_running < background_threads);
    }

    // never destroyed: a process may end with pipelines still queued, which nothing waits for then
    static Pool &
    Get() {
      static Pool *pool = [] {
        auto pool = new Pool();
        if (auto value = env::getEnvVar("MULLION_BACKGROUND_COMPILE_THREADS"); !value.empty())
          pool->background_threads = std::max(1, atoi(value.c_str()));
        uint32_t count = std::max<uint32_t>(1, mullion::thread::hardware_concurrency() - 1);
        for (uint32_t i = 0; i < count; i++) {
          pool->threads.emplace_back([pool] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            qos::Compile();
            for (;;) {
              std::shared_ptr<DeferredPipeline> next;
              bool background = false;
              {
                std::unique_lock lock(pool->mutex);
                pool->queued.wait(lock, [&] { return pool->Ready(); });
                // the application's first: a draw may wait for it
                background = pool->queue.empty();
                auto &from = background ? pool->background : pool->queue;
                next = std::move(from.front());
                from.pop_front();
                if (background)
                  pool->background_running++;
              }
              if (!background) {
                next->Run();
                continue;
              }
              SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
              qos::Background();
              InBackground() = true;
              next->Run();
              next = nullptr;
              InBackground() = false;
              SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
              qos::Compile();
              {
                std::lock_guard lock(pool->mutex);
                pool->background_running--;
              }
              // another background compile may begin now, on any thread waiting
              pool->queued.notify_all();
            }
          });
          pool->threads.back().detach();
        }
        return pool;
      }();
      return *pool;
    }
  };

  std::function<void()> make_;
  mullion::mutex mutex_;
  mullion::condition_variable made_;
  State state_ = State::Queued;
  std::atomic_bool done_ = false;
  std::atomic_bool queued_ = false;
};

} // namespace mullion
