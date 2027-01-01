// SPDX-License-Identifier: MIT

/*
 * Status LED for the central half.
 *
 *   selected profile connected           : off
 *   selected profile paired, not connected: two short blinks every 3 s
 *   selected profile free                : one long blink every 3 s (10 s while idle)
 *   F24 pressed                          : one blink per profile, 0 first. short = paired, long = free
 *   startup                              : battery level, 1-3 blinks
 *   host or other half connected         : on for 1 s
 *
 * All LED access happens in led_work, other contexts only set request bits.
 */

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <dt-bindings/zmk/hid_usage.h>
#include <dt-bindings/zmk/hid_usage_pages.h>

#include <zmk/activity.h>
#include <zmk/battery.h>
#include <zmk/ble.h>
#include <zmk/event_manager.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/events/ble_active_profile_changed.h>
#include <zmk/events/keycode_state_changed.h>

LOG_MODULE_REGISTER(profile_led, CONFIG_ZMK_LOG_LEVEL);

#define SHORT_MS 70
#define SHORT_GAP_MS 50
#define LONG_MS 500
#define INTERVAL_MS 3000
#define INTERVAL_FREE_IDLE_MS 10000
#define CONNECTED_MS 1000

#define SUMMARY_LEAD_MS 600
#define SUMMARY_SHORT_MS 100
#define SUMMARY_LONG_MS 700
#define SUMMARY_GAP_MS 500

#define BATTERY_BLINK_MS 100
#define BATTERY_GAP_MS 150

enum {
    REQ_REFRESH = BIT(0),
    REQ_CONNECTED = BIT(1),
    REQ_SUMMARY = BIT(2),
    REQ_BATTERY = BIT(3),
};

struct led_step {
    bool on;
    uint16_t ms;
};

static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_NODELABEL(status_led), gpios);

// Longest sequence is the summary: lead-in, two steps per profile
static struct led_step steps[1 + 2 * ZMK_BLE_PROFILE_COUNT + 1];
static size_t step_count;
static size_t step_pos;

static atomic_t requests;
static bool suspended;
static bool started;

static void led_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(led_work, led_work_handler);

static void request(atomic_val_t bits) {
    atomic_or(&requests, bits);
    // Early Bluetooth events must not cut the startup battery display short
    if (started) {
        k_work_reschedule(&led_work, K_NO_WAIT);
    }
}

static void clear_steps(void) {
    step_count = 0;
    step_pos = 0;
}

static void add_step(bool on, uint16_t ms) {
    if (step_count < ARRAY_SIZE(steps)) {
        steps[step_count++] = (struct led_step){.on = on, .ms = ms};
    }
}

static void load_summary(void) {
    add_step(false, SUMMARY_LEAD_MS);
    for (int i = 0; i < ZMK_BLE_PROFILE_COUNT; i++) {
        add_step(true, zmk_ble_profile_is_open(i) ? SUMMARY_LONG_MS : SUMMARY_SHORT_MS);
        add_step(false, SUMMARY_GAP_MS);
    }
    add_step(false, INTERVAL_MS);
}

static void load_battery(void) {
#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING)
    int level = zmk_battery_state_of_charge();
    int blinks = level > 70 ? 3 : level > 30 ? 2 : 1;

    for (int i = 0; i < blinks; i++) {
        add_step(true, BATTERY_BLINK_MS);
        add_step(false, BATTERY_GAP_MS);
    }
#endif
    add_step(false, INTERVAL_MS);
}

// Leaves the sequence empty when there is nothing to show
static void load_profile_status(void) {
    if (!bt_is_ready()) {
        add_step(false, INTERVAL_MS);
    } else if (zmk_ble_active_profile_is_open()) {
        bool idle = zmk_activity_get_state() != ZMK_ACTIVITY_ACTIVE;

        add_step(true, LONG_MS);
        add_step(false, idle ? INTERVAL_FREE_IDLE_MS : INTERVAL_MS);
    } else if (!zmk_ble_active_profile_is_connected()) {
        add_step(true, SHORT_MS);
        add_step(false, SHORT_GAP_MS);
        add_step(true, SHORT_MS);
        add_step(false, INTERVAL_MS);
    }
}

static void led_work_handler(struct k_work *work) {
    atomic_val_t req = atomic_clear(&requests);

    started = true;

    if (suspended) {
        gpio_pin_set_dt(&led, 0);
        return;
    }

    if (req) {
        clear_steps();
        if (req & REQ_SUMMARY) {
            load_summary();
        } else if (req & REQ_BATTERY) {
            load_battery();
        } else if (req & REQ_CONNECTED) {
            add_step(true, CONNECTED_MS);
            add_step(false, SHORT_GAP_MS);
        }
    }

    if (step_pos >= step_count) {
        clear_steps();
        load_profile_status();
    }

    if (step_count == 0) {
        // Connected: stay off until the next request
        gpio_pin_set_dt(&led, 0);
        return;
    }

    const struct led_step *step = &steps[step_pos++];
    gpio_pin_set_dt(&led, step->on);
    k_work_schedule(&led_work, K_MSEC(step->ms));
}

static int on_profile_changed(const struct zmk_ble_active_profile_changed *ev) {
    static int last_index = -1;
    static bool last_connected;

    bool connected = zmk_ble_active_profile_is_connected();
    bool same_profile = last_index < 0 || last_index == ev->index;
    // Selecting a profile that is already connected just turns the LED off
    bool newly_connected = connected && !last_connected && same_profile;

    last_index = ev->index;
    last_connected = connected;

    request(newly_connected ? REQ_CONNECTED : REQ_REFRESH);
    return ZMK_EV_EVENT_BUBBLE;
}

static int profile_led_listener(const zmk_event_t *eh) {
    const struct zmk_keycode_state_changed *key = as_zmk_keycode_state_changed(eh);
    if (key != NULL) {
        if (key->usage_page != HID_USAGE_KEY || key->keycode != HID_USAGE_KEY_KEYBOARD_F24) {
            return ZMK_EV_EVENT_BUBBLE;
        }
        if (key->state) {
            request(REQ_SUMMARY);
        }
        return ZMK_EV_EVENT_HANDLED;
    }

    const struct zmk_ble_active_profile_changed *profile = as_zmk_ble_active_profile_changed(eh);
    if (profile != NULL) {
        return on_profile_changed(profile);
    }

    const struct zmk_activity_state_changed *activity = as_zmk_activity_state_changed(eh);
    if (activity != NULL) {
        if (activity->state == ZMK_ACTIVITY_SLEEP) {
            suspended = true;
            gpio_pin_set_dt(&led, 0);
        } else if (activity->state == ZMK_ACTIVITY_ACTIVE) {
            suspended = false;
            request(REQ_REFRESH);
        }
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(profile_led, profile_led_listener);
ZMK_SUBSCRIPTION(profile_led, zmk_keycode_state_changed);
ZMK_SUBSCRIPTION(profile_led, zmk_ble_active_profile_changed);
ZMK_SUBSCRIPTION(profile_led, zmk_activity_state_changed);

static void bt_connected(struct bt_conn *conn, uint8_t err) {
    struct bt_conn_info info;

    // Hosts are reported by zmk_ble_active_profile_changed, this is the other half
    if (!err && bt_conn_get_info(conn, &info) == 0 && info.role == BT_CONN_ROLE_CENTRAL) {
        request(REQ_CONNECTED);
    }
}

BT_CONN_CB_DEFINE(profile_led_conn_callbacks) = {
    .connected = bt_connected,
};

static int profile_led_init(void) {
    if (!gpio_is_ready_dt(&led)) {
        LOG_ERR("Status LED is not ready");
        return -ENODEV;
    }

    int ret = gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
    if (ret != 0) {
        LOG_ERR("Failed to configure status LED: %d", ret);
        return ret;
    }

    // Wait for the first battery reading
    atomic_or(&requests, REQ_BATTERY);
    k_work_schedule(&led_work, K_MSEC(500));
    return 0;
}

SYS_INIT(profile_led_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
