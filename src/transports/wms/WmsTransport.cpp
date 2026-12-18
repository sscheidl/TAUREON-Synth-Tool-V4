#include <taureon/transports/wms/WmsTransport.hpp>

#include "UmpChunking.hpp"
#include <taureon/core/midi/RouteResolver.hpp>
#include <taureon/core/midi/Ump.hpp>

#include <windows.h>
#include <objbase.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Midi2.h>
#include <winrt/Windows.Devices.Midi2.Enumeration.h>

#include <algorithm>
#include <bitset>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace taureon::midi::wms {
namespace native = winrt::Windows::Devices::Midi2;
namespace enumeration = winrt::Windows::Devices::Midi2::Enumeration;

namespace {

MidiError wms_error(const MidiErrorCode code, std::string message,
                    const winrt::hresult_error* error = nullptr) {
    if (error == nullptr) return {code, std::move(message), "WMS", std::nullopt};
    return {code, std::move(message) + ": " + winrt::to_string(error->message()), "WMS",
            static_cast<std::int64_t>(error->code())};
}

bool file_exists(const std::wstring& path) {
    const auto attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// The Windows MIDI Services Tools install the API beside their own programs instead of
// registering it. When no API sits beside this application, add that installed copy to the
// directories C++/WinRT's app-local activation fallback searches
// (LOAD_LIBRARY_SEARCH_DEFAULT_DIRS, application directory first), so users with the Tools
// installed need no redistributed API files.
void add_installed_tools_api_directory() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::wstring executable(32768, L'\0');
        const auto length = GetModuleFileNameW(nullptr, executable.data(),
                                                static_cast<DWORD>(executable.size()));
        if (length == 0 || length >= executable.size()) return;
        executable.resize(length);
        const auto separator = executable.find_last_of(L"\\/");
        if (separator != std::wstring::npos &&
            file_exists(executable.substr(0, separator + 1) + L"Windows.Devices.Midi2.dll")) {
            return;
        }
        std::wstring tools(MAX_PATH, L'\0');
        const auto expanded = ExpandEnvironmentStringsW(
            L"%ProgramFiles%\\Windows MIDI Services\\Tools", tools.data(),
            static_cast<DWORD>(tools.size()));
        if (expanded == 0 || expanded > tools.size()) return;
        tools.resize(expanded - 1);
        if (!file_exists(tools + L"\\Windows.Devices.Midi2.dll")) return;
        AddDllDirectory(tools.c_str());
    });
}

MidiError resolution_error(const RouteResolutionStatus status) {
    if (status == RouteResolutionStatus::missing) {
        return {MidiErrorCode::endpoint_missing, "WMS route is missing", {}, std::nullopt};
    }
    if (status == RouteResolutionStatus::ambiguous) {
        return {MidiErrorCode::endpoint_ambiguous, "WMS route is ambiguous", {}, std::nullopt};
    }
    return {MidiErrorCode::invalid_route, "WMS route is invalid", {}, std::nullopt};
}

} // namespace

struct WmsTransport::Impl {
    struct CallbackGate {
        std::mutex mutex;
        Impl* target{};
        std::atomic<bool> accepting{false};
        std::atomic<std::uint64_t> native_callbacks{0};
        std::atomic<std::uint64_t> late_callbacks{0};
    };

    struct ConnectionState {
        std::string endpoint_id;
        native::MidiEndpointConnection connection{nullptr};
        winrt::event_token receive_token{};
    };

    std::mutex queue_mutex;
    std::condition_variable queue_changed;
    std::deque<std::function<void()>> commands;
    std::deque<MidiStreamEvent> received_messages;
    std::bitset<16> queued_group_overflow_markers;
    bool queued_ungrouped_overflow_marker{};
    bool stopping{};
    bool startup_complete{};
    std::thread worker;

    bool apartment_initialized{};
    std::optional<MidiError> startup_error;
    native::MidiSession session{nullptr};
    std::vector<ConnectionState> connections;
    native::MidiEndpointConnection transmit_connection{nullptr};
    std::optional<std::uint8_t> transmit_group;
    std::shared_ptr<CallbackGate> callback_gate{std::make_shared<CallbackGate>()};
    std::atomic<std::uint64_t> delivered_messages{0};
    std::atomic<std::uint64_t> transmitted_messages{0};
    std::atomic<std::uint64_t> dropped_messages{0};
    std::atomic<std::uint64_t> queue_high_water_mark{0};
    std::atomic<std::uint64_t> next_stream_sequence{0};
    std::atomic<bool> worker_mta_apartment_observed{false};

    std::mutex handler_mutex;
    MidiMessageHandler message_handler;
    MidiStreamEventHandler stream_event_handler;
    EndpointChangeHandler endpoint_handler;

    Impl() : worker([this] { worker_main(); }) {
        callback_gate->target = this;
        std::unique_lock lock(queue_mutex);
        queue_changed.wait(lock, [this] { return startup_complete; });
    }

    ~Impl() {
        static_cast<void>(invoke([this] { return close_on_worker(); }));
        {
            std::scoped_lock lock(callback_gate->mutex);
            callback_gate->target = nullptr;
        }
        {
            std::scoped_lock lock(queue_mutex);
            stopping = true;
        }
        queue_changed.notify_all();
        if (worker.joinable()) worker.join();
    }

    void enqueue_received(NativeMidiMessage message) {
        std::scoped_lock lock(queue_mutex);
        constexpr std::size_t receive_capacity = 1024;
        if (received_messages.size() >= receive_capacity) {
            ++dropped_messages;
            std::optional<std::uint8_t> group;
            if (const auto* ump = std::get_if<UmpNativeMessage>(&message.data);
                ump != nullptr && !ump->words.empty()) {
                group = static_cast<std::uint8_t>((ump->words.front() >> 24u) & 0x0fu);
            }
            const bool already_marked = group ? queued_group_overflow_markers.test(*group) :
                                                queued_ungrouped_overflow_marker;
            if (!already_marked) {
                if (group) queued_group_overflow_markers.set(*group);
                else queued_ungrouped_overflow_marker = true;
                received_messages.push_back(
                    {next_stream_sequence.fetch_add(1, std::memory_order_relaxed),
                     MidiDataLossEvent{MidiBackend::windows_midi_services,
                                       MidiDataLossReason::queue_overflow, true, group,
                                       "WMS receive queue overflow", std::nullopt}});
            }
            return;
        }
        received_messages.push_back(
            {next_stream_sequence.fetch_add(1, std::memory_order_relaxed), std::move(message)});
        const auto depth = static_cast<std::uint64_t>(received_messages.size());
        auto high_water = queue_high_water_mark.load(std::memory_order_relaxed);
        while (depth > high_water &&
               !queue_high_water_mark.compare_exchange_weak(
                   high_water, depth, std::memory_order_relaxed)) {}
        queue_changed.notify_one();
    }

    void record_dequeued_loss_marker(const MidiStreamEvent& event) {
        const auto* loss = std::get_if<MidiDataLossEvent>(&event.payload);
        if (loss == nullptr || loss->reason != MidiDataLossReason::queue_overflow) return;
        if (loss->group) queued_group_overflow_markers.reset(*loss->group);
        else queued_ungrouped_overflow_marker = false;
    }

    void process_received(MidiStreamEvent event) {
        MidiMessageHandler handler;
        MidiStreamEventHandler stream_handler;
        {
            std::scoped_lock lock(handler_mutex);
            handler = message_handler;
            stream_handler = stream_event_handler;
        }
        if (stream_handler) stream_handler(event);
        if (const auto* message = std::get_if<NativeMidiMessage>(&event.payload);
            message != nullptr) {
            if (handler) handler(*message);
            if (stream_handler || handler) ++delivered_messages;
        }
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

    void initialize_runtime() {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            apartment_initialized = true;
            APTTYPE apartment_type{};
            APTTYPEQUALIFIER apartment_qualifier{};
            const auto apartment_result =
                CoGetApartmentType(&apartment_type, &apartment_qualifier);
            if (FAILED(apartment_result) || apartment_type != APTTYPE_MTA) {
                throw std::runtime_error("WMS worker did not enter the required MTA apartment");
            }
            worker_mta_apartment_observed.store(true, std::memory_order_release);
            // The preview API uses Windows' WinRT activation with C++/WinRT's app-local
            // fallback. The separate Microsoft.Windows.Devices.Midi2 RC4
            // registration/bootstrapper is no longer part of this API.
            add_installed_tools_api_directory();
            winrt::hresult_error activation_error;
            const auto api = winrt::try_get_activation_factory<
                native::MidiApi, native::IMidiApiStatics>(activation_error);
            if (!api) {
                startup_error = wms_error(MidiErrorCode::backend_unavailable,
                    "Windows MIDI Services API could not be activated; install the "
                    "Windows MIDI Services Tools, keep Windows.Devices.Midi2.dll beside "
                    "the application, or choose WinMM",
                    &activation_error);
            } else if (!api.EnsureServiceAvailable()) {
                const auto mode = api.GetCurrentlySelectedApiMode();
                startup_error = wms_error(MidiErrorCode::backend_unavailable,
                    mode == native::MidiApiMode::LegacyMode
                        ? "Windows MIDI Services is in Legacy API mode; choose WinMM"
                        : "Windows MIDI Services cannot be reached; choose WinMM");
            }
        } catch (const winrt::hresult_error& error) {
            startup_error = wms_error(MidiErrorCode::backend_unavailable,
                                      "WMS runtime initialization failed", &error);
        } catch (const std::exception& error) {
            startup_error = wms_error(MidiErrorCode::backend_unavailable, error.what());
        }
    }

    void shutdown_runtime() noexcept {
        if (apartment_initialized) {
            winrt::uninit_apartment();
            apartment_initialized = false;
        }
    }

    void worker_main() {
        initialize_runtime();
        {
            std::scoped_lock lock(queue_mutex);
            startup_complete = true;
        }
        queue_changed.notify_all();

        for (;;) {
            std::function<void()> command;
            std::optional<MidiStreamEvent> received;
            {
                std::unique_lock lock(queue_mutex);
                queue_changed.wait(lock, [this] {
                    return stopping || !commands.empty() || !received_messages.empty();
                });
                if (!commands.empty()) {
                    command = std::move(commands.front());
                    commands.pop_front();
                } else if (!received_messages.empty()) {
                    received = std::move(received_messages.front());
                    received_messages.pop_front();
                    record_dequeued_loss_marker(*received);
                } else if (stopping) {
                    break;
                }
            }
            if (command) command();
            else if (received) process_received(std::move(*received));
        }
        static_cast<void>(close_on_worker());
        shutdown_runtime();
    }

    Result<void> require_runtime() const {
        if (startup_error) return Result<void>::failure(*startup_error);
        return Result<void>::success();
    }

    void append_route(std::vector<MidiEndpointDescriptor>& routes,
                      const enumeration::MidiEndpointDeviceInformation& endpoint,
                      const std::uint8_t group, const MidiDirection direction) const {
        const auto endpoint_id = winrt::to_string(endpoint.EndpointDeviceId());
        const auto name = winrt::to_string(endpoint.Name());
        routes.push_back({{MidiBackend::windows_midi_services, direction,
                           WmsRouteIdentity{endpoint_id, group}},
                          name, MidiProtocol::ump,
                          {direction == MidiDirection::input, direction == MidiDirection::output,
                           true, true},
                          std::nullopt, std::nullopt});
    }

    Result<std::vector<MidiEndpointDescriptor>> enumerate_on_worker() const {
        const auto runtime = require_runtime();
        if (!runtime) {
            return Result<std::vector<MidiEndpointDescriptor>>::failure(runtime.error());
        }
        try {
            const auto filters = enumeration::MidiEndpointDeviceInformationFilters::AllStandardEndpoints |
                                 enumeration::MidiEndpointDeviceInformationFilters::DiagnosticLoopback |
                                 enumeration::MidiEndpointDeviceInformationFilters::VirtualDeviceResponder;
            const auto endpoints = enumeration::MidiEndpointDeviceInformation::FindAll(
                enumeration::MidiEndpointDeviceInformationSortOrder::EndpointDeviceId, filters);
            std::vector<MidiEndpointDescriptor> routes;
            for (const auto& endpoint : endpoints) {
                for (const auto& block : endpoint.GetGroupTerminalBlocks()) {
                    const auto first_group = block.FirstGroup().Index();
                    for (std::uint8_t offset = 0; offset < block.GroupCount(); ++offset) {
                        const auto group = static_cast<std::uint8_t>(first_group + offset);
                        if (block.Direction() ==
                            enumeration::MidiGroupTerminalBlockDirection::BlockInput) {
                            // Block directions are from the device's perspective: its input is our TX.
                            append_route(routes, endpoint, group, MidiDirection::output);
                        } else if (block.Direction() ==
                                   enumeration::MidiGroupTerminalBlockDirection::BlockOutput) {
                            append_route(routes, endpoint, group, MidiDirection::input);
                        } else {
                            append_route(routes, endpoint, group, MidiDirection::input);
                            append_route(routes, endpoint, group, MidiDirection::output);
                        }
                    }
                }
            }
            return Result<std::vector<MidiEndpointDescriptor>>::success(std::move(routes));
        } catch (const winrt::hresult_error& error) {
            return Result<std::vector<MidiEndpointDescriptor>>::failure(
                wms_error(MidiErrorCode::native_api_error, "WMS endpoint enumeration failed", &error));
        }
    }

    Result<MidiEndpointDescriptor> resolve_endpoint(
        const MidiRouteIdentity& route,
        const std::vector<MidiEndpointDescriptor>& available) const {
        if (route.backend != MidiBackend::windows_midi_services) {
            return Result<MidiEndpointDescriptor>::failure(
                {MidiErrorCode::invalid_route, "route is not WMS", {}, std::nullopt});
        }
        const auto resolved = resolve_route(route, available);
        if (resolved.status != RouteResolutionStatus::exact) {
            return Result<MidiEndpointDescriptor>::failure(resolution_error(resolved.status));
        }
        return Result<MidiEndpointDescriptor>::success(*resolved.endpoint);
    }

    Result<void> open_on_worker(const MidiConnectionRequest& request) {
        const auto runtime = require_runtime();
        if (!runtime) return runtime;
        const auto available = enumerate_on_worker();
        if (!available) return Result<void>::failure(available.error());

        std::vector<std::string> endpoint_ids;
        std::optional<std::string> receive_endpoint_id;
        std::optional<std::uint8_t> receive_group;
        std::optional<std::string> transmit_endpoint_id;
        const auto validate = [&](const std::optional<MidiRouteIdentity>& route,
                                  const MidiDirection direction) -> Result<void> {
            if (!route) return Result<void>::success();
            if (route->direction != direction) {
                return Result<void>::failure(
                    {MidiErrorCode::invalid_route, "WMS route direction mismatch", {}, std::nullopt});
            }
            const auto resolved = resolve_endpoint(*route, available.value());
            if (!resolved) return Result<void>::failure(resolved.error());
            const auto* native_identity = std::get_if<WmsRouteIdentity>(&route->native);
            if (native_identity == nullptr) {
                return Result<void>::failure(
                    {MidiErrorCode::invalid_route, "invalid WMS identity variant", {}, std::nullopt});
            }
            if (std::find(endpoint_ids.begin(), endpoint_ids.end(),
                          native_identity->endpoint_device_id) == endpoint_ids.end()) {
                endpoint_ids.push_back(native_identity->endpoint_device_id);
            }
            if (direction == MidiDirection::input) {
                receive_endpoint_id = native_identity->endpoint_device_id;
                receive_group = native_identity->group;
            } else {
                transmit_endpoint_id = native_identity->endpoint_device_id;
                transmit_group = native_identity->group;
            }
            return Result<void>::success();
        };

        const auto rx = validate(request.receive_route, MidiDirection::input);
        if (!rx) return rx;
        const auto tx = validate(request.transmit_route, MidiDirection::output);
        if (!tx) return tx;

        try {
            session = native::MidiSession::Create(L"TAUREON V4 WMS transport");
            for (const auto& endpoint_id : endpoint_ids) {
                auto connection = session.CreateEndpointConnection(winrt::to_hstring(endpoint_id));
                winrt::event_token receive_token{};
                if (receive_endpoint_id && endpoint_id == *receive_endpoint_id) {
                    const auto gate = callback_gate;
                    const auto selected_group = *receive_group;
                    receive_token = connection.MessageReceived(
                        [gate, selected_group](native::IMidiMessageReceivedEventSource const&,
                                               native::MidiMessageReceivedEventArgs const& args) {
                            ++gate->native_callbacks;
                            if (!gate->accepting.load(std::memory_order_acquire)) {
                                ++gate->late_callbacks;
                                return;
                            }
                            try {
                                const auto packet = args.GetMessagePacket();
                                const auto native_words = packet.GetAllWords();
                                std::vector<std::uint32_t> words(native_words.begin(),
                                                                 native_words.end());
                                if (words.empty()) return;
                                const auto message_type =
                                    static_cast<std::uint8_t>((words.front() >> 28u) & 0x0Fu);
                                if (message_type >= 1 && message_type <= 5 &&
                                    ((words.front() >> 24u) & 0x0Fu) != selected_group) {
                                    return;
                                }
                                NativeMidiMessage message{
                                    MidiBackend::windows_midi_services,
                                    UmpNativeMessage{std::move(words)},
                                    MidiTimestamp{args.Timestamp(), "wms-native-ticks"}};
                                std::scoped_lock lock(gate->mutex);
                                if (!gate->accepting.load(std::memory_order_acquire) ||
                                    gate->target == nullptr) {
                                    ++gate->late_callbacks;
                                    return;
                                }
                                gate->target->enqueue_received(std::move(message));
                            } catch (...) {
                                std::scoped_lock lock(gate->mutex);
                                if (gate->target != nullptr) ++gate->target->dropped_messages;
                            }
                        });
                }
                if (!connection.Open()) {
                    static_cast<void>(close_on_worker());
                    return Result<void>::failure(
                        wms_error(MidiErrorCode::open_failure, "WMS endpoint open failed"));
                }
                if (transmit_endpoint_id && endpoint_id == *transmit_endpoint_id) {
                    transmit_connection = connection;
                }
                connections.push_back({endpoint_id, std::move(connection), receive_token});
            }
            callback_gate->accepting.store(true, std::memory_order_release);
            return Result<void>::success();
        } catch (const winrt::hresult_error& error) {
            static_cast<void>(close_on_worker());
            return Result<void>::failure(
                wms_error(MidiErrorCode::open_failure, "WMS session open failed", &error));
        }
    }

    Result<void> close_on_worker() {
        callback_gate->accepting.store(false, std::memory_order_release);
        for (;;) {
            std::optional<MidiStreamEvent> event;
            {
                std::scoped_lock lock(queue_mutex);
                if (received_messages.empty()) break;
                event = std::move(received_messages.front());
                received_messages.pop_front();
                record_dequeued_loss_marker(*event);
            }
            process_received(std::move(*event));
        }
        try {
            if (session) {
                for (auto& state : connections) {
                    if (state.receive_token) {
                        state.connection.MessageReceived(state.receive_token);
                        state.receive_token = {};
                    }
                }
                transmit_connection = nullptr;
                transmit_group.reset();
                for (const auto& state : connections) {
                    session.DisconnectEndpointConnection(state.connection.ConnectionId());
                }
                connections.clear();
                session.Close();
                session = nullptr;
            }
            return Result<void>::success();
        } catch (const winrt::hresult_error& error) {
            connections.clear();
            session = nullptr;
            return Result<void>::failure(
                wms_error(MidiErrorCode::close_failure, "WMS session close failed", &error));
        }
    }

    Result<void> send_on_worker(const NativeMidiMessage& message,
                                const MidiSendControl* control = nullptr) {
        if (!transmit_connection || !transmit_group) {
            return Result<void>::failure(
                {MidiErrorCode::invalid_state, "WMS output is not open", "WMS", std::nullopt});
        }
        if (message.backend != MidiBackend::windows_midi_services) {
            return Result<void>::failure(
                {MidiErrorCode::invalid_route, "message is not for WMS", "WMS", std::nullopt});
        }
        const auto* ump = std::get_if<UmpNativeMessage>(&message.data);
        if (ump == nullptr || ump->words.empty()) {
            return Result<void>::failure(
                {MidiErrorCode::malformed_data, "WMS requires non-empty UMP words", "WMS",
                 std::nullopt});
        }
        for (std::size_t offset = 0; offset < ump->words.size();) {
            const auto first_word = ump->words[offset];
            const auto packet_size = midi::ump_packet_word_count(first_word);
            if (offset + packet_size > ump->words.size()) {
                return Result<void>::failure(
                    {MidiErrorCode::incomplete_data, "truncated UMP packet", "WMS",
                     std::nullopt});
            }
            const auto message_type = static_cast<std::uint8_t>((first_word >> 28u) & 0x0Fu);
            if (message_type >= 1 && message_type <= 5 &&
                ((first_word >> 24u) & 0x0Fu) != *transmit_group) {
                return Result<void>::failure(
                    {MidiErrorCode::invalid_route,
                     "UMP group does not match the selected WMS transmit route", "WMS",
                     std::nullopt});
            }
            offset += packet_size;
        }

        try {
            auto timestamp = native::MidiClock::TimestampConstantSendImmediately();
            if (message.timestamp && message.timestamp->domain == "wms-native-ticks") {
                timestamp = message.timestamp->native_value;
            }
            // The API rejects a call that carries more words than the connection
            // supports, so a long SysEx7 message is handed over in several calls, split
            // between whole packets. The limit is the connection's own and is not assumed.
            // A scheduled message stays in one call: the service orders by arrival only
            // within its scheduler queue, so parts that straddle the due time could be
            // delivered out of order.
            const bool scheduled =
                timestamp != native::MidiClock::TimestampConstantSendImmediately();
            auto refused = native::MidiSendMessageResults{};
            std::optional<MidiError> raised;
            ChunkPacing pacing;
            if (control != nullptr) {
                pacing.chunk_words = control->chunk_bytes / sizeof(std::uint32_t);
                pacing.delay = control->chunk_delay;
                pacing.stop = control->stop;
                if (control->on_progress) {
                    pacing.on_progress = [control](const std::size_t words) {
                        control->on_progress(words * sizeof(std::uint32_t));
                    };
                }
            }
            const auto outcome = send_ump_paced(
                ump->words, transmit_connection.GetSupportedMaxMidiWordsPerTransmission(),
                !scheduled, pacing, [&](const std::span<const std::uint32_t> chunk) {
                    try {
                        // The parts are sent from the caller's storage: no allocation
                        // can fail between two transmissions of one message.
                        const auto result = transmit_connection.SendMultipleMessagesWordArray(
                            timestamp,
                            static_cast<std::uint32_t>(chunk.data() - ump->words.data()),
                            static_cast<std::uint32_t>(chunk.size()), ump->words);
                        if (native::MidiEndpointConnection::SendMessageSucceeded(result)) {
                            return true;
                        }
                        refused = result;
                    } catch (const winrt::hresult_error& error) {
                        raised = wms_error(MidiErrorCode::native_api_error,
                                           "WMS UMP send failed", &error);
                    }
                    return false;
                });
            if (!outcome) return Result<void>::failure(outcome.error());
            if (outcome.value().stopped) {
                return Result<void>::failure(
                    {MidiErrorCode::transfer_cancelled,
                     "WMS send cancelled" + describe_partial_send(outcome.value()), "WMS",
                     std::nullopt});
            }
            if (!outcome.value().complete) {
                const auto progress = describe_partial_send(outcome.value());
                if (raised) {
                    raised->message += progress;
                    return Result<void>::failure(std::move(*raised));
                }
                return Result<void>::failure(
                    {MidiErrorCode::native_api_error,
                     "WMS UMP send failed: " +
                         describe_send_results(static_cast<std::uint32_t>(refused)) + progress,
                     "WMS", static_cast<std::int64_t>(refused)});
            }
            ++transmitted_messages;
            return Result<void>::success();
        } catch (const winrt::hresult_error& error) {
            return Result<void>::failure(
                wms_error(MidiErrorCode::native_api_error, "WMS UMP send failed", &error));
        }
    }
};

WmsTransport::WmsTransport() : impl_(std::make_unique<Impl>()) {}

WmsTransport::~WmsTransport() { static_cast<void>(close()); }

MidiBackend WmsTransport::backend() const noexcept {
    return MidiBackend::windows_midi_services;
}

MidiTransportCapabilities WmsTransport::capabilities() const noexcept {
    return {true, true, false, true, true, true};
}

MidiTransportDiagnostics WmsTransport::diagnostics() const noexcept {
    return {impl_->callback_gate->native_callbacks.load(), impl_->delivered_messages.load(),
            impl_->transmitted_messages.load(), impl_->dropped_messages.load(),
            impl_->callback_gate->late_callbacks.load(),
            impl_->queue_high_water_mark.load(),
            impl_->worker_mta_apartment_observed.load(std::memory_order_acquire)};
}

TransportState WmsTransport::state() const noexcept { return lifecycle_.state(); }

Result<std::vector<MidiEndpointDescriptor>> WmsTransport::enumerate() {
    return impl_->invoke([this] { return impl_->enumerate_on_worker(); });
}

Result<void> WmsTransport::open(const MidiConnectionRequest& request) {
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

Result<void> WmsTransport::close() {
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

Result<void> WmsTransport::send_controlled(const NativeMidiMessage& message,
                                           const MidiSendControl& control) {
    if (lifecycle_.state() != TransportState::open) {
        return Result<void>::failure(
            {MidiErrorCode::invalid_state, "WMS transport is not open", "WMS", std::nullopt});
    }
    return impl_->invoke(
        [this, &message, &control] { return impl_->send_on_worker(message, &control); });
}

Result<void> WmsTransport::send(const NativeMidiMessage& message) {
    if (lifecycle_.state() != TransportState::open) {
        return Result<void>::failure(
            {MidiErrorCode::invalid_state, "WMS transport is not open", "WMS", std::nullopt});
    }
    return impl_->invoke([this, message] { return impl_->send_on_worker(message); });
}

void WmsTransport::set_message_handler(MidiMessageHandler handler) {
    std::scoped_lock lock(impl_->handler_mutex);
    impl_->message_handler = std::move(handler);
}

void WmsTransport::set_stream_event_handler(MidiStreamEventHandler handler) {
    std::scoped_lock lock(impl_->handler_mutex);
    impl_->stream_event_handler = std::move(handler);
}

void WmsTransport::set_endpoint_change_handler(EndpointChangeHandler handler) {
    std::scoped_lock lock(impl_->handler_mutex);
    impl_->endpoint_handler = std::move(handler);
}

} // namespace taureon::midi::wms
