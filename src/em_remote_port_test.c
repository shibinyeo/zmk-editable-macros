/*
 * Copyright (c) 2026 The zmk-editable-macros contributors
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Test support: a stand-in for the keyboard's outputs, so remote typing can be tested on
 * a PC, where there is neither USB nor Bluetooth.
 *
 * It follows ZMK's rule for choosing the output. With a USB host and the selected
 * profile's host both there, the output is the preferred transport; with one of them
 * there, it is that one; with neither, Bluetooth. A `zmk,remote-type-test` devicetree
 * node says which profiles are paired or connected to begin with, how hosts behave once
 * their profile is selected, and whether there is a USB host. Every change is logged,
 * which is what the tests check.
 */

#define DT_DRV_COMPAT zmk_remote_type_test

#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <zmk_editable_macros/em_remote.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define PROFILE_COUNT DT_INST_PROP(0, profile_count)

static bool paired[PROFILE_COUNT];
static bool connected[PROFILE_COUNT];
static uint8_t active = DT_INST_PROP(0, active_profile);
static bool prefer_ble = DT_INST_PROP(0, prefer_ble);
static bool usb_ready = !DT_INST_PROP(0, usb_absent);

static bool output_was_ble;
static uint8_t output_was_profile;

static uint8_t pending_profile;

static bool client_held;

static bool output_ble(void) {
    if (connected[active]) {
        return usb_ready ? prefer_ble : true;
    }
    return !usb_ready;
}

/* No '>' in any message: ZMK's test runner strips each log line up to the last "> ". */
static void note_output(void) {
    bool ble = output_ble();

    if (ble != output_was_ble || (ble && active != output_was_profile)) {
        if (ble) {
            LOG_DBG("rtport: the output is now Bluetooth profile %u", active);
        } else {
            LOG_DBG("rtport: the output is now USB");
        }
        output_was_ble = ble;
        output_was_profile = active;
    }
}

#if DT_INST_NODE_HAS_PROP(0, drop_after_ms)

static void drop_handler(struct k_work *work) {
    ARG_UNUSED(work);

    connected[pending_profile] = false;
    LOG_DBG("rtport: the host on profile %u disconnected", pending_profile);
    note_output();
}

static K_WORK_DELAYABLE_DEFINE(drop_work, drop_handler);

#endif

#if DT_INST_NODE_HAS_PROP(0, usb_unplug_after_ms) || DT_INST_NODE_HAS_PROP(0, usb_unplug_at_ms)

static void usb_unplug_handler(struct k_work *work) {
    ARG_UNUSED(work);

    usb_ready = false;
    LOG_DBG("rtport: the USB host went away");
    note_output();
#if IS_ENABLED(CONFIG_ZMK_REMOTE_TYPE_SESSION)
    /* On a keyboard, ZMK's USB event says so (em_remote_port_zmk.c). */
    em_remote_usb_host_gone();
#endif
}

static K_WORK_DELAYABLE_DEFINE(usb_unplug_work, usb_unplug_handler);

#endif

#if DT_INST_NODE_HAS_PROP(0, prefer_ble_at_ms)

/* As when the output toggle key is pressed. */
static void prefer_ble_handler(struct k_work *work) {
    ARG_UNUSED(work);

    LOG_DBG("rtport: Bluetooth is preferred from now on (as by the output toggle key)");
    prefer_ble = true;
    note_output();
}

static K_WORK_DELAYABLE_DEFINE(prefer_ble_work, prefer_ble_handler);

#endif

static void connect_handler(struct k_work *work) {
    ARG_UNUSED(work);

    connected[pending_profile] = true;
    LOG_DBG("rtport: the host on profile %u connected", pending_profile);
    note_output();

#if DT_INST_NODE_HAS_PROP(0, drop_after_ms)
    k_work_schedule(&drop_work, K_MSEC(DT_INST_PROP(0, drop_after_ms)));
#endif
}

static K_WORK_DELAYABLE_DEFINE(connect_work, connect_handler);

uint8_t em_remote_port_profile_count(void) { return PROFILE_COUNT; }

bool em_remote_port_profile_paired(uint8_t profile) {
    return profile < PROFILE_COUNT && paired[profile];
}

bool em_remote_port_profile_connected(uint8_t profile) {
    return profile < PROFILE_COUNT && connected[profile];
}

bool em_remote_port_profile_ready(uint8_t profile) {
    return em_remote_port_profile_connected(profile);
}

uint8_t em_remote_port_active_profile(void) { return active; }

bool em_remote_port_usb_ready(void) { return usb_ready; }

bool em_remote_port_output_is_usb(void) { return !output_ble(); }

bool em_remote_port_output_is_ble(uint8_t profile) { return output_ble() && active == profile; }

int em_remote_port_select_profile(uint8_t profile) {
    if (profile >= PROFILE_COUNT) {
        return -ERANGE;
    }

    LOG_DBG("rtport: select profile %u", profile);
    active = profile;

    /* A host connects only while its profile is the selected one. */
    k_work_cancel_delayable(&connect_work);
#if DT_INST_NODE_HAS_PROP(0, connect_after_ms)
    if (paired[profile] && !connected[profile]) {
        pending_profile = profile;
        k_work_schedule(&connect_work, K_MSEC(DT_INST_PROP(0, connect_after_ms)));
    }
#endif

    note_output();
    return 0;
}

int em_remote_port_select_transport(bool ble) {
    LOG_DBG("rtport: prefer %s", ble ? "Bluetooth" : "USB");
    prefer_ble = ble;
    note_output();

#if DT_INST_NODE_HAS_PROP(0, usb_unplug_after_ms)
    if (!ble && usb_ready) {
        k_work_schedule(&usb_unplug_work, K_MSEC(DT_INST_PROP(0, usb_unplug_after_ms)));
    }
#endif
    return 0;
}

void em_remote_port_hold_ble_client(bool hold) {
    if (hold != client_held) {
        client_held = hold;
        LOG_DBG("rtport: Studio requests over Bluetooth are %s", hold ? "not taken" : "taken again");
    }
}

static int em_remote_port_test_init(void) {
#if DT_INST_NODE_HAS_PROP(0, paired)
    static const uint8_t paired_list[] = DT_INST_PROP(0, paired);
    for (size_t i = 0; i < ARRAY_SIZE(paired_list); i++) {
        __ASSERT(paired_list[i] < PROFILE_COUNT, "paired profile out of range");
        paired[paired_list[i]] = true;
    }
#endif
#if DT_INST_NODE_HAS_PROP(0, connected)
    static const uint8_t connected_list[] = DT_INST_PROP(0, connected);
    for (size_t i = 0; i < ARRAY_SIZE(connected_list); i++) {
        __ASSERT(connected_list[i] < PROFILE_COUNT, "connected profile out of range");
        paired[connected_list[i]] = true;
        connected[connected_list[i]] = true;
    }
#endif
    output_was_ble = output_ble();
    output_was_profile = active;
#if DT_INST_NODE_HAS_PROP(0, usb_unplug_at_ms)
    k_work_schedule(&usb_unplug_work, K_MSEC(DT_INST_PROP(0, usb_unplug_at_ms)));
#endif
#if DT_INST_NODE_HAS_PROP(0, prefer_ble_at_ms)
    k_work_schedule(&prefer_ble_work, K_MSEC(DT_INST_PROP(0, prefer_ble_at_ms)));
#endif
    return 0;
}

SYS_INIT(em_remote_port_test_init, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
