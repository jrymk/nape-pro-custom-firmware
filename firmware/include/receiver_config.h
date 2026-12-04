#pragma once
#include "service.h"
void nape_receiver_receive(const uint8_t data[32]);
bool nape_receiver_next(uint8_t pdu[35]);
void nape_receiver_reply(const struct packet *reply);
int nape_receiver_submit(const struct packet *request);
bool nape_ppt_config_recent(void);

void nape_receiver_status(uint8_t out[48]);
