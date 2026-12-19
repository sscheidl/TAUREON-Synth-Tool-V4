#pragma once

#include <taureon/core/midi/MidiTypes.hpp>
#include <taureon/core/midi/Result.hpp>
#include <taureon/core/midi/TransportState.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stop_token>
#include <vector>

namespace taureon::midi {

struct MidiConnectionRequest {
    std::optional<MidiRouteIdentity> receive_route;
    std::optional<MidiRouteIdentity> transmit_route;
};

struct MidiTransportCapabilities {
    bool supports_input{};
    bool supports_output{};
    bool supports_endpoint_notifications{};
    bool supports_midi1{};
    bool supports_ump{};
    // send_controlled() honours a stop requested while the send is in progress.
    bool supports_send_control{};
};

struct MidiTransportDiagnostics {
    std::uint64_t native_callbacks{};
    std::uint64_t delivered_messages{};
    std::uint64_t transmitted_messages{};
    std::uint64_t dropped_events{};
    std::uint64_t callbacks_after_acceptance_closed{};
    std::uint64_t queue_high_water_mark{};
    // WMS-only evidence; false means not observed or not applicable for this backend.
    bool worker_mta_apartment_observed{};
    // WMS IsSystemProvided observation; unset when activation/query was unavailable.
    // false means not confirmed system-provided, not an exact API version.
    std::optional<bool> wms_api_system_provided;
};

// Control of a single send_controlled() call.
struct MidiSendControl {
    // A stop requested from any thread while the send runs ends it as soon as the backend
    // can; the send then fails with transfer_cancelled, and the device may hold part of
    // the message (for SysEx, without its closing F7).
    std::stop_token stop;
    // When non-zero, a long message is handed to the backend in parts of at most this
    // many bytes, with chunk_delay between parts. Backends that cannot split a message
    // send it whole.
    std::size_t chunk_bytes{};
    std::chrono::milliseconds chunk_delay{};
    // Called with the bytes of this message handed to the driver so far, after each part.
    // It may run on the transport's own thread and follows the handler rules below; it
    // may request the stop.
    std::function<void(std::uint64_t)> on_progress;
};

using MidiMessageHandler = std::function<void(const NativeMidiMessage&)>;
using MidiStreamEventHandler = std::function<void(const MidiStreamEvent&)>;
using EndpointChangeHandler = std::function<void(const EndpointChange&)>;

// Implementer/caller contract (the callback thread is intentionally unspecified):
// - The owner serializes enumerate/open/close/send and destruction; none is called
//   from a handler. No method may race with destruction.
// - A handler may run on a transport worker or synchronously on a caller thread.
//   It must not throw, block on a transport control call, or destroy its transport.
// - Handler replacement is thread-safe against dispatch, but an already copied
//   handler may still run after set_* returns. Clearing a handler is not a join.
// - close() may deliver already-queued events while it runs. This interface does
//   not promise callback quiescence at close() return (a backend may document a
//   stronger guarantee); keep handler-captured state alive until the transport has
//   been safely destroyed.
//   A failed close() is never evidence that native callbacks have stopped.
// - Implementations must publish events in stream sequence order and never call
//   user handlers while holding a lock needed by set_* or control methods.
class IMidiTransport {
public:
    virtual ~IMidiTransport() = default;

    [[nodiscard]] virtual MidiBackend backend() const noexcept = 0;
    [[nodiscard]] virtual MidiTransportCapabilities capabilities() const noexcept = 0;
    [[nodiscard]] virtual MidiTransportDiagnostics diagnostics() const noexcept = 0;
    [[nodiscard]] virtual TransportState state() const noexcept = 0;
    [[nodiscard]] virtual Result<std::vector<MidiEndpointDescriptor>> enumerate() = 0;
    [[nodiscard]] virtual Result<void> open(const MidiConnectionRequest& request) = 0;
    [[nodiscard]] virtual Result<void> close() = 0;
    [[nodiscard]] virtual Result<void> send(const NativeMidiMessage& message) = 0;
    // send() with cancellation, pacing and progress inside one message. It counts as a
    // send for the serialization rules above; only control.stop may be used from another
    // thread while it runs. This default honours a stop requested before the send starts
    // and otherwise calls send(); see capabilities().supports_send_control.
    [[nodiscard]] virtual Result<void> send_controlled(const NativeMidiMessage& message,
                                                       const MidiSendControl& control) {
        if (control.stop.stop_requested()) {
            return Result<void>::failure({MidiErrorCode::transfer_cancelled,
                                          "send cancelled before it started", {},
                                          std::nullopt});
        }
        return send(message);
    }
    virtual void set_message_handler(MidiMessageHandler handler) = 0;
    virtual void set_stream_event_handler(MidiStreamEventHandler handler) = 0;
    virtual void set_endpoint_change_handler(EndpointChangeHandler handler) = 0;
};

} // namespace taureon::midi
