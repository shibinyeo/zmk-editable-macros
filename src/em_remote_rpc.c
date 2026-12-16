/*
 * Copyright (c) 2026 The zmk-editable-macros contributors
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Studio requests for remote typing. Like the macro requests, they are extra members of
 * Studio's `core` subsystem (see core.proto in the messages fork) and register with
 * ZMK's own macro; ZMK is not patched. Everything here runs on ZMK's RPC thread.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <zmk/event_manager.h>
#include <zmk/studio/core.h>
#include <zmk/studio/rpc.h>

#include <zmk_editable_macros/em_remote.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#ifndef zmk_core_Request_remote_type_get_status_tag
#error "The Studio messages in this build have no remote typing requests. Use the \
zmk-studio-messages fork that adds them, or leave <behaviors/remote_type.dtsi> out of the keymap."
#endif

/* The wire codes are the job's codes; keep the enums identical. */
BUILD_ASSERT(
    (int)EM_REMOTE_OK == (int)zmk_core_RemoteTypeCode_REMOTE_TYPE_OK &&
        (int)EM_REMOTE_ERR_BUSY == (int)zmk_core_RemoteTypeCode_REMOTE_TYPE_ERR_BUSY &&
        (int)EM_REMOTE_ERR_BAD_SEQUENCE == (int)zmk_core_RemoteTypeCode_REMOTE_TYPE_ERR_BAD_SEQUENCE &&
        (int)EM_REMOTE_ERR_TOO_LONG == (int)zmk_core_RemoteTypeCode_REMOTE_TYPE_ERR_TOO_LONG &&
        (int)EM_REMOTE_ERR_INVALID_STEP == (int)zmk_core_RemoteTypeCode_REMOTE_TYPE_ERR_INVALID_STEP &&
        (int)EM_REMOTE_ERR_INVALID_PROFILE ==
            (int)zmk_core_RemoteTypeCode_REMOTE_TYPE_ERR_INVALID_PROFILE &&
        (int)EM_REMOTE_ERR_NOT_PAIRED == (int)zmk_core_RemoteTypeCode_REMOTE_TYPE_ERR_NOT_PAIRED &&
        (int)EM_REMOTE_ERR_NOT_USB == (int)zmk_core_RemoteTypeCode_REMOTE_TYPE_ERR_NOT_USB &&
        (int)EM_REMOTE_ERR_NOT_CONFIRMED ==
            (int)zmk_core_RemoteTypeCode_REMOTE_TYPE_ERR_NOT_CONFIRMED &&
        (int)EM_REMOTE_ERR_CANCELLED == (int)zmk_core_RemoteTypeCode_REMOTE_TYPE_ERR_CANCELLED &&
        (int)EM_REMOTE_ERR_CONNECT_TIMEOUT ==
            (int)zmk_core_RemoteTypeCode_REMOTE_TYPE_ERR_CONNECT_TIMEOUT &&
        (int)EM_REMOTE_ERR_OUTPUT_LOST == (int)zmk_core_RemoteTypeCode_REMOTE_TYPE_ERR_OUTPUT_LOST &&
        (int)EM_REMOTE_ERR_NO_USB_HOST == (int)zmk_core_RemoteTypeCode_REMOTE_TYPE_ERR_NO_USB_HOST &&
        (int)EM_REMOTE_ERR_SAME_OUTPUT == (int)zmk_core_RemoteTypeCode_REMOTE_TYPE_ERR_SAME_OUTPUT,
    "enum em_remote_code and zmk.core.RemoteTypeCode have drifted apart");

BUILD_ASSERT((int)EM_REMOTE_TARGET_BLE_PROFILE ==
                     (int)zmk_core_RemoteTypeTarget_REMOTE_TYPE_TARGET_BLE_PROFILE &&
                 (int)EM_REMOTE_TARGET_USB == (int)zmk_core_RemoteTypeTarget_REMOTE_TYPE_TARGET_USB,
             "enum em_remote_target and zmk.core.RemoteTypeTarget have drifted apart");

BUILD_ASSERT(
    (int)EM_REMOTE_STATE_IDLE == (int)zmk_core_RemoteTypeState_REMOTE_TYPE_STATE_IDLE &&
        (int)EM_REMOTE_STATE_WAITING_CONFIRM ==
            (int)zmk_core_RemoteTypeState_REMOTE_TYPE_STATE_WAITING_CONFIRM &&
        (int)EM_REMOTE_STATE_CONNECTING ==
            (int)zmk_core_RemoteTypeState_REMOTE_TYPE_STATE_CONNECTING &&
        (int)EM_REMOTE_STATE_TYPING == (int)zmk_core_RemoteTypeState_REMOTE_TYPE_STATE_TYPING &&
        (int)EM_REMOTE_STATE_RESTORING == (int)zmk_core_RemoteTypeState_REMOTE_TYPE_STATE_RESTORING,
    "enum em_remote_state and zmk.core.RemoteTypeState have drifted apart");

#if IS_ENABLED(CONFIG_ZMK_REMOTE_TYPE_SESSION) && !defined(zmk_core_RemoteTypeStatus_session_open_tag)
#error "The Studio messages in this build cannot report a typing session. Use the \
zmk-studio-messages fork at a commit that has RemoteTypeStatus.session_open, or set \
CONFIG_ZMK_REMOTE_TYPE_SESSION=n."
#endif

/* See em_rpc.c: a request that does not fit ZMK v0.3's receive buffer is mishandled. */
BUILD_ASSERT(CONFIG_ZMK_STUDIO_RPC_RX_BUF_SIZE >= 256,
             "Remote typing needs CONFIG_ZMK_STUDIO_RPC_RX_BUF_SIZE=256 or more");

#define RT_RPC_PROTOCOL_VERSION 1
#define RT_RPC_MAX_WRITE_STEPS ARRAY_SIZE(((zmk_core_RemoteTypeWriteRequest *)0)->steps)

#define RT_RESPONSE(type, ...) ZMK_RPC_RESPONSE(core, type, __VA_ARGS__)
#define RT_RESULT(type, code_, job_)                                                               \
    RT_RESPONSE(type, ((zmk_core_RemoteTypeResult){.code = (zmk_core_RemoteTypeCode)(code_),       \
                                                   .job = (job_)}))

/*
 * With a confirm key, that key press on the keyboard is what authorises a job, so the
 * requests are answered while Studio is locked; staging a text does nothing by itself.
 * A typing session is the same permission given ahead, for a time, by another key press
 * on the keyboard; it has nothing to do with Studio's lock and leaves it as it is.
 * With the confirm key turned off, nothing on the keyboard would stand between a
 * program on one host and another machine's keyboard input, so the requests then need
 * Studio unlocked, like every request that changes something.
 */
#define RT_SECURITY                                                                                \
    COND_CODE_1(CONFIG_ZMK_REMOTE_TYPE_CONFIRM, (ZMK_STUDIO_RPC_HANDLER_UNSECURED),                \
                (ZMK_STUDIO_RPC_HANDLER_SECURED))

/* Unlocked on purpose: it is the feature probe and how a client follows a job. It tells
 * sizes, which profiles are in use and how far a job has got, never the text. */
static zmk_studio_Response remote_type_get_status(const zmk_studio_Request *req) {
    em_remote_wait_while_client_held();

    ARG_UNUSED(req);

    struct em_remote_status job;
    em_remote_get_status(&job);

    uint8_t profiles = em_remote_port_profile_count();
    uint32_t paired = 0;
    uint32_t connected = 0;
    for (uint8_t i = 0; i < profiles && i < 32; i++) {
        if (em_remote_port_profile_paired(i)) {
            paired |= BIT(i);
        }
        if (em_remote_port_profile_connected(i)) {
            connected |= BIT(i);
        }
    }

    zmk_core_RemoteTypeStatus status = {
        .protocol_version = RT_RPC_PROTOCOL_VERSION,
        .max_steps = CONFIG_ZMK_REMOTE_TYPE_MAX_STEPS,
        .max_write_steps = RT_RPC_MAX_WRITE_STEPS,
        .profile_count = profiles,
        .paired_profiles = paired,
        .connected_profiles = connected,
        .active_profile = em_remote_port_active_profile(),
        .output_is_usb = em_remote_port_output_is_usb(),
        .confirm_required = IS_ENABLED(CONFIG_ZMK_REMOTE_TYPE_CONFIRM),
        .confirm_timeout_ms = CONFIG_ZMK_REMOTE_TYPE_CONFIRM_TIMEOUT_MS,
        .connect_timeout_ms = CONFIG_ZMK_REMOTE_TYPE_CONNECT_TIMEOUT_MS,
        .default_min_delay_ms = CONFIG_ZMK_REMOTE_TYPE_MIN_DELAY_MS,
        .default_max_delay_ms = CONFIG_ZMK_REMOTE_TYPE_MAX_DELAY_MS,
        .state = (zmk_core_RemoteTypeState)job.state,
        .job = job.job,
        .last_result = (zmk_core_RemoteTypeCode)job.last_result,
        .profile = job.profile,
        .steps_total = job.steps_total,
        .steps_typed = job.steps_typed,
        .tap_ms = CONFIG_ZMK_REMOTE_TYPE_TAP_MS,
        .usb_host_connected = em_remote_port_usb_ready(),
        .target = (zmk_core_RemoteTypeTarget)job.target,
        .routes = EM_REMOTE_ROUTES,
#ifdef zmk_core_RemoteTypeStatus_session_open_tag
        .session_open = job.session_open,
        .session_remaining_s = job.session_remaining_s,
#endif
    };

    return RT_RESPONSE(remote_type_get_status, status);
}

static zmk_studio_Response remote_type_write(const zmk_studio_Request *req) {
    em_remote_wait_while_client_held();

    const zmk_core_RemoteTypeWriteRequest *w = &req->subsystem.core.request_type.remote_type_write;

    return RT_RESULT(remote_type_write, em_remote_write(w->offset, w->steps, w->steps_count), 0);
}

static zmk_studio_Response remote_type_start(const zmk_studio_Request *req) {
    em_remote_wait_while_client_held();

    const zmk_core_RemoteTypeStartRequest *s = &req->subsystem.core.request_type.remote_type_start;
    uint32_t job = 0;

    enum em_remote_code code = em_remote_start((uint32_t)s->target, s->profile, s->step_count,
                                               s->min_delay_ms, s->max_delay_ms, &job);

    return RT_RESULT(remote_type_start, code, job);
}

static zmk_studio_Response remote_type_cancel(const zmk_studio_Request *req) {
    em_remote_wait_while_client_held();

    ARG_UNUSED(req);

    return RT_RESULT(remote_type_cancel, em_remote_cancel(), 0);
}

ZMK_RPC_SUBSYSTEM_HANDLER(core, remote_type_get_status, ZMK_STUDIO_RPC_HANDLER_UNSECURED);
ZMK_RPC_SUBSYSTEM_HANDLER(core, remote_type_write, RT_SECURITY);
ZMK_RPC_SUBSYSTEM_HANDLER(core, remote_type_start, RT_SECURITY);
ZMK_RPC_SUBSYSTEM_HANDLER(core, remote_type_cancel, RT_SECURITY);

/* The one notification that can come in the middle of a job: the Studio unlock key. */
static int em_remote_lock_state_listener(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    em_remote_studio_notification_due();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(em_remote_lock_state, em_remote_lock_state_listener);
ZMK_SUBSCRIPTION(em_remote_lock_state, zmk_studio_core_lock_state_changed);
