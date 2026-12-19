#pragma once

#include <chrono>
#include <thread>

namespace taureon::midi::wms {

// The state of a device watcher, reduced to what stopping it needs.
enum class WatcherPhase {
    idle,     // never started (DeviceWatcherStatus::Created)
    running,  // Started or EnumerationCompleted: Stop() must be called
    stopping, // Stop() was called, the watcher has not finished yet
    finished, // Stopped or Aborted: no callback is in flight any more
};

// Stops a watcher and waits until it has finished.
//
// MidiEndpointDeviceWatcher::Stop() only starts stopping. Until the status reaches
// Stopped or Aborted, the watcher inside Windows MIDI Services can still be running a
// callback, so its last reference must not be released before then. Returns true when
// the watcher finished within the timeout; false means the caller must keep it alive.
//
// phase() reads the status, stop() calls Stop(). Both may throw; the caller catches.
template <typename Phase, typename Stop>
bool stop_and_wait_until_finished(Phase&& phase, Stop&& stop,
                                  const std::chrono::milliseconds timeout,
                                  const std::chrono::milliseconds poll = std::chrono::milliseconds{5}) {
    auto current = phase();
    if (current == WatcherPhase::idle || current == WatcherPhase::finished) return true;
    if (current == WatcherPhase::running) stop();
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        current = phase();
        if (current == WatcherPhase::finished || current == WatcherPhase::idle) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(poll);
    }
}

} // namespace taureon::midi::wms
