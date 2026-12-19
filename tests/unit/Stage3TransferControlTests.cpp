#include "TestSupport.hpp"

#include <taureon/core/transfer/TransferEngine.hpp>
#include "transports/fake/FakeMidiTransport.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using namespace taureon;
using Clock = std::chrono::steady_clock;

// Issue #33: timeout, cancellation and progress inside one message.
namespace {

midi::MidiRouteIdentity tx_route() {
    return {midi::MidiBackend::winmm, midi::MidiDirection::output,
            midi::WinmmRouteIdentity{"Stage 3 control TX", 1, 27, 256}};
}

void open(midi::FakeMidiTransport& transport) {
    transport.set_endpoints({{tx_route(), "Stage 3 control TX", midi::MidiProtocol::midi1,
                              {false, true, true, false}, 0, std::nullopt}});
    TAUREON_REQUIRE(transport.open({std::nullopt, tx_route()}));
}

midi::NativeMidiMessage sysex(const std::size_t size) {
    std::vector<std::uint8_t> bytes(size, 0x11);
    bytes.front() = 0xf0;
    bytes.back() = 0xf7;
    return {midi::MidiBackend::winmm, midi::Midi1NativeMessage{std::move(bytes)}, std::nullopt};
}

// A send that takes `duration` unless its stop is requested first, like a long SysEx
// at wire speed. It reports `reported` bytes of progress before it starts waiting.
midi::Result<void> slow_send(const midi::MidiSendControl& control,
                             const std::chrono::milliseconds duration,
                             const std::uint64_t reported = 0) {
    if (reported != 0 && control.on_progress) control.on_progress(reported);
    std::mutex mutex;
    std::condition_variable_any changed;
    std::unique_lock lock(mutex);
    const bool stopped = changed.wait_until(lock, control.stop, Clock::now() + duration,
                                            [] { return false; });
    static_cast<void>(stopped);
    if (control.stop.stop_requested()) {
        return midi::Result<void>::failure({midi::MidiErrorCode::transfer_cancelled,
                                            "fake send stopped", {}, std::nullopt});
    }
    return midi::Result<void>::success();
}

// The audit case G2/6: a timeout shorter than one message ends that message.
void timeout_ends_a_message_that_is_being_sent() {
    midi::FakeMidiTransport transport(midi::MidiBackend::winmm);
    open(transport);
    transport.set_controlled_send_hook(
        [](const auto&, const auto& control) { return slow_send(control, 2s); });
    TAUREON_REQUIRE(transport.capabilities().supports_send_control);

    transfer::TransferEngine engine(transport);
    const auto started = Clock::now();
    TAUREON_REQUIRE(engine.start({sysex(100)}, {0ms, 100ms}));
    const auto result = engine.wait();
    const auto elapsed = Clock::now() - started;
    TAUREON_REQUIRE(result.state == transfer::TransferState::failed);
    TAUREON_REQUIRE(result.error && result.error->code == midi::MidiErrorCode::timeout);
    TAUREON_REQUIRE(elapsed < 300ms);
    TAUREON_REQUIRE(result.progress.messages_accepted == 0);
    TAUREON_REQUIRE(result.progress.bytes_accepted == 0);
    TAUREON_REQUIRE(transport.diagnostics().transmitted_messages == 0);
    TAUREON_REQUIRE(transport.close());
}

void cancellation_ends_a_message_that_is_being_sent() {
    midi::FakeMidiTransport transport(midi::MidiBackend::winmm);
    open(transport);
    std::atomic<bool> sending{false};
    transport.set_controlled_send_hook([&](const auto&, const auto& control) {
        sending = true;
        return slow_send(control, 2s);
    });

    transfer::TransferEngine engine(transport);
    TAUREON_REQUIRE(engine.start({sysex(100)}));
    while (!sending) std::this_thread::sleep_for(1ms);
    const auto requested = Clock::now();
    std::thread canceller([&] { engine.request_cancel(); });
    const auto result = engine.wait();
    canceller.join();
    TAUREON_REQUIRE(Clock::now() - requested < 300ms);
    TAUREON_REQUIRE(result.state == transfer::TransferState::cancelled);
    TAUREON_REQUIRE(result.error &&
                    result.error->code == midi::MidiErrorCode::transfer_cancelled);
    TAUREON_REQUIRE(result.progress.messages_accepted == 0);
    TAUREON_REQUIRE(transport.close());
}

// Progress inside a message is reported, but a partly sent message is never counted.
void partial_progress_is_reported_but_never_accepted() {
    midi::FakeMidiTransport transport(midi::MidiBackend::winmm);
    open(transport);
    transport.set_controlled_send_hook(
        [](const auto&, const auto& control) { return slow_send(control, 2s, 40); });

    std::mutex mutex;
    std::vector<transfer::TransferProgress> seen;
    transfer::TransferEngine engine(transport);
    TAUREON_REQUIRE(engine.start({sysex(100)}, {}, [&](const transfer::TransferProgress& p) {
        {
            std::scoped_lock lock(mutex);
            seen.push_back(p);
        }
        // Cancel from the progress handler, which here runs on the sending thread.
        if (p.current_message_bytes_sent == 40) engine.request_cancel();
    }));
    const auto result = engine.wait();
    TAUREON_REQUIRE(result.state == transfer::TransferState::cancelled);
    TAUREON_REQUIRE(result.progress.messages_accepted == 0);
    TAUREON_REQUIRE(result.progress.bytes_accepted == 0);
    TAUREON_REQUIRE(result.progress.current_message_bytes_sent == 40);
    std::scoped_lock lock(mutex);
    TAUREON_REQUIRE(std::any_of(seen.begin(), seen.end(), [](const auto& p) {
        return p.current_message_bytes_sent == 40 && p.bytes_accepted == 0;
    }));
}

// After a complete message the in-message count is back at zero and the bytes count
// as accepted; pacing options reach the transport unchanged.
void completed_messages_reset_the_in_message_count_and_pass_the_options() {
    midi::FakeMidiTransport transport(midi::MidiBackend::winmm);
    open(transport);
    std::vector<std::pair<std::size_t, std::chrono::milliseconds>> options_seen;
    transport.set_controlled_send_hook([&](const auto& message, const auto& control) {
        options_seen.emplace_back(control.chunk_bytes, control.chunk_delay);
        const auto size = std::get<midi::Midi1NativeMessage>(message.data).bytes.size();
        if (control.on_progress) control.on_progress(size / 2);
        if (control.on_progress) control.on_progress(size);
        return midi::Result<void>::success();
    });

    transfer::TransferEngine engine(transport);
    transfer::TransferOptions options;
    options.chunk_bytes = 64;
    options.chunk_delay = 7ms;
    TAUREON_REQUIRE(engine.start({sysex(100), sysex(200)}, options));
    const auto result = engine.wait();
    TAUREON_REQUIRE(result.state == transfer::TransferState::completed);
    TAUREON_REQUIRE(result.progress.messages_accepted == 2);
    TAUREON_REQUIRE(result.progress.bytes_accepted == 300);
    TAUREON_REQUIRE(result.progress.current_message_bytes_sent == 0);
    TAUREON_REQUIRE(options_seen.size() == 2);
    for (const auto& seen : options_seen) {
        TAUREON_REQUIRE(seen.first == 64 && seen.second == 7ms);
    }
}

// A transport without send control keeps the former behaviour: a stop before the send
// is honoured, a send in progress is not, and the timeout applies between messages.
void a_transport_without_send_control_is_stopped_between_messages() {
    midi::FakeMidiTransport transport(midi::MidiBackend::winmm);
    open(transport);
    TAUREON_REQUIRE(!transport.capabilities().supports_send_control);

    midi::MidiSendControl control;
    std::stop_source source;
    control.stop = source.get_token();
    source.request_stop();
    const auto refused = transport.send_controlled(sysex(10), control);
    TAUREON_REQUIRE(!refused);
    TAUREON_REQUIRE(refused.error().code == midi::MidiErrorCode::transfer_cancelled);
    TAUREON_REQUIRE(transport.diagnostics().transmitted_messages == 0);

    transport.set_send_hook([](const auto&) {
        std::this_thread::sleep_for(150ms);
        return midi::Result<void>::success();
    });
    transfer::TransferEngine engine(transport);
    TAUREON_REQUIRE(engine.start({sysex(10), sysex(10), sysex(10)}, {0ms, 100ms}));
    const auto result = engine.wait();
    TAUREON_REQUIRE(result.state == transfer::TransferState::failed);
    TAUREON_REQUIRE(result.error && result.error->code == midi::MidiErrorCode::timeout);
    TAUREON_REQUIRE(result.progress.messages_accepted == 1);
}

// An error that the transport reports for its own reasons stays that error, even if
// the engine stops afterwards.
void a_transport_failure_is_not_turned_into_a_cancellation() {
    midi::FakeMidiTransport transport(midi::MidiBackend::winmm);
    open(transport);
    transport.set_controlled_send_hook([](const auto&, const auto&) {
        return midi::Result<void>::failure(
            {midi::MidiErrorCode::io_error, "fake driver failed", {}, std::nullopt});
    });
    transfer::TransferEngine engine(transport);
    TAUREON_REQUIRE(engine.start({sysex(10)}, {0ms, 5s}));
    const auto result = engine.wait();
    TAUREON_REQUIRE(result.state == transfer::TransferState::failed);
    TAUREON_REQUIRE(result.error && result.error->code == midi::MidiErrorCode::io_error);
}

} // namespace

int main() {
    return test::run([] {
        timeout_ends_a_message_that_is_being_sent();
        cancellation_ends_a_message_that_is_being_sent();
        partial_progress_is_reported_but_never_accepted();
        completed_messages_reset_the_in_message_count_and_pass_the_options();
        a_transport_without_send_control_is_stopped_between_messages();
        a_transport_failure_is_not_turned_into_a_cancellation();
    });
}
