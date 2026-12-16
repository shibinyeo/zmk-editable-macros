/*
 * Copyright (c) 2026 The zmk-editable-macros contributors
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * `&rtype_session`: the key that opens a typing session, and closes it. While a session
 * is open, a remote typing job starts without the confirm key. Pressed with a session
 * open, or while a job is typing, it closes the session and stops the job.
 *
 * Only this key opens a session; no request over the Studio connection can.
 */

#define DT_DRV_COMPAT zmk_behavior_remote_type_session

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>

#include <zmk_editable_macros/em_remote.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

static int on_session_pressed(struct zmk_behavior_binding *binding,
                              struct zmk_behavior_binding_event event) {
#if IS_ENABLED(CONFIG_ZMK_REMOTE_TYPE_SESSION)
    em_remote_session_key_pressed();
#else
    /* Built without sessions (or without the confirm key they stand in for). */
    LOG_DBG("rtype: the session key does nothing in this build");
#endif
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_session_released(struct zmk_behavior_binding *binding,
                               struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_remote_type_session_driver_api = {
    .binding_pressed = on_session_pressed,
    .binding_released = on_session_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
                        &behavior_remote_type_session_driver_api);

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
