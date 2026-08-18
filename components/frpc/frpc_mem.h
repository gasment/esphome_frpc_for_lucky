#pragma once

#include <cstddef>
#include <cstdint>
#include <memory_resource>

namespace esphome::frpc {

// Large buffers prefer PSRAM when use_psram is enabled, falling back to
// internal RAM if PSRAM is unavailable or full. Speed-critical allocations
// (TLS/crypto, control-plane JSON) intentionally stay on the internal heap.
uint8_t *frpc_alloc(size_t size, bool use_psram);
void frpc_free(uint8_t *buffer);

// pmr memory resource that routes std::pmr container allocations to PSRAM
// when enabled (with internal-RAM fallback).
class FrpcPsRamResource : public std::pmr::memory_resource {
 public:
  explicit FrpcPsRamResource(bool use_psram = false) : use_psram_(use_psram) {}
  void set_use_psram(bool value) { use_psram_ = value; }

 protected:
  void *do_allocate(size_t bytes, size_t alignment) override;
  void do_deallocate(void *p, size_t bytes, size_t alignment) override;
  bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override;

 private:
  bool use_psram_;
};

}  // namespace esphome::frpc
