# ADR-0002 – WinMM callback and MIDIHDR ownership

**Status:** Accepted
**Date:** 2026-08-24
**Owner:** Codex / Implementation Lead
**Review:** User-approved Stage 2 brief

## Context

WinMM owns prepared input/output `MIDIHDR` memory while it is submitted. Requeueing input buffers directly
inside `midiInProc`, as the Stage 1 spike did, would mix driver callback execution with mutable transport
ownership and teardown. Error-path unwinding must never release a buffer still owned by WinMM.

## Decision

The native callback performs bounded event capture and signals a transport-owned worker. It does not call
`midiInAddBuffer`, application code, or Qt. The worker delivers copied data and requeues returned input
headers. Header completion events take priority over droppable short-message events when the queue is full,
while worker control commands take priority over queued traffic so a continuous MIDI flood cannot starve
shutdown. Overflow remains observable.

Input and output headers use deterministic owners with explicit states for allocation, preparation,
submission, return/completion, unprepare, and release. A submitted header cannot be unprepared or destroyed.
Shutdown closes callback acceptance, stops/resets input, drains ownership completions on the worker,
unprepares returned headers, closes handles, and joins the worker. Production code uses no arbitrary sleeps.

The native callback receives a separately owned callback context rather than a raw transport pointer.
Callbacks take a short lease on that context before accessing the implementation. `close()` may deliver
already queued application events while running, but after any `close()` return (success or failure) no
application handler is invoked. Successful `midiInClose`/`midiOutClose` is the native callback-quiescence
boundary. If a native close fails, destruction detaches the context and waits for active leases; the handle,
context, and any driver-referenced `MIDIHDR` storage are then retained until process exit. This bounded
failure quarantine prevents use-after-free even if a driver calls back after the transport is destroyed.

## Alternatives considered

1. Requeue inside the native callback: rejected because it expands callback work and complicates teardown.
2. Let raw `MIDIHDR` storage follow ordinary container lifetime: rejected because error unwinding could free
   native-owned memory.
3. Poll or sleep during shutdown: rejected because timing guesses do not establish ownership.

## Consequences

### Positive

- Native callback work is minimal and independent of Qt/application lifetime.
- Header ownership and failure paths are explicit and unit-testable.
- Reset completions can be drained without accepting new application delivery.
- Drops and late callbacks are diagnosable.

### Negative / risks

- The bounded queue needs observable overflow policy.
- Vendor-driver behavior remains a hardware-dependent regression item; the safe local test uses a WMS-native
  virtual loopback only.
- Stage 3 must add production send and full message processing without weakening these ownership rules.

## Validation

- Fake native-API unit tests cover prepare, submit, completion/return, unprepare, retryable failures, and
  rejection of unprepare while submitted.
- A forced `midiInClose` failure regression verifies that application handlers stay quiescent after the
  failed close, retry can succeed, and a callback after destruction is a safe no-op even when all destructor
  close attempts fail.
- A transport-level injected-native-API regression drives `open()` through input submit failure and proves
  unprepare occurs before the native handle closes; this closes the targeted-review P1 without changing the
  ownership model.
- The production WinMM transport completed 100 open/close cycles over a uniquely named temporary WMS
  loopback with stable handles, zero dropped callback events, and zero callbacks after acceptance closed.
- Stage 1 byte-integrity evidence remains an isolated opt-in regression and is not linked into production.

## Amendment 2026-12-17 – input receiver thread (issue 32)

**Owner:** Claude Code (implementation), independent review by Codex in PR 41.

The decision above let one worker deliver data, run commands and requeue input headers. That worker is
busy for the whole of a long `send()` and inside every application handler. With two 4096-byte headers the
driver ran out of buffers after about 2.6 s at MIDI DIN speed, and WinMM discards incoming SysEx without an
error while no header is queued. The audit in issue 29 (finding P2-1) reproduced this with a fake driver.

Amended decision:

- The native callback still performs only bounded event capture and still calls neither `midiInAddBuffer`
  nor application code. It now records plain data in a preallocated ring under one lock; that lock also
  fixes arrival order. It allocates nothing. A slot is reserved for every header the driver can hold, so a
  header completion is never dropped in favour of short messages; runs of dropped short messages leave one
  ordered marker.
- A dedicated receiver thread, not the worker, reads the ring in order. For a header completion it copies
  the bytes, hands the header back with `midiInAddBuffer` and publishes the ordered stream to the worker.
  The header goes back even when the copy fails; whatever cannot be delivered becomes an ordered loss.
- The worker alone runs handlers and commands, as before.
- `close()` stops requeueing under the lock the receiver holds around `midiInAddBuffer`, then stops and
  resets the device, then waits until every header has been returned **and** the receiver has published
  what it carried, and delivers that before handlers are disabled.
- The pool is 16 headers of 16 KiB. Long data waiting for the worker is bounded (16 MiB).

Requeueing inside the native callback (alternative 1 above) was implemented first in PR 41 and withdrawn
after review: the general `MidiInProc` contract does not rule out a synchronous callback from
`midiInAddBuffer`, and work before the order was fixed let callbacks overtake each other.

Validity: established with an injected fake driver, including callbacks on other threads, a requeue held
inside `midiInAddBuffer`, a failed copy and a header returned after `midiInReset` came back. Behaviour of
real drivers, in particular whether `midiInAddBuffer` may be called from a thread other than the callback
thread while input is running on every driver, is not validated and stays with the owner hardware test
(issue 38).

## Supersedes / superseded by

- None
