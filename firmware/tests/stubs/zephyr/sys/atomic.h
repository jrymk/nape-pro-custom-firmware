#pragma once
/* Native test substitute for the small Zephyr atomic surface used by storage.
 */
#include <stdatomic.h>
typedef atomic_int atomic_t;
static inline int atomic_get(const atomic_t *p) { return atomic_load(p); }
static inline int atomic_set(atomic_t *p, int v) {
  return atomic_exchange(p, v);
}
static inline int atomic_clear(atomic_t *p) { return atomic_exchange(p, 0); }
