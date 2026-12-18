#include "TestSupport.hpp"

#include <taureon/core/midi/Ump.hpp>
#include <taureon/core/sysex/SysEx7.hpp>
#include <taureon/core/sysex/SysExCaptureSession.hpp>
#include <taureon/core/sysex/SysExStreamParser.hpp>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

using namespace taureon;

// Issue #36: UMP packet sizes, losses without a group, a limit for open frames, channel
// messages outside a frame, and a view of the frames still open. The cases G2/2 to G2/5
// are the audit's counter-checks from #29.
namespace {

midi::MidiStreamEvent ump(std::vector<std::uint32_t> words) {
    return {0, midi::NativeMidiMessage{midi::MidiBackend::windows_midi_services,
                                       midi::UmpNativeMessage{std::move(words)}, std::nullopt}};
}

midi::MidiStreamEvent bytes(std::vector<std::uint8_t> data,
                            const midi::MidiBackend backend = midi::MidiBackend::winmm) {
    return {0, midi::NativeMidiMessage{backend, midi::Midi1NativeMessage{std::move(data)},
                                       std::nullopt}};
}

midi::MidiStreamEvent loss(const midi::MidiBackend backend,
                           const std::optional<std::uint8_t> group) {
    return {0, midi::MidiDataLossEvent{backend, midi::MidiDataLossReason::queue_overflow, true,
                                       group, "test", std::nullopt}};
}

std::vector<sysex::UmpSysEx7Packet> packets(const std::size_t frame_size,
                                            const std::uint8_t group) {
    std::vector<std::uint8_t> frame(frame_size, 0x22);
    frame.front() = 0xf0;
    frame.back() = 0xf7;
    const auto encoded = sysex::encode_sysex7(
        {sysex::SysExFrameStatus::complete, frame, {}, std::nullopt, false}, group);
    TAUREON_REQUIRE(encoded);
    return encoded.value();
}

void packet_sizes_follow_the_specification() {
    constexpr std::size_t expected[16]{1, 1, 1, 2, 2, 4, 1, 1, 2, 2, 2, 3, 3, 4, 4, 4};
    for (std::uint32_t type = 0; type < 16; ++type) {
        TAUREON_REQUIRE(midi::ump_packet_word_count(type << 28u) == expected[type]);
    }
    TAUREON_REQUIRE(midi::ump_group(0x2a903c40u) == std::uint8_t{10});
    TAUREON_REQUIRE(midi::ump_group(0xd5000000u) == std::uint8_t{5});
    TAUREON_REQUIRE(!midi::ump_group(0x00000000u).has_value());
    TAUREON_REQUIRE(!midi::ump_group(0xf0000000u).has_value());
}

// G2/2: a type-0xA packet is two words, so the SysEx7 packet after it is still read.
void a_packet_after_message_type_a_is_read() {
    const auto complete = packets(5, 0).front();
    sysex::SysExCaptureSession capture;
    const auto frames = capture.consume(ump({0xa0000000u, 0u, complete.word0, complete.word1}));
    TAUREON_REQUIRE(frames.size() == 1);
    TAUREON_REQUIRE(frames.front().status == sysex::SysExFrameStatus::complete);
}

// G2/3: a WMS loss without a group taints the frame that was open in any group.
void a_loss_without_a_group_taints_every_group() {
    const auto all = packets(20, 6);
    sysex::SysExCaptureSession capture;
    static_cast<void>(capture.consume(ump({all[0].word0, all[0].word1})));
    static_cast<void>(capture.consume(loss(midi::MidiBackend::windows_midi_services, std::nullopt)));
    std::vector<sysex::SysExFrame> frames;
    for (std::size_t index = 1; index < all.size(); ++index) {
        for (auto& frame : capture.consume(ump({all[index].word0, all[index].word1}))) {
            frames.push_back(std::move(frame));
        }
    }
    TAUREON_REQUIRE(frames.size() == 1);
    TAUREON_REQUIRE(frames.front().status == sysex::SysExFrameStatus::malformed);
    TAUREON_REQUIRE(frames.front().affected_by_data_loss);

    // Without a following frame it is reported once at the end, not once per group.
    sysex::SysExCaptureSession quiet;
    static_cast<void>(quiet.consume(loss(midi::MidiBackend::windows_midi_services, std::nullopt)));
    const auto at_end = quiet.finish();
    TAUREON_REQUIRE(at_end.size() == 1);
    TAUREON_REQUIRE(at_end.front().affected_by_data_loss && !at_end.front().group);

    // A WinMM loss stays with the byte stream and adds no UMP report.
    sysex::SysExCaptureSession winmm;
    static_cast<void>(winmm.consume(loss(midi::MidiBackend::winmm, std::nullopt)));
    TAUREON_REQUIRE(winmm.finish().size() == 1);
}

// G2/4: complete channel messages outside a frame are not SysEx and produce no frames;
// a status byte that breaks a frame is still reported.
void channel_messages_outside_a_frame_are_left_out() {
    sysex::SysExCaptureSession capture;
    std::size_t frames = 0;
    for (int index = 0; index < 1000; ++index) {
        frames += capture.consume(bytes({0x90, 0x3c, 0x40})).size();
    }
    frames += capture.consume(bytes({0xb0, 0x07, 0x64})).size();
    frames += capture.consume(bytes({0xf2, 0x00, 0x10})).size();
    TAUREON_REQUIRE(frames == 0);

    const auto sysex = capture.consume(bytes({0xf0, 0x7d, 0x01, 0xf7}));
    TAUREON_REQUIRE(sysex.size() == 1 && sysex.front().status == sysex::SysExFrameStatus::complete);

    static_cast<void>(capture.consume(bytes({0xf0, 0x7d, 0x02})));
    const auto broken = capture.consume(bytes({0x90, 0x3c, 0x40}));
    TAUREON_REQUIRE(!broken.empty());
    TAUREON_REQUIRE(broken.front().status == sysex::SysExFrameStatus::malformed);
    TAUREON_REQUIRE(broken.front().bytes == std::vector<std::uint8_t>({0xf0, 0x7d, 0x02, 0x90}));

    // Stray bytes outside a frame are still errors.
    const auto stray = capture.consume(bytes({0x3c, 0x40}));
    TAUREON_REQUIRE(stray.size() == 2);
}

// G2/5: an open frame cannot grow without bound, in the byte stream or in a group.
void open_frames_are_limited() {
    sysex::SysExStreamParser parser(64);
    std::vector<std::uint8_t> long_frame(1000, 0x55);
    long_frame.front() = 0xf0;
    const auto batch = parser.consume(long_frame);
    TAUREON_REQUIRE(batch.frames.size() == 1);
    TAUREON_REQUIRE(batch.frames.front().status == sysex::SysExFrameStatus::malformed);
    TAUREON_REQUIRE(batch.frames.front().bytes.size() == 63);
    TAUREON_REQUIRE(batch.frames.front().issue.find("resource_limit_exceeded") != std::string::npos);
    // The rest of that frame is skipped; the next frame is read normally.
    const auto after = parser.consume(std::vector<std::uint8_t>{0x55, 0x55, 0xf7, 0xf0, 0x01, 0xf7});
    TAUREON_REQUIRE(after.frames.size() == 1);
    TAUREON_REQUIRE(after.frames.front().status == sysex::SysExFrameStatus::complete);

    // Exactly the limit is still a complete frame.
    sysex::SysExStreamParser exact(8);
    const auto fits = exact.consume(std::vector<std::uint8_t>{0xf0, 1, 2, 3, 4, 5, 6, 0xf7});
    TAUREON_REQUIRE(fits.frames.size() == 1 &&
                    fits.frames.front().status == sysex::SysExFrameStatus::complete);

    sysex::SysEx7Assembler assembler(64);
    std::vector<sysex::SysExFrame> frames;
    for (const auto& packet : packets(1000, 2)) {
        for (auto& frame : assembler.consume(packet)) frames.push_back(std::move(frame));
    }
    for (const auto& packet : packets(10, 2)) {
        for (auto& frame : assembler.consume(packet)) frames.push_back(std::move(frame));
    }
    TAUREON_REQUIRE(frames.size() == 2);
    TAUREON_REQUIRE(frames[0].status == sysex::SysExFrameStatus::malformed);
    TAUREON_REQUIRE(frames[0].bytes.size() <= 64);
    TAUREON_REQUIRE(frames[1].status == sysex::SysExFrameStatus::complete);
    TAUREON_REQUIRE(assembler.finish().empty());
}

// The default limit leaves the existing large frames alone.
void the_default_limit_accepts_one_mebibyte() {
    std::vector<std::uint8_t> frame(1024 * 1024 + 257, 0x11);
    frame.front() = 0xf0;
    frame.back() = 0xf7;
    sysex::SysExStreamParser parser;
    const auto batch = parser.consume(frame);
    TAUREON_REQUIRE(batch.frames.size() == 1);
    TAUREON_REQUIRE(batch.frames.front().status == sysex::SysExFrameStatus::complete);
}

// Frames still open can be listed without copying the session.
void open_frames_can_be_listed() {
    sysex::SysExCaptureSession capture;
    TAUREON_REQUIRE(!capture.inside_frame() && capture.open_frames().empty());
    static_cast<void>(capture.consume(bytes({0xf0, 0x7d})));
    const auto group9 = packets(20, 9);
    static_cast<void>(capture.consume(ump({group9[0].word0, group9[0].word1})));
    const auto open = capture.open_frames();
    TAUREON_REQUIRE(open.size() == 2);
    TAUREON_REQUIRE(!open[0].has_value());
    TAUREON_REQUIRE(open[1] == std::uint8_t{9});
    TAUREON_REQUIRE(capture.inside_frame());
    static_cast<void>(capture.consume(bytes({0xf7})));
    TAUREON_REQUIRE(capture.open_frames().size() == 1);
}

} // namespace

int main() {
    return test::run([] {
        packet_sizes_follow_the_specification();
        a_packet_after_message_type_a_is_read();
        a_loss_without_a_group_taints_every_group();
        channel_messages_outside_a_frame_are_left_out();
        open_frames_are_limited();
        the_default_limit_accepts_one_mebibyte();
        open_frames_can_be_listed();
    });
}
