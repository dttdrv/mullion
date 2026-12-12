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
// a plain draw can record the binding while the job runs. Close resolves it before the list can execute.
// MULLION_D3D12_DEFER_PIPELINES, read once: 0 makes them when the pipeline is created, for A/B runs; draw leaves them
// to the first draw of each, with no compile threads (d3d12_deferred_pipelines)
class DeferredPipeline {
public:
  explicit DeferredPipeline(std::function<void()> make) : make_(std::move(make)) {}

  enum class Use { Immediate, Recording };

  bool
  Wait(Use use = Use::Immediate) {
    auto state = state_.load(std::memory_order_acquire);
    if (state == State::Done)
      return true;
    if (use == Use::Recording && state != State::Lazy)
      return false;
    if (!pipeline_waits::Enabled()) {
      Finish(state, false);
    } else {
      auto start = std::chrono::steady_clock::now();
      Finish(state, false);
      pipeline_waits::Waited(std::chrono::steady_clock::now() - start);
    }
    return true;
  }

  void
  Cancel() {
    Finish(state_.load(std::memory_order_acquire), true);
  }

  void
  Run() {
    auto state = State::Queued;
    if (state_.compare_exchange_strong(state, State::Running))
      Make(false);
  }

  static bool
  Enabled() {
    return Mode() != "0";
  }

  // what a queued pipeline is for: one a draw will wait for (the application's), or one nothing waits for, which the
  // compile threads take only when no other is queued, one at a time, at background priority (a specialized
  // pipeline). What a background compile queues itself is background too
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
    {
      std::lock_guard lock(pool.mutex);
      pipeline->state_.store(State::Queued, std::memory_order_relaxed);
      (priority == Priority::Background ? pool.background : pool.queue).push_back(std::move(pipeline));
    }
    pool.queued.notify_one();
  }

private:
  // an archive hit stays lazy. only jobs actually offered to the pool can overlap recording.
  enum class State { Lazy, Queued, Running, Done };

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
  Finish(State state, bool cancel) {
    if ((state == State::Lazy || state == State::Queued) && state_.compare_exchange_strong(state, State::Running))
      Make(cancel);
    else if (state == State::Running)
      state_.wait(state, std::memory_order_acquire);
  }

  void
  Make(bool cancel) {
    if (!cancel)
      make_();
    make_ = nullptr;
    state_.store(State::Done, std::memory_order_release);
    state_.notify_all();
  }

  struct Pool {
    mullion::mutex mutex;
    mullion::condition_variable queued;
    std::deque<std::shared_ptr<DeferredPipeline>> queue, background;
    std::vector<mullion::thread> threads;
    // background compiles under way: one at a time
    uint32_t background_running = 0;

    bool
    Ready() const {
      return !queue.empty() || (!background.empty() && !background_running);
    }

    // never destroyed: a process may end with pipelines still queued, which nothing waits for then
    static Pool &
    Get() {
      static Pool *pool = [] {
        auto pool = new Pool();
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
  std::atomic<State> state_ = State::Lazy;
};

} // namespace mullion
