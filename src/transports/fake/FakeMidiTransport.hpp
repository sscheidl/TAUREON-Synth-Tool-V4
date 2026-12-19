#pragma once

#include <taureon/transports/IMidiTransport.hpp>

#include <functional>
#include <mutex>

namespace taureon::midi {

class FakeMidiTransport final : public IMidiTransport {
public:
    explicit FakeMidiTransport(MidiBackend backend,
                               std::vector<MidiEndpointDescriptor> endpoints = {});

    [[nodiscard]] MidiBackend backend() const noexcept override;
    [[nodiscard]] MidiTransportCapabilities capabilities() const noexcept override;
    [[nodiscard]] MidiTransportDiagnostics diagnostics() const noexcept override;
    [[nodiscard]] TransportState state() const noexcept override;
    [[nodiscard]] Result<std::vector<MidiEndpointDescriptor>> enumerate() override;
    [[nodiscard]] Result<void> open(const MidiConnectionRequest& request) override;
    [[nodiscard]] Result<void> close() override;
    [[nodiscard]] Result<void> send(const NativeMidiMessage& message) override;
    // With a controlled hook set, the hook decides how the send reacts to its control;
    // without one, the interface's default applies.
    [[nodiscard]] Result<void> send_controlled(const NativeMidiMessage& message,
                                               const MidiSendControl& control) override;
    void set_message_handler(MidiMessageHandler handler) override;
    void set_stream_event_handler(MidiStreamEventHandler handler) override;
    void set_endpoint_change_handler(EndpointChangeHandler handler) override;

    void set_endpoints(std::vector<MidiEndpointDescriptor> endpoints);
    void remove_endpoint(const MidiRouteIdentity& identity);
    void set_send_hook(std::function<Result<void>(const NativeMidiMessage&)> hook);
    void set_controlled_send_hook(
        std::function<Result<void>(const NativeMidiMessage&, const MidiSendControl&)> hook);
    void emit_received(const NativeMidiMessage& message);
    void emit_data_loss(MidiDataLossEvent event);
    void report_dropped_events(std::uint64_t count = 1);

private:
    [[nodiscard]] Result<void> validate_route(
        const MidiRouteIdentity& route, MidiDirection direction,
        const std::vector<MidiEndpointDescriptor>& endpoints) const;

    MidiBackend backend_;
    TransportStateMachine lifecycle_;
    mutable std::mutex mutex_;
    std::vector<MidiEndpointDescriptor> endpoints_;
    MidiConnectionRequest connection_;
    MidiMessageHandler message_handler_;
    MidiStreamEventHandler stream_event_handler_;
    EndpointChangeHandler endpoint_handler_;
    std::function<Result<void>(const NativeMidiMessage&)> send_hook_;
    std::function<Result<void>(const NativeMidiMessage&, const MidiSendControl&)>
        controlled_send_hook_;
    MidiTransportDiagnostics diagnostics_;
    std::uint64_t next_stream_sequence_{};
};

} // namespace taureon::midi
