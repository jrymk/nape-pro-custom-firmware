#pragma once
#include <stdbool.h>
#include <stdint.h>
int nape_buttons_init(void);
bool nape_recovery_chord(void);
uint8_t nape_buttons_read(void);
bool nape_radio_switch(void);
bool nape_bluetooth_switch(void);
bool nape_external_power(void);
bool nape_charging(void);
void nape_battery_poll(void);
int nape_battery_percent(void);
int nape_ring_read(void);
int nape_sensor_init(void);
int nape_sensor_dpi(uint16_t dpi);
int nape_sensor_read(int16_t *x, int16_t *y);
uint8_t nape_sensor_id(void);

struct k_sem;
int nape_input_wake_init(struct k_sem *signal);
int nape_input_wake_arm(bool enable);
bool nape_sensor_motion_pending(void);
void nape_input_wake_status(uint8_t out[48]);
void nape_sensor_power_status(uint8_t out[48]);

bool nape_battery_busy(void);
bool nape_sensor_can_sleep(void);
void nape_sensor_suspend_bus(void);
void nape_sensor_resume_bus(void);
