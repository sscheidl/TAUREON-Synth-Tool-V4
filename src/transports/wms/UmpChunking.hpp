#pragma once

#include <taureon/core/midi/Result.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

// Splitting a UMP word list into transmissions. Kept free of WinRT so it is built and
// tested on every platform, including configurations without the WMS transport.
namespace taureon::midi::wms {

// Words in the packet that starts with first_word (UMP and MIDI 2.0 Protocol 1.1.2,
// message type in the top four bits).
[[nodiscard]] constexpr std::size_t ump_packet_word_count(const std::uint32_t first_word) noexcept {
    constexpr std::size_t sizes[16]{1, 1, 1, 2, 2, 4, 1, 1,
                                    2, 2, 2, 3, 3, 4, 4, 4};
    return sizes[(first_word >> 28u) & 0x0Fu];
}

// Splits words into consecutive chunks of at most max_words, breaking only between
// whole packets and keeping their order. Windows MIDI Services rejects a call that
// carries more words than the connection supports, so a long SysEx7 message has to be
// handed over in several calls. A truncated final packet, or a single packet that is
// larger than max_words, is an error; nothing may be sent in that case.
[[nodiscard]] inline Result<std::vector<std::span<const std::uint32_t>>> chunk_ump_words(
    const std::span<const std::uint32_t> words, const std::size_t max_words) {
    using Chunks = std::vector<std::span<const std::uint32_t>>;
    Chunks chunks;
    std::size_t chunk_start = 0;
    for (std::size_t offset = 0; offset < words.size();) {
        const auto packet_size = ump_packet_word_count(words[offset]);
        if (packet_size > words.size() - offset) {
            return Result<Chunks>::failure(
                {MidiErrorCode::incomplete_data, "truncated UMP packet", "WMS", std::nullopt});
        }
        if (packet_size > max_words) {
            return Result<Chunks>::failure(
                {MidiErrorCode::resource_limit_exceeded,
                 "a UMP packet of " + std::to_string(packet_size) +
                     " words exceeds the endpoint's limit of " + std::to_string(max_words) +
                     " words per transmission",
                 "WMS", std::nullopt});
        }
        if (offset + packet_size - chunk_start > max_words) {
            chunks.push_back(words.subspan(chunk_start, offset - chunk_start));
            chunk_start = offset;
        }
        offset += packet_size;
    }
    if (chunk_start < words.size()) chunks.push_back(words.subspan(chunk_start));
    return Result<Chunks>::success(std::move(chunks));
}

struct ChunkedSendOutcome {
    std::size_t accepted_words{};
    bool complete{};
};

// Hands words to send_chunk one transmission at a time and stops at the first chunk it
// refuses (returns false): sending the rest would only add to a message the device can
// no longer complete. Input that cannot be split fails before send_chunk is called.
template <typename SendChunk>
[[nodiscard]] Result<ChunkedSendOutcome> send_ump_in_chunks(
    const std::span<const std::uint32_t> words, const std::size_t max_words,
    SendChunk&& send_chunk) {
    const auto chunks = chunk_ump_words(words, max_words);
    if (!chunks) return Result<ChunkedSendOutcome>::failure(chunks.error());
    ChunkedSendOutcome outcome;
    for (const auto chunk : chunks.value()) {
        if (!send_chunk(chunk)) return Result<ChunkedSendOutcome>::success(outcome);
        outcome.accepted_words += chunk.size();
    }
    outcome.complete = true;
    return Result<ChunkedSendOutcome>::success(outcome);
}

} // namespace taureon::midi::wms
