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

// a shader's conversion or a pipeline's compile, done once: by a compile thread, or by the first thread that needs it
// before one began. D3D11 converts its shaders here and then compiles the pipelines of them. creating a D3D12 pipeline
// converts its shaders, which is where what is wrong with them shows, and leaves here Metal's own compile of the
// pipeline, the most of its cost, which a game creating its pipelines before it starts (an engine's pipeline
// precompile) waits on otherwise. a plain draw can record the binding while the job runs. Close resolves it before the
// list can execute.
// MULLION_D3D12_DEFER_PIPELINES, read once: 0 makes them when the pipeline is created, for A/B runs; draw leaves them
// to the first draw of each, with no compile threads (d3d12_deferred_pipelines)
class CompileJob {
public:
  explicit CompileJob(std::function<void()> make) : make_(std::move(make)) {}

  enum class Use { Immediate, Recording };

  // Close will need every pipeline the list records. move those ahead of speculative compiles, including
  // an archived pipeline on its first use. one the application never draws must stay lazy.
  static HRESULT
  Resolve(const std::shared_ptr<CompileJob> &job, Use use) {
    auto state = job->state_.load(std::memory_order_acquire);
    if (state == State::Done)
      return S_OK;
    if (state == State::NoMemory)
      return E_OUTOFMEMORY;
    if (use == Use::Recording &&
        ((state != State::Lazy && state != State::Queued) || Queue(job, Priority::Draw)))
      return S_FALSE;
    return job->Wait();
  }

  // out of memory also leaves what the job makes null, which is all D3D11 looks at
  HRESULT
  Wait() {
    auto state = state_.load(std::memory_order_acquire);
    if (state == State::Done)
      return S_OK;
    if (OnWorker() || InBackground())
      Finish(state, false);
    else
      pipeline_waits::Time([&] { Finish(state, false); });
    return state_.load(std::memory_order_acquire) == State::NoMemory ? E_OUTOFMEMORY : S_OK;
  }

  // one that has not begun is never made
  void
  Drop() {
    auto state = state_.load(std::memory_order_acquire);
    while (state < State::Running)
      if (state_.compare_exchange_strong(state, State::Running))
        return Make(true);
  }

  void
  Cancel() {
    Finish(state_.load(std::memory_order_acquire), true);
  }

  // Set before queueing. The pipeline owns its device until Cancel has joined any running job.
  void
  Speculative(const std::atomic<unsigned> &needed, unsigned left_out) {
    needed_ = &needed;
    left_out_ = left_out;
  }

  void
  Run() {
    auto state = state_.load(std::memory_order_acquire);
    if ((state != State::Queued && state != State::Requested) || !state_.compare_exchange_strong(state, State::Running))
      return;
    // TakeFuller will use a different pipeline for future draws. Keep this job for commands already
    // recorded, but don't spend a compiler on it unless one asks. Read the device only while Running.
    if (state == State::Queued && needed_ && (needed_->load() & left_out_)) {
      state_.store(State::Lazy, std::memory_order_release);
      state_.notify_all();
      return;
    }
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
    return !pool.draws.empty() || !pool.queue.empty() || pool.application_running;
  }

  // what a queued pipeline is for: a draw that is recorded, which goes first; one the application made and may draw
  // with; or one nothing waits for, which the compile threads take only when no other is queued, one at a time, at
  // background priority (a specialized pipeline). What a background compile queues itself is background too
  enum class Priority { Draw, Normal, Background };

  // queue it for the compile threads: one fewer than the CPUs, below normal priority, so the threads that create and
  // draw keep theirs
  static bool
  Queue(std::shared_ptr<CompileJob> pipeline, Priority priority = Priority::Normal) try {
    if (Mode() == "draw")
      return false;
    if (InBackground())
      priority = Priority::Background;
    auto &pool = Pool::Get();
    std::call_once(pool.start, [&pool] { mullion::thread([&pool] { pool.Work(); }).detach(); });
    {
      std::lock_guard lock(pool.mutex);
      auto &queue = priority == Priority::Draw ? pool.draws
                    : priority == Priority::Background ? pool.background
                                                       : pool.queue;
      queue.push_back(std::move(pipeline));
      auto &job = queue.back();
      auto state = job->state_.load(std::memory_order_acquire);
      // At most one promotion per job. The old queue entry can race this one or an immediate Wait.
      // Only the winner of the transition to Running touches the callable, including on cancellation.
      const auto desired = priority == Priority::Draw ? State::Requested : State::Queued;
      const bool promote = desired == State::Requested && state == State::Queued;
      if ((state != State::Lazy && !promote) || !job->state_.compare_exchange_strong(state, desired)) {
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
    // leave the job to the first thread that needs it, as in draw mode.
    return false;
  }

private:
  enum class State { Lazy, Queued, Requested, Running, Done, NoMemory };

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

  static bool &
  OnWorker() {
    static thread_local bool worker = false;
    return worker;
  }

  void
  Finish(State state, bool cancel) {
    struct Counted {
      const bool application;
      Counted(bool application) : application(application) { if (application) Waiting()++; }
      ~Counted() { if (application) Waiting()--; }
    } counted(!cancel && state != State::Done && !InBackground());
    // A worker may have left a speculative job lazy while this caller was waiting. Both a wait and a
    // cancellation must still finish it before returning.
    for (;;) {
      if (state == State::Done || state == State::NoMemory)
        return;
      if (state != State::Running) {
        if (state_.compare_exchange_strong(state, State::Running))
          return Make(cancel);
        continue;
      }
      if (OnWorker())
        Pool::Get().Block();
      state_.wait(state, std::memory_order_acquire);
      if (OnWorker())
        Pool::Get().Unblock();
      state = state_.load(std::memory_order_acquire);
    }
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
    std::deque<std::shared_ptr<CompileJob>> draws, queue, background;
    bool background_running = false;
    uint32_t application_running = 0;
    std::once_flag start;
    // the threads there are, those of them free for a job, and those that wait for another's job
    uint32_t threads = 1, idle = 1, blocked = 0;
    const uint32_t limit = qos::CompileLimit();

    // the last free worker opens a spare, outside the submission lock and off the submitting thread
    void
    Spare(std::unique_lock<mullion::mutex> &lock) {
      if (idle || threads - blocked >= limit)
        return;
      ++threads, ++idle;
      lock.unlock();
      bool started = true;
      try {
        mullion::thread([this] { Work(false); }).detach();
      } catch (const std::exception &error) {
        // still one of `threads`, so the pool keeps those it has without trying again for each job
        WARN("Cannot expand the compile threads: ", error.what());
        started = false;
      }
      lock.lock();
      idle -= !started;
    }

    void
    Block() {
      std::unique_lock lock(mutex);
      ++blocked;
      // a free thread may have left a speculative compile for the sake of the recorded draws
      queued.notify_one();
      Spare(lock);
    }

    void
    Unblock() {
      std::lock_guard lock(mutex);
      --blocked;
    }

    void
    Work(bool oldest = true) {
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
      qos::Compile();
      OnWorker() = true;
      std::unique_lock lock(mutex);
      for (;;) {
        queued.wait(lock, [&] {
          // Leave room for a recorded draw even if every speculative job is still in Metal.
          if (!draws.empty())
            return true;
          if (limit > 2 && application_running + background_running - blocked + 1 >= limit)
            return false;
          return !queue.empty() || (!background.empty() && !background_running);
        });
        --idle;
        bool low = draws.empty() && queue.empty();
        auto &from = !draws.empty() ? draws : low ? background : queue;
        // Leave one worker advancing the oldest precompiles. New pipelines (and especially their vertex
        // conversions) often belong to the frame being recorded, behind thousands left from loading.
        const bool recent = !oldest && &from == &queue;
        auto next = std::move(recent ? from.back() : from.front());
        if (recent)
          from.pop_back();
        else
          from.pop_front();
        if (low)
          background_running = true;
        else
          application_running++;
        Spare(lock);
        lock.unlock();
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
          if (!background.empty() && (!queue.empty() || !draws.empty()))
            queued.notify_one();
        } else {
          application_running--;
        }
        ++idle;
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
  const std::atomic<unsigned> *needed_ = nullptr;
  unsigned left_out_ = 0;
};

// an object's hold on the job that makes it, declared after what the job writes: it ends the job first
struct OwnedCompile {
  std::shared_ptr<CompileJob> job;

  ~OwnedCompile() {
    if (job)
      job->Cancel();
  }
};

} // namespace mullion
