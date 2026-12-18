#pragma once

#include <taureon/core/midi/MidiTypes.hpp>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

// The receive side of the WMS transport between the native MessageReceived callback and
// the transport worker. It is free of WinRT so that its ordering, backlog and close rules
// are built and tested on every platform.
namespace taureon::midi::wms {

class WmsReceiveQueue {
public:
    // Words waiting for the worker, at four bytes each, may not exceed backlog_bytes.
    // The default holds a 1 MiB SysEx (about 1.4 MB of SysEx7 words) with room to spare.
    static constexpr std::size_t default_backlog_bytes = 4u * 1024u * 1024u;

    // wake is called, outside the queue's lock, after an event was added. It is never
    // called once close_session() has returned.
    explicit WmsReceiveQueue(std::function<void()> wake,
                             const std::size_t backlog_bytes = default_backlog_bytes)
        : wake_(std::move(wake)), backlog_bytes_(backlog_bytes) {}

    WmsReceiveQueue(const WmsReceiveQueue&) = delete;
    WmsReceiveQueue& operator=(const WmsReceiveQueue&) = delete;

    // Starts accepting messages for a new session and returns its id. Callbacks capture
    // the id; one from an earlier session is rejected even after a reopen.
    [[nodiscard]] std::uint64_t open_session() {
        std::scoped_lock lock(mutex_);
        accepting_ = true;
        return ++session_;
    }

    // Stops accepting and waits for every offer() that is still adding an event or
    // calling wake. When it returns, no offer() of any session adds anything or calls
    // wake again; what was accepted before can still be popped.
    void close_session() {
        std::unique_lock lock(mutex_);
        accepting_ = false;
        idle_.wait(lock, [this] { return in_flight_ == 0; });
    }

    // Called by the native callback. Returns false if the message was not queued:
    // the session is closed or stale, or the backlog is full (then the loss is queued
    // in its place).
    bool offer(const std::uint64_t session, std::vector<std::uint32_t> words,
               const std::uint64_t timestamp) {
        ++native_callbacks_;
        const auto group = group_of(words);
        bool accepted = false;
        {
            std::scoped_lock lock(mutex_);
            if (!accepting_ || session != session_) {
                ++late_callbacks_;
                return false;
            }
            auto& phase = overflow_phase_[slot(group)];
            const auto bytes = words.size() * sizeof(std::uint32_t);
            if (queued_bytes_ + bytes > backlog_bytes_) {
                ++dropped_;
                // One marker per group and overflow phase. The phase ends with the next
                // message of that group that is queued, so a later drop gets a new marker
                // before the data that follows it.
                if (phase) return false;
                phase = true;
                push_locked({0, MidiDataLossEvent{MidiBackend::windows_midi_services,
                                                  MidiDataLossReason::queue_overflow, true,
                                                  group, "WMS receive backlog overflow",
                                                  std::nullopt}},
                            0);
            } else {
                phase = false;
                push_locked({0, NativeMidiMessage{MidiBackend::windows_midi_services,
                                                  UmpNativeMessage{std::move(words)},
                                                  MidiTimestamp{timestamp, "wms-native-ticks"}}},
                            bytes);
                accepted = true;
            }
            ++in_flight_;
        }
        finish_offer();
        return accepted;
    }

    // Called by the native callback when it could not read a message: the stream carries
    // an ordered loss for the route's group instead of silently missing data.
    void record_failure(const std::uint64_t session, const std::optional<std::uint8_t> group) {
        ++native_callbacks_;
        {
            std::scoped_lock lock(mutex_);
            ++dropped_;
            if (!accepting_ || session != session_) return;
            push_locked({0, MidiDataLossEvent{MidiBackend::windows_midi_services,
                                              MidiDataLossReason::backend_reported_loss, true,
                                              group, "WMS message could not be read",
                                              std::nullopt}},
                        0);
            ++in_flight_;
        }
        finish_offer();
    }

    [[nodiscard]] std::optional<MidiStreamEvent> pop() {
        std::scoped_lock lock(mutex_);
        if (events_.empty()) return std::nullopt;
        auto entry = std::move(events_.front());
        events_.pop_front();
        queued_bytes_ -= entry.second;
        return std::move(entry.first);
    }

    [[nodiscard]] bool has_events() const {
        std::scoped_lock lock(mutex_);
        return !events_.empty();
    }

    [[nodiscard]] std::size_t queued_bytes() const {
        std::scoped_lock lock(mutex_);
        return queued_bytes_;
    }

    [[nodiscard]] std::uint64_t native_callbacks() const noexcept { return native_callbacks_; }
    [[nodiscard]] std::uint64_t late_callbacks() const noexcept { return late_callbacks_; }
    [[nodiscard]] std::uint64_t dropped() const noexcept { return dropped_; }
    [[nodiscard]] std::uint64_t high_water_mark() const noexcept { return high_water_; }

    // UMP message types that carry a group in bits 24..27 (UMP 1.1.2): system, MIDI 1.0
    // and 2.0 channel voice, data (SysEx7, SysEx8/MDS) and flex data.
    [[nodiscard]] static std::optional<std::uint8_t> group_of(
        const std::vector<std::uint32_t>& words) noexcept {
        if (words.empty()) return std::nullopt;
        const auto type = (words.front() >> 28u) & 0x0Fu;
        if ((type >= 0x1 && type <= 0x5) || type == 0xD) {
            return static_cast<std::uint8_t>((words.front() >> 24u) & 0x0Fu);
        }
        return std::nullopt;
    }

private:
    static std::size_t slot(const std::optional<std::uint8_t> group) noexcept {
        return group ? *group : 16;
    }

    // The sequence number is given under the same lock that fixes the order.
    void push_locked(MidiStreamEvent event, const std::size_t bytes) {
        event.sequence = next_sequence_++;
        events_.emplace_back(std::move(event), bytes);
        queued_bytes_ += bytes;
        const auto depth = static_cast<std::uint64_t>(events_.size());
        if (depth > high_water_) high_water_ = depth;
    }

    void finish_offer() {
        try {
            wake_();
        } catch (...) {
        }
        {
            std::scoped_lock lock(mutex_);
            --in_flight_;
        }
        idle_.notify_all();
    }

    std::function<void()> wake_;
    const std::size_t backlog_bytes_;
    mutable std::mutex mutex_;
    std::condition_variable idle_;
    std::deque<std::pair<MidiStreamEvent, std::size_t>> events_;
    std::array<bool, 17> overflow_phase_{};
    std::size_t queued_bytes_{};
    std::size_t in_flight_{};
    std::uint64_t session_{};
    bool accepting_{};
    std::uint64_t next_sequence_{};
    std::atomic<std::uint64_t> native_callbacks_{0};
    std::atomic<std::uint64_t> late_callbacks_{0};
    std::atomic<std::uint64_t> dropped_{0};
    std::atomic<std::uint64_t> high_water_{0};
};

} // namespace taureon::midi::wms
