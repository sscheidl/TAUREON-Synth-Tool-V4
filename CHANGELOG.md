# Changelog

All notable TAUREON V4 changes will be documented here.

## [Unreleased]

### Build and CI

- Pull-request CI fails when installed engine headers under `include/taureon/` change
  without a higher `TAUREON_MIDI_ENGINE_VERSION` than on the default branch
  (`tools/CheckEngineHeaderVersion.cmake`, tested by `engine_header_version_check`).

### SysEx files

- Outside Windows, saving a `.syx` file with replacement no longer deletes the existing
  file before moving the new one into place; `rename` replaces it in one step, and the
  temporary file is synced first. Without replacement, a hard link claims the name only
  if it is still free. Windows behaviour is unchanged.

### MIDI engine

- WMS: the endpoint watcher is kept until it reports that it has stopped. It was released
  right after `Stop()`, while Windows could still deliver device events to it, which
  crashed the process in `Windows.Devices.Midi2.dll`.
- WMS: a transport created right after the last one was destroyed no longer fails with
  "Windows MIDI Services API could not be activated". The process's WinRT apartment (MTA)
  now stays alive once a WMS transport has been used. The local test
  `stage2_local_wms_transport_churn` replaces transports in quick succession.
- WinMM: a route that goes away while open (MIM_CLOSE/MOM_CLOSE without `close()`, or
  a send result naming a removed device) is reported once as `selected_route_unavailable`;
  `state()` becomes `failed`, sends fail with `transport_disconnected` (a long message
  that is out ends at once), and a running transfer stops. Nothing is reopened
  automatically. Covered by fake-driver tests; whether real drivers send these messages
  on unplug is not validated.
- Core (package 0.4.0, new header `taureon/core/midi/Ump.hpp`): one UMP packet-size
  table for the capture session and the WMS transport; message type 0xA is two words, as
  the specification says (it was three, so a SysEx7 packet after it was lost).
- `SysExCaptureSession`: a WMS or external loss without a group taints every group (it
  was ignored); complete channel and system messages that arrive outside a MIDI 1.0
  SysEx frame are left out instead of being reported byte by byte as malformed frames,
  while a status byte that breaks a frame is still reported; `open_frames()` and
  `inside_frame()` show the frames still open.
- `SysExStreamParser` and `SysEx7Assembler` limit one frame to 16 MiB by default (a
  constructor argument changes it). A longer frame is reported once as malformed with
  `resource_limit_exceeded` in its issue text, and its rest is skipped.
- WMS supports send control (`supports_send_control`): a stop or the transfer timeout
  ends a message between two transmissions to the service, and `chunk_bytes` /
  `chunk_delay` pace a large message in smaller parts with progress after each. A
  scheduled message stays in one transmission and is not paced.

- Package version 0.4.0: installed headers changed. `IMidiTransport` gains
  `send_controlled()` with `MidiSendControl` (stop token, optional parts and pause,
  progress callback) and `MidiTransportCapabilities::supports_send_control`;
  `TransferOptions` gains `chunk_bytes` and `chunk_delay`; `TransferProgress` gains
  `current_message_bytes_sent`. Existing transports compile unchanged: the new method
  has a default that honours a stop only before the send starts.
- Transfer: cancellation and the timeout now also end a message that is being sent,
  on transports that support it. The timeout is enforced by a watchdog, so a 100 KB
  SysEx no longer runs to its end after the deadline. Progress inside a message is
  reported in bytes; a partly sent message is never counted as accepted.
- WinMM supports send control: a stop aborts the long message with `midiOutReset`,
  and with `chunk_bytes` a SysEx goes out as several long-message buffers in order,
  `chunk_delay` apart (every part, however short, through `midiOutLongMsg`). Pacing is
  off by default. Covered by fake-driver tests; not validated on MIDI hardware.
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
- WMS: a message larger than the connection's limit per transmission (684 words in
  Preview 11, about 2 KB of SysEx) is now handed to Windows MIDI Services in several
  calls, split between whole UMP packets, instead of being rejected whole. The limit is
  read from the connection. The first refused call stops the transfer and `send()`
  fails, naming the refusal (for example `BufferFull`) and how many words earlier calls
  had accepted; accepted is not the same as delivered. The parts are sent without
  pacing, so a large transfer can fail at the service's send buffer. A message with an
  explicit WMS timestamp must fit one transmission and is otherwise rejected before
  anything is sent, because the service keeps packet order only within one call.
- WMS: UMP message type 0xA is validated as the two-word packet the specification
  defines (it was treated as three words), so a packet that follows it is now checked
  at its real boundary, including the route-group check.
- An opt-in local loopback check (`stage3_local_wms_large_sysex`) sends a 64 KiB SysEx
  between two transports. The WMS transport compiles in CI with WMS enabled; it has not
  been run against Windows MIDI Services there, the loopback check has not been run,
  and hardware is not validated.

### Diagnostics

- Exported engine-check results retain structured availability, route counts and
  API source category, while omitting native probe error text that may expose
  machine-specific paths or endpoint identifiers (PR #25).
- The Diagnostics tab has a "Check MIDI engines" button. It lists WMS and WinMM
  routes through fresh transports without opening a port, shows each engine as
  available with route counts or with its error, and reports where the WMS API
  was loaded from (beside the application, Windows, or another location; never
  a path), with a defensive `IsSystemProvided` observation. The result replaces the former fixed
  "not observed" runtime text in the panel and the exported bundle. The check is
  refused while SysEx is being sent or received.

### Windows MIDI Services

- The WMS dependency now targets In-box Preview 11 (`0.99.92-preview.11`),
  whose API interfaces are locked. The package, WINMD and x64 runtime SHA-256
  pins verify reproducible acquisition and app-local deployment. Public artifacts
  continue to exclude the API DLL/PRI pending Go-live distribution conditions.
- Existing CMake caches migrate the former Preview-10 default to Preview 11.
  WMS-enabled configuration rejects stale or modified WINMD metadata in any
  selected dependency root, including explicit custom paths.
- Removed the PR-23 Tools-directory `AddDllDirectory` workaround. Regular WinRT
  activation uses the Windows API first, otherwise the app-local DLL with its
  mandatory PRI. Installing Tools alone no longer supplies TAUREON's API.
- WMS declines activation below Windows 11 25H2; Auto/WinMM fallback and saved
  route identities are preserved. Read-only diagnostics observe `IsSystemProvided`
  defensively without treating it as an exact API version.
- Engine package 0.5.0: `MidiTransportDiagnostics` gains `wms_api_system_provided`
  (installed header changed, so the version rises above 0.4.0).
- Added explicit portable Preview/SystemOnly deployment with hash checks, preview
  notice and narrow stale-file removal. The Preview update stages the complete
  four-file set and rolls back earlier replacements on output failure, preserving
  the previous deployment; recovery backups are retained if rollback itself fails.
  Disabling preview deployment (or WMS) also
  removes old API files on product rebuild. Portable updates must use a new folder
  or run the cleanup helper; the current Microsoft agreement and public release
  prerequisites are documented. No release is published by this change.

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
