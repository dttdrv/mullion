#pragma once
#include "mullion_api.hpp"
#include <cstdint>
#include <functional>

namespace mullion::heartbeat {

// macOS unwires a process's GPU memory a while after its GPU goes idle, and the next submission waits for all of it
// to be wired again: on an M6 (macOS 27.3) a frame after 10 s with 8 GiB resident took 135 ms to complete instead of
// 3 (tools/metal-bench/residency_idle.swift; llama.cpp found the same, ggml-org/llama.cpp#17766). A game that pauses,
// loads or loses focus stutters on its first frames after. While no queue has submitted work for a second, the
// residency set (mullion_resident.hpp) is asked to stay resident (MTLResidencySet's requestResidency) about once a
// second, for up to three minutes, after which macOS may take the memory of a game left in the background.

MULLION_API void Start();

// `idle` runs on the heartbeat's thread about once a second of those minutes. `resident` is false while macOS is short
// of memory (memory::Governing), and the set's memory is left for it to take. The id is for Forget
MULLION_API uint64_t Watch(std::function<void(bool resident)> idle);

// no more calls after this returns
MULLION_API void Forget(uint64_t id);

// a queue submitted work: the GPU is busy, and the heartbeat waits for the next idle second
MULLION_API void Submitted();

} // namespace mullion::heartbeat
