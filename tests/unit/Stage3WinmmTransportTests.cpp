#include "TestSupport.hpp"

#include <taureon/core/sysex/SysExCaptureSession.hpp>
#include <taureon/core/sysex/SyxFile.hpp>
#include <taureon/transports/winmm/WinmmTransport.hpp>
#include "transports/winmm/WinmmTransportTestAccess.hpp"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace taureon::midi;
using namespace taureon::midi::winmm;

namespace {

using InputCallback = void(CALLBACK*)(HMIDIIN, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR);
using OutputCallback = void(CALLBACK*)(HMIDIOUT, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR);

class RealtimeApi final : public IWinmmTransportApi {
public:
    MMRESULT prepare_input(HMIDIIN handle, MIDIHDR& header) override {
        if (!input_open || handle != input_handle) return MMSYSERR_INVALHANDLE;
        input_headers.push_back(&header);
        return MMSYSERR_NOERROR;
    }

    MMRESULT add_input(HMIDIIN handle, MIDIHDR& header) override {
        if (!input_open || handle != input_handle) return MMSYSERR_INVALHANDLE;
        std::scoped_lock lock(input_mutex);
        if (fail_next_add) {
            fail_next_add = false;
            return MMSYSERR_ERROR;
        }
        if (std::find(submitted_headers.begin(), submitted_headers.end(), &header) ==
            submitted_headers.end()) {
            submitted_headers.push_back(&header);
        }
        input_changed.notify_all();
        return MMSYSERR_NOERROR;
    }

    MMRESULT unprepare_input(HMIDIIN handle, MIDIHDR& header) override {
        events.emplace_back("unprepare-input");
        if (!input_open || handle != input_handle) return MMSYSERR_INVALHANDLE;
        std::scoped_lock lock(input_mutex);
        std::erase(input_headers, &header);
        std::erase(submitted_headers, &header);
        return MMSYSERR_NOERROR;
    }

    MMRESULT prepare_output(HMIDIOUT handle, MIDIHDR&) override {
        events.emplace_back("prepare-output");
        return output_open && handle == output_handle ? MMSYSERR_NOERROR : MMSYSERR_INVALHANDLE;
    }

    MMRESULT send_output(HMIDIOUT handle, MIDIHDR& header) override {
        events.emplace_back("send-output");
        if (!output_open || handle != output_handle) return MMSYSERR_INVALHANDLE;
        if (fail_long_send) return MMSYSERR_ERROR;
        long_messages.emplace_back(
            reinterpret_cast<const std::uint8_t*>(header.lpData),
            reinterpret_cast<const std::uint8_t*>(header.lpData) + header.dwBufferLength);
        {
            // Model a driver that reports MOM_DONE only when the message has left.
            std::scoped_lock lock(pending_long_mutex);
            if (defer_long_completion) {
                pending_long = &header;
                return MMSYSERR_NOERROR;
            }
        }
        reinterpret_cast<OutputCallback>(output_callback)(
            output_handle, MOM_DONE, output_instance, reinterpret_cast<DWORD_PTR>(&header), 0);
        return MMSYSERR_NOERROR;
    }

    MMRESULT unprepare_output(HMIDIOUT handle, MIDIHDR&) override {
        events.emplace_back("unprepare-output");
        if (!output_open || handle != output_handle) return MMSYSERR_INVALHANDLE;
        if (output_unprepare_failures > 0) {
            --output_unprepare_failures;
            return MMSYSERR_ERROR;
        }
        return MMSYSERR_NOERROR;
    }

    UINT input_device_count() const noexcept override { return 1; }
    UINT output_device_count() const noexcept override { return 1; }

    MMRESULT input_device_caps(UINT index, MIDIINCAPSW& capabilities) override {
        if (index != 0) return MMSYSERR_BADDEVICEID;
        capabilities.wMid = 1;
        capabilities.wPid = 30;
        capabilities.vDriverVersion = 256;
        wcscpy_s(capabilities.szPname, L"TAUREON Stage 3 fake input");
        return MMSYSERR_NOERROR;
    }

    MMRESULT output_device_caps(UINT index, MIDIOUTCAPSW& capabilities) override {
        if (index != 0) return MMSYSERR_BADDEVICEID;
        capabilities.wMid = 1;
        capabilities.wPid = 31;
        capabilities.vDriverVersion = 256;
        wcscpy_s(capabilities.szPname, L"TAUREON Stage 3 fake output");
        return MMSYSERR_NOERROR;
    }

    MMRESULT open_input(HMIDIIN& handle, UINT index, DWORD_PTR callback,
                        DWORD_PTR instance) override {
        if (index != 0) return MMSYSERR_BADDEVICEID;
        input_handle = reinterpret_cast<HMIDIIN>(static_cast<std::uintptr_t>(0x3101));
        input_callback = callback;
        input_instance = instance;
        input_open = true;
        handle = input_handle;
        return MMSYSERR_NOERROR;
    }

    MMRESULT start_input(HMIDIIN handle) override {
        return input_open && handle == input_handle ? MMSYSERR_NOERROR : MMSYSERR_INVALHANDLE;
    }

    MMRESULT stop_input(HMIDIIN handle) override {
        return input_open && handle == input_handle ? MMSYSERR_NOERROR : MMSYSERR_INVALHANDLE;
    }

    MMRESULT reset_input(HMIDIIN handle) override {
        if (!input_open || handle != input_handle) return MMSYSERR_INVALHANDLE;
        std::vector<MIDIHDR*> submitted;
        {
            std::scoped_lock lock(input_mutex);
            submitted = submitted_headers;
            submitted_headers.clear();
        }
        for (auto* header : submitted) {
            header->dwBytesRecorded = 0;
            reinterpret_cast<InputCallback>(input_callback)(
                input_handle, MIM_LONGDATA, input_instance,
                reinterpret_cast<DWORD_PTR>(header), 0);
        }
        return MMSYSERR_NOERROR;
    }

    MMRESULT close_input(HMIDIIN handle) override {
        events.emplace_back("close-input");
        if (!input_open || handle != input_handle) return MMSYSERR_INVALHANDLE;
        if (input_close_failures > 0) {
            --input_close_failures;
            return MMSYSERR_ERROR;
        }
        input_open = false;
        return MMSYSERR_NOERROR;
    }

    MMRESULT open_output(HMIDIOUT& handle, UINT index, DWORD_PTR callback,
                         DWORD_PTR instance) override {
        if (index != 0) return MMSYSERR_BADDEVICEID;
        output_handle = reinterpret_cast<HMIDIOUT>(static_cast<std::uintptr_t>(0x3102));
        output_callback = callback;
        output_instance = instance;
        output_open = true;
        handle = output_handle;
        return MMSYSERR_NOERROR;
    }

    MMRESULT send_short(HMIDIOUT handle, DWORD message) override {
        if (!output_open || handle != output_handle) return MMSYSERR_INVALHANDLE;
        if (fail_short_send) return MMSYSERR_ERROR;
        {
            std::unique_lock lock(block_mutex);
            if (block_next_short) {
                short_send_blocked = true;
                block_changed.notify_all();
                block_changed.wait(lock, [&] { return release_short_send; });
                block_next_short = false;
                short_send_blocked = false;
                release_short_send = false;
            }
        }
        short_messages.push_back(message);
        return MMSYSERR_NOERROR;
    }

    MMRESULT reset_output(HMIDIOUT handle) override {
        events.emplace_back("reset-output");
        if (!output_open || handle != output_handle) return MMSYSERR_INVALHANDLE;
        if (fail_output_reset) return MMSYSERR_ERROR;
        // midiOutReset hands a pending long buffer back as done although it was aborted.
        if (reset_returns_pending_long) complete_pending_long();
        return MMSYSERR_NOERROR;
    }

    WinmmInputPool input_pool() const noexcept override { return pool; }

    std::size_t submitted_input_count() {
        std::scoped_lock lock(input_mutex);
        return submitted_headers.size();
    }

    WinmmLongSendTiming long_send_timing() const noexcept override {
        return {long_send_base, long_send_per_byte};
    }

    void complete_pending_long() {
        MIDIHDR* header{};
        {
            std::scoped_lock lock(pending_long_mutex);
            header = pending_long;
            pending_long = nullptr;
        }
        if (header == nullptr) return;
        reinterpret_cast<OutputCallback>(output_callback)(
            output_handle, MOM_DONE, output_instance, reinterpret_cast<DWORD_PTR>(header), 0);
    }

    void defer_long_completions(const bool enabled) {
        std::scoped_lock lock(pending_long_mutex);
        defer_long_completion = enabled;
    }

    bool wait_until_long_is_pending() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            {
                std::scoped_lock lock(pending_long_mutex);
                if (pending_long != nullptr) return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    MMRESULT close_output(HMIDIOUT handle) override {
        events.emplace_back("close-output");
        if (!output_open || handle != output_handle) return MMSYSERR_INVALHANDLE;
        output_open = false;
        return MMSYSERR_NOERROR;
    }

    void emit_short(const DWORD message, const DWORD timestamp) {
        reinterpret_cast<InputCallback>(input_callback)(input_handle, MIM_DATA, input_instance,
                                                        message, timestamp);
    }

    void emit_short_error(const DWORD message, const DWORD timestamp) {
        reinterpret_cast<InputCallback>(input_callback)(input_handle, MIM_ERROR, input_instance,
                                                        message, timestamp);
    }

    void emit_long(const std::vector<std::uint8_t>& bytes, const UINT message = MIM_LONGDATA,
                   const DWORD timestamp = 0) {
        MIDIHDR* header{};
        {
            std::unique_lock lock(input_mutex);
            TAUREON_REQUIRE(input_changed.wait_for(
                lock, std::chrono::seconds(1), [&] { return !submitted_headers.empty(); }));
            header = submitted_headers.front();
            submitted_headers.erase(submitted_headers.begin());
        }
        TAUREON_REQUIRE(bytes.size() <= header->dwBufferLength);
        std::copy(bytes.begin(), bytes.end(), reinterpret_cast<std::uint8_t*>(header->lpData));
        header->dwBytesRecorded = static_cast<DWORD>(bytes.size());
        reinterpret_cast<InputCallback>(input_callback)(
            input_handle, message, input_instance, reinterpret_cast<DWORD_PTR>(header), timestamp);
    }

    void block_one_short_send() {
        std::scoped_lock lock(block_mutex);
        block_next_short = true;
    }

    void fail_one_input_requeue() {
        std::scoped_lock lock(input_mutex);
        fail_next_add = true;
    }

    bool wait_until_short_send_is_blocked() {
        std::unique_lock lock(block_mutex);
        return block_changed.wait_for(lock, std::chrono::seconds(1),
                                      [&] { return short_send_blocked; });
    }

    void release_blocked_short_send() {
        {
            std::scoped_lock lock(block_mutex);
            release_short_send = true;
        }
        block_changed.notify_all();
    }

    HMIDIIN input_handle{};
    HMIDIOUT output_handle{};
    DWORD_PTR input_callback{};
    DWORD_PTR input_instance{};
    DWORD_PTR output_callback{};
    DWORD_PTR output_instance{};
    bool input_open{};
    bool output_open{};
    bool fail_short_send{};
    bool fail_long_send{};
    bool fail_output_reset{};
    WinmmInputPool pool{};
    bool reset_returns_pending_long{true};
    std::chrono::milliseconds long_send_base{5000};
    std::chrono::microseconds long_send_per_byte{640};
    std::mutex pending_long_mutex;
    bool defer_long_completion{};
    MIDIHDR* pending_long{};
    int output_unprepare_failures{};
    bool fail_next_add{};
    int input_close_failures{};
    std::vector<MIDIHDR*> input_headers;
    std::vector<MIDIHDR*> submitted_headers;
    std::vector<DWORD> short_messages;
    std::vector<std::vector<std::uint8_t>> long_messages;
    std::vector<std::string> events;
    std::mutex input_mutex;
    std::condition_variable input_changed;
    std::mutex block_mutex;
    std::condition_variable block_changed;
    bool block_next_short{};
    bool short_send_blocked{};
    bool release_short_send{};
};

class CaptureRecorder {
public:
    void consume(const MidiStreamEvent& event) {
        auto completed = capture_.consume(event);
        {
            std::scoped_lock lock(mutex_);
            ++event_count_;
            if (const auto* loss = std::get_if<MidiDataLossEvent>(&event.payload)) {
                losses_.push_back(*loss);
            }
            frames_.insert(frames_.end(), completed.begin(), completed.end());
        }
        changed_.notify_all();
    }

    bool wait_for_events(const std::size_t count) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, std::chrono::seconds(2),
                                 [&] { return event_count_ >= count; });
    }

    bool wait_for_frames(const std::size_t count) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, std::chrono::seconds(2),
                                 [&] { return frames_.size() >= count; });
    }

    bool wait_for_losses(const std::size_t count) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, std::chrono::seconds(2),
                                 [&] { return losses_.size() >= count; });
    }

    void finish() {
        auto remaining = capture_.finish();
        std::scoped_lock lock(mutex_);
        frames_.insert(frames_.end(), remaining.begin(), remaining.end());
    }

    std::vector<taureon::sysex::SysExFrame> frames() const {
        std::scoped_lock lock(mutex_);
        return frames_;
    }

    std::vector<MidiDataLossEvent> losses() const {
        std::scoped_lock lock(mutex_);
        return losses_;
    }

private:
    taureon::sysex::SysExCaptureSession capture_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::size_t event_count_{};
    std::vector<taureon::sysex::SysExFrame> frames_;
    std::vector<MidiDataLossEvent> losses_;
};

MidiConnectionRequest both_routes(const std::vector<MidiEndpointDescriptor>& endpoints) {
    return {endpoints[0].identity, endpoints[1].identity};
}

void realtime_send_receive_and_owned_completion() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport_owner = WinmmTransportTestAccess::create(api);
    auto& transport = *transport_owner;
    const auto endpoints = transport.enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(endpoints.value().size() == 2);

    std::mutex received_mutex;
    std::condition_variable received_changed;
    std::vector<NativeMidiMessage> received;
    transport.set_message_handler([&](const NativeMidiMessage& message) {
        {
            std::scoped_lock lock(received_mutex);
            received.push_back(message);
        }
        received_changed.notify_all();
    });

    TAUREON_REQUIRE(transport.open(
        {endpoints.value()[0].identity, endpoints.value()[1].identity}));

    api->emit_short(0x00643C90u, 1234);
    {
        std::unique_lock lock(received_mutex);
        TAUREON_REQUIRE(received_changed.wait_for(
            lock, std::chrono::seconds(1), [&] { return !received.empty(); }));
    }
    TAUREON_REQUIRE(received.front().backend == MidiBackend::winmm);
    TAUREON_REQUIRE(std::get<Midi1NativeMessage>(received.front().data).bytes ==
                    std::vector<std::uint8_t>({0x90, 0x3C, 0x64}));
    TAUREON_REQUIRE(received.front().timestamp ==
                    std::optional<MidiTimestamp>({1234, "winmm-milliseconds"}));
    api->emit_short_error(0x00643D90u, 1235);

    TAUREON_REQUIRE(transport.send(
        {MidiBackend::winmm, Midi1NativeMessage{{0x80, 0x3C, 0x00}}, std::nullopt}));
    TAUREON_REQUIRE(api->short_messages == std::vector<DWORD>({0x00003C80u}));

    const std::vector<std::uint8_t> sysex{0xF0, 0x7D, 0x01, 0x02, 0x03, 0xF7};
    TAUREON_REQUIRE(transport.send(
        {MidiBackend::winmm, Midi1NativeMessage{sysex}, std::nullopt}));
    TAUREON_REQUIRE(api->long_messages ==
                    std::vector<std::vector<std::uint8_t>>({sysex}));

    api->fail_short_send = true;
    const auto failed_short = transport.send(
        {MidiBackend::winmm, Midi1NativeMessage{{0x90, 0x3D, 0x01}}, std::nullopt});
    TAUREON_REQUIRE(!failed_short);
    TAUREON_REQUIRE(failed_short.error().native_api == "midiOutShortMsg");
    api->fail_short_send = false;

    api->fail_long_send = true;
    const auto failed_long = transport.send(
        {MidiBackend::winmm, Midi1NativeMessage{sysex}, std::nullopt});
    TAUREON_REQUIRE(!failed_long);
    TAUREON_REQUIRE(failed_long.error().native_api == "midiOutLongMsg");
    api->fail_long_send = false;

    TAUREON_REQUIRE(transport.close());
    TAUREON_REQUIRE(transport.state() == TransportState::closed);
    TAUREON_REQUIRE(!api->input_open);
    TAUREON_REQUIRE(!api->output_open);
    TAUREON_REQUIRE(api->input_headers.empty());

    const auto unprepare = std::find(api->events.begin(), api->events.end(), "unprepare-output");
    const auto close = std::find(api->events.begin(), api->events.end(), "close-output");
    TAUREON_REQUIRE(unprepare != api->events.end());
    TAUREON_REQUIRE(close != api->events.end());
    TAUREON_REQUIRE(unprepare < close);

    const auto diagnostics = transport.diagnostics();
    TAUREON_REQUIRE(diagnostics.native_callbacks >= 5);
    TAUREON_REQUIRE(diagnostics.delivered_messages == 1);
    TAUREON_REQUIRE(diagnostics.transmitted_messages == 2);
    TAUREON_REQUIRE(diagnostics.dropped_events == 1);
    TAUREON_REQUIRE(diagnostics.queue_high_water_mark >= 1);
}

void ordered_transport_loss_reaches_sysex_capture() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport_owner = WinmmTransportTestAccess::create(api);
    auto& transport = *transport_owner;
    const auto endpoints = transport.enumerate();
    TAUREON_REQUIRE(endpoints);

    CaptureRecorder recorder;
    transport.set_stream_event_handler(
        [&](const MidiStreamEvent& event) { recorder.consume(event); });
    TAUREON_REQUIRE(transport.open(both_routes(endpoints.value())));

    // Control: a complete frame is accepted and can be saved.
    api->emit_long({0xF0, 0x7D, 0x01, 0xF7});
    TAUREON_REQUIRE(recorder.wait_for_frames(1));
    auto frames = recorder.frames();
    TAUREON_REQUIRE(frames[0].status == taureon::sysex::SysExFrameStatus::complete);
    TAUREON_REQUIRE(!frames[0].affected_by_data_loss);
    const auto control_path = std::filesystem::current_path() / "stage3-winmm-control.syx";
    std::error_code cleanup_error;
    std::filesystem::remove(control_path, cleanup_error);
    std::filesystem::remove(control_path.string() + ".taureon.tmp", cleanup_error);
    TAUREON_REQUIRE(taureon::sysex::save_syx_frames(control_path, {frames[0]}));
    std::filesystem::remove(control_path, cleanup_error);

    // MIM_LONGERROR is ordered between the opening and closing fragments.
    api->emit_long({0xF0, 0x01});
    api->emit_long({}, MIM_LONGERROR);
    TAUREON_REQUIRE(recorder.wait_for_losses(1));
    api->emit_long({0x02, 0xF7});
    TAUREON_REQUIRE(recorder.wait_for_frames(2));
    frames = recorder.frames();
    TAUREON_REQUIRE(frames[1].status == taureon::sysex::SysExFrameStatus::malformed);
    TAUREON_REQUIRE(frames[1].affected_by_data_loss);
    TAUREON_REQUIRE(!taureon::sysex::save_syx_frames(control_path, {frames[1]}, true));

    // A later independent frame must not inherit the earlier loss marker.
    api->emit_long({0xF0, 0x03, 0xF7});
    TAUREON_REQUIRE(recorder.wait_for_frames(3));
    frames = recorder.frames();
    TAUREON_REQUIRE(frames[2].status == taureon::sysex::SysExFrameStatus::complete);
    TAUREON_REQUIRE(!frames[2].affected_by_data_loss);

    // MIM_ERROR is visible transport evidence, but it is a short-message error and
    // therefore does not taint an otherwise complete SysEx frame.
    api->emit_long({0xF0, 0x04});
    api->emit_short_error(0x00013C90u, 44);
    TAUREON_REQUIRE(recorder.wait_for_losses(2));
    api->emit_long({0xF7});
    TAUREON_REQUIRE(recorder.wait_for_frames(4));
    frames = recorder.frames();
    TAUREON_REQUIRE(frames[3].status == taureon::sysex::SysExFrameStatus::complete);
    TAUREON_REQUIRE(!frames[3].affected_by_data_loss);

    // A failed midiInAddBuffer requeue is emitted after the delivered fragment and
    // before the next fragment, so the active capture is rejected.
    api->fail_one_input_requeue();
    api->emit_long({0xF0, 0x05});
    TAUREON_REQUIRE(recorder.wait_for_losses(3));
    api->emit_long({0xF7});
    TAUREON_REQUIRE(recorder.wait_for_frames(5));
    frames = recorder.frames();
    TAUREON_REQUIRE(frames[4].status == taureon::sysex::SysExFrameStatus::malformed);
    TAUREON_REQUIRE(frames[4].affected_by_data_loss);

    // If no later data arrives, close still drains the ordered loss marker and
    // finish() reports an unusable capture rather than silently discarding it.
    api->emit_long({0xF0, 0x06});
    api->emit_long({}, MIM_LONGERROR);
    TAUREON_REQUIRE(recorder.wait_for_losses(4));
    TAUREON_REQUIRE(transport.close());
    recorder.finish();
    frames = recorder.frames();
    TAUREON_REQUIRE(frames.size() == 6);
    TAUREON_REQUIRE(frames[5].status == taureon::sysex::SysExFrameStatus::malformed);
    TAUREON_REQUIRE(frames[5].affected_by_data_loss);

    const auto losses = recorder.losses();
    TAUREON_REQUIRE(losses[0].reason == MidiDataLossReason::native_long_error);
    TAUREON_REQUIRE(losses[0].affects_sysex);
    TAUREON_REQUIRE(losses[1].reason == MidiDataLossReason::native_short_error);
    TAUREON_REQUIRE(!losses[1].affects_sysex);
    TAUREON_REQUIRE(losses[2].reason == MidiDataLossReason::input_requeue_failure);
    TAUREON_REQUIRE(losses[2].affects_sysex);
    TAUREON_REQUIRE(losses[3].reason == MidiDataLossReason::native_long_error);
}

void sustained_queue_overflow_taints_each_affected_frame() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport_owner = WinmmTransportTestAccess::create(api);
    auto& transport = *transport_owner;
    const auto endpoints = transport.enumerate();
    TAUREON_REQUIRE(endpoints);

    CaptureRecorder recorder;
    transport.set_stream_event_handler(
        [&](const MidiStreamEvent& event) { recorder.consume(event); });
    TAUREON_REQUIRE(transport.open(both_routes(endpoints.value())));

    api->emit_long({0xF0, 0x11});
    TAUREON_REQUIRE(recorder.wait_for_events(1));

    api->block_one_short_send();
    bool send_succeeded{};
    std::thread blocked_sender([&] {
        send_succeeded = static_cast<bool>(transport.send(
            {MidiBackend::winmm, Midi1NativeMessage{{0x90, 0x40, 0x01}}, std::nullopt}));
    });
    TAUREON_REQUIRE(api->wait_until_short_send_is_blocked());
    for (std::size_t index = 0; index < 1100; ++index) {
        api->emit_short(0x000000F8u, static_cast<DWORD>(index));
    }

    // Long-header returns are non-droppable. Each later run of dropped callbacks must place a
    // fresh ordered loss marker before the next frame instead of globally coalescing the entire
    // blocked-worker interval into the first marker.
    api->emit_long({0xF7});
    api->emit_short(0x000000F8u, 2001);
    api->emit_long({0xF0, 0x12, 0xF7});
    api->release_blocked_short_send();
    blocked_sender.join();
    TAUREON_REQUIRE(send_succeeded);
    TAUREON_REQUIRE(recorder.wait_for_losses(2));
    TAUREON_REQUIRE(recorder.wait_for_frames(2));
    auto frames = recorder.frames();
    TAUREON_REQUIRE(frames[0].status == taureon::sysex::SysExFrameStatus::malformed);
    TAUREON_REQUIRE(frames[0].affected_by_data_loss);
    TAUREON_REQUIRE(frames[1].status == taureon::sysex::SysExFrameStatus::malformed);
    TAUREON_REQUIRE(frames[1].affected_by_data_loss);
    const auto losses = recorder.losses();
    TAUREON_REQUIRE(losses.size() == 2);
    TAUREON_REQUIRE(std::all_of(losses.begin(), losses.end(), [](const auto& loss) {
        return loss.reason == MidiDataLossReason::queue_overflow && loss.affects_sysex;
    }));

    // Once the overflow episode has drained, a new independent frame remains clean.
    api->emit_long({0xF0, 0x13, 0xF7});
    TAUREON_REQUIRE(recorder.wait_for_frames(3));
    frames = recorder.frames();
    TAUREON_REQUIRE(frames[2].status == taureon::sysex::SysExFrameStatus::complete);
    TAUREON_REQUIRE(!frames[2].affected_by_data_loss);
    TAUREON_REQUIRE(transport.close());
}

void close_failure_quiesces_handlers_and_destruction_detaches_native_context() {
    auto api = std::make_shared<RealtimeApi>();
    std::atomic<std::size_t> deliveries{};
    {
        auto transport_owner = WinmmTransportTestAccess::create(api);
        auto& transport = *transport_owner;
        const auto endpoints = transport.enumerate();
        TAUREON_REQUIRE(endpoints);
        transport.set_message_handler(
            [&](const NativeMidiMessage&) { deliveries.fetch_add(1); });
        TAUREON_REQUIRE(transport.open({endpoints.value()[0].identity, std::nullopt}));

        api->input_close_failures = 1;
        const auto first_close = transport.close();
        TAUREON_REQUIRE(!first_close);
        TAUREON_REQUIRE(first_close.error().native_api == "midiInClose");

        // The native handle is still alive, but close() has ended application delivery.
        api->emit_short(0x00643C90u, 1);
        TAUREON_REQUIRE(transport.close());
        TAUREON_REQUIRE(deliveries.load() == 0);
    }

    {
        auto transport = WinmmTransportTestAccess::create(api);
        const auto endpoints = transport->enumerate();
        TAUREON_REQUIRE(endpoints);
        transport->set_message_handler(
            [&](const NativeMidiMessage&) { deliveries.fetch_add(1); });
        TAUREON_REQUIRE(transport->open({endpoints.value()[0].identity, std::nullopt}));
        api->input_close_failures = 3;
        TAUREON_REQUIRE(!transport->close());
        transport.reset();
    }

    // Both destructor close attempts failed. The native callback context remains valid
    // and detached, so even a misbehaving late driver callback is a safe no-op.
    api->emit_short(0x00643D90u, 2);
    TAUREON_REQUIRE(deliveries.load() == 0);
}

void failed_long_send_and_unprepare_is_retained_for_close_retry() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport = WinmmTransportTestAccess::create(api);
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(
        transport->open({std::nullopt, endpoints.value()[1].identity}));

    api->fail_long_send = true;
    api->output_unprepare_failures = 1;
    const std::vector<std::uint8_t> sysex{0xF0, 0x7D, 0x11, 0xF7};
    const auto send = transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{sysex}, std::nullopt});
    TAUREON_REQUIRE(!send);
    TAUREON_REQUIRE(send.error().native_api == "midiOutUnprepareHeader");
    TAUREON_REQUIRE(transport->state() == TransportState::open);
    TAUREON_REQUIRE(std::count(api->events.begin(), api->events.end(),
                               "unprepare-output") == 1);

    // The still-prepared header remains owned by the transport. close() retries
    // unprepare before releasing its storage and closing the native handle.
    TAUREON_REQUIRE(transport->close());
    TAUREON_REQUIRE(std::count(api->events.begin(), api->events.end(),
                               "unprepare-output") == 2);
    TAUREON_REQUIRE(!api->output_open);
}

std::vector<std::uint8_t> sysex_of(const std::size_t size) {
    std::vector<std::uint8_t> bytes(size, 0x55);
    bytes.front() = 0xF0;
    bytes.back() = 0xF7;
    return bytes;
}

// Issue #30: a long message the driver did not finish in time is aborted with
// midiOutReset. The returned header must not turn that into a successful send.
void long_send_timeout_is_a_failure_even_when_reset_returns_the_header() {
    auto api = std::make_shared<RealtimeApi>();
    api->long_send_base = std::chrono::milliseconds(50);
    api->long_send_per_byte = std::chrono::microseconds(0);
    auto transport = WinmmTransportTestAccess::create(api);
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({std::nullopt, endpoints.value()[1].identity}));

    api->defer_long_completions(true);
    const auto aborted = transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{sysex_of(4096)}, std::nullopt});
    TAUREON_REQUIRE(!aborted);
    TAUREON_REQUIRE(aborted.error().code == MidiErrorCode::timeout);
    TAUREON_REQUIRE(aborted.error().native_api == "midiOutLongMsg");
    TAUREON_REQUIRE(std::count(api->events.begin(), api->events.end(), "reset-output") == 1);
    TAUREON_REQUIRE(transport->diagnostics().transmitted_messages == 0);
    TAUREON_REQUIRE(transport->state() == TransportState::open);

    // The aborted header was released: the port stays usable and closes cleanly.
    api->defer_long_completions(false);
    TAUREON_REQUIRE(transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{sysex_of(16)}, std::nullopt}));
    TAUREON_REQUIRE(transport->diagnostics().transmitted_messages == 1);
    TAUREON_REQUIRE(transport->close());
    TAUREON_REQUIRE(!api->output_open);
}

// The allowance grows with the message, so a completion that arrives later than the
// fixed base, but within wire time for that size, is still a complete send.
void long_send_allowance_scales_with_the_message_size() {
    auto api = std::make_shared<RealtimeApi>();
    api->long_send_base = std::chrono::milliseconds(50);
    api->long_send_per_byte = std::chrono::microseconds(1000);
    auto transport = WinmmTransportTestAccess::create(api);
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({std::nullopt, endpoints.value()[1].identity}));

    api->defer_long_completions(true);
    std::thread driver([&] {
        if (!api->wait_until_long_is_pending()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        api->complete_pending_long();
    });
    // 2000 bytes allow 50 ms + 2 s; the driver reports completion after about 300 ms.
    const auto sent = transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{sysex_of(2000)}, std::nullopt});
    driver.join();
    TAUREON_REQUIRE(sent);
    TAUREON_REQUIRE(std::count(api->events.begin(), api->events.end(), "reset-output") == 0);
    TAUREON_REQUIRE(transport->diagnostics().transmitted_messages == 1);
    TAUREON_REQUIRE(transport->close());
}

// If even midiOutReset does not return the header, the driver still owns it. Later long
// sends fail at once instead of each waiting for it again; close() releases it.
void unreturned_long_header_fails_later_sends_fast_until_close() {
    auto api = std::make_shared<RealtimeApi>();
    api->long_send_base = std::chrono::milliseconds(50);
    api->long_send_per_byte = std::chrono::microseconds(0);
    auto transport = WinmmTransportTestAccess::create(api);
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({std::nullopt, endpoints.value()[1].identity}));

    api->defer_long_completions(true);
    api->fail_output_reset = true;
    const auto first = transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{sysex_of(64)}, std::nullopt});
    TAUREON_REQUIRE(!first);
    TAUREON_REQUIRE(first.error().code == MidiErrorCode::timeout);

    TAUREON_REQUIRE(first.error().native_code == static_cast<std::int64_t>(MMSYSERR_ERROR));
    TAUREON_REQUIRE(std::count(api->events.begin(), api->events.end(), "reset-output") == 1);

    // The fast path is shown by what the driver sees, not by a clock: the second
    // message is never submitted and no further reset is attempted.
    const auto second = transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{sysex_of(64)}, std::nullopt});
    TAUREON_REQUIRE(!second);
    TAUREON_REQUIRE(second.error().code == MidiErrorCode::invalid_state);
    TAUREON_REQUIRE(api->long_messages.size() == 1);
    TAUREON_REQUIRE(std::count(api->events.begin(), api->events.end(), "reset-output") == 1);
    TAUREON_REQUIRE(transport->diagnostics().transmitted_messages == 0);

    api->fail_output_reset = false;
    TAUREON_REQUIRE(transport->close());
    TAUREON_REQUIRE(!api->output_open);
}

// midiOutReset reports success but the driver still does not return the header.
void reset_without_returned_header_is_a_timeout_and_keeps_the_header() {
    auto api = std::make_shared<RealtimeApi>();
    api->long_send_base = std::chrono::milliseconds(50);
    api->long_send_per_byte = std::chrono::microseconds(0);
    auto transport = WinmmTransportTestAccess::create(api);
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({std::nullopt, endpoints.value()[1].identity}));

    api->defer_long_completions(true);
    api->reset_returns_pending_long = false;
    const auto first = transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{sysex_of(64)}, std::nullopt});
    TAUREON_REQUIRE(!first);
    TAUREON_REQUIRE(first.error().code == MidiErrorCode::timeout);
    TAUREON_REQUIRE(!first.error().native_code.has_value());
    TAUREON_REQUIRE(std::count(api->events.begin(), api->events.end(), "unprepare-output") == 0);
    TAUREON_REQUIRE(transport->diagnostics().transmitted_messages == 0);

    const auto second = transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{sysex_of(64)}, std::nullopt});
    TAUREON_REQUIRE(!second);
    TAUREON_REQUIRE(second.error().code == MidiErrorCode::invalid_state);
    TAUREON_REQUIRE(api->long_messages.size() == 1);

    // A late MOM_DONE releases the header; the next long send works without a close.
    api->defer_long_completions(false);
    api->complete_pending_long();
    TAUREON_REQUIRE(transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{sysex_of(64)}, std::nullopt}));
    TAUREON_REQUIRE(transport->diagnostics().transmitted_messages == 1);
    TAUREON_REQUIRE(transport->close());
    TAUREON_REQUIRE(!api->output_open);
}

// The reset returns the header but it cannot be unprepared yet: still a timeout, the
// header stays owned and is released before the next long send.
void timeout_with_failed_unprepare_keeps_the_header_for_retry() {
    auto api = std::make_shared<RealtimeApi>();
    api->long_send_base = std::chrono::milliseconds(50);
    api->long_send_per_byte = std::chrono::microseconds(0);
    auto transport = WinmmTransportTestAccess::create(api);
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({std::nullopt, endpoints.value()[1].identity}));

    api->defer_long_completions(true);
    api->output_unprepare_failures = 1;
    const auto first = transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{sysex_of(64)}, std::nullopt});
    TAUREON_REQUIRE(!first);
    TAUREON_REQUIRE(first.error().code == MidiErrorCode::timeout);
    TAUREON_REQUIRE(std::count(api->events.begin(), api->events.end(), "unprepare-output") == 1);
    TAUREON_REQUIRE(transport->diagnostics().transmitted_messages == 0);

    api->defer_long_completions(false);
    TAUREON_REQUIRE(transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{sysex_of(64)}, std::nullopt}));
    // Retried unprepare of the retained header, then the unprepare of the new one.
    TAUREON_REQUIRE(std::count(api->events.begin(), api->events.end(), "unprepare-output") == 3);
    TAUREON_REQUIRE(transport->diagnostics().transmitted_messages == 1);
    TAUREON_REQUIRE(transport->close());
    TAUREON_REQUIRE(!api->output_open);
}

// The audit case with the production timing: 32 KiB through a driver that reports
// MOM_DONE at MIDI DIN speed (320 microseconds per byte, about 10.5 s). The former
// fixed 5 s wait aborted this message and still reported success.
void din_speed_32_kib_send_completes_with_default_timing() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport = WinmmTransportTestAccess::create(api);
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({std::nullopt, endpoints.value()[1].identity}));

    std::vector<std::uint8_t> sysex(32768);
    sysex.front() = 0xF0;
    sysex.back() = 0xF7;
    for (std::size_t index = 1; index + 1 < sysex.size(); ++index) {
        sysex[index] = static_cast<std::uint8_t>((index * 11) & 0x7F);
    }
    api->defer_long_completions(true);
    std::thread driver([&] {
        if (!api->wait_until_long_is_pending()) return;
        std::this_thread::sleep_for(std::chrono::microseconds(320) * sysex.size());
        api->complete_pending_long();
    });
    const auto sent = transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{sysex}, std::nullopt});
    driver.join();
    TAUREON_REQUIRE(sent);
    TAUREON_REQUIRE(std::count(api->events.begin(), api->events.end(), "reset-output") == 0);
    TAUREON_REQUIRE(api->long_messages.size() == 1);
    TAUREON_REQUIRE(api->long_messages.front() == sysex);
    TAUREON_REQUIRE(transport->diagnostics().transmitted_messages == 1);
    TAUREON_REQUIRE(transport->close());
}

std::vector<std::uint8_t> patterned_sysex(const std::size_t size) {
    std::vector<std::uint8_t> bytes(size);
    bytes.front() = 0xF0;
    bytes.back() = 0xF7;
    for (std::size_t index = 1; index + 1 < size; ++index) {
        bytes[index] = static_cast<std::uint8_t>((index * 13) & 0x7F);
    }
    return bytes;
}

// Feeds one SysEx to the transport in driver-sized pieces and checks after every piece
// that the driver still holds the whole pool: a returned header is back in the queue
// by the time the native callback returns.
void emit_in_pieces(RealtimeApi& api, const std::vector<std::uint8_t>& sysex,
                    const std::size_t piece, const std::size_t pool_count) {
    for (std::size_t offset = 0; offset < sysex.size(); offset += piece) {
        const auto count = (std::min)(piece, sysex.size() - offset);
        api.emit_long({sysex.begin() + static_cast<std::ptrdiff_t>(offset),
                       sysex.begin() + static_cast<std::ptrdiff_t>(offset + count)});
        TAUREON_REQUIRE(api.submitted_input_count() == pool_count);
    }
}

// Issue #32: the input pool and its independence from the worker.
void input_pool_has_the_documented_default_size() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport = WinmmTransportTestAccess::create(api);
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({endpoints.value()[0].identity, std::nullopt}));
    {
        std::scoped_lock lock(api->input_mutex);
        TAUREON_REQUIRE(api->submitted_headers.size() == 16);
        for (const auto* header : api->submitted_headers) {
            TAUREON_REQUIRE(header->dwBufferLength == 16384);
        }
    }
    TAUREON_REQUIRE(transport->close());
    TAUREON_REQUIRE(api->submitted_input_count() == 0);
}

// A long send blocks the worker. A 64 KiB SysEx arriving meanwhile must find a queued
// header for every piece and be delivered complete once the send returns.
void large_input_during_a_blocking_long_send_is_complete() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport = WinmmTransportTestAccess::create(api);
    CaptureRecorder recorder;
    transport->set_stream_event_handler(
        [&](const MidiStreamEvent& event) { recorder.consume(event); });
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open(both_routes(endpoints.value())));

    api->defer_long_completions(true);
    Result<void> sent = Result<void>::success();
    std::thread sender([&] {
        sent = transport->send(
            {MidiBackend::winmm, Midi1NativeMessage{sysex_of(4096)}, std::nullopt});
    });
    TAUREON_REQUIRE(api->wait_until_long_is_pending());

    const auto incoming = patterned_sysex(64 * 1024);
    emit_in_pieces(*api, incoming, 4096, 16);
    // The worker is still inside send(): nothing was delivered yet, nothing was lost.
    TAUREON_REQUIRE(recorder.frames().empty());
    TAUREON_REQUIRE(transport->diagnostics().dropped_events == 0);

    api->complete_pending_long();
    sender.join();
    TAUREON_REQUIRE(sent);
    TAUREON_REQUIRE(recorder.wait_for_frames(1));
    const auto frames = recorder.frames();
    TAUREON_REQUIRE(frames.size() == 1);
    TAUREON_REQUIRE(frames.front().status == taureon::sysex::SysExFrameStatus::complete);
    TAUREON_REQUIRE(frames.front().bytes == incoming);
    TAUREON_REQUIRE(recorder.losses().empty());
    TAUREON_REQUIRE(transport->diagnostics().dropped_events == 0);
    TAUREON_REQUIRE(transport->close());
}

// A handler that does not return blocks the worker too. Far more data than the pool
// holds must still be taken from the driver and arrive in order afterwards.
void input_keeps_flowing_behind_a_blocked_handler() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport = WinmmTransportTestAccess::create(api);
    CaptureRecorder recorder;
    std::mutex gate_mutex;
    std::condition_variable gate_changed;
    bool handler_entered = false;
    bool release_handler = false;
    transport->set_stream_event_handler([&](const MidiStreamEvent& event) {
        {
            std::unique_lock lock(gate_mutex);
            handler_entered = true;
            gate_changed.notify_all();
            gate_changed.wait(lock, [&] { return release_handler; });
        }
        recorder.consume(event);
    });
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({endpoints.value()[0].identity, std::nullopt}));

    // 40 pieces of 16 KiB: two and a half times the whole pool.
    const auto incoming = patterned_sysex(40 * 16384);
    api->emit_long({incoming.begin(), incoming.begin() + 16384});
    {
        std::unique_lock lock(gate_mutex);
        TAUREON_REQUIRE(gate_changed.wait_for(lock, std::chrono::seconds(2),
                                              [&] { return handler_entered; }));
    }
    emit_in_pieces(*api, {incoming.begin() + 16384, incoming.end()}, 16384, 16);
    {
        std::scoped_lock lock(gate_mutex);
        release_handler = true;
    }
    gate_changed.notify_all();

    TAUREON_REQUIRE(recorder.wait_for_frames(1));
    const auto frames = recorder.frames();
    TAUREON_REQUIRE(frames.size() == 1);
    TAUREON_REQUIRE(frames.front().status == taureon::sysex::SysExFrameStatus::complete);
    TAUREON_REQUIRE(frames.front().bytes == incoming);
    TAUREON_REQUIRE(recorder.losses().empty());
    TAUREON_REQUIRE(transport->close());
}

// The backlog behind a stalled worker is bounded. Data beyond the limit is dropped with
// an ordered loss marker, so the affected frame is not reported as complete.
void backlog_beyond_the_limit_is_dropped_with_a_loss_marker() {
    auto api = std::make_shared<RealtimeApi>();
    api->pool.backlog_bytes = 8192;
    auto transport = WinmmTransportTestAccess::create(api);
    CaptureRecorder recorder;
    std::mutex gate_mutex;
    std::condition_variable gate_changed;
    bool handler_entered = false;
    bool release_handler = false;
    transport->set_stream_event_handler([&](const MidiStreamEvent& event) {
        {
            std::unique_lock lock(gate_mutex);
            handler_entered = true;
            gate_changed.notify_all();
            gate_changed.wait(lock, [&] { return release_handler; });
        }
        recorder.consume(event);
    });
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({endpoints.value()[0].identity, std::nullopt}));

    api->emit_short(0x000000FEu, 1); // active sensing parks the worker in the handler
    {
        std::unique_lock lock(gate_mutex);
        TAUREON_REQUIRE(gate_changed.wait_for(lock, std::chrono::seconds(2),
                                              [&] { return handler_entered; }));
    }
    const auto incoming = patterned_sysex(3 * 4096);
    emit_in_pieces(*api, incoming, 4096, 16); // the third piece exceeds 8192 queued bytes
    {
        std::scoped_lock lock(gate_mutex);
        release_handler = true;
    }
    gate_changed.notify_all();

    TAUREON_REQUIRE(recorder.wait_for_losses(1));
    const auto losses = recorder.losses();
    TAUREON_REQUIRE(losses.size() == 1);
    TAUREON_REQUIRE(losses.front().reason == MidiDataLossReason::queue_overflow);
    TAUREON_REQUIRE(losses.front().affects_sysex);
    TAUREON_REQUIRE(transport->diagnostics().dropped_events == 1);
    TAUREON_REQUIRE(transport->close());
    recorder.finish();
    const auto frames = recorder.frames();
    TAUREON_REQUIRE(frames.size() == 1);
    TAUREON_REQUIRE(frames.front().status == taureon::sysex::SysExFrameStatus::malformed);
    TAUREON_REQUIRE(frames.front().affected_by_data_loss);
}

} // namespace

int main() {
    return taureon::test::run([] {
        realtime_send_receive_and_owned_completion();
        ordered_transport_loss_reaches_sysex_capture();
        sustained_queue_overflow_taints_each_affected_frame();
        close_failure_quiesces_handlers_and_destruction_detaches_native_context();
        failed_long_send_and_unprepare_is_retained_for_close_retry();
        long_send_timeout_is_a_failure_even_when_reset_returns_the_header();
        long_send_allowance_scales_with_the_message_size();
        unreturned_long_header_fails_later_sends_fast_until_close();
        reset_without_returned_header_is_a_timeout_and_keeps_the_header();
        timeout_with_failed_unprepare_keeps_the_header_for_retry();
        din_speed_32_kib_send_completes_with_default_timing();
        input_pool_has_the_documented_default_size();
        large_input_during_a_blocking_long_send_is_complete();
        input_keeps_flowing_behind_a_blocked_handler();
        backlog_beyond_the_limit_is_dropped_with_a_loss_marker();
    });
}
