/*
 * Copyright (c) 2026 The zmk-editable-macros contributors
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Remote typing's view of the keyboard's outputs, on a real keyboard: ZMK's public
 * endpoint and Bluetooth profile functions, the same ones the `&out` and `&bt` keys
 * call. Nothing in ZMK is patched.
 */

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/kernel.h>

#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/studio/rpc.h>
#include <zmk/usb.h>

#include <zmk_editable_macros/em_remote.h>

uint8_t em_remote_port_profile_count(void) { return ZMK_BLE_PROFILE_COUNT; }

bool em_remote_port_profile_paired(uint8_t profile) {
    /* zmk_ble_profile_is_open() says "not open" for a profile that does not exist. */
    return profile < ZMK_BLE_PROFILE_COUNT && !zmk_ble_profile_is_open(profile);
}

bool em_remote_port_profile_connected(uint8_t profile) {
    return zmk_ble_profile_is_connected(profile);
}

/*
 * Key reports go out only on an encrypted link, and ZMK drops the ones it cannot send.
 * So "connected" is not enough to start typing: wait until the link is encrypted too.
 */
bool em_remote_port_profile_ready(uint8_t profile) {
    if (!zmk_ble_profile_is_connected(profile)) {
        return false;
    }

    struct bt_conn *conn = bt_conn_lookup_addr_le(BT_ID_DEFAULT, zmk_ble_profile_address(profile));
    if (conn == NULL) {
        return false;
    }

    bool encrypted = bt_conn_get_security(conn) >= BT_SECURITY_L2;
    bt_conn_unref(conn);
    return encrypted;
}

uint8_t em_remote_port_active_profile(void) { return (uint8_t)zmk_ble_active_profile_index(); }

bool em_remote_port_usb_ready(void) { return zmk_usb_is_hid_ready(); }

bool em_remote_port_output_is_usb(void) {
    return zmk_endpoints_selected().transport == ZMK_TRANSPORT_USB;
}

bool em_remote_port_output_is_ble(uint8_t profile) {
    struct zmk_endpoint_instance output = zmk_endpoints_selected();

    return output.transport == ZMK_TRANSPORT_BLE && output.ble.profile_index == profile;
}

int em_remote_port_select_profile(uint8_t profile) { return zmk_ble_prof_select(profile); }

int em_remote_port_select_transport(bool ble) {
    return zmk_endpoints_select_transport(ble ? ZMK_TRANSPORT_BLE : ZMK_TRANSPORT_USB);
}

/*
 * ZMK's Studio transports are entries in a linker section, each with the functions ZMK
 * itself calls to start and stop taking requests when the output changes transport.
 * Stopping the Bluetooth one makes it drop what is written to it. Starting it again is
 * right only if Bluetooth is the transport in use, which is when ZMK has it started.
 */
void em_remote_port_hold_ble_client(bool hold) {
    STRUCT_SECTION_FOREACH(zmk_rpc_transport, transport) {
        if (transport->transport != ZMK_TRANSPORT_BLE) {
            continue;
        }
        if (hold) {
            if (transport->rx_stop != NULL) {
                transport->rx_stop();
            }
        } else if (zmk_endpoints_selected().transport == ZMK_TRANSPORT_BLE &&
                   transport->rx_start != NULL) {
            transport->rx_start();
        }
    }
}
