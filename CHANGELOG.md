# Changelog

All notable TAUREON V4 changes will be documented here.

## [Unreleased]

### MIDI engine

- WMS routes come from an endpoint's declared function blocks when it has any, and from
  its group terminal blocks otherwise, never from both (Microsoft's guidance). Inactive
  function blocks offer no route, overlapping blocks give one route per group and
  direction, and a function-block route carries the block's name. For MIDI 2.0 devices
  whose function blocks cover fewer groups than their terminal blocks, routes saved for
  the other groups are reported as missing instead of opening a group the device does
  not use.

- WMS: endpoint changes are reported through `MidiEndpointDeviceWatcher`
  (`supports_endpoint_notifications` is now true): `appeared`, `disappeared` and
  `metadata_changed` per route, and `selected_route_unavailable` once when the open
  endpoint or its group goes away. `state()` then reports `failed`, sends fail with
  `transport_disconnected`, and `close()` succeeds. Nothing is reopened automatically.
  The rules are tested without WMS; the watcher itself is compiled in CI but not run
  against Windows MIDI Services.

- WMS receive: the backlog behind a busy worker is limited in bytes (4 MiB of UMP words)
  instead of 1024 messages, so a 1 MiB SysEx is no longer cut off at about 6 KB. An
  overflow is one ordered `queue_overflow` marker per group and overflow run; the run
  ends with the next message of that group that is kept. A message the handler cannot
  read becomes an ordered loss instead of only a counter.
- WMS close: no application handler runs after `close()` returns, and a late callback
  from a closed session is never delivered into a later one. Before, a message accepted
  while `close()` ran could reach the handlers afterwards.
- WMS: the worker thread is now started after all other transport members exist; before,
  it could run while some of them were still being initialised.
- The queue is WinRT-free and tested on every platform; the transport itself is
  compiled with WMS enabled in CI but not run against Windows MIDI Services there.

- WinMM: a long (SysEx) message that the driver does not report as finished in time
  is no longer counted as sent. The wait now grows with the message size (5 s plus
  640 µs per byte, twice MIDI DIN wire time) instead of a fixed 5 s, which had cut off
  messages above about 15 KB on a driver that completes at wire speed. The margin is a
  technical reserve without hardware measurement and does not promise a complete
  transfer. When the wait expires an abort is requested and `send()` fails with
  `timeout`, because the device may have received only part of the message. While the
  driver still holds that message's header, later long sends fail at once; they work
  again after a late completion or after the port is reopened. Covered by fake-driver
  tests; not validated on MIDI hardware.
- WinMM: incoming SysEx no longer depends on the transport worker being free. A
  separate receiver thread copies each input buffer and hands it back to the driver,
  and the pool grew from 2 x 4096 bytes to 16 x 16 KiB, so a blocking long send or a
  slow handler no longer leaves the driver without a buffer (WinMM discards SysEx
  silently in that case). The native callback itself still calls no WinMM function.
  Events keep their arrival order and are delivered once the worker is free. Received
  long data waiting for the worker is limited to 16 MiB; beyond that, and when a buffer
  cannot be copied, the stream carries an ordered loss marker. Covered by fake-driver
  tests; not validated on MIDI hardware.

### Diagnostics

- The Diagnostics tab has a "Check MIDI engines" button. It lists WMS and WinMM
  routes through fresh transports without opening a port, shows each engine as
  available with route counts or with its error, and reports where the WMS API
  was loaded from (beside the application, Windows MIDI Services Tools, Windows,
  or another location; never a path). The result replaces the former fixed
  "not observed" runtime text in the panel and the exported bundle. The check is
  refused while SysEx is being sent or received.

### Windows MIDI Services

- The WMS dependency now targets In-box Preview 11 (`0.99.92-preview.11`),
  whose API interfaces are locked. The package and WINMD SHA-256 pins and default
  dependency directory are updated; installed-Tools/app-local fallback remains
  in use and public artifacts continue to exclude the API DLL/PRI.
- Existing CMake caches migrate the former Preview-10 default to Preview 11.
  WMS-enabled configuration rejects stale or modified WINMD metadata in any
  selected dependency root, including explicit custom paths.
- When no API sits beside the executable, WMS uses the API installed with the
  Windows MIDI Services Tools, so release ZIPs work without redistributing
  Microsoft's preview files. The activation error now names both options.

## [0.1.0-alpha.2] - 2026-10-10

Second experimental Windows x64 preview (GitHub pre-release `v0.1.0-alpha.2`).
Product-path MIDI/SysEx transfer and device restore are still not validated;
Stage 5 remains open.

### Release

- Pushing a `v*` tag now makes Windows CI package the portable build of that
  exact commit with release notes, license texts and SHA-256 sums, and publish
  it as a GitHub pre-release; Microsoft's preview WMS API files are never
  included.

### Connection and WMS

- Auto now tries Windows MIDI Services first and falls back to WinMM when WMS is
  unavailable or lists no routes; it never opens a route automatically. Either
  port field offers the backend choice on a fresh start.
- After a failed connect or disconnect the route selectors and Connect stay
  usable for a retry.
- The WMS backend uses the Windows MIDI Services Developer Preview 9 API
  (`Windows.Devices.Midi2` `0.99.83-devpreview.9`) instead of the RC4 SDK and
  reports missing API activation, Legacy API mode and unreachable service
  separately. The release ZIP does not contain Microsoft's preview API files, so
  WMS works only where that API is provided by Windows or obtained separately;
  WinMM is unaffected.
- `--list-midi wms|winmm` lists routes or the initialization error without
  opening an endpoint.
- Port fields and dropdowns show long route names; the title shows the version
  and build revision.

### MIDI Monitor and SysEx

- Follow latest keeps up with incoming batches and pauses when you scroll up.
- RX/TX and event-type filters with "All event types" and "Notes only" presets;
  split WinMM SysEx chunks stay in the SysEx category and the channel filter
  covers MIDI 2.0 channel-voice messages.
- A manually selected profile can label known CCs; a conservative Waldorf Protein
  profile is included.
- SysEx Transfer shows raw bytes as the main view; the Raw Send prompt is short,
  the exact route stays visible and is rechecked before sending. The SysEx
  Manager tab is hidden.

### Documentation

- Reconciled project status with GitHub: PR-#12 review threads resolved and B-3
  closed, first alpha recorded, Summit fixture absent from all branch tips.

## [0.1.0-alpha.1] - 2026-10-02

First public, experimental Windows x64 preview (GitHub pre-release
`v0.1.0-alpha.1`, built from `bab37a5`). Product-path MIDI/SysEx transfer and
device restore are not yet validated; Stage 5 remains open.

### Release

- Set the product application version to `0.1.0-alpha.1`.
- Portable, unsigned Windows x64 ZIP with app-local Qt and MSVC runtime files,
  device profiles, license notices, and a SHA-256 sums file.
- Added a redacted GUI screenshot to the README and contributor guidance to
  `CONTRIBUTING.md`.

### Stage 5 product GUI

- Qt 6 desktop application with MIDI Monitor, SysEx transfer and file
  inspection, Devices & Profiles, Diagnostics, Settings, and a bounded
  Librarian foundation; the Summit profile supports identification and
  read-only inspection only.
- Product-host lifecycle regression proves receive-active close, successful
  native close, and GUI/WMS apartment ownership for WMS and WinMM.

### MIDI engine package

- Separated the generic MIDI/SysEx/transfer engine from the Qt product host and
  added an installed CMake package with independent Debug/Release verification.
- Assigned the experimental engine package its own version, independent of the
  product application version. Version `0.2.0` makes the one-shot transfer
  lifecycle explicit and rejects a second start after cancellation or completion.
- Version `0.3.0` prefixes installed headers with `taureon/`, adds honest
  provider-scoped external routes with exact persistence/resolution, and states
  the callback/close-lifetime contract for transport implementers.
- `MidiTransportDiagnostics` includes the WMS-only
  `worker_mta_apartment_observed` evidence field.
- Licensed the current repository source under MIT; the previously restricted
  real Summit dump was removed rather than included under that license.
- Replaced the restricted real Summit SysEx test fixture with an artificial
  frame generated only in the build directory; no `.syx` fixture remains tracked
  in the current source tree.

### Project reset

- Established TAUREON V4 as a clean native C++20 / Qt 6 rebuild.
- Separated the new V4 project from the legacy TAUREON repository.
- Reorganized project documentation into product, architecture, process, design, status, stage, and reference areas.
- Defined ChatGPT Classic as Project Manager/Supervisor, Codex as Implementation Lead, Claude Code as Architecture/Review Lead, and the User as Product Owner/Hardware Tester/final decision authority.
- Added the initial clickable GUI workflow mockup as a design-only artifact.
