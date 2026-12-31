// ID3D12Device::CreateHeap returns E_OUTOFMEMORY for insufficient memory. a heap may fit once idle textures
// are released, but Metal must never see a request denied by the working set limit (memory::Admit).
#include "../../src/d3d12/d3d12_heap_retry.hpp"
#include <cstdio>
#include <initializer_list>

int
main() {
  enum Result { Denied, Failed, Made };
  unsigned wrong = 0, checked = 0;
  for (auto first : {Denied, Failed, Made})
    for (auto second : {Denied, Failed, Made}) {
      unsigned drains = 0, checks = 0, allocations = 0;
      auto admit = [&] {
        ++checks;
        return (drains ? second : first) != Denied;
      };
      auto allocate = [&] {
        ++allocations;
        return (drains ? second : first) == Made;
      };
      bool heap = mullion::AllocateHeap(admit, allocate, [&] { ++drains; });
      bool retry = first != Made;
      unsigned expected = (first != Denied) + (retry && second != Denied);
      ++checked;
      if (heap != (first == Made || second == Made) || drains != unsigned(retry) || checks != 1u + retry ||
          allocations != expected) {
        ++wrong;
        std::printf("first %d second %d: heap %d, checks %u, allocations %u, drains %u\n", first, second, heap, checks,
                    allocations, drains);
      }
    }
  std::printf("%s: %u of %u checks wrong\n", wrong ? "failed" : "passed", wrong, checked);
  return wrong ? 1 : 0;
}
