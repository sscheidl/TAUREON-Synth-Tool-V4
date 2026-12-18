#pragma once

#include <taureon/core/sysex/SysExFrame.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace taureon::sysex {

struct SysExParseBatch {
    std::vector<SysExFrame> frames;
    std::vector<std::uint8_t> realtime;
};

class SysExStreamParser {
public:
    // A frame may not grow beyond this many bytes, F0 and F7 included. Beyond it the
    // bytes so far are reported as one malformed frame and the rest of the frame is
    // skipped, so a missing F7 cannot use up memory.
    static constexpr std::size_t default_max_frame_bytes = 16u * 1024u * 1024u;

    SysExStreamParser() = default;
    explicit SysExStreamParser(std::size_t max_frame_bytes) noexcept
        : max_frame_bytes_(max_frame_bytes < 2 ? 2 : max_frame_bytes) {}

    [[nodiscard]] SysExParseBatch consume(std::span<const std::uint8_t> bytes);
    [[nodiscard]] std::vector<SysExFrame> finish();
    void reset() noexcept;
    void notify_data_loss() noexcept;

    [[nodiscard]] bool inside_frame() const noexcept;
    [[nodiscard]] const SysExParserDiagnostics& diagnostics() const noexcept;

private:
    void record(const SysExFrame& frame) noexcept;

    std::size_t max_frame_bytes_{default_max_frame_bytes};
    std::vector<std::uint8_t> current_;
    bool inside_{};
    bool discarding_{};
    bool current_data_loss_{};
    bool pending_data_loss_{};
    SysExParserDiagnostics diagnostics_;
};

} // namespace taureon::sysex
