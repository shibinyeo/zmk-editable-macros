/*
 * Copyright (c) 2026 The zmk-editable-macros contributors
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * `&rtype_confirm`: the key that lets a remote typing job go ahead. Pressed again while
 * the job is connecting or typing, it stops the job. With nothing waiting it does
 * nothing, so it is safe to have on any layer.
 */

#define DT_DRV_COMPAT zmk_behavior_remote_type_confirm

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>

#include <zmk_editable_macros/em_remote.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if !IS_ENABLED(CONFIG_ZMK_REMOTE_TYPE)
#error "The keymap includes <behaviors/remote_type.dtsi>, but remote typing cannot be built. \
It needs ZMK Studio (CONFIG_ZMK_STUDIO=y, with CONFIG_ZMK_EDITABLE_MACRO_STUDIO_RPC left on) \
and both CONFIG_ZMK_USB and CONFIG_ZMK_BLE on the device that runs the keymap."
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

static int on_confirm_pressed(struct zmk_behavior_binding *binding,
                              struct zmk_behavior_binding_event event) {
    em_remote_confirm_pressed();
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_confirm_released(struct zmk_behavior_binding *binding,
                               struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_remote_type_confirm_driver_api = {
    .binding_pressed = on_confirm_pressed,
    .binding_released = on_confirm_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
                        &behavior_remote_type_confirm_driver_api);

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
