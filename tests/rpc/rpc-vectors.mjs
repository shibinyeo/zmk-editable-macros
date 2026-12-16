#!/usr/bin/env node
// Request frames for the RPC tests, and a decoder for their replies.
//
//   node tests/rpc/rpc-vectors.mjs gen                 rewrite tests/rpc-*/frames.dtsi
//   node tests/rpc/rpc-vectors.mjs decode <test-name>  print the replies in that test's
//                                                      snapshot, decoded
//
// Both use the TypeScript Studio client itself (the fork with the macro requests), so
// the tests feed the firmware exactly the bytes Studio would send, and the replies are
// checked with the decoder Studio would use. Build the client first
// (`npm run generate && npm run build` in zmk-studio-ts-client). Its location defaults
// to a sibling directory of this module and can be set with ZMK_STUDIO_TS_CLIENT.

import { register } from "node:module";
import { readFileSync, writeFileSync } from "node:fs";
import { dirname, resolve } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const here = dirname(fileURLToPath(import.meta.url));
const testsDir = resolve(here, "..");
const clientDir = resolve(process.env.ZMK_STUDIO_TS_CLIENT ?? resolve(here, "../../../zmk-studio-ts-client"));

// The client is compiled for bundlers, which Node is not. Two things need help: its
// imports have no file extensions, and it imports the CommonJS protobufjs runtime as if
// it had named exports.
register(
  "data:text/javascript," +
    encodeURIComponent(`
      let anchor;
      export async function initialize(data) { anchor = data.anchor; }
      export async function resolve(specifier, context, next) {
        if (specifier === "protobufjs/minimal") {
          const shim = 'import { createRequire } from "node:module";' +
            'const m = createRequire(' + JSON.stringify(anchor) + ')("protobufjs/minimal");' +
            'export default m; export const Writer = m.Writer, Reader = m.Reader, util = m.util, configure = m.configure;';
          return { url: "data:text/javascript," + encodeURIComponent(shim), shortCircuit: true };
        }
        try { return await next(specifier, context); }
        catch (e) {
          if (e.code !== "ERR_MODULE_NOT_FOUND" && e.code !== "ERR_UNSUPPORTED_DIR_IMPORT") throw e;
          return next(specifier + ".js", context);
        }
      }`),
  { parentURL: import.meta.url, data: { anchor: pathToFileURL(resolve(clientDir, "package.json")).href } }
);

const lib = (name) => import(pathToFileURL(resolve(clientDir, "lib", name)).href);
const { Request, Response } = await lib("studio.js");
const { get_encoder, get_decoder } = await lib("framing.js");
const { macroStatusToJSON } = await lib("core.js");
const { errorConditionsToJSON } = await lib("meta.js");

// ---- Keys ---------------------------------------------------------------------------

const KEYBOARD = 0x07;
const CONSUMER = 0x0c;
const MOD = { LCTL: 0x01, LSFT: 0x02, LALT: 0x04, LGUI: 0x08, RCTL: 0x10, RSFT: 0x20, RALT: 0x40, RGUI: 0x80 };
/** A step: the same number `&kp` takes. */
const key = (usage, mods = 0, page = KEYBOARD) => ((mods << 24) | (page << 16) | usage) >>> 0;
const letter = (c, mods = 0) => key(0x04 + c.toLowerCase().charCodeAt(0) - 97, mods);
const K = {
  ENTER: key(0x28), TAB: key(0x2b), SPACE: key(0x2c), MINUS: key(0x2d), COMMA: key(0x36), F12: key(0x45),
  N1: key(0x1e), VOL_UP: key(0xe9, 0, CONSUMER),
};
const utf8 = (s) => [...new TextEncoder().encode(s)];

// ---- Framing with the client's own encoder --------------------------------------------

function frame(payload) {
  const parts = [];
  get_encoder().transform(payload, { enqueue: (b) => parts.push(...b), error: (e) => { throw new Error(e); } });
  return Uint8Array.from(parts);
}

function unframe(bytes) {
  const out = [];
  const decoder = get_decoder();
  decoder.transform(Uint8Array.from(bytes), { enqueue: (b) => out.push(b), error: (e) => { throw new Error(e); } });
  return out;
}

const core = (body) => ({ core: body });

/** A request the generated code cannot express, written out by hand. */
const raw = (description, coreBytes) => ({ raw: Uint8Array.from(coreBytes), description });

function encodeRequest(requestId, req) {
  if (req.raw) {
    // Request { request_id = 1; core = 3 { <raw bytes> } }. A request id of zero is left
    // out, as the generated encoder leaves it out.
    return Uint8Array.from([...pbUint(1, requestId), ...pbBytes(3, [...req.raw])]);
  }
  return Request.encode({ requestId, ...req }).finish();
}

// ---- Protobuf by hand ---------------------------------------------------------------
//
// For what the generated client cannot express: requests it does not know (remote
// typing, which the Studio application has no use for) and deliberately odd ones.

function varint(value) {
  const out = [];
  let v = value >>> 0;
  do {
    let b = v & 0x7f;
    v >>>= 7;
    if (v) b |= 0x80;
    out.push(b);
  } while (v);
  return out;
}
/** A varint field. Zero is left out, as proto3 does. */
const pbUint = (field, value) => (value ? [...varint(field << 3), ...varint(value)] : []);
const pbBytes = (field, body) => [...varint((field << 3) | 2), ...varint(body.length), ...body];
const pbPacked = (field, values) => (values.length ? pbBytes(field, values.flatMap(varint)) : []);

/** { field number: [values] }; numbers for varints, byte arrays for the rest. */
function pbRead(bytes) {
  const out = {};
  let i = 0;
  const readVarint = () => {
    let shift = 0, value = 0;
    for (;;) {
      const b = bytes[i++];
      value += (b & 0x7f) * 2 ** shift;
      if (!(b & 0x80)) return value;
      shift += 7;
    }
  };
  while (i < bytes.length) {
    const key = readVarint();
    const field = Math.floor(key / 8);
    let value;
    if ((key & 7) === 0) value = readVarint();
    else if ((key & 7) === 2) { const n = readVarint(); value = bytes.slice(i, i + n); i += n; }
    else throw new Error(`unexpected protobuf wire type ${key & 7}`);
    (out[field] ??= []).push(value);
  }
  return out;
}

// ---- Remote typing requests (core 110-113) --------------------------------------------

const rt = {
  status: () => raw("remoteTypeGetStatus", [...varint(110 << 3), 1]),
  write: (offset, steps) =>
    raw(`remoteTypeWrite: offset ${offset}, ${steps.length} steps`, pbBytes(111, [...pbUint(1, offset), ...pbPacked(2, steps)])),
  start: (profile, stepCount, minDelay = 0, maxDelay = 0) =>
    raw(
      `remoteTypeStart: profile ${profile}, ${stepCount} steps` + (minDelay || maxDelay ? `, pauses ${minDelay}-${maxDelay} ms` : ""),
      pbBytes(112, [...pbUint(1, profile), ...pbUint(2, stepCount), ...pbUint(3, minDelay), ...pbUint(4, maxDelay)])
    ),
  /** Target 1: the host on the USB cable. */
  startUsb: (stepCount, minDelay = 0, maxDelay = 0) =>
    raw(
      `remoteTypeStart: the USB host, ${stepCount} steps` + (minDelay || maxDelay ? `, pauses ${minDelay}-${maxDelay} ms` : ""),
      pbBytes(112, [...pbUint(2, stepCount), ...pbUint(3, minDelay), ...pbUint(4, maxDelay), ...pbUint(5, 1)])
    ),
  cancel: () => raw("remoteTypeCancel", [...varint(113 << 3), 1]),
};

const RT_CODES = ["OK", "ERR_BUSY", "ERR_BAD_SEQUENCE", "ERR_TOO_LONG", "ERR_INVALID_STEP", "ERR_INVALID_PROFILE", "ERR_NOT_PAIRED",
  "ERR_NOT_USB", "ERR_NOT_CONFIRMED", "ERR_CANCELLED", "ERR_CONNECT_TIMEOUT", "ERR_OUTPUT_LOST", "ERR_NO_USB_HOST", "ERR_SAME_OUTPUT"];
const RT_STATES = ["IDLE", "WAITING_CONFIRM", "CONNECTING", "TYPING", "RESTORING"];
const RT_REPLIES = { 110: "remoteTypeGetStatus", 111: "remoteTypeWrite", 112: "remoteTypeStart", 113: "remoteTypeCancel" };

/** A remote typing reply as text, or undefined if the core reply is not one. */
function describeRemoteReply(coreBytes) {
  const core = pbRead(coreBytes);
  const field = Object.keys(RT_REPLIES).find((f) => core[f]);
  if (!field) return undefined;
  const m = pbRead(core[field][0]);
  const n = (f) => m[f]?.[0] ?? 0;
  if (field !== "110") {
    return `${RT_REPLIES[field]}: ${RT_CODES[n(1)] ?? n(1)}` + (n(2) ? `, job ${n(2)}` : "");
  }
  const bits = (mask) => "[" + [...Array(n(4)).keys()].filter((p) => mask & (1 << p)).join(" ") + "]";
  return (
    `${RT_REPLIES[field]}: ${RT_STATES[n(14)] ?? n(14)}, job ${n(15)} for ${n(22) === 1 ? "the USB host" : `profile ${n(17)}`}, ${n(19)} of ${n(18)} typed, last result ${RT_CODES[n(16)] ?? n(16)}; ` +
    `output ${n(8) ? "USB" : "not USB"}, USB host ${n(21) ? "connected" : "absent"}, profile ${n(7)} selected, paired ${bits(n(5))}, connected ${bits(n(6))}; routes ${n(23)}; ` +
    `confirm ${n(9) ? `required within ${n(10)} ms` : "not required"}, connect within ${n(11)} ms, pauses ${n(12)}-${n(13)} ms, ` +
    `keys held ${n(20)} ms, up to ${n(2)} steps, ${n(3)} per write, protocol ${n(1)}; ` +
    `session ${n(24) ? (n(25) ? `open, ${n(25)} s left` : "open, no time limit") : "not open"}`
  );
}

// ---- The tests ----------------------------------------------------------------------

// Twenty steps chosen to stress the wire format. Space, Tab and Minus encode to varints
// whose first byte is 0xAC, 0xAB and 0xAD, the three framing bytes, so they must be
// escaped. A right-GUI modifier sets bit 31, the longest varint. One consumer key.
const signature = [
  letter("h", MOD.LSFT), letter("e"), letter("l"), letter("l"), letter("o"), K.COMMA, K.SPACE, K.TAB, K.MINUS,
  K.MINUS, K.SPACE, letter("a", MOD.RGUI), letter("z", MOD.LCTL | MOD.LSFT | MOD.LALT | MOD.LGUI), K.N1, K.VOL_UP, K.F12,
  letter("t"), K.TAB, K.SPACE, K.ENTER,
];

// 241 steps written in 30 requests of 1 to 16 steps each. The requests add up to several
// times the firmware's 256-byte receive buffer, so they wrap it at many different
// offsets.
const wrapSteps = Array.from({ length: 241 }, (_, k) =>
  key(0x04 + (k % 50), k % 5 === 0 ? MOD.RGUI : k % 3 === 0 ? MOD.LSFT : 0)
);
const wrapWrites = [];
for (let offset = 0, i = 0; offset < wrapSteps.length; i++) {
  const n = Math.min((i % 16) + 1, wrapSteps.length - offset);
  wrapWrites.push(core({ macroWrite: { slot: 0, offset, steps: wrapSteps.slice(offset, offset + n) } }));
  offset += n;
}

const TESTS = {
  "rpc-roundtrip": [
    core({ macroGetInfo: true }),
    core({ macroGetSlot: { slot: 1 } }),
    core({ macroWrite: { slot: 1, offset: 0, steps: signature.slice(0, 16) } }),
    core({ macroWrite: { slot: 1, offset: 16, steps: signature.slice(16) } }),
    core({ macroCommit: { slot: 1, stepCount: signature.length, name: utf8("Signature") } }),
    core({ macroGetSlot: { slot: 1 } }),
    core({ macroRead: { slot: 1, offset: 0 } }),
    core({ macroRead: { slot: 1, offset: 16 } }),
    core({ macroRead: { slot: 1, offset: 20 } }),
    core({ macroGetInfo: true }),
  ],

  "rpc-errors": [
    core({ macroClear: { slot: 2 } }),
    core({ macroGetSlot: { slot: 2 } }),
    core({ macroWrite: { slot: 99, offset: 0, steps: [letter("a")] } }),
    core({ macroWrite: { slot: 0, offset: 5, steps: [letter("a")] } }),
    core({ macroWrite: { slot: 0, offset: 0, steps: [letter("a"), letter("b")] } }),
    core({ macroWrite: { slot: 0, offset: 2, steps: [0x00010030] } }),
    core({ macroCommit: { slot: 0, stepCount: 5, name: [] } }),
    core({ macroCommit: { slot: 0, stepCount: 2, name: [0x41, 0x100] } }),
    core({ macroCommit: { slot: 0, stepCount: 2, name: [0x0a] } }),
    core({ macroCommit: { slot: 99, stepCount: 0, name: [] } }),
    core({ macroClear: { slot: 99 } }),
    core({ macroGetSlot: { slot: 99 } }),
    core({ macroRead: { slot: 99, offset: 0 } }),
    core({ macroGetSlot: { slot: 0 } }),
    core({ macroCommit: { slot: 0, stepCount: 2, name: utf8("ok") } }),
    core({ macroGetSlot: { slot: 0 } }),
    // What firmware does with a core request it has no handler for. This is also what
    // firmware without the module answers to the macro_get_info probe.
    raw("core request 150 (unknown) = true", [0xb0, 0x09, 0x01]),
    // One step more than a write may carry. The firmware cannot decode it and sends no
    // reply; the request after it must still be answered.
    core({ macroWrite: { slot: 0, offset: 0, steps: Array(17).fill(letter("a")) } }),
    core({ macroGetInfo: true }),
  ],

  "rpc-locked": [
    core({ macroGetInfo: true }),
    core({ macroGetSlot: { slot: 0 } }),
    core({ macroRead: { slot: 0, offset: 0 } }),
    core({ macroWrite: { slot: 0, offset: 0, steps: [letter("x")] } }),
    core({ macroCommit: { slot: 0, stepCount: 1, name: [] } }),
    core({ macroClear: { slot: 0 } }),
    // The unlock key is pressed here (see the keymap).
    core({ macroGetSlot: { slot: 0 } }),
    core({ macroRead: { slot: 0, offset: 0 } }),
  ],

  "rpc-ringwrap": [
    ...wrapWrites,
    core({ macroCommit: { slot: 0, stepCount: wrapSteps.length, name: utf8("wrap") } }),
    core({ macroGetSlot: { slot: 0 } }),
    ...Array.from({ length: 8 }, (_, i) => core({ macroRead: { slot: 0, offset: i * 32 } })),
    core({ macroGetInfo: true }),
  ],
};

// ---- Remote typing ------------------------------------------------------------------------

// Five keys: a shifted letter, a plain one, a shifted digit, Space (which encodes to a
// framing byte) and Enter.
const hello = [letter("h", MOD.LSFT), letter("i"), key(0x1e, MOD.LSFT), K.SPACE, K.ENTER];
const two = [letter("o"), letter("k")];
const sixteen = Array.from({ length: 16 }, (_, i) => letter("abcdefghijklmnop"[i]));
// 600 steps, more than the default limit of 512: the alphabet over and over, so that the
// order shows in the log.
const long = Array.from({ length: 600 }, (_, i) => letter("abcdefghijklmnopqrstuvwxyz"[i % 26]));
const longWrites = [];
for (let offset = 0; offset < long.length; offset += 16) longWrites.push(rt.write(offset, long.slice(offset, offset + 16)));

Object.assign(TESTS, {
  // interval 400 ms; the confirm key goes down at t=1700 ms (see the keymap)
  "remote-basic": [
    rt.status(),
    rt.write(0, hello),
    rt.start(2, hello.length),
    rt.status(),
    rt.status(),
    rt.status(),
  ],

  // interval 50 ms; no key is pressed
  "remote-rejects": [
    rt.status(),
    rt.start(2, 3), // nothing written
    rt.write(5, [letter("a")]), // does not start at 0
    rt.write(0, [0x00010030]), // not a key
    rt.write(0, [...two, ...two, letter("x")]), // one more than this build's limit of 4
    rt.write(0, two),
    rt.start(2, 5), // not the count that was written; the refusal erases the text
    rt.start(2, 2), // so this has nothing to type
    rt.write(0, two),
    rt.start(7, 2), // no such profile
    rt.write(0, two),
    rt.start(1, 2), // nothing paired there
    rt.write(0, two),
    rt.write(2, two), // continues the sequence
    rt.start(2, 4), // accepted; now waiting for the confirm key
    rt.write(0, two), // busy
    rt.start(2, 4), // busy
    rt.status(),
    rt.cancel(),
    rt.status(),
  ],


  // interval 200 ms; confirm key at t=1500 ms and again at t=1900 ms
  "remote-timeouts": [
    rt.write(0, two),
    rt.start(2, 2), // t=400: waits for a key that is not pressed
    rt.status(),
    rt.status(), // t=800: given up at t=700
    rt.start(2, 2), // the text went with it
    rt.write(0, two),
    rt.start(2, 2), // t=1400: confirmed at t=1500, but the host never connects
    rt.status(),
    rt.status(), // t=1800: given up at t=1750
  ],

  // interval 400 ms; confirm key at t=1000 ms
  "remote-drop": [rt.write(0, sixteen), rt.start(2, 16, 20, 20), rt.status(), rt.status(), rt.status()],

  // interval 400 ms; confirm key at t=1000 ms and again at t=1350 ms
  "remote-cancel": [rt.write(0, sixteen), rt.start(2, 16, 30, 30), rt.status(), rt.status(), rt.status()],

  // interval 200 ms; Studio unlock key at t=700 ms
  "remote-confirm-off": [
    rt.status(),
    rt.write(0, two), // locked
    rt.start(2, 2), // locked
    rt.write(0, two), // t=800
    rt.start(2, 2), // t=1000: starts by itself a quarter of a second later
    rt.status(),
    rt.status(),
    rt.status(),
  ],

  // interval 400 ms; confirm key at t=1000 ms
  "remote-prefer-ble": [rt.write(0, two), rt.start(2, 2), rt.status(), rt.status()],

  // interval 400 ms; confirm key at t=1000 ms
  "remote-same-profile": [rt.write(0, two), rt.start(2, 2), rt.status(), rt.status()],

  // interval 400 ms; confirm key at t=1000 ms and t=2200 ms
  "remote-marker-kept": [
    rt.write(0, two), rt.start(2, 2), rt.status(),
    rt.write(0, two), rt.start(2, 2), rt.status(), rt.status(), rt.status(), rt.status(),
  ],

  // interval 20 ms: 38 writes by t=760 ms, start at t=780 ms; confirm key at t=900 ms
  "remote-long": [...longWrites, rt.start(2, long.length)],

  // interval 400 ms
  "remote-reset-restore": [rt.status(), rt.status(), rt.status(), rt.status()],

  // The other way round: the client's host is on Bluetooth, the text goes to the USB host.
  // interval 400 ms; the confirm key goes down at t=1700 ms
  "remote-usb-basic": [
    rt.status(),
    rt.write(0, hello),
    rt.startUsb(hello.length),
    rt.status(),
    rt.status(),
    rt.status(),
  ],

  // interval 400 ms; confirm key at t=1000 ms; the USB host goes away 150 ms after that
  "remote-usb-drop": [
    rt.write(0, sixteen),
    rt.startUsb(16, 20, 20),
    rt.status(),
    rt.status(),
    rt.write(0, two),
    rt.startUsb(2), // no USB host any more
    rt.status(),
  ],

  // interval 50 ms; the output is USB, so the USB host is the client's own machine
  "remote-usb-rejects": [rt.status(), rt.write(0, two), rt.startUsb(2), rt.status()],

  // interval 400 ms
  "remote-usb-reset-restore": [rt.status(), rt.status(), rt.status(), rt.status()],

  // From one Bluetooth profile to another: the client's host is on profile 0.
  // interval 400 ms; the confirm key goes down at t=1700 ms
  "remote-ble-basic": [
    rt.status(),
    rt.write(0, hello),
    rt.start(2, hello.length),
    rt.status(),
    rt.status(),
    rt.status(),
  ],

  // interval 400 ms; confirm key at t=1000 ms; no USB host; the target's host drops off
  "remote-ble-drop": [rt.write(0, sixteen), rt.start(2, 16, 20, 20), rt.status(), rt.status(), rt.status()],

  // interval 1200 ms; confirm key at t=2600 ms; the Studio unlock key in mid-text
  "remote-ble-unlock-key": [
    rt.write(0, hello),
    rt.start(2, hello.length, 20, 20),
    rt.status(),
    rt.status(),
    rt.status(),
    rt.status(),
  ],

  // interval 50 ms; the client's host is on profile 0
  "remote-ble-rejects": [
    rt.status(),
    rt.write(0, two),
    rt.start(0, 2), // the client's own profile
    rt.write(0, two),
    rt.start(1, 2), // nothing paired there
    rt.status(),
  ],

  // Typing sessions: the session key is pressed at t=250 ms in each of these.
  // interval 500 ms; the confirm key is never pressed
  "remote-session-basic": [
    rt.status(), // a session is open
    rt.write(0, hello),
    rt.start(2, hello.length), // t=1500: starts by itself a quarter of a second later
    rt.status(),
    rt.status(), // finished, and the session is still open
  ],

  // interval 400 ms; confirm key at t=1750 ms, session key again at t=4550 ms
  "remote-session-stop": [
    rt.status(), // a session with no time limit
    rt.write(0, sixteen),
    rt.start(2, 16, 30, 30), // t=1200: job 1, stopped by the confirm key
    rt.write(0, two), // busy
    rt.status(), // t=2000: stopped; the session is still open
    rt.write(0, two),
    rt.start(2, 2, 5, 5), // t=2800: job 2 starts by itself
    rt.status(), // t=3200: typed, and putting things back
    rt.write(0, sixteen),
    rt.start(2, 16, 30, 30), // t=4000: job 3, stopped by the session key
    rt.write(0, two), // busy
    rt.status(), // t=4800: stopped, and the session is closed
    rt.write(0, two),
    rt.start(2, 2), // t=5600: waits for the confirm key, which is not pressed
    rt.status(), // t=6000: dropped at t=5900
  ],

  // interval 400 ms; the session closes by itself at t=1250 ms
  "remote-session-timeout": [
    rt.status(), // one second left
    rt.write(0, sixteen),
    rt.start(2, 16, 40, 40), // t=1200: still in the session
    rt.status(), // t=1600: typing, and the session is closed
    rt.write(0, two), // busy
    rt.start(2, 2), // busy
    rt.status(), // t=2800: typed to the end
    rt.write(0, two),
    rt.start(2, 2), // t=3600: waits for the confirm key, which is not pressed
    rt.status(), // t=4000: dropped at t=3900
  ],

  // interval 500 ms; the client's host is on Bluetooth profile 0
  "remote-session-ble": [
    rt.status(), // a session is open
    rt.write(0, hello),
    rt.start(2, hello.length), // t=1500: job 1 starts by itself
    rt.status(), // sent in mid-job, answered after it
    rt.write(0, two),
    rt.start(2, 2, 5, 5), // t=3000: job 2, in the same session
    rt.status(), // sent in mid-job, answered after it
    rt.status(),
  ],

  // interval 400 ms; the output is toggled to Bluetooth by hand at t=1000 ms
  "remote-session-other-host": [
    rt.status(), // a session is open, for the USB host
    rt.write(0, two),
    rt.start(2, 2), // t=1200: from the host of profile 0; waits for the confirm key
    rt.status(), // t=1600: dropped at t=1500
  ],

  // interval 400 ms; the USB host goes away at t=1000 ms
  "remote-session-usb-gone": [
    rt.status(), // a session is open
    rt.write(0, two),
    rt.start(2, 2), // t=1200: waits for the confirm key, which is not pressed
    rt.status(), // t=1600: dropped at t=1500
  ],
});

const EXPECTED_READBACK = { "rpc-roundtrip": { slot: 1, steps: signature }, "rpc-ringwrap": { slot: 0, steps: wrapSteps } };

// ---- gen -----------------------------------------------------------------------------

const hex = (bytes) => [...bytes].map((b) => b.toString(16).padStart(2, "0")).join(" ");

function describe(req) {
  if (req.raw) return req.description;
  return JSON.stringify(req.core, (k, v) =>
    k === "steps" && v.length > 6 ? `${v.length} steps` : k === "name" && v.length ? `${v.length} bytes` : v
  );
}

function generate() {
  for (const [name, requests] of Object.entries(TESTS)) {
    const frames = requests.map((req, id) => frame(encodeRequest(id, req)));
    const byHand = requests.every((req) => req.raw);
    const lines = [
      "/*",
      ...(byHand
        ? [
            " * Generated by tests/rpc/rpc-vectors.mjs. The TypeScript Studio client does not know",
            " * these requests, so that script encodes them by hand; the framing is the client's.",
            " * Do not edit; change the script and run `gen` again.",
          ]
        : [
            " * Generated by tests/rpc/rpc-vectors.mjs with the TypeScript Studio client's own",
            " * encoder and framing. Do not edit; change the script and run `gen` again.",
          ]),
      " *",
      ...requests.map((req, id) => ` * request ${id}: ${describe(req)}`),
      " */",
      "",
      "&emacro_test {",
      "    rpc-frames = [",
      ...frames.map((f) => `        ${hex(f)}`),
      "    ];",
      "};",
      "",
    ];
    writeFileSync(resolve(testsDir, name, "frames.dtsi"), lines.join("\n"));
    const longest = Math.max(...frames.map((f) => f.length));
    const total = frames.reduce((n, f) => n + f.length, 0);
    console.log(`${name}: ${frames.length} requests, ${total} bytes, longest frame ${longest} bytes`);
  }
}

// ---- decode --------------------------------------------------------------------------

function decodeSnapshot(name) {
  const text = readFileSync(resolve(testsDir, name, "keycode_events.snapshot"), "utf8");
  const replies = [];
  let current = null;
  for (const line of text.split("\n")) {
    let m;
    if ((m = line.match(/^emtest: reply, (\d+) bytes/))) {
      current = { length: Number(m[1]), bytes: [] };
      replies.push(current);
    } else if (current && (m = line.match(/^emtest: {3}([0-9a-f ]+)$/))) {
      current.bytes.push(...m[1].trim().split(" ").map((h) => parseInt(h, 16)));
    } else {
      current = null;
    }
  }

  const readback = [];
  for (const r of replies) {
    if (r.bytes.length !== r.length) throw new Error(`reply says ${r.length} bytes but ${r.bytes.length} were logged`);
    const payloads = unframe(r.bytes);
    if (payloads.length !== 1) throw new Error(`expected one frame per reply, got ${payloads.length}`);
    const msg = Response.decode(payloads[0]);
    if (msg.notification) {
      console.log(`notification: ${JSON.stringify(msg.notification)}`);
      continue;
    }
    const rr = msg.requestResponse;
    let shown;
    const top = pbRead(pbRead(payloads[0])[1][0]);
    const remote = top[3] ? describeRemoteReply(top[3][0]) : undefined;
    if (remote) {
      shown = remote;
    } else if (rr.meta) {
      shown = rr.meta.simpleError !== undefined ? `error ${errorConditionsToJSON(rr.meta.simpleError)}` : "no response";
    } else {
      const c = rr.core;
      const [field] = Object.entries(c).filter(([, v]) => v !== undefined);
      const [kind, value] = field;
      if (value && typeof value === "object" && "status" in value) {
        shown = `${kind}: ${macroStatusToJSON(value.status)}`;
      } else if (kind === "macroRead") {
        if (EXPECTED_READBACK[name]?.slot === value.slot) readback.push(value);
        shown = `${kind}: slot ${value.slot} offset ${value.offset}, ${value.steps.length} steps` +
          (value.steps.length ? ` [${value.steps.slice(0, 4).map((s) => "0x" + s.toString(16)).join(" ")}${value.steps.length > 4 ? " ..." : ""}]` : "");
      } else {
        shown = `${kind}: ${JSON.stringify(value)}`;
      }
    }
    console.log(`reply to request ${rr.requestId}: ${shown}`);
  }

  // Where a test reads a whole macro back, compare it with what was written.
  const expected = EXPECTED_READBACK[name];
  if (expected) {
    const got = [];
    for (const r of readback) for (let i = 0; i < r.steps.length; i++) got[r.offset + i] = r.steps[i];
    const same = got.length === expected.steps.length && got.every((s, i) => s === expected.steps[i]);
    console.log(`read back ${got.length} of ${expected.steps.length} steps from slot ${expected.slot}: ${same ? "IDENTICAL to what was written" : "DIFFERENT from what was written"}`);
    if (!same) process.exitCode = 1;
  }
}

// ---- main ----------------------------------------------------------------------------

const [command, arg] = process.argv.slice(2);
if (command === "gen") {
  generate();
} else if (command === "decode" && arg) {
  decodeSnapshot(arg);
} else {
  console.error("usage: rpc-vectors.mjs gen | decode <test-name>");
  process.exit(2);
}
