// contract: a compute dispatch's coherent loop that keeps per-thread state across a group barrier gets at most 512
// threads per core on Apple9 GPUs that are not Apple10, where those groups can stall, while a coherent loop without
// state across a barrier and a lock-only dispatch keep the core's full budget; a 1024-thread group still gets one group
// per core on each path (MTLD3D12Device::GroupsAtOnce, MTL_SHADER_REFLECTION::GroupsStateAcrossBarrier)
#include "../../src/d3d12/d3d12_compute_groups.hpp"
#include <cstdio>

int
main() {
  unsigned wrong = 0;
  auto expect = [&](uint64_t got, uint64_t want, const char *what) {
    if (got != want) {
      printf("wrong: %s: %llu, want %llu\n", what, (unsigned long long)got, (unsigned long long)want);
      wrong++;
    }
  };
  expect(mullion::GroupsPerCore(1024, 64, true, true, false), 8, "state across a barrier, 64 threads, Apple9");
  expect(mullion::GroupsPerCore(1024, 128, true, true, false), 4, "state across a barrier, 128 threads, Apple9");
  expect(mullion::GroupsPerCore(1024, 512, true, true, false), 1, "state across a barrier, 512 threads, Apple9");
  expect(mullion::GroupsPerCore(1024, 64, false, true, false), 16, "no state across a barrier, 64 threads, Apple9");
  expect(mullion::GroupsPerCore(1024, 128, false, true, false), 8, "no state across a barrier, 128 threads, Apple9");
  expect(mullion::GroupsPerCore(1024, 512, false, true, false), 2, "no state across a barrier, 512 threads, Apple9");
  expect(mullion::GroupsPerCore(1024, 64, true, true, true), 16, "state across a barrier, Apple10");
  expect(mullion::GroupsPerCore(1024, 64, true, false, false), 16, "state across a barrier, not Apple9");
  expect(mullion::GroupsPerCore(1024, 1024, true, true, false), 1, "1024 threads with state across a barrier, Apple9");
  expect(mullion::GroupsPerCore(1024, 1024, false, true, false), 1, "1024 threads, Apple9");
  expect(mullion::GroupsPerCore(512, 64, true, true, false), 8, "512-thread core maximum with state across a barrier");
  expect(mullion::GroupsPerCore(512, 64, false, true, false), 8, "512-thread core maximum");
  printf("%s: %u wrong results\n", wrong ? "failed" : "passed", wrong);
  return wrong != 0;
}
