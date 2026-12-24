#include "../../src/mullion/mullion_command_list.hpp"
#include <cstddef>
#include <vector>

namespace {

using List = mullion::CommandList<std::vector<int>>;

struct Arena {
  alignas(std::max_align_t) std::byte storage[4096];
  size_t offset = 0;

  template <typename Fn>
  void
  emit(List &list, Fn &&fn) {
    offset = (offset + alignof(std::max_align_t) - 1) & ~(alignof(std::max_align_t) - 1);
    offset += list.emit(std::forward<Fn>(fn), storage + offset);
  }
};

std::vector<int>
run(List &list) {
  std::vector<int> out;
  list.execute(out);
  return out;
}

} // namespace

int
main() {
  // Move-construct from an empty list and emit into both lists afterwards.
  {
    Arena arena;
    List source;
    List moved(std::move(source));
    arena.emit(moved, [](std::vector<int> &out) { out.push_back(1); });
    arena.emit(source, [](std::vector<int> &out) { out.push_back(2); });
    if (run(moved) != std::vector<int>{1} || run(source) != std::vector<int>{2})
      return 1;
  }

  // Move-construct from a non-empty list and emit into both lists afterwards.
  {
    Arena arena;
    List source;
    arena.emit(source, [](std::vector<int> &out) { out.push_back(10); });
    List moved(std::move(source));
    arena.emit(moved, [](std::vector<int> &out) { out.push_back(11); });
    arena.emit(source, [](std::vector<int> &out) { out.push_back(12); });
    if (run(moved) != std::vector<int>{10, 11} || run(source) != std::vector<int>{12})
      return 2;
  }

  // Move-assign an empty list onto a non-empty list and emit into both afterwards.
  {
    Arena arena;
    List source;
    List target;
    arena.emit(target, [](std::vector<int> &out) { out.push_back(20); });
    target = std::move(source);
    arena.emit(target, [](std::vector<int> &out) { out.push_back(21); });
    arena.emit(source, [](std::vector<int> &out) { out.push_back(22); });
    if (run(target) != std::vector<int>{21} || run(source) != std::vector<int>{22})
      return 3;
  }

  // Move-assign a non-empty list onto a non-empty list and emit into both afterwards.
  {
    Arena arena;
    List source;
    arena.emit(source, [](std::vector<int> &out) { out.push_back(30); });
    List target;
    arena.emit(target, [](std::vector<int> &out) { out.push_back(99); });
    target = std::move(source);
    arena.emit(target, [](std::vector<int> &out) { out.push_back(31); });
    arena.emit(source, [](std::vector<int> &out) { out.push_back(32); });
    if (run(target) != std::vector<int>{30, 31} || run(source) != std::vector<int>{32})
      return 4;
  }

  // Self move-assignment and self-append keep existing commands intact and list usable.
  {
    Arena arena;
    List list;
    arena.emit(list, [](std::vector<int> &out) { out.push_back(40); });
    auto *self = &list;
    list = std::move(*self);
    list.append(std::move(*self));
    arena.emit(list, [](std::vector<int> &out) { out.push_back(41); });
    if (run(list) != std::vector<int>{40, 41})
      return 5;
  }

  // Appending empty and non-empty lists leaves both lists usable afterwards.
  {
    Arena arena;
    List dst;
    List empty;
    dst.append(std::move(empty));
    arena.emit(dst, [](std::vector<int> &out) { out.push_back(50); });
    arena.emit(empty, [](std::vector<int> &out) { out.push_back(51); });

    List src;
    arena.emit(src, [](std::vector<int> &out) { out.push_back(52); });
    dst.append(std::move(src));
    arena.emit(dst, [](std::vector<int> &out) { out.push_back(53); });
    arena.emit(src, [](std::vector<int> &out) { out.push_back(54); });

    if (run(dst) != std::vector<int>{50, 52, 53} || run(empty) != std::vector<int>{51} ||
        run(src) != std::vector<int>{54})
      return 6;
  }

  return 0;
}
