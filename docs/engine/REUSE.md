# TAUREON MIDI engine reuse (internal)

The generic C++20 engine and its Windows transports are reusable CMake targets.
The core contains MIDI, SysEx, transfer, and `IMidiTransport`; it does not contain
Qt, device profiles, or the product application. WinMM and WMS remain separate,
optional Windows components so a consumer links only what it uses.

This is a shared internal library for the owner's own TAUREON/Synth projects,
not a public SDK or general-purpose MIDI framework. Version `0.5.0` identifies
the installed package; CMake requires an exact package version and consumers
should also pin a source revision. No source or binary compatibility promise is
made across revisions. Every change to an installed header under `include/taureon/`, a
comment included, raises the package version; pull-request CI enforces this with
`tools/CheckEngineHeaderVersion.cmake`, comparing against the default branch so that
stacked pull requests meant to land together can share one new version. The supported build and package route is Windows/MSVC;
other platforms have not been validated. A static-library consumer must use a
compatible MSVC/STL toolchain, C++ runtime and configuration (Debug or Release).
The current repository source is offered under the MIT license in `LICENSE`; historical
restricted test material removed from the current tree is not relicensed.

## Build and consume on Windows

The following commands use PowerShell and create disposable build output below
the repository's `build/` directory:

```powershell
cmake -S . -B build/engine -G "Visual Studio 17 2022" -A x64 `
  -DTAUREON_BUILD_PRODUCT_APP=OFF -DBUILD_TESTING=ON `
  -DCMAKE_INSTALL_PREFIX="$PWD/build/engine-install"
foreach ($configuration in @('Debug', 'Release')) {
  cmake --build build/engine --config $configuration
  ctest --test-dir build/engine -C $configuration --output-on-failure
  cmake --install build/engine --config $configuration
}
cmake -S tests/consumer -B build/consumer -G "Visual Studio 17 2022" -A x64 `
  -DCMAKE_PREFIX_PATH="$PWD/build/engine-install"
foreach ($configuration in @('Debug', 'Release')) {
  cmake --build build/consumer --config $configuration
  ctest --test-dir build/consumer -C $configuration --output-on-failure
}
```

In an independent CMake project:

```cmake
find_package(TaureonMidiEngine 0.5.0 EXACT CONFIG REQUIRED COMPONENTS Core)
target_link_libraries(my_app PRIVATE TaureonMidiEngine::MidiEngine)
```

On Windows, request and link one native transport only when required:

```cmake
find_package(TaureonMidiEngine 0.5.0 EXACT CONFIG REQUIRED COMPONENTS Core WinMM)
target_link_libraries(my_app PRIVATE TaureonMidiEngine::WinmmTransport)

# For a package built with TAUREON_ENABLE_WMS_TRANSPORT=ON:
find_package(TaureonMidiEngine 0.5.0 EXACT CONFIG REQUIRED COMPONENTS Core WMS)
target_link_libraries(my_app PRIVATE TaureonMidiEngine::WmsTransport)
```

`WinMM` is built by default on Windows and can be disabled with
`TAUREON_BUILD_WINMM_TRANSPORT=OFF`. `WMS` is built only when the pinned SDK and
C++/WinRT dependencies have been acquired and `TAUREON_ENABLE_WMS_TRANSPORT` is
enabled. It now targets the [In-box Preview 11 API](../reference/WMS_DEPENDENCIES.md).
The Windows MIDI service must be available; at runtime the transport uses a
Windows-provided API or permitted app-local DLL/PRI files beside the executable
on Windows 11 25H2 or newer. The Tools installation directory is not searched.
The static engine package does not install or redistribute those API files.

Installed headers are under `include/taureon/`, for example
`#include <taureon/core/midi/MidiTypes.hpp>` and
`#include <taureon/transports/IMidiTransport.hpp>`. These are the same physical
public headers used by the repository build; installation no longer generates or
rewrites a second copy. Backend implementation headers and the WinMM test seam
remain private under `src/` and are not installed. Consumers receive the include
path transitively from the linked CMake target.

The standalone consumer is deliberately configured from a separate source tree
against the **installed** package. It compiles all core headers, runs a transfer
with its own transport, and constructs the installed WinMM component without
opening hardware. The WMS consumer is opt-in even when the installed package
contains WMS. Configure it explicitly with
`-DTAUREON_CONSUMER_WITH_WMS=ON`; this builds and links a separate executable to
prove the installed dependency closure without claiming a runtime or hardware
acceptance test:

```powershell
# AcquireWmsDependencies.ps1 verifies the pinned Preview 11 package and WINMD hashes.
.\tools\AcquireWmsDependencies.ps1
cmake -S . -B build/engine-wms -G "Visual Studio 17 2022" -A x64 `
  -DTAUREON_BUILD_PRODUCT_APP=OFF -DBUILD_TESTING=ON `
  -DTAUREON_ENABLE_WMS_TRANSPORT=ON `
  -DCMAKE_INSTALL_PREFIX="$PWD/build/engine-wms-install"
foreach ($configuration in @('Debug', 'Release')) {
  cmake --build build/engine-wms --config $configuration
  cmake --install build/engine-wms --config $configuration
}
cmake -S tests/consumer -B build/consumer-wms -G "Visual Studio 17 2022" -A x64 `
  -DCMAKE_PREFIX_PATH="$PWD/build/engine-wms-install" `
  -DTAUREON_CONSUMER_WITH_WMS=ON
foreach ($configuration in @('Debug', 'Release')) {
  cmake --build build/consumer-wms --config $configuration `
    --target taureon_wms_consumer
}
```

The WMS consumer also offers an explicit read-only API lookup check:
`taureon_wms_consumer.exe --probe-api <expected API DLL path>`. It enumerates
routes, verifies the actual loaded module against that file and reports route
counts and `IsSystemProvided`. It does not open endpoints or send MIDI/SysEx and
is not registered as an ordinary CTest. Run app-local and API-absent checks from
separate processes/folders; keep the matching PRI beside any app-local DLL. A
system-provided API takes precedence, so on such a PC the expected path must be
the system copy rather than an app-local path. `--expect-unavailable` verifies
the API was not loaded and WMS returns `backend_unavailable`; CI uses this on
Windows Server 2022, below the supported OS, even with a local DLL present.

`TransferEngine` is one-shot: create a new instance for each transfer attempt.
Its transport must remain alive until `wait()` and destruction complete. The
owner serializes `start()`, `wait()`, and destruction; cancellation and progress
queries may be made from other threads while the object is alive, and must finish
before destruction. Progress handlers run on the worker
thread, or for progress inside a message on the transport's thread, and may request
cancellation, but may not call `wait()`, destroy the engine, or throw.

The engine sends through `IMidiTransport::send_controlled()` (package 0.4.0). A
transport that reports `supports_send_control` ends a message that is being sent when
the transfer is cancelled or its timeout expires; the transfer then ends as
`cancelled` or `failed(timeout)` and the device may hold part of that message. WinMM
supports it: a stop aborts the long message with `midiOutReset`. With
`TransferOptions::chunk_bytes` set, WinMM sends a SysEx as several long-message
buffers in order, `chunk_delay` apart, and reports `current_message_bytes_sent` after
each; a partly sent message never counts in `bytes_accepted`. WMS supports it too: a
message goes to the service in transmissions, and a stop ends it between two of them;
with `chunk_bytes` the parts are about that size (never splitting a packet),
`chunk_delay` apart, with progress after each. A part the service has taken over is not
recalled. An external transport inherits the interface default: there a stop is
honoured only before a send starts, so a blocking `send()` can still extend `wait()`
beyond the timeout.

A WMS message may exceed the connection's word limit per transmission; the transport
splits it between whole UMP packets and submits the parts in order. If Windows MIDI
Services refuses a part, the rest is not sent and `send()` fails with the refusal and
the number of words earlier parts had handed over; the device may then hold a partial
message, and the transport never resends on its own. Parts are submitted without pacing,
so a large transfer can be refused with `BufferFull` when the service's send buffer
fills. A message that carries an explicit `wms-native-ticks` timestamp must fit one
transmission; a larger one fails with `unsupported_capability` before anything is sent,
because the service orders a scheduled message only within one call. UMP message type
0xA is two words.

## Current capability boundary

- MIDI 1.0 parsing includes polyphonic key pressure (Poly AT), channel pressure,
  pitch bend, channel voice, system common/realtime, and SysEx. Raw bytes remain
  authoritative.
- UMP words can be carried without lossy flattening; generic MIDI 1.0 SysEx
  can be converted to/from UMP SysEx7 byte-exactly.
- SysEx capture reports incomplete, malformed, and known-loss-affected frames; a
  frame is limited to 16 MiB by default; channel and system messages outside a MIDI 1.0
  frame are not reported; a loss without a group taints every UMP group;
  transfer supports ordered submission, pacing, progress, and cancellation.
- MIDI 2.0 Channel Voice semantics, SysEx8, MIDI-CI, and MPE zone/note-state
  interpretation are **not** implemented by this package.
- WMS and WinMM are Windows-specific optional package components. Hardware
  acceptance and WMS runtime deployment remain separate.
- The standalone consumer's custom transport is a compile/link example. It uses
  an explicit external backend and a provider-scoped stable endpoint ID. Route
  resolution remains exact and ambiguity fails closed; it never falls back to
  a display name or an enumeration index. Existing WMS/WinMM serialized strings
  are unchanged. Our own external transports must choose a stable provider ID
  and endpoint ID; no registry or global provider-ID governance is needed.

`IMidiTransport` handlers may run on the transport worker or synchronously on a
caller thread. Never call a control method, destroy the transport, throw, or wait
for its worker from a handler. Replacement/clearing is not a callback join: an
already-copied handler can still run.

A WinMM route that goes away while open, announced by `MIM_CLOSE`/`MOM_CLOSE` without a
`close()` or by a send result that names a removed device (`MMSYSERR_NODRIVER`,
`MIDIERR_NODEVICE`, `MMSYSERR_BADDEVICEID`), is reported once per route as
`selected_route_unavailable` on the endpoint handler. From then on `state()` is `failed`
and every send fails with `transport_disconnected`, including a long message that is out
at that moment; `close()` still works, and a later `open()` starts afresh. The transport
never reopens a route or chooses another one. WinMM reports no other endpoint changes
(no polling), so `supports_endpoint_notifications` stays false.

WMS gives the same guarantee for `close()`: it stops accepting from the
`MessageReceived` handlers and waits for any that is still adding a message, delivers
what was already received, and then returns; no application handler runs after that.
Handlers are tied to the session they were opened for, so a late callback from a closed
connection is never delivered into a later `open()`. Messages waiting for the transport
worker are limited to 4 MiB of UMP words (a 1 MiB SysEx needs about 1.4 MB); beyond that
they are dropped with one ordered `queue_overflow` marker per group and overflow run, and
a message that cannot be read becomes an ordered `backend_reported_loss`.

WMS routes come from an endpoint's function blocks when it declares any, otherwise from
its group terminal blocks; enumeration and the endpoint watcher use the same rule.

WMS watches endpoints with `MidiEndpointDeviceWatcher` for the lifetime of the
transport (`supports_endpoint_notifications` is true). Endpoints that exist when the
watcher starts are not reported; after that the endpoint handler gets `appeared`,
`disappeared` and `metadata_changed` per route (endpoint id, group and direction), and
`selected_route_unavailable` once for each route of an open connection whose endpoint or
group goes away. From then on `state()` is `failed` and sends fail with
`transport_disconnected`; `close()` succeeds even if disconnecting from the vanished
endpoint fails. The transport never reopens a route, also not when its endpoint returns.
Destroying the transport waits until the watcher has stopped (at most five seconds), because
Windows can deliver device events until then. The first WMS transport keeps the process's
multithreaded apartment (MTA) alive until the process ends.

WinMM has the stronger reusable-backend contract documented in its public header:
queued callbacks may be delivered while `close()` is running, but no application
handler is called after `close()` returns, including on a close error. Successful
native close is the WinMM callback-quiescence boundary. If WinMM refuses to close
a handle, destruction first detaches and drains the callback context; storage that
the still-live driver handle may reference is retained until process exit. A late
driver callback then observes a detached context and becomes a no-op instead of
touching the destroyed transport. A WinMM long (SysEx) send returns success only once the
driver reports the message finished; the wait is 5 s plus 640 µs per byte, a reserve
without hardware measurement. On expiry an abort is requested and `send()` fails with
`timeout` — the device may hold a partial message. `send()` blocks its caller for that
whole time. WinMM input does not wait for it: a separate receiver thread copies each
input buffer and returns it to the driver, from a pool of 16 buffers of 16 KiB, so SysEx
that arrives during a long send or behind a slow handler is kept and delivered in arrival
order afterwards. Up to 16 MiB of such data may wait; beyond that, or when a buffer cannot
be copied, the stream carries a loss marker. Handlers still run only on the worker, one at
a time, and the native callback calls no WinMM function (ADR-0002, amendment of
2026-12-17). If long-message submission and its immediate
unprepare both fail, the prepared output header likewise remains transport-owned
for retry during `close()` rather than being destroyed. The owner still serializes
control methods and destruction.

## Next capability work

Do not conflate Poly AT with MPE or MIDI 2.0 per-note expression. Poly AT is a
MIDI 1.0 message addressed by key and channel. MPE uses MIDI 1.0 member channels
for per-note expression; MIDI 2.0 has its own high-resolution Channel Voice and
per-note messages. Extend the generic model with explicit protocol/capability
types and roundtrip/failure tests before exposing conversions or sending new
message classes. No route or protocol should be selected by a guess.

References: [UMP and MIDI 2.0 Protocol v1.1.2](https://midi.org/universal-midi-packet-ump-and-midi-2-0-protocol-specification),
[MPE v1.1](https://midi.org/mpe-midi-polyphonic-expression).
