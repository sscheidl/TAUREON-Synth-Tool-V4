#pragma once

#include "WinmmMidiHeader.hpp"

#include <chrono>
#include <cstddef>
#include <memory>

namespace taureon::midi::winmm {

// How long a long (SysEx) send may wait for MOM_DONE: base + per_byte * message size.
// A driver may report completion only once the message has left at wire speed. MIDI 1.0
// DIN carries 3125 bytes per second (320 microseconds per byte); the default allows twice
// that on top of a fixed base, so a large bank dump is not aborted while still in transit.
struct WinmmLongSendTiming {
    std::chrono::milliseconds base{5000};
    std::chrono::microseconds per_byte{640};
};

// Long-message (SysEx) input. WinMM discards incoming SysEx without an error while no
// buffer is queued, so the pool is sized to ride out stalls: 16 x 16 KiB is about 80 s
// at MIDI DIN speed. backlog_bytes bounds received long data that waits for the worker
// (for example behind a slow handler); beyond it data is dropped with a loss marker.
struct WinmmInputPool {
    std::size_t buffer_count{16};
    std::size_t buffer_bytes{16384};
    std::size_t backlog_bytes{16u * 1024u * 1024u};
};

class IWinmmTransportApi : public IWinmmHeaderApi {
public:
    ~IWinmmTransportApi() override = default;

    // Queried on the transport worker for each long send. Test doubles shorten it.
    [[nodiscard]] virtual WinmmLongSendTiming long_send_timing() const noexcept { return {}; }
    // Queried on the transport worker when an input is opened. Test doubles resize it.
    [[nodiscard]] virtual WinmmInputPool input_pool() const noexcept { return {}; }

    [[nodiscard]] virtual UINT input_device_count() const noexcept = 0;
    [[nodiscard]] virtual UINT output_device_count() const noexcept = 0;
    [[nodiscard]] virtual MMRESULT input_device_caps(UINT index, MIDIINCAPSW& capabilities) = 0;
    [[nodiscard]] virtual MMRESULT output_device_caps(UINT index, MIDIOUTCAPSW& capabilities) = 0;
    [[nodiscard]] virtual MMRESULT open_input(HMIDIIN& handle, UINT index, DWORD_PTR callback,
                                              DWORD_PTR instance) = 0;
    [[nodiscard]] virtual MMRESULT start_input(HMIDIIN handle) = 0;
    [[nodiscard]] virtual MMRESULT stop_input(HMIDIIN handle) = 0;
    [[nodiscard]] virtual MMRESULT reset_input(HMIDIIN handle) = 0;
    [[nodiscard]] virtual MMRESULT close_input(HMIDIIN handle) = 0;
    [[nodiscard]] virtual MMRESULT open_output(HMIDIOUT& handle, UINT index, DWORD_PTR callback,
                                               DWORD_PTR instance) = 0;
    [[nodiscard]] virtual MMRESULT send_short(HMIDIOUT handle, DWORD message) = 0;
    [[nodiscard]] virtual MMRESULT reset_output(HMIDIOUT handle) = 0;
    [[nodiscard]] virtual MMRESULT close_output(HMIDIOUT handle) = 0;
};

class NativeWinmmTransportApi final : public IWinmmTransportApi {
public:
    MMRESULT prepare_input(HMIDIIN handle, MIDIHDR& header) override;
    MMRESULT add_input(HMIDIIN handle, MIDIHDR& header) override;
    MMRESULT unprepare_input(HMIDIIN handle, MIDIHDR& header) override;
    MMRESULT prepare_output(HMIDIOUT handle, MIDIHDR& header) override;
    MMRESULT send_output(HMIDIOUT handle, MIDIHDR& header) override;
    MMRESULT unprepare_output(HMIDIOUT handle, MIDIHDR& header) override;

    UINT input_device_count() const noexcept override;
    UINT output_device_count() const noexcept override;
    MMRESULT input_device_caps(UINT index, MIDIINCAPSW& capabilities) override;
    MMRESULT output_device_caps(UINT index, MIDIOUTCAPSW& capabilities) override;
    MMRESULT open_input(HMIDIIN& handle, UINT index, DWORD_PTR callback,
                        DWORD_PTR instance) override;
    MMRESULT start_input(HMIDIIN handle) override;
    MMRESULT stop_input(HMIDIIN handle) override;
    MMRESULT reset_input(HMIDIIN handle) override;
    MMRESULT close_input(HMIDIIN handle) override;
    MMRESULT open_output(HMIDIOUT& handle, UINT index, DWORD_PTR callback,
                         DWORD_PTR instance) override;
    MMRESULT send_short(HMIDIOUT handle, DWORD message) override;
    MMRESULT reset_output(HMIDIOUT handle) override;
    MMRESULT close_output(HMIDIOUT handle) override;

private:
    NativeWinmmHeaderApi header_api_;
};

using WinmmTransportApiPtr = std::shared_ptr<IWinmmTransportApi>;

} // namespace taureon::midi::winmm
