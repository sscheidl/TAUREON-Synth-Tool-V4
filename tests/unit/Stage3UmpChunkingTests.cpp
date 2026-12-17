#include "TestSupport.hpp"

#include <taureon/core/sysex/SysEx7.hpp>
#include "transports/wms/UmpChunking.hpp"

#include <cstdint>
#include <span>
#include <vector>

using namespace taureon;
using midi::wms::chunk_ump_words;
using midi::wms::ump_packet_word_count;

namespace {

// Windows MIDI Services Preview 11: 2736 bytes per transmission.
constexpr std::size_t wms_limit = 684;

std::vector<std::uint32_t> sysex7_words(const std::size_t frame_size) {
    std::vector<std::uint8_t> bytes(frame_size);
    bytes.front() = 0xf0;
    bytes.back() = 0xf7;
    for (std::size_t index = 1; index + 1 < frame_size; ++index) {
        bytes[index] = static_cast<std::uint8_t>((index * 5) & 0x7f);
    }
    const auto packets = sysex::encode_sysex7(
        {sysex::SysExFrameStatus::complete, bytes, {}, std::nullopt, false}, 2);
    TAUREON_REQUIRE(packets);
    std::vector<std::uint32_t> words;
    for (const auto& packet : packets.value()) {
        words.push_back(packet.word0);
        words.push_back(packet.word1);
    }
    return words;
}

// Every chunk holds whole packets only, fits the limit, and the chunks concatenate to
// exactly the input.
void require_valid_split(const std::vector<std::uint32_t>& words, const std::size_t limit,
                         const std::size_t expected_chunks) {
    const auto chunks = chunk_ump_words(words, limit);
    TAUREON_REQUIRE(chunks);
    TAUREON_REQUIRE(chunks.value().size() == expected_chunks);
    std::vector<std::uint32_t> joined;
    for (const auto chunk : chunks.value()) {
        TAUREON_REQUIRE(!chunk.empty());
        TAUREON_REQUIRE(chunk.size() <= limit);
        std::size_t offset = 0;
        while (offset < chunk.size()) offset += ump_packet_word_count(chunk[offset]);
        TAUREON_REQUIRE(offset == chunk.size());
        joined.insert(joined.end(), chunk.begin(), chunk.end());
    }
    TAUREON_REQUIRE(joined == words);
}

void packet_sizes_follow_the_ump_specification() {
    constexpr std::size_t expected[16]{1, 1, 1, 2, 2, 4, 1, 1, 2, 2, 2, 3, 3, 4, 4, 4};
    for (std::uint32_t type = 0; type < 16; ++type) {
        TAUREON_REQUIRE(ump_packet_word_count(type << 28u) == expected[type]);
        TAUREON_REQUIRE(ump_packet_word_count((type << 28u) | 0x0fffffffu) == expected[type]);
    }
}

void short_lists_stay_in_one_transmission() {
    TAUREON_REQUIRE(chunk_ump_words({}, wms_limit));
    TAUREON_REQUIRE(chunk_ump_words({}, wms_limit).value().empty());
    require_valid_split({0x20903c40u}, wms_limit, 1);
    require_valid_split(sysex7_words(10), wms_limit, 1);
}

void limit_boundaries_split_between_whole_packets() {
    // 342 SysEx7 packets are exactly 684 words; one more packet needs a second call.
    const auto exact = sysex7_words(2 + 342 * 6);
    TAUREON_REQUIRE(exact.size() == wms_limit);
    require_valid_split(exact, wms_limit, 1);

    const auto one_more = sysex7_words(2 + 342 * 6 + 1);
    TAUREON_REQUIRE(one_more.size() == wms_limit + 2);
    const auto chunks = chunk_ump_words(one_more, wms_limit);
    TAUREON_REQUIRE(chunks);
    TAUREON_REQUIRE(chunks.value().size() == 2);
    TAUREON_REQUIRE(chunks.value()[0].size() == wms_limit);
    TAUREON_REQUIRE(chunks.value()[1].size() == 2);

    // A 64 KiB bank dump: 10923 packets, 21846 words, 32 calls of at most 684 words.
    const auto dump = sysex7_words(64 * 1024);
    TAUREON_REQUIRE(dump.size() == 21846);
    require_valid_split(dump, wms_limit, 32);
}

void mixed_packet_sizes_are_never_divided() {
    // 1-, 2-, 3- and 4-word packets against limits that fall inside each of them.
    const std::vector<std::uint32_t> words{
        0x20903c40u,                                        // 1 word
        0x30160102u, 0x03040506u,                           // 2 words
        0xb0000000u, 0x00000001u, 0x00000002u,              // 3 words
        0x50000000u, 0x00000003u, 0x00000004u, 0x00000005u, // 4 words
        0x10f80000u,                                        // 1 word
        0xd0000000u, 0x00000006u, 0x00000007u, 0x00000008u, // 4 words
        0x40903c00u, 0x80000000u};                          // 2 words
    require_valid_split(words, 4, 6);
    require_valid_split(words, 5, 5);
    require_valid_split(words, 6, 3);
    require_valid_split(words, 7, 3);
    require_valid_split(words, words.size(), 1);

    const auto at_four = chunk_ump_words(words, 4);
    TAUREON_REQUIRE(at_four.value()[0].size() == 3); // 1 + 2; the 3-word packet would not fit
    TAUREON_REQUIRE(at_four.value()[1].size() == 3);
    TAUREON_REQUIRE(at_four.value()[2].size() == 4);
}

void unsendable_input_is_rejected_before_anything_is_sent() {
    const std::vector<std::uint32_t> flex{0x20903c40u, 0xd0000000u, 1u, 2u, 3u};
    const auto too_large = chunk_ump_words(flex, 3);
    TAUREON_REQUIRE(!too_large);
    TAUREON_REQUIRE(too_large.error().code == midi::MidiErrorCode::resource_limit_exceeded);

    const auto no_capacity = chunk_ump_words(flex, 0);
    TAUREON_REQUIRE(!no_capacity);
    TAUREON_REQUIRE(no_capacity.error().code == midi::MidiErrorCode::resource_limit_exceeded);

    const std::vector<std::uint32_t> truncated{0x20903c40u, 0x30160102u};
    const auto incomplete = chunk_ump_words(truncated, wms_limit);
    TAUREON_REQUIRE(!incomplete);
    TAUREON_REQUIRE(incomplete.error().code == midi::MidiErrorCode::incomplete_data);
}

void a_refused_chunk_stops_the_transfer() {
    const auto dump = sysex7_words(64 * 1024);

    std::vector<std::uint32_t> delivered;
    const auto all = midi::wms::send_ump_in_chunks(dump, wms_limit, [&](const auto chunk) {
        delivered.insert(delivered.end(), chunk.begin(), chunk.end());
        return true;
    });
    TAUREON_REQUIRE(all);
    TAUREON_REQUIRE(all.value().complete);
    TAUREON_REQUIRE(all.value().accepted_words == dump.size());
    TAUREON_REQUIRE(delivered == dump);

    // The second transmission is refused: nothing after it is offered.
    std::size_t calls = 0;
    const auto partial = midi::wms::send_ump_in_chunks(dump, wms_limit, [&](const auto) {
        return ++calls != 2;
    });
    TAUREON_REQUIRE(partial);
    TAUREON_REQUIRE(!partial.value().complete);
    TAUREON_REQUIRE(partial.value().accepted_words == wms_limit);
    TAUREON_REQUIRE(calls == 2);

    // The first one is refused: nothing was accepted.
    calls = 0;
    const auto none = midi::wms::send_ump_in_chunks(dump, wms_limit, [&](const auto) {
        ++calls;
        return false;
    });
    TAUREON_REQUIRE(none && !none.value().complete && none.value().accepted_words == 0);
    TAUREON_REQUIRE(calls == 1);

    // Input that cannot be split is rejected without a single send.
    calls = 0;
    const std::vector<std::uint32_t> truncated{0x30160102u};
    const auto rejected = midi::wms::send_ump_in_chunks(truncated, wms_limit, [&](const auto) {
        ++calls;
        return true;
    });
    TAUREON_REQUIRE(!rejected);
    TAUREON_REQUIRE(calls == 0);
}

} // namespace

int main() {
    return test::run([] {
        packet_sizes_follow_the_ump_specification();
        short_lists_stay_in_one_transmission();
        limit_boundaries_split_between_whole_packets();
        mixed_packet_sizes_are_never_divided();
        unsendable_input_is_rejected_before_anything_is_sent();
        a_refused_chunk_stops_the_transfer();
    });
}
