/*
 * Copyright (c) 2024 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_led_map

#include <string.h>
#include <stdlib.h>
#include <zephyr/device.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

#include <zmk/event_manager.h>
#include <zmk/led_map.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/battery.h>
#include <zmk/activity.h>
#include <zmk/keymap.h>
#include <zmk/rgb_underglow.h>
#include <zmk/workqueue.h>

/* HID_INDICATOR_* bitmask values for the host lock states (bit n = LED usage
 * n + 1). Not the HID usage IDs themselves, which only coincide for num/caps. */
#include <dt-bindings/zmk/hid_indicators.h>

#if IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
#include <zmk/hid_indicators.h>
#include <zmk/events/hid_indicators_changed.h>
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(zmk_ext_power_generic)
#include <zephyr/drivers/gpio.h>
/* The LED supply rail is switched directly through the ext-power node's
 * control GPIOs rather than the ext_power API: that API persists its on/off
 * state to flash on every change, which suits a user toggle but not the
 * frequent automatic switching done here (idle, dark pause). */
#define LED_RAIL_NODE DT_INST(0, zmk_ext_power_generic)
static const struct gpio_dt_spec led_rail_gpios[] = {
    DT_FOREACH_PROP_ELEM_SEP(LED_RAIL_NODE, control_gpios, GPIO_DT_SPEC_GET_BY_IDX, (, ))};
#endif

#if IS_ENABLED(CONFIG_ZMK_BLE)
#include <zmk/ble.h>
#include <zmk/events/ble_active_profile_changed.h>
#endif

#include <zmk/events/layer_state_changed.h>
#include <zmk/activity.h>
#include <zmk/usb.h>
#include <zmk/endpoints.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/events/battery_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/*
 * Host-side indicator state (active layer, BLE profile, HID caps-lock) only
 * exists on a non-split keyboard or on the split central. On a split peripheral
 * (e.g. this keyboard driving a dongle) the keymap / BLE-profile / HID-indicator
 * subsystems are compiled out, so those inputs must be too, or the image fails
 * to link. Per-key effects still work on the peripheral: it renders from its own
 * kscan, and led_map effect controls arrive via the GLOBAL led_map behavior
 * relayed from the central.
 */
#define LED_MAP_HAS_HOST_STATE                                                                      \
    (!IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))

#if !DT_HAS_COMPAT_STATUS_OKAY(zmk_led_map)
#error "No zmk,led-map node found in devicetree"
#endif

#define LED_MAP_NODE DT_INST(0, zmk_led_map)
#define LED_STRIP_NODE DT_PHANDLE(LED_MAP_NODE, led_strip)
#define TOTAL_LEDS DT_PROP(LED_STRIP_NODE, chain_length)

/*
 * LED array maps are defined in the board-specific header since
 * Zephyr 4.1 DTS bindings don't generate macros for type: array
 * properties in module bindings.
 */
#if defined(CONFIG_BOARD_DERIVATIVE_REV_A)
#include <derivative_rev_a_led_map.h>
#else
#error "No board-specific LED map header configured"
#endif

/* Indicator LED indices from DTS (int properties work fine) */
#if DT_NODE_HAS_PROP(LED_MAP_NODE, caps_lock_led_index)
#define CAPS_LED_INDEX DT_PROP(LED_MAP_NODE, caps_lock_led_index)
#else
#define CAPS_LED_INDEX -1
#endif

#if DT_NODE_HAS_PROP(LED_MAP_NODE, bt_status_led_index)
#define BT_LED_INDEX DT_PROP(LED_MAP_NODE, bt_status_led_index)
#else
#define BT_LED_INDEX -1
#endif

#if DT_NODE_HAS_PROP(LED_MAP_NODE, layer_status_led_index)
#define LAYER_LED_INDEX DT_PROP(LED_MAP_NODE, layer_status_led_index)
#else
#define LAYER_LED_INDEX -1
#endif

#if DT_NODE_HAS_PROP(LED_MAP_NODE, num_lock_led_index)
#define NUM_LED_INDEX DT_PROP(LED_MAP_NODE, num_lock_led_index)
#else
#define NUM_LED_INDEX -1
#endif

#if DT_NODE_HAS_PROP(LED_MAP_NODE, scroll_lock_led_index)
#define SCROLL_LED_INDEX DT_PROP(LED_MAP_NODE, scroll_lock_led_index)
#else
#define SCROLL_LED_INDEX -1
#endif

/* Per-key effect types */
enum per_key_effect {
    PER_KEY_EFFECT_SOLID,
    PER_KEY_EFFECT_BREATHE,
    PER_KEY_EFFECT_SPECTRUM,
    PER_KEY_EFFECT_SWIRL,
    PER_KEY_EFFECT_REACTIVE_FADE_FULL,
    PER_KEY_EFFECT_REACTIVE_FADE_COOL,
    PER_KEY_EFFECT_REACTIVE_FADE_WARM,
    PER_KEY_EFFECT_REACTIVE_FADE_SOLID,
    PER_KEY_EFFECT_ROW_WAVE_COOL,
    PER_KEY_EFFECT_ROW_WAVE_COOL_REV,
    PER_KEY_EFFECT_ROW_WAVE_WARM,
    PER_KEY_EFFECT_ROW_WAVE_WARM_REV,
    PER_KEY_EFFECT_ROW_WAVE_FULL,
    PER_KEY_EFFECT_ROW_WAVE_FULL_REV,
    PER_KEY_EFFECT_COL_WAVE_COOL,
    PER_KEY_EFFECT_COL_WAVE_COOL_REV,
    PER_KEY_EFFECT_COL_WAVE_WARM,
    PER_KEY_EFFECT_COL_WAVE_WARM_REV,
    PER_KEY_EFFECT_COL_WAVE_FULL,
    PER_KEY_EFFECT_COL_WAVE_FULL_REV,
    PER_KEY_EFFECT_STARRY,
    PER_KEY_EFFECT_NUMBER
};

#define HUE_MAX 360
#define SAT_MAX 100
#define BRT_MAX 100

/* Shared 50% duty blink gate on the flick period. Pass an elapsed time
 * anchored to the animation's start for a deterministic flash count, or raw
 * uptime for free-running blinks. */
static inline bool flick_phase_on(int64_t t) {
    return (t % CONFIG_ZMK_LED_MAP_BAT_FLICK_PERIOD) < (CONFIG_ZMK_LED_MAP_BAT_FLICK_PERIOD / 2);
}

/* BLE status hues used by the per-key profile overlay. (The dedicated BT
 * LED's per-profile palette is a separate table, bt_hues[].) */
#define BT_HUE_CONNECTED 120 /* green */
#define BT_HUE_OPEN 240      /* blue */

/* Idle timeout adjustment: 30s..120s in 15s steps (7 levels). */
#define IDLE_TIMEOUT_MIN_MS 30000
#define IDLE_TIMEOUT_MAX_MS 120000
#define IDLE_TIMEOUT_STEP_MS 15000

/* Underglow effect indices (must match rgb_underglow.c enum) */
#define UG_EFFECT_SOLID 0
#define UG_EFFECT_BREATHE 1
#define UG_EFFECT_SPECTRUM 2
#define UG_EFFECT_SWIRL 3

/* Unified pixel buffer -- sole owner */
static const struct device *led_strip_dev;
static struct led_rgb pixels[TOTAL_LEDS];

/* Per-key reactive state */
struct key_reactive_state {
    uint8_t brightness;
    uint16_t hue;
    bool pressed;
    uint8_t hold_ticks;    /* ticks to hold at full brightness before fading */
    uint8_t fade_in_ticks; /* ticks remaining for fade-in ramp */
};

static struct key_reactive_state key_states[PER_KEY_COUNT];

/* Per-key persistent state (independent from underglow) */
struct led_map_state {
    struct zmk_led_hsb color;
    uint8_t current_effect;
    uint8_t animation_speed;
    bool per_key_on;
    bool indicators_on;
    uint32_t idle_timeout_ms;
};

static struct led_map_state lm_state;
static uint16_t pk_animation_step;
static bool led_map_idle;
static bool led_map_dark_paused;   /* rail off: event-driven frame stayed dark */
static int64_t led_map_dark_since; /* start of the current run of dark frames */
static int64_t starry_next_trigger;

/* Indicator cached state */
static struct {
    uint8_t hid_indicators; /* zmk_hid_indicators_t for the current endpoint */
    uint8_t bt_profile_index;
    bool bt_connected;
    int64_t bt_changed_at;    /* timestamp of last BT profile change */
    int64_t bat_requested_at; /* timestamp of last battery display request */
    int64_t usb_connected_at; /* timestamp of USB connection */
    int64_t adjust_at;        /* timestamp of last per-key adjustment */
    uint8_t adjust_level;     /* normalized 0-100 for adjustment indicator */
    uint8_t active_layer;
} indicator_cache;

/* Per-key BLE-profile status overlay: shows the active profile's connection
 * state on its own top-row key (profile 0 -> leftmost key, 1 -> next, ...).
 * Blue flashing = open (never bonded, free to pair a new device); green
 * 3 flashes = just connected. Live BLE state is queried at render time; the
 * only cached state is the end of the green "just connected" window. */
#if LED_MAP_HAS_HOST_STATE && IS_ENABLED(CONFIG_ZMK_BLE)
static int64_t bt_overlay_green_until;
#endif

/* --- HSB to RGB conversion --- */

static struct led_rgb hsb_to_rgb(struct zmk_led_hsb hsb) {
    float r = 0, g = 0, b = 0;

    uint8_t i = hsb.h / 60;
    float v = hsb.b / ((float)BRT_MAX);
    float s = hsb.s / ((float)SAT_MAX);
    float f = hsb.h / ((float)HUE_MAX) * 6 - i;
    float p = v * (1 - s);
    float q = v * (1 - f * s);
    float t = v * (1 - (1 - f) * s);

    switch (i % 6) {
    case 0:
        r = v;
        g = t;
        b = p;
        break;
    case 1:
        r = q;
        g = v;
        b = p;
        break;
    case 2:
        r = p;
        g = v;
        b = t;
        break;
    case 3:
        r = p;
        g = q;
        b = v;
        break;
    case 4:
        r = t;
        g = p;
        b = v;
        break;
    case 5:
        r = v;
        g = p;
        b = q;
        break;
    }

    struct led_rgb rgb = {.r = r * 255, .g = g * 255, .b = b * 255};
    return rgb;
}

static inline uint8_t scale_brt(uint8_t brt, uint8_t max_pct) {
    return (uint8_t)((uint16_t)brt * max_pct / BRT_MAX);
}

/* --- Underglow rendering --- */

static void render_underglow_leds(void) {
#if UNDERGLOW_COUNT == 0
    return;
#else
    struct zmk_rgb_underglow_render_state ug;
    if (zmk_rgb_underglow_get_render_state(&ug) != 0 || !ug.on) {
        return;
    }

    for (int i = 0; i < UNDERGLOW_COUNT; i++) {
        uint8_t led_idx = underglow_map[i];
        if (led_idx >= TOTAL_LEDS) {
            continue;
        }

        struct zmk_led_hsb hsb = ug.color;

        switch (ug.current_effect) {
        case UG_EFFECT_SOLID:
            hsb.b = CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN +
                    (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX - CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN) * hsb.b /
                        BRT_MAX;
            break;
        case UG_EFFECT_BREATHE:
            hsb.b = abs((int)ug.animation_step - 1200) / 12;
            hsb.b = scale_brt(hsb.b, CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX);
            break;
        case UG_EFFECT_SPECTRUM:
            hsb.h = ug.animation_step;
            hsb.b = CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN +
                    (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX - CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN) * hsb.b /
                        BRT_MAX;
            break;
        case UG_EFFECT_SWIRL:
            hsb.h = (HUE_MAX / UNDERGLOW_COUNT * i + ug.animation_step) % HUE_MAX;
            hsb.b = CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN +
                    (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX - CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN) * hsb.b /
                        BRT_MAX;
            break;
        }

        pixels[led_idx] = hsb_to_rgb(hsb);
    }

    zmk_rgb_underglow_advance_animation();
#endif
}

/* --- Per-key rendering --- */

static void per_key_effect_solid(void) {
    struct zmk_led_hsb hsb = lm_state.color;
    hsb.b = scale_brt(hsb.b, CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX);
    struct led_rgb color = hsb_to_rgb(hsb);

    for (int i = 0; i < PER_KEY_COUNT; i++) {
        uint8_t led_idx = per_key_map[i];
        if (led_idx < TOTAL_LEDS) {
            pixels[led_idx] = color;
        }
    }
}

static void per_key_effect_breathe(void) {
    struct zmk_led_hsb hsb = lm_state.color;
    hsb.b = abs((int)pk_animation_step - 1200) / 12;
    hsb.b = scale_brt(hsb.b, CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX);
    struct led_rgb color = hsb_to_rgb(hsb);

    for (int i = 0; i < PER_KEY_COUNT; i++) {
        uint8_t led_idx = per_key_map[i];
        if (led_idx < TOTAL_LEDS) {
            pixels[led_idx] = color;
        }
    }

    pk_animation_step += lm_state.animation_speed * 10;
    if (pk_animation_step > 2400) {
        pk_animation_step = 0;
    }
}

static void per_key_effect_spectrum(void) {
    struct zmk_led_hsb hsb = lm_state.color;
    hsb.h = pk_animation_step;
    hsb.b = scale_brt(hsb.b, CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX);
    struct led_rgb color = hsb_to_rgb(hsb);

    for (int i = 0; i < PER_KEY_COUNT; i++) {
        uint8_t led_idx = per_key_map[i];
        if (led_idx < TOTAL_LEDS) {
            pixels[led_idx] = color;
        }
    }

    pk_animation_step += lm_state.animation_speed;
    pk_animation_step = pk_animation_step % HUE_MAX;
}

static void per_key_effect_swirl(void) {
    for (int i = 0; i < PER_KEY_COUNT; i++) {
        struct zmk_led_hsb hsb = lm_state.color;
        hsb.h = (HUE_MAX / PER_KEY_COUNT * i + pk_animation_step) % HUE_MAX;
        hsb.b = scale_brt(hsb.b, CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX);

        uint8_t led_idx = per_key_map[i];
        if (led_idx < TOTAL_LEDS) {
            pixels[led_idx] = hsb_to_rgb(hsb);
        }
    }

    pk_animation_step += lm_state.animation_speed * 2;
    pk_animation_step = pk_animation_step % HUE_MAX;
}

/* Reactive fade ticks based on speed 1-5: 800ms, 600ms, 400ms, 200ms, 0ms */
static inline uint8_t reactive_fade_ticks(void) {
    static const uint8_t ticks[] = {16, 12, 8, 4, 1};
    return ticks[lm_state.animation_speed - 1];
}

static void reactive_fade_render(uint16_t hue, int i) {
    uint8_t fade_total = reactive_fade_ticks();
    uint8_t brt = BRT_MAX * key_states[i].brightness / fade_total;

    struct zmk_led_hsb hsb = {.h = hue, .s = lm_state.color.s, .b = BRT_MAX};
    struct led_rgb rgb = hsb_to_rgb(hsb);
    uint32_t scale = (uint32_t)brt * lm_state.color.b * CONFIG_ZMK_LED_MAP_REACTIVE_BRT_MAX;
    uint32_t divisor = (uint32_t)BRT_MAX * 100 * 100;
    rgb.r = (uint8_t)((uint32_t)rgb.r * scale / divisor);
    rgb.g = (uint8_t)((uint32_t)rgb.g * scale / divisor);
    rgb.b = (uint8_t)((uint32_t)rgb.b * scale / divisor);
    uint8_t led_idx = per_key_map[i];
    if (led_idx < TOTAL_LEDS) {
        pixels[led_idx] = rgb;
    }
}

static void per_key_effect_reactive_fade_full(void) {
    for (int i = 0; i < PER_KEY_COUNT; i++) {
        if (key_states[i].brightness > 0) {
            reactive_fade_render(key_states[i].hue, i);
        }
    }

    for (int i = 0; i < PER_KEY_COUNT; i++) {
        if (!key_states[i].pressed && key_states[i].brightness > 0) {
            key_states[i].brightness--;
        }
    }
}

static void per_key_effect_reactive_fade_solid(void) {
    for (int i = 0; i < PER_KEY_COUNT; i++) {
        if (key_states[i].brightness > 0) {
            reactive_fade_render(lm_state.color.h, i);
        }
    }

    for (int i = 0; i < PER_KEY_COUNT; i++) {
        if (!key_states[i].pressed && key_states[i].brightness > 0) {
            key_states[i].brightness--;
        }
    }
}

#define STARRY_FADE_IN_TICKS 10  /* ~500ms linear fade in */
#define STARRY_FADE_OUT_TICKS 10 /* ~500ms linear fade out */

static void per_key_effect_starry(void) {
    /* Randomly trigger a key every 200-900ms with random color */
    int64_t now = k_uptime_get();
    if (now >= starry_next_trigger) {
        int idx = k_cycle_get_32() % PER_KEY_COUNT;
        key_states[idx].hue = (uint16_t)(k_cycle_get_32() % HUE_MAX);
        key_states[idx].fade_in_ticks = STARRY_FADE_IN_TICKS;
        key_states[idx].hold_ticks = 20 + (k_cycle_get_32() % 41); /* 1-3s */
        key_states[idx].brightness = STARRY_FADE_OUT_TICKS;        /* preload fade-out counter */
        starry_next_trigger = now + 200 + (k_cycle_get_32() % 701);
    }

    /* Render and advance phases: fade in → hold → fade out (all linear) */
    for (int i = 0; i < PER_KEY_COUNT; i++) {
        uint8_t brt;

        if (key_states[i].fade_in_ticks > 0) {
            brt = BRT_MAX * (STARRY_FADE_IN_TICKS - key_states[i].fade_in_ticks) /
                  STARRY_FADE_IN_TICKS;
            key_states[i].fade_in_ticks--;
        } else if (key_states[i].hold_ticks > 0) {
            brt = BRT_MAX;
            key_states[i].hold_ticks--;
        } else if (key_states[i].brightness > 0) {
            brt = BRT_MAX * key_states[i].brightness / STARRY_FADE_OUT_TICKS;
            key_states[i].brightness--;
        } else {
            continue;
        }

        /* Compute HSB at full brightness, then scale RGB with combined
         * brightness in one step to preserve sub-levels at low settings */
        struct zmk_led_hsb hsb = {.h = key_states[i].hue, .s = lm_state.color.s, .b = BRT_MAX};
        struct led_rgb rgb = hsb_to_rgb(hsb);
        uint32_t scale = (uint32_t)brt * lm_state.color.b * CONFIG_ZMK_LED_MAP_REACTIVE_BRT_MAX;
        uint32_t divisor = (uint32_t)BRT_MAX * 100 * 100;
        rgb.r = (uint8_t)((uint32_t)rgb.r * scale / divisor);
        rgb.g = (uint8_t)((uint32_t)rgb.g * scale / divisor);
        rgb.b = (uint8_t)((uint32_t)rgb.b * scale / divisor);
        uint8_t led_idx = per_key_map[i];
        if (led_idx < TOTAL_LEDS) {
            pixels[led_idx] = rgb;
        }
    }
}

static void per_key_effect_row_wave(uint16_t hue_start, uint16_t hue_range, int dir) {
    int key_idx = 0;
    for (int row = 0; row < PER_KEY_ROW_COUNT; row++) {
        uint16_t hue = (hue_start + (uint16_t)row * hue_range / (PER_KEY_ROW_COUNT - 1) + HUE_MAX +
                        dir * pk_animation_step) %
                       HUE_MAX;
        struct zmk_led_hsb hsb = {
            .h = hue,
            .s = lm_state.color.s,
            .b = scale_brt(lm_state.color.b, CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX),
        };
        struct led_rgb color = hsb_to_rgb(hsb);

        for (int col = 0; col < per_key_row_sizes[row]; col++) {
            uint8_t led_idx = per_key_map[key_idx++];
            if (led_idx < TOTAL_LEDS) {
                pixels[led_idx] = color;
            }
        }
    }

    pk_animation_step += lm_state.animation_speed;
    pk_animation_step = pk_animation_step % HUE_MAX;
}

static void per_key_effect_col_wave(uint16_t hue_start, uint16_t hue_range, int dir) {
    for (int i = 0; i < PER_KEY_COUNT; i++) {
        uint16_t hue = (hue_start + (uint16_t)per_key_col[i] * hue_range / (PER_KEY_COL_MAX - 1) +
                        HUE_MAX + dir * pk_animation_step) %
                       HUE_MAX;
        struct zmk_led_hsb hsb = {
            .h = hue,
            .s = lm_state.color.s,
            .b = scale_brt(lm_state.color.b, CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX),
        };
        uint8_t led_idx = per_key_map[i];
        if (led_idx < TOTAL_LEDS) {
            pixels[led_idx] = hsb_to_rgb(hsb);
        }
    }

    pk_animation_step += lm_state.animation_speed;
    pk_animation_step = pk_animation_step % HUE_MAX;
}

static void render_per_key_leds(void) {
    if (!lm_state.per_key_on) {
        return;
    }

    switch (lm_state.current_effect) {
    case PER_KEY_EFFECT_SOLID:
        per_key_effect_solid();
        break;
    case PER_KEY_EFFECT_BREATHE:
        per_key_effect_breathe();
        break;
    case PER_KEY_EFFECT_SPECTRUM:
        per_key_effect_spectrum();
        break;
    case PER_KEY_EFFECT_SWIRL:
        per_key_effect_swirl();
        break;
    case PER_KEY_EFFECT_REACTIVE_FADE_FULL:
    case PER_KEY_EFFECT_REACTIVE_FADE_COOL:
    case PER_KEY_EFFECT_REACTIVE_FADE_WARM:
        per_key_effect_reactive_fade_full();
        break;
    case PER_KEY_EFFECT_REACTIVE_FADE_SOLID:
        per_key_effect_reactive_fade_solid();
        break;
    case PER_KEY_EFFECT_ROW_WAVE_COOL:
        per_key_effect_row_wave(120, 120, 1);
        break;
    case PER_KEY_EFFECT_ROW_WAVE_WARM:
        per_key_effect_row_wave(0, 60, 1);
        break;
    case PER_KEY_EFFECT_ROW_WAVE_FULL:
        per_key_effect_row_wave(0, 359, 1);
        break;
    case PER_KEY_EFFECT_ROW_WAVE_COOL_REV:
        per_key_effect_row_wave(120, 120, -1);
        break;
    case PER_KEY_EFFECT_ROW_WAVE_WARM_REV:
        per_key_effect_row_wave(0, 60, -1);
        break;
    case PER_KEY_EFFECT_ROW_WAVE_FULL_REV:
        per_key_effect_row_wave(0, 359, -1);
        break;
    case PER_KEY_EFFECT_COL_WAVE_COOL:
        per_key_effect_col_wave(120, 120, 1);
        break;
    case PER_KEY_EFFECT_COL_WAVE_WARM:
        per_key_effect_col_wave(0, 60, 1);
        break;
    case PER_KEY_EFFECT_COL_WAVE_FULL:
        per_key_effect_col_wave(0, 359, 1);
        break;
    case PER_KEY_EFFECT_COL_WAVE_COOL_REV:
        per_key_effect_col_wave(120, 120, -1);
        break;
    case PER_KEY_EFFECT_COL_WAVE_WARM_REV:
        per_key_effect_col_wave(0, 60, -1);
        break;
    case PER_KEY_EFFECT_COL_WAVE_FULL_REV:
        per_key_effect_col_wave(0, 359, -1);
        break;
    case PER_KEY_EFFECT_STARRY:
        per_key_effect_starry();
        break;
    default:
        break;
    }
}

/* --- Per-key BLE profile status overlay --- */

/* The overlay occupies the top per-key row; the whole row is blanked while
 * the BLE profile status is flashing so it does not mix with the per-key
 * effect. Row width comes from the board LED-map header. */
#define BT_STATUS_ROW_KEYS (per_key_row_sizes[0])

/* How long BT status feedback runs after a profile change: 3 blink periods.
 * Shared by the overlay's green window and the dedicated BT LED's solid
 * window so the two indicators start and stop together. */
#define BT_STATUS_FEEDBACK_MS (3 * CONFIG_ZMK_LED_MAP_BAT_FLICK_PERIOD)

/* True while the per-key BLE profile status is being shown (blue "ready to
 * connect", or the green just-connected 3-flash). Used to blank the top row,
 * to suppress the dedicated BT status LED (redundant), and to keep the render
 * timer alive via led_map_check_timer(). Gated like the dedicated BT LED
 * (only after a profile change, not on USB) but deliberately NOT on the
 * per-key/indicator toggles: BLE status lights up even on a dark board. */
static bool bt_profile_overlay_active(void) {
    /* BLE profile / endpoint state only exists where the host connection
     * lives (non-split keyboard or split central). */
#if LED_MAP_HAS_HOST_STATE && IS_ENABLED(CONFIG_ZMK_BLE)
    if (indicator_cache.bt_changed_at <= 0 ||
        zmk_endpoint_get_selected().transport == ZMK_TRANSPORT_USB) {
        return false;
    }
    if (bt_overlay_green_until > k_uptime_get()) {
        return true; /* green just-connected window */
    }
    /* Blue: the active profile is open (never bonded) and waiting for a new
     * device. Queried live so state restored by settings load after init, or
     * changed without an event, is never stale. */
    return zmk_ble_active_profile_is_open() && !zmk_ble_active_profile_is_connected();
#else
    return false;
#endif
}

/* Overlay the active BLE profile's status onto its top-row key:
 *   - green, 3 flashes : the profile just connected (after switching to it)
 *   - blue, flashing   : the profile is open / ready to pair a new device
 * Only the active profile's key is shown. Profile index maps directly to key
 * position (0 = leftmost top-row key). */
static void render_bt_profile_overlay(void) {
#if LED_MAP_HAS_HOST_STATE && IS_ENABLED(CONFIG_ZMK_BLE)
    if (!bt_profile_overlay_active()) {
        return; /* no status to show; per-key effect runs normally */
    }

    /* Blank the whole top row while showing status so the flash reads cleanly
     * instead of mixing with the per-key effect. */
    for (int i = 0; i < BT_STATUS_ROW_KEYS; i++) {
        uint8_t idx = per_key_map[i];
        if (idx < TOTAL_LEDS) {
            pixels[idx] = (struct led_rgb){0};
        }
    }

    uint8_t p = zmk_ble_active_profile_index();
    if (p >= BT_STATUS_ROW_KEYS) {
        return; /* profile has no key on the top row */
    }
    uint8_t led_idx = per_key_map[p];
    if (led_idx >= TOTAL_LEDS) {
        return;
    }

    /* Blink phase is anchored to the profile-change timestamp (like the
     * battery display) so the green window renders exactly 3 clean flashes
     * no matter when the connect lands. */
    int64_t now = k_uptime_get();
    if (flick_phase_on(now - indicator_cache.bt_changed_at)) {
        uint16_t hue = (bt_overlay_green_until > now) ? BT_HUE_CONNECTED : BT_HUE_OPEN;
        struct zmk_led_hsb hsb = {.h = hue, .s = SAT_MAX, .b = CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX};
        pixels[led_idx] = hsb_to_rgb(hsb);
    }
#endif
}

/* --- Indicator rendering --- */

/* True when a host lock indicator (HID_INDICATOR_* mask) is on for the
 * current endpoint. Lock states only mean something while that host is
 * connected: a BLE host that went away would otherwise leave its last
 * state lit indefinitely. On a split peripheral the central relays the
 * host's indicators and connection state isn't available here, so the
 * relayed state is shown as-is. */
static inline bool lock_indicator_on(uint8_t mask) {
#if IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
    if (!(indicator_cache.hid_indicators & mask)) {
        return false;
    }
#if LED_MAP_HAS_HOST_STATE
    return zmk_endpoint_is_connected();
#else
    return true;
#endif
#else
    return false;
#endif
}

static void render_indicator_leds(void) {
/* Scale an RGB value by indicator brightness percentage */
#define INDICATOR_SCALE_RGB(rgb_val)                                                               \
    ((struct led_rgb){                                                                             \
        .r = (uint8_t)((uint16_t)(rgb_val).r * CONFIG_ZMK_LED_MAP_INDICATOR_BRT_MAX / 100),        \
        .g = (uint8_t)((uint16_t)(rgb_val).g * CONFIG_ZMK_LED_MAP_INDICATOR_BRT_MAX / 100),        \
        .b = (uint8_t)((uint16_t)(rgb_val).b * CONFIG_ZMK_LED_MAP_INDICATOR_BRT_MAX / 100),        \
    })

    /* Battery display takes exclusive control of indicator LEDs.
     * Flick 3 times then off. During off phase, indicator LEDs are black. */
    {
        int64_t bat_elapsed = k_uptime_get() - indicator_cache.bat_requested_at;
        int period = CONFIG_ZMK_LED_MAP_BAT_FLICK_PERIOD;
        int total_duration = 3 * period;

        if (indicator_cache.bat_requested_at > 0 && bat_elapsed < total_duration) {
            struct led_rgb black = {.r = 0, .g = 0, .b = 0};
            bool show = flick_phase_on(bat_elapsed);

            struct led_rgb led0 = black, led1 = black, led2 = black;

            if (show) {
                uint8_t soc = zmk_battery_state_of_charge();
                struct led_rgb cyan = {.r = 0, .g = 255, .b = 255};
                struct led_rgb red = {.r = 255, .g = 0, .b = 0};

                if (soc >= 80) {
                    led0 = cyan;
                    led1 = cyan;
                    led2 = cyan;
                } else if (soc >= 50) {
                    led1 = cyan;
                    led2 = cyan;
                } else if (soc >= 20) {
                    led2 = cyan;
                } else {
                    led2 = red;
                }
            }

#if CAPS_LED_INDEX >= 0
            pixels[CAPS_LED_INDEX] = INDICATOR_SCALE_RGB(led0);
#endif
#if BT_LED_INDEX >= 0
            pixels[BT_LED_INDEX] = INDICATOR_SCALE_RGB(led1);
#endif
#if LAYER_LED_INDEX >= 0
            pixels[LAYER_LED_INDEX] = INDICATOR_SCALE_RGB(led2);
#endif
            return;
        }
    }

    /* Everything below is ambient indicator state governed by the
     * indicators toggle. The battery display above is an explicit request
     * (key press or low-battery warning) and shows regardless. */
    if (!lm_state.indicators_on) {
        return;
    }

    /* USB connection animation: sweep in then out, 2 cycles
     * Step 0: LED 0
     * Step 1: LED 0,1
     * Step 2: LED 0,1,2
     * Step 3: LED 1,2
     * Step 4: LED 2
     * (5 steps per cycle)
     */
    {
        int64_t usb_elapsed = k_uptime_get() - indicator_cache.usb_connected_at;
        int period = 500;
        int steps_per_cycle = 5;
        int total_duration = steps_per_cycle * period;

        if (indicator_cache.usb_connected_at > 0 && usb_elapsed < total_duration) {
            struct led_rgb green = {.r = 0, .g = 255, .b = 0};
            int step = (int)(usb_elapsed / period) % steps_per_cycle;

#if CAPS_LED_INDEX >= 0
            if (step <= 2) {
                pixels[CAPS_LED_INDEX] = INDICATOR_SCALE_RGB(green);
            }
#endif
#if BT_LED_INDEX >= 0
            if (step >= 1 && step <= 3) {
                pixels[BT_LED_INDEX] = INDICATOR_SCALE_RGB(green);
            }
#endif
#if LAYER_LED_INDEX >= 0
            if (step >= 2) {
                pixels[LAYER_LED_INDEX] = INDICATOR_SCALE_RGB(green);
            }
#endif
            return;
        }
    }

    /* Normal indicator rendering (caps lock / adjustment, num lock, scroll
     * lock, BT, layer) */

#if CAPS_LED_INDEX >= 0
    {
        int64_t adj_elapsed = k_uptime_get() - indicator_cache.adjust_at;
        if (indicator_cache.adjust_at > 0 && adj_elapsed < 1000) {
            /* Adjustment indicator: red (0) at min → purple (280) at max */
            uint16_t hue = (uint16_t)((uint32_t)indicator_cache.adjust_level * 280 / 100);
            struct zmk_led_hsb hsb = {.h = hue, .s = SAT_MAX, .b = BRT_MAX};
            pixels[CAPS_LED_INDEX] = INDICATOR_SCALE_RGB(hsb_to_rgb(hsb));
        } else if (lock_indicator_on(HID_INDICATOR_CAPS_LOCK)) {
            struct led_rgb color = {
                .r = CONFIG_ZMK_LED_MAP_CAPS_R,
                .g = CONFIG_ZMK_LED_MAP_CAPS_G,
                .b = CONFIG_ZMK_LED_MAP_CAPS_B,
            };
            pixels[CAPS_LED_INDEX] = INDICATOR_SCALE_RGB(color);
        }
    }
#endif

#if NUM_LED_INDEX >= 0
    if (lock_indicator_on(HID_INDICATOR_NUM_LOCK)) {
        struct led_rgb color = {
            .r = CONFIG_ZMK_LED_MAP_NUM_R,
            .g = CONFIG_ZMK_LED_MAP_NUM_G,
            .b = CONFIG_ZMK_LED_MAP_NUM_B,
        };
        pixels[NUM_LED_INDEX] = INDICATOR_SCALE_RGB(color);
    }
#endif

#if SCROLL_LED_INDEX >= 0
    if (lock_indicator_on(HID_INDICATOR_SCROLL_LOCK)) {
        struct led_rgb color = {
            .r = CONFIG_ZMK_LED_MAP_SCROLL_R,
            .g = CONFIG_ZMK_LED_MAP_SCROLL_G,
            .b = CONFIG_ZMK_LED_MAP_SCROLL_B,
        };
        pixels[SCROLL_LED_INDEX] = INDICATOR_SCALE_RGB(color);
    }
#endif

#if BT_LED_INDEX >= 0
    {
        /* BT indicator: only active on boot or profile switch, not on USB.
         * Connected: solid for the shared feedback window, then off.
         * Not connected: flick until idle timeout.
         * Suppressed while the per-key profile overlay is showing (redundant).
         * The solid window matches the overlay's green window so the LED does
         * not pop back on after the overlay's flashes end.
         * bt_changed_at is only ever set on a non-split keyboard or the split
         * central (the BLE-profile handler is host-state gated), so on a
         * peripheral this block is inert and the central-only endpoint lookup
         * must be compiled out. */
        if (indicator_cache.bt_changed_at > 0 &&
#if LED_MAP_HAS_HOST_STATE
            zmk_endpoint_get_selected().transport != ZMK_TRANSPORT_USB &&
#endif
            !bt_profile_overlay_active()) {
            /* Per-profile palette: blue, green, red, yellow, magenta.
             * One entry per profile (ZMK_BLE_PROFILE_COUNT = 5 here). */
            static const uint16_t bt_hues[] = {240, 120, 0, 60, 300};
            uint8_t idx = indicator_cache.bt_profile_index % ARRAY_SIZE(bt_hues);
            struct zmk_led_hsb hsb = {.h = bt_hues[idx], .s = SAT_MAX, .b = BRT_MAX};
            struct led_rgb color = hsb_to_rgb(hsb);

            if (indicator_cache.bt_connected) {
                int64_t elapsed = k_uptime_get() - indicator_cache.bt_changed_at;
                if (elapsed < BT_STATUS_FEEDBACK_MS) {
                    pixels[BT_LED_INDEX] = INDICATOR_SCALE_RGB(color);
                }
            } else if (flick_phase_on(k_uptime_get())) {
                pixels[BT_LED_INDEX] = INDICATOR_SCALE_RGB(color);
            }
        }
    }
#endif

#if LAYER_LED_INDEX >= 0
    {
        uint8_t layer = indicator_cache.active_layer;
        if (layer > 0 && layer <= 7) {
            static const struct led_rgb layer_colors[] = {
                {.r = CONFIG_ZMK_LED_MAP_LAYER1_R,
                 .g = CONFIG_ZMK_LED_MAP_LAYER1_G,
                 .b = CONFIG_ZMK_LED_MAP_LAYER1_B},
                {.r = CONFIG_ZMK_LED_MAP_LAYER2_R,
                 .g = CONFIG_ZMK_LED_MAP_LAYER2_G,
                 .b = CONFIG_ZMK_LED_MAP_LAYER2_B},
                {.r = CONFIG_ZMK_LED_MAP_LAYER3_R,
                 .g = CONFIG_ZMK_LED_MAP_LAYER3_G,
                 .b = CONFIG_ZMK_LED_MAP_LAYER3_B},
                {.r = CONFIG_ZMK_LED_MAP_LAYER4_R,
                 .g = CONFIG_ZMK_LED_MAP_LAYER4_G,
                 .b = CONFIG_ZMK_LED_MAP_LAYER4_B},
                {.r = CONFIG_ZMK_LED_MAP_LAYER5_R,
                 .g = CONFIG_ZMK_LED_MAP_LAYER5_G,
                 .b = CONFIG_ZMK_LED_MAP_LAYER5_B},
                {.r = CONFIG_ZMK_LED_MAP_LAYER6_R,
                 .g = CONFIG_ZMK_LED_MAP_LAYER6_G,
                 .b = CONFIG_ZMK_LED_MAP_LAYER6_B},
                {.r = CONFIG_ZMK_LED_MAP_LAYER7_R,
                 .g = CONFIG_ZMK_LED_MAP_LAYER7_G,
                 .b = CONFIG_ZMK_LED_MAP_LAYER7_B},
            };
            pixels[LAYER_LED_INDEX] = INDICATOR_SCALE_RGB(layer_colors[layer - 1]);
        }
    }
#endif
}

/* --- Tick & timer management --- */

static bool led_map_timer_running;

static void led_map_check_timer(void);

/* Last frame actually transmitted to the strip. WS2812 LEDs latch their last
 * value, so identical frames (solid effect, blink off-phases, all-off on USB)
 * can skip the ~1.5ms blocking SPI transfer that otherwise runs every tick.
 * pixels_force_update guarantees the first frame after a timer start is sent,
 * since the strip may power up with garbage after the ext power rail enables. */
static struct led_rgb pixels_last[TOTAL_LEDS];
static bool pixels_force_update = true;

#if IS_ENABLED(CONFIG_ZMK_LED_MAP_GAMMA_CORRECTION)
/* Gamma 2.2 lookup: perceptual (linear pixel values) -> WS2812 PWM duty.
 * Applied once per transmitted frame; the pixel buffer itself stays linear
 * so all render math and the frame dirty-check are unaffected. Nonzero
 * inputs are floored to 1 so dim content (low indicator caps, fade tails)
 * stays lit instead of being crushed to black. */
static const uint8_t gamma_lut[256] = {
    0,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   //
    1,   1,   1,   1,   1,   1,   1,   1,   1,   2,   2,   2,   2,   2,   2,   2,   //
    3,   3,   3,   3,   3,   4,   4,   4,   4,   5,   5,   5,   5,   6,   6,   6,   //
    6,   7,   7,   7,   8,   8,   8,   9,   9,   9,   10,  10,  11,  11,  11,  12,  //
    12,  13,  13,  13,  14,  14,  15,  15,  16,  16,  17,  17,  18,  18,  19,  19,  //
    20,  20,  21,  22,  22,  23,  23,  24,  25,  25,  26,  26,  27,  28,  28,  29,  //
    30,  30,  31,  32,  33,  33,  34,  35,  35,  36,  37,  38,  39,  39,  40,  41,  //
    42,  43,  43,  44,  45,  46,  47,  48,  49,  49,  50,  51,  52,  53,  54,  55,  //
    56,  57,  58,  59,  60,  61,  62,  63,  64,  65,  66,  67,  68,  69,  70,  71,  //
    73,  74,  75,  76,  77,  78,  79,  81,  82,  83,  84,  85,  87,  88,  89,  90,  //
    91,  93,  94,  95,  97,  98,  99,  100, 102, 103, 105, 106, 107, 109, 110, 111, //
    113, 114, 116, 117, 119, 120, 121, 123, 124, 126, 127, 129, 130, 132, 133, 135, //
    137, 138, 140, 141, 143, 145, 146, 148, 149, 151, 153, 154, 156, 158, 159, 161, //
    163, 165, 166, 168, 170, 172, 173, 175, 177, 179, 181, 182, 184, 186, 188, 190, //
    192, 194, 196, 197, 199, 201, 203, 205, 207, 209, 211, 213, 215, 217, 219, 221, //
    223, 225, 227, 229, 231, 234, 236, 238, 240, 242, 244, 246, 248, 251, 253, 255, //
};
#endif

static void led_map_update_strip(void) {
    if (pixels_force_update || memcmp(pixels, pixels_last, sizeof(pixels)) != 0) {
        pixels_force_update = false;
        memcpy(pixels_last, pixels, sizeof(pixels));
#if IS_ENABLED(CONFIG_ZMK_LED_MAP_GAMMA_CORRECTION)
        static struct led_rgb tx[TOTAL_LEDS];
        for (int i = 0; i < TOTAL_LEDS; i++) {
            tx[i].r = gamma_lut[pixels[i].r];
            tx[i].g = gamma_lut[pixels[i].g];
            tx[i].b = gamma_lut[pixels[i].b];
        }
        led_strip_update_rgb(led_strip_dev, tx, TOTAL_LEDS);
#else
        led_strip_update_rgb(led_strip_dev, pixels, TOTAL_LEDS);
#endif
    }
}

#if IS_ENABLED(CONFIG_ZMK_LED_MAP_DARK_PAUSE)
/* A dark frame must outlast one full blink period before pausing, so blink
 * off-phases (battery flicks, BT status) never cut the rail mid-animation. */
#define LED_MAP_DARK_PAUSE_MS MAX(1000, CONFIG_ZMK_LED_MAP_BAT_FLICK_PERIOD)

static bool led_map_frame_is_dark(void) {
    for (int i = 0; i < TOTAL_LEDS; i++) {
        if (pixels[i].r | pixels[i].g | pixels[i].b) {
            return false;
        }
    }
    return true;
}

/* True when the frame only changes in response to events: no time-driven
 * per-key or underglow animation is running. Time-driven effects (breathe,
 * spectrum, swirl, waves, starry) must keep ticking, so they never pause. */
static bool led_map_frame_event_driven(void) {
#if UNDERGLOW_COUNT > 0
    struct zmk_rgb_underglow_render_state ug;
    if (zmk_rgb_underglow_get_render_state(&ug) == 0 && ug.on) {
        return false;
    }
#endif
    if (!lm_state.per_key_on) {
        return true;
    }
    switch (lm_state.current_effect) {
    case PER_KEY_EFFECT_REACTIVE_FADE_FULL:
    case PER_KEY_EFFECT_REACTIVE_FADE_COOL:
    case PER_KEY_EFFECT_REACTIVE_FADE_WARM:
    case PER_KEY_EFFECT_REACTIVE_FADE_SOLID:
        return true;
    default:
        return false;
    }
}

/* Dark pause: WS2812s draw quiescent current even when showing black, so
 * once an event-driven frame has stayed dark long enough, cut the rail and
 * stop the tick. Any event that may light something requests a timer
 * check, which ends the pause (see led_map_check_timer_work_handler). */
static void led_map_update_dark_pause(void) {
    if (!led_map_frame_is_dark() || !led_map_frame_event_driven() || zmk_usb_is_powered()) {
        led_map_dark_since = 0;
        return;
    }
    int64_t now = k_uptime_get();
    if (led_map_dark_since == 0) {
        led_map_dark_since = now;
    } else if (now - led_map_dark_since >= LED_MAP_DARK_PAUSE_MS) {
        led_map_dark_paused = true;
    }
}
#endif /* IS_ENABLED(CONFIG_ZMK_LED_MAP_DARK_PAUSE) */

static void led_map_tick(struct k_work *work) {
    memset(pixels, 0, sizeof(pixels));

    render_underglow_leds();
    render_per_key_leds();
    render_bt_profile_overlay();
    render_indicator_leds();

    led_map_update_strip();

    /* Re-evaluate after rendering so the timer self-stops once a time-bounded
     * status (e.g. the BT green flash) ends and nothing else needs LEDs.
     * Already on the low-priority queue, so call directly. */
#if IS_ENABLED(CONFIG_ZMK_LED_MAP_DARK_PAUSE)
    led_map_update_dark_pause();
#endif
    led_map_check_timer();
}

K_WORK_DEFINE(led_map_tick_work, led_map_tick);

static void led_map_tick_handler(struct k_timer *timer) {
    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &led_map_tick_work);
}

K_TIMER_DEFINE(led_map_timer, led_map_tick_handler, NULL);

static void led_map_stop_timer(void) {
    if (led_map_timer_running) {
        k_timer_stop(&led_map_timer);
        led_map_timer_running = false;
        memset(pixels, 0, sizeof(pixels));
        led_map_update_strip(); /* keeps pixels_last in sync */
    }
}

static void led_map_start_timer(void) {
    if (!led_map_timer_running) {
        /* Strip state is unknown after the ext power rail was off. */
        pixels_force_update = true;
        k_timer_start(&led_map_timer, K_MSEC(2), K_MSEC(50));
        led_map_timer_running = true;
    }
}

static void led_map_set_ext_power(bool on) {
#if DT_HAS_COMPAT_STATUS_OKAY(zmk_ext_power_generic)
    /* Written unconditionally (just a register write): the ext-power driver
     * may restore its own saved state on PM resume behind our back. */
    for (size_t i = 0; i < ARRAY_SIZE(led_rail_gpios); i++) {
        gpio_pin_set_dt(&led_rail_gpios[i], on);
    }
#endif
}

/* True while the battery level display (3 flicks) is showing. */
static bool bat_display_active(void) {
    return indicator_cache.bat_requested_at > 0 &&
           k_uptime_get() - indicator_cache.bat_requested_at <
               3 * CONFIG_ZMK_LED_MAP_BAT_FLICK_PERIOD;
}

static void led_map_check_timer(void) {
    bool need_leds;

    /* Never stop the timer when USB powered */
    if (zmk_usb_is_powered()) {
        need_leds = true;
    } else if (led_map_idle || led_map_dark_paused) {
        need_leds = false;
    } else {
        struct zmk_rgb_underglow_render_state ug;
        /* Underglow's on-flag only matters if the board has underglow LEDs;
         * otherwise it would keep the rail powered with nothing to show. */
        bool ug_on = UNDERGLOW_COUNT > 0 && zmk_rgb_underglow_get_render_state(&ug) == 0 && ug.on;
        need_leds = lm_state.per_key_on || lm_state.indicators_on || ug_on ||
                    bt_profile_overlay_active() || bat_display_active();
    }

    if (need_leds) {
        led_map_set_ext_power(true);
        led_map_start_timer();
    } else {
        led_map_stop_timer();
        led_map_set_ext_power(false);
    }
}

static void led_map_check_timer_work_handler(struct k_work *work) {
    /* Every requested check means something may have changed that needs
     * showing, so it also ends a dark pause. */
    led_map_dark_paused = false;
    led_map_dark_since = 0;
    led_map_check_timer();
}

K_WORK_DEFINE(led_map_check_timer_work, led_map_check_timer_work_handler);

/* Timer start/stop and the ext-power rail are only ever driven from the
 * low-priority workqueue (this work item and led_map_tick), so events on
 * other threads can't interleave with a stop in progress. */
static void led_map_request_timer_check(void) {
    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &led_map_check_timer_work);
}

/* --- Event listeners --- */

#if CONFIG_ZMK_LED_MAP_LOW_BAT_WARN_LEVEL > 0
/* Automatic low-battery warning: trigger the battery display when the state
 * of charge drops to the threshold, re-warn after each further 5% drop, and
 * re-arm once charging / back above the threshold.
 *
 * State of charge is derived from battery voltage, which sags transiently
 * under LED/radio load bursts (a BLE reconnect plus a bright reactive flash
 * can dip the reading by 10-20%). A single low reading therefore only
 * schedules a confirmation for after the next battery sample; the warning
 * flicks only if the reading is still low then. A recovery event cancels
 * the pending confirmation. */
static uint8_t bat_warned_at_soc = 0xFF; /* 0xFF = not currently warned */
static bool bat_warn_deferred;           /* confirmed while idle: show when active */
static struct k_work_delayable bat_warn_work;

static void bat_warn_work_handler(struct k_work *work) {
    uint8_t soc = zmk_battery_state_of_charge();

    if (zmk_usb_is_powered() || soc > CONFIG_ZMK_LED_MAP_LOW_BAT_WARN_LEVEL) {
        return; /* transient sag: the reading recovered */
    }
    if (led_map_idle) {
        /* LEDs are off while idle: don't consume the warning unseen; show
         * it when the keyboard becomes active again. */
        bat_warn_deferred = true;
        return;
    }
    if (bat_warned_at_soc == 0xFF || soc + 5 <= bat_warned_at_soc) {
        bat_warned_at_soc = soc;
        zmk_led_map_show_battery();
    }
}

static void led_map_handle_battery_level(uint8_t soc) {
    if (zmk_usb_is_powered() || soc > CONFIG_ZMK_LED_MAP_LOW_BAT_WARN_LEVEL) {
        bat_warned_at_soc = 0xFF;
        k_work_cancel_delayable(&bat_warn_work);
        return;
    }
    /* Confirm after the next periodic battery sample; scheduling is a no-op
     * if a confirmation is already pending. */
    k_work_schedule(&bat_warn_work, K_SECONDS(CONFIG_ZMK_BATTERY_REPORT_INTERVAL + 10));
}
#endif

static int led_map_event_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *pos_ev = as_zmk_position_state_changed(eh);
    if (pos_ev != NULL) {
        if (pos_ev->position < PER_KEY_COUNT) {
            key_states[pos_ev->position].pressed = pos_ev->state;
            if (pos_ev->state) {
                switch (lm_state.current_effect) {
                case PER_KEY_EFFECT_REACTIVE_FADE_COOL:
                    key_states[pos_ev->position].hue = 120 + (uint16_t)(k_cycle_get_32() % 121);
                    key_states[pos_ev->position].brightness = reactive_fade_ticks();
                    break;
                case PER_KEY_EFFECT_REACTIVE_FADE_WARM:
                    key_states[pos_ev->position].hue = (uint16_t)(k_cycle_get_32() % 61);
                    key_states[pos_ev->position].brightness = reactive_fade_ticks();
                    break;
                case PER_KEY_EFFECT_REACTIVE_FADE_FULL:
                case PER_KEY_EFFECT_REACTIVE_FADE_SOLID:
                    key_states[pos_ev->position].hue = (uint16_t)(k_cycle_get_32() % HUE_MAX);
                    key_states[pos_ev->position].brightness = reactive_fade_ticks();
                    break;
                default:
                    break;
                }
            }
        }
        led_map_request_timer_check(); /* a reactive flash may need the rail */
        return ZMK_EV_EVENT_BUBBLE;
    }

#if IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
    const struct zmk_hid_indicators_changed *ind_ev = as_zmk_hid_indicators_changed(eh);
    if (ind_ev != NULL) {
        indicator_cache.hid_indicators = ind_ev->indicators;
        led_map_request_timer_check();
        return ZMK_EV_EVENT_BUBBLE;
    }
#endif

#if LED_MAP_HAS_HOST_STATE && IS_ENABLED(CONFIG_ZMK_BLE)
    const struct zmk_ble_active_profile_changed *bt_ev = as_zmk_ble_active_profile_changed(eh);
    if (bt_ev != NULL) {
        indicator_cache.bt_profile_index = bt_ev->index;
        indicator_cache.bt_connected = zmk_ble_active_profile_is_connected();
        indicator_cache.bt_changed_at = k_uptime_get();

        /* Per-key profile overlay: (re)start the green "connected" window on
         * any profile event while connected — a switch, a fresh connect, or a
         * same-profile re-select (feedback replay). The blue "open" state
         * needs no bookkeeping here (queried live at render time). Anchored
         * to bt_changed_at, which also anchors the blink phase. */
        if (indicator_cache.bt_connected) {
            bt_overlay_green_until = indicator_cache.bt_changed_at + BT_STATUS_FEEDBACK_MS;
        }
        /* The status may need to display while all other LED sources are off:
         * start the render timer if the overlay is now active. */
        led_map_request_timer_check();
        return ZMK_EV_EVENT_BUBBLE;
    }
#endif

#if LED_MAP_HAS_HOST_STATE
    const struct zmk_layer_state_changed *layer_ev = as_zmk_layer_state_changed(eh);
    if (layer_ev != NULL) {
        indicator_cache.active_layer = zmk_keymap_highest_layer_active();
        led_map_request_timer_check();
        return ZMK_EV_EVENT_BUBBLE;
    }
#endif

#if CONFIG_ZMK_LED_MAP_LOW_BAT_WARN_LEVEL > 0
    const struct zmk_battery_state_changed *bat_ev = as_zmk_battery_state_changed(eh);
    if (bat_ev != NULL) {
        led_map_handle_battery_level(bat_ev->state_of_charge);
        return ZMK_EV_EVENT_BUBBLE;
    }
#endif

    const struct zmk_usb_conn_state_changed *usb_ev = as_zmk_usb_conn_state_changed(eh);
    if (usb_ev != NULL) {
        if (usb_ev->conn_state == ZMK_USB_CONN_NONE) {
            indicator_cache.usb_connected_at = 0;
            indicator_cache.bt_changed_at = k_uptime_get();
        } else {
            /* CONN_POWERED or CONN_HID — suppress BT LED */
            indicator_cache.bt_changed_at = 0;
            if (usb_ev->conn_state == ZMK_USB_CONN_HID) {
                indicator_cache.usb_connected_at = k_uptime_get();
            }
        }
        led_map_request_timer_check();
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (as_zmk_activity_state_changed(eh)) {
        led_map_idle = (zmk_activity_get_state() != ZMK_ACTIVITY_ACTIVE);
#if CONFIG_ZMK_LED_MAP_LOW_BAT_WARN_LEVEL > 0
        if (!led_map_idle && bat_warn_deferred) {
            bat_warn_deferred = false;
            k_work_schedule(&bat_warn_work, K_NO_WAIT); /* re-check, then show */
        }
#endif
        led_map_request_timer_check();
        return ZMK_EV_EVENT_BUBBLE;
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(led_map, led_map_event_listener);
ZMK_SUBSCRIPTION(led_map, zmk_position_state_changed);
#if LED_MAP_HAS_HOST_STATE
ZMK_SUBSCRIPTION(led_map, zmk_layer_state_changed);
#endif
ZMK_SUBSCRIPTION(led_map, zmk_activity_state_changed);

#if IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
ZMK_SUBSCRIPTION(led_map, zmk_hid_indicators_changed);
#endif

ZMK_SUBSCRIPTION(led_map, zmk_usb_conn_state_changed);
#if CONFIG_ZMK_LED_MAP_LOW_BAT_WARN_LEVEL > 0
ZMK_SUBSCRIPTION(led_map, zmk_battery_state_changed);
#endif

#if LED_MAP_HAS_HOST_STATE && IS_ENABLED(CONFIG_ZMK_BLE)
ZMK_SUBSCRIPTION(led_map, zmk_ble_active_profile_changed);
#endif

/* --- Settings persistence --- */

#if IS_ENABLED(CONFIG_SETTINGS)
static int led_map_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                                void *cb_arg) {
    const char *next;
    if (settings_name_steq(name, "state", &next) && !next) {
        if (len != sizeof(lm_state)) {
            return -EINVAL;
        }
        int rc = read_cb(cb_arg, &lm_state, sizeof(lm_state));
        return MIN(rc, 0);
    }
    return -ENOENT;
}

static int led_map_settings_commit(void) {
    led_map_request_timer_check();
    /* Apply the persisted idle timeout to the core activity subsystem. */
    zmk_activity_set_idle_timeout(
        CLAMP(lm_state.idle_timeout_ms, IDLE_TIMEOUT_MIN_MS, IDLE_TIMEOUT_MAX_MS));
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(led_map, "led_map", NULL, led_map_settings_set,
                               led_map_settings_commit, NULL);

static void led_map_save_work_handler(struct k_work *work) {
    settings_save_one("led_map/state", &lm_state, sizeof(lm_state));
}

static struct k_work_delayable led_map_save_work;
#endif

static int led_map_save_state(void) {
    /* Every setting change comes through here; it may need to be shown
     * (adjustment indicator, new effect), so end any dark pause. */
    led_map_request_timer_check();
#if IS_ENABLED(CONFIG_SETTINGS)
    int ret = k_work_reschedule(&led_map_save_work, K_MSEC(CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE));
    return MIN(ret, 0);
#else
    return 0;
#endif
}

int zmk_led_map_save_now(void) {
#if IS_ENABLED(CONFIG_SETTINGS)
    if (!k_work_delayable_is_pending(&led_map_save_work)) {
        return 0; /* nothing changed since the last save */
    }
    k_work_cancel_delayable(&led_map_save_work);
    return settings_save_one("led_map/state", &lm_state, sizeof(lm_state));
#else
    return 0;
#endif
}

/* --- Public API --- */

int zmk_led_map_on(void) {
    lm_state.per_key_on = true;
    pk_animation_step = 0;
    led_map_request_timer_check();
    return led_map_save_state();
}

int zmk_led_map_off(void) {
    lm_state.per_key_on = false;
    led_map_request_timer_check();
    return led_map_save_state();
}

int zmk_led_map_toggle(void) { return lm_state.per_key_on ? zmk_led_map_off() : zmk_led_map_on(); }

int zmk_led_map_indicators_on(void) {
    lm_state.indicators_on = true;
    led_map_request_timer_check();
    return led_map_save_state();
}

int zmk_led_map_indicators_off(void) {
    lm_state.indicators_on = false;
    led_map_request_timer_check();
    return led_map_save_state();
}

int zmk_led_map_indicators_toggle(void) {
    return lm_state.indicators_on ? zmk_led_map_indicators_off() : zmk_led_map_indicators_on();
}

int zmk_led_map_select_effect(int effect) {
    if (effect < 0 || effect >= PER_KEY_EFFECT_NUMBER) {
        return -EINVAL;
    }
    lm_state.current_effect = effect;
    pk_animation_step = 0;
    memset(key_states, 0, sizeof(key_states));
    return led_map_save_state();
}

int zmk_led_map_cycle_effect(int direction) {
    /* Group representatives: first effect of each group */
    static const uint8_t groups[] = {
        PER_KEY_EFFECT_SOLID,
        PER_KEY_EFFECT_BREATHE,
        PER_KEY_EFFECT_SPECTRUM,
        PER_KEY_EFFECT_SWIRL,
        PER_KEY_EFFECT_REACTIVE_FADE_FULL,
        PER_KEY_EFFECT_ROW_WAVE_COOL,
        PER_KEY_EFFECT_COL_WAVE_COOL,
        PER_KEY_EFFECT_STARRY,
    };
    int num_groups = ARRAY_SIZE(groups);

    /* Find which group current effect belongs to */
    int cur_group = 0;
    for (int i = num_groups - 1; i >= 0; i--) {
        if (lm_state.current_effect >= groups[i]) {
            cur_group = i;
            break;
        }
    }

    int next_group = (cur_group + num_groups + direction) % num_groups;
    return zmk_led_map_select_effect(groups[next_group]);
}

int zmk_led_map_cycle_sub_effect(int direction) {
    /* Effect groups for sub-effect cycling */
    static const uint8_t group_basic[] = {
        PER_KEY_EFFECT_SOLID,
        PER_KEY_EFFECT_BREATHE,
        PER_KEY_EFFECT_SPECTRUM,
        PER_KEY_EFFECT_SWIRL,
    };
    static const uint8_t group_fade[] = {
        PER_KEY_EFFECT_REACTIVE_FADE_FULL,
        PER_KEY_EFFECT_REACTIVE_FADE_COOL,
        PER_KEY_EFFECT_REACTIVE_FADE_WARM,
        PER_KEY_EFFECT_REACTIVE_FADE_SOLID,
    };
    static const uint8_t group_row_wave[] = {
        PER_KEY_EFFECT_ROW_WAVE_COOL, PER_KEY_EFFECT_ROW_WAVE_COOL_REV,
        PER_KEY_EFFECT_ROW_WAVE_WARM, PER_KEY_EFFECT_ROW_WAVE_WARM_REV,
        PER_KEY_EFFECT_ROW_WAVE_FULL, PER_KEY_EFFECT_ROW_WAVE_FULL_REV,
    };

    const uint8_t *group = NULL;
    int group_len = 0;

    uint8_t cur = lm_state.current_effect;

    for (int i = 0; i < (int)ARRAY_SIZE(group_basic); i++) {
        if (group_basic[i] == cur) {
            group = group_basic;
            group_len = ARRAY_SIZE(group_basic);
            break;
        }
    }
    if (!group) {
        for (int i = 0; i < (int)ARRAY_SIZE(group_fade); i++) {
            if (group_fade[i] == cur) {
                group = group_fade;
                group_len = ARRAY_SIZE(group_fade);
                break;
            }
        }
    }
    if (!group) {
        for (int i = 0; i < (int)ARRAY_SIZE(group_row_wave); i++) {
            if (group_row_wave[i] == cur) {
                group = group_row_wave;
                group_len = ARRAY_SIZE(group_row_wave);
                break;
            }
        }
    }
    static const uint8_t group_col_wave[] = {
        PER_KEY_EFFECT_COL_WAVE_COOL, PER_KEY_EFFECT_COL_WAVE_COOL_REV,
        PER_KEY_EFFECT_COL_WAVE_WARM, PER_KEY_EFFECT_COL_WAVE_WARM_REV,
        PER_KEY_EFFECT_COL_WAVE_FULL, PER_KEY_EFFECT_COL_WAVE_FULL_REV,
    };
    if (!group) {
        for (int i = 0; i < (int)ARRAY_SIZE(group_col_wave); i++) {
            if (group_col_wave[i] == cur) {
                group = group_col_wave;
                group_len = ARRAY_SIZE(group_col_wave);
                break;
            }
        }
    }
    if (!group) {
        if (cur == PER_KEY_EFFECT_STARRY) {
            return 0; /* single-member group, no sub-effects */
        }
        return -ENOTSUP;
    }

    /* Find current index within group */
    int idx = 0;
    for (int i = 0; i < group_len; i++) {
        if (group[i] == cur) {
            idx = i;
            break;
        }
    }

    idx = (idx + group_len + direction) % group_len;
    return zmk_led_map_select_effect(group[idx]);
}

static void led_map_show_adjust(uint8_t level) {
    indicator_cache.adjust_at = k_uptime_get();
    indicator_cache.adjust_level = level;
}

int zmk_led_map_change_hue(int direction) {
    int h = (int)lm_state.color.h + HUE_MAX + (direction * CONFIG_ZMK_RGB_UNDERGLOW_HUE_STEP);
    lm_state.color.h = h % HUE_MAX;
    led_map_show_adjust((uint8_t)(lm_state.color.h * 100 / HUE_MAX));
    return led_map_save_state();
}

int zmk_led_map_change_sat(int direction) {
    int s = (int)lm_state.color.s + (direction * CONFIG_ZMK_RGB_UNDERGLOW_SAT_STEP);
    lm_state.color.s = CLAMP(s, 0, SAT_MAX);
    led_map_show_adjust(lm_state.color.s);
    return led_map_save_state();
}

int zmk_led_map_change_brt(int direction) {
    /* Keep a few steps of floor so the LEDs never dim to nothing, but never
     * above the configured start brightness (BRD must not brighten). */
    int brt_min = MIN(CONFIG_ZMK_RGB_UNDERGLOW_BRT_STEP * 3, CONFIG_ZMK_LED_MAP_BRT_START);
    int b = (int)lm_state.color.b + (direction * CONFIG_ZMK_RGB_UNDERGLOW_BRT_STEP);
    lm_state.color.b = CLAMP(b, brt_min, BRT_MAX);
    led_map_show_adjust(lm_state.color.b);
    return led_map_save_state();
}

int zmk_led_map_change_spd(int direction) {
    if (lm_state.animation_speed == 1 && direction < 0) {
        return 0;
    }
    int spd = (int)lm_state.animation_speed + direction;
    lm_state.animation_speed = CLAMP(spd, 1, 5);
    led_map_show_adjust(lm_state.animation_speed * 20);
    return led_map_save_state();
}

int zmk_led_map_change_idle_timeout(int direction) {
    int32_t t = (int32_t)lm_state.idle_timeout_ms + (direction * IDLE_TIMEOUT_STEP_MS);
    t = CLAMP(t, IDLE_TIMEOUT_MIN_MS, IDLE_TIMEOUT_MAX_MS);
    lm_state.idle_timeout_ms = (uint32_t)t;
    zmk_activity_set_idle_timeout(lm_state.idle_timeout_ms);

    /* Map current level to 0-100 for the red->purple adjustment indicator. */
    uint8_t level =
        (uint8_t)((t - IDLE_TIMEOUT_MIN_MS) * 100 / (IDLE_TIMEOUT_MAX_MS - IDLE_TIMEOUT_MIN_MS));
    led_map_show_adjust(level);
    return led_map_save_state();
}

int zmk_led_map_show_battery(void) {
    indicator_cache.bat_requested_at = k_uptime_get();
    led_map_request_timer_check();
    return 0;
}

/* --- Initialization --- */

static int led_map_init(void) {
    led_strip_dev = DEVICE_DT_GET(LED_STRIP_NODE);
    if (!device_is_ready(led_strip_dev)) {
        LOG_ERR("LED strip device not ready");
        return -ENODEV;
    }

    lm_state = (struct led_map_state){
        .color =
            {
                .h = CONFIG_ZMK_LED_MAP_HUE_START,
                .s = CONFIG_ZMK_LED_MAP_SAT_START,
                .b = CONFIG_ZMK_LED_MAP_BRT_START,
            },
        .current_effect = CONFIG_ZMK_LED_MAP_EFF_START,
        .animation_speed = CONFIG_ZMK_LED_MAP_SPD_START,
        .per_key_on = IS_ENABLED(CONFIG_ZMK_LED_MAP_ON_START),
        .indicators_on = IS_ENABLED(CONFIG_ZMK_LED_MAP_INDICATORS_ON_START),
        .idle_timeout_ms = CONFIG_ZMK_IDLE_TIMEOUT,
    };

    pk_animation_step = 0;
    memset(pixels, 0, sizeof(pixels));
    memset(key_states, 0, sizeof(key_states));

    /* Initialize indicator cache. Host-side state (layer / BLE profile /
     * caps-lock) is only available on a non-split keyboard or the split central;
     * on a peripheral these stay at their defaults. */
#if LED_MAP_HAS_HOST_STATE
    indicator_cache.active_layer = zmk_keymap_highest_layer_active();

#if IS_ENABLED(CONFIG_ZMK_BLE)
    /* Note: this runs before settings_load() restores bonds, so these reads
     * see pre-restore state; the overlay avoids the problem by querying live
     * BLE state at render time. */
    indicator_cache.bt_profile_index = zmk_ble_active_profile_index();
    indicator_cache.bt_connected = zmk_ble_active_profile_is_connected();
    indicator_cache.bt_changed_at = k_uptime_get();
#endif

#if IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
    indicator_cache.hid_indicators = zmk_hid_indicators_get_current_profile();
#endif
#endif /* LED_MAP_HAS_HOST_STATE */

#if IS_ENABLED(CONFIG_SETTINGS)
    k_work_init_delayable(&led_map_save_work, led_map_save_work_handler);
#endif

#if CONFIG_ZMK_LED_MAP_LOW_BAT_WARN_LEVEL > 0
    k_work_init_delayable(&bat_warn_work, bat_warn_work_handler);
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(zmk_ext_power_generic)
    for (size_t i = 0; i < ARRAY_SIZE(led_rail_gpios); i++) {
        if (!gpio_is_ready_dt(&led_rail_gpios[i])) {
            LOG_ERR("LED rail GPIO not ready");
            return -ENODEV;
        }
    }
#endif

    /* Enable ext_power and start timer with defaults;
     * settings commit handler will re-check after saved state loads */
    led_map_set_ext_power(true);
    led_map_start_timer();

    /* Apply the default idle timeout; when CONFIG_SETTINGS is enabled the
     * commit handler overrides this with the persisted value after load. */
    zmk_activity_set_idle_timeout(lm_state.idle_timeout_ms);

    LOG_INF("LED map initialized: %d underglow, %d per-key, %d total LEDs", UNDERGLOW_COUNT,
            PER_KEY_COUNT, TOTAL_LEDS);

    return 0;
}

SYS_INIT(led_map_init, APPLICATION, 99);
