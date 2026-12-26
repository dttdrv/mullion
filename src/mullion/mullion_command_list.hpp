#pragma once
#include <concepts>
#include <functional>
#include <new>
#include <type_traits>
#include <utility>

namespace mullion {

template <typename F, typename context>
concept CommandWithContext = requires(F f, context &ctx) {
  { f(ctx) } -> std::same_as<void>;
};

template <typename Context> class CommandList {
  struct Command {
    Command *next = nullptr;
    virtual void invoke(Context &) = 0;

  protected:
    ~Command() = default;
  };

  // the arena reclaims trivial captures together. only owning captures need a visit on retirement.
  struct Owned : Command {
    Owned *next_owned = nullptr;
    virtual ~Owned() noexcept = default;
  };

  template <typename Fn>
  struct Record final : std::conditional_t<std::is_trivially_destructible_v<Fn>, Command, Owned> {
    [[no_unique_address]] Fn func;

    explicit Record(Fn &&fn) : func(std::forward<Fn>(fn)) {}

    void
    invoke(Context &ctx) final {
      std::invoke(func, ctx);
    }
  };

  Command *first_ = nullptr;
  Command **tail_ = &first_;
  Owned *owned_ = nullptr;
  Owned **owned_tail_ = &owned_;

public:
  CommandList() noexcept = default;
  CommandList(const CommandList &) = delete;
  CommandList(CommandList &&other) noexcept {
    append(std::move(other));
  }

  CommandList &
  operator=(CommandList &&other) noexcept {
    if (this != &other) {
      reset();
      append(std::move(other));
    }
    return *this;
  }

  ~CommandList() {
    reset();
  }

  void
  reset() noexcept {
    while (owned_) {
      auto current = owned_;
      owned_ = current->next_owned;
      current->~Owned();
    }
    owned_tail_ = &owned_;
    first_ = nullptr;
    tail_ = &first_;
  }

  template <CommandWithContext<Context> Fn>
  unsigned
  emit(Fn &&fn, void *storage) {
    auto record = new (storage) Record<Fn>(std::forward<Fn>(fn));
    *tail_ = record;
    tail_ = &record->next;
    if constexpr (std::is_base_of_v<Owned, Record<Fn>>) {
      *owned_tail_ = record;
      owned_tail_ = &record->next_owned;
    }
    return sizeof(*record);
  }

  template <CommandWithContext<Context> Fn>
  void
  record(auto &arena, Fn &&fn) {
    emit(std::forward<Fn>(fn), arena.allocate_cpu_heap(sizeof(Record<Fn>), alignof(Record<Fn>)));
  }

  bool
  empty() const noexcept {
    return first_ == nullptr;
  }

  void
  append(CommandList &&other) noexcept {
    if (!other.first_ || this == &other)
      return;
    *tail_ = std::exchange(other.first_, nullptr);
    tail_ = std::exchange(other.tail_, &other.first_);
    if (other.owned_) {
      *owned_tail_ = std::exchange(other.owned_, nullptr);
      owned_tail_ = std::exchange(other.owned_tail_, &other.owned_);
    }
  }

  void
  execute(Context &context) {
    for (auto cmd = first_; cmd; cmd = cmd->next)
      cmd->invoke(context);
  }
};

} // namespace mullion
