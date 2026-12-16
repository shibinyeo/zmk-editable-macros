/*
 * Copyright (c) 2026 The zmk-editable-macros contributors
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Remote typing: type a text on another host than the one that asks for it. A client on
 * USB can have it typed on a Bluetooth profile's host, and a client on Bluetooth on the
 * USB host or on another profile's host.
 *
 * A job walks through these phases on the system work queue, the context ZMK's own
 * output and profile keys run in:
 *
 *   wait for the confirm key (unless turned off, or a typing session is open)
 *   make the target the output: for a profile, select it, wait for its host to connect
 *   and prefer Bluetooth; for the USB host, prefer USB
 *   let the link settle
 *   type the steps, one key event at a time, with random pauses
 *   wait for the last report to leave, then put the output and the profile back
 *
 * Whatever ends the job (done, timeout, cancel, the host dropping off) goes through the
 * same last phase, so there is exactly one place that restores, and no path around it.
 *
 * ZMK is not patched. It offers no way to ask which transport is preferred, only what
 * the output is at this moment, so the job works that out from behaviour. For a profile:
 * once the target host is connected, the output is Bluetooth exactly if Bluetooth was
 * already preferred. Only if it was not does the job change the preference, and only
 * then does it change it back. For the USB host: a job is accepted only while a USB host
 * is connected and the output is Bluetooth all the same, which is the case exactly if
 * Bluetooth is preferred; so the job prefers USB, and Bluetooth again afterwards.
 *
 * From one Bluetooth profile to another, only the profile changes. For that time the job
 * has ZMK take no Studio requests over Bluetooth (see em_remote_port_hold_ble_client()),
 * so the client hears nothing until its own profile is selected again.
 *
 * The steps are a text someone chose not to store. They stay in RAM, are not logged,
 * and are erased when the job ends or when they were written but never started.
 *
 * The confirm key gives permission for one job. The session key gives it for every job
 * until the session closes; see "Typing sessions" below.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <zmk/events/keycode_state_changed.h>
#include <zmk/studio/core.h>

#include <zmk_editable_macros/em.h>
#include <zmk_editable_macros/em_remote.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define RT_MAX_STEPS CONFIG_ZMK_REMOTE_TYPE_MAX_STEPS

/* Positions in the text are kept in 16 bits. */
BUILD_ASSERT(RT_MAX_STEPS <= UINT16_MAX, "CONFIG_ZMK_REMOTE_TYPE_MAX_STEPS must fit in 16 bits");

/* How often the connection is looked at while waiting for the host. */
#define RT_POLL_MS 50
/* Without a confirm key the job would otherwise start inside the request handler; this
 * lets the reply to the start request leave over USB before the output can change. */
#define RT_START_DELAY_MS 250
/* ZMK queues Bluetooth key reports and looks the connection up when it sends them, so
 * the last release must be on its way before the profile is changed back. */
#define RT_FLUSH_MS 200
/* A client on Bluetooth: between no longer taking its requests and selecting another
 * profile, so that a reply already on its way still goes to the client. */
#define RT_CLIENT_DRAIN_MS 200
/* Steps written but not started are erased after this long. */
#define RT_STAGE_KEEP_MS 30000
/* After a reset in mid-job: when to put things back, once Bluetooth is up. */
#define RT_RESET_RESTORE_DELAY_MS 1000

#define RT_DELAY_LIMIT_MS 2000

#if IS_ENABLED(CONFIG_SETTINGS)
/*
 * ZMK writes the selected profile and the preferred transport to storage
 * CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE after their last change. A job longer than that
 * gets its own selection stored, and what the job puts back is stored only that long
 * after the job. So the reset marker stays until then, and a tenth longer: a reset in
 * that time finds the marker and puts things back again.
 */
#define RT_MARKER_KEEP_MS (CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE + CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE / 10)
#endif

#if IS_ENABLED(CONFIG_SETTINGS) && !IS_ENABLED(CONFIG_ZMK_REMOTE_TYPE_TEST_PORT)
/*
 * ZMK saves the selected profile CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE after it changes. The
 * job writes its reset marker when the host connects. Keeping the wait for the host
 * shorter than the debounce means the changed profile can never reach storage before
 * the marker that undoes it.
 */
BUILD_ASSERT(CONFIG_ZMK_REMOTE_TYPE_CONNECT_TIMEOUT_MS + 5000 <= CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE,
             "CONFIG_ZMK_REMOTE_TYPE_CONNECT_TIMEOUT_MS must be at least 5 seconds shorter than "
             "CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE");
#endif

enum rt_phase {
    PH_IDLE,
    PH_WAIT_CONFIRM,
    PH_STARTING,
    PH_CONNECTING,
    PH_SETTLING,
    PH_TYPING,
    PH_FINISHING,
};

static K_MUTEX_DEFINE(rt_lock);

/* Written by the RPC thread only while no job is in progress; read by the job. */
static uint32_t rt_steps[RT_MAX_STEPS];

static struct {
    /* Shared with the RPC thread; guarded by rt_lock. */
    enum rt_phase phase;
    bool cancel;
    uint16_t staged;
    uint16_t count;
    uint16_t typed;
    bool target_usb;
    uint8_t profile;
    uint32_t job;
    enum em_remote_code result;
    uint16_t min_delay_ms;
    uint16_t max_delay_ms;
    int64_t next_due;
    /* A typing session is open; see em_remote_session_key_pressed(). */
    bool session;
    /* When it closes by itself, as uptime in milliseconds; 0 if it has no time limit. */
    int64_t session_ends;
    /* Where the output was when it was opened: USB, or this Bluetooth profile's host. */
    bool session_usb;
    uint8_t session_profile;

    /* Touched only on the system work queue. */
    enum em_remote_code outcome;
    uint16_t index;
    uint8_t prev_profile;
    bool profile_switched;
    /* EM_REMOTE_RESTORE_NONE, or the transport to prefer again when the job ends. */
    uint8_t restore_transport;
    bool marker_saved;
    /* Studio requests over Bluetooth are not being taken, on this job's account. */
    bool client_held;
    bool key_down;
    /* The key of the current step was released ahead of its time; see
     * em_remote_studio_notification_due(). */
    bool released_early;
    uint32_t down_step;
    int64_t deadline;
    uint32_t rng;
} rt;

static void rt_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(rt_work, rt_work_handler);

static void stage_expiry_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(stage_expiry_work, stage_expiry_handler);

#if IS_ENABLED(CONFIG_SETTINGS)
/* Runs on the system work queue, like the job, so the two never overlap. */
static void marker_remove_handler(struct k_work *work) {
    ARG_UNUSED(work);

    /* A job that began meanwhile has written its own marker; that one stays. */
    if (!rt.marker_saved) {
        em_settings_delete_remote_marker();
    }
}

static K_WORK_DELAYABLE_DEFINE(marker_remove_work, marker_remove_handler);
#endif

/* Caller holds rt_lock. */
static void wipe_steps(void) {
    memset(rt_steps, 0, sizeof(rt_steps));
    rt.staged = 0;
}

/* Caller holds rt_lock, or is the work handler. */
static void run_in(uint32_t delay_ms) {
    rt.next_due = k_uptime_get() + delay_ms;
    k_work_reschedule(&rt_work, K_MSEC(delay_ms));
}

static void set_phase(enum rt_phase phase) {
    k_mutex_lock(&rt_lock, K_FOREVER);
    rt.phase = phase;
    k_mutex_unlock(&rt_lock);
}

/* ---- Pauses ------------------------------------------------------------------------ */

/* The pauses only have to look unevenly spaced, so a small generator seeded from the
 * moment the job starts is enough, and needs no entropy driver. */
static uint32_t rnd(void) {
    uint32_t x = rt.rng;

    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rt.rng = x;
    return x;
}

static uint32_t rnd_between(uint32_t low, uint32_t high) {
    return (high <= low) ? low : low + rnd() % (high - low + 1);
}

/* How long a key stays down: half to one and a half times the configured tap. */
static uint32_t hold_time(void) {
    return rnd_between(MAX(1, CONFIG_ZMK_REMOTE_TYPE_TAP_MS / 2),
                       CONFIG_ZMK_REMOTE_TYPE_TAP_MS + CONFIG_ZMK_REMOTE_TYPE_TAP_MS / 2);
}

/* The pause before the next key. About one key in sixteen is followed by a longer one,
 * as when someone hesitates. Never more than four times the longest pause. */
static uint32_t gap_time(void) {
    uint32_t gap = rnd_between(rt.min_delay_ms, rt.max_delay_ms);

    if ((rnd() & 0xF) == 0) {
        gap += rnd_between(rt.max_delay_ms, 3 * (uint32_t)rt.max_delay_ms);
    }
    return gap;
}

/* ---- The job ------------------------------------------------------------------------ */

/* A key this job pressed is always released by this job, whatever ends it. */
static void release_key(void) {
    if (rt.key_down) {
        raise_zmk_keycode_state_changed_from_encoded(rt.down_step, false, k_uptime_get());
        rt.key_down = false;
    }
}

/* Every job ends here. The restore itself happens in complete(), @p flush_ms later. */
static void begin_finish(enum em_remote_code outcome, uint32_t flush_ms) {
    release_key();
    rt.released_early = false;
    rt.outcome = outcome;
    set_phase(PH_FINISHING);
    run_in(flush_ms);
}

static void complete(void) {
    uint8_t transport = rt.restore_transport;
    bool profile = rt.profile_switched;

    /* The transport first, so that keys go where they went before from this point on. */
    if (rt.restore_transport != EM_REMOTE_RESTORE_NONE) {
        int err = em_remote_port_select_transport(rt.restore_transport == EM_REMOTE_RESTORE_BLE);
        if (err < 0) {
            LOG_ERR("rtype: could not select the earlier output again (%d)", err);
        }
        rt.restore_transport = EM_REMOTE_RESTORE_NONE;
    }
    if (rt.profile_switched) {
        int err = em_remote_port_select_profile(rt.prev_profile);
        if (err < 0) {
            LOG_ERR("rtype: could not select profile %u again (%d)", rt.prev_profile, err);
        }
        rt.profile_switched = false;
    }
#if IS_ENABLED(CONFIG_SETTINGS)
    if (rt.marker_saved) {
        rt.marker_saved = false;
        k_work_reschedule(&marker_remove_work, K_MSEC(RT_MARKER_KEEP_MS));
    }
#endif
    /* Last: only now do replies go to the client's host again. */
    if (rt.client_held) {
        rt.client_held = false;
        em_remote_port_hold_ble_client(false);
    }

    k_mutex_lock(&rt_lock, K_FOREVER);
    wipe_steps();
    rt.result = rt.outcome;
    rt.cancel = false;
    rt.phase = PH_IDLE;
    uint32_t job = rt.job;
    uint16_t typed = rt.typed;
    uint16_t count = rt.count;
    k_mutex_unlock(&rt_lock);

    LOG_DBG("rtype: job %u ended with code %d, %u of %u keys typed, %s%s", job, rt.outcome, typed,
            count,
            transport == EM_REMOTE_RESTORE_USB   ? "output back on USB, "
            : transport == EM_REMOTE_RESTORE_BLE ? "output back on Bluetooth, "
                                                 : "output preference untouched, ",
            profile ? "profile selected again" : "profile untouched");
}

/* Leave word in storage of what a reset in mid-job has to put back. */
static void save_marker(uint8_t restore) {
#if IS_ENABLED(CONFIG_SETTINGS)
    if (!rt.marker_saved) {
        /* The marker of an earlier job may still be waiting to be removed. */
        k_work_cancel_delayable(&marker_remove_work);
        int err = em_settings_save_remote_marker(rt.prev_profile, restore);
        if (err < 0) {
            LOG_WRN("rtype: reset marker not saved (%d)", err);
        }
        rt.marker_saved = true;
    }
#endif
}

static void seed_pauses(void) {
    rt.rng = k_cycle_get_32() ^ ((uint32_t)k_uptime_get() * 2654435761u) ^ (rt.job << 16);
    if (rt.rng == 0) {
        rt.rng = 1;
    }
}

/* The USB host as the target: the profile stays, only the preferred transport changes. */
static void begin_switch_to_usb(void) {
    /* Both were checked when the job was accepted, but a confirm wait lies in between. */
    if (em_remote_port_output_is_usb()) {
        LOG_DBG("rtype: job %u: the output is USB already", rt.job);
        begin_finish(EM_REMOTE_ERR_SAME_OUTPUT, 0);
        return;
    }
    if (!em_remote_port_usb_ready()) {
        LOG_DBG("rtype: job %u: there is no USB host any more", rt.job);
        begin_finish(EM_REMOTE_ERR_NO_USB_HOST, 0);
        return;
    }

    rt.prev_profile = em_remote_port_active_profile();
    seed_pauses();

    LOG_DBG("rtype: job %u: the USB host wanted, the output was Bluetooth profile %u", rt.job,
            rt.prev_profile);

    /* A USB host is there and the output is Bluetooth: Bluetooth is what is preferred. */
    save_marker(EM_REMOTE_RESTORE_BLE);
    rt.restore_transport = EM_REMOTE_RESTORE_BLE;
    em_remote_port_select_transport(false);

    rt.deadline = k_uptime_get() + CONFIG_ZMK_REMOTE_TYPE_CONNECT_TIMEOUT_MS;
    set_phase(PH_CONNECTING);
    run_in(0);
}

static void begin_switch(void) {
    uint8_t target = rt.profile;

    if (rt.target_usb) {
        begin_switch_to_usb();
        return;
    }

    /* Both were checked when the job was accepted, but a confirm wait lies in between. */
    bool from_ble = !em_remote_port_output_is_usb();

    if (from_ble && em_remote_port_active_profile() == target) {
        LOG_DBG("rtype: job %u: profile %u is the output already", rt.job, target);
        begin_finish(EM_REMOTE_ERR_SAME_OUTPUT, 0);
        return;
    }
    if (!em_remote_port_profile_paired(target)) {
        LOG_DBG("rtype: job %u: profile %u is no longer paired", rt.job, target);
        begin_finish(EM_REMOTE_ERR_NOT_PAIRED, 0);
        return;
    }

    if (from_ble && !rt.client_held) {
        /* The client is the host of the selected profile. Once another profile is
         * selected its replies would go astray, so stop taking its requests first, and
         * give a reply that is already on its way the time to leave. */
        LOG_DBG("rtype: job %u: the client is on Bluetooth profile %u", rt.job,
                em_remote_port_active_profile());
        rt.client_held = true;
        /* Locked now, while the client still hears of it, so that nothing locks Studio
         * (its idle timeout would) and sends a notification in the middle of the text. */
        zmk_studio_core_lock();
        em_remote_port_hold_ble_client(true);
        run_in(RT_CLIENT_DRAIN_MS);
        return;
    }

    rt.prev_profile = em_remote_port_active_profile();
    seed_pauses();

    LOG_DBG("rtype: job %u: profile %u wanted, profile %u was selected", rt.job, target,
            rt.prev_profile);

    if (rt.prev_profile != target) {
        /* Set before the call, so that the restore happens even if the call half-works. */
        rt.profile_switched = true;
        int err = em_remote_port_select_profile(target);
        if (err < 0) {
            LOG_ERR("rtype: could not select profile %u (%d)", target, err);
            begin_finish(EM_REMOTE_ERR_INVALID_PROFILE, 0);
            return;
        }
    }

    rt.deadline = k_uptime_get() + CONFIG_ZMK_REMOTE_TYPE_CONNECT_TIMEOUT_MS;
    set_phase(PH_CONNECTING);
    run_in(0);
}

static void poll_connection(int64_t now) {
    uint8_t target = rt.profile;

    if (rt.target_usb) {
        if (em_remote_port_output_is_usb()) {
            LOG_DBG("rtype: job %u: the USB host is the output", rt.job);
            set_phase(PH_SETTLING);
            run_in(CONFIG_ZMK_REMOTE_TYPE_SETTLE_MS);
            return;
        }
    } else if (em_remote_port_profile_ready(target)) {
        /* With the host connected, the output is Bluetooth exactly if Bluetooth was
         * already the preferred transport. If it is not, prefer it, and remember to
         * undo that. */
        bool need_transport = !em_remote_port_output_is_ble(target) &&
                              rt.restore_transport == EM_REMOTE_RESTORE_NONE;

        save_marker(need_transport ? EM_REMOTE_RESTORE_USB : EM_REMOTE_RESTORE_NONE);

        if (need_transport) {
            rt.restore_transport = EM_REMOTE_RESTORE_USB;
            em_remote_port_select_transport(true);
        }

        if (em_remote_port_output_is_ble(target)) {
            /* If the output went by way of USB while the host was away, ZMK has started
             * taking requests over Bluetooth again. */
            if (rt.client_held) {
                em_remote_port_hold_ble_client(true);
            }
            LOG_DBG("rtype: job %u: profile %u is connected and is the output", rt.job, target);
            set_phase(PH_SETTLING);
            run_in(CONFIG_ZMK_REMOTE_TYPE_SETTLE_MS);
            return;
        }
    }

    if (now >= rt.deadline) {
        if (rt.target_usb) {
            LOG_DBG("rtype: job %u: the USB host did not become the output in time", rt.job);
        } else {
            LOG_DBG("rtype: job %u: profile %u did not connect in time", rt.job, target);
        }
        begin_finish(EM_REMOTE_ERR_CONNECT_TIMEOUT, 0);
        return;
    }

    run_in(RT_POLL_MS);
}

static void type_next(int64_t now) {
    uint8_t target = rt.profile;

    /*
     * Looked at around every key. If the host drops off, ZMK falls back to the other
     * transport on its own, and the rest of the text must not be typed into the
     * computer that asked for it.
     */
    /* With no USB host, ZMK keeps a profile as its output when the host is gone, and
     * drops the keys; so for a profile, the host has to be connected as well. */
    bool output_ok =
        rt.target_usb ? em_remote_port_output_is_usb()
                      : (em_remote_port_output_is_ble(target) &&
                         em_remote_port_profile_connected(target));

    if (rt.client_held) {
        em_remote_port_hold_ble_client(true);
    }

    if (rt.key_down || rt.released_early) {
        release_key();
        rt.released_early = false;
        if (!output_ok) {
            LOG_DBG("rtype: job %u: the target is no longer the output", rt.job);
            begin_finish(EM_REMOTE_ERR_OUTPUT_LOST, 0);
            return;
        }

        rt.index++;
        k_mutex_lock(&rt_lock, K_FOREVER);
        rt.typed = rt.index;
        k_mutex_unlock(&rt_lock);

        if (rt.index >= rt.count) {
            begin_finish(EM_REMOTE_OK, RT_FLUSH_MS);
            return;
        }
        run_in(gap_time());
        return;
    }

    if (!output_ok) {
        LOG_DBG("rtype: job %u: the target is no longer the output", rt.job);
        begin_finish(EM_REMOTE_ERR_OUTPUT_LOST, 0);
        return;
    }

    uint32_t step = rt_steps[rt.index];
    raise_zmk_keycode_state_changed_from_encoded(step, true, now);
    rt.key_down = true;
    rt.down_step = step;
    run_in(hold_time());
}

/*
 * ZMK sends a Studio notification to the host of the selected Bluetooth profile. If that
 * is the job's target, which does not listen for it, ZMK tries for more than a second,
 * on the system work queue, where this job runs too. A key that is down for that long
 * repeats on the target. So when a notification is on its way, the key goes up first;
 * the text then merely pauses.
 */
void em_remote_studio_notification_due(void) {
    /* The job's state belongs to the system work queue. Nothing else raises the lock
     * state while a job types: the unlock key and Studio's timers run there too. */
    if (k_current_get() != &k_sys_work_q.thread) {
        return;
    }
    if (rt.phase == PH_TYPING && !rt.target_usb && rt.key_down) {
        LOG_DBG("rtype: job %u: a Studio notification is due, key up before it", rt.job);
        release_key();
        rt.released_early = true;
    }
}

/*
 * For the request handlers, which run on Studio's own thread. ZMK takes requests over
 * Bluetooth again by itself when the output comes back from USB to Bluetooth, which
 * happens in mid-job if a USB host is plugged in and the target was not connected yet;
 * the job puts that right within RT_POLL_MS. A request that slips in during that time
 * waits here until the job is over, so that its reply goes to the client and not to the
 * target.
 */
void em_remote_wait_while_client_held(void) {
    while (rt.client_held) {
        em_remote_port_hold_ble_client(true);
        k_sleep(K_MSEC(RT_POLL_MS));
    }
}

static void rt_work_handler(struct k_work *work) {
    ARG_UNUSED(work);

    k_mutex_lock(&rt_lock, K_FOREVER);
    enum rt_phase phase = rt.phase;
    bool cancel = rt.cancel;
    int64_t due = rt.next_due;
    k_mutex_unlock(&rt_lock);

    int64_t now = k_uptime_get();

    if (phase == PH_IDLE) {
        return;
    }

    /* The last phase is never cut short: it is what lets the final report leave. */
    if (phase != PH_FINISHING && cancel) {
        LOG_DBG("rtype: job %u stopped", rt.job);
        begin_finish(EM_REMOTE_ERR_CANCELLED, (phase == PH_TYPING) ? RT_FLUSH_MS : 0);
        return;
    }

    /* Woken before the current wait was over (a cancel that came too late to matter). */
    if (now < due) {
        k_work_reschedule(&rt_work, K_MSEC(due - now));
        return;
    }

    switch (phase) {
    case PH_WAIT_CONFIRM:
        LOG_DBG("rtype: job %u: the confirm key was not pressed in time", rt.job);
        begin_finish(EM_REMOTE_ERR_NOT_CONFIRMED, 0);
        break;
    case PH_STARTING:
        begin_switch();
        break;
    case PH_CONNECTING:
        poll_connection(now);
        break;
    case PH_SETTLING:
        LOG_DBG("rtype: job %u: typing %u keys", rt.job, rt.count);
        set_phase(PH_TYPING);
        type_next(now);
        break;
    case PH_TYPING:
        type_next(now);
        break;
    case PH_FINISHING:
        complete();
        break;
    default:
        break;
    }
}

/* ---- Typing sessions ------------------------------------------------------------------ */

#if IS_ENABLED(CONFIG_ZMK_REMOTE_TYPE_SESSION)

/*
 * A session is opened by the session key and by nothing else: no request can open one.
 * It closes when the key is pressed again, when its time is up, and when the USB host
 * goes away. It is kept in RAM only, so a reset closes it as well.
 *
 * A job that is under way when the time runs out, or when the USB host goes, was asked
 * for while the session was open, and is typed to its end. The session key is different:
 * it is the way to shut everything at once, so it stops the job too.
 *
 * A session belongs to one host: the one the keyboard was typing on when the key was
 * pressed. ZMK answers Studio only on the output in use, so that host is the only one
 * that can ask for a job, as long as the output stays there. If a request finds the
 * output on another host (the output toggled, another profile selected), the session
 * closes instead of passing to that host.
 */

#define RT_SESSION_MS ((int64_t)CONFIG_ZMK_REMOTE_TYPE_SESSION_TIMEOUT_SEC * MSEC_PER_SEC)

static void session_expiry_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(session_expiry_work, session_expiry_handler);

/* Caller holds rt_lock. Goes by the clock, whether or not the expiry work has run. */
static bool session_is_open(void) {
    return rt.session && (rt.session_ends == 0 || k_uptime_get() < rt.session_ends);
}

/* Caller holds rt_lock. */
static void close_session(const char *why) {
    if (rt.session) {
        rt.session = false;
        rt.session_ends = 0;
        k_work_cancel_delayable(&session_expiry_work);
        LOG_DBG("rtype: session closed: %s", why);
    }
}

/*
 * Caller holds rt_lock, and no job is under way: a job moves the output itself, and
 * puts it back before it ends. Called when a request comes in, which is when it matters
 * whose request it is.
 */
static void close_session_if_output_moved(void) {
    if (!rt.session) {
        return;
    }

    bool usb = em_remote_port_output_is_usb();

    if (usb != rt.session_usb || (!usb && em_remote_port_active_profile() != rt.session_profile)) {
        close_session("the output is on another host now");
    }
}

static void session_expiry_handler(struct k_work *work) {
    ARG_UNUSED(work);

    k_mutex_lock(&rt_lock, K_FOREVER);
    if (rt.session && rt.session_ends != 0) {
        int64_t left = rt.session_ends - k_uptime_get();

        if (left > 0) {
            k_work_reschedule(&session_expiry_work, K_MSEC(left));
        } else {
            close_session("its time is up");
        }
    }
    k_mutex_unlock(&rt_lock);
}

void em_remote_session_key_pressed(void) {
    k_mutex_lock(&rt_lock, K_FOREVER);

    bool under_way = rt.phase == PH_STARTING || rt.phase == PH_CONNECTING ||
                     rt.phase == PH_SETTLING || rt.phase == PH_TYPING;

    if (session_is_open() || under_way) {
        /* Never opens a session while something is being typed: with a job under way
         * the key only ever stops things. */
        close_session("the session key was pressed");
        if (under_way) {
            rt.cancel = true;
            k_work_reschedule(&rt_work, K_NO_WAIT);
        }
    } else {
        rt.session = true;
        rt.session_usb = em_remote_port_output_is_usb();
        rt.session_profile = em_remote_port_active_profile();
        if (RT_SESSION_MS > 0) {
            rt.session_ends = k_uptime_get() + RT_SESSION_MS;
            k_work_reschedule(&session_expiry_work, K_MSEC(RT_SESSION_MS));
            LOG_DBG("rtype: session opened for %d seconds",
                    CONFIG_ZMK_REMOTE_TYPE_SESSION_TIMEOUT_SEC);
        } else {
            rt.session_ends = 0;
            k_work_cancel_delayable(&session_expiry_work);
            LOG_DBG("rtype: session opened, until the session key is pressed again");
        }
    }

    k_mutex_unlock(&rt_lock);
}

void em_remote_usb_host_gone(void) {
    k_mutex_lock(&rt_lock, K_FOREVER);
    close_session("the USB host went away");
    k_mutex_unlock(&rt_lock);
}

#endif /* IS_ENABLED(CONFIG_ZMK_REMOTE_TYPE_SESSION) */

/* ---- Requests ------------------------------------------------------------------------ */

static void stage_expiry_handler(struct k_work *work) {
    ARG_UNUSED(work);

    k_mutex_lock(&rt_lock, K_FOREVER);
    if (rt.phase == PH_IDLE && rt.staged > 0) {
        LOG_DBG("rtype: %u keys were written but never started; erased", rt.staged);
        wipe_steps();
    }
    k_mutex_unlock(&rt_lock);
}

enum em_remote_code em_remote_write(uint32_t offset, const uint32_t *steps, uint16_t count) {
    enum em_remote_code ret = EM_REMOTE_OK;

    k_mutex_lock(&rt_lock, K_FOREVER);

    if (rt.phase != PH_IDLE) {
        ret = EM_REMOTE_ERR_BUSY;
        goto out;
    }

    /* Offset 0 starts over; anything else has to continue what is already held. */
    if (offset != 0 && offset != rt.staged) {
        ret = EM_REMOTE_ERR_BAD_SEQUENCE;
        goto out;
    }
    if (offset + count > RT_MAX_STEPS) {
        ret = EM_REMOTE_ERR_TOO_LONG;
        goto out;
    }
    for (uint16_t i = 0; i < count; i++) {
        if (!em_step_is_valid(steps[i])) {
            ret = EM_REMOTE_ERR_INVALID_STEP;
            goto out;
        }
    }

    if (offset == 0) {
        wipe_steps();
    }
    if (count > 0) {
        memcpy(&rt_steps[offset], steps, 4 * (size_t)count);
    }
    rt.staged = offset + count;
    k_work_reschedule(&stage_expiry_work, K_MSEC(RT_STAGE_KEEP_MS));

out:
    k_mutex_unlock(&rt_lock);
    return ret;
}

static uint16_t delay_or_default(uint32_t requested_ms, uint16_t default_ms) {
    if (requested_ms == 0) {
        return default_ms;
    }
    return (uint16_t)MIN(requested_ms, RT_DELAY_LIMIT_MS);
}

enum em_remote_code em_remote_start(uint32_t target, uint32_t profile, uint32_t step_count,
                                    uint32_t min_delay_ms, uint32_t max_delay_ms, uint32_t *job) {
    enum em_remote_code ret = EM_REMOTE_OK;
    bool to_usb = target == EM_REMOTE_TARGET_USB;

    k_mutex_lock(&rt_lock, K_FOREVER);

    if (rt.phase != PH_IDLE) {
        /* The steps held belong to the job in progress; leave everything alone. */
        k_mutex_unlock(&rt_lock);
        return EM_REMOTE_ERR_BUSY;
    }

    if (step_count == 0 || step_count != rt.staged) {
        ret = EM_REMOTE_ERR_BAD_SEQUENCE;
    } else if (to_usb) {
        /* Typing "elsewhere" on the machine that asks would be typing into the client. */
        if (em_remote_port_output_is_usb()) {
            ret = EM_REMOTE_ERR_SAME_OUTPUT;
        } else if (!em_remote_port_usb_ready()) {
            ret = EM_REMOTE_ERR_NO_USB_HOST;
        }
    } else if (target != EM_REMOTE_TARGET_BLE_PROFILE ||
               profile >= em_remote_port_profile_count()) {
        ret = EM_REMOTE_ERR_INVALID_PROFILE;
    } else if (!em_remote_port_profile_paired((uint8_t)profile)) {
        ret = EM_REMOTE_ERR_NOT_PAIRED;
    } else if (!em_remote_port_output_is_usb() && em_remote_port_active_profile() == profile) {
        /* The output is that profile's host: the client's own machine. */
        ret = EM_REMOTE_ERR_SAME_OUTPUT;
    }

    if (ret != EM_REMOTE_OK) {
        /* A refused text is not kept around for a second try. */
        wipe_steps();
        k_mutex_unlock(&rt_lock);
        return ret;
    }

    k_work_cancel_delayable(&stage_expiry_work);

    rt.job++;
    if (rt.job == 0) {
        rt.job = 1;
    }
    rt.target_usb = to_usb;
    rt.profile = to_usb ? 0 : (uint8_t)profile;
    rt.count = rt.staged;
    rt.typed = 0;
    rt.index = 0;
    rt.cancel = false;
    rt.result = EM_REMOTE_OK;
    rt.min_delay_ms = delay_or_default(min_delay_ms, CONFIG_ZMK_REMOTE_TYPE_MIN_DELAY_MS);
    rt.max_delay_ms = delay_or_default(max_delay_ms, CONFIG_ZMK_REMOTE_TYPE_MAX_DELAY_MS);
    if (rt.max_delay_ms < rt.min_delay_ms) {
        rt.max_delay_ms = rt.min_delay_ms;
    }
    if (job != NULL) {
        *job = rt.job;
    }

#if IS_ENABLED(CONFIG_ZMK_REMOTE_TYPE_SESSION)
    close_session_if_output_moved();
    bool in_session = session_is_open();
#else
    bool in_session = false;
#endif
    bool wait_confirm = IS_ENABLED(CONFIG_ZMK_REMOTE_TYPE_CONFIRM) && !in_session;

    const char *then = wait_confirm ? ", waiting for the confirm key"
                       : in_session ? ", in the open session"
                                    : "";
    if (to_usb) {
        LOG_DBG("rtype: job %u accepted: %u keys for the USB host%s", rt.job, rt.count, then);
    } else {
        LOG_DBG("rtype: job %u accepted: %u keys for profile %u%s", rt.job, rt.count, rt.profile,
                then);
    }

    if (wait_confirm) {
        rt.phase = PH_WAIT_CONFIRM;
        run_in(CONFIG_ZMK_REMOTE_TYPE_CONFIRM_TIMEOUT_MS);
    } else {
        rt.phase = PH_STARTING;
        run_in(RT_START_DELAY_MS);
    }

    k_mutex_unlock(&rt_lock);
    return EM_REMOTE_OK;
}

enum em_remote_code em_remote_cancel(void) {
    k_mutex_lock(&rt_lock, K_FOREVER);
    if (rt.phase == PH_IDLE) {
        wipe_steps();
    } else {
        rt.cancel = true;
        k_work_reschedule(&rt_work, K_NO_WAIT);
    }
    k_mutex_unlock(&rt_lock);
    return EM_REMOTE_OK;
}

void em_remote_get_status(struct em_remote_status *status) {
    k_mutex_lock(&rt_lock, K_FOREVER);

    switch (rt.phase) {
    case PH_WAIT_CONFIRM:
        status->state = EM_REMOTE_STATE_WAITING_CONFIRM;
        break;
    case PH_STARTING:
    case PH_CONNECTING:
    case PH_SETTLING:
        status->state = EM_REMOTE_STATE_CONNECTING;
        break;
    case PH_TYPING:
        status->state = EM_REMOTE_STATE_TYPING;
        break;
    case PH_FINISHING:
        status->state = EM_REMOTE_STATE_RESTORING;
        break;
    case PH_IDLE:
    default:
        status->state = EM_REMOTE_STATE_IDLE;
        break;
    }
    status->job = rt.job;
    status->last_result = rt.result;
    status->target = rt.target_usb ? EM_REMOTE_TARGET_USB : EM_REMOTE_TARGET_BLE_PROFILE;
    status->profile = rt.profile;
    status->steps_total = rt.count;
    status->steps_typed = rt.typed;

    status->session_open = false;
    status->session_remaining_s = 0;
#if IS_ENABLED(CONFIG_ZMK_REMOTE_TYPE_SESSION)
    if (rt.phase == PH_IDLE || rt.phase == PH_WAIT_CONFIRM) {
        close_session_if_output_moved();
    }
    if (rt.session) {
        /* One look at the clock for both, so that they cannot contradict each other. */
        int64_t left = rt.session_ends - k_uptime_get();

        if (rt.session_ends == 0) {
            status->session_open = true;
        } else if (left > 0) {
            status->session_open = true;
            status->session_remaining_s = (uint32_t)((left + MSEC_PER_SEC - 1) / MSEC_PER_SEC);
        }
    }
#endif

    k_mutex_unlock(&rt_lock);
}

void em_remote_confirm_pressed(void) {
    k_mutex_lock(&rt_lock, K_FOREVER);

    switch (rt.phase) {
    case PH_WAIT_CONFIRM:
        LOG_DBG("rtype: job %u confirmed", rt.job);
        rt.phase = PH_STARTING;
        run_in(0);
        break;
    case PH_STARTING:
    case PH_CONNECTING:
    case PH_SETTLING:
    case PH_TYPING:
        /* Pressed again while the job is under way: stop it. */
        rt.cancel = true;
        k_work_reschedule(&rt_work, K_NO_WAIT);
        break;
    default:
        LOG_DBG("rtype: confirm key pressed with nothing waiting for it");
        break;
    }

    k_mutex_unlock(&rt_lock);
}

/* ---- After a reset in mid-job --------------------------------------------------------- */

static uint8_t reset_profile;
static uint8_t reset_restore;

static void reset_restore_handler(struct k_work *work) {
    ARG_UNUSED(work);

    LOG_WRN("rtype: reset during a job; selecting profile %u again%s", reset_profile,
            reset_restore == EM_REMOTE_RESTORE_USB   ? " and USB as the output"
            : reset_restore == EM_REMOTE_RESTORE_BLE ? " and Bluetooth as the output"
                                                     : "");

    if (reset_restore != EM_REMOTE_RESTORE_NONE) {
        em_remote_port_select_transport(reset_restore == EM_REMOTE_RESTORE_BLE);
    }
    if (reset_profile < em_remote_port_profile_count()) {
        em_remote_port_select_profile(reset_profile);
    }
#if IS_ENABLED(CONFIG_SETTINGS)
    /* What was just selected is in storage only after ZMK's delayed save. */
    k_work_reschedule(&marker_remove_work, K_MSEC(RT_MARKER_KEEP_MS));
#endif
}

static K_WORK_DELAYABLE_DEFINE(reset_restore_work, reset_restore_handler);

void em_remote_restore_after_reset(uint8_t profile, uint8_t restore) {
    reset_profile = profile;
    reset_restore = restore;
    k_work_schedule(&reset_restore_work, K_MSEC(RT_RESET_RESTORE_DELAY_MS));
}
