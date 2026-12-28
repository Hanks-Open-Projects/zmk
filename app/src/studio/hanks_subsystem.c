/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

/* The Studio requests this fork adds (proto/zmk/hanks.proto): reading and
 * setting the per-key lighting and the Bluetooth device name. Reading needs
 * no unlock, so a client can tell what the keyboard offers; setting does. */

#include <string.h>

#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(zmk_studio, CONFIG_ZMK_STUDIO_LOG_LEVEL);

#include <pb_encode.h>
#include <zmk/studio/rpc.h>

#if IS_ENABLED(CONFIG_ZMK_LED_MAP)
#include <zmk/led_map.h>
#endif

#define HANKS_DEVICE_NAME (IS_ENABLED(CONFIG_ZMK_BLE) && IS_ENABLED(CONFIG_BT_DEVICE_NAME_DYNAMIC))

#if HANKS_DEVICE_NAME
#include <zephyr/bluetooth/bluetooth.h>
#include <zmk/ble.h>
#endif

ZMK_RPC_SUBSYSTEM(hanks)

#define HANKS_RESPONSE(type, ...) ZMK_RPC_RESPONSE(hanks, type, __VA_ARGS__)

#if IS_ENABLED(CONFIG_ZMK_LED_MAP)

static zmk_hanks_Lighting lighting_now(void) {
    struct zmk_led_map_settings s;
    zmk_led_map_get_settings(&s);

    return (zmk_hanks_Lighting){
        .on = s.on,
        .indicators_on = s.indicators_on,
        .effect = s.effect,
        .hue = s.hue,
        .saturation = s.saturation,
        .brightness = s.brightness,
        .speed = s.speed,
        .idle_timeout_ms = s.idle_timeout_ms,
    };
}

zmk_studio_Response get_lighting(const zmk_studio_Request *req) {
    LOG_DBG("");
    struct zmk_led_map_limits l;
    zmk_led_map_get_limits(&l);

    zmk_hanks_LightingInfo resp = {
        .has_state = true,
        .state = lighting_now(),
        .has_limits = true,
        .limits =
            {
                .effect_count = l.effect_count,
                .brightness_min = l.brightness_min,
                .speed_max = l.speed_max,
                .idle_timeout_min_ms = l.idle_timeout_min_ms,
                .idle_timeout_max_ms = l.idle_timeout_max_ms,
                .idle_timeout_step_ms = l.idle_timeout_step_ms,
                .save_delay_ms = CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE,
            },
    };

    return HANKS_RESPONSE(get_lighting, resp);
}

zmk_studio_Response set_lighting(const zmk_studio_Request *req) {
    LOG_DBG("");
    const zmk_hanks_Lighting *in = &req->subsystem.hanks.request_type.set_lighting;

    struct zmk_led_map_settings s = {
        .on = in->on,
        .indicators_on = in->indicators_on,
        /* too big for the field: out of range, so the effect stays */
        .effect = MIN(in->effect, UINT8_MAX),
        .hue = in->hue % 360,
        .saturation = MIN(in->saturation, UINT8_MAX),
        .brightness = MIN(in->brightness, UINT8_MAX),
        .speed = MIN(in->speed, UINT8_MAX),
        .idle_timeout_ms = in->idle_timeout_ms,
    };

    int err = zmk_led_map_set_settings(&s);
    if (err < 0) {
        LOG_WRN("Failed to schedule saving the lighting (err %d)", err);
    }

    return HANKS_RESPONSE(set_lighting, lighting_now());
}

ZMK_RPC_SUBSYSTEM_HANDLER(hanks, get_lighting, ZMK_STUDIO_RPC_HANDLER_UNSECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(hanks, set_lighting, ZMK_STUDIO_RPC_HANDLER_SECURED);

#endif /* IS_ENABLED(CONFIG_ZMK_LED_MAP) */

#if HANKS_DEVICE_NAME

/* The longest name a request carries (hanks.options) and the stack takes. */
#define NAME_MAX_LEN MIN(CONFIG_BT_DEVICE_NAME_MAX, 63)

static bool encode_string(pb_ostream_t *stream, const pb_field_t *field, const char *str) {
    if (!pb_encode_tag_for_field(stream, field)) {
        return false;
    }

    return pb_encode_string(stream, (const uint8_t *)str, strlen(str));
}

static bool encode_current_name(pb_ostream_t *stream, const pb_field_t *field, void *const *arg) {
    return encode_string(stream, field, bt_get_name());
}

static bool encode_default_name(pb_ostream_t *stream, const pb_field_t *field, void *const *arg) {
    return encode_string(stream, field, CONFIG_BT_DEVICE_NAME);
}

zmk_studio_Response get_device_name(const zmk_studio_Request *req) {
    LOG_DBG("");
    zmk_hanks_DeviceName resp = zmk_hanks_DeviceName_init_zero;

    resp.name.funcs.encode = encode_current_name;
    resp.max_length = NAME_MAX_LEN;
    resp.default_name.funcs.encode = encode_default_name;

    return HANKS_RESPONSE(get_device_name, resp);
}

zmk_studio_Response set_device_name(const zmk_studio_Request *req) {
    const char *name = req->subsystem.hanks.request_type.set_device_name;
    size_t len = strlen(name);
    LOG_DBG("%s", name);

    if (len == 0) {
        name = CONFIG_BT_DEVICE_NAME;
    } else if (len > NAME_MAX_LEN) {
        return HANKS_RESPONSE(
            set_device_name, zmk_hanks_SetDeviceNameResponse_SET_DEVICE_NAME_RESP_ERR_INVALID_NAME);
    }

    for (size_t i = 0; i < len; i++) {
        uint8_t c = name[i];
        if (c < 0x20 || c == 0x7f) {
            return HANKS_RESPONSE(
                set_device_name,
                zmk_hanks_SetDeviceNameResponse_SET_DEVICE_NAME_RESP_ERR_INVALID_NAME);
        }
    }

    /* Kept over a restart by the Bluetooth stack's own settings (bt/name). */
    int err = zmk_ble_set_device_name((char *)name);
    if (err < 0) {
        LOG_WRN("Failed to set the device name (err %d)", err);
        return HANKS_RESPONSE(set_device_name,
                              zmk_hanks_SetDeviceNameResponse_SET_DEVICE_NAME_RESP_ERR_GENERIC);
    }

    return HANKS_RESPONSE(set_device_name, zmk_hanks_SetDeviceNameResponse_SET_DEVICE_NAME_RESP_OK);
}

ZMK_RPC_SUBSYSTEM_HANDLER(hanks, get_device_name, ZMK_STUDIO_RPC_HANDLER_UNSECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(hanks, set_device_name, ZMK_STUDIO_RPC_HANDLER_SECURED);

#endif /* HANKS_DEVICE_NAME */
