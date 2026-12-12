/*
 * Copyright (c) 2026 The zmk-editable-macros contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Remote typing: on request from a Studio client connected over USB, type a text on one
 * of the keyboard's Bluetooth hosts, then put the output back.
 *
 * The text arrives as steps, the same 32-bit key taps macros are made of, and is held in
 * RAM only. It is never written to storage and never logged, and it is erased when the
 * job ends.
 */

/* Wire values (zmk.core.RemoteTypeCode). Part of the RPC protocol; do not renumber. */
enum em_remote_code {
    EM_REMOTE_OK = 0,
    EM_REMOTE_ERR_BUSY = 1,
    EM_REMOTE_ERR_BAD_SEQUENCE = 2,
    EM_REMOTE_ERR_TOO_LONG = 3,
    EM_REMOTE_ERR_INVALID_STEP = 4,
    EM_REMOTE_ERR_INVALID_PROFILE = 5,
    EM_REMOTE_ERR_NOT_PAIRED = 6,
    EM_REMOTE_ERR_NOT_USB = 7,
    EM_REMOTE_ERR_NOT_CONFIRMED = 8,
    EM_REMOTE_ERR_CANCELLED = 9,
    EM_REMOTE_ERR_CONNECT_TIMEOUT = 10,
    EM_REMOTE_ERR_OUTPUT_LOST = 11,
};

/* Wire values (zmk.core.RemoteTypeState). */
enum em_remote_state {
    EM_REMOTE_STATE_IDLE = 0,
    EM_REMOTE_STATE_WAITING_CONFIRM = 1,
    EM_REMOTE_STATE_CONNECTING = 2,
    EM_REMOTE_STATE_TYPING = 3,
    EM_REMOTE_STATE_RESTORING = 4,
};

struct em_remote_status {
    enum em_remote_state state;
    uint32_t job;                   /* the job in progress, or the last one; 0 if none yet */
    enum em_remote_code last_result; /* outcome of that job, once state is idle */
    uint8_t profile;
    uint16_t steps_total;
    uint16_t steps_typed;
};

/* ---- Jobs (em_remote.c) ------------------------------------------------------------ */

/**
 * Hold steps for the next job. A write at offset 0 starts over; every later write must
 * start where the previous one ended. Refused while a job is in progress. Steps that
 * are written but never started are erased after a short while.
 */
enum em_remote_code em_remote_write(uint32_t offset, const uint32_t *steps, uint16_t count);

/**
 * Start typing the held steps on Bluetooth profile @p profile.
 *
 * @p step_count must equal the number of steps written. A delay of 0 means the default.
 * Refused, with nothing changed, unless the profile exists and has a host paired and
 * the keyboard's output is USB. On success @p job receives the job's number and the
 * rest happens on the system work queue; follow it with em_remote_get_status().
 */
enum em_remote_code em_remote_start(uint32_t profile, uint32_t step_count, uint32_t min_delay_ms,
                                    uint32_t max_delay_ms, uint32_t *job);

/** Stop the job in progress, if any, and erase held steps. */
enum em_remote_code em_remote_cancel(void);

void em_remote_get_status(struct em_remote_status *status);

/**
 * The confirm key was pressed. A job waiting for it goes ahead; a job that is already
 * connecting or typing is stopped. Call from the system work queue.
 */
void em_remote_confirm_pressed(void);

/**
 * The keyboard was reset in the middle of a job, and the storage says so. Select
 * @p profile again, and USB as the output if @p select_usb, shortly after start-up.
 */
void em_remote_restore_after_reset(uint8_t profile, bool select_usb);

/* ---- The keyboard's outputs (em_remote_port_zmk.c, or the test stand-in) ------------ */

uint8_t em_remote_port_profile_count(void);
bool em_remote_port_profile_paired(uint8_t profile);
bool em_remote_port_profile_connected(uint8_t profile);
/** Connected, and far enough along that key reports will be delivered. */
bool em_remote_port_profile_ready(uint8_t profile);
uint8_t em_remote_port_active_profile(void);
/** What ZMK is sending keys to right now. */
bool em_remote_port_output_is_usb(void);
bool em_remote_port_output_is_ble(uint8_t profile);
int em_remote_port_select_profile(uint8_t profile);
/** Set the preferred transport: Bluetooth if @p ble, USB otherwise. */
int em_remote_port_select_transport(bool ble);

/* ---- The reset marker (em_settings.c) ----------------------------------------------- */

#define EM_REMOTE_MARKER_VERSION 1

int em_settings_save_remote_marker(uint8_t prev_profile, bool select_usb);
int em_settings_delete_remote_marker(void);
