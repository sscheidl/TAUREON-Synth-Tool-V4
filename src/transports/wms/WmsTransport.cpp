#include <taureon/transports/wms/WmsTransport.hpp>

#include "UmpChunking.hpp"
#include "WmsEndpointTracker.hpp"
#include "WmsReceiveQueue.hpp"
#include "WmsRoutes.hpp"
#include <taureon/core/midi/RouteResolver.hpp>
#include <taureon/core/midi/Ump.hpp>

#include <windows.h>
#include <objbase.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Devices.Midi2.h>
#include <winrt/Windows.Devices.Midi2.Enumeration.h>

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

// Match Microsoft's detect-midi-services sample. RtlGetVersion does not depend
// on the host executable's compatibility manifest (this transport is reusable).
bool supported_windows_version() {
    using GetVersion = LONG (WINAPI*)(OSVERSIONINFOW*);
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto get_version = ntdll ? reinterpret_cast<GetVersion>(
        GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
    OSVERSIONINFOW version{};
    version.dwOSVersionInfoSize = sizeof(version);
    return get_version && get_version(&version) == 0 &&
           version.dwMajorVersion >= 10 && version.dwBuildNumber >= 26200;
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
    struct ConnectionState {
        std::string endpoint_id;
        native::MidiEndpointConnection connection{nullptr};
        winrt::event_token receive_token{};
    };

    std::mutex queue_mutex;
    std::condition_variable queue_changed;
    std::deque<std::function<void()>> commands;
    bool stopping{};
    bool startup_complete{};

    bool apartment_initialized{};
    std::optional<MidiError> startup_error;
    std::optional<bool> api_system_provided;
    native::MidiSession session{nullptr};
    std::vector<ConnectionState> connections;
    native::MidiEndpointConnection transmit_connection{nullptr};
    std::optional<std::uint8_t> transmit_group;
    // Shared with the MessageReceived handlers, which can outlive a connection and even
    // this object; the queue rejects them once their session is closed.
    std::shared_ptr<WmsReceiveQueue> receive_queue;

    // Endpoint watcher. Its handlers run on WinRT threads and hand plain route lists to
    // the worker through the gate, which ~Impl closes before the worker stops.
    struct WatchGate {
        std::mutex mutex;
        Impl* target{};
    };
    std::shared_ptr<WatchGate> watch_gate;
    // Holds a watcher that has been told to stop until it reports Stopped.
    struct WatcherStop {
        std::mutex mutex;
        std::condition_variable changed;
        bool stopped{};
        enumeration::MidiEndpointDeviceWatcher keep_alive{nullptr};
    };
    enumeration::MidiEndpointDeviceWatcher watcher{nullptr};       // worker
    winrt::event_token watcher_added{};                           // worker
    winrt::event_token watcher_removed{};                         // worker
    winrt::event_token watcher_updated{};                         // worker
    winrt::event_token watcher_completed{};                       // worker
    WmsEndpointTracker endpoint_tracker;                           // worker
    // The open route went away: state() reports failed and sends fail until close().
    std::atomic<bool> route_lost{false};
    std::atomic<std::uint64_t> delivered_messages{0};
    std::atomic<std::uint64_t> transmitted_messages{0};
    std::atomic<bool> worker_mta_apartment_observed{false};

    std::mutex handler_mutex;
    MidiMessageHandler message_handler;
    MidiStreamEventHandler stream_event_handler;
    EndpointChangeHandler endpoint_handler;

    // Declared last: the thread starts in the constructor and uses every member above.
    std::thread worker;

    Impl()
        : receive_queue(std::make_shared<WmsReceiveQueue>([this] { wake_worker(); })),
          watch_gate(std::make_shared<WatchGate>()), worker([this] { worker_main(); }) {
        std::unique_lock lock(queue_mutex);
        queue_changed.wait(lock, [this] { return startup_complete; });
    }

    ~Impl() {
        static_cast<void>(invoke([this] { return close_on_worker(); }));
        receive_queue->close_session();
        {
            // No watcher handler posts to the worker after this.
            std::scoped_lock lock(watch_gate->mutex);
            watch_gate->target = nullptr;
        }
        {
            std::scoped_lock lock(queue_mutex);
            stopping = true;
        }
        queue_changed.notify_all();
        if (worker.joinable()) worker.join();
    }

    // Called by the receive queue, outside its lock, after an event was added.
    void wake_worker() {
        { std::scoped_lock lock(queue_mutex); }
        queue_changed.notify_one();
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

    // The worker of the last transport would otherwise take the process's MTA down with it.
    // That runs while Windows may still be calling back, and a transport created meanwhile
    // cannot activate the API. The MTA is kept until the process ends, once per process.
    static void keep_process_mta() {
        static const HRESULT kept = [] {
            CO_MTA_USAGE_COOKIE cookie{};
            return CoIncrementMTAUsage(&cookie);
        }();
        winrt::check_hresult(kept);
    }

    void initialize_runtime() {
        try {
            keep_process_mta();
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
            // Never activate the preview API on an unsupported Windows version.
            if (!supported_windows_version()) {
                startup_error = wms_error(MidiErrorCode::backend_unavailable,
                    "Windows MIDI Services API requires Windows 11 25H2 or newer; choose WinMM");
                return;
            }
            // The preview API uses Windows' WinRT activation with C++/WinRT's app-local
            // fallback. The separate Microsoft.Windows.Devices.Midi2 RC4
            // registration/bootstrapper is no longer part of this API.
            winrt::hresult_error activation_error;
            const auto api = winrt::try_get_activation_factory<
                native::MidiApi, native::IMidiApiStatics>(activation_error);
            if (!api) {
                startup_error = wms_error(MidiErrorCode::backend_unavailable,
                    "Windows MIDI Services API could not be activated; install the "
                    "permitted app-local Preview 11 DLL and PRI with the application, "
                    "use the API supplied by Windows, or choose WinMM",
                    &activation_error);
                return;
            }
            // Query the new interface defensively: an older app-local copy may
            // lack it. This is source diagnosis, not an API version number.
            if (const auto statics2 = api.try_as<native::IMidiApiStatics2>()) {
                api_system_provided = statics2.IsSystemProvided();
            }
            if (!api.EnsureServiceAvailable()) {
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
        if (!startup_error) start_watcher();
    }

    static enumeration::MidiEndpointDeviceInformationFilters endpoint_filters() noexcept {
        return enumeration::MidiEndpointDeviceInformationFilters::AllStandardEndpoints |
               enumeration::MidiEndpointDeviceInformationFilters::DiagnosticLoopback |
               enumeration::MidiEndpointDeviceInformationFilters::VirtualDeviceResponder;
    }

    // Any thread. Hands an endpoint event to the worker while the transport exists.
    static void post_endpoint_event(const std::shared_ptr<WatchGate>& gate,
                                    std::function<void(Impl&)> event) {
        std::scoped_lock gate_lock(gate->mutex);
        auto* impl = gate->target;
        if (impl == nullptr) return;
        {
            std::scoped_lock lock(impl->queue_mutex);
            impl->commands.emplace_back([impl, event = std::move(event)] { event(*impl); });
        }
        impl->queue_changed.notify_one();
    }

    static void watch_endpoint(const std::shared_ptr<WatchGate>& gate,
                               const enumeration::MidiEndpointDeviceInformation& device,
                               const bool update) {
        try {
            auto endpoint_id = winrt::to_string(device.EndpointDeviceId());
            auto routes = routes_of(device);
            post_endpoint_event(gate, [endpoint_id = std::move(endpoint_id),
                                       routes = std::move(routes), update](Impl& impl) mutable {
                impl.apply_endpoint_changes(
                    update ? impl.endpoint_tracker.updated(endpoint_id, std::move(routes)) :
                             impl.endpoint_tracker.added(endpoint_id, std::move(routes)));
            });
        } catch (...) {
            // A device that cannot be read is reported by the next event or enumerate().
        }
    }

    // Worker. Without a watcher the transport still works; it reports no endpoint
    // changes then.
    void start_watcher() noexcept {
        try {
            {
                std::scoped_lock lock(watch_gate->mutex);
                watch_gate->target = this;
            }
            watcher = enumeration::MidiEndpointDeviceWatcher::Create(endpoint_filters());
            if (!watcher) return;
            const auto gate = watch_gate;
            watcher_added = watcher.Added(
                [gate](enumeration::MidiEndpointDeviceWatcher const&,
                       enumeration::MidiEndpointDeviceInformationAddedEventArgs const& args) {
                    watch_endpoint(gate, args.AddedDevice(), false);
                });
            watcher_updated = watcher.Updated(
                [gate](enumeration::MidiEndpointDeviceWatcher const&,
                       enumeration::MidiEndpointDeviceInformationUpdatedEventArgs const& args) {
                    watch_endpoint(gate, args.UpdatedDevice(), true);
                });
            watcher_removed = watcher.Removed(
                [gate](enumeration::MidiEndpointDeviceWatcher const&,
                       enumeration::MidiEndpointDeviceInformationRemovedEventArgs const& args) {
                    try {
                        auto endpoint_id = winrt::to_string(args.RemovedDevice().EndpointDeviceId());
                        post_endpoint_event(gate, [endpoint_id = std::move(endpoint_id)](Impl& impl) {
                            impl.apply_endpoint_changes(impl.endpoint_tracker.removed(endpoint_id));
                        });
                    } catch (...) {
                    }
                });
            watcher_completed = watcher.EnumerationCompleted(
                [gate](enumeration::MidiEndpointDeviceWatcher const&,
                       winrt::Windows::Foundation::IInspectable const&) {
                    try {
                        post_endpoint_event(gate, [](Impl& impl) {
                            impl.endpoint_tracker.enumeration_completed();
                        });
                    } catch (...) {
                    }
                });
            watcher.Start();
        } catch (...) {
            stop_watcher();
        }
    }

    // Worker. Stop() only asks the watcher to stop: Windows goes on delivering events until
    // Stopped, and the Preview 11 watcher receives them through a plain pointer to itself.
    // Releasing it earlier lets such an event use a destroyed object and crashes the
    // process, so it is kept until Stopped. No lock is held while waiting.
    void stop_watcher() noexcept {
        if (watcher) {
            try {
                if (watcher_added) watcher.Added(watcher_added);
                if (watcher_updated) watcher.Updated(watcher_updated);
                if (watcher_removed) watcher.Removed(watcher_removed);
                if (watcher_completed) watcher.EnumerationCompleted(watcher_completed);
                using Status = winrt::Windows::Devices::Enumeration::DeviceWatcherStatus;
                const auto status = watcher.Status();
                if (status == Status::Started || status == Status::EnumerationCompleted) {
                    stop_and_wait(watcher);
                }
            } catch (...) {
            }
        }
        watcher_added = {};
        watcher_updated = {};
        watcher_removed = {};
        watcher_completed = {};
        watcher = nullptr;
    }

    static void stop_and_wait(const enumeration::MidiEndpointDeviceWatcher& running) {
        const auto stop = std::make_shared<WatcherStop>();
        stop->keep_alive = running;
        running.Stopped([stop](enumeration::MidiEndpointDeviceWatcher const&,
                               winrt::Windows::Foundation::IInspectable const&) {
            enumeration::MidiEndpointDeviceWatcher release{nullptr};
            {
                std::scoped_lock lock(stop->mutex);
                stop->stopped = true;
                std::swap(release, stop->keep_alive);
            }
            stop->changed.notify_all();
        });
        // If this throws or the wait runs out, keep_alive still holds the watcher: a late
        // event then finds a live object, at the cost of leaking it if Stopped never comes.
        running.Stop();
        std::unique_lock lock(stop->mutex);
        static_cast<void>(stop->changed.wait_for(lock, std::chrono::seconds(5),
                                                 [&] { return stop->stopped; }));
    }

    // Worker. A lost selected route fails the transport; every change goes to the
    // endpoint handler, under the same rules as the other handlers.
    void apply_endpoint_changes(const std::vector<EndpointChange>& changes) {
        if (changes.empty()) return;
        for (const auto& change : changes) {
            if (change.kind == EndpointChangeKind::selected_route_unavailable) {
                route_lost.store(true, std::memory_order_release);
            }
        }
        EndpointChangeHandler handler;
        {
            std::scoped_lock lock(handler_mutex);
            handler = endpoint_handler;
        }
        if (!handler) return;
        for (const auto& change : changes) handler(change);
    }

    void shutdown_runtime() noexcept {
        stop_watcher();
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
                    return stopping || !commands.empty() || receive_queue->has_events();
                });
                if (!commands.empty()) {
                    command = std::move(commands.front());
                    commands.pop_front();
                } else if (auto event = receive_queue->pop()) {
                    received = std::move(event);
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

    template <typename Direction>
    static BlockInfo::Direction block_direction(const Direction direction) noexcept {
        // MidiFunctionBlockDirection and MidiGroupTerminalBlockDirection share the values.
        switch (static_cast<int>(direction)) {
        case 1: return BlockInfo::Direction::input;
        case 2: return BlockInfo::Direction::output;
        case 3: return BlockInfo::Direction::bidirectional;
        default: return BlockInfo::Direction::undefined;
        }
    }

    // One helper for enumerate() and the endpoint watcher, so listing and opening never
    // disagree about an endpoint's routes.
    static std::vector<MidiEndpointDescriptor> routes_of(
        const enumeration::MidiEndpointDeviceInformation& endpoint) {
        std::vector<BlockInfo> function_blocks;
        for (const auto& block : endpoint.GetDeclaredFunctionBlocks()) {
            function_blocks.push_back({block.FirstGroup().Index(), block.GroupCount(),
                                       block_direction(block.Direction()), block.IsActive(),
                                       winrt::to_string(block.Name())});
        }
        std::vector<BlockInfo> terminal_blocks;
        for (const auto& block : endpoint.GetGroupTerminalBlocks()) {
            terminal_blocks.push_back({block.FirstGroup().Index(), block.GroupCount(),
                                       block_direction(block.Direction()), true,
                                       winrt::to_string(block.Name())});
        }
        return routes_from_blocks(winrt::to_string(endpoint.EndpointDeviceId()),
                                  winrt::to_string(endpoint.Name()), function_blocks,
                                  terminal_blocks);
    }

    Result<std::vector<MidiEndpointDescriptor>> enumerate_on_worker() const {
        const auto runtime = require_runtime();
        if (!runtime) {
            return Result<std::vector<MidiEndpointDescriptor>>::failure(runtime.error());
        }
        try {
            const auto endpoints = enumeration::MidiEndpointDeviceInformation::FindAll(
                enumeration::MidiEndpointDeviceInformationSortOrder::EndpointDeviceId,
                endpoint_filters());
            std::vector<MidiEndpointDescriptor> routes;
            for (const auto& endpoint : endpoints) {
                auto endpoint_routes = routes_of(endpoint);
                routes.insert(routes.end(), std::make_move_iterator(endpoint_routes.begin()),
                              std::make_move_iterator(endpoint_routes.end()));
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
        route_lost.store(false, std::memory_order_release);
        endpoint_tracker.select(request.receive_route, request.transmit_route);

        try {
            // Accept from the start: messages begin to flow at Open().
            const auto receive_session = receive_queue->open_session();
            session = native::MidiSession::Create(L"TAUREON V4 WMS transport");
            for (const auto& endpoint_id : endpoint_ids) {
                auto connection = session.CreateEndpointConnection(winrt::to_hstring(endpoint_id));
                winrt::event_token receive_token{};
                if (receive_endpoint_id && endpoint_id == *receive_endpoint_id) {
                    const auto queue = receive_queue;
                    const auto selected_group = *receive_group;
                    receive_token = connection.MessageReceived(
                        [queue, receive_session, selected_group](
                            native::IMidiMessageReceivedEventSource const&,
                            native::MidiMessageReceivedEventArgs const& args) {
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
                                static_cast<void>(
                                    queue->offer(receive_session, std::move(words), args.Timestamp()));
                            } catch (...) {
                                try {
                                    queue->record_failure(receive_session, selected_group);
                                } catch (...) {
                                }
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
            return Result<void>::success();
        } catch (const winrt::hresult_error& error) {
            static_cast<void>(close_on_worker());
            return Result<void>::failure(
                wms_error(MidiErrorCode::open_failure, "WMS session open failed", &error));
        }
    }

    Result<void> close_on_worker() {
        // After this no handler of this or an earlier session adds an event, and none is
        // still adding one. What was accepted is delivered before close() returns, and
        // nothing is carried into a later session.
        receive_queue->close_session();
        while (auto event = receive_queue->pop()) process_received(std::move(*event));
        endpoint_tracker.clear_selection();
        // Disconnecting from an endpoint that has gone away may fail; that must not make
        // close() fail once the loss has been reported.
        const bool endpoint_gone = route_lost.exchange(false, std::memory_order_acq_rel);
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
            transmit_connection = nullptr;
            transmit_group.reset();
            session = nullptr;
            if (endpoint_gone) return Result<void>::success();
            return Result<void>::failure(
                wms_error(MidiErrorCode::close_failure, "WMS session close failed", &error));
        }
    }

    Result<void> send_on_worker(const NativeMidiMessage& message,
                                const MidiSendControl* control = nullptr) {
        if (route_lost.load(std::memory_order_acquire)) {
            return Result<void>::failure({MidiErrorCode::transport_disconnected,
                                          "the WMS endpoint is no longer available; close and "
                                          "reopen the route",
                                          "WMS", std::nullopt});
        }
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
    return {true, true, true, true, true, true};
}

MidiTransportDiagnostics WmsTransport::diagnostics() const noexcept {
    return {impl_->receive_queue->native_callbacks(), impl_->delivered_messages.load(),
            impl_->transmitted_messages.load(), impl_->receive_queue->dropped(),
            impl_->receive_queue->late_callbacks(),
            impl_->receive_queue->high_water_mark(),
            impl_->worker_mta_apartment_observed.load(std::memory_order_acquire),
            impl_->api_system_provided};
}

TransportState WmsTransport::state() const noexcept {
    // A route whose endpoint went away while open is reported as failed until close().
    const auto state = lifecycle_.state();
    if (state == TransportState::open && impl_->route_lost.load(std::memory_order_acquire)) {
        return TransportState::failed;
    }
    return state;
}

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
