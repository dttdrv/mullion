#include "mullion_compile.hpp"
#include "thread.hpp"
#include "util_env.hpp"
#include <deque>
#include <new>

namespace mullion {

namespace {

const std::string &
Mode() {
  static const std::string mode = env::getEnvVar("MULLION_D3D12_DEFER_PIPELINES");
  return mode;
}

std::atomic<uint32_t> waiting{0};
thread_local bool background_thread = false;
thread_local bool worker = false;

} // namespace

struct CompileJob::Pool {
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
    worker = true;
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

bool
CompileJob::Enabled() {
  return Mode() != "0";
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
  if (Mode() == "draw")
    return false;
  if (background_thread)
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

void
CompileJob::Run() {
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
    if (state != State::Running) {
      if (state_.compare_exchange_strong(state, State::Running))
        return Make(cancel);
      continue;
    }
    if (worker)
      Pool::Get().Block();
    state_.wait(state, std::memory_order_acquire);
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
  state_.store(result, std::memory_order_release);
  state_.notify_all();
}

} // namespace mullion
