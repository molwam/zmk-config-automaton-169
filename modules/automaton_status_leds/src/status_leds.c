/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * Status LEDs for Automaton 169:
 * - Boot battery bar (1/2/3 LEDs by charge)
 * - Critical battery blink on LED1 (interval scales with charge)
 * - BT profile feedback (flash if connected, slow blink if open)
 */

#include <zephyr/device.h>
#include <zephyr/drivers/led.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <zmk/battery.h>
#include <zmk/ble.h>
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/ble_active_profile_changed.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT) && !IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/events/split_peripheral_status_changed.h>
#include <zmk/split/bluetooth/peripheral.h>
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define STATUS_LEDS_NODE DT_NODELABEL(status_leds)

BUILD_ASSERT(DT_NODE_EXISTS(STATUS_LEDS_NODE),
             "status_leds pwm-leds node is required for AUTOMATON_STATUS_LEDS");
BUILD_ASSERT(DT_CHILD_NUM(STATUS_LEDS_NODE) >= 3,
             "status_leds must define at least 3 LEDs");

static const struct device *led_dev = DEVICE_DT_GET(STATUS_LEDS_NODE);

enum anim_kind {
    ANIM_NONE = 0,
    ANIM_BATTERY_BAR,
    ANIM_BT_CONNECTED,
    ANIM_BT_OPEN,
};

struct anim_cmd {
    enum anim_kind kind;
};

K_MSGQ_DEFINE(anim_msgq, sizeof(struct anim_cmd), 8, 4);

static bool initialized;
static bool asleep;
static bool critical_active;
static uint8_t last_battery = 100;
static uint8_t led_brightness[3];

static void leds_all_off(void) {
    for (uint8_t i = 0; i < 3; i++) {
        led_off(led_dev, i);
        led_brightness[i] = 0;
    }
}

static void set_led_brightness(uint8_t index, uint8_t brightness) {
    if (brightness == 0) {
        led_off(led_dev, index);
    } else {
        led_set_brightness(led_dev, index, brightness);
    }
    led_brightness[index] = brightness;
}

static void fade_led(uint8_t index, uint8_t from, uint8_t to, uint32_t duration_ms) {
    if (duration_ms == 0 || from == to) {
        set_led_brightness(index, to);
        return;
    }

    const uint8_t steps = 12;
    const uint32_t step_ms = duration_ms / steps;

    for (uint8_t s = 1; s <= steps; s++) {
        if (asleep) {
            leds_all_off();
            return;
        }
        int16_t value = from + ((int16_t)(to - from) * s) / steps;
        set_led_brightness(index, (uint8_t)value);
        k_sleep(K_MSEC(step_ms > 0 ? step_ms : 1));
    }
}

static uint8_t battery_bar_count(uint8_t level) {
    if (level >= CONFIG_AUTOMATON_STATUS_LEDS_BAR_HIGH) {
        return 3;
    }
    if (level >= CONFIG_AUTOMATON_STATUS_LEDS_BAR_MID) {
        return 2;
    }
    return 1;
}

static uint32_t critical_interval_ms(uint8_t level) {
    const uint8_t max_lvl = CONFIG_AUTOMATON_STATUS_LEDS_CRITICAL;
    const uint8_t min_lvl = CONFIG_AUTOMATON_STATUS_LEDS_CRITICAL_MIN;
    const uint32_t max_ms = CONFIG_AUTOMATON_STATUS_LEDS_CRITICAL_INTERVAL_MAX_MS;
    const uint32_t min_ms = CONFIG_AUTOMATON_STATUS_LEDS_CRITICAL_INTERVAL_MIN_MS;

    if (level <= min_lvl) {
        return min_ms;
    }
    if (level >= max_lvl) {
        return max_ms;
    }

    /* Lower charge -> shorter interval (blinks more often). */
    return min_ms + (max_ms - min_ms) * (level - min_lvl) / (max_lvl - min_lvl);
}

static void play_battery_bar(uint8_t level) {
    const uint8_t count = battery_bar_count(level);
    const uint8_t peak = CONFIG_AUTOMATON_STATUS_LEDS_BRIGHTNESS;
    const uint32_t fade = CONFIG_AUTOMATON_STATUS_LEDS_FADE_MS;

    LOG_INF("Battery bar: %d%% -> %d LED(s)", level, count);

    leds_all_off();
    for (uint8_t i = 0; i < count; i++) {
        if (asleep) {
            return;
        }
        fade_led(i, 0, peak, fade);
        k_sleep(K_MSEC(CONFIG_AUTOMATON_STATUS_LEDS_STEP_HOLD_MS));
    }

    k_sleep(K_MSEC(CONFIG_AUTOMATON_STATUS_LEDS_STEP_HOLD_MS));
    for (int8_t i = count - 1; i >= 0; i--) {
        if (asleep) {
            return;
        }
        fade_led((uint8_t)i, peak, 0, fade);
    }
}

static void play_bt_connected(void) {
    const uint8_t peak = CONFIG_AUTOMATON_STATUS_LEDS_BRIGHTNESS;
    const uint32_t fade = CONFIG_AUTOMATON_STATUS_LEDS_FADE_MS / 2;
    const uint32_t hold = CONFIG_AUTOMATON_STATUS_LEDS_BT_FLASH_MS;

    LOG_INF("BT profile connected flash");
    leds_all_off();
    fade_led(0, 0, peak, fade);
    fade_led(1, 0, peak, fade);
    fade_led(2, 0, peak, fade);
    k_sleep(K_MSEC(hold));
    fade_led(0, peak, 0, fade);
    fade_led(1, peak, 0, fade);
    fade_led(2, peak, 0, fade);
}

static void play_bt_open(void) {
    const uint8_t peak = CONFIG_AUTOMATON_STATUS_LEDS_BRIGHTNESS;
    const uint32_t fade = CONFIG_AUTOMATON_STATUS_LEDS_FADE_MS;
    const uint32_t on_ms = CONFIG_AUTOMATON_STATUS_LEDS_BT_OPEN_ON_MS;
    const uint32_t off_ms = CONFIG_AUTOMATON_STATUS_LEDS_BT_OPEN_OFF_MS;
    const uint32_t total_ms = CONFIG_AUTOMATON_STATUS_LEDS_BT_OPEN_DURATION_MS;
    uint32_t elapsed = 0;

    LOG_INF("BT profile open/slow blink");
    leds_all_off();

    while (elapsed < total_ms && !asleep) {
        /* Stop early if the active profile becomes connected. */
#if IS_ENABLED(CONFIG_ZMK_BLE)
        if ((!IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)) &&
            zmk_ble_active_profile_is_connected()) {
            play_bt_connected();
            return;
        }
#endif
        fade_led(0, 0, peak, fade);
        k_sleep(K_MSEC(on_ms));
        fade_led(0, peak, 0, fade);
        k_sleep(K_MSEC(off_ms));
        elapsed += fade * 2 + on_ms + off_ms;
    }
}

static void queue_anim(enum anim_kind kind) {
    struct anim_cmd cmd = {.kind = kind};
    while (k_msgq_put(&anim_msgq, &cmd, K_NO_WAIT) != 0) {
        struct anim_cmd drop;
        k_msgq_get(&anim_msgq, &drop, K_NO_WAIT);
    }
}

static void update_critical_flag(uint8_t level) {
    critical_active = level > 0 && level <= CONFIG_AUTOMATON_STATUS_LEDS_CRITICAL;
    last_battery = level;
}

static void indicate_profile(void) {
#if IS_ENABLED(CONFIG_ZMK_BLE)
#if !IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    if (zmk_ble_active_profile_is_connected()) {
        queue_anim(ANIM_BT_CONNECTED);
    } else {
        /* Open (advertising) or disconnected/empty slot. */
        queue_anim(ANIM_BT_OPEN);
    }
#elif IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)
    if (zmk_split_bt_peripheral_is_connected()) {
        queue_anim(ANIM_BT_CONNECTED);
    } else {
        queue_anim(ANIM_BT_OPEN);
    }
#endif
#endif
}

static int battery_listener_cb(const zmk_event_t *eh) {
    const struct zmk_battery_state_changed *ev = as_zmk_battery_state_changed(eh);
    if (ev == NULL) {
        return 0;
    }

    update_critical_flag(ev->state_of_charge);
    return 0;
}

ZMK_LISTENER(automaton_status_battery, battery_listener_cb);
ZMK_SUBSCRIPTION(automaton_status_battery, zmk_battery_state_changed);

static int profile_listener_cb(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    if (initialized && !asleep) {
        indicate_profile();
    }
    return 0;
}

ZMK_LISTENER(automaton_status_profile, profile_listener_cb);
#if IS_ENABLED(CONFIG_ZMK_BLE)
#if !IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
ZMK_SUBSCRIPTION(automaton_status_profile, zmk_ble_active_profile_changed);
#elif IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)
ZMK_SUBSCRIPTION(automaton_status_profile, zmk_split_peripheral_status_changed);
#endif
#endif

static int activity_listener_cb(const zmk_event_t *eh) {
    const struct zmk_activity_state_changed *ev = as_zmk_activity_state_changed(eh);
    if (ev == NULL) {
        return 0;
    }

    if (ev->state == ZMK_ACTIVITY_SLEEP) {
        asleep = true;
        leds_all_off();
    } else if (ev->state == ZMK_ACTIVITY_ACTIVE) {
        asleep = false;
    }
    return 0;
}

ZMK_LISTENER(automaton_status_activity, activity_listener_cb);
ZMK_SUBSCRIPTION(automaton_status_activity, zmk_activity_state_changed);

static void run_critical_blink_once(void) {
    if (!critical_active || asleep) {
        return;
    }

    const uint8_t peak = CONFIG_AUTOMATON_STATUS_LEDS_BRIGHTNESS;
    const uint32_t fade = CONFIG_AUTOMATON_STATUS_LEDS_FADE_MS;
    const uint32_t on_ms = CONFIG_AUTOMATON_STATUS_LEDS_CRITICAL_ON_MS;
    const uint32_t interval = critical_interval_ms(last_battery);
    const uint32_t off_ms = interval > on_ms + fade * 2 ? interval - on_ms - fade * 2 : 100;

    fade_led(0, 0, peak, fade);
    k_sleep(K_MSEC(on_ms));
    fade_led(0, peak, 0, fade);
    k_sleep(K_MSEC(off_ms));
}

static void anim_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);

    while (true) {
        struct anim_cmd cmd;
        int ret = k_msgq_get(&anim_msgq, &cmd, critical_active ? K_NO_WAIT : K_FOREVER);

        if (ret == 0) {
            switch (cmd.kind) {
            case ANIM_BATTERY_BAR:
                play_battery_bar(last_battery);
                break;
            case ANIM_BT_CONNECTED:
                play_bt_connected();
                break;
            case ANIM_BT_OPEN:
                play_bt_open();
                break;
            default:
                break;
            }
            continue;
        }

        /* No queued animation: keep critical blink going when needed. */
        if (critical_active && !asleep) {
            run_critical_blink_once();
        } else {
            k_sleep(K_MSEC(100));
        }
    }
}

static void init_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);

    if (!device_is_ready(led_dev)) {
        LOG_ERR("Status LED device not ready");
        return;
    }

    leds_all_off();

    /* Wait briefly for first battery sample. */
    uint8_t level = 0;
    for (int i = 0; i < 20; i++) {
        level = zmk_battery_state_of_charge();
        if (level > 0) {
            break;
        }
        k_sleep(K_MSEC(100));
    }
    if (level == 0) {
        level = 100; /* Fallback so boot animation still runs. */
    }

    update_critical_flag(level);
    queue_anim(ANIM_BATTERY_BAR);

    /* Let the bar finish before connectivity cue. */
    k_sleep(K_MSEC(2500));
    if (!asleep) {
        indicate_profile();
    }

    initialized = true;
    LOG_INF("Automaton status LEDs initialized (battery=%d%%)", level);
}

K_THREAD_DEFINE(automaton_status_anim_tid, 1280, anim_thread, NULL, NULL, NULL,
                K_LOWEST_APPLICATION_THREAD_PRIO, 0, 100);
K_THREAD_DEFINE(automaton_status_init_tid, 1024, init_thread, NULL, NULL, NULL,
                K_LOWEST_APPLICATION_THREAD_PRIO, 0, 200);
