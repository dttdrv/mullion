#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <ranges>

namespace mullion {

template <typename E> struct redundant_binding_trait {
  static bool is_redundant(const E &left, const E &right);
};

/**
Element is required to be move-assignable
 */
template <typename Element, size_t NumElements> class BindingSet {
  struct WordBits {
    static constexpr size_t kQwords = (NumElements + 63) / 64;
    std::array<uint64_t, kQwords> words{};

    constexpr bool get(size_t i) const noexcept { return (words[i / 64] & (uint64_t(1) << (i % 64))) != 0; }
    constexpr void set(size_t i, bool v) noexcept {
      uint64_t mask = uint64_t(1) << (i % 64);
      if (v)
        words[i / 64] |= mask;
      else
        words[i / 64] &= ~mask;
    }
    constexpr bool any() const noexcept {
      return std::ranges::any_of(words, [](uint64_t w) { return w != 0; });
    }
    constexpr uint64_t qword(size_t i) const noexcept { return words[i]; }
    constexpr void clearAll() noexcept { words.fill(0); }
    constexpr void clearMask(uint64_t mask) noexcept { words[0] &= ~mask; }
    constexpr void setAll() noexcept {
      if constexpr (NumElements % 64 == 0) {
        words.fill(~uint64_t(0));
      } else {
        for (size_t i = 0; i + 1 < kQwords; i++)
          words[i] = ~uint64_t(0);
        words.back() = (uint64_t(1) << (NumElements % 64)) - 1;
      }
    }
  };

  WordBits dirty;
  WordBits bound;
  WordBits hazard;
  std::array<Element, NumElements> storage;

public:
  BindingSet() noexcept = default;
  BindingSet(const BindingSet &copy) = delete; // doesn't make sense here
  BindingSet(BindingSet &&move) noexcept : storage(std::move(move.storage)) {
    bound = move.bound;
    dirty = move.bound; // intended behavior
    hazard = move.hazard;
  };

  BindingSet &
  operator=(BindingSet &&move) noexcept {
    storage = std::move(move.storage);
    bound = move.bound;
    dirty = move.bound; // intended behavior
    hazard = move.hazard;
    return *this;
  }

  constexpr Element &
  at(uint64_t index) noexcept {
    return storage[index];
  };

  constexpr Element &
  operator[](uint64_t index) noexcept {
    assert(bound.get(index));
    return storage[index];
  };

  // a slot past the set is unbound: an API getter may ask for any range and answers those with null
  constexpr bool
  test_bound(uint64_t slot) const noexcept {
    return slot < NumElements && bound.get(slot);
  };

  // whether `count` slots from `start` fit in the set; a stage setter drops a range that does not, whole: wined3d's
  // rule (wined3d_bound_range) at Direct3D's slot counts, where wined3d's are not all the same
  static constexpr bool
  holds(uint64_t start, uint64_t count) noexcept {
    return start <= NumElements && count <= NumElements - start;
  }

  constexpr bool
  test_dirty(size_t slot) const noexcept {
    return dirty.get(slot);
  };

  constexpr bool
  any_dirty() const noexcept {
    return dirty.any();
  }

  constexpr bool
  any_dirty_masked(uint16_t mask) const noexcept {
    return (dirty.qword(0) & (uint64_t)mask) != 0;
  }

  constexpr bool
  any_dirty_masked(uint64_t mask) const noexcept {
    return (dirty.qword(0) & mask) != 0;
  }

  constexpr bool
  any_dirty_masked(uint64_t mask_hi, uint64_t mask_lo) const noexcept {
    return ((dirty.qword(0) & mask_lo) | (dirty.qword(1) & mask_hi)) != 0;
  }

  constexpr bool
  all_bound_masked(uint32_t mask) const noexcept {
    return (bound.qword(0) & mask) == mask;
  }

  constexpr bool
  any_bound() const noexcept {
    return bound.any();
  }

  constexpr void
  set_dirty_bound(uint64_t mask) noexcept
    requires(WordBits::kQwords == 1)
  {
    dirty.words[0] = bound.qword(0) & mask;
  }

  inline void
  clear_dirty() {
    dirty.clearAll();
  }

  inline void
  clear_dirty(size_t slot) {
    dirty.set(slot, false);
  }

  inline void
  clear_dirty_mask(uint32_t mask) {
    dirty.clearMask(mask);
  }

  inline void
  set_dirty() {
    dirty.setAll();
  };

  inline void
  set_dirty(size_t slot) {
    dirty.set(slot, true);
  };

  /**
  try to bind element at specific slot, and return a reference to the
  corresponding element storage it also tells if a replacement does happen
  this is useful because we don't have to fully initialize the element
  (so no initialization overhead if no replacement)
  */
  inline Element &
  bind(size_t slot, Element &&element, bool &replacement, bool hazard = true) {
    if (bound.get(slot)) {
      if (redundant_binding_trait<Element>::is_redundant(storage[slot], element)) {
        return storage[slot];
      }
    } else {
      bound.set(slot, true);
    }
    this->hazard.set(slot, hazard);
    // new (storage.data() + slot) Element(std::forward<Element>(element));
    // std::construct_at(storage.data() + slot, std::forward<Element>(element));
    // idk why placement construction kills performance
    storage[slot] = std::forward<Element>(element);
    dirty.set(slot, true);
    replacement = true;
    return storage[slot];
  };

  inline bool
  unbind(size_t slot) {
    if (bound.get(slot)) {
      // storage[slot].~Element();
      // yeah that's weird but since we don't use placement construction
      // (because it's slow-as-f for some weird reason)
      // and Com<T> (typically inside Element) doesn't reset pointer at
      // destruction then a redundant Release occur when trying to move Element
      // at bind()
      storage[slot] = {};
      bound.set(slot, false);
      hazard.set(slot, false);
      dirty.set(slot, true);
      return true;
    }
    return false;
  }

  using Slots = std::array<uint64_t, WordBits::kQwords>;

  // calls `fn` with the element of each of `slots` that is bound, with Changed only where it is dirty
  template <bool Changed, typename Fn>
  void
  each_bound(const Slots &slots, Fn &&fn) const {
    for (size_t i = 0; i < slots.size(); i++)
      for (auto word = slots[i] & bound.words[i] & (Changed ? dirty.words[i] : ~uint64_t(0)); word; word &= word - 1)
        fn(storage[i * 64 + std::countr_zero(word)]);
  }

  class bound_iterator {
    const BindingSet &binding_set;
    const WordBits &bits;
    size_t current;

    void
    advance_to_next() {
      while (current < NumElements) {
        auto qword_index = current / 64;
        auto tz = std::countr_zero(uint64_t(bits.qword(qword_index) & ~((1ull << (current % 64)) - 1ull)));
        if (tz < 64) {
          current = qword_index * 64 + tz;
          return;
        }
        current = (qword_index + 1) * 64;
        continue;
      }
      // just in case, clamp it
      current = NumElements;
    }

  public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = std::pair<size_t, const Element &>;
    using difference_type = std::ptrdiff_t;
    using pointer = void;
    using reference = std::pair<size_t, const Element &>;

    bound_iterator(const BindingSet &set, const WordBits &bits, size_t start) :
        binding_set(set),
        bits(bits),
        current(start) {
      advance_to_next();
    }

    reference
    operator*() const {
      return std::pair<size_t, const Element&>(current, binding_set.storage[current]);
    }

    bound_iterator &
    operator++() {
      ++current;
      advance_to_next();
      return *this;
    }

    bound_iterator
    operator++(int) {
      bound_iterator temp = *this;
      ++(*this);
      return temp;
    }

    bool
    operator!=(uint64_t index) const {
      return current != index;
    }
  };

  bound_iterator
  begin() const {
    return bound_iterator(*this, bound, 0);
  }
  uint64_t
  end() const {
    return NumElements;
  }

  bound_iterator
  hazard_begin() const {
    return bound_iterator(*this, hazard, 0);
  }
  uint64_t
  hazard_end() const {
    return NumElements;
  }
};
} // namespace mullion