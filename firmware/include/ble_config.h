#pragma once
#include "service.h"

#ifdef CONFIG_BT_RTL87X2G
/* The maintenance thread owns flash and the shared profile staging buffer. */
int nape_ble_config_submit(const struct packet *packet, uint32_t generation);
uint32_t nape_ble_config_generation(void);
void nape_ble_config_reply(uint32_t generation, const struct packet *reply);
#endif

bool nape_ble_config_recent(void);
