#pragma once

#include <taureon/core/sysex/SysEx7.hpp>
#include <taureon/core/sysex/SysExStreamParser.hpp>
#include <taureon/core/midi/MidiTypes.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace taureon::sysex {

// Collects SysEx frames from a transport's ordered stream. Complete channel and system
// messages that arrive outside a MIDI 1.0 SysEx frame are not SysEx and are left out;
// bytes that break a frame are still reported as malformed.
class SysExCaptureSession {
public:
    SysExCaptureSession() = default;
    // Limits each frame, MIDI 1.0 or SysEx7, to max_frame_bytes (F0 and F7 included).
    explicit SysExCaptureSession(std::size_t max_frame_bytes)
        : midi1_parser_(max_frame_bytes), sysex7_assembler_(max_frame_bytes) {}

    [[nodiscard]] std::vector<SysExFrame> consume(const midi::MidiStreamEvent& event);
    [[nodiscard]] std::vector<SysExFrame> finish();
    void reset() noexcept;

    // Frames begun but not finished: std::nullopt stands for the MIDI 1.0 byte stream,
    // a number for a UMP group.
    [[nodiscard]] std::vector<std::optional<std::uint8_t>> open_frames() const;
    [[nodiscard]] bool inside_frame() const noexcept;

private:
    SysExStreamParser midi1_parser_;
    SysEx7Assembler sysex7_assembler_;
};

} // namespace taureon::sysex
