#include "TestSupport.hpp"

#include <taureon/core/sysex/SysEx7.hpp>
#include <taureon/core/sysex/SysExCaptureSession.hpp>
#include "transports/wms/WmsReceiveQueue.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <variant>
#include <vector>

using namespace taureon;
using midi::wms::WmsReceiveQueue;

// Issue #34: WMS receive backlog in bytes, ordered overflow markers, and close() that
// leaves nothing behind for a later session. No WMS runtime is needed.
namespace {

std::vector<std::vector<std::uint32_t>> sysex7_packets(const std::size_t frame_size,
                                                       const std::uint8_t group) {
    std::vector<std::uint8_t> bytes(frame_size);
    bytes.front() = 0xf0;
    bytes.back() = 0xf7;
    for (std::size_t index = 1; index + 1 < frame_size; ++index) {
        bytes[index] = static_cast<std::uint8_t>((index * 3) & 0x7f);
    }
    const auto packets = sysex::encode_sysex7(
        {sysex::SysExFrameStatus::complete, bytes, {}, std::nullopt, false}, group);
    TAUREON_REQUIRE(packets);
    std::vector<std::vector<std::uint32_t>> result;
    for (const auto& packet : packets.value()) result.push_back({packet.word0, packet.word1});
    return result;
}

std::vector<midi::MidiStreamEvent> drain(WmsReceiveQueue& queue) {
    std::vector<midi::MidiStreamEvent> events;
    while (auto event = queue.pop()) events.push_back(std::move(*event));
    return events;
}

std::size_t losses(const std::vector<midi::MidiStreamEvent>& events,
                   const std::optional<std::uint8_t> group) {
    return static_cast<std::size_t>(std::count_if(events.begin(), events.end(), [&](const auto& e) {
        const auto* loss = std::get_if<midi::MidiDataLossEvent>(&e.payload);
        return loss != nullptr && loss->group == group;
    }));
}

// A 1 MiB SysEx arrives as one packet per callback while the worker is busy (nothing is
// popped). With the default backlog it is all kept and reassembles byte-exactly.
void a_one_mib_burst_fits_the_default_backlog() {
    WmsReceiveQueue queue([] {});
    const auto session = queue.open_session();
    const auto packets = sysex7_packets(1024 * 1024, 4);
    TAUREON_REQUIRE(packets.size() == 174763);
    for (const auto& words : packets) TAUREON_REQUIRE(queue.offer(session, words, 0));
    TAUREON_REQUIRE(queue.dropped() == 0);
    TAUREON_REQUIRE(queue.queued_bytes() == packets.size() * 8);

    sysex::SysExCaptureSession capture;
    std::vector<sysex::SysExFrame> frames;
    std::uint64_t expected_sequence = 0;
    for (const auto& event : drain(queue)) {
        TAUREON_REQUIRE(event.sequence == expected_sequence++);
        for (auto& frame : capture.consume(event)) frames.push_back(std::move(frame));
    }
    TAUREON_REQUIRE(frames.size() == 1);
    TAUREON_REQUIRE(frames.front().status == sysex::SysExFrameStatus::complete);
    TAUREON_REQUIRE(frames.front().bytes.size() == 1024 * 1024);
    TAUREON_REQUIRE(queue.queued_bytes() == 0);
}

// Beyond the limit: one marker per group and overflow phase, placed where the first
// drop happened. A message of that group that is queued again ends the phase.
void overflow_gives_one_ordered_marker_per_group_and_phase() {
    WmsReceiveQueue queue([] {}, 10 * 8); // ten SysEx7 packets
    const auto session = queue.open_session();
    const auto group3 = sysex7_packets(2 + 20 * 6, 3);
    const auto group5 = sysex7_packets(2 + 4 * 6, 5);

    for (std::size_t index = 0; index < 10; ++index) {
        TAUREON_REQUIRE(queue.offer(session, group3[index], 0));
    }
    for (std::size_t index = 10; index < 15; ++index) {
        TAUREON_REQUIRE(!queue.offer(session, group3[index], 0)); // one marker for all five
    }
    TAUREON_REQUIRE(!queue.offer(session, group5[0], 0));         // its own marker
    TAUREON_REQUIRE(queue.dropped() == 6);

    auto events = drain(queue);
    TAUREON_REQUIRE(events.size() == 12);
    TAUREON_REQUIRE(losses(events, 3) == 1);
    TAUREON_REQUIRE(losses(events, 5) == 1);
    TAUREON_REQUIRE(std::holds_alternative<midi::MidiDataLossEvent>(events[10].payload));

    // Room again: a group-3 packet is queued (phase ends), then a new overflow gets a
    // new marker after it.
    TAUREON_REQUIRE(queue.offer(session, group3[15], 0));
    for (std::size_t index = 0; index < 9; ++index) {
        TAUREON_REQUIRE(queue.offer(session, group5[1], 0));
    }
    TAUREON_REQUIRE(!queue.offer(session, group3[16], 0));
    TAUREON_REQUIRE(!queue.offer(session, group3[17], 0));
    events = drain(queue);
    TAUREON_REQUIRE(losses(events, 3) == 1);
    const auto* last = std::get_if<midi::MidiDataLossEvent>(&events.back().payload);
    TAUREON_REQUIRE(last != nullptr && last->group == 3 &&
                    last->reason == midi::MidiDataLossReason::queue_overflow);

    // The frame that lost packets is reported as affected, not as complete.
    WmsReceiveQueue replay([] {}, 10 * 8);
    const auto replay_session = replay.open_session();
    sysex::SysExCaptureSession capture;
    std::vector<sysex::SysExFrame> frames;
    // The worker is busy for the whole frame: ten packets fit, the rest is dropped.
    for (const auto& words : group3) static_cast<void>(replay.offer(replay_session, words, 0));
    for (const auto& event : drain(replay)) {
        for (auto& frame : capture.consume(event)) frames.push_back(std::move(frame));
    }
    for (auto& frame : capture.finish()) frames.push_back(std::move(frame));
    TAUREON_REQUIRE(!frames.empty());
    TAUREON_REQUIRE(std::none_of(frames.begin(), frames.end(), [](const auto& frame) {
        return frame.status == sysex::SysExFrameStatus::complete;
    }));
}

// Messages without a group (utility, stream) have their own overflow phase.
void ungrouped_messages_have_their_own_phase() {
    WmsReceiveQueue queue([] {}, 4);
    const auto session = queue.open_session();
    TAUREON_REQUIRE(queue.offer(session, {0x00000000u}, 0));
    TAUREON_REQUIRE(!queue.offer(session, {0x00000000u}, 0));
    TAUREON_REQUIRE(!queue.offer(session, {0xf0000000u, 0, 0, 0}, 0));
    const auto events = drain(queue);
    TAUREON_REQUIRE(losses(events, std::nullopt) == 1);
    TAUREON_REQUIRE(WmsReceiveQueue::group_of({0x20903c40u}) == std::uint8_t{0});
    TAUREON_REQUIRE(WmsReceiveQueue::group_of({0x37000000u, 0}) == std::uint8_t{7});
    TAUREON_REQUIRE(WmsReceiveQueue::group_of({0xda000000u, 0, 0, 0}) == std::uint8_t{10});
    TAUREON_REQUIRE(!WmsReceiveQueue::group_of({0x00000000u}).has_value());
    TAUREON_REQUIRE(!WmsReceiveQueue::group_of({}).has_value());
}

void a_read_failure_becomes_an_ordered_loss() {
    WmsReceiveQueue queue([] {});
    const auto session = queue.open_session();
    TAUREON_REQUIRE(queue.offer(session, {0x20903c40u}, 0));
    queue.record_failure(session, 2);
    const auto events = drain(queue);
    TAUREON_REQUIRE(events.size() == 2);
    const auto* loss = std::get_if<midi::MidiDataLossEvent>(&events[1].payload);
    TAUREON_REQUIRE(loss != nullptr && loss->group == std::uint8_t{2} &&
                    loss->reason == midi::MidiDataLossReason::backend_reported_loss &&
                    loss->affects_sysex);
}

// Producers keep calling while the session closes. Once close_session() has returned,
// nothing more is queued and wake is not called again; a reopened session sees only
// its own messages, even though the old producers keep trying.
void close_leaves_nothing_behind_for_a_later_session() {
    for (int round = 0; round < 20; ++round) {
        std::atomic<std::uint64_t> wakes{0};
        WmsReceiveQueue queue([&] { ++wakes; });
        const auto old_session = queue.open_session();
        std::atomic<bool> run{true};
        std::vector<std::thread> producers;
        for (std::uint32_t id = 0; id < 4; ++id) {
            producers.emplace_back([&, id] {
                std::uint32_t counter = 0;
                while (run) {
                    static_cast<void>(queue.offer(
                        old_session, {0x20900000u | id << 8 | (counter++ & 0x7f)}, 1));
                }
            });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        queue.close_session();
        const auto wakes_at_close = wakes.load();
        const auto old_events = drain(queue);
        TAUREON_REQUIRE(!old_events.empty());
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        TAUREON_REQUIRE(!queue.has_events());
        TAUREON_REQUIRE(wakes.load() == wakes_at_close);

        const auto new_session = queue.open_session();
        TAUREON_REQUIRE(new_session != old_session);
        TAUREON_REQUIRE(queue.offer(new_session, {0x20907f7fu}, 2));
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        run = false;
        for (auto& producer : producers) producer.join();
        const auto new_events = drain(queue);
        TAUREON_REQUIRE(new_events.size() == 1);
        const auto& message = std::get<midi::NativeMidiMessage>(new_events.front().payload);
        TAUREON_REQUIRE(std::get<midi::UmpNativeMessage>(message.data).words.front() ==
                        0x20907f7fu);
        TAUREON_REQUIRE(new_events.front().sequence == old_events.back().sequence + 1);
        TAUREON_REQUIRE(queue.late_callbacks() > 0);
        queue.close_session();
    }
}

} // namespace

int main() {
    return test::run([] {
        a_one_mib_burst_fits_the_default_backlog();
        overflow_gives_one_ordered_marker_per_group_and_phase();
        ungrouped_messages_have_their_own_phase();
        a_read_failure_becomes_an_ordered_loss();
        close_leaves_nothing_behind_for_a_later_session();
    });
}
