#include <taureon/core/transfer/TransferEngine.hpp>

#include <string>
#include <system_error>
#include <variant>

namespace taureon::transfer {
namespace {

std::uint64_t message_size(const midi::NativeMidiMessage& message) {
    if (const auto* midi1 = std::get_if<midi::Midi1NativeMessage>(&message.data)) {
        return midi1->bytes.size();
    }
    return std::get<midi::UmpNativeMessage>(message.data).words.size() * sizeof(std::uint32_t);
}

midi::MidiError cancelled_error() {
    return {midi::MidiErrorCode::transfer_cancelled, "transfer cancelled", {}, std::nullopt};
}

midi::MidiError timeout_error() {
    return {midi::MidiErrorCode::timeout, "transfer timed out", {}, std::nullopt};
}

midi::MidiError disconnected_error() {
    return {midi::MidiErrorCode::transport_disconnected,
            "transport is no longer open", {}, std::nullopt};
}

bool terminal(const TransferState state) noexcept {
    return state == TransferState::completed || state == TransferState::cancelled ||
           state == TransferState::failed;
}

} // namespace

TransferEngine::TransferEngine(midi::IMidiTransport& transport) : transport_(transport) {}

TransferEngine::~TransferEngine() {
    request_cancel();
    if (worker_.joinable()) worker_.join();
    if (watchdog_.joinable()) watchdog_.join();
}

midi::Result<void> TransferEngine::start(std::vector<midi::NativeMidiMessage> messages,
                                         const TransferOptions options,
                                         TransferProgressHandler handler) {
    std::unique_lock lock(mutex_);
    if (worker_.joinable() || progress_.state != TransferState::idle) {
        return midi::Result<void>::failure(
            {midi::MidiErrorCode::invalid_state, "transfer engine is not idle", {}, std::nullopt});
    }
    progress_ = {};
    progress_.state = TransferState::preparing;
    progress_.messages_total = messages.size();
    for (const auto& message : messages) progress_.bytes_total += message_size(message);
    result_ = {TransferState::preparing, progress_, std::nullopt};

    // The deadline also has to end a message that is being sent, while the worker waits
    // inside the transport; the watchdog requests the transport stop at that moment.
    try {
        if (options.timeout) {
            const auto deadline = std::chrono::steady_clock::now() + *options.timeout;
            watchdog_ = std::thread([this, deadline] { watchdog_main(deadline); });
        }
        worker_ = std::thread([this, messages = std::move(messages), options,
                               handler = std::move(handler)]() mutable {
            worker_main(std::move(messages), options, std::move(handler));
        });
    } catch (const std::system_error& error) {
        // No worker: end the attempt here, so a watchdog that did start sees a terminal
        // state and returns instead of waiting for the whole timeout.
        const midi::MidiError failure{midi::MidiErrorCode::resource_limit_exceeded,
                                      std::string("transfer thread could not be started: ") +
                                          error.what(),
                                      {}, std::nullopt};
        progress_.state = TransferState::failed;
        result_ = {TransferState::failed, progress_, failure};
        lock.unlock();
        changed_.notify_all();
        if (watchdog_.joinable()) watchdog_.join();
        return midi::Result<void>::failure(failure);
    }
    return midi::Result<void>::success();
}

void TransferEngine::request_cancel() noexcept {
    cancel_requested_.store(true, std::memory_order_release);
    stop_source_.request_stop();
    {
        std::scoped_lock lock(mutex_);
        if (progress_.state == TransferState::running ||
            progress_.state == TransferState::preparing) {
            progress_.state = TransferState::cancelling;
        } else if (progress_.state == TransferState::idle) {
            progress_.state = TransferState::cancelled;
            result_ = {TransferState::cancelled, progress_, cancelled_error()};
        }
    }
    changed_.notify_all();
}

TransferResult TransferEngine::wait() {
    if (worker_.joinable()) worker_.join();
    if (watchdog_.joinable()) watchdog_.join();
    std::scoped_lock lock(mutex_);
    return result_;
}

TransferState TransferEngine::state() const noexcept {
    std::scoped_lock lock(mutex_);
    return progress_.state;
}

TransferProgress TransferEngine::progress() const noexcept {
    std::scoped_lock lock(mutex_);
    return progress_;
}

void TransferEngine::watchdog_main(const std::chrono::steady_clock::time_point deadline) {
    {
        std::unique_lock lock(mutex_);
        // A cancellation ends the transfer without the watchdog; it also covers the
        // destructor of an engine whose transfer never reached a terminal state.
        if (changed_.wait_until(lock, deadline, [this] {
                return terminal(progress_.state) ||
                       cancel_requested_.load(std::memory_order_acquire);
            })) {
            return;
        }
        timed_out_.store(true, std::memory_order_release);
    }
    stop_source_.request_stop();
    changed_.notify_all();
}

void TransferEngine::publish(TransferProgressHandler& handler) {
    TransferProgress snapshot;
    {
        std::scoped_lock lock(mutex_);
        snapshot = progress_;
    }
    if (handler) handler(snapshot);
}

void TransferEngine::finish(const TransferState state, std::optional<midi::MidiError> error,
                            TransferProgressHandler& handler) {
    {
        std::scoped_lock lock(mutex_);
        progress_.state = state;
        result_ = {state, progress_, std::move(error)};
    }
    publish(handler);
    changed_.notify_all();
}

void TransferEngine::worker_main(std::vector<midi::NativeMidiMessage> messages,
                                 const TransferOptions options,
                                 TransferProgressHandler handler) {
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = options.timeout ?
        std::optional(started + *options.timeout) : std::nullopt;
    const auto timed_out = [&] {
        return timed_out_.load(std::memory_order_acquire) ||
               (deadline && std::chrono::steady_clock::now() >= *deadline);
    };
    // A cancellation takes precedence over an expired deadline only if it came first;
    // the watchdog never sets cancel_requested_.
    const auto stopped = [&]() -> std::optional<std::pair<TransferState, midi::MidiError>> {
        if (cancel_requested_.load(std::memory_order_acquire)) {
            return std::pair{TransferState::cancelled, cancelled_error()};
        }
        if (timed_out()) return std::pair{TransferState::failed, timeout_error()};
        return std::nullopt;
    };
    {
        std::scoped_lock lock(mutex_);
        progress_.state = TransferState::running;
    }
    publish(handler);

    midi::MidiSendControl control;
    control.stop = stop_source_.get_token();
    control.chunk_bytes = options.chunk_bytes;
    control.chunk_delay = options.chunk_delay;
    control.on_progress = [this, &handler](const std::uint64_t sent) {
        {
            std::scoped_lock lock(mutex_);
            progress_.current_message_bytes_sent = sent;
        }
        publish(handler);
    };

    for (std::size_t index = 0; index < messages.size(); ++index) {
        if (const auto stop = stopped()) {
            finish(stop->first, stop->second, handler);
            return;
        }
        if (transport_.state() != midi::TransportState::open) {
            finish(TransferState::failed, disconnected_error(), handler);
            return;
        }
        const auto sent = transport_.send_controlled(messages[index], control);
        if (!sent) {
            // A send the engine stopped reports why the engine stopped it.
            const auto stop = stopped();
            if (stop && sent.error().code == midi::MidiErrorCode::transfer_cancelled) {
                auto error = stop->second;
                error.message += ": " + sent.error().message;
                finish(stop->first, std::move(error), handler);
            } else {
                finish(TransferState::failed, sent.error(), handler);
            }
            return;
        }
        {
            std::scoped_lock lock(mutex_);
            ++progress_.messages_accepted;
            progress_.bytes_accepted += message_size(messages[index]);
            progress_.current_message_bytes_sent = 0;
        }
        publish(handler);

        if (index + 1 == messages.size() || options.inter_message_delay.count() <= 0) continue;
        std::unique_lock lock(mutex_);
        ++progress_.pacing_intervals_applied;
        const auto pacing_deadline = std::chrono::steady_clock::now() +
                                     options.inter_message_delay;
        const auto wake = deadline ? (std::min)(pacing_deadline, *deadline) : pacing_deadline;
        changed_.wait_until(lock, wake, [this] {
            return cancel_requested_.load(std::memory_order_acquire) ||
                   timed_out_.load(std::memory_order_acquire);
        });
        lock.unlock();
        if (const auto stop = stopped()) {
            finish(stop->first, stop->second, handler);
            return;
        }
    }
    finish(TransferState::completed, std::nullopt, handler);
}

} // namespace taureon::transfer
