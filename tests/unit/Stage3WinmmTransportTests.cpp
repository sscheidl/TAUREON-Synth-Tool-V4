#include "TestSupport.hpp"

#include <taureon/core/sysex/SysExCaptureSession.hpp>
#include <taureon/core/transfer/TransferEngine.hpp>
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
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <stop_token>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace taureon::midi;
using namespace taureon::midi::winmm;

// Allocation-failure injection for the receiver's copy of long-message bytes: the next
// allocation of exactly this many bytes fails once. 0 disables it.
static std::atomic<std::size_t> fail_allocation_of_size{0};

void* operator new(const std::size_t size) {
    auto expected = size;
    if (size != 0 && fail_allocation_of_size.compare_exchange_strong(expected, 0)) {
        throw std::bad_alloc();
    }
    if (void* memory = std::malloc(size == 0 ? 1 : size)) return memory;
    throw std::bad_alloc();
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }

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
        std::unique_lock lock(input_mutex);
        if (block_next_add) {
            block_next_add = false;
            add_blocked = true;
            input_changed.notify_all();
            input_changed.wait(lock, [&] { return release_add; });
            add_blocked = false;
            release_add = false;
        }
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
            if (defer_last_reset_header && !submitted.empty()) {
                // A driver thread that reports the last header only after midiInReset
                // has returned to its caller.
                deferred_reset_header = submitted.back();
                submitted.pop_back();
            }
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
        // Like WinMM, our own close is announced with MIM_CLOSE.
        emit_input_close();
        input_open = false;
        return MMSYSERR_NOERROR;
    }

    MMRESULT open_output(HMIDIOUT& handle, UINT index, DWORD_PTR callback,
                         DWORD_PTR instance) override {
        if (index != 0) return MMSYSERR_BADDEVICEID;
        ++output_opens;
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
        if (short_send_result != MMSYSERR_NOERROR) return short_send_result;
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
        emit_output_close();
        output_open = false;
        return MMSYSERR_NOERROR;
    }

    // What a driver sends when the device goes away, or after our own close.
    void emit_input_close() {
        reinterpret_cast<InputCallback>(input_callback)(input_handle, MIM_CLOSE, input_instance,
                                                        0, 0);
    }

    void emit_output_close() {
        reinterpret_cast<OutputCallback>(output_callback)(output_handle, MOM_CLOSE,
                                                          output_instance, 0, 0);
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

    // Reports the header that reset_input held back, with two recorded bytes.
    void return_deferred_reset_header() {
        MIDIHDR* header{};
        {
            std::scoped_lock lock(input_mutex);
            header = deferred_reset_header;
            deferred_reset_header = nullptr;
        }
        if (header == nullptr) return;
        header->lpData[0] = static_cast<char>(0xF0);
        header->lpData[1] = 0x7D;
        header->dwBytesRecorded = 2;
        reinterpret_cast<InputCallback>(input_callback)(
            input_handle, MIM_LONGDATA, input_instance, reinterpret_cast<DWORD_PTR>(header), 0);
    }

    bool has_deferred_reset_header() {
        std::scoped_lock lock(input_mutex);
        return deferred_reset_header != nullptr;
    }

    void block_one_input_requeue() {
        std::scoped_lock lock(input_mutex);
        block_next_add = true;
    }

    bool wait_until_input_requeue_is_blocked() {
        std::unique_lock lock(input_mutex);
        return input_changed.wait_for(lock, std::chrono::seconds(5), [&] { return add_blocked; });
    }

    void release_blocked_input_requeue() {
        {
            std::scoped_lock lock(input_mutex);
            release_add = true;
            block_next_add = false;
        }
        input_changed.notify_all();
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
    MMRESULT short_send_result{MMSYSERR_NOERROR};
    int output_opens{};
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
    bool block_next_add{};
    bool add_blocked{};
    bool release_add{};
    bool defer_last_reset_header{};
    MIDIHDR* deferred_reset_header{};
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
    // The receiver publishes asynchronously. Let it see the whole flood against the
    // blocked worker before the worker resumes: 76 of the first 1100 and the single
    // message between the two long buffers do not fit.
    for (int attempt = 0; attempt < 5000 && transport.diagnostics().dropped_events < 77;
         ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    TAUREON_REQUIRE(transport.diagnostics().dropped_events == 77);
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

// Runs on every exit from a test, including a failed requirement: it opens the fake's
// gates, joins helper threads and closes the transport before the state its handler
// uses goes away. Declare it last.
struct AtExit {
    std::function<void()> action;
    ~AtExit() {
        if (action) action();
    }
};

// Parks the transport worker inside the stream handler until released.
struct HandlerGate {
    void pass() {
        std::unique_lock lock(mutex);
        entered = true;
        changed.notify_all();
        changed.wait(lock, [&] { return released; });
    }
    bool wait_until_entered() {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(5), [&] { return entered; });
    }
    void release() {
        {
            std::scoped_lock lock(mutex);
            released = true;
        }
        changed.notify_all();
    }

    std::mutex mutex;
    std::condition_variable changed;
    bool entered{};
    bool released{};
};

// The receiver hands a returned header back on its own thread; wait for that.
bool wait_for_pool(RealtimeApi& api, const std::size_t count) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (api.submitted_input_count() != count) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    return true;
}

// Feeds one SysEx in driver-sized pieces and requires, after every piece, that the
// driver holds the whole pool again although the worker is busy.
void emit_in_pieces(RealtimeApi& api, const std::vector<std::uint8_t>& sysex,
                    const std::size_t piece, const std::size_t pool_count) {
    for (std::size_t offset = 0; offset < sysex.size(); offset += piece) {
        const auto count = (std::min)(piece, sysex.size() - offset);
        api.emit_long({sysex.begin() + static_cast<std::ptrdiff_t>(offset),
                       sysex.begin() + static_cast<std::ptrdiff_t>(offset + count)});
        TAUREON_REQUIRE(wait_for_pool(api, pool_count));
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

void invalid_input_pool_is_rejected_before_any_header_is_prepared() {
    for (const auto& pool : {WinmmInputPool{0, 4096, 1024}, WinmmInputPool{4, 0, 1024}}) {
        auto api = std::make_shared<RealtimeApi>();
        api->pool = pool;
        auto transport = WinmmTransportTestAccess::create(api);
        const auto endpoints = transport->enumerate();
        TAUREON_REQUIRE(endpoints);
        const auto opened = transport->open({endpoints.value()[0].identity, std::nullopt});
        TAUREON_REQUIRE(!opened);
        TAUREON_REQUIRE(opened.error().code == MidiErrorCode::invalid_argument);
        TAUREON_REQUIRE(api->input_headers.empty());
        TAUREON_REQUIRE(transport->close());
        TAUREON_REQUIRE(!api->input_open);
    }
}

// A long send blocks the worker. A 64 KiB SysEx arriving meanwhile must find a queued
// header for every piece and be delivered complete once the send returns.
void large_input_during_a_blocking_long_send_is_complete() {
    auto api = std::make_shared<RealtimeApi>();
    CaptureRecorder recorder;
    auto transport = WinmmTransportTestAccess::create(api);
    transport->set_stream_event_handler(
        [&](const MidiStreamEvent& event) { recorder.consume(event); });
    Result<void> sent = Result<void>::success();
    std::thread sender;
    AtExit cleanup{[&] {
        api->defer_long_completions(false);
        api->complete_pending_long();
        if (sender.joinable()) sender.join();
        static_cast<void>(transport->close());
    }};
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open(both_routes(endpoints.value())));

    api->defer_long_completions(true);
    sender = std::thread([&] {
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

// The same with a single header: it has to be back with the driver before the next
// piece arrives, which only works if requeueing does not wait for the worker.
void a_single_header_pool_still_receives_during_a_blocking_send() {
    auto api = std::make_shared<RealtimeApi>();
    api->pool.buffer_count = 1;
    api->pool.buffer_bytes = 4096;
    CaptureRecorder recorder;
    auto transport = WinmmTransportTestAccess::create(api);
    transport->set_stream_event_handler(
        [&](const MidiStreamEvent& event) { recorder.consume(event); });
    Result<void> sent = Result<void>::success();
    std::thread sender;
    AtExit cleanup{[&] {
        api->defer_long_completions(false);
        api->complete_pending_long();
        if (sender.joinable()) sender.join();
        static_cast<void>(transport->close());
    }};
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open(both_routes(endpoints.value())));

    api->defer_long_completions(true);
    sender = std::thread([&] {
        sent = transport->send(
            {MidiBackend::winmm, Midi1NativeMessage{sysex_of(64)}, std::nullopt});
    });
    TAUREON_REQUIRE(api->wait_until_long_is_pending());
    const auto incoming = patterned_sysex(8 * 4096);
    emit_in_pieces(*api, incoming, 4096, 1);
    api->complete_pending_long();
    sender.join();
    TAUREON_REQUIRE(sent);
    TAUREON_REQUIRE(recorder.wait_for_frames(1));
    TAUREON_REQUIRE(recorder.frames().front().bytes == incoming);
    TAUREON_REQUIRE(recorder.losses().empty());
    TAUREON_REQUIRE(transport->close());
}

// A handler that does not return blocks the worker too. Far more data than the pool
// holds must still be taken from the driver and arrive in order afterwards.
void input_keeps_flowing_behind_a_blocked_handler() {
    auto api = std::make_shared<RealtimeApi>();
    CaptureRecorder recorder;
    HandlerGate gate;
    auto transport = WinmmTransportTestAccess::create(api);
    transport->set_stream_event_handler([&](const MidiStreamEvent& event) {
        gate.pass();
        recorder.consume(event);
    });
    AtExit cleanup{[&] {
        gate.release();
        static_cast<void>(transport->close());
    }};
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({endpoints.value()[0].identity, std::nullopt}));

    // 40 pieces of 16 KiB: two and a half times the whole pool.
    const auto incoming = patterned_sysex(40 * 16384);
    api->emit_long({incoming.begin(), incoming.begin() + 16384});
    TAUREON_REQUIRE(gate.wait_until_entered());
    emit_in_pieces(*api, {incoming.begin() + 16384, incoming.end()}, 16384, 16);
    gate.release();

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
    CaptureRecorder recorder;
    HandlerGate gate;
    auto transport = WinmmTransportTestAccess::create(api);
    transport->set_stream_event_handler([&](const MidiStreamEvent& event) {
        gate.pass();
        recorder.consume(event);
    });
    AtExit cleanup{[&] {
        gate.release();
        static_cast<void>(transport->close());
    }};
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({endpoints.value()[0].identity, std::nullopt}));

    api->emit_short(0x000000FEu, 1); // active sensing parks the worker in the handler
    TAUREON_REQUIRE(gate.wait_until_entered());
    const auto incoming = patterned_sysex(3 * 4096);
    emit_in_pieces(*api, incoming, 4096, 16); // the third piece exceeds 8192 queued bytes
    gate.release();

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

// MIM_LONGERROR carries no deliverable bytes. It must not use up the backlog and push
// out the valid data that follows it.
void long_errors_do_not_consume_the_backlog() {
    auto api = std::make_shared<RealtimeApi>();
    api->pool.backlog_bytes = 8192;
    CaptureRecorder recorder;
    HandlerGate gate;
    auto transport = WinmmTransportTestAccess::create(api);
    transport->set_stream_event_handler([&](const MidiStreamEvent& event) {
        gate.pass();
        recorder.consume(event);
    });
    AtExit cleanup{[&] {
        gate.release();
        static_cast<void>(transport->close());
    }};
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({endpoints.value()[0].identity, std::nullopt}));

    api->emit_short(0x000000FEu, 1);
    TAUREON_REQUIRE(gate.wait_until_entered());
    for (int index = 0; index < 3; ++index) {
        api->emit_long(std::vector<std::uint8_t>(4096, 0x41), MIM_LONGERROR);
        TAUREON_REQUIRE(wait_for_pool(*api, 16));
    }
    api->emit_long({0xF0, 0x7D, 0xF7});
    gate.release();

    TAUREON_REQUIRE(recorder.wait_for_losses(3));
    TAUREON_REQUIRE(recorder.wait_for_frames(1));
    const auto losses = recorder.losses();
    TAUREON_REQUIRE(losses.size() == 3);
    TAUREON_REQUIRE(std::all_of(losses.begin(), losses.end(), [](const auto& loss) {
        return loss.reason == MidiDataLossReason::native_long_error;
    }));
    TAUREON_REQUIRE(recorder.frames().front().bytes ==
                    std::vector<std::uint8_t>({0xF0, 0x7D, 0xF7}));
    TAUREON_REQUIRE(transport->close());
}

struct OrderedEvent {
    std::uint64_t sequence{};
    bool loss{};
    std::uint64_t timestamp{};
    MidiDataLossReason reason{};
};

class OrderRecorder {
public:
    void consume(const MidiStreamEvent& event) {
        OrderedEvent entry;
        entry.sequence = event.sequence;
        if (const auto* loss = std::get_if<MidiDataLossEvent>(&event.payload)) {
            entry.loss = true;
            entry.reason = loss->reason;
        } else {
            entry.timestamp = std::get<NativeMidiMessage>(event.payload).timestamp->native_value;
        }
        {
            std::scoped_lock lock(mutex_);
            events_.push_back(entry);
        }
        changed_.notify_all();
    }
    bool wait_for(const std::size_t count) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, std::chrono::seconds(10),
                                 [&] { return events_.size() >= count; });
    }
    std::vector<OrderedEvent> events() const {
        std::scoped_lock lock(mutex_);
        return events_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<OrderedEvent> events_;
};

// The receiver is held inside midiInAddBuffer for the first long buffer while a short
// message and a second long buffer arrive. Arrival order is fixed before that work, so
// the stream stays 10, requeue loss, 20, 30 and the loss stays next to its data.
void events_keep_arrival_order_while_a_requeue_is_in_progress() {
    auto api = std::make_shared<RealtimeApi>();
    OrderRecorder order;
    auto transport = WinmmTransportTestAccess::create(api);
    transport->set_stream_event_handler(
        [&](const MidiStreamEvent& event) { order.consume(event); });
    AtExit cleanup{[&] {
        api->release_blocked_input_requeue();
        static_cast<void>(transport->close());
    }};
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({endpoints.value()[0].identity, std::nullopt}));

    api->block_one_input_requeue();
    api->fail_one_input_requeue();
    api->emit_long({0xF0, 0x01}, MIM_LONGDATA, 10);
    TAUREON_REQUIRE(api->wait_until_input_requeue_is_blocked());
    api->emit_short(0x000000F8u, 20);
    api->emit_long({0x02, 0xF7}, MIM_LONGDATA, 30);
    api->release_blocked_input_requeue();

    TAUREON_REQUIRE(order.wait_for(4));
    const auto events = order.events();
    TAUREON_REQUIRE(events.size() == 4);
    TAUREON_REQUIRE(!events[0].loss && events[0].timestamp == 10);
    TAUREON_REQUIRE(events[1].loss &&
                    events[1].reason == MidiDataLossReason::input_requeue_failure);
    TAUREON_REQUIRE(!events[2].loss && events[2].timestamp == 20);
    TAUREON_REQUIRE(!events[3].loss && events[3].timestamp == 30);
    for (std::size_t index = 1; index < events.size(); ++index) {
        TAUREON_REQUIRE(events[index].sequence == events[index - 1].sequence + 1);
    }
    TAUREON_REQUIRE(wait_for_pool(*api, 15)); // the header whose requeue failed stays out
    TAUREON_REQUIRE(transport->close());
}

// Two driver threads call back at the same time. Each thread's messages keep their
// order and the stream is numbered without gaps in delivery order.
void overlapping_callback_threads_keep_per_source_order() {
    auto api = std::make_shared<RealtimeApi>();
    OrderRecorder order;
    auto transport = WinmmTransportTestAccess::create(api);
    transport->set_stream_event_handler(
        [&](const MidiStreamEvent& event) { order.consume(event); });
    std::thread first;
    std::thread second;
    AtExit cleanup{[&] {
        if (first.joinable()) first.join();
        if (second.joinable()) second.join();
        static_cast<void>(transport->close());
    }};
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({endpoints.value()[0].identity, std::nullopt}));

    constexpr DWORD per_thread = 400;
    first = std::thread([&] {
        for (DWORD index = 0; index < per_thread; ++index) api->emit_short(0xF8u, index * 2);
    });
    second = std::thread([&] {
        for (DWORD index = 0; index < per_thread; ++index) api->emit_short(0xF8u, index * 2 + 1);
    });
    first.join();
    second.join();
    TAUREON_REQUIRE(order.wait_for(2 * per_thread));
    const auto events = order.events();
    TAUREON_REQUIRE(events.size() == 2 * per_thread);
    std::uint64_t next_even = 0;
    std::uint64_t next_odd = 1;
    for (std::size_t index = 0; index < events.size(); ++index) {
        TAUREON_REQUIRE(!events[index].loss);
        if (index != 0) TAUREON_REQUIRE(events[index].sequence == events[index - 1].sequence + 1);
        auto& expected = events[index].timestamp % 2 == 0 ? next_even : next_odd;
        TAUREON_REQUIRE(events[index].timestamp == expected);
        expected += 2;
    }
    TAUREON_REQUIRE(transport->close());
}

// The receiver cannot copy one piece of a frame. The header still goes back to the
// driver and the stream carries an ordered loss, so the shortened frame is not
// reported as complete.
void a_failed_copy_becomes_an_ordered_loss_and_the_header_is_requeued() {
    auto api = std::make_shared<RealtimeApi>();
    CaptureRecorder recorder;
    auto transport = WinmmTransportTestAccess::create(api);
    transport->set_stream_event_handler(
        [&](const MidiStreamEvent& event) { recorder.consume(event); });
    AtExit cleanup{[&] {
        fail_allocation_of_size.store(0);
        static_cast<void>(transport->close());
    }};
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({endpoints.value()[0].identity, std::nullopt}));

    const std::vector<std::uint8_t> middle(3001, 0x22);
    api->emit_long({0xF0, 0x7D, 0x01});
    TAUREON_REQUIRE(recorder.wait_for_events(1));
    fail_allocation_of_size.store(middle.size());
    api->emit_long(middle);
    TAUREON_REQUIRE(recorder.wait_for_losses(1));
    TAUREON_REQUIRE(fail_allocation_of_size.load() == 0);
    TAUREON_REQUIRE(wait_for_pool(*api, 16));
    api->emit_long({0x33, 0xF7});
    TAUREON_REQUIRE(recorder.wait_for_frames(1));

    const auto losses = recorder.losses();
    TAUREON_REQUIRE(losses.size() == 1);
    TAUREON_REQUIRE(losses.front().reason == MidiDataLossReason::backend_reported_loss);
    TAUREON_REQUIRE(losses.front().affects_sysex);
    const auto frames = recorder.frames();
    TAUREON_REQUIRE(frames.size() == 1);
    TAUREON_REQUIRE(frames.front().status == taureon::sysex::SysExFrameStatus::malformed);
    TAUREON_REQUIRE(frames.front().affected_by_data_loss);
    TAUREON_REQUIRE(transport->diagnostics().dropped_events == 1);
    TAUREON_REQUIRE(transport->close());
}

// A driver thread reports the last header only after midiInReset has returned. close()
// must wait for it and deliver the loss for its discarded bytes before it ends.
void close_waits_for_a_header_returned_late_by_another_thread() {
    auto api = std::make_shared<RealtimeApi>();
    api->defer_last_reset_header = true;
    CaptureRecorder recorder;
    auto transport = WinmmTransportTestAccess::create(api);
    transport->set_stream_event_handler(
        [&](const MidiStreamEvent& event) { recorder.consume(event); });
    Result<void> closed = Result<void>::success();
    std::thread closer;
    AtExit cleanup{[&] {
        api->return_deferred_reset_header();
        if (closer.joinable()) closer.join();
        static_cast<void>(transport->close());
    }};
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({endpoints.value()[0].identity, std::nullopt}));

    closer = std::thread([&] { closed = transport->close(); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!api->has_deferred_reset_header()) {
        TAUREON_REQUIRE(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    // The other 15 headers are back; close() is waiting for this one.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    TAUREON_REQUIRE(api->input_open);
    api->return_deferred_reset_header();
    closer.join();

    TAUREON_REQUIRE(closed);
    TAUREON_REQUIRE(!api->input_open);
    const auto losses = recorder.losses();
    TAUREON_REQUIRE(losses.size() == 1);
    TAUREON_REQUIRE(losses.front().reason == MidiDataLossReason::shutdown_discarded_data);
    TAUREON_REQUIRE(transport->state() == TransportState::closed);
}

// Issue #33: stop, parts and progress inside one long message.
struct ControlledSend {
    std::stop_source source;
    MidiSendControl control;
    std::mutex mutex;
    std::vector<std::uint64_t> progress;

    ControlledSend(const std::size_t chunk_bytes = 0,
                   const std::chrono::milliseconds chunk_delay = {}) {
        control.stop = source.get_token();
        control.chunk_bytes = chunk_bytes;
        control.chunk_delay = chunk_delay;
        control.on_progress = [this](const std::uint64_t sent) {
            std::scoped_lock lock(mutex);
            progress.push_back(sent);
        };
    }
};

std::unique_ptr<WinmmTransport> open_output(const std::shared_ptr<RealtimeApi>& api) {
    auto transport = WinmmTransportTestAccess::create(api);
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({std::nullopt, endpoints.value()[1].identity}));
    return transport;
}

void a_long_message_in_parts_arrives_in_order_with_progress() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport = open_output(api);
    TAUREON_REQUIRE(transport->capabilities().supports_send_control);
    const auto sysex = patterned_sysex(10000);
    ControlledSend send(4096);
    TAUREON_REQUIRE(transport->send_controlled(
        {MidiBackend::winmm, Midi1NativeMessage{sysex}, std::nullopt}, send.control));

    TAUREON_REQUIRE(api->long_messages.size() == 3);
    TAUREON_REQUIRE(api->long_messages[0].size() == 4096);
    TAUREON_REQUIRE(api->long_messages[1].size() == 4096);
    TAUREON_REQUIRE(api->long_messages[2].size() == 1808);
    std::vector<std::uint8_t> joined;
    for (const auto& part : api->long_messages) joined.insert(joined.end(), part.begin(), part.end());
    TAUREON_REQUIRE(joined == sysex);
    TAUREON_REQUIRE(send.progress == std::vector<std::uint64_t>({4096, 8192, 10000}));
    TAUREON_REQUIRE(transport->diagnostics().transmitted_messages == 1);
    TAUREON_REQUIRE(transport->close());
}

// A final part of three bytes or fewer still goes out as a long message: the short path
// carries no SysEx state.
void a_short_final_part_still_uses_the_long_message_path() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport = open_output(api);
    ControlledSend send(4096);
    TAUREON_REQUIRE(transport->send_controlled(
        {MidiBackend::winmm, Midi1NativeMessage{patterned_sysex(4099)}, std::nullopt},
        send.control));
    TAUREON_REQUIRE(api->long_messages.size() == 2);
    TAUREON_REQUIRE(api->long_messages[1].size() == 3);
    TAUREON_REQUIRE(api->short_messages.empty());
    TAUREON_REQUIRE(transport->close());
}

// A stop while the driver still holds a buffer aborts it with midiOutReset.
void a_stop_while_a_part_is_out_aborts_it() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport = open_output(api);
    ControlledSend send;
    Result<void> result = Result<void>::success();
    std::thread sender;
    AtExit cleanup{[&] {
        send.source.request_stop();
        if (sender.joinable()) sender.join();
        api->defer_long_completions(false);
        static_cast<void>(transport->close());
    }};

    api->defer_long_completions(true);
    sender = std::thread([&] {
        result = transport->send_controlled(
            {MidiBackend::winmm, Midi1NativeMessage{patterned_sysex(65536)}, std::nullopt},
            send.control);
    });
    TAUREON_REQUIRE(api->wait_until_long_is_pending());
    const auto requested = std::chrono::steady_clock::now();
    send.source.request_stop();
    sender.join();
    TAUREON_REQUIRE(std::chrono::steady_clock::now() - requested < std::chrono::seconds(2));
    TAUREON_REQUIRE(!result);
    TAUREON_REQUIRE(result.error().code == MidiErrorCode::transfer_cancelled);
    TAUREON_REQUIRE(std::count(api->events.begin(), api->events.end(), "reset-output") == 1);
    TAUREON_REQUIRE(transport->diagnostics().transmitted_messages == 0);

    // The aborted buffer was returned: the port stays usable.
    api->defer_long_completions(false);
    TAUREON_REQUIRE(transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{sysex_of(16)}, std::nullopt}));
    TAUREON_REQUIRE(transport->close());
}

// A stop between parts ends the send without a reset; nothing more is handed over.
// Here it comes from the progress callback, on the transport's own thread.
void a_stop_between_parts_sends_nothing_more() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport = open_output(api);
    ControlledSend send(1000, std::chrono::seconds(10));
    send.control.on_progress = [&](const std::uint64_t sent) {
        if (sent == 1000) send.source.request_stop();
    };
    const auto started = std::chrono::steady_clock::now();
    const auto result = transport->send_controlled(
        {MidiBackend::winmm, Midi1NativeMessage{patterned_sysex(3000)}, std::nullopt},
        send.control);
    TAUREON_REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::seconds(2));
    TAUREON_REQUIRE(!result);
    TAUREON_REQUIRE(result.error().code == MidiErrorCode::transfer_cancelled);
    TAUREON_REQUIRE(api->long_messages.size() == 1);
    TAUREON_REQUIRE(std::count(api->events.begin(), api->events.end(), "reset-output") == 0);
    TAUREON_REQUIRE(transport->diagnostics().transmitted_messages == 0);
    TAUREON_REQUIRE(transport->close());
}

void parts_are_paced_by_the_chunk_delay() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport = open_output(api);
    ControlledSend send(1000, std::chrono::milliseconds(60));
    const auto started = std::chrono::steady_clock::now();
    TAUREON_REQUIRE(transport->send_controlled(
        {MidiBackend::winmm, Midi1NativeMessage{patterned_sysex(3000)}, std::nullopt},
        send.control));
    TAUREON_REQUIRE(std::chrono::steady_clock::now() - started >=
                    std::chrono::milliseconds(120));
    TAUREON_REQUIRE(api->long_messages.size() == 3);
    TAUREON_REQUIRE(transport->close());
}

// The engine's timeout reaches a WinMM long message that the driver never finishes.
void transfer_timeout_aborts_a_winmm_long_message() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport = open_output(api);
    api->defer_long_completions(true);
    taureon::transfer::TransferEngine engine(*transport);
    const auto started = std::chrono::steady_clock::now();
    taureon::transfer::TransferOptions options;
    options.timeout = std::chrono::milliseconds(200);
    TAUREON_REQUIRE(engine.start(
        {{MidiBackend::winmm, Midi1NativeMessage{patterned_sysex(65536)}, std::nullopt}},
        options));
    const auto result = engine.wait();
    TAUREON_REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::seconds(2));
    TAUREON_REQUIRE(result.state == taureon::transfer::TransferState::failed);
    TAUREON_REQUIRE(result.error && result.error->code == MidiErrorCode::timeout);
    TAUREON_REQUIRE(result.progress.messages_accepted == 0);
    TAUREON_REQUIRE(std::count(api->events.begin(), api->events.end(), "reset-output") == 1);
    api->defer_long_completions(false);
    TAUREON_REQUIRE(transport->close());
}

// Issue #35: a route that goes away while open.
class EndpointRecorder {
public:
    void consume(const EndpointChange& change) {
        {
            std::scoped_lock lock(mutex_);
            changes_.push_back(change);
        }
        changed_.notify_all();
    }
    bool wait_for(const std::size_t count) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, std::chrono::seconds(5),
                                 [&] { return changes_.size() >= count; });
    }
    std::vector<EndpointChange> changes() const {
        std::scoped_lock lock(mutex_);
        return changes_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<EndpointChange> changes_;
};

void an_output_that_goes_away_fails_the_route_once() {
    auto api = std::make_shared<RealtimeApi>();
    EndpointRecorder recorder;
    auto transport = WinmmTransportTestAccess::create(api);
    transport->set_endpoint_change_handler(
        [&](const EndpointChange& change) { recorder.consume(change); });
    AtExit cleanup{[&] { static_cast<void>(transport->close()); }};
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open(both_routes(endpoints.value())));
    TAUREON_REQUIRE(transport->state() == TransportState::open);

    api->emit_output_close();
    TAUREON_REQUIRE(recorder.wait_for(1));
    api->emit_output_close(); // a second notice changes nothing
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto changes = recorder.changes();
    TAUREON_REQUIRE(changes.size() == 1);
    TAUREON_REQUIRE(changes.front().kind == EndpointChangeKind::selected_route_unavailable);
    TAUREON_REQUIRE(changes.front().identity == endpoints.value()[1].identity);
    TAUREON_REQUIRE(transport->state() == TransportState::failed);

    const auto sent = transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{{0x90, 0x40, 0x10}}, std::nullopt});
    TAUREON_REQUIRE(!sent);
    TAUREON_REQUIRE(sent.error().code == MidiErrorCode::transport_disconnected);
    TAUREON_REQUIRE(api->short_messages.empty());
    // Nothing is reopened on its own.
    TAUREON_REQUIRE(api->output_opens == 1);

    TAUREON_REQUIRE(transport->close());
    TAUREON_REQUIRE(transport->state() == TransportState::closed);
    // A deliberate reopen works and reports nothing stale.
    TAUREON_REQUIRE(transport->open(both_routes(endpoints.value())));
    TAUREON_REQUIRE(transport->state() == TransportState::open);
    TAUREON_REQUIRE(transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{{0x90, 0x40, 0x10}}, std::nullopt}));
    TAUREON_REQUIRE(transport->close());
    TAUREON_REQUIRE(recorder.changes().size() == 1);
}

void an_input_that_goes_away_fails_the_route_once() {
    auto api = std::make_shared<RealtimeApi>();
    EndpointRecorder recorder;
    auto transport = WinmmTransportTestAccess::create(api);
    transport->set_endpoint_change_handler(
        [&](const EndpointChange& change) { recorder.consume(change); });
    AtExit cleanup{[&] { static_cast<void>(transport->close()); }};
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({endpoints.value()[0].identity, std::nullopt}));

    api->emit_input_close();
    TAUREON_REQUIRE(recorder.wait_for(1));
    const auto changes = recorder.changes();
    TAUREON_REQUIRE(changes.size() == 1);
    TAUREON_REQUIRE(changes.front().kind == EndpointChangeKind::selected_route_unavailable);
    TAUREON_REQUIRE(changes.front().identity == endpoints.value()[0].identity);
    TAUREON_REQUIRE(transport->state() == TransportState::failed);
    TAUREON_REQUIRE(transport->close());
}

// Our own close makes WinMM send MIM_CLOSE and MOM_CLOSE (the fake does too): that is
// not a lost route.
void an_own_close_is_not_a_lost_route() {
    auto api = std::make_shared<RealtimeApi>();
    EndpointRecorder recorder;
    auto transport = WinmmTransportTestAccess::create(api);
    transport->set_endpoint_change_handler(
        [&](const EndpointChange& change) { recorder.consume(change); });
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open(both_routes(endpoints.value())));
    TAUREON_REQUIRE(transport->close());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    TAUREON_REQUIRE(recorder.changes().empty());
    TAUREON_REQUIRE(transport->state() == TransportState::closed);
}

// A send result that names a removed device marks the route lost as well.
void a_removed_device_result_fails_the_route() {
    auto api = std::make_shared<RealtimeApi>();
    EndpointRecorder recorder;
    auto transport = WinmmTransportTestAccess::create(api);
    transport->set_endpoint_change_handler(
        [&](const EndpointChange& change) { recorder.consume(change); });
    AtExit cleanup{[&] { static_cast<void>(transport->close()); }};
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({std::nullopt, endpoints.value()[1].identity}));
    api->short_send_result = MMSYSERR_NODRIVER;
    const auto sent = transport->send(
        {MidiBackend::winmm, Midi1NativeMessage{{0x90, 0x40, 0x10}}, std::nullopt});
    TAUREON_REQUIRE(!sent);
    TAUREON_REQUIRE(sent.error().code == MidiErrorCode::transport_disconnected);
    TAUREON_REQUIRE(sent.error().native_code == static_cast<std::int64_t>(MMSYSERR_NODRIVER));
    TAUREON_REQUIRE(recorder.wait_for(1));
    TAUREON_REQUIRE(recorder.changes().front().kind ==
                    EndpointChangeKind::selected_route_unavailable);
    TAUREON_REQUIRE(transport->state() == TransportState::failed);
    api->short_send_result = MMSYSERR_NOERROR;
    TAUREON_REQUIRE(transport->close());
}

// A long message that is out when the output goes away ends at once.
void a_long_send_ends_when_the_output_goes_away() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport = WinmmTransportTestAccess::create(api);
    Result<void> sent = Result<void>::success();
    std::thread sender;
    AtExit cleanup{[&] {
        api->defer_long_completions(false);
        api->complete_pending_long();
        if (sender.joinable()) sender.join();
        static_cast<void>(transport->close());
    }};
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({std::nullopt, endpoints.value()[1].identity}));
    api->defer_long_completions(true);
    sender = std::thread([&] {
        sent = transport->send(
            {MidiBackend::winmm, Midi1NativeMessage{patterned_sysex(65536)}, std::nullopt});
    });
    TAUREON_REQUIRE(api->wait_until_long_is_pending());
    const auto lost_at = std::chrono::steady_clock::now();
    api->emit_output_close();
    sender.join();
    TAUREON_REQUIRE(std::chrono::steady_clock::now() - lost_at < std::chrono::seconds(2));
    TAUREON_REQUIRE(!sent);
    TAUREON_REQUIRE(sent.error().code == MidiErrorCode::transport_disconnected);
    TAUREON_REQUIRE(transport->diagnostics().transmitted_messages == 0);
    TAUREON_REQUIRE(transport->state() == TransportState::failed);
}

// A running transfer stops with an error after the route goes away.
void a_transfer_stops_when_the_route_goes_away() {
    auto api = std::make_shared<RealtimeApi>();
    auto transport = WinmmTransportTestAccess::create(api);
    AtExit cleanup{[&] { static_cast<void>(transport->close()); }};
    const auto endpoints = transport->enumerate();
    TAUREON_REQUIRE(endpoints);
    TAUREON_REQUIRE(transport->open({std::nullopt, endpoints.value()[1].identity}));

    std::vector<NativeMidiMessage> messages;
    for (std::uint8_t note = 0; note < 3; ++note) {
        messages.push_back({MidiBackend::winmm, Midi1NativeMessage{{0x90, note, 0x40}}, std::nullopt});
    }
    taureon::transfer::TransferEngine engine(*transport);
    taureon::transfer::TransferOptions options;
    options.inter_message_delay = std::chrono::milliseconds(100);
    TAUREON_REQUIRE(engine.start(std::move(messages), options,
                                 [&](const taureon::transfer::TransferProgress& progress) {
                                     if (progress.messages_accepted == 1) api->emit_output_close();
                                 }));
    const auto result = engine.wait();
    TAUREON_REQUIRE(result.state == taureon::transfer::TransferState::failed);
    TAUREON_REQUIRE(result.error &&
                    result.error->code == MidiErrorCode::transport_disconnected);
    TAUREON_REQUIRE(result.progress.messages_accepted == 1);
    TAUREON_REQUIRE(api->short_messages.size() == 1);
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
        invalid_input_pool_is_rejected_before_any_header_is_prepared();
        large_input_during_a_blocking_long_send_is_complete();
        a_single_header_pool_still_receives_during_a_blocking_send();
        input_keeps_flowing_behind_a_blocked_handler();
        backlog_beyond_the_limit_is_dropped_with_a_loss_marker();
        long_errors_do_not_consume_the_backlog();
        events_keep_arrival_order_while_a_requeue_is_in_progress();
        overlapping_callback_threads_keep_per_source_order();
        a_failed_copy_becomes_an_ordered_loss_and_the_header_is_requeued();
        close_waits_for_a_header_returned_late_by_another_thread();
        a_long_message_in_parts_arrives_in_order_with_progress();
        a_short_final_part_still_uses_the_long_message_path();
        a_stop_while_a_part_is_out_aborts_it();
        a_stop_between_parts_sends_nothing_more();
        parts_are_paced_by_the_chunk_delay();
        transfer_timeout_aborts_a_winmm_long_message();
        an_output_that_goes_away_fails_the_route_once();
        an_input_that_goes_away_fails_the_route_once();
        an_own_close_is_not_a_lost_route();
        a_removed_device_result_fails_the_route();
        a_long_send_ends_when_the_output_goes_away();
        a_transfer_stops_when_the_route_goes_away();
    });
}
