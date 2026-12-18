#pragma once

#include <taureon/core/sysex/SysExFrame.hpp>
#include <taureon/core/midi/Result.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace taureon::sysex {

enum class SysEx7PacketStatus : std::uint8_t {
    complete = 0,
    start = 1,
    continuation = 2,
    end = 3,
};

struct UmpSysEx7Packet {
    std::uint32_t word0{};
    std::uint32_t word1{};

    bool operator==(const UmpSysEx7Packet&) const = default;
};

struct DecodedSysEx7Packet {
    std::uint8_t group{};
    SysEx7PacketStatus status{SysEx7PacketStatus::complete};
    std::vector<std::uint8_t> payload;
};

[[nodiscard]] midi::Result<DecodedSysEx7Packet> decode_sysex7_packet(
    const UmpSysEx7Packet& packet);
[[nodiscard]] midi::Result<std::vector<UmpSysEx7Packet>> encode_sysex7(
    const SysExFrame& frame, std::uint8_t group);

class SysEx7Assembler {
public:
    // A reassembled frame may not grow beyond this many bytes, F0 and F7 included;
    // see SysExStreamParser::default_max_frame_bytes.
    static constexpr std::size_t default_max_frame_bytes = 16u * 1024u * 1024u;

    SysEx7Assembler() = default;
    explicit SysEx7Assembler(std::size_t max_frame_bytes) noexcept
        : max_frame_bytes_(max_frame_bytes < 2 ? 2 : max_frame_bytes) {}

    [[nodiscard]] std::vector<SysExFrame> consume(const UmpSysEx7Packet& packet);
    [[nodiscard]] std::vector<SysExFrame> finish();
    void notify_data_loss(std::uint8_t group) noexcept;
    // A loss that names no group: it may have hit any of them.
    void notify_data_loss_all_groups() noexcept;
    void reset() noexcept;

    // Whether a frame is being assembled in this group.
    [[nodiscard]] bool active(std::uint8_t group) const noexcept;

private:
    struct GroupState {
        bool active{};
        bool affected_by_data_loss{};
        bool pending_data_loss{};
        bool pending_from_any_group{};
        bool discarding{};
        std::vector<std::uint8_t> bytes;
    };

    std::size_t max_frame_bytes_{default_max_frame_bytes};
    std::array<GroupState, 16> groups_;
};

} // namespace taureon::sysex
