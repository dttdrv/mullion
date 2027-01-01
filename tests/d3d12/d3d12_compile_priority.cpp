// A recorded draw has to resolve its Metal state by Close. When there are at least three workers,
// speculative compilation must leave one free for it. Hold ordinary jobs on a gate, request one
// already behind them and check it runs exactly once before the gate opens.
#include "d3d12_test.hpp"
#include "../../src/d3d12/d3d12_deferred_pipeline.hpp"
#include <chrono>
#include <condition_variable>
#include <mutex>

mullion::Logger mullion::Logger::s_instance("d3d12_compile_priority.log");

int
main() {
  using Job = mullion::DeferredPipeline;
  using namespace std::chrono_literals;

  const auto limit = mullion::qos::CompileLimit();
  std::mutex lock;
  std::condition_variable changed;
  unsigned running = 0, made = 0;
  bool release = false;
  std::vector<std::shared_ptr<Job>> blocked;
  if (limit > 2) {
    for (unsigned i = 0; i < limit; ++i) {
      auto job = std::make_shared<Job>([&] {
        std::unique_lock guard(lock);
        ++running;
        changed.notify_all();
        changed.wait(guard, [&] { return release; });
      });
      if (!expect(Job::Queue(job), "queued ordinary job %u", i))
        break;
      blocked.push_back(job);
    }
    std::unique_lock guard(lock);
    expect(changed.wait_for(guard, 10s, [&] { return running >= limit - 1; }), "ordinary workers started");
  }
  auto draw = std::make_shared<Job>([&] {
    std::lock_guard guard(lock);
    ++made;
    changed.notify_all();
  });
  expect(Job::Queue(draw), "queued the pipeline before the draw");
  expect(SUCCEEDED(Job::Resolve(draw, Job::Use::Recording)), "recorded the draw");
  expect(SUCCEEDED(Job::Resolve(draw, Job::Use::Recording)), "recorded another draw of the same pipeline");
  {
    std::unique_lock guard(lock);
    expect(changed.wait_for(guard, 5s, [&] { return made != 0; }), "the draw ran ahead of queued compiles");
    release = true;
  }
  changed.notify_all();
  for (auto &job : blocked)
    expect(SUCCEEDED(job->Wait()), "ordinary compile finished");
  expect(SUCCEEDED(draw->Wait()), "the recorded pipeline was ready at close");
  expect(made == 1, "the draw compiled %u times", made);

  // A sampler made after the prediction leaves that compile unnecessary, unless a list already needs it.
  std::atomic<unsigned> needed{1}, runs{0};
  auto stale = std::make_shared<Job>([&] { ++runs; });
  stale->Speculative(needed, 1);
  expect(Job::Queue(stale), "queued the speculative pipeline");
  auto until = GetTickCount64() + 5000;
  while (Job::ApplicationCompiles() && GetTickCount64() < until)
    Sleep(1);
  expect(!Job::ApplicationCompiles() && !runs.load(), "left the obsolete prediction lazy");
  expect(SUCCEEDED(Job::Resolve(stale, Job::Use::Recording)), "a list still uses the earlier variant");
  expect(SUCCEEDED(stale->Wait()) && runs.load() == 1, "the list compiled the earlier variant once");

  auto unused = std::make_shared<Job>([&] { ++runs; });
  unused->Speculative(needed, 1);
  expect(Job::Queue(unused), "queued a pipeline that will be released");
  unused->Cancel();
  expect(runs.load() == 1, "releasing an unused pipeline did not compile it");
  return verdict();
}
