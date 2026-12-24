// Deferred D3D11 queries and D3D12 state objects keep COM references in vectors. Growing the vector
// transfers its references without entering the object to acquire and release each one again.
#include "../src/util/com/com_pointer.hpp"
#include <array>
#include <cstdio>
#include <memory>
#include <utility>
#include <vector>

struct Counted {
  unsigned adds = 0, releases = 0;
  void AddRef() { ++adds; }
  void Release() { ++releases; }
  void AddRefPrivate() { ++adds; }
  void ReleasePrivate() { ++releases; }
};

// Giving the only reference its own pointer must not drop the count to zero, even briefly.
template <bool Public>
static bool same_object() {
  Counted object, replacement;
  {
    mullion::Com<Counted, Public> owner(&object);
    auto *alias = std::addressof(owner);
    owner = alias->ptr();
    if (owner.ptr() != &object || object.adds != 1 || object.releases)
      return false;
    owner = std::move(*alias);
    if (owner.ptr() != &object || object.adds != 1 || object.releases)
      return false;
    owner = &replacement;
    if (owner.ptr() != &replacement || object.releases != 1 || replacement.adds != 1 || replacement.releases)
      return false;
  }
  return replacement.releases == 1;
}

int main() {
  if (!same_object<true>() || !same_object<false>())
    return std::printf("failed to preserve a COM reference during assignment\n"), 1;

  std::array<Counted, 32> objects{};
  {
    std::vector<mullion::Com<Counted>> owners;
    owners.reserve(objects.size());
    for (auto &object : objects)
      owners.emplace_back(&object);
    owners.reserve(owners.capacity() + 1);
    for (size_t i = 0; i < objects.size(); ++i)
      if (owners[i].ptr() != &objects[i] || objects[i].adds != 1 || objects[i].releases != 0)
        return std::printf("wrong: object %zu after growth has %u AddRef and %u Release calls\n", i, objects[i].adds,
                           objects[i].releases), 1;
  }
  for (auto &object : objects)
    if (object.releases != 1)
      return std::printf("wrong: an object was released %u times\n", object.releases), 1;
  std::puts("passed");
}
