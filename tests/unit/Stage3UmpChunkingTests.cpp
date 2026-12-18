#include "TestSupport.hpp"

#include <taureon/core/sysex/SysEx7.hpp>
#include "transports/wms/UmpChunking.hpp"

#include <chrono>
#include <stop_token>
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
    const auto all = midi::wms::send_ump_in_chunks(dump, wms_limit, true, [&](const auto chunk) {
        delivered.insert(delivered.end(), chunk.begin(), chunk.end());
        return true;
    });
    TAUREON_REQUIRE(all);
    TAUREON_REQUIRE(all.value().complete);
    TAUREON_REQUIRE(all.value().accepted_words == dump.size());
    TAUREON_REQUIRE(delivered == dump);

    // The second transmission is refused: nothing after it is offered.
    std::size_t calls = 0;
    const auto partial = midi::wms::send_ump_in_chunks(dump, wms_limit, true, [&](const auto) {
        return ++calls != 2;
    });
    TAUREON_REQUIRE(partial);
    TAUREON_REQUIRE(!partial.value().complete);
    TAUREON_REQUIRE(partial.value().accepted_words == wms_limit);
    TAUREON_REQUIRE(partial.value().total_words == dump.size());
    TAUREON_REQUIRE(partial.value().transmissions == 2);
    TAUREON_REQUIRE(calls == 2);
    TAUREON_REQUIRE(midi::wms::describe_partial_send(partial.value()) ==
                    "; 684 of 21846 words had been accepted by earlier transmissions and may "
                    "reach the device as an incomplete message");

    // The first one is refused: nothing was accepted.
    calls = 0;
    const auto none = midi::wms::send_ump_in_chunks(dump, wms_limit, true, [&](const auto) {
        ++calls;
        return false;
    });
    TAUREON_REQUIRE(none && !none.value().complete && none.value().accepted_words == 0);
    TAUREON_REQUIRE(calls == 1);
    TAUREON_REQUIRE(midi::wms::describe_partial_send(none.value()) ==
                    "; 0 of 21846 words had been accepted by earlier transmissions");

    // Input that cannot be split is rejected without a single send.
    calls = 0;
    const std::vector<std::uint32_t> truncated{0x30160102u};
    const auto rejected = midi::wms::send_ump_in_chunks(truncated, wms_limit, true, [&](const auto) {
        ++calls;
        return true;
    });
    TAUREON_REQUIRE(!rejected);
    TAUREON_REQUIRE(calls == 0);
}

// 684 words of mixed packet sizes followed by a one-word packet: the real Preview 11
// boundary with packets of every size, not only SysEx7 pairs.
std::vector<std::uint32_t> mixed_words_filling_the_limit() {
    std::vector<std::uint32_t> words;
    const std::vector<std::uint32_t> group{
        0x20903c40u,                                         // 1 word
        0x30160102u, 0x03040506u,                            // 2 words
        0xb0000000u, 0x00000001u, 0x00000002u,               // 3 words
        0x50000000u, 0x00000003u, 0x00000004u, 0x00000005u}; // 4 words
    while (words.size() + group.size() <= wms_limit) {
        words.insert(words.end(), group.begin(), group.end());
    }
    while (words.size() < wms_limit) words.push_back(0x10f80000u);
    return words;
}

void mixed_sizes_at_the_real_limit_and_a_late_truncation() {
    auto words = mixed_words_filling_the_limit();
    TAUREON_REQUIRE(words.size() == wms_limit);
    require_valid_split(words, wms_limit, 1);

    words.push_back(0x10f80000u);
    TAUREON_REQUIRE(words.size() == wms_limit + 1);
    const auto chunks = chunk_ump_words(words, wms_limit);
    TAUREON_REQUIRE(chunks);
    TAUREON_REQUIRE(chunks.value().size() == 2);
    TAUREON_REQUIRE(chunks.value()[0].size() == wms_limit);
    TAUREON_REQUIRE(chunks.value()[1].size() == 1);
    TAUREON_REQUIRE(chunks.value()[0].data() == words.data());
    TAUREON_REQUIRE(chunks.value()[1].data() == words.data() + wms_limit);

    // A packet cut off behind a full first transmission: nothing at all is sent.
    words.back() = 0x30160102u;
    std::size_t calls = 0;
    const auto rejected = midi::wms::send_ump_in_chunks(words, wms_limit, true, [&](const auto) {
        ++calls;
        return true;
    });
    TAUREON_REQUIRE(!rejected);
    TAUREON_REQUIRE(rejected.error().code == midi::MidiErrorCode::incomplete_data);
    TAUREON_REQUIRE(calls == 0);
}

// A scheduled message keeps its packet order only inside one call to the service.
void a_scheduled_message_is_never_spread_over_several_transmissions() {
    const auto exact = sysex7_words(2 + 342 * 6);
    std::size_t calls = 0;
    const auto fits = midi::wms::send_ump_in_chunks(exact, wms_limit, false, [&](const auto) {
        ++calls;
        return true;
    });
    TAUREON_REQUIRE(fits && fits.value().complete);
    TAUREON_REQUIRE(calls == 1);

    // 686 words: a 684-word prefix and the final SysEx7 packet would straddle two calls.
    const auto one_more = sysex7_words(2 + 342 * 6 + 1);
    calls = 0;
    const auto refused = midi::wms::send_ump_in_chunks(
        one_more, wms_limit, false, [&](const auto) {
            ++calls;
            return true;
        });
    TAUREON_REQUIRE(!refused);
    TAUREON_REQUIRE(refused.error().code == midi::MidiErrorCode::unsupported_capability);
    TAUREON_REQUIRE(calls == 0);
}

void send_result_flags_are_named() {
    using midi::wms::describe_send_results;
    TAUREON_REQUIRE(describe_send_results(0x10010000u) == "Failed|BufferFull");
    TAUREON_REQUIRE(describe_send_results(0x11000000u) == "Failed|TransmissionWordCountExceeded");
    TAUREON_REQUIRE(describe_send_results(0x10040000u) ==
                    "Failed|EndpointConnectionClosedOrInvalid");
    TAUREON_REQUIRE(describe_send_results(0x10000001u) == "Failed|unknown flags 1");
    TAUREON_REQUIRE(describe_send_results(0u) == "unknown flags 0");
}

// Issue #33 for WMS: smaller parts, a pause between them, progress and a stop.
void paced_parts_report_progress_and_honour_the_pause() {
    const auto dump = sysex7_words(2 + 100 * 6); // 200 words
    std::vector<std::size_t> progress;
    std::vector<std::size_t> sizes;
    midi::wms::ChunkPacing pacing;
    pacing.chunk_words = 64;
    pacing.delay = std::chrono::milliseconds(20);
    pacing.on_progress = [&](const std::size_t words) { progress.push_back(words); };
    const auto started = std::chrono::steady_clock::now();
    const auto outcome = midi::wms::send_ump_paced(dump, wms_limit, true, pacing, [&](const auto chunk) {
        sizes.push_back(chunk.size());
        return true;
    });
    const auto elapsed = std::chrono::steady_clock::now() - started;
    TAUREON_REQUIRE(outcome && outcome.value().complete && !outcome.value().stopped);
    TAUREON_REQUIRE(sizes == std::vector<std::size_t>({64, 64, 64, 8}));
    TAUREON_REQUIRE(progress == std::vector<std::size_t>({64, 128, 192, 200}));
    TAUREON_REQUIRE(elapsed >= std::chrono::milliseconds(60));
}

void a_stop_between_parts_ends_the_transfer() {
    const auto dump = sysex7_words(2 + 100 * 6);
    std::stop_source source;
    midi::wms::ChunkPacing pacing;
    pacing.chunk_words = 64;
    pacing.delay = std::chrono::seconds(10);
    pacing.stop = source.get_token();
    pacing.on_progress = [&](const std::size_t words) {
        if (words == 64) source.request_stop();
    };
    std::size_t calls = 0;
    const auto started = std::chrono::steady_clock::now();
    const auto outcome = midi::wms::send_ump_paced(dump, wms_limit, true, pacing, [&](const auto) {
        ++calls;
        return true;
    });
    TAUREON_REQUIRE(std::chrono::steady_clock::now() - started < std::chrono::seconds(2));
    TAUREON_REQUIRE(outcome && outcome.value().stopped && !outcome.value().complete);
    TAUREON_REQUIRE(outcome.value().accepted_words == 64);
    TAUREON_REQUIRE(calls == 1);

    // A stop before the first part sends nothing.
    calls = 0;
    const auto none = midi::wms::send_ump_paced(dump, wms_limit, true, pacing, [&](const auto) {
        ++calls;
        return true;
    });
    TAUREON_REQUIRE(none && none.value().stopped && calls == 0);
}

// Pacing never splits a packet and never applies to a scheduled message.
void pacing_keeps_packets_whole_and_skips_scheduled_messages() {
    const std::vector<std::uint32_t> flex{0xd0000000u, 1u, 2u, 3u, 0xd0000000u, 4u, 5u, 6u};
    midi::wms::ChunkPacing pacing;
    pacing.chunk_words = 1; // below the largest packet: parts of four words
    std::vector<std::size_t> sizes;
    const auto outcome = midi::wms::send_ump_paced(flex, wms_limit, true, pacing, [&](const auto chunk) {
        sizes.push_back(chunk.size());
        return true;
    });
    TAUREON_REQUIRE(outcome && outcome.value().complete);
    TAUREON_REQUIRE(sizes == std::vector<std::size_t>({4, 4}));

    const auto dump = sysex7_words(2 + 100 * 6);
    std::size_t calls = 0;
    const auto scheduled = midi::wms::send_ump_paced(dump, wms_limit, false, pacing, [&](const auto) {
        ++calls;
        return true;
    });
    TAUREON_REQUIRE(scheduled && scheduled.value().complete && calls == 1);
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
        mixed_sizes_at_the_real_limit_and_a_late_truncation();
        a_scheduled_message_is_never_spread_over_several_transmissions();
        send_result_flags_are_named();
        paced_parts_report_progress_and_honour_the_pause();
        a_stop_between_parts_ends_the_transfer();
        pacing_keeps_packets_whole_and_skips_scheduled_messages();
    });
}
