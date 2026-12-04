#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef CONFIG_PM
int nape_power_init(void);
void nape_power_rest(bool rest);
bool nape_power_resting(void);
void nape_power_busy(bool busy);
void nape_power_status(uint8_t out[48]);
void nape_power_timing_status(uint8_t out[48]);
#else
static inline void nape_power_timing_status(uint8_t out[48]) {
  for (int i = 0; i < 48; i++)
    out[i] = 0;
}
static inline bool nape_power_resting(void) { return false; }
static inline int nape_power_init(void) { return 0; }
static inline void nape_power_rest(bool rest) { (void)rest; }
static inline void nape_power_busy(bool busy) { (void)busy; }
static inline void nape_power_status(uint8_t out[48]) {
  for (int i = 0; i < 48; i++)
    out[i] = 0;
}
#endif
