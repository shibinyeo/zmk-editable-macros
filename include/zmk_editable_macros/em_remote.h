/*
 * Copyright (c) 2026 The zmk-editable-macros contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Remote typing: on request from a Studio client, type a text on another of the
 * keyboard's hosts than the client's own, then put the output back. A client on USB can
 * have it typed on a Bluetooth profile's host; a client on Bluetooth, on the USB host or
 * on another profile's host.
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
    EM_REMOTE_ERR_NO_USB_HOST = 12,
    EM_REMOTE_ERR_SAME_OUTPUT = 13,
};

/* Wire values (zmk.core.RemoteTypeTarget). */
enum em_remote_target {
    EM_REMOTE_TARGET_BLE_PROFILE = 0,
    EM_REMOTE_TARGET_USB = 1,
};

/* Bits of zmk.core.RemoteTypeStatus.routes: where the client is, and where it can have
 * a text typed. */
#define EM_REMOTE_ROUTE_USB_TO_BLE 0x1
#define EM_REMOTE_ROUTE_BLE_TO_USB 0x2
#define EM_REMOTE_ROUTE_BLE_TO_BLE 0x4
#define EM_REMOTE_ROUTES                                                                           \
    (EM_REMOTE_ROUTE_USB_TO_BLE | EM_REMOTE_ROUTE_BLE_TO_USB | EM_REMOTE_ROUTE_BLE_TO_BLE)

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
    enum em_remote_target target;
    uint8_t profile;
    uint16_t steps_total;
    uint16_t steps_typed;
    /* A typing session is open: a job starts without the confirm key. */
    bool session_open;
    /* Seconds until it closes by itself; 0 if it has no time limit, or none is open. */
    uint32_t session_remaining_s;
};

/* ---- Jobs (em_remote.c) ------------------------------------------------------------ */

/**
 * Hold steps for the next job. A write at offset 0 starts over; every later write must
 * start where the previous one ended. Refused while a job is in progress. Steps that
 * are written but never started are erased after a short while.
 */
enum em_remote_code em_remote_write(uint32_t offset, const uint32_t *steps, uint16_t count);

/**
 * Start typing the held steps on @p target: the host of Bluetooth profile @p profile,
 * or the USB host (@p profile is then not used).
 *
 * @p step_count must equal the number of steps written. A delay of 0 means the default.
 * Refused, with nothing changed, unless the target can be typed on from where the
 * output is now: a profile that exists, has a host paired and is not the output
 * already; or a connected USB host, while the output is Bluetooth. On success @p job receives
 * the job's number and the rest happens on the system work queue; follow it with
 * em_remote_get_status().
 */
enum em_remote_code em_remote_start(uint32_t target, uint32_t profile, uint32_t step_count,
                                    uint32_t min_delay_ms, uint32_t max_delay_ms, uint32_t *job);

/** Stop the job in progress, if any, and erase held steps. */
enum em_remote_code em_remote_cancel(void);

void em_remote_get_status(struct em_remote_status *status);

/**
 * The confirm key was pressed. A job waiting for it goes ahead; a job that is already
 * connecting or typing is stopped. Call from the system work queue.
 */
void em_remote_confirm_pressed(void);

/**
 * The session key was pressed. With nothing going on, it opens a typing session: until
 * the session closes, a job starts without the confirm key. With a session open, or a
 * job under way, it closes the session and stops the job. Call from the system work
 * queue.
 *
 * A session also closes when its time is up (CONFIG_ZMK_REMOTE_TYPE_SESSION_TIMEOUT_SEC)
 * and when the USB host goes away; a job that is under way then is typed to its end.
 * It belongs to the host the output was on when it was opened, and closes when a
 * request finds the output on another host. It is kept in RAM only, so a reset closes it.
 */
void em_remote_session_key_pressed(void);

/** The USB host went away: an open session closes. Call from the system work queue. */
void em_remote_usb_host_gone(void);

/* What a job has to prefer again when it ends; also the third byte of the reset marker. */
#define EM_REMOTE_RESTORE_NONE 0
#define EM_REMOTE_RESTORE_USB 1
#define EM_REMOTE_RESTORE_BLE 2

/**
 * The keyboard was reset in the middle of a job, and the storage says so. Select
 * @p profile again, and prefer the transport @p restore names, shortly after start-up.
 */
void em_remote_restore_after_reset(uint8_t profile, uint8_t restore);

/* ---- The keyboard's outputs (em_remote_port_zmk.c, or the test stand-in) ------------ */

uint8_t em_remote_port_profile_count(void);
bool em_remote_port_profile_paired(uint8_t profile);
bool em_remote_port_profile_connected(uint8_t profile);
/** Connected, and far enough along that key reports will be delivered. */
bool em_remote_port_profile_ready(uint8_t profile);
uint8_t em_remote_port_active_profile(void);
/** A USB host is connected and takes key reports, whether or not it is the output. */
bool em_remote_port_usb_ready(void);
/** What ZMK is sending keys to right now. */
bool em_remote_port_output_is_usb(void);
bool em_remote_port_output_is_ble(uint8_t profile);
int em_remote_port_select_profile(uint8_t profile);
/** Set the preferred transport: Bluetooth if @p ble, USB otherwise. */
int em_remote_port_select_transport(bool ble);
/**
 * Stop taking Studio requests over Bluetooth (@p hold), or take them again.
 *
 * ZMK sends Studio's replies to the host of the selected profile, whoever asked. While
 * a job has another profile selected than the client's, a reply would go to the target
 * host, which is not listening for it, and ZMK's retries would stall the system work
 * queue for more than a second: long enough for a key the job holds to start repeating.
 * A request that is not taken gets no reply.
 */
void em_remote_port_hold_ble_client(bool hold);

/** Returns once no job is keeping the client's requests from being taken. */
void em_remote_wait_while_client_held(void);

/** Studio's lock state changed, so ZMK is about to send a notification. */
void em_remote_studio_notification_due(void);

/* ---- The reset marker (em_settings.c) ----------------------------------------------- */

#define EM_REMOTE_MARKER_VERSION 1

int em_settings_save_remote_marker(uint8_t prev_profile, uint8_t restore);
int em_settings_delete_remote_marker(void);
