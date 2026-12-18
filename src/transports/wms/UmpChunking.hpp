#pragma once

#include <taureon/core/midi/Result.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stop_token>
#include <utility>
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
    std::size_t total_words{};
    std::size_t transmissions{};
    bool complete{};
    // The stop was requested before every part was handed over.
    bool stopped{};
};

// Optional pacing of one message (MidiSendControl in the transport's terms).
struct ChunkPacing {
    // Parts of at most this many words; 0 uses the connection's limit only. Never less
    // than one whole packet of the largest size (four words).
    std::size_t chunk_words{};
    std::chrono::milliseconds delay{};
    std::stop_token stop;
    // Called with the words taken over so far, after each part.
    std::function<void(std::size_t)> on_progress;
};

// Hands words to send_chunk one transmission at a time, paced as asked. It stops at the
// first chunk send_chunk refuses (returns false): sending the rest would only add to a
// message the device can no longer complete. A stop requested between parts ends the
// transfer there (outcome.stopped). accepted_words counts what earlier calls took over;
// it does not say the device received them. Input that cannot be split fails before
// send_chunk is called. So does input that needs several transmissions when the caller
// cannot allow that: Windows MIDI Services keeps the order of a scheduled message only
// within one call, so a scheduled message must not be spread over several; pacing is
// not applied to it.
template <typename SendChunk>
[[nodiscard]] Result<ChunkedSendOutcome> send_ump_paced(
    const std::span<const std::uint32_t> words, const std::size_t max_words,
    const bool allow_multiple_transmissions, const ChunkPacing& pacing,
    SendChunk&& send_chunk) {
    std::size_t part_words = max_words;
    if (allow_multiple_transmissions && pacing.chunk_words != 0) {
        part_words = (std::min)(max_words, (std::max)(pacing.chunk_words, std::size_t{4}));
    }
    const auto chunks = chunk_ump_words(words, part_words);
    if (!chunks) return Result<ChunkedSendOutcome>::failure(chunks.error());
    if (chunks.value().size() > 1 && !allow_multiple_transmissions) {
        return Result<ChunkedSendOutcome>::failure(
            {MidiErrorCode::unsupported_capability,
             "a scheduled WMS message of " + std::to_string(words.size()) +
                 " words exceeds the limit of " + std::to_string(max_words) +
                 " words per transmission; send it without a timestamp",
             "WMS", std::nullopt});
    }
    ChunkedSendOutcome outcome;
    outcome.total_words = words.size();
    for (const auto chunk : chunks.value()) {
        if (outcome.transmissions != 0 && pacing.delay.count() > 0) {
            std::mutex mutex;
            std::condition_variable_any wake;
            std::unique_lock lock(mutex);
            static_cast<void>(wake.wait_for(lock, pacing.stop, pacing.delay, [] { return false; }));
        }
        if (pacing.stop.stop_requested()) {
            outcome.stopped = true;
            return Result<ChunkedSendOutcome>::success(outcome);
        }
        ++outcome.transmissions;
        if (!send_chunk(chunk)) return Result<ChunkedSendOutcome>::success(outcome);
        outcome.accepted_words += chunk.size();
        if (pacing.on_progress) pacing.on_progress(outcome.accepted_words);
    }
    outcome.complete = true;
    return Result<ChunkedSendOutcome>::success(outcome);
}

template <typename SendChunk>
[[nodiscard]] Result<ChunkedSendOutcome> send_ump_in_chunks(
    const std::span<const std::uint32_t> words, const std::size_t max_words,
    const bool allow_multiple_transmissions, SendChunk&& send_chunk) {
    return send_ump_paced(words, max_words, allow_multiple_transmissions, ChunkPacing{},
                          std::forward<SendChunk>(send_chunk));
}

// Names the flags of a Windows.Devices.Midi2.MidiSendMessageResults value (Preview 11).
[[nodiscard]] inline std::string describe_send_results(const std::uint32_t flags) {
    struct Name {
        std::uint32_t bit;
        const char* text;
    };
    constexpr Name names[]{{0x80000000u, "Succeeded"},
                           {0x10000000u, "Failed"},
                           {0x00010000u, "BufferFull"},
                           {0x00040000u, "EndpointConnectionClosedOrInvalid"},
                           {0x00100000u, "InvalidMessageTypeForWordCount"},
                           {0x00200000u, "InvalidMessageOther"},
                           {0x00400000u, "DataIndexOutOfRange"},
                           {0x00800000u, "TimestampOutOfRange"},
                           {0x01000000u, "TransmissionWordCountExceeded"}};
    std::string text;
    std::uint32_t unnamed = flags;
    for (const auto& name : names) {
        if ((flags & name.bit) == 0) continue;
        if (!text.empty()) text += '|';
        text += name.text;
        unnamed &= ~name.bit;
    }
    if (unnamed != 0 || text.empty()) {
        if (!text.empty()) text += '|';
        text += "unknown flags " + std::to_string(unnamed);
    }
    return text;
}

// Text appended to a send failure: what the API had taken over before it.
[[nodiscard]] inline std::string describe_partial_send(const ChunkedSendOutcome& outcome) {
    std::string text = "; " + std::to_string(outcome.accepted_words) + " of " +
                       std::to_string(outcome.total_words) +
                       " words had been accepted by earlier transmissions";
    if (outcome.accepted_words != 0) text += " and may reach the device as an incomplete message";
    return text;
}

} // namespace taureon::midi::wms
