#pragma once
#include <array>
#include <cstdint>

namespace mullion {

template <unsigned k> class PartitionedBloomFilter64 {
public:
  struct Key {
    std::array<uint8_t, k> indices;
  };

  constexpr void add(Key const &key) {
    for (unsigned i = 0; i < k; i++) {
      bits[i] |= (1uLL << key.indices[i]);
    }
  }

  void merge(PartitionedBloomFilter64 const &other) {
    for (unsigned i = 0; i < k; i++) {
      bits[i] |= other.bits[i];
    }
  }

  PartitionedBloomFilter64() : bits({}) {}

  static Key generateNewKey(uint64_t seq);

private:
  std::array<uint64_t, k> bits;
};

} // namespace mullion
