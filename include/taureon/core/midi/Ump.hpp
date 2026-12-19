#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace taureon::midi {

// Words in the UMP packet that starts with first_word, by message type in the top four
// bits (UMP and MIDI 2.0 Protocol 1.1.2, section 2.1.4).
[[nodiscard]] constexpr std::size_t ump_packet_word_count(const std::uint32_t first_word) noexcept {
    constexpr std::size_t sizes[16]{1, 1, 1, 2, 2, 4, 1, 1, 2, 2, 2, 3, 3, 4, 4, 4};
    return sizes[(first_word >> 28u) & 0x0Fu];
}

// The group of a packet whose message type carries one: system, MIDI 1.0 and 2.0
// channel voice, data (SysEx7, SysEx8 and mixed data sets) and flex data.
[[nodiscard]] constexpr std::optional<std::uint8_t> ump_group(const std::uint32_t first_word) noexcept {
    const auto type = (first_word >> 28u) & 0x0Fu;
    if ((type >= 0x1 && type <= 0x5) || type == 0xD) {
        return static_cast<std::uint8_t>((first_word >> 24u) & 0x0Fu);
    }
    return std::nullopt;
}

} // namespace taureon::midi
