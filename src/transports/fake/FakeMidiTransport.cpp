#include "FakeMidiTransport.hpp"

#include <taureon/core/midi/RouteResolver.hpp>

#include <algorithm>

namespace taureon::midi {
namespace {

MidiError route_error(const RouteResolutionStatus status) {
    if (status == RouteResolutionStatus::missing) {
        return {MidiErrorCode::endpoint_missing, "route is missing", {}, std::nullopt};
    }
    if (status == RouteResolutionStatus::ambiguous) {
        return {MidiErrorCode::endpoint_ambiguous, "route is ambiguous", {}, std::nullopt};
    }
    return {MidiErrorCode::invalid_route, "route is invalid", {}, std::nullopt};
}

} // namespace

FakeMidiTransport::FakeMidiTransport(const MidiBackend backend,
                                     std::vector<MidiEndpointDescriptor> endpoints)
    : backend_(backend), endpoints_(std::move(endpoints)) {}

MidiBackend FakeMidiTransport::backend() const noexcept { return backend_; }

MidiTransportCapabilities FakeMidiTransport::capabilities() const noexcept {
    std::scoped_lock lock(mutex_);
    return {true, true, true, true, backend_ == MidiBackend::windows_midi_services,
            static_cast<bool>(controlled_send_hook_)};
}

MidiTransportDiagnostics FakeMidiTransport::diagnostics() const noexcept {
    std::scoped_lock lock(mutex_);
    return diagnostics_;
}

TransportState FakeMidiTransport::state() const noexcept { return lifecycle_.state(); }

Result<std::vector<MidiEndpointDescriptor>> FakeMidiTransport::enumerate() {
    std::scoped_lock lock(mutex_);
    return Result<std::vector<MidiEndpointDescriptor>>::success(endpoints_);
}

Result<void> FakeMidiTransport::validate_route(
    const MidiRouteIdentity& route, const MidiDirection direction,
    const std::vector<MidiEndpointDescriptor>& endpoints) const {
    if (route.backend != backend_ || route.direction != direction) {
        return Result<void>::failure(
            {MidiErrorCode::invalid_route, "route backend or direction mismatch", {}, std::nullopt});
    }
    const auto resolution = resolve_route(route, endpoints);
    if (resolution.status != RouteResolutionStatus::exact) {
        return Result<void>::failure(route_error(resolution.status));
    }
    return Result<void>::success();
}

Result<void> FakeMidiTransport::open(const MidiConnectionRequest& request) {
    if (!request.receive_route && !request.transmit_route) {
        return Result<void>::failure(
            {MidiErrorCode::invalid_route, "connection requires an RX or TX route", {}, std::nullopt});
    }
    const auto begun = lifecycle_.begin_open();
    if (!begun) return begun;

    std::vector<MidiEndpointDescriptor> endpoints;
    {
        std::scoped_lock lock(mutex_);
        endpoints = endpoints_;
    }
    if (request.receive_route) {
        const auto result = validate_route(*request.receive_route, MidiDirection::input, endpoints);
        if (!result) {
            lifecycle_.fail();
            return result;
        }
    }
    if (request.transmit_route) {
        const auto result = validate_route(*request.transmit_route, MidiDirection::output, endpoints);
        if (!result) {
            lifecycle_.fail();
            return result;
        }
    }
    {
        std::scoped_lock lock(mutex_);
        connection_ = request;
    }
    const auto completed = lifecycle_.complete_open();
    if (!completed) lifecycle_.fail();
    return completed;
}

Result<void> FakeMidiTransport::close() {
    const auto begun = lifecycle_.begin_close();
    if (!begun) return begun;
    if (lifecycle_.state() == TransportState::closed) return Result<void>::success();
    {
        std::scoped_lock lock(mutex_);
        connection_ = {};
    }
    return lifecycle_.complete_close();
}

Result<void> FakeMidiTransport::send_controlled(const NativeMidiMessage& message,
                                               const MidiSendControl& control) {
    std::function<Result<void>(const NativeMidiMessage&, const MidiSendControl&)> hook;
    MidiMessageHandler handler;
    {
        std::scoped_lock lock(mutex_);
        hook = controlled_send_hook_;
        if (hook) {
            if (lifecycle_.state() != TransportState::open) {
                return Result<void>::failure(
                    {MidiErrorCode::invalid_state, "transport is not open", {}, std::nullopt});
            }
            if (message.backend != backend_) {
                return Result<void>::failure({MidiErrorCode::unsupported_capability,
                                              "message backend mismatch", {}, std::nullopt});
            }
            handler = message_handler_;
        }
    }
    if (!hook) return IMidiTransport::send_controlled(message, control);
    const auto result = hook(message, control);
    if (!result) return result;
    {
        std::scoped_lock lock(mutex_);
        ++diagnostics_.transmitted_messages;
    }
    if (handler) handler(message);
    return Result<void>::success();
}

void FakeMidiTransport::set_controlled_send_hook(
    std::function<Result<void>(const NativeMidiMessage&, const MidiSendControl&)> hook) {
    std::scoped_lock lock(mutex_);
    controlled_send_hook_ = std::move(hook);
}

Result<void> FakeMidiTransport::send(const NativeMidiMessage& message) {
    MidiMessageHandler handler;
    std::function<Result<void>(const NativeMidiMessage&)> hook;
    {
        std::scoped_lock lock(mutex_);
        if (lifecycle_.state() != TransportState::open) {
            return Result<void>::failure(
                {MidiErrorCode::invalid_state, "transport is not open", {}, std::nullopt});
        }
        if (message.backend != backend_) {
            return Result<void>::failure(
                {MidiErrorCode::unsupported_capability, "message backend mismatch", {}, std::nullopt});
        }
        handler = message_handler_;
        hook = send_hook_;
    }
    if (hook) {
        const auto result = hook(message);
        if (!result) return result;
    }
    {
        std::scoped_lock lock(mutex_);
        ++diagnostics_.transmitted_messages;
    }
    if (handler) handler(message);
    return Result<void>::success();
}

void FakeMidiTransport::set_message_handler(MidiMessageHandler handler) {
    std::scoped_lock lock(mutex_);
    message_handler_ = std::move(handler);
}

void FakeMidiTransport::set_stream_event_handler(MidiStreamEventHandler handler) {
    std::scoped_lock lock(mutex_);
    stream_event_handler_ = std::move(handler);
}

void FakeMidiTransport::set_endpoint_change_handler(EndpointChangeHandler handler) {
    std::scoped_lock lock(mutex_);
    endpoint_handler_ = std::move(handler);
}

void FakeMidiTransport::set_endpoints(std::vector<MidiEndpointDescriptor> endpoints) {
    std::scoped_lock lock(mutex_);
    endpoints_ = std::move(endpoints);
}

void FakeMidiTransport::remove_endpoint(const MidiRouteIdentity& identity) {
    EndpointChangeHandler handler;
    bool selected = false;
    {
        std::scoped_lock lock(mutex_);
        endpoints_.erase(std::remove_if(endpoints_.begin(), endpoints_.end(),
                                        [&](const auto& endpoint) {
                                            return endpoint.identity == identity;
                                        }),
                         endpoints_.end());
        selected = (connection_.receive_route && *connection_.receive_route == identity) ||
                   (connection_.transmit_route && *connection_.transmit_route == identity);
        handler = endpoint_handler_;
    }
    if (selected) lifecycle_.fail();
    if (handler) {
        handler({selected ? EndpointChangeKind::selected_route_unavailable :
                            EndpointChangeKind::disappeared,
                 identity, std::nullopt});
    }
}

void FakeMidiTransport::set_send_hook(
    std::function<Result<void>(const NativeMidiMessage&)> hook) {
    std::scoped_lock lock(mutex_);
    send_hook_ = std::move(hook);
}

void FakeMidiTransport::emit_received(const NativeMidiMessage& message) {
    MidiMessageHandler handler;
    MidiStreamEventHandler stream_handler;
    std::uint64_t sequence{};
    {
        std::scoped_lock lock(mutex_);
        handler = message_handler_;
        stream_handler = stream_event_handler_;
        sequence = next_stream_sequence_++;
        ++diagnostics_.native_callbacks;
        ++diagnostics_.delivered_messages;
    }
    if (stream_handler) stream_handler({sequence, message});
    if (handler) handler(message);
}

void FakeMidiTransport::emit_data_loss(MidiDataLossEvent event) {
    MidiStreamEventHandler handler;
    std::uint64_t sequence{};
    {
        std::scoped_lock lock(mutex_);
        handler = stream_event_handler_;
        sequence = next_stream_sequence_++;
        diagnostics_.dropped_events += 1;
    }
    if (handler) handler({sequence, std::move(event)});
}

void FakeMidiTransport::report_dropped_events(const std::uint64_t count) {
    std::scoped_lock lock(mutex_);
    diagnostics_.dropped_events += count;
}

} // namespace taureon::midi
