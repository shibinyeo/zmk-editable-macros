# zmk-editable-macros

A ZMK module that adds macros whose key sequences are stored on the keyboard and can be changed without rebuilding or reflashing firmware. ZMK itself is not modified.

**Status: in use on a TOTEM split keyboard.** Playback, storage and the Studio protocol are tested on a PC and on the keyboard. Typing on a Bluetooth host for a client on USB (below) is in use on the keyboard too; the routes for a client on Bluetooth (typing on the USB host, or on another profile's host) are tested on a PC only so far, and so are typing sessions. Macros are edited with a copy of ZMK Studio that has a macro editor added, or with a small terminal client; both speak the protocol described below. Stock ZMK Studio keeps working with firmware that includes this module, it just does not show the macros' contents.

Built and tested against ZMK v0.3.0 (`edf5c0814f`).

## What it provides

`&emacro <slot>` plays the macro stored in that slot. Each step is one key tap, with or without modifiers, so a slot can hold text or shortcuts. Pressing the same key again while its macro is playing stops it.

| | Default | Kconfig |
|---|---|---|
| Slots | 16 | `CONFIG_ZMK_EDITABLE_MACRO_SLOTS` |
| Steps per macro | 512 | `CONFIG_ZMK_EDITABLE_MACRO_MAX_STEPS` |
| Steps stored in total | 2048 | `CONFIG_ZMK_EDITABLE_MACRO_TOTAL_STEPS` |
| Settings space left free | 4096 bytes | `CONFIG_ZMK_EDITABLE_MACRO_STORAGE_RESERVE` |
| Macros that can wait in line | 4 | `CONFIG_ZMK_EDITABLE_MACRO_QUEUE_SIZE` |

With the defaults the module uses about 36 KB of RAM and 3 KB of flash on an nRF52840.

## Using it

Make the module available to the build, either with `-DZMK_EXTRA_MODULES=<path>` or as a west project in the config's `west.yml`:

```yaml
manifest:
  remotes:
    - name: zmkfirmware
      url-base: https://github.com/zmkfirmware
    - name: shibinyeo
      url-base: https://github.com/shibinyeo
  projects:
    - name: zmk-editable-macros
      remote: shibinyeo
      revision: <commit>
      path: modules/zmk-editable-macros
    # Only for editing over the Studio connection, see below. Same name and path as
    # the project ZMK's own manifest lists, so it replaces that one.
    - name: zmk-studio-messages
      remote: shibinyeo
      revision: <commit>
      path: modules/msgs/zmk-studio-messages
    - name: zmk
      remote: zmkfirmware
      revision: <ZMK commit>
      import: app/west.yml
  self:
    path: config
```

Then in the keymap:

```dts
#include <behaviors/editable_macro.dtsi>

&emacro {
    tap-ms = <5>;   /* how long each key is held */
    wait-ms = <5>;  /* pause between keys */
};

/ {
    keymap {
        compatible = "zmk,keymap";
        default_layer {
            bindings = <&emacro 0 &emacro 1 /* ... */>;
        };
    };
};
```

Including the `.dtsi` is what turns the feature on. Without it nothing from this module is compiled and the firmware is byte-identical to a build without the module. On a split keyboard only the central builds the driver.

`tap-ms` and `wait-ms` default to ZMK's stock macro timing (30 ms and 15 ms).

### Editing over the Studio connection

When the firmware is built with ZMK Studio, the module adds six requests to Studio's `core` subsystem for listing, reading, writing and clearing macros. Two things are needed for that:

- **The `zmk-studio-messages` fork** that defines the requests, in place of the stock one, as in the manifest above. To build with the stock messages instead, set `CONFIG_ZMK_EDITABLE_MACRO_STUDIO_RPC=n`; playback still works.
- **`CONFIG_ZMK_STUDIO_RPC_RX_BUF_SIZE=256`** on the device that runs Studio. ZMK's default is 30 bytes, smaller than a macro write, and ZMK v0.3 drops bytes (USB) or hangs (Bluetooth) when a request does not fit. The build fails with a message if this is missing.

Reading or changing macros needs Studio unlocked, like changing the keymap. Only the request that reports what the keyboard supports is answered while locked.

## Typing on another host

With USB and Bluetooth both in the build, a Studio client can ask the keyboard to type a text on another host than its own:

- **A client on the USB host** can have it typed on the host of a Bluetooth profile. The keyboard waits for a confirm key, selects the profile, waits for that host to connect, types the text with random pauses, and then makes USB the output and the earlier profile the selected one again.
- **A client on a Bluetooth host** can have it typed on the USB host. After the confirm key the keyboard makes USB the output, types, and makes Bluetooth the output again. The profile is not touched.
- **A client on a Bluetooth host** can also have it typed on the host of another profile, with no cable involved. After the confirm key the keyboard locks Studio, stops taking Studio requests over Bluetooth, selects the other profile, waits for that host, types, selects the client's profile again and takes requests again. The transport preference is not touched.

Add the confirm key to the keymap:

```dts
#include <behaviors/remote_type.dtsi>

// in a layer:
&rtype_confirm
```

Pressed while a job waits, it starts the job; pressed while a job runs, it stops it. The feature is built when the keymap has that key, Studio support is on and the messages fork is used.

### Typing sessions

For a run of texts, one key press can stand for all the confirm key presses. Bind a second key:

```dts
&rtype_session
```

Pressed with nothing going on, it opens a typing session. Until the session closes, a job starts a quarter of a second after it is requested, without the confirm key. The session closes:

- when the session key is pressed again, which also stops a job that is typing;
- 30 minutes after the key press that opened it (`CONFIG_ZMK_REMOTE_TYPE_SESSION_TIMEOUT_SEC`; 0 for no time limit);
- when the USB host goes away: the cable pulled, or the host resetting the bus as it does when it restarts;
- when a request finds the keyboard's output on another host than the one it was on when the session was opened (the output toggled, another profile selected): a session belongs to that one host;
- at a reset, since a session is kept in RAM only.

A job that is under way when the time is up, or when the USB host goes, is typed to its end. The confirm key still stops the job that is typing, and leaves the session open. With a job under way and no session, the session key stops the job and opens nothing.

Only the key opens a session; no request can. The status request reports whether one is open and how many seconds it has left. ZMK Studio's lock is not involved: it stays as it is, and so does everything that needs Studio unlocked.

**While a session is open, any program that can talk to the keyboard over the Studio connection can type on the other hosts.** That is the point of it, and the reason for the time limit. Leave `&rtype_session` out of the keymap, or set `CONFIG_ZMK_REMOTE_TYPE_SESSION=n`, and there are no sessions.

| | Default | Kconfig |
|---|---|---|
| Confirm key required | yes | `CONFIG_ZMK_REMOTE_TYPE_CONFIRM` |
| Wait for the confirm key | 30 s | `CONFIG_ZMK_REMOTE_TYPE_CONFIRM_TIMEOUT_MS` |
| Typing sessions | yes, if a key is bound to `&rtype_session` | `CONFIG_ZMK_REMOTE_TYPE_SESSION` |
| A session lasts | 30 min; 0 for no limit | `CONFIG_ZMK_REMOTE_TYPE_SESSION_TIMEOUT_SEC` |
| Wait for the host to connect | 15 s | `CONFIG_ZMK_REMOTE_TYPE_CONNECT_TIMEOUT_MS` |
| Pause after it connects | 500 ms | `CONFIG_ZMK_REMOTE_TYPE_SETTLE_MS` |
| Key held for | 20 to 60 ms | `CONFIG_ZMK_REMOTE_TYPE_TAP_MS` |
| Pause between keys | 40 to 160 ms, about one in sixteen longer | `CONFIG_ZMK_REMOTE_TYPE_MIN_DELAY_MS`, `_MAX_DELAY_MS`; a request can set its own |
| Steps per text | 512 (2 KB of RAM); up to 32768 | `CONFIG_ZMK_REMOTE_TYPE_MAX_STEPS` |

How it behaves:

- **Four requests** on Studio's `core` subsystem, described in `core.proto` in the messages fork: status (which also lists the paired and connected profiles, whether a USB host is connected, which of the two directions the firmware can do, and whether a typing session is open), write steps, start (which names the target), cancel. Steps are the same values macros use.
- **Speed.** Each key gets its own random hold time and its own random pause. On average a keystroke takes the hold time, plus the mean of the shortest and longest pause, plus an eighth of the longest pause for the occasional longer one: 160 ms with the defaults, about 75 words a minute. The status reports the hold time and the default pauses so that a client can show the speed, and a start request can carry its own pauses.
- **A request is refused** if a job is in progress; for a profile, if it does not exist or has no host paired, or if it is where the output already is (the client's own machine); for the USB host, if none is connected, or if USB is the output already (the USB host is then the client's own machine). A refused text is erased.
- **Who may ask.** With the confirm key, the key press is the permission, and the requests work while Studio is locked. A typing session is that permission given ahead by the session key. Without the confirm key (`CONFIG_ZMK_REMOTE_TYPE_CONFIRM=n`) write, start and cancel need Studio unlocked, and there are no sessions.
- **Every end goes through one restore.** Finished, cancelled, the host not connecting in time, or the host no longer being the output: the job releases the key it holds, waits for the last report to leave, makes the earlier transport the preferred one again if it changed that, and selects the earlier profile again if it changed that. The output is checked before and after every key, so when the target drops off (the host disconnects, the cable is pulled) and ZMK falls back to the other transport, the rest of the text is not typed into the client's machine.
- **A reset in mid-job is undone.** Before it changes the preferred transport (for a profile: once the host connects), the job stores a 3-byte marker (`emacro/rt`) with what to put back. At start-up a marker found there is acted on. The marker is removed only after ZMK's own delayed save has stored what the job put back.
- **The text is not kept.** It is held in RAM, never logged, erased when the job ends, and erased after 30 seconds if it was written and not started.
- **ZMK answers Studio only on the output in use**, so while the keyboard types, the client gets no answers. A status request sent over USB in that time is answered once the output is USB again; one sent over Bluetooth is dropped, so a client there asks again until it is answered.
- **From one profile to another, the client is kept out on purpose.** ZMK sends Studio's replies and notifications to the host of the selected profile, whoever asked. The job's target does not listen for them, and ZMK then retries for more than a second on the system work queue, where the job types too: long enough for a key that is down to repeat on the target. So for the time another profile than the client's is selected, the job has ZMK's Bluetooth transport take no requests (it calls the transport's own stop function, as ZMK does when the output leaves Bluetooth), and a request that slips in is answered only when the job is over. Studio is locked before the profile changes, so that its idle timeout has nothing to announce in mid-text. That leaves the Studio unlock key: when the lock state changes while a key of the job is down, the key is released first, and the text merely pauses.
- ZMK is not patched: the job calls the functions the `&bt` and `&out` keys call. ZMK has no function that tells the preferred transport. For a profile, the job changes the preference only if, with the host connected, the output is still not that host. For the USB host, a job is accepted only while a USB host is connected and the output is Bluetooth nevertheless, which is the case exactly when Bluetooth is preferred; that is what the job changes and changes back.

## How it works

- **Steps** are the 32-bit value `&kp` takes as its parameter: modifiers, HID usage page and usage id. Keyboard and consumer pages are accepted.
- **Playback** raises the same key events `&kp` raises, one at a time from a delayable work item. It does not use ZMK's shared 64-item behavior queue, which is what limits stock macros to about 32 taps.
- **Storage** is one Zephyr settings value per slot, `emacro/s/<slot>`: a 20-byte header (version, name length, step count, 16 name bytes) followed by little-endian steps. A save writes storage first and changes the slot only if that succeeds. Loading checks every field, and a record that does not validate leaves its slot empty.
- **Editing while playing** stops the playback; the key that is down is released.

- **The protocol** is described in `core.proto` in the messages fork. A client writes steps to a staging buffer in requests of up to 16, then commits; nothing changes until the commit, and a commit either replaces and stores the whole macro or changes nothing. ZMK has no way for a module to add an RPC subsystem, but it collects handlers from a linker section, so the module registers its handlers on the existing `core` subsystem and ZMK is not patched. Requests contain only varint fields, which keeps them clear of a defect in ZMK v0.3's handling of string and bytes fields.

The module writes flash only through the settings API.

## Recovery build

`CONFIG_ZMK_EDITABLE_MACRO_SETTINGS_IGNORE=y` starts with every slot empty even though macro data is still stored. Stored records are left alone until a slot is saved or cleared.

Firmware without this module ignores the `emacro/` settings keys.

## Testing

The tests use ZMK's snapshot harness on `native_posix_64`, so they run on a PC. From inside the ZMK build container, anywhere in a west workspace with ZMK checked out:

```sh
/path/to/zmk-editable-macros/tests/run.sh              # all tests
/path/to/zmk-editable-macros/tests/run.sh play-512     # one test
```

| Test | What it shows |
|---|---|
| `play-basic`, `play-repeat-key` | Steps play in order as taps; modifiers apply to their own key; consumer keys work |
| `play-512` | A 512-step macro plays completely and in order |
| `cancel-repress` | Pressing the key again stops playback and releases the held key |
| `queue-two-slots`, `interleave-kp` | A second macro waits its turn; normal typing during playback stays balanced |
| `empty-invalid-slot` | Empty and non-existent slots do nothing |
| `commit-during-play` | Saving a playing slot stops it cleanly; the next press plays the new contents |
| `store-validation` | Every kind of invalid write or commit is refused and changes nothing |
| `persist-roundtrip` | What is saved is what loads back, through NVS on simulated flash |
| `persist-corrupt` | Damaged, oversized and foreign records are ignored; valid ones still load |
| `storage-full` | Saves are refused before the settings partition fills; a small save still fits |
| `settings-ignore` | The recovery build starts empty with data still stored |
| `rpc-roundtrip` | A macro written over the Studio protocol reads back identical and plays |
| `rpc-errors` | Every invalid request gets the right refusal and changes nothing; an undecodable request does not break the connection |
| `rpc-locked` | While Studio is locked only the probe is answered; after unlocking, the macro is as it was |
| `rpc-ringwrap` | 241 steps in 30 requests wrap the firmware's receive buffer many times and read back identical |

| `remote-basic` | A text is typed on the chosen profile after the confirm key; the output and the profile are put back |
| `remote-rejects` | Bad sequences, bad steps, too long, no such profile, not paired, busy: each refused with its own code, and nothing is switched |
| `remote-ble-basic` | No cable for the job: with the client's host on Bluetooth profile 0, a text is typed on the host of profile 2, and profile 0 is selected again. A request sent in mid-job is answered after it |
| `remote-ble-drop` | The same with nothing on USB, and the target's host drops off in mid-text: typing stops at once and the client's profile is selected again |
| `remote-ble-rejects` | Over Bluetooth, a job for the client's own profile or for an unpaired one is refused |
| `remote-ble-unlock-key` | The Studio unlock key in mid-text: the key that is down goes up before the notification, and every key is still typed once |
| `remote-timeouts` | No confirm key in time: nothing switched, the text erased. Host not connecting in time: the profile selected back |
| `remote-drop` | The host disconnects in mid-text: typing stops at once and everything is put back |
| `remote-cancel` | The confirm key pressed again stops the job; the held key is released first |
| `remote-confirm-off` | Without a confirm key the requests need Studio unlocked, and the job starts on its own |
| `remote-session-basic` | After the session key a job starts without the confirm key; the status says a session is open and how long it has left, and the job does not close it |
| `remote-session-stop` | In a session the confirm key stops the job and keeps the session; the session key stops the job and closes the session; after that a job waits for the confirm key again |
| `remote-session-timeout` | A session closes when its time is up; a job asked for just before that is typed to its end |
| `remote-session-usb-gone` | The USB host going away closes the session |
| `remote-session-other-host` | A session opened with the output on USB closes when a request finds the output toggled to a Bluetooth host: it does not pass to that host |
| `remote-session-ble` | A client on Bluetooth has two texts in a row typed on another profile's host in one session |
| `remote-prefer-ble`, `remote-same-profile` | Only what the job changed is changed back: the transport preference, the profile, or both |
| `remote-reset-restore` | A marker left by a reset in mid-job puts the output and the profile back at start-up |
| `remote-long` | With the limit raised to 1024, a 600-step text written in 38 requests is typed complete and in order |
| `remote-marker-kept` | The marker outlives the job by ZMK's save delay, and a second job in that time keeps its own marker |
| `remote-usb-basic` | The other direction: with the client's host on Bluetooth, a text is typed on the USB host, and Bluetooth is made the output again |
| `remote-usb-drop` | The USB host goes away in mid-text: typing stops at once, nothing more goes to the Bluetooth host, and a new job for the USB host is refused |
| `remote-usb-rejects` | A job for the USB host is refused while USB is the output |
| `remote-usb-reset-restore` | A marker left by a reset in mid-job makes Bluetooth the preferred transport again |

The `rpc-*` tests run ZMK's real RPC thread, framing, dispatch and locking; only the wire is replaced. Their request frames come from the TypeScript Studio client's own encoder (`tests/rpc/rpc-vectors.mjs gen`), and `tests/rpc/rpc-vectors.mjs decode <test>` decodes the firmware's replies with the same client.

The `remote-*` tests run the real job, requests and settings storage; a `zmk,remote-type-test` node stands in for the keyboard's USB and Bluetooth outputs, since `native_posix_64` has neither. Their request frames are encoded by hand in the same script, because the TypeScript client does not know these requests.

Devicetree-only test aids exist for these tests and for first hardware bring-up. A `zmk,editable-macro-test` node fills slots at start-up and can feed request frames to the RPC thread, and `&emtest` performs store operations from a key press. None of it is built unless a keymap declares it.

## Limits

- Taps only: no holding a key across other keys, no pauses.
- Macros are stored as plain data in the settings partition. ZMK's `settings_reset` firmware erases them along with everything else.
- Macros live on the device that runs the keymap. A dongle and a keyboard half used as central each have their own.
- Typing on another host: taps only, for a US layout on that host. Keys pressed by hand during a job go to that host too. For about a minute after a job (ZMK's save delay), a reset selects the profile and output from before the job, even if they were changed by hand in that minute.
