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
#include <optional>
#include <stdexcept>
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

    struct CallbackEvent {
        enum class Kind { native, data_loss };

        std::uint64_t sequence{};
        Kind kind{Kind::native};
        UINT message{};
        DWORD_PTR parameter{};
        DWORD_PTR timestamp{};
        bool accepted_for_delivery{};
        MidiDataLossEvent loss;
        // Long-message bytes, copied out in the native callback so that the header can
        // go straight back to the driver.
        std::vector<std::uint8_t> bytes;
    };

    WinmmTransportApiPtr native_api;
    HMIDIIN input_handle{};
    HMIDIOUT output_handle{};
    // Input headers are returned and requeued in the native callback, on the driver's
    // thread, so a blocking send or a slow handler on the worker cannot leave the driver
    // without a buffer. input_mutex guards input_buffers and the headers' state, and is
    // what close() takes to stop requeueing before it resets the device. It is never
    // held together with queue_mutex and never across a handler.
    std::mutex input_mutex;
    std::vector<std::unique_ptr<WinmmInputBuffer>> input_buffers;
    std::atomic<std::size_t> submitted_inputs{0};
    std::atomic<std::size_t> queued_long_bytes{0};
    std::size_t input_backlog_bytes{WinmmInputPool{}.backlog_bytes};
    std::vector<std::unique_ptr<WinmmOutputBuffer>> output_buffers;
    std::unique_ptr<CallbackContext> callback_context;
    std::atomic<bool> application_callbacks_enabled{false};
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

    void insert_callback_locked(CallbackEvent event) {
        const auto position = std::upper_bound(
            callbacks.begin(), callbacks.end(), event.sequence,
            [](const std::uint64_t sequence, const CallbackEvent& queued) {
                return sequence < queued.sequence;
            });
        callbacks.insert(position, std::move(event));
        const auto depth = static_cast<std::uint64_t>(callbacks.size());
        auto high_water = queue_high_water_mark.load(std::memory_order_relaxed);
        while (depth > high_water &&
               !queue_high_water_mark.compare_exchange_weak(
                   high_water, depth, std::memory_order_relaxed)) {}
    }

    void enqueue_loss(MidiDataLossEvent loss) {
        {
            std::scoped_lock lock(queue_mutex);
            insert_callback_locked(
                {next_stream_sequence.fetch_add(1, std::memory_order_relaxed),
                 CallbackEvent::Kind::data_loss, 0, 0, 0, true, std::move(loss), {}});
        }
        queue_changed.notify_one();
    }

    explicit Impl(WinmmTransportApiPtr api)
        : native_api(std::move(api)), worker([this] { worker_main(); }) {}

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
            message != MIM_ERROR && message != MIM_LONGERROR) {
            return;
        }
        CallbackLease lease(reinterpret_cast<CallbackContext*>(instance));
        auto* self = lease.target();
        if (self == nullptr) return;
        try {
            ++self->native_callbacks;
            const bool header_completion = message == MIM_LONGDATA || message == MIM_LONGERROR;
            bool accepted = self->accepting_callbacks.load(std::memory_order_acquire);
            if (!accepted && !header_completion) {
                ++self->callbacks_after_acceptance_closed;
                return;
            }
            std::vector<std::uint8_t> long_bytes;
            std::optional<MidiDataLossEvent> requeue_loss;
            if (header_completion) {
                // Take the bytes and hand the header straight back. WinMM drops
                // incoming SysEx silently while no header is queued, so this must not
                // wait for the worker. close() clears accepting_callbacks under this
                // lock before it resets the device: no midiInAddBuffer can start after
                // that, and none is in flight when the reset begins.
                std::scoped_lock input_lock(self->input_mutex);
                accepted = self->accepting_callbacks.load(std::memory_order_acquire);
                auto* header = reinterpret_cast<MIDIHDR*>(parameter);
                for (auto& buffer : self->input_buffers) {
                    if (buffer->native_header() != header) continue;
                    buffer->mark_returned();
                    self->submitted_inputs.fetch_sub(1, std::memory_order_acq_rel);
                    long_bytes = buffer->recorded_bytes();
                    if (accepted) {
                        const auto submitted = buffer->submit();
                        if (submitted) {
                            self->submitted_inputs.fetch_add(1, std::memory_order_acq_rel);
                        } else {
                            requeue_loss = MidiDataLossEvent{
                                MidiBackend::winmm, MidiDataLossReason::input_requeue_failure,
                                true, std::nullopt, "WinMM failed to requeue an input MIDIHDR",
                                submitted.error().native_code};
                        }
                    }
                    break;
                }
            }
            const auto sequence =
                self->next_stream_sequence.fetch_add(1, std::memory_order_relaxed);
            {
                std::scoped_lock lock(self->queue_mutex);
                constexpr std::size_t callback_capacity = 1024;
                // A header completion is always queued, with or without its bytes: close()
                // waits on it. Short messages beyond the queue capacity, and long data
                // beyond the backlog limit, are replaced by an ordered loss marker.
                const bool short_overflow = !header_completion && message != MIM_ERROR &&
                                            self->callbacks.size() >= callback_capacity;
                const bool long_overflow =
                    message == MIM_LONGDATA && accepted && !long_bytes.empty() &&
                    self->queued_long_bytes.load(std::memory_order_relaxed) + long_bytes.size() >
                        self->input_backlog_bytes;
                if (short_overflow || long_overflow) {
                    ++self->dropped_callbacks;
                // Coalesce only consecutive drops. A non-droppable callback (notably a returned
                // long-input header) ends the run, so any later drop receives a new ordered marker
                // before subsequent frame data. Global coalescing could otherwise under-report a
                // sustained overflow across multiple SysEx frame boundaries.
                    const bool consecutive_overflow_marker =
                        !self->callbacks.empty() &&
                        self->callbacks.back().kind == CallbackEvent::Kind::data_loss &&
                        self->callbacks.back().loss.reason == MidiDataLossReason::queue_overflow;
                    if (!consecutive_overflow_marker) {
                        self->insert_callback_locked(
                            {sequence, CallbackEvent::Kind::data_loss, 0, 0, 0, true,
                             {MidiBackend::winmm, MidiDataLossReason::queue_overflow, true,
                              std::nullopt,
                              long_overflow ? "WinMM long-message backlog overflow" :
                                              "WinMM callback queue overflow",
                              std::nullopt},
                             {}});
                    }
                } else {
                    self->queued_long_bytes.fetch_add(long_bytes.size(),
                                                      std::memory_order_relaxed);
                    self->insert_callback_locked(
                        {sequence, CallbackEvent::Kind::native, message, parameter, timestamp,
                         accepted, {}, std::move(long_bytes)});
                }
                if (requeue_loss) {
                    ++self->dropped_callbacks;
                    self->insert_callback_locked(
                        {self->next_stream_sequence.fetch_add(1, std::memory_order_relaxed),
                         CallbackEvent::Kind::data_loss, 0, 0, 0, true,
                         std::move(*requeue_loss), {}});
                }
            }
            self->queue_changed.notify_one();
        } catch (...) {
            ++self->dropped_callbacks;
        }
    }

    static void CALLBACK output_callback(HMIDIOUT, const UINT message, const DWORD_PTR instance,
                                         const DWORD_PTR parameter, DWORD_PTR) noexcept {
        if (message != MOM_DONE) return;
        CallbackLease lease(reinterpret_cast<CallbackContext*>(instance));
        auto* self = lease.target();
        if (self == nullptr) return;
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

    void worker_main() {
        for (;;) {
            std::function<void()> command;
            std::optional<CallbackEvent> callback;
            MIDIHDR* output_completion{};
            {
                std::unique_lock lock(queue_mutex);
                queue_changed.wait(lock, [&] {
                    return stopping || !output_completions.empty() || !callbacks.empty() ||
                           !commands.empty();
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
                } else if (stopping) {
                    break;
                }
            }
            if (output_completion) process_output_completion(output_completion);
            else if (callback) process_callback(*callback);
            else if (command) command();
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
        NativeMidiMessage message{
            MidiBackend::winmm, Midi1NativeMessage{std::move(bytes)},
            MidiTimestamp{static_cast<std::uint64_t>(timestamp), "winmm-milliseconds"}};
        if (stream_handler) stream_handler({sequence, message});
        if (handler) handler(message);
        if (stream_handler || handler) ++delivered_messages;
    }

    void report_native_loss(const CallbackEvent& event, const MidiDataLossReason reason,
                            const bool affects_sysex, std::string detail,
                            const std::optional<std::int64_t> native_code = std::nullopt) {
        ++dropped_callbacks;
        dispatch_loss(event.sequence,
                      {MidiBackend::winmm, reason, affects_sysex, std::nullopt,
                       std::move(detail), native_code});
    }

    void process_callback(const CallbackEvent& event) {
        if (event.kind == CallbackEvent::Kind::data_loss) {
            dispatch_loss(event.sequence, event.loss);
            return;
        }
        if (event.message == MIM_DATA || event.message == MIM_ERROR) {
            if (event.message == MIM_ERROR) {
                report_native_loss(event, MidiDataLossReason::native_short_error, false,
                                   "WinMM reported an invalid short MIDI message");
                return;
            }
            const auto packed = static_cast<DWORD>(event.parameter);
            const auto status = static_cast<std::uint8_t>(packed & 0xFFu);
            const auto size = short_message_size(status);
            if (size == 0) {
                report_native_loss(event, MidiDataLossReason::native_short_error, false,
                                   "WinMM delivered an invalid packed short MIDI message");
                return;
            }
            std::vector<std::uint8_t> bytes(size);
            for (std::size_t index = 0; index < size; ++index) {
                bytes[index] = static_cast<std::uint8_t>((packed >> (index * 8u)) & 0xFFu);
            }
            if (event.accepted_for_delivery) {
                deliver(event.sequence, std::move(bytes), event.timestamp);
            }
            return;
        }
        if (event.message != MIM_LONGDATA && event.message != MIM_LONGERROR) return;
        // The header itself was returned and requeued in the native callback; only the
        // copied bytes are handled here.
        queued_long_bytes.fetch_sub(event.bytes.size(), std::memory_order_relaxed);
        if (event.message == MIM_LONGERROR) {
            report_native_loss(event, MidiDataLossReason::native_long_error, true,
                               "WinMM reported invalid or incomplete long-message data");
        } else if (event.accepted_for_delivery) {
            deliver(event.sequence, event.bytes, event.timestamp);
        } else if (!event.bytes.empty()) {
            report_native_loss(event, MidiDataLossReason::shutdown_discarded_data, true,
                               "WinMM returned undelivered long-message bytes during shutdown");
        }
        queue_changed.notify_all();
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
            input_backlog_bytes = pool.backlog_bytes;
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

    void drain_one_callback(std::unique_lock<std::mutex>& lock) {
        auto event = std::move(callbacks.front());
        callbacks.pop_front();
        lock.unlock();
        process_callback(event);
        lock.lock();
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

    Result<void> wait_for_returned_buffers() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        std::unique_lock lock(queue_mutex);
        while (!all_input_buffers_returned()) {
            if (!callbacks.empty()) {
                drain_one_callback(lock);
                continue;
            }
            if (!queue_changed.wait_until(lock, deadline, [&] { return !callbacks.empty(); })) {
                return Result<void>::failure(
                    {MidiErrorCode::close_failure,
                     "timed out waiting for WinMM to return submitted input headers",
                     "midiInReset", std::nullopt});
            }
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

    Result<void> wait_for_output_buffers(const char* operation,
                                         const std::chrono::milliseconds allowance) {
        const auto deadline = std::chrono::steady_clock::now() + allowance;
        std::unique_lock lock(queue_mutex);
        while (!all_output_buffers_returned()) {
            if (!output_completions.empty()) {
                drain_one_output_completion(lock);
                continue;
            }
            if (!queue_changed.wait_until(lock, deadline,
                                          [&] { return !output_completions.empty(); })) {
                return Result<void>::failure(
                    {MidiErrorCode::timeout,
                     "timed out waiting for WinMM to return submitted output headers",
                     operation, std::nullopt});
            }
        }
        return Result<void>::success();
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

    Result<void> send_on_worker(const NativeMidiMessage& message) {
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

        const auto expected_short_size = short_message_size(midi1->bytes.front());
        if (expected_short_size != 0 && midi1->bytes.size() == expected_short_size) {
            DWORD packed{};
            for (std::size_t index = 0; index < midi1->bytes.size(); ++index) {
                packed |= static_cast<DWORD>(midi1->bytes[index]) << (index * 8u);
            }
            const auto result = native_api->send_short(output_handle, packed);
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
        // Reserve the owner slot first: a failed allocation after a successful prepare
        // would otherwise leave the prepared header with a local owner only.
        output_buffers.reserve(output_buffers.size() + 1);
        auto buffer = std::make_unique<WinmmOutputBuffer>(*native_api, output_handle, midi1->bytes);
        const auto prepared = buffer->prepare();
        if (!prepared) return prepared;
        output_buffers.push_back(std::move(buffer));
        const auto submitted = output_buffers.back()->submit();
        if (!submitted) {
            const auto unprepared = output_buffers.back()->unprepare();
            if (!unprepared) return unprepared;
            output_buffers.pop_back();
            return submitted;
        }

        const auto timing = native_api->long_send_timing();
        const auto allowance =
            timing.base +
            std::chrono::ceil<std::chrono::milliseconds>(
                timing.per_byte *
                static_cast<std::chrono::microseconds::rep>(midi1->bytes.size()));
        if (!wait_for_output_buffers("midiOutLongMsg", allowance)) {
            // The driver did not finish in time. midiOutReset is asked to abort the
            // message, so the device may have received only part of it: this is never a
            // successful send, whether or not the reset works or hands the header back.
            const auto reset = native_api->reset_output(output_handle);
            if (reset != MMSYSERR_NOERROR) {
                return Result<void>::failure(
                    {MidiErrorCode::timeout,
                     "WinMM did not finish the long message in time and midiOutReset could "
                     "not abort it; the device may have received only part of it",
                     "midiOutLongMsg", static_cast<std::int64_t>(reset)});
            }
            const Result<void> timed_out = Result<void>::failure(
                {MidiErrorCode::timeout,
                 "WinMM did not finish the long message in time; an abort was requested "
                 "and the device may have received only part of it",
                 "midiOutLongMsg", std::nullopt});
            if (!wait_for_output_buffers("midiOutReset", timing.base)) return timed_out;
            // A header that cannot be unprepared stays owned for a later retry.
            if (output_buffers.back()->unprepare()) output_buffers.pop_back();
            return timed_out;
        }
        const auto unprepared = output_buffers.back()->unprepare();
        if (!unprepared) return unprepared;
        output_buffers.pop_back();
        ++transmitted_messages;
        return Result<void>::success();
    }

    Result<void> close_on_worker() {
        std::optional<MidiError> first_error;
        {
            // Under input_mutex: after this no native callback requeues a header.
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
            if (returned) {
                drain_pending_callbacks();
                std::scoped_lock input_lock(input_mutex);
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
    return {true, true, false, true, false};
}

MidiTransportDiagnostics WinmmTransport::diagnostics() const noexcept {
    return {impl_->native_callbacks.load(), impl_->delivered_messages.load(),
            impl_->transmitted_messages.load(), impl_->dropped_callbacks.load(),
            impl_->callbacks_after_acceptance_closed.load(),
            impl_->queue_high_water_mark.load()};
}

TransportState WinmmTransport::state() const noexcept { return lifecycle_.state(); }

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
