#include "libs/infinite_cache.h"

#include <cstdlib>
#include <unordered_map>

struct Infinite_Cache_struct {
  std::unordered_map<Addr, Cache_Entry*> lines;
  Cache_Entry* next_line = nullptr;
};

static Cache_Entry* alloc_line(uns data_size) {
  Cache_Entry* line = (Cache_Entry*)calloc(1, sizeof(Cache_Entry));
  line->data = data_size ? calloc(1, data_size) : INIT_CACHE_DATA_VALUE;
  return line;
}

/* Returns the line at line_addr, or NULL if it is not in the cache */
Cache_Entry* infinite_cache_find_line(Cache* cache, Addr line_addr) {
  Infinite_Cache* infinite_cache = cache->infinite_cache;
  if (!infinite_cache->lines.count(line_addr))
    return NULL;
  Cache_Entry* line = infinite_cache->lines.at(line_addr);
  return line->valid ? line : NULL;
}

void infinite_cache_action_init(Cache* cache, const char* name, uns cache_size, uns assoc, uns line_size, uns data_size,
                                Repl_Policy repl_policy) {
  cache->infinite_cache = new Infinite_Cache();
  cache->infinite_cache->next_line = alloc_line(data_size);
}

/* Adds the line general_action_repl just filled to the map; an old line at its address becomes the next empty one */
void infinite_cache_update_insert(Cache* cache, uns8 proc_id, uns set, uns way, void* arg) {
  Infinite_Cache* infinite_cache = cache->infinite_cache;
  Cache_Entry* new_line = infinite_cache->next_line;
  if (infinite_cache->lines.count(new_line->base)) {
    infinite_cache->next_line = infinite_cache->lines.at(new_line->base);
    infinite_cache->next_line->valid = FALSE;
  } else {
    infinite_cache->next_line = alloc_line(cache->data_size);
  }
  infinite_cache->lines[new_line->base] = new_line;
}

/* Evicts nothing and returns an empty line for the insert to fill */
Cache_Entry* infinite_cache_update_evict(Cache* cache, uns8 proc_id, uns set, uns* way, void* arg, Flag if_external) {
  *way = 0;
  return cache->infinite_cache->next_line;
}
