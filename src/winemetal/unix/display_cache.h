#pragma once

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define WMT_DISPLAY_CACHE_CAPACITY 16u

struct WMTDisplayCachedProperties {
  float red_primaries[2], blue_primaries[2], green_primaries[2], white_points[2];
  double refresh_rate;
};

struct WMTDisplayDescCacheEntry {
  uint32_t display_id;
  uint64_t generation;
  struct WMTDisplayCachedProperties props;
  bool valid;
};

struct WMTDisplayCache {
  pthread_mutex_t mutex;
  uint64_t generation, secondary_generation;
  uint32_t next_evict, secondary_display_id;
  bool secondary_valid;
  struct WMTDisplayDescCacheEntry entries[WMT_DISPLAY_CACHE_CAPACITY];
};

static inline void WMTDisplayCacheInit(struct WMTDisplayCache *c) {
  memset(c, 0, sizeof(*c));
  pthread_mutex_init(&c->mutex, NULL);
  c->generation = 1;
}

static inline void WMTDisplayCacheDestroy(struct WMTDisplayCache *c) { pthread_mutex_destroy(&c->mutex); }

static inline void WMTDisplayCacheInvalidate(struct WMTDisplayCache *c) {
  pthread_mutex_lock(&c->mutex);
  if (++c->generation == 0) c->generation = 1;
  c->next_evict = 0;
  c->secondary_valid = false;
  pthread_mutex_unlock(&c->mutex);
}

static inline uint64_t WMTDisplayCacheGeneration(struct WMTDisplayCache *c) {
  pthread_mutex_lock(&c->mutex);
  uint64_t gen = c->generation;
  pthread_mutex_unlock(&c->mutex);
  return gen;
}

static inline bool WMTDisplayCacheLookup(
    struct WMTDisplayCache *c, uint32_t display_id, struct WMTDisplayCachedProperties *out_props, uint64_t *out_gen
) {
  pthread_mutex_lock(&c->mutex);
  uint64_t gen = c->generation;
  if (out_gen) *out_gen = gen;
  for (uint32_t i = 0; i < WMT_DISPLAY_CACHE_CAPACITY; i++) {
    const struct WMTDisplayDescCacheEntry *e = &c->entries[i];
    if (e->valid && e->display_id == display_id && e->generation == gen) {
      if (out_props) *out_props = e->props;
      pthread_mutex_unlock(&c->mutex);
      return true;
    }
  }
  pthread_mutex_unlock(&c->mutex);
  return false;
}

static inline void WMTDisplayCacheStore(
    struct WMTDisplayCache *c, uint32_t display_id, uint64_t observed_gen,
    const struct WMTDisplayCachedProperties *props
) {
  if (!props) return;
  pthread_mutex_lock(&c->mutex);
  if (observed_gen == c->generation) {
    uint32_t slot = WMT_DISPLAY_CACHE_CAPACITY, free_slot = WMT_DISPLAY_CACHE_CAPACITY;
    for (uint32_t i = 0; i < WMT_DISPLAY_CACHE_CAPACITY; i++) {
      const struct WMTDisplayDescCacheEntry *e = &c->entries[i];
      if (e->valid && e->display_id == display_id) { slot = i; break; }
      if (free_slot == WMT_DISPLAY_CACHE_CAPACITY && (!e->valid || e->generation != c->generation)) free_slot = i;
    }
    if (slot == WMT_DISPLAY_CACHE_CAPACITY) {
      slot = free_slot != WMT_DISPLAY_CACHE_CAPACITY ? free_slot : c->next_evict;
      if (free_slot == WMT_DISPLAY_CACHE_CAPACITY) c->next_evict = (c->next_evict + 1u) % WMT_DISPLAY_CACHE_CAPACITY;
    }
    c->entries[slot].display_id = display_id;
    c->entries[slot].generation = observed_gen;
    c->entries[slot].props = *props;
    c->entries[slot].valid = true;
  }
  pthread_mutex_unlock(&c->mutex);
}

static inline bool WMTDisplayCacheLookupSecondary(struct WMTDisplayCache *c, uint32_t *out_id, uint64_t *out_gen) {
  pthread_mutex_lock(&c->mutex);
  uint64_t gen = c->generation;
  if (out_gen) *out_gen = gen;
  bool hit = c->secondary_valid && c->secondary_generation == gen;
  if (hit && out_id) *out_id = c->secondary_display_id;
  pthread_mutex_unlock(&c->mutex);
  return hit;
}

static inline void WMTDisplayCacheStoreSecondary(struct WMTDisplayCache *c, uint64_t observed_gen, uint32_t id) {
  pthread_mutex_lock(&c->mutex);
  if (observed_gen == c->generation) {
    c->secondary_display_id = id;
    c->secondary_generation = observed_gen;
    c->secondary_valid = true;
  }
  pthread_mutex_unlock(&c->mutex);
}
