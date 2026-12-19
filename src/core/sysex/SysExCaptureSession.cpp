#include <taureon/core/sysex/SysExCaptureSession.hpp>

#include <taureon/core/midi/Ump.hpp>

#include <iterator>

namespace taureon::sysex {
namespace {

// A status byte that starts a complete channel or system common message. WinMM and
// the other byte-stream sources deliver such messages one per event.
bool starts_non_sysex_message(const std::uint8_t status) noexcept {
    return (status >= 0x80 && status <= 0xef) || (status >= 0xf1 && status <= 0xf6);
}

} // namespace

std::vector<SysExFrame> SysExCaptureSession::consume(const midi::MidiStreamEvent& event) {
    if (const auto* loss = std::get_if<midi::MidiDataLossEvent>(&event.payload)) {
        if (!loss->affects_sysex) return {};
        // WinMM carries MIDI 1.0 bytes only; WMS carries UMP only; an external transport
        // may carry either. A loss without a group may have hit any group.
        const bool bytes = loss->backend != midi::MidiBackend::windows_midi_services;
        const bool ump = loss->backend != midi::MidiBackend::winmm;
        if (bytes) midi1_parser_.notify_data_loss();
        if (ump) {
            if (loss->group) sysex7_assembler_.notify_data_loss(*loss->group);
            else sysex7_assembler_.notify_data_loss_all_groups();
        }
        return {};
    }

    const auto& message = std::get<midi::NativeMidiMessage>(event.payload);
    if (const auto* midi1 = std::get_if<midi::Midi1NativeMessage>(&message.data)) {
        if (!midi1->bytes.empty() && !midi1_parser_.inside_frame() &&
            starts_non_sysex_message(midi1->bytes.front())) {
            return {};
        }
        auto batch = midi1_parser_.consume(midi1->bytes);
        return std::move(batch.frames);
    }

    const auto& words = std::get<midi::UmpNativeMessage>(message.data).words;
    std::vector<SysExFrame> frames;
    for (std::size_t offset = 0; offset < words.size();) {
        const auto message_type = static_cast<std::uint8_t>((words[offset] >> 28u) & 0x0fu);
        const auto size = midi::ump_packet_word_count(words[offset]);
        if (offset + size > words.size()) break;
        if (message_type == 3) {
            auto produced = sysex7_assembler_.consume({words[offset], words[offset + 1]});
            frames.insert(frames.end(), std::make_move_iterator(produced.begin()),
                          std::make_move_iterator(produced.end()));
        }
        offset += size;
    }
    return frames;
}

std::vector<SysExFrame> SysExCaptureSession::finish() {
    auto frames = midi1_parser_.finish();
    auto ump_frames = sysex7_assembler_.finish();
    frames.insert(frames.end(), std::make_move_iterator(ump_frames.begin()),
                  std::make_move_iterator(ump_frames.end()));
    return frames;
}

void SysExCaptureSession::reset() noexcept {
    midi1_parser_.reset();
    sysex7_assembler_.reset();
}

std::vector<std::optional<std::uint8_t>> SysExCaptureSession::open_frames() const {
    std::vector<std::optional<std::uint8_t>> open;
    if (midi1_parser_.inside_frame()) open.emplace_back(std::nullopt);
    for (std::uint8_t group = 0; group < 16; ++group) {
        if (sysex7_assembler_.active(group)) open.emplace_back(group);
    }
    return open;
}

bool SysExCaptureSession::inside_frame() const noexcept {
    if (midi1_parser_.inside_frame()) return true;
    for (std::uint8_t group = 0; group < 16; ++group) {
        if (sysex7_assembler_.active(group)) return true;
    }
    return false;
}

} // namespace taureon::sysex
