#pragma once

#include "mullion_api.hpp"
#include "mullion_qos.hpp"
#include <atomic>
#include <functional>
#include <memory>
#include <utility>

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
    return state == State::Done ? S_OK : WaitFor(state);
  }

  // true only for the caller that prevented this job from starting
  MULLION_API bool Drop();
  MULLION_API void Cancel();

  // Set before queueing. The pipeline owns its device until Cancel has joined any running job.
  void
  Speculative(const std::atomic<unsigned> &needed, unsigned left_out) {
    needed_ = &needed;
    left_out_ = left_out;
  }

  static MULLION_API bool Enabled();

  // a thread of its own whose compiles nothing waits for (the pipeline replay): what it queues is background, and
  // what it waits for is not counted as the application's
  static MULLION_API void EnterBackground();

  // the application has pipelines queued, compiling or waited for. Metal compiles them all in one service, so a compile
  // nothing waits for that begins now takes its turn from them (240 pipelines beside the replay's 3
  // threads, begun at five moments of it: 4.5 s alone, 6.0 s when those do not yield, 4.7 s when they do; leaving two
  // seconds after the last one too gained nothing)
  static MULLION_API bool ApplicationCompiles();

  // what a queued pipeline is for: a draw that is recorded, which goes first; one the application made and may draw
  // with; or one nothing waits for, which the compile threads take only when no other is queued, one at a time, at
  // background priority (a specialized pipeline). What a background compile queues itself is background too
  enum class Priority { Draw, Normal, Background };

  // queue it for the compile threads: one fewer than the CPUs, below normal priority, so the threads that create and
  // draw keep theirs
  static MULLION_API bool Queue(std::shared_ptr<CompileJob> pipeline, Priority priority = Priority::Normal);

private:
  enum class State : uint64_t { Lazy, Queued, Requested, Running, Awaited, Done, NoMemory };
  static_assert(sizeof(std::atomic<State>) == sizeof(uint64_t) && std::atomic<State>::is_always_lock_free);
  struct Pool;

  MULLION_API HRESULT WaitFor(State state);
  void Run();
  void Finish(State state, bool cancel);
  void Make(bool cancel);
  void Publish(State result);

  std::function<void()> make_;
  alignas(8) std::atomic<State> state_ = State::Lazy;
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
