#include "mullion_compile.hpp"
#include "thread.hpp"
#include "util_cpu_fence.hpp"
#include "util_env.hpp"
#include <deque>
#include <new>

namespace mullion {

namespace {

enum class CompileMode { Immediate, Queued, Draw };

CompileMode
Mode() {
  static constinit CpuOnce once;
  static constinit CompileMode mode{};
  once([] {
    auto setting = env::getEnvVar("MULLION_D3D12_DEFER_PIPELINES");
    mode = setting == "0" ? CompileMode::Immediate : setting == "draw" ? CompileMode::Draw : CompileMode::Queued;
  });
  return mode;
}

std::atomic<uint32_t> waiting{0};
thread_local bool background_thread = false;
thread_local bool worker = false;

} // namespace

struct CompileJob::Pool {
  // each parked worker has its own native wake. Wine thread alerts can be consumed by the translator.
  struct Sleeper {
    CpuFence ready;
    Sleeper *next = nullptr;
  };
  CpuMutex mutex;
  Sleeper *first = nullptr;
  Sleeper **tail = &first;
  std::deque<std::shared_ptr<CompileJob>> draws, queue, background;
  bool background_running = false;
  uint32_t application_running = 0;
  bool started = false;
  // the threads there are, those of them free for a job, and those that wait for another's job
  uint32_t threads = 1, idle = 1, blocked = 0;
  const uint32_t limit = qos::CompileLimit();

  // called under mutex. the worker takes it again before its fence goes out of scope.
  void
  WakeOne() {
    if (auto *worker = first) {
      first = worker->next;
      if (!first)
        tail = &first;
      worker->ready.signal(1);
    }
  }

  // the last free worker opens a spare, outside the submission lock and off the submitting thread
  void
  Spare(std::unique_lock<CpuMutex> &lock) {
    if (idle || threads - blocked >= limit)
      return;
    ++threads, ++idle;
    lock.unlock();
    bool spawned = true;
    try {
      mullion::thread([this] { Work(false); }).detach();
    } catch (const std::exception &error) {
      // still one of `threads`, so the pool keeps those it has without trying again for each job
      WARN("Cannot expand the compile threads: ", error.what());
      spawned = false;
    }
    lock.lock();
    idle -= !spawned;
  }

  void
  Block() {
    std::unique_lock lock(mutex);
    ++blocked;
    // a free thread may have left a speculative compile for the sake of the recorded draws
    WakeOne();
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
    worker = true;
    std::unique_lock lock(mutex);
    auto ready = [&] {
      // leave room for a recorded draw even if every speculative job is still in Metal.
      if (!draws.empty())
        return true;
      if (limit > 2 && application_running + background_running - blocked + 1 >= limit)
        return false;
      return !queue.empty() || (!background.empty() && !background_running);
    };
    for (;;) {
      while (!ready()) {
        Sleeper sleeper;
        *tail = &sleeper;
        tail = &sleeper.next;
        lock.unlock();
        sleeper.ready.wait(1);
        lock.lock();
      }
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
        background_thread = true;
      }
      next->Run();
      next.reset();
      if (low) {
        background_thread = false;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        qos::Compile();
      }
      lock.lock();
      if (low) {
        background_running = false;
        if (!background.empty() && (!queue.empty() || !draws.empty()))
          WakeOne();
      } else {
        application_running--;
      }
      ++idle;
    }
  }

  // never destroyed: the process may end with jobs still queued.
  static Pool &
  Get() {
    static constinit CpuOnce once;
    static constinit Pool *pool = nullptr;
    once([] { pool = new Pool(); });
    return *pool;
  }
};

bool
CompileJob::Enabled() {
  return Mode() != CompileMode::Immediate;
}

void
CompileJob::EnterBackground() {
  background_thread = true;
}

bool
CompileJob::ApplicationCompiles() {
  if (waiting.load(std::memory_order_relaxed))
    return true;
  auto &pool = Pool::Get();
  std::lock_guard lock(pool.mutex);
  return !pool.draws.empty() || !pool.queue.empty() || pool.application_running;
}

bool
CompileJob::Queue(std::shared_ptr<CompileJob> pipeline, Priority priority) try {
  if (Mode() == CompileMode::Draw)
    return false;
  if (background_thread)
    priority = Priority::Background;
  auto &pool = Pool::Get();
  {
    std::lock_guard lock(pool.mutex);
    if (!pool.started) {
      mullion::thread([&pool] { pool.Work(); }).detach();
      pool.started = true;
    }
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
    pool.WakeOne();
  }
  return true;
} catch (const MTLD3DError &) {
  // thread creation failed before publishing the job
  return false;
} catch (const std::bad_alloc &) {
  // leave the job to the first thread that needs it, as in draw mode.
  return false;
}

void
CompileJob::Run() {
  auto state = state_.load(std::memory_order_acquire);
  if ((state != State::Queued && state != State::Requested) || !state_.compare_exchange_strong(state, State::Running))
    return;
  // TakeFuller will use a different pipeline for future draws. Keep this job for commands already
  // recorded, but don't spend a compiler on it unless one asks. Read the device only while Running.
  if (state == State::Queued && needed_ && (needed_->load() & left_out_)) {
    Publish(State::Lazy);
    return;
  }
  Make(false);
}

HRESULT
CompileJob::WaitFor(State state) {
  if (worker || background_thread)
    Finish(state, false);
  else
    pipeline_waits::Time([&] { Finish(state, false); });
  return state_.load(std::memory_order_acquire) == State::NoMemory ? E_OUTOFMEMORY : S_OK;
}

bool
CompileJob::Drop() {
  auto state = state_.load(std::memory_order_acquire);
  while (state < State::Running)
    if (state_.compare_exchange_strong(state, State::Running)) {
      Make(true);
      return true;
    }
  return false;
}

void
CompileJob::Cancel() {
  Finish(state_.load(std::memory_order_acquire), true);
}

void
CompileJob::Finish(State state, bool cancel) {
  struct Counted {
    const bool application;
    Counted(bool application) : application(application) { if (application) waiting++; }
    ~Counted() { if (application) waiting--; }
  } counted(!cancel && state != State::Done && !background_thread);
  // A worker may have left a speculative job lazy while this caller was waiting. Both a wait and a
  // cancellation must still finish it before returning.
  for (;;) {
    if (state == State::Done || state == State::NoMemory)
      return;
    if (state < State::Running) {
      if (state_.compare_exchange_strong(state, State::Running))
        return Make(cancel);
      continue;
    }
    if (state == State::Running && !state_.compare_exchange_strong(state, State::Awaited))
      continue;
    if (worker)
      Pool::Get().Block();
    WMTWaitForCPUValue(&state_, uint64_t(State::Awaited));
    if (worker)
      Pool::Get().Unblock();
    state = state_.load(std::memory_order_acquire);
  }
}

void
CompileJob::Make(bool cancel) {
  auto result = State::Done;
  try {
    if (!cancel)
      make_();
  } catch (const std::bad_alloc &) {
    result = State::NoMemory;
  }
  make_ = nullptr;
  Publish(result);
}

void
CompileJob::Publish(State result) {
  if (state_.exchange(result, std::memory_order_release) == State::Awaited)
    WMTWakeCPUWaiters(&state_);
}

} // namespace mullion
