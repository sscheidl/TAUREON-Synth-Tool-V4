#include <taureon/transports/winmm/WinmmTransport.hpp>

#include "WinmmNativeApi.hpp"
#include <taureon/core/midi/RouteResolver.hpp>

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace taureon::midi::winmm {
namespace {

std::string utf8(const std::wstring& value) {
    if (value.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                                         static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
                        static_cast<int>(value.size()), result.data(), size, nullptr, nullptr);
    return result;
}

MidiError native_error(const MidiErrorCode code, std::string operation, const MMRESULT result) {
    wchar_t text[MAXERRORLENGTH]{};
    std::string message = operation + " failed";
    if (midiInGetErrorTextW(result, text, MAXERRORLENGTH) == MMSYSERR_NOERROR) {
        message += ": " + utf8(text);
    }
    return {code, std::move(message), std::move(operation), static_cast<std::int64_t>(result)};
}

MidiError resolution_error(const RouteResolutionStatus status) {
    if (status == RouteResolutionStatus::missing) {
        return {MidiErrorCode::endpoint_missing, "WinMM route is missing", {}, std::nullopt};
    }
    if (status == RouteResolutionStatus::ambiguous) {
        return {MidiErrorCode::endpoint_ambiguous, "WinMM route is ambiguous", {}, std::nullopt};
    }
    return {MidiErrorCode::invalid_route, "WinMM route is invalid", {}, std::nullopt};
}

// Results with which WinMM reports that the device behind an open handle is gone.
bool indicates_removed_device(const MMRESULT result) noexcept {
    return result == MMSYSERR_NODRIVER || result == MIDIERR_NODEVICE ||
           result == MMSYSERR_BADDEVICEID;
}

MidiError disconnected_error(std::string operation, const MMRESULT result) {
    auto error = native_error(MidiErrorCode::transport_disconnected, std::move(operation), result);
    error.message += "; the device is no longer available";
    return error;
}

WinmmTransportApiPtr require_native_api(WinmmTransportApiPtr native_api) {
    if (!native_api) throw std::invalid_argument("WinMM native API must not be null");
    return native_api;
}

} // namespace

struct WinmmTransport::Impl {
    struct CallbackContext {
        explicit CallbackContext(Impl* owner) : target(owner) {}

        Impl* acquire() noexcept {
            std::scoped_lock lock(mutex);
            if (target == nullptr) return nullptr;
            ++active;
            return target;
        }

        void release() noexcept {
            std::scoped_lock lock(mutex);
            --active;
            if (active == 0) quiesced.notify_all();
        }

        void detach_and_wait() noexcept {
            std::unique_lock lock(mutex);
            target = nullptr;
            quiesced.wait(lock, [this] { return active == 0; });
        }

        std::mutex mutex;
        std::condition_variable quiesced;
        Impl* target{};
        std::size_t active{};
    };

    class CallbackLease {
    public:
        explicit CallbackLease(CallbackContext* context) noexcept
            : context_(context), target_(context_ == nullptr ? nullptr : context_->acquire()) {}
        ~CallbackLease() {
            if (target_ != nullptr) context_->release();
        }

        CallbackLease(const CallbackLease&) = delete;
        CallbackLease& operator=(const CallbackLease&) = delete;

        [[nodiscard]] Impl* target() const noexcept { return target_; }

    private:
        CallbackContext* context_{};
        Impl* target_{};
    };

    // What the native input callback records: plain data in a preallocated ring. The
    // callback makes no WinMM call, allocates nothing and runs no transport logic.
    struct NativeEvent {
        enum class Kind : std::uint8_t { message, overflow };
        Kind kind{Kind::message};
        bool accepted{};
        UINT message{};
        DWORD_PTR parameter{};
        DWORD_PTR timestamp{};
    };

    // One entry of the ordered stream on its way to the handlers.
    struct CallbackEvent {
        enum class Kind { data, data_loss };

        std::uint64_t sequence{};
        Kind kind{Kind::data};
        bool long_data{};
        DWORD_PTR timestamp{};
        std::vector<std::uint8_t> bytes;
        MidiDataLossEvent loss;
    };

    WinmmTransportApiPtr native_api;
    HMIDIIN input_handle{};
    HMIDIOUT output_handle{};
    // Input has its own thread. The native callback only records what happened, in
    // arrival order, in receive_ring. The receiver copies long data, hands the header
    // back to the driver and publishes the ordered stream to the worker, which alone runs
    // handlers. A blocking send or a slow handler on the worker therefore cannot leave
    // the driver without a buffer, and no WinMM function is called from the callback.
    //
    // receive_mutex guards the ring; input_mutex guards input_buffers and the headers'
    // state and is what close() takes to stop requeueing before it resets the device.
    // Neither is held together with the other, with queue_mutex or across a handler.
    std::mutex receive_mutex;
    std::condition_variable receive_changed;  // the ring gained an entry, or stopping
    std::condition_variable receive_progress; // the receiver finished an entry
    std::vector<NativeEvent> receive_ring;
    std::size_t receive_head{};
    std::size_t receive_count{};
    std::size_t receive_header_reserve{};
    std::size_t receive_marker_reserve{};
    bool receive_busy{};
    bool receive_stopping{};
    // A loss the ring or the stream could not record at the time; the receiver, or
    // close(), turns it into an ordered marker at the next opportunity.
    std::atomic<bool> unreported_receive_loss{false};
    std::mutex input_mutex;
    std::vector<std::unique_ptr<WinmmInputBuffer>> input_buffers;
    std::atomic<std::size_t> submitted_inputs{0};
    std::atomic<std::size_t> queued_long_bytes{0};
    std::size_t input_backlog_bytes{WinmmInputPool{}.backlog_bytes};
    std::vector<std::unique_ptr<WinmmOutputBuffer>> output_buffers;
    std::unique_ptr<CallbackContext> callback_context;
    std::atomic<bool> application_callbacks_enabled{false};

    // A device that goes away while open (MIM_CLOSE/MOM_CLOSE without close(), or a
    // send result that names a removed device) makes the route unavailable: state()
    // reports failed, sends fail, and the endpoint handler gets one
    // selected_route_unavailable per lost route. The transport never reopens anything.
    std::atomic<bool> route_lost{false};
    std::atomic<bool> output_lost{false};
    std::atomic<bool> closing{false};
    bool receive_loss_pending{};  // queue_mutex
    bool transmit_loss_pending{}; // queue_mutex
    std::optional<MidiRouteIdentity> opened_receive;  // worker
    std::optional<MidiRouteIdentity> opened_transmit; // worker
    bool receive_loss_reported{};  // worker
    bool transmit_loss_reported{}; // worker
    std::atomic<bool> accepting_callbacks{false};
    std::atomic<std::uint64_t> native_callbacks{0};
    std::atomic<std::uint64_t> delivered_messages{0};
    std::atomic<std::uint64_t> transmitted_messages{0};
    std::atomic<std::uint64_t> dropped_callbacks{0};
    std::atomic<std::uint64_t> callbacks_after_acceptance_closed{0};
    std::atomic<std::uint64_t> queue_high_water_mark{0};
    std::atomic<std::uint64_t> next_stream_sequence{0};

    std::mutex queue_mutex;
    std::condition_variable queue_changed;
    std::deque<std::function<void()>> commands;
    std::deque<CallbackEvent> callbacks;
    std::deque<MIDIHDR*> output_completions;
    bool stopping{};
    std::thread worker;
    std::thread receiver;

    std::mutex handler_mutex;
    MidiMessageHandler message_handler;
    MidiStreamEventHandler stream_event_handler;
    EndpointChangeHandler endpoint_handler;

    struct FailedNativeState {
        WinmmTransportApiPtr native_api;
        HMIDIIN input_handle{};
        HMIDIOUT output_handle{};
        std::vector<std::unique_ptr<WinmmInputBuffer>> input_buffers;
        std::vector<std::unique_ptr<WinmmOutputBuffer>> output_buffers;
        std::unique_ptr<CallbackContext> callback_context;
    };

    // Allocated up front so a low-memory condition cannot make the destructor release
    // memory that a native handle may still reference after a failed close.
    std::unique_ptr<FailedNativeState> failed_native_state{
        std::make_unique<FailedNativeState>()};

    void ensure_callback_context() {
        if (!callback_context) callback_context = std::make_unique<CallbackContext>(this);
    }

    void detach_callback_context() noexcept {
        if (callback_context) callback_context->detach_and_wait();
    }

    void preserve_failed_native_state() noexcept {
        if (!input_handle && !output_handle) return;
        failed_native_state->native_api = std::move(native_api);
        failed_native_state->input_handle = input_handle;
        failed_native_state->output_handle = output_handle;
        failed_native_state->input_buffers = std::move(input_buffers);
        failed_native_state->output_buffers = std::move(output_buffers);
        failed_native_state->callback_context = std::move(callback_context);
        input_handle = nullptr;
        output_handle = nullptr;

        // A failed WinMM close means the driver may still own the handles, callback
        // context, and MIDIHDR storage. Releasing any of them would permit a late
        // native callback or buffer access to touch freed memory. Intentionally keep
        // this bounded per-transport state alive until process exit instead.
        static_cast<void>(failed_native_state.release());
    }

    static CallbackEvent loss_event(const MidiDataLossReason reason, const bool affects_sysex,
                                    std::string detail,
                                    const std::optional<std::int64_t> native_code = std::nullopt) {
        CallbackEvent event;
        event.kind = CallbackEvent::Kind::data_loss;
        event.loss = {MidiBackend::winmm, reason, affects_sysex, std::nullopt, std::move(detail),
                      native_code};
        return event;
    }

    // Appends entries to the ordered stream. Called by the receiver, and by close() once
    // the receiver is idle, so the entries of one call stay together and the overflow
    // marker can be coalesced on the true end of the stream. Short messages beyond the
    // queue capacity and long data beyond the backlog limit become one ordered marker
    // per run; loss entries are never dropped.
    void publish(std::vector<CallbackEvent>& events) {
        {
            std::scoped_lock lock(queue_mutex);
            constexpr std::size_t short_capacity = 1024;
            for (auto& event : events) {
                bool overflow_marker = event.kind == CallbackEvent::Kind::data_loss &&
                                       event.loss.reason == MidiDataLossReason::queue_overflow;
                if (event.kind == CallbackEvent::Kind::data) {
                    const bool dropped =
                        event.long_data
                            ? queued_long_bytes.load(std::memory_order_relaxed) +
                                      event.bytes.size() > input_backlog_bytes
                            : callbacks.size() >= short_capacity;
                    if (dropped) {
                        ++dropped_callbacks;
                        event = loss_event(MidiDataLossReason::queue_overflow, true,
                                           event.long_data ?
                                               "WinMM long-message backlog overflow" :
                                               "WinMM callback queue overflow");
                        overflow_marker = true;
                    }
                }
                // Consecutive drops share one marker. Anything else queued in between
                // (notably long data) ends the run, so a later drop gets a new marker
                // before the frame data that follows it.
                if (overflow_marker && !callbacks.empty() &&
                    callbacks.back().kind == CallbackEvent::Kind::data_loss &&
                    callbacks.back().loss.reason == MidiDataLossReason::queue_overflow) {
                    continue;
                }
                event.sequence = next_stream_sequence.fetch_add(1, std::memory_order_relaxed);
                if (event.kind == CallbackEvent::Kind::data && event.long_data) {
                    queued_long_bytes.fetch_add(event.bytes.size(), std::memory_order_relaxed);
                }
                callbacks.push_back(std::move(event));
            }
            const auto depth = static_cast<std::uint64_t>(callbacks.size());
            auto high_water = queue_high_water_mark.load(std::memory_order_relaxed);
            while (depth > high_water &&
                   !queue_high_water_mark.compare_exchange_weak(
                       high_water, depth, std::memory_order_relaxed)) {}
        }
        queue_changed.notify_one();
    }

    // Returns the header to the driver and describes what it carried. The header goes
    // back whether or not its bytes could be copied; whatever cannot be delivered is
    // reported as an ordered loss. Sets returned_header when a submitted header came
    // back and was not submitted again.
    void process_header(const NativeEvent& native, std::vector<CallbackEvent>& events,
                        bool& returned_header) {
        bool known = false;
        bool had_bytes = false;
        bool deliverable = false;
        bool copy_failed = false;
        bool requeue_failed = false;
        std::optional<std::int64_t> requeue_code;
        std::vector<std::uint8_t> bytes;
        {
            // close() clears accepting_callbacks under this lock before it resets the
            // device: no midiInAddBuffer starts after that, none is in flight then.
            std::scoped_lock input_lock(input_mutex);
            const bool accepting = accepting_callbacks.load(std::memory_order_acquire);
            auto* header = reinterpret_cast<MIDIHDR*>(native.parameter);
            for (auto& buffer : input_buffers) {
                if (buffer->native_header() != header) continue;
                if (!buffer->submitted()) break; // returned twice, or stale
                known = true;
                buffer->mark_returned();
                returned_header = true;
                had_bytes = buffer->recorded_size() != 0;
                deliverable = native.message == MIM_LONGDATA && native.accepted && accepting;
                if (deliverable && had_bytes) {
                    try {
                        bytes = buffer->recorded_bytes();
                    } catch (const std::bad_alloc&) {
                        copy_failed = true;
                    }
                }
                if (accepting) {
                    try {
                        const auto submitted = buffer->submit();
                        if (submitted) {
                            returned_header = false;
                        } else {
                            requeue_failed = true;
                            requeue_code = submitted.error().native_code;
                        }
                    } catch (const std::bad_alloc&) {
                        requeue_failed = !buffer->submitted();
                        returned_header = requeue_failed;
                    }
                }
                break;
            }
        }
        if (!known) {
            ++callbacks_after_acceptance_closed;
            return;
        }
        if (native.message == MIM_LONGERROR) {
            ++dropped_callbacks;
            events.push_back(loss_event(MidiDataLossReason::native_long_error, true,
                                        "WinMM reported invalid or incomplete long-message data"));
        } else if (copy_failed) {
            ++dropped_callbacks;
            events.push_back(loss_event(MidiDataLossReason::backend_reported_loss, true,
                                        "WinMM long-message bytes could not be copied"));
        } else if (!bytes.empty()) {
            CallbackEvent data;
            data.long_data = true;
            data.timestamp = native.timestamp;
            data.bytes = std::move(bytes);
            events.push_back(std::move(data));
        } else if (had_bytes && !deliverable) {
            ++dropped_callbacks;
            events.push_back(loss_event(
                MidiDataLossReason::shutdown_discarded_data, true,
                "WinMM returned undelivered long-message bytes during shutdown"));
        }
        if (requeue_failed) {
            ++dropped_callbacks;
            events.push_back(loss_event(MidiDataLossReason::input_requeue_failure, true,
                                        "WinMM failed to requeue an input MIDIHDR",
                                        requeue_code));
        }
    }

    void process_native(const NativeEvent& native) noexcept {
        bool returned_header = false;
        try {
            std::vector<CallbackEvent> events;
            if (unreported_receive_loss.exchange(false, std::memory_order_acq_rel)) {
                events.push_back(loss_event(MidiDataLossReason::queue_overflow, true,
                                            "WinMM callback queue overflow"));
            }
            if (native.kind == NativeEvent::Kind::overflow) {
                events.push_back(loss_event(MidiDataLossReason::queue_overflow, true,
                                            "WinMM callback queue overflow"));
            } else if (native.message == MIM_ERROR) {
                ++dropped_callbacks;
                events.push_back(loss_event(MidiDataLossReason::native_short_error, false,
                                            "WinMM reported an invalid short MIDI message"));
            } else if (native.message == MIM_DATA) {
                const auto packed = static_cast<DWORD>(native.parameter);
                const auto size = short_message_size(static_cast<std::uint8_t>(packed & 0xFFu));
                if (size == 0) {
                    ++dropped_callbacks;
                    events.push_back(loss_event(
                        MidiDataLossReason::native_short_error, false,
                        "WinMM delivered an invalid packed short MIDI message"));
                } else {
                    CallbackEvent data;
                    data.timestamp = native.timestamp;
                    data.bytes.resize(size);
                    for (std::size_t index = 0; index < size; ++index) {
                        data.bytes[index] =
                            static_cast<std::uint8_t>((packed >> (index * 8u)) & 0xFFu);
                    }
                    events.push_back(std::move(data));
                }
            } else {
                process_header(native, events, returned_header);
            }
            if (!events.empty()) publish(events);
        } catch (...) {
            // Out of memory while describing or queueing: keep the loss for a later
            // ordered marker instead of letting the stream look intact.
            ++dropped_callbacks;
            unreported_receive_loss.store(true, std::memory_order_release);
        }
        // Only now does the header count as returned: close() waits for this, so what
        // the header carried has been published (or recorded as a loss) by then.
        if (returned_header) submitted_inputs.fetch_sub(1, std::memory_order_acq_rel);
    }

    void receiver_main() noexcept {
        for (;;) {
            NativeEvent native;
            {
                std::unique_lock lock(receive_mutex);
                receive_changed.wait(lock,
                                     [this] { return receive_stopping || receive_count != 0; });
                if (receive_count == 0) break;
                native = receive_ring[receive_head];
                receive_head = (receive_head + 1) % receive_ring.size();
                --receive_count;
                receive_busy = true;
            }
            process_native(native);
            {
                std::scoped_lock lock(receive_mutex);
                receive_busy = false;
            }
            receive_progress.notify_all();
        }
    }

    explicit Impl(WinmmTransportApiPtr api)
        : native_api(std::move(api)), worker([this] { worker_main(); }),
          receiver([this] { receiver_main(); }) {}

    ~Impl() {
        static_cast<void>(invoke([this] { return close_on_worker(); }));
        application_callbacks_enabled.store(false, std::memory_order_release);
        detach_callback_context();
        {
            std::scoped_lock lock(queue_mutex);
            stopping = true;
        }
        queue_changed.notify_all();
        if (worker.joinable()) worker.join();
        {
            std::scoped_lock lock(receive_mutex);
            receive_stopping = true;
        }
        receive_changed.notify_all();
        if (receiver.joinable()) receiver.join();
        preserve_failed_native_state();
    }

    template <typename Function>
    auto invoke(Function&& function) -> decltype(function()) {
        using Return = decltype(function());
        auto task = std::make_shared<std::packaged_task<Return()>>(std::forward<Function>(function));
        auto future = task->get_future();
        {
            std::scoped_lock lock(queue_mutex);
            commands.emplace_back([task] { (*task)(); });
        }
        queue_changed.notify_one();
        return future.get();
    }

    static void CALLBACK input_callback(HMIDIIN, const UINT message, const DWORD_PTR instance,
                                        const DWORD_PTR parameter,
                                        const DWORD_PTR timestamp) noexcept {
        if (message != MIM_DATA && message != MIM_LONGDATA &&
            message != MIM_ERROR && message != MIM_LONGERROR && message != MIM_CLOSE) {
            return;
        }
        CallbackLease lease(reinterpret_cast<CallbackContext*>(instance));
        auto* self = lease.target();
        if (self == nullptr) return;
        if (message == MIM_CLOSE) {
            // Our own midiInClose sends it too; close_on_worker sets closing first.
            self->note_route_lost(MidiDirection::input);
            return;
        }
        ++self->native_callbacks;
        const bool header_completion = message == MIM_LONGDATA || message == MIM_LONGERROR;
        const bool accepted = self->accepting_callbacks.load(std::memory_order_acquire);
        if (!accepted && !header_completion) {
            ++self->callbacks_after_acceptance_closed;
            return;
        }
        bool wake = false;
        try {
            // Arrival order is fixed here, under one lock, before any other work: the
            // receiver reads the ring strictly in this order.
            std::scoped_lock lock(self->receive_mutex);
            const auto capacity = self->receive_ring.size();
            const auto free_slots = capacity - self->receive_count;
            const auto push = [&](const NativeEvent& event) {
                self->receive_ring[(self->receive_head + self->receive_count) % capacity] = event;
                ++self->receive_count;
                wake = true;
            };
            const NativeEvent event{NativeEvent::Kind::message, accepted, message, parameter,
                                    timestamp};
            if (header_completion) {
                // A slot is reserved for every header the driver can hold.
                if (free_slots != 0) {
                    push(event);
                } else {
                    ++self->dropped_callbacks;
                    self->unreported_receive_loss.store(true, std::memory_order_release);
                }
            } else if (free_slots > self->receive_header_reserve + self->receive_marker_reserve) {
                push(event);
            } else {
                // Droppable traffic gives way to header completions. One marker per run
                // of drops keeps the loss ordered.
                ++self->dropped_callbacks;
                const bool run_marked =
                    self->receive_count != 0 &&
                    self->receive_ring[(self->receive_head + self->receive_count - 1) % capacity]
                            .kind == NativeEvent::Kind::overflow;
                if (!run_marked) {
                    if (free_slots > self->receive_header_reserve) {
                        push({NativeEvent::Kind::overflow, true, 0, 0, 0});
                    } else {
                        self->unreported_receive_loss.store(true, std::memory_order_release);
                    }
                }
            }
        } catch (...) {
            ++self->dropped_callbacks;
            self->unreported_receive_loss.store(true, std::memory_order_release);
        }
        if (wake) self->receive_changed.notify_one();
    }

    static void CALLBACK output_callback(HMIDIOUT, const UINT message, const DWORD_PTR instance,
                                         const DWORD_PTR parameter, DWORD_PTR) noexcept {
        if (message != MOM_DONE && message != MOM_CLOSE) return;
        CallbackLease lease(reinterpret_cast<CallbackContext*>(instance));
        auto* self = lease.target();
        if (self == nullptr) return;
        if (message == MOM_CLOSE) {
            // Our own midiOutClose sends it too; close_on_worker sets closing first.
            self->note_route_lost(MidiDirection::output);
            return;
        }
        try {
            ++self->native_callbacks;
            {
                std::scoped_lock lock(self->queue_mutex);
                self->output_completions.push_back(reinterpret_cast<MIDIHDR*>(parameter));
                const auto depth = static_cast<std::uint64_t>(self->output_completions.size());
                auto high_water = self->queue_high_water_mark.load(std::memory_order_relaxed);
                while (depth > high_water &&
                       !self->queue_high_water_mark.compare_exchange_weak(
                           high_water, depth, std::memory_order_relaxed)) {}
            }
            self->queue_changed.notify_one();
        } catch (...) {
            ++self->dropped_callbacks;
        }
    }

    // Any thread. Records that a route went away; the worker tells the handler.
    void note_route_lost(const MidiDirection direction) noexcept {
        if (closing.load(std::memory_order_acquire)) return;
        if (direction == MidiDirection::output) output_lost.store(true, std::memory_order_release);
        route_lost.store(true, std::memory_order_release);
        {
            std::scoped_lock lock(queue_mutex);
            (direction == MidiDirection::input ? receive_loss_pending : transmit_loss_pending) =
                true;
        }
        // Wakes the worker loop and a send that waits for an output buffer.
        queue_changed.notify_all();
    }

    // Worker.
    void dispatch_route_lost(const MidiDirection direction) {
        const auto& identity = direction == MidiDirection::input ? opened_receive : opened_transmit;
        auto& reported =
            direction == MidiDirection::input ? receive_loss_reported : transmit_loss_reported;
        if (!identity || reported) return;
        reported = true;
        if (!application_callbacks_enabled.load(std::memory_order_acquire)) return;
        EndpointChangeHandler handler;
        {
            std::scoped_lock lock(handler_mutex);
            handler = endpoint_handler;
        }
        if (handler) {
            handler({EndpointChangeKind::selected_route_unavailable, *identity, std::nullopt});
        }
    }

    void worker_main() {
        for (;;) {
            std::function<void()> command;
            std::optional<CallbackEvent> callback;
            MIDIHDR* output_completion{};
            bool lost_input = false;
            bool lost_output = false;
            {
                std::unique_lock lock(queue_mutex);
                queue_changed.wait(lock, [&] {
                    return stopping || !output_completions.empty() || !callbacks.empty() ||
                           !commands.empty() || receive_loss_pending || transmit_loss_pending;
                });
                if (!commands.empty()) {
                    command = std::move(commands.front());
                    commands.pop_front();
                } else if (!output_completions.empty()) {
                    output_completion = output_completions.front();
                    output_completions.pop_front();
                } else if (!callbacks.empty()) {
                    callback = std::move(callbacks.front());
                    callbacks.pop_front();
                } else if (receive_loss_pending || transmit_loss_pending) {
                    // After the data that arrived before it.
                    lost_input = std::exchange(receive_loss_pending, false);
                    lost_output = std::exchange(transmit_loss_pending, false);
                } else if (stopping) {
                    break;
                }
            }
            if (output_completion) process_output_completion(output_completion);
            else if (callback) process_callback(*callback);
            else if (command) command();
            if (lost_input) dispatch_route_lost(MidiDirection::input);
            if (lost_output) dispatch_route_lost(MidiDirection::output);
        }
    }

    static std::size_t short_message_size(const std::uint8_t status) noexcept {
        if (status < 0x80) return 0;
        if (status < 0xF0) {
            const auto kind = static_cast<std::uint8_t>(status & 0xF0);
            return kind == 0xC0 || kind == 0xD0 ? 2 : 3;
        }
        switch (status) {
        case 0xF1:
        case 0xF3:
            return 2;
        case 0xF2:
            return 3;
        case 0xF6:
        case 0xF8:
        case 0xF9:
        case 0xFA:
        case 0xFB:
        case 0xFC:
        case 0xFD:
        case 0xFE:
        case 0xFF:
            return 1;
        default:
            return 0;
        }
    }

    void dispatch_loss(const std::uint64_t sequence, const MidiDataLossEvent& loss) {
        if (!application_callbacks_enabled.load(std::memory_order_acquire)) return;
        MidiStreamEventHandler handler;
        {
            std::scoped_lock lock(handler_mutex);
            handler = stream_event_handler;
        }
        if (handler) handler({sequence, loss});
    }

    void deliver(const std::uint64_t sequence, std::vector<std::uint8_t> bytes,
                 const DWORD_PTR timestamp) {
        if (!application_callbacks_enabled.load(std::memory_order_acquire)) return;
        MidiMessageHandler handler;
        MidiStreamEventHandler stream_handler;
        {
            std::scoped_lock lock(handler_mutex);
            handler = message_handler;
            stream_handler = stream_event_handler;
        }
        if (bytes.empty()) return;
        // One buffer serves both handlers.
        const MidiStreamEvent event{
            sequence,
            NativeMidiMessage{
                MidiBackend::winmm, Midi1NativeMessage{std::move(bytes)},
                MidiTimestamp{static_cast<std::uint64_t>(timestamp), "winmm-milliseconds"}}};
        if (stream_handler) stream_handler(event);
        if (handler) handler(std::get<NativeMidiMessage>(event.payload));
        if (stream_handler || handler) ++delivered_messages;
    }

    void process_callback(CallbackEvent& event) {
        if (event.kind == CallbackEvent::Kind::data_loss) {
            dispatch_loss(event.sequence, event.loss);
            return;
        }
        if (event.long_data) {
            queued_long_bytes.fetch_sub(event.bytes.size(), std::memory_order_relaxed);
        }
        deliver(event.sequence, std::move(event.bytes), event.timestamp);
    }

    void process_output_completion(MIDIHDR* header) {
        for (auto& buffer : output_buffers) {
            if (buffer->native_header() != header) continue;
            buffer->mark_completed();
            queue_changed.notify_all();
            return;
        }
    }

    Result<std::vector<MidiEndpointDescriptor>> enumerate_on_worker() const {
        std::vector<MidiEndpointDescriptor> endpoints;
        for (UINT index = 0; index < native_api->input_device_count(); ++index) {
            MIDIINCAPSW caps{};
            const auto result = native_api->input_device_caps(index, caps);
            if (result != MMSYSERR_NOERROR) {
                return Result<std::vector<MidiEndpointDescriptor>>::failure(
                    native_error(MidiErrorCode::native_api_error, "midiInGetDevCapsW", result));
            }
            const auto name = utf8(caps.szPname);
            endpoints.push_back({{MidiBackend::winmm, MidiDirection::input,
                                  WinmmRouteIdentity{name, caps.wMid, caps.wPid,
                                                     caps.vDriverVersion}},
                                 name, MidiProtocol::midi1,
                                 {true, false, true, false}, index, std::nullopt});
        }
        for (UINT index = 0; index < native_api->output_device_count(); ++index) {
            MIDIOUTCAPSW caps{};
            const auto result = native_api->output_device_caps(index, caps);
            if (result != MMSYSERR_NOERROR) {
                return Result<std::vector<MidiEndpointDescriptor>>::failure(
                    native_error(MidiErrorCode::native_api_error, "midiOutGetDevCapsW", result));
            }
            const auto name = utf8(caps.szPname);
            endpoints.push_back({{MidiBackend::winmm, MidiDirection::output,
                                  WinmmRouteIdentity{name, caps.wMid, caps.wPid,
                                                     caps.vDriverVersion}},
                                 name, MidiProtocol::midi1,
                                 {false, true, true, false}, index, std::nullopt});
        }
        return Result<std::vector<MidiEndpointDescriptor>>::success(std::move(endpoints));
    }

    Result<std::uint32_t> resolve_index(const MidiRouteIdentity& route,
                                        const std::vector<MidiEndpointDescriptor>& endpoints) const {
        if (route.backend != MidiBackend::winmm) {
            return Result<std::uint32_t>::failure(
                {MidiErrorCode::invalid_route, "route is not WinMM", {}, std::nullopt});
        }
        const auto resolved = resolve_route(route, endpoints);
        if (resolved.status != RouteResolutionStatus::exact ||
            !resolved.endpoint->runtime_index_hint) {
            return Result<std::uint32_t>::failure(resolution_error(resolved.status));
        }
        return Result<std::uint32_t>::success(*resolved.endpoint->runtime_index_hint);
    }

    Result<void> open_on_worker(const MidiConnectionRequest& request) {
        closing.store(false, std::memory_order_release);
        route_lost.store(false, std::memory_order_release);
        output_lost.store(false, std::memory_order_release);
        receive_loss_reported = false;
        transmit_loss_reported = false;
        opened_receive = request.receive_route;
        opened_transmit = request.transmit_route;
        ensure_callback_context();
        application_callbacks_enabled.store(true, std::memory_order_release);
        const auto endpoints = enumerate_on_worker();
        if (!endpoints) {
            application_callbacks_enabled.store(false, std::memory_order_release);
            return Result<void>::failure(endpoints.error());
        }

        if (request.receive_route) {
            if (request.receive_route->direction != MidiDirection::input) {
                return Result<void>::failure(
                    {MidiErrorCode::invalid_route, "RX route direction mismatch", {}, std::nullopt});
            }
            const auto index = resolve_index(*request.receive_route, endpoints.value());
            if (!index) return Result<void>::failure(index.error());
            const auto result = native_api->open_input(
                input_handle, index.value(), reinterpret_cast<DWORD_PTR>(&input_callback),
                reinterpret_cast<DWORD_PTR>(callback_context.get()));
            if (result != MMSYSERR_NOERROR) {
                return Result<void>::failure(
                    native_error(MidiErrorCode::open_failure, "midiInOpen", result));
            }
            const auto pool = native_api->input_pool();
            if (pool.buffer_count == 0 || pool.buffer_bytes == 0 ||
                pool.buffer_bytes > MAXDWORD) {
                static_cast<void>(close_on_worker());
                return Result<void>::failure(
                    {MidiErrorCode::invalid_argument, "invalid WinMM input pool", {},
                     std::nullopt});
            }
            input_backlog_bytes = pool.backlog_bytes;
            {
                // Room for 4096 droppable entries, one entry per header the driver can
                // return, and the markers that separate runs of drops between them.
                std::scoped_lock lock(receive_mutex);
                receive_header_reserve = pool.buffer_count;
                receive_marker_reserve = pool.buffer_count + 1;
                receive_ring.assign(4096 + receive_header_reserve + receive_marker_reserve, {});
                receive_head = 0;
                receive_count = 0;
            }
            for (std::size_t count = 0; count < pool.buffer_count; ++count) {
                auto buffer = std::make_unique<WinmmInputBuffer>(*native_api, input_handle,
                                                                 pool.buffer_bytes);
                auto prepared = buffer->prepare();
                if (!prepared) {
                    static_cast<void>(close_on_worker());
                    return prepared;
                }
                Result<void> submitted = Result<void>::success();
                {
                    std::scoped_lock input_lock(input_mutex);
                    input_buffers.push_back(std::move(buffer));
                    submitted = input_buffers.back()->submit();
                    if (submitted) submitted_inputs.fetch_add(1, std::memory_order_acq_rel);
                }
                if (!submitted) {
                    static_cast<void>(close_on_worker());
                    return submitted;
                }
            }
            accepting_callbacks.store(true, std::memory_order_release);
            const auto started = native_api->start_input(input_handle);
            if (started != MMSYSERR_NOERROR) {
                static_cast<void>(close_on_worker());
                return Result<void>::failure(
                    native_error(MidiErrorCode::open_failure, "midiInStart", started));
            }
        }

        if (request.transmit_route) {
            if (request.transmit_route->direction != MidiDirection::output) {
                static_cast<void>(close_on_worker());
                return Result<void>::failure(
                    {MidiErrorCode::invalid_route, "TX route direction mismatch", {}, std::nullopt});
            }
            const auto index = resolve_index(*request.transmit_route, endpoints.value());
            if (!index) {
                static_cast<void>(close_on_worker());
                return Result<void>::failure(index.error());
            }
            const auto result = native_api->open_output(
                output_handle, index.value(), reinterpret_cast<DWORD_PTR>(&output_callback),
                reinterpret_cast<DWORD_PTR>(callback_context.get()));
            if (result != MMSYSERR_NOERROR) {
                static_cast<void>(close_on_worker());
                return Result<void>::failure(
                    native_error(MidiErrorCode::open_failure, "midiOutOpen", result));
            }
        }
        return Result<void>::success();
    }

    bool all_input_buffers_returned() const {
        return submitted_inputs.load(std::memory_order_acquire) == 0;
    }

    bool all_output_buffers_returned() const {
        for (const auto& buffer : output_buffers) {
            if (buffer->submitted()) return false;
        }
        return true;
    }

    void drain_pending_callbacks() {
        for (;;) {
            std::optional<CallbackEvent> event;
            {
                std::scoped_lock lock(queue_mutex);
                if (callbacks.empty()) break;
                event = std::move(callbacks.front());
                callbacks.pop_front();
            }
            process_callback(*event);
        }
    }

    // Waits until the driver has returned every input header and the receiver has
    // published what they carried. Both conditions change under receive_mutex.
    Result<void> wait_for_returned_buffers() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        std::unique_lock lock(receive_mutex);
        if (!receive_progress.wait_until(lock, deadline, [this] {
                return all_input_buffers_returned() && receive_count == 0 && !receive_busy;
            })) {
            return Result<void>::failure(
                {MidiErrorCode::close_failure,
                 "timed out waiting for WinMM to return submitted input headers",
                 "midiInReset", std::nullopt});
        }
        return Result<void>::success();
    }

    void drain_one_output_completion(std::unique_lock<std::mutex>& lock) {
        auto* header = output_completions.front();
        output_completions.pop_front();
        lock.unlock();
        process_output_completion(header);
        lock.lock();
    }

    // Waits until the driver has returned every output header. A stop, when given, ends
    // the wait early with transfer_cancelled; a send_controlled() registers a callback
    // that wakes queue_changed when its stop is requested.
    Result<void> wait_for_output_buffers(const char* operation,
                                         const std::chrono::milliseconds allowance,
                                         const std::stop_token* stop = nullptr,
                                         const bool end_on_lost_output = false) {
        const auto deadline = std::chrono::steady_clock::now() + allowance;
        const auto stop_requested = [&] { return stop != nullptr && stop->stop_requested(); };
        // The wait for a message ends early when the output device goes away; the one
        // after midiOutReset, which collects the header, does not.
        const auto lost = [&] {
            return end_on_lost_output && output_lost.load(std::memory_order_acquire);
        };
        std::unique_lock lock(queue_mutex);
        while (!all_output_buffers_returned()) {
            if (!output_completions.empty()) {
                drain_one_output_completion(lock);
                continue;
            }
            if (stop_requested()) {
                return Result<void>::failure({MidiErrorCode::transfer_cancelled,
                                              "send cancelled", operation, std::nullopt});
            }
            if (lost()) {
                return Result<void>::failure({MidiErrorCode::transport_disconnected,
                                              "the WinMM output device is no longer available",
                                              operation, std::nullopt});
            }
            if (!queue_changed.wait_until(lock, deadline, [&] {
                    return !output_completions.empty() || stop_requested() || lost();
                })) {
                return Result<void>::failure(
                    {MidiErrorCode::timeout,
                     "timed out waiting for WinMM to return submitted output headers",
                     operation, std::nullopt});
            }
        }
        return Result<void>::success();
    }

    // Waits for `delay` unless the stop is requested first; returns false on a stop.
    bool pause_between_parts(const std::chrono::milliseconds delay,
                             const std::stop_token& stop) {
        if (delay.count() <= 0) return !stop.stop_requested();
        std::unique_lock lock(queue_mutex);
        return !queue_changed.wait_until(lock, std::chrono::steady_clock::now() + delay,
                                         [&] { return stop.stop_requested(); });
    }

    // A header left behind by an earlier failed long send is retried here. One the driver
    // still holds cannot be reclaimed; waiting for it again would stall every later send.
    Result<void> reclaim_output_buffers() {
        {
            std::unique_lock lock(queue_mutex);
            while (!output_completions.empty()) drain_one_output_completion(lock);
        }
        while (!output_buffers.empty()) {
            if (output_buffers.back()->submitted()) {
                return Result<void>::failure(
                    {MidiErrorCode::invalid_state,
                     "WinMM still owns an earlier long message; close the port before sending",
                     "midiOutLongMsg", std::nullopt});
            }
            const auto unprepared = output_buffers.back()->unprepare();
            if (!unprepared) return unprepared;
            output_buffers.pop_back();
        }
        return Result<void>::success();
    }

    Result<void> send_on_worker(const NativeMidiMessage& message,
                                const MidiSendControl* control = nullptr) {
        if (!output_handle) {
            return Result<void>::failure(
                {MidiErrorCode::invalid_state, "WinMM output is not open", {}, std::nullopt});
        }
        if (message.backend != MidiBackend::winmm) {
            return Result<void>::failure(
                {MidiErrorCode::invalid_route, "message is not for WinMM", {}, std::nullopt});
        }
        const auto* midi1 = std::get_if<Midi1NativeMessage>(&message.data);
        if (midi1 == nullptr) {
            return Result<void>::failure(
                {MidiErrorCode::unsupported_capability, "WinMM requires MIDI 1.0 bytes", {},
                 std::nullopt});
        }
        if (midi1->bytes.empty()) {
            return Result<void>::failure(
                {MidiErrorCode::malformed_data, "cannot send an empty MIDI message", {},
                 std::nullopt});
        }

        if (route_lost.load(std::memory_order_acquire)) {
            return Result<void>::failure({MidiErrorCode::transport_disconnected,
                                          "the WinMM route is no longer available; close and "
                                          "reopen it",
                                          {}, std::nullopt});
        }
        if (control != nullptr && control->stop.stop_requested()) {
            return Result<void>::failure({MidiErrorCode::transfer_cancelled,
                                          "send cancelled before it started", {},
                                          std::nullopt});
        }
        const auto expected_short_size = short_message_size(midi1->bytes.front());
        if (expected_short_size != 0 && midi1->bytes.size() == expected_short_size) {
            DWORD packed{};
            for (std::size_t index = 0; index < midi1->bytes.size(); ++index) {
                packed |= static_cast<DWORD>(midi1->bytes[index]) << (index * 8u);
            }
            const auto result = native_api->send_short(output_handle, packed);
            if (indicates_removed_device(result)) {
                note_route_lost(MidiDirection::output);
                return Result<void>::failure(disconnected_error("midiOutShortMsg", result));
            }
            if (result != MMSYSERR_NOERROR) {
                return Result<void>::failure(
                    native_error(MidiErrorCode::native_api_error, "midiOutShortMsg", result));
            }
            ++transmitted_messages;
            return Result<void>::success();
        }

        if (midi1->bytes.front() != 0xF0 || midi1->bytes.back() != 0xF7) {
            return Result<void>::failure(
                {MidiErrorCode::malformed_data,
                 "WinMM long messages must be complete F0...F7 SysEx frames", {}, std::nullopt});
        }

        if (midi1->bytes.size() > MAXDWORD) {
            // MIDIHDR carries a 32-bit length; a narrowed length would send a different
            // message than the one the wait below is sized for.
            return Result<void>::failure(
                {MidiErrorCode::resource_limit_exceeded,
                 "WinMM cannot send a long message of more than 4 GiB", {}, std::nullopt});
        }
        const auto reclaimed = reclaim_output_buffers();
        if (!reclaimed) return reclaimed;

        // A SysEx may be handed over in several long-message buffers; WinMM sends them in
        // order and the receiver sees one message. Every part goes through
        // midiOutLongMsg, whatever its size: midiOutShortMsg carries no SysEx state.
        const std::span<const std::uint8_t> bytes(midi1->bytes);
        const std::size_t part_size =
            control != nullptr && control->chunk_bytes != 0 ? control->chunk_bytes : bytes.size();
        const std::stop_token* stop = control != nullptr ? &control->stop : nullptr;
        std::size_t sent = 0;
        while (sent < bytes.size()) {
            if (sent != 0 && !pause_between_parts(control->chunk_delay, control->stop)) {
                return cancelled_after(sent, bytes.size());
            }
            if (stop != nullptr && stop->stop_requested()) return cancelled_after(sent, bytes.size());
            const auto part = bytes.subspan(sent, (std::min)(part_size, bytes.size() - sent));
            const auto delivered = send_long_part(part, stop, sent, bytes.size());
            if (!delivered) return delivered;
            sent += part.size();
            if (control != nullptr && control->on_progress) control->on_progress(sent);
        }
        ++transmitted_messages;
        return Result<void>::success();
    }

    // A native failure that names a removed device marks the output route lost.
    Result<void> removed_device_or(const Result<void>& failed, const char* operation) {
        const auto& code = failed.error().native_code;
        if (code && indicates_removed_device(static_cast<MMRESULT>(*code))) {
            note_route_lost(MidiDirection::output);
            return Result<void>::failure(
                disconnected_error(operation, static_cast<MMRESULT>(*code)));
        }
        return failed;
    }

    static Result<void> cancelled_after(const std::size_t sent, const std::size_t total) {
        return Result<void>::failure(
            {MidiErrorCode::transfer_cancelled,
             "WinMM long message cancelled after " + std::to_string(sent) + " of " +
                 std::to_string(total) +
                 " bytes; the device may hold the message without its end",
             "midiOutLongMsg", std::nullopt});
    }

    // Sends one long-message buffer and waits until the driver reports it done. A
    // timeout or a stop requests an abort with midiOutReset; either is a failure, since
    // the device may then have received only part of the buffer.
    Result<void> send_long_part(const std::span<const std::uint8_t> part,
                                const std::stop_token* stop, const std::size_t offset,
                                const std::size_t total) {
        // Reserve the owner slot first: a failed allocation after a successful prepare
        // would otherwise leave the prepared header with a local owner only.
        output_buffers.reserve(output_buffers.size() + 1);
        auto buffer = std::make_unique<WinmmOutputBuffer>(
            *native_api, output_handle, std::vector<std::uint8_t>(part.begin(), part.end()));
        const auto prepared = buffer->prepare();
        if (!prepared) return removed_device_or(prepared, "midiOutPrepareHeader");
        output_buffers.push_back(std::move(buffer));
        const auto submitted = output_buffers.back()->submit();
        if (!submitted) {
            const auto unprepared = output_buffers.back()->unprepare();
            if (!unprepared) return unprepared;
            output_buffers.pop_back();
            return removed_device_or(submitted, "midiOutLongMsg");
        }

        const auto timing = native_api->long_send_timing();
        const auto allowance =
            timing.base +
            std::chrono::ceil<std::chrono::milliseconds>(
                timing.per_byte * static_cast<std::chrono::microseconds::rep>(part.size()));
        const auto waited = wait_for_output_buffers("midiOutLongMsg", allowance, stop, true);
        if (!waited) {
            const bool cancelled = waited.error().code == MidiErrorCode::transfer_cancelled;
            const bool disconnected = waited.error().code == MidiErrorCode::transport_disconnected;
            // The driver did not finish in time, the caller stopped the send, or the device
            // went away.
            // midiOutReset is asked to abort the message, so the device may have received
            // only part of it: this is never a successful send, whether or not the reset
            // works or hands the header back.
            const auto reset = native_api->reset_output(output_handle);
            const auto code = cancelled ? MidiErrorCode::transfer_cancelled :
                              disconnected ? MidiErrorCode::transport_disconnected :
                                             MidiErrorCode::timeout;
            const std::string what =
                cancelled ? "WinMM long message cancelled" :
                disconnected ? "the WinMM output device went away during a long message" :
                               "WinMM did not finish the long message in time";
            const std::string where = total == part.size() ? std::string{} :
                " (part at byte " + std::to_string(offset) + " of " + std::to_string(total) + ")";
            if (reset != MMSYSERR_NOERROR) {
                return Result<void>::failure(
                    {code,
                     what + where + " and midiOutReset could not abort it; the device may "
                                    "have received only part of it",
                     "midiOutLongMsg", static_cast<std::int64_t>(reset)});
            }
            const Result<void> aborted = Result<void>::failure(
                {code,
                 what + where + "; an abort was requested and the device may have received "
                                "only part of it",
                 "midiOutLongMsg", std::nullopt});
            if (!wait_for_output_buffers("midiOutReset", timing.base)) return aborted;
            // A header that cannot be unprepared stays owned for a later retry.
            if (output_buffers.back()->unprepare()) output_buffers.pop_back();
            return aborted;
        }
        const auto unprepared = output_buffers.back()->unprepare();
        if (!unprepared) return unprepared;
        output_buffers.pop_back();
        return Result<void>::success();
    }

    Result<void> close_on_worker() {
        // Our own close makes WinMM send MIM_CLOSE/MOM_CLOSE; they are not a lost route.
        closing.store(true, std::memory_order_release);
        std::optional<MidiError> first_error;
        {
            // Under input_mutex: after this the receiver requeues no header.
            std::scoped_lock input_lock(input_mutex);
            accepting_callbacks.store(false, std::memory_order_release);
        }
        drain_pending_callbacks();

        if (input_handle) {
            const auto stopped = native_api->stop_input(input_handle);
            if (stopped != MMSYSERR_NOERROR && !first_error) {
                first_error = native_error(MidiErrorCode::close_failure, "midiInStop", stopped);
            }
            const auto reset = native_api->reset_input(input_handle);
            if (reset != MMSYSERR_NOERROR && !first_error) {
                first_error = native_error(MidiErrorCode::close_failure, "midiInReset", reset);
            }
            const auto returned = wait_for_returned_buffers();
            if (!returned && !first_error) first_error = returned.error();
            if (unreported_receive_loss.exchange(false, std::memory_order_acq_rel)) {
                std::vector<CallbackEvent> marker;
                marker.push_back(loss_event(MidiDataLossReason::queue_overflow, true,
                                            "WinMM callback queue overflow"));
                publish(marker);
            }
            // Handlers are still enabled: what the reset returned, including the loss
            // for discarded bytes, reaches them before close() ends.
            drain_pending_callbacks();
            if (returned) {
                // No header is submitted any more, so the receiver leaves them alone and
                // the native unprepare runs outside input_mutex.
                for (auto& buffer : input_buffers) {
                    const auto result = buffer->unprepare();
                    if (!result && !first_error) first_error = result.error();
                }
            }
            if (!first_error) {
                {
                    std::scoped_lock input_lock(input_mutex);
                    input_buffers.clear();
                }
                const auto closed = native_api->close_input(input_handle);
                if (closed != MMSYSERR_NOERROR) {
                    first_error = native_error(MidiErrorCode::close_failure, "midiInClose", closed);
                } else {
                    input_handle = nullptr;
                }
            }
        }

        if (output_handle) {
            const auto reset = native_api->reset_output(output_handle);
            if (reset != MMSYSERR_NOERROR) {
                if (!first_error) {
                    first_error = native_error(MidiErrorCode::close_failure, "midiOutReset", reset);
                }
            } else {
                const auto returned =
                    wait_for_output_buffers("midiOutReset", std::chrono::seconds(5));
                if (!returned && !first_error) first_error = returned.error();
                if (returned) {
                    bool all_unprepared = true;
                    for (auto& buffer : output_buffers) {
                        const auto result = buffer->unprepare();
                        if (!result) {
                            all_unprepared = false;
                            if (!first_error) first_error = result.error();
                        }
                    }
                    if (all_unprepared) {
                        output_buffers.clear();
                        const auto closed = native_api->close_output(output_handle);
                        if (closed != MMSYSERR_NOERROR) {
                            if (!first_error) {
                                first_error = native_error(MidiErrorCode::close_failure,
                                                           "midiOutClose", closed);
                            }
                        } else {
                            output_handle = nullptr;
                        }
                    }
                }
            }
        }
        application_callbacks_enabled.store(false, std::memory_order_release);
        if (!input_handle && !output_handle) {
            detach_callback_context();
            drain_pending_callbacks();
            {
                std::scoped_lock lock(queue_mutex);
                output_completions.clear();
            }
            callback_context.reset();
            {
                std::scoped_lock lock(queue_mutex);
                receive_loss_pending = false;
                transmit_loss_pending = false;
            }
            route_lost.store(false, std::memory_order_release);
            output_lost.store(false, std::memory_order_release);
            opened_receive.reset();
            opened_transmit.reset();
        }
        if (first_error) return Result<void>::failure(std::move(*first_error));
        return Result<void>::success();
    }
};

WinmmTransport::WinmmTransport()
    : WinmmTransport(std::make_shared<NativeWinmmTransportApi>()) {}

WinmmTransport::WinmmTransport(WinmmTransportApiPtr native_api)
    : impl_(std::make_unique<Impl>(require_native_api(std::move(native_api)))) {}

WinmmTransport::~WinmmTransport() { static_cast<void>(close()); }

MidiBackend WinmmTransport::backend() const noexcept { return MidiBackend::winmm; }

MidiTransportCapabilities WinmmTransport::capabilities() const noexcept {
    return {true, true, false, true, false, true};
}

MidiTransportDiagnostics WinmmTransport::diagnostics() const noexcept {
    return {impl_->native_callbacks.load(), impl_->delivered_messages.load(),
            impl_->transmitted_messages.load(), impl_->dropped_callbacks.load(),
            impl_->callbacks_after_acceptance_closed.load(),
            impl_->queue_high_water_mark.load()};
}

TransportState WinmmTransport::state() const noexcept {
    // A route that went away while open is reported as failed until close().
    const auto state = lifecycle_.state();
    if (state == TransportState::open && impl_->route_lost.load(std::memory_order_acquire)) {
        return TransportState::failed;
    }
    return state;
}

Result<std::vector<MidiEndpointDescriptor>> WinmmTransport::enumerate() {
    return impl_->invoke([this] { return impl_->enumerate_on_worker(); });
}

Result<void> WinmmTransport::open(const MidiConnectionRequest& request) {
    if (!request.receive_route && !request.transmit_route) {
        return Result<void>::failure(
            {MidiErrorCode::invalid_route, "connection requires an RX or TX route", {}, std::nullopt});
    }
    const auto begun = lifecycle_.begin_open();
    if (!begun) return begun;
    auto result = impl_->invoke([this, request] { return impl_->open_on_worker(request); });
    if (!result) {
        lifecycle_.fail();
        return result;
    }
    result = lifecycle_.complete_open();
    if (!result) lifecycle_.fail();
    return result;
}

Result<void> WinmmTransport::close() {
    const auto begun = lifecycle_.begin_close();
    if (!begun) return begun;
    if (lifecycle_.state() == TransportState::closed) return Result<void>::success();
    auto result = impl_->invoke([this] { return impl_->close_on_worker(); });
    if (!result) {
        lifecycle_.fail();
        return result;
    }
    result = lifecycle_.complete_close();
    if (!result) lifecycle_.fail();
    return result;
}

Result<void> WinmmTransport::send(const NativeMidiMessage& message) {
    if (lifecycle_.state() != TransportState::open) {
        return Result<void>::failure(
            {MidiErrorCode::invalid_state, "WinMM transport is not open", {}, std::nullopt});
    }
    return impl_->invoke([this, message] { return impl_->send_on_worker(message); });
}

Result<void> WinmmTransport::send_controlled(const NativeMidiMessage& message,
                                             const MidiSendControl& control) {
    if (lifecycle_.state() != TransportState::open) {
        return Result<void>::failure(
            {MidiErrorCode::invalid_state, "WinMM transport is not open", {}, std::nullopt});
    }
    // The worker waits on queue_changed while a long message is out; a stop requested
    // from any thread wakes it there. The callback takes queue_mutex only briefly and
    // is never invoked while this thread holds it.
    const std::stop_callback wake(control.stop, [this] {
        { std::scoped_lock lock(impl_->queue_mutex); }
        impl_->queue_changed.notify_all();
    });
    return impl_->invoke(
        [this, &message, &control] { return impl_->send_on_worker(message, &control); });
}

void WinmmTransport::set_message_handler(MidiMessageHandler handler) {
    std::scoped_lock lock(impl_->handler_mutex);
    impl_->message_handler = std::move(handler);
}

void WinmmTransport::set_stream_event_handler(MidiStreamEventHandler handler) {
    std::scoped_lock lock(impl_->handler_mutex);
    impl_->stream_event_handler = std::move(handler);
}

void WinmmTransport::set_endpoint_change_handler(EndpointChangeHandler handler) {
    std::scoped_lock lock(impl_->handler_mutex);
    impl_->endpoint_handler = std::move(handler);
}

} // namespace taureon::midi::winmm
