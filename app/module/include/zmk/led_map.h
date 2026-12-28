/*
 * Copyright (c) 2024 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

int zmk_led_map_on(void);
int zmk_led_map_off(void);
int zmk_led_map_toggle(void);

int zmk_led_map_indicators_on(void);
int zmk_led_map_indicators_off(void);
int zmk_led_map_indicators_toggle(void);

int zmk_led_map_select_effect(int effect);
int zmk_led_map_cycle_effect(int direction);
int zmk_led_map_cycle_sub_effect(int direction);

int zmk_led_map_change_hue(int direction);
int zmk_led_map_change_sat(int direction);
int zmk_led_map_change_brt(int direction);
int zmk_led_map_change_spd(int direction);

int zmk_led_map_change_idle_timeout(int direction);

/* The settings the key behavior steps through, as one value, for a client
 * that sets them directly (Studio RPC, src/studio/hanks_subsystem.c). */
struct zmk_led_map_settings {
    bool on;
    bool indicators_on;
    uint8_t effect;
    uint16_t hue;       /* 0-359 */
    uint8_t saturation; /* 0-100 */
    uint8_t brightness; /* brightness_min-100 */
    uint8_t speed;      /* 1-speed_max */
    uint32_t idle_timeout_ms;
};

struct zmk_led_map_limits {
    uint8_t effect_count;
    uint8_t brightness_min;
    uint8_t speed_max;
    uint32_t idle_timeout_min_ms;
    uint32_t idle_timeout_max_ms;
    uint32_t idle_timeout_step_ms;
};

void zmk_led_map_get_settings(struct zmk_led_map_settings *out);
void zmk_led_map_get_limits(struct zmk_led_map_limits *out);

/* Apply all of them at once, each clamped to its limits; an effect out of
 * range leaves the effect as it is. Shows on the keys straight away, without
 * the setting feedback of the key behavior, and is saved like any change. */
int zmk_led_map_set_settings(const struct zmk_led_map_settings *in);

int zmk_led_map_show_battery(void);

/* Light these keys (bit i = key position i) solid white for a moment, to spell
 * the name of the setting being changed. */
int zmk_led_map_show_setting_keys(uint64_t keys);

/* Blink the indicator LEDs red 3 times: the pressed key can't do its job right
 * now (e.g. switching to USB output with no USB host connected). */
int zmk_led_map_show_denied(void);

/* Call after a key press selected or cleared a BLE profile. While the output is on USB,
 * shows the USB green on the indicator LEDs and flashes the profile's key;
 * does nothing on BLE, where the profile change shows itself. */
int zmk_led_map_show_profile_selected(void);

/* Play the lock animation (the board ends dark and stays dark). Returns its
 * duration in ms so a power-off path can wait for it to finish. */
int zmk_led_map_play_lock_animation(void);

/* Flush any pending debounced state save immediately. Call before power-off
 * paths (e.g. lock mode) that would otherwise discard changes made within
 * the save debounce window. */
int zmk_led_map_save_now(void);
