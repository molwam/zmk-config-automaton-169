/*
 * Copyright (c) 2026 The ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * Status LEDs for the Automaton 169:
 * - Boot battery bar (1/2/3 LEDs by charge)
 * - Critical battery blink on LED1, interval scales with charge
 * - BT profile feedback: active profile maps to LED 1/2/3;
 *   quick double pulse when connected, slow blink when open
 */

#include <zephyr/device.h>
#include <zephyr/drivers/led.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include <nrfx_power.h>

#include <zmk/battery.h>
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/events/battery_state_changed.h>

#define IS_CENTRAL (!IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))

#if IS_ENABLED(CONFIG_ZMK_BLE) && IS_CENTRAL
#include <zmk/ble.h>
#include <zmk/events/ble_active_profile_changed.h>
#define HAS_PROFILE_STATUS 1
#elif IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)
#include <zmk/events/split_peripheral_status_changed.h>
#include <zmk/split/bluetooth/peripheral.h>
#define HAS_PERIPHERAL_STATUS 1
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define STATUS_LEDS_NODE DT_NODELABEL(status_leds)

BUILD_ASSERT(DT_NODE_EXISTS(STATUS_LEDS_NODE),
             "A status_leds pwm-leds node is required for AUTOMATON_STATUS_LEDS");
BUILD_ASSERT(DT_CHILD_NUM(STATUS_LEDS_NODE) >= 3, "status_leds must define at least 3 LEDs");

#define LED_COUNT 3
#define PEAK CONFIG_AUTOMATON_STATUS_LEDS_BRIGHTNESS
#define FADE_MS CONFIG_AUTOMATON_STATUS_LEDS_FADE_MS
#define FADE_STEPS 12

static const struct device *led_dev = DEVICE_DT_GET(STATUS_LEDS_NODE);

enum anim_kind {
    ANIM_BATTERY_BAR,
    ANIM_CONNECTED,
    ANIM_OPEN,
    ANIM_CHARGING,
};

K_MSGQ_DEFINE(anim_msgq, sizeof(enum anim_kind), 8, 4);

static bool initialized;
static bool asleep;
static bool critical_active;
static bool charging;
static uint8_t battery_level;
static uint8_t brightness[LED_COUNT];

static bool vbus_present(void);

/* Hardware order is reversed vs. logical LED1..LED3 (physical 0 <-> 2). */
static uint8_t physical_led(uint8_t logical) {
    return (uint8_t)((LED_COUNT - 1) - logical);
}

static void set_led(uint8_t index, uint8_t value) {
    const uint8_t hw = physical_led(index);

    if (value == 0) {
        led_off(led_dev, hw);
    } else {
        led_set_brightness(led_dev, hw, value);
    }
    brightness[index] = value;
}

static void all_off(void) {
    for (uint8_t i = 0; i < LED_COUNT; i++) {
        set_led(i, 0);
    }
}

/* Ramp a single LED from its current brightness to the target. */
static void fade_led_ms(uint8_t index, uint8_t target, uint32_t fade_ms) {
    const uint8_t from = brightness[index];
    const uint8_t steps = fade_ms >= 1000 ? 24 : FADE_STEPS;
    const uint32_t step_ms = MAX(fade_ms / steps, 1);

    if (from == target) {
        return;
    }

    for (uint8_t step = 1; step <= steps; step++) {
        if (asleep) {
            all_off();
            return;
        }
        set_led(index, from + ((int16_t)(target - from) * step) / steps);
        k_sleep(K_MSEC(step_ms));
    }
}

static void fade_led(uint8_t index, uint8_t target) {
    fade_led_ms(index, target, FADE_MS);
}

static void fade_all(uint8_t target) {
    uint8_t from[LED_COUNT];
    bool any = false;
    const uint32_t step_ms = MAX(FADE_MS / FADE_STEPS, 1);

    for (uint8_t i = 0; i < LED_COUNT; i++) {
        from[i] = brightness[i];
        if (from[i] != target) {
            any = true;
        }
    }
    if (!any) {
        return;
    }

    for (uint8_t step = 1; step <= FADE_STEPS; step++) {
        if (asleep) {
            all_off();
            return;
        }
        for (uint8_t i = 0; i < LED_COUNT; i++) {
            set_led(i, from[i] + ((int16_t)(target - from[i]) * step) / FADE_STEPS);
        }
        k_sleep(K_MSEC(step_ms));
    }
}

static uint8_t bar_count(uint8_t level) {
    if (level >= CONFIG_AUTOMATON_STATUS_LEDS_BAR_HIGH) {
        return 3;
    }
    if (level >= CONFIG_AUTOMATON_STATUS_LEDS_BAR_MID) {
        return 2;
    }
    return 1;
}

/* Lower charge blinks more often, linear between the two configured bounds. */
static uint32_t critical_interval_ms(uint8_t level) {
    const uint8_t high = CONFIG_AUTOMATON_STATUS_LEDS_CRITICAL;
    const uint8_t low = CONFIG_AUTOMATON_STATUS_LEDS_CRITICAL_MIN;
    const uint32_t slow = CONFIG_AUTOMATON_STATUS_LEDS_CRITICAL_INTERVAL_MAX_MS;
    const uint32_t fast = CONFIG_AUTOMATON_STATUS_LEDS_CRITICAL_INTERVAL_MIN_MS;

    if (level <= low || high <= low) {
        return fast;
    }
    if (level >= high) {
        return slow;
    }
    return fast + (slow - fast) * (level - low) / (high - low);
}

static void play_battery_bar(void) {
    const uint8_t count = bar_count(battery_level);
    const uint32_t bar_fade = CONFIG_AUTOMATON_STATUS_LEDS_BAR_FADE_MS;

    LOG_INF("Status LEDs: battery %d%% -> %d LED(s)", battery_level, count);

    all_off();
    for (uint8_t i = 0; i < count && !asleep && !vbus_present(); i++) {
        fade_led_ms(i, PEAK, bar_fade);
        k_sleep(K_MSEC(CONFIG_AUTOMATON_STATUS_LEDS_BAR_FILL_HOLD_MS));
    }

    if (vbus_present()) {
        all_off();
        return;
    }

    k_sleep(K_MSEC(CONFIG_AUTOMATON_STATUS_LEDS_STEP_HOLD_MS));
    for (int8_t i = count - 1; i >= 0 && !asleep; i--) {
        fade_led_ms((uint8_t)i, 0, bar_fade);
    }
    all_off();
}

/* Profile 0/1/2 -> LED 0/1/2. Peripheral half has no profiles, so LED 0. */
static uint8_t endpoint_led_index(void) {
#if IS_ENABLED(HAS_PROFILE_STATUS)
    int index = zmk_ble_active_profile_index();
    if (index < 0) {
        return 0;
    }
    if (index >= LED_COUNT) {
        return LED_COUNT - 1;
    }
    return (uint8_t)index;
#else
    return 0;
#endif
}

static bool endpoint_connected(void) {
#if IS_ENABLED(HAS_PROFILE_STATUS)
    return zmk_ble_active_profile_is_connected();
#elif IS_ENABLED(HAS_PERIPHERAL_STATUS)
    return zmk_split_bt_peripheral_is_connected();
#else
    return false;
#endif
}

static void play_connected(void) {
    const uint8_t led = endpoint_led_index();
    const uint32_t pulse_fade_ms = CONFIG_AUTOMATON_STATUS_LEDS_BT_PULSE_FADE_MS;

    if (vbus_present()) {
        return;
    }

    LOG_INF("Status LEDs: profile LED %d connected", led + 1);
    all_off();
    for (uint8_t pulse = 0; pulse < 2 && !asleep && !vbus_present(); pulse++) {
        fade_led_ms(led, PEAK, pulse_fade_ms);
        k_sleep(K_MSEC(CONFIG_AUTOMATON_STATUS_LEDS_BT_FLASH_MS));
        fade_led_ms(led, 0, pulse_fade_ms);

        if (pulse == 0 && !asleep && !vbus_present()) {
            k_sleep(K_MSEC(CONFIG_AUTOMATON_STATUS_LEDS_BT_PULSE_GAP_MS));
        }
    }
    all_off();
}

static void play_open(void) {
    const uint32_t cycle_ms = FADE_MS * 2 + CONFIG_AUTOMATON_STATUS_LEDS_BT_OPEN_ON_MS +
                              CONFIG_AUTOMATON_STATUS_LEDS_BT_OPEN_OFF_MS;
    uint32_t elapsed = 0;

    LOG_INF("Status LEDs: profile LED %d open", endpoint_led_index() + 1);
    all_off();

    while (elapsed < CONFIG_AUTOMATON_STATUS_LEDS_BT_OPEN_DURATION_MS && !asleep &&
           !vbus_present()) {
        const uint8_t led = endpoint_led_index();

        if (endpoint_connected()) {
            play_connected();
            return;
        }
        fade_led(led, PEAK);
        k_sleep(K_MSEC(CONFIG_AUTOMATON_STATUS_LEDS_BT_OPEN_ON_MS));
        fade_led(led, 0);
        k_sleep(K_MSEC(CONFIG_AUTOMATON_STATUS_LEDS_BT_OPEN_OFF_MS));
        elapsed += cycle_ms;
    }
    all_off();
}

static bool vbus_present(void) {
    return nrfx_power_usbstatus_get() != NRFX_POWER_USB_STATE_DISCONNECTED;
}

static void set_charging_base(uint8_t breathing_led) {
    for (uint8_t i = 0; i < LED_COUNT; i++) {
        set_led(i, i < breathing_led ? PEAK : 0);
    }
}

static void play_charging(void) {
    LOG_INF("Status LEDs: charging mode");

    while (vbus_present() && !asleep) {
        charging = true;

        if (battery_level >= 100) {
            fade_all(PEAK);
            k_sleep(K_MSEC(CONFIG_AUTOMATON_STATUS_LEDS_CHARGING_POLL_MS));
            continue;
        }

        const uint8_t breathing_led =
            battery_level < CONFIG_AUTOMATON_STATUS_LEDS_BAR_MID
                ? 0
                : (battery_level < CONFIG_AUTOMATON_STATUS_LEDS_BAR_HIGH ? 1 : 2);
        const uint32_t breath_ms = CONFIG_AUTOMATON_STATUS_LEDS_CHARGING_FADE_MS;

        set_charging_base(breathing_led);
        fade_led_ms(breathing_led, PEAK, breath_ms);
        if (!vbus_present() || asleep) {
            break;
        }
        k_sleep(K_MSEC(CONFIG_AUTOMATON_STATUS_LEDS_CHARGING_ON_MS));
        fade_led_ms(breathing_led, 0, breath_ms);
        if (!vbus_present() || asleep) {
            break;
        }
        k_sleep(K_MSEC(CONFIG_AUTOMATON_STATUS_LEDS_CHARGING_OFF_MS));
    }

    charging = false;
    if (!asleep) {
        fade_all(0);
    } else {
        all_off();
    }
    LOG_INF("Status LEDs: charging mode ended");
}

static void blink_critical_once(void) {
    const uint32_t interval = critical_interval_ms(battery_level);
    const uint32_t on_ms = CONFIG_AUTOMATON_STATUS_LEDS_CRITICAL_ON_MS;
    const uint32_t busy_ms = on_ms + FADE_MS * 2;
    uint32_t remaining = interval > busy_ms ? interval - busy_ms : 100;

    fade_led(0, PEAK);
    k_sleep(K_MSEC(on_ms));
    fade_led(0, 0);

    while (remaining > 0 && !vbus_present()) {
        const uint32_t slice = MIN(remaining, 250);
        k_sleep(K_MSEC(slice));
        remaining -= slice;
    }
}

static void queue_anim(enum anim_kind kind) {
    if (k_msgq_put(&anim_msgq, &kind, K_NO_WAIT) != 0) {
        LOG_WRN("Status LED animation queue full, dropping");
    }
}

static void indicate_endpoint(void) {
    if (!charging) {
        queue_anim(endpoint_connected() ? ANIM_CONNECTED : ANIM_OPEN);
    }
}

static int battery_listener_cb(const zmk_event_t *eh) {
    const struct zmk_battery_state_changed *ev = as_zmk_battery_state_changed(eh);
    if (ev == NULL) {
        return 0;
    }

    battery_level = ev->state_of_charge;
    critical_active = battery_level > 0 &&
                      battery_level <= CONFIG_AUTOMATON_STATUS_LEDS_CRITICAL;
    return 0;
}

ZMK_LISTENER(automaton_status_battery, battery_listener_cb);
ZMK_SUBSCRIPTION(automaton_status_battery, zmk_battery_state_changed);

static int activity_listener_cb(const zmk_event_t *eh) {
    const struct zmk_activity_state_changed *ev = as_zmk_activity_state_changed(eh);
    if (ev == NULL) {
        return 0;
    }

    if (ev->state == ZMK_ACTIVITY_SLEEP) {
        asleep = true;
        all_off();
    } else if (ev->state == ZMK_ACTIVITY_ACTIVE) {
        asleep = false;
    }
    return 0;
}

ZMK_LISTENER(automaton_status_activity, activity_listener_cb);
ZMK_SUBSCRIPTION(automaton_status_activity, zmk_activity_state_changed);

#if IS_ENABLED(HAS_PROFILE_STATUS) || IS_ENABLED(HAS_PERIPHERAL_STATUS)
static int endpoint_listener_cb(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    if (initialized && !asleep && !charging) {
        indicate_endpoint();
    }
    return 0;
}

ZMK_LISTENER(automaton_status_endpoint, endpoint_listener_cb);
#if IS_ENABLED(HAS_PROFILE_STATUS)
ZMK_SUBSCRIPTION(automaton_status_endpoint, zmk_ble_active_profile_changed);
#else
ZMK_SUBSCRIPTION(automaton_status_endpoint, zmk_split_peripheral_status_changed);
#endif
#endif

static void anim_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);

    while (true) {
        enum anim_kind kind;

        const bool now_charging = vbus_present();
        if (now_charging && !charging) {
            charging = true;
            queue_anim(ANIM_CHARGING);
        } else if (!now_charging && charging) {
            charging = false;
            if (!asleep) {
                fade_all(0);
            } else {
                all_off();
            }
        }

        /*
         * Wake periodically to detect VBUS on the peripheral half, where ZMK's
         * USB stack and usb_conn_state_changed event are not enabled.
         */
        if (k_msgq_get(&anim_msgq, &kind, K_MSEC(250)) == 0) {
            if (charging && kind != ANIM_CHARGING) {
                continue;
            }

            switch (kind) {
            case ANIM_BATTERY_BAR:
                play_battery_bar();
                break;
            case ANIM_CONNECTED:
                play_connected();
                break;
            case ANIM_OPEN:
                play_open();
                break;
            case ANIM_CHARGING:
                play_charging();
                break;
            }
            continue;
        }

        if (critical_active && !asleep && !charging) {
            blink_critical_once();
        }
    }
}

static void init_thread(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);

    if (!device_is_ready(led_dev)) {
        LOG_ERR("Status LED device is not ready");
        return;
    }

    all_off();

    uint8_t level = 0;
    for (int i = 0; i < 20 && level == 0; i++) {
        level = zmk_battery_state_of_charge();
        if (level == 0) {
            k_sleep(K_MSEC(100));
        }
    }
    if (level > 0) {
        battery_level = level;
        critical_active = level <= CONFIG_AUTOMATON_STATUS_LEDS_CRITICAL;
    }

    charging = vbus_present();
    if (charging) {
        queue_anim(ANIM_CHARGING);
    } else {
        queue_anim(ANIM_BATTERY_BAR);
        k_sleep(K_MSEC(2500));

        if (!asleep && !charging) {
            indicate_endpoint();
        }
    }

    initialized = true;
    LOG_INF("Automaton status LEDs ready (battery %d%%)", battery_level);
}

/*
 * Drive every LED off in the same init level as the PWM-LED driver, right after
 * it comes up. Waiting for APPLICATION level or the delayed init thread leaves
 * the pads lit through the rest of ZMK's boot, which shows as a startup flash.
 */
static int status_leds_early_off(void) {
    if (device_is_ready(led_dev)) {
        for (uint8_t i = 0; i < LED_COUNT; i++) {
            led_off(led_dev, i);
        }
    }
    return 0;
}

SYS_INIT(status_leds_early_off, POST_KERNEL, UTIL_INC(CONFIG_LED_INIT_PRIORITY));

K_THREAD_DEFINE(automaton_status_anim_tid, 1280, anim_thread, NULL, NULL, NULL,
                K_LOWEST_APPLICATION_THREAD_PRIO, 0, 100);
K_THREAD_DEFINE(automaton_status_init_tid, 1024, init_thread, NULL, NULL, NULL,
                K_LOWEST_APPLICATION_THREAD_PRIO, 0, 200);
