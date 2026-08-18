#include "frpc_mem.h"

#include "esp_heap_caps.h"

namespace esphome::frpc {

uint8_t *frpc_alloc(size_t size, bool use_psram) {
  if (use_psram) {
    if (void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM)) return static_cast<uint8_t *>(p);
  }
  return static_cast<uint8_t *>(heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

void frpc_free(uint8_t *buffer) { heap_caps_free(buffer); }

void *FrpcPsRamResource::do_allocate(size_t bytes, size_t alignment) {
  if (alignment < alignof(void *)) alignment = alignof(void *);
  if (use_psram_) {
    if (void *p = heap_caps_aligned_alloc(alignment, bytes, MALLOC_CAP_SPIRAM)) return p;
  }
  return heap_caps_aligned_alloc(alignment, bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

void FrpcPsRamResource::do_deallocate(void *p, size_t bytes, size_t alignment) {
  (void) bytes;
  (void) alignment;
  heap_caps_free(p);
}

bool FrpcPsRamResource::do_is_equal(const std::pmr::memory_resource &other) const noexcept {
  return this == &other;
}

}  // namespace esphome::frpc
