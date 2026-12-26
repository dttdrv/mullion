#pragma once

#include "mullion_qos.hpp"
#include "thread.hpp"
#include "util_env.hpp"
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <new>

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

  // an archived pipeline joins the queue on its first recorded use. opening its file may take
  // longer than recording the list, but a pipeline that is never drawn must stay lazy.
  static HRESULT
  Resolve(const std::shared_ptr<DeferredPipeline> &job, Use use) {
    auto state = job->state_.load(std::memory_order_acquire);
    if (state == State::Done)
      return S_OK;
    if (state == State::NoMemory)
      return E_OUTOFMEMORY;
    if (use == Use::Recording && (state != State::Lazy || Queue(job)))
      return S_FALSE;
    return job->Wait();
  }

  [[nodiscard]] HRESULT
  Wait() {
    auto state = state_.load(std::memory_order_acquire);
    if (state == State::Done)
      return S_OK;
    pipeline_waits::Time([&] { Finish(state, false); });
    return state_.load(std::memory_order_acquire) == State::NoMemory ? E_OUTOFMEMORY : S_OK;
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

  // a thread of its own whose compiles nothing waits for (the pipeline replay): what it queues is background, and
  // what it waits for is not counted as the application's
  static void
  EnterBackground() {
    InBackground() = true;
  }

  // the application has pipelines queued, compiling or waited for. Metal compiles them all in one service, so a compile
  // nothing waits for that begins now takes its turn from them (240 pipelines beside the replay's 3
  // threads, begun at five moments of it: 4.5 s alone, 6.0 s when those do not yield, 4.7 s when they do; leaving two
  // seconds after the last one too gained nothing)
  static bool
  ApplicationCompiles() {
    if (Waiting().load(std::memory_order_relaxed))
      return true;
    auto &pool = Pool::Get();
    std::lock_guard lock(pool.mutex);
    return !pool.queue.empty() || pool.application_running;
  }

  // what a queued pipeline is for: one a draw will wait for (the application's), or one nothing waits for, which the
  // compile threads take only when no other is queued, one at a time, at background priority (a specialized
  // pipeline). What a background compile queues itself is background too
  enum class Priority { Normal, Background };

  // queue it for the compile threads: one fewer than the CPUs, below normal priority, so the threads that create and
  // draw keep theirs
  static bool
  Queue(std::shared_ptr<DeferredPipeline> pipeline, Priority priority = Priority::Normal) try {
    if (Mode() == "draw")
      return false;
    if (InBackground())
      priority = Priority::Background;
    auto &pool = Pool::Get();
    std::call_once(pool.start, [&pool] { mullion::thread([&pool] { pool.Work(); }).detach(); });
    {
      std::lock_guard lock(pool.mutex);
      auto &queue = priority == Priority::Background ? pool.background : pool.queue;
      queue.push_back(std::move(pipeline));
      auto state = State::Lazy;
      if (!queue.back()->state_.compare_exchange_strong(state, State::Queued)) {
        queue.pop_back();
        return true;
      }
    }
    pool.queued.notify_one();
    return true;
  } catch (const MTLD3DError &) {
    // thread creation failed before publishing the job
    return false;
  } catch (const std::bad_alloc &) {
    // leave the job for synchronous use, as in draw mode.
    return false;
  }

private:
  enum class State { Lazy, Queued, Running, Done, NoMemory };

  static const std::string &
  Mode() {
    static const std::string mode = env::getEnvVar("MULLION_D3D12_DEFER_PIPELINES");
    return mode;
  }

  // the application's threads that wait for a pipeline, or make it themselves
  static std::atomic<uint32_t> &
  Waiting() {
    static std::atomic<uint32_t> waiting{0};
    return waiting;
  }

  static bool &
  InBackground() {
    static thread_local bool background = false;
    return background;
  }

  void
  Finish(State state, bool cancel) {
    struct Counted {
      const bool application;
      Counted(bool application) : application(application) { if (application) Waiting()++; }
      ~Counted() { if (application) Waiting()--; }
    } counted(!cancel && state != State::Done && !InBackground());
    // a recording thread can have queued the lazy job since an immediate use saw it.
    while (state == State::Lazy || state == State::Queued)
      if (state_.compare_exchange_strong(state, State::Running)) {
        Make(cancel);
        return;
      }
    if (state == State::Running)
      state_.wait(state, std::memory_order_acquire);
  }

  void
  Make(bool cancel) {
    auto result = State::Done;
    try {
      if (!cancel)
        make_();
    } catch (const std::bad_alloc &) {
      result = State::NoMemory;
    }
    make_ = nullptr;
    state_.store(result, std::memory_order_release);
    state_.notify_all();
  }

  struct Pool {
    mullion::mutex mutex;
    mullion::condition_variable queued;
    std::deque<std::shared_ptr<DeferredPipeline>> queue, background;
    bool background_running = false;
    uint32_t application_running = 0;
    std::once_flag start;
    uint32_t reserved = 1;
    const uint32_t limit = qos::CompileLimit();

    void
    Work() {
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
      qos::Compile();
      std::unique_lock lock(mutex);
      for (;;) {
        queued.wait(lock, [&] { return !queue.empty() || (!background.empty() && !background_running); });
        bool low = queue.empty();
        auto &from = low ? background : queue;
        auto next = std::move(from.front());
        from.pop_front();
        if (low)
          background_running = true;
        else
          application_running++;
        // like the D11 compiler, the last free worker opens a spare outside the submission lock
        const bool expand = reserved < limit && application_running + background_running == reserved;
        if (expand)
          ++reserved;
        lock.unlock();
        if (expand) {
          try {
            mullion::thread([this] { Work(); }).detach();
          } catch (const std::exception &error) {
            WARN("Cannot expand the pipeline compiler pool: ", error.what());
          }
        }
        if (low) {
          SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
          qos::Background();
          InBackground() = true;
        }
        next->Run();
        next.reset();
        if (low) {
          InBackground() = false;
          SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
          qos::Compile();
        }
        lock.lock();
        if (low) {
          background_running = false;
          if (!background.empty() && !queue.empty())
            queued.notify_one();
        } else {
          application_running--;
        }
      }
    }

    // never destroyed: the process may end with jobs still queued.
    static Pool &
    Get() {
      static Pool *pool = new Pool();
      return *pool;
    }
  };

  std::function<void()> make_;
  std::atomic<State> state_ = State::Lazy;
};

} // namespace mullion
