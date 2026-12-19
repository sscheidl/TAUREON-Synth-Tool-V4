#include "TestSupport.hpp"

#include "transports/wms/WmsWatcherStop.hpp"

#include <chrono>
#include <vector>

using taureon::midi::wms::stop_and_wait_until_finished;
using taureon::midi::wms::WatcherPhase;
using namespace std::chrono_literals;

// The watcher may only be released once it has finished stopping. No WMS runtime needed.
namespace {

struct FakeWatcher {
    std::vector<WatcherPhase> phases; // returned in order, the last one repeats
    std::size_t reads{};
    int stops{};

    WatcherPhase phase() {
        const auto index = reads < phases.size() ? reads : phases.size() - 1;
        ++reads;
        return phases[index];
    }
};

bool run(FakeWatcher& fake, const std::chrono::milliseconds timeout = 200ms) {
    return stop_and_wait_until_finished([&] { return fake.phase(); }, [&] { ++fake.stops; },
                                        timeout, 1ms);
}

void a_running_watcher_is_stopped_and_waited_for() {
    FakeWatcher fake{{WatcherPhase::running, WatcherPhase::stopping, WatcherPhase::stopping,
                      WatcherPhase::finished}};
    TAUREON_REQUIRE(run(fake));
    TAUREON_REQUIRE(fake.stops == 1);
    TAUREON_REQUIRE(fake.reads == 4);
}

void a_watcher_that_never_started_is_not_stopped() {
    FakeWatcher fake{{WatcherPhase::idle}};
    TAUREON_REQUIRE(run(fake));
    TAUREON_REQUIRE(fake.stops == 0);
}

void a_finished_watcher_is_not_stopped_again() {
    FakeWatcher fake{{WatcherPhase::finished}};
    TAUREON_REQUIRE(run(fake));
    TAUREON_REQUIRE(fake.stops == 0);
}

void a_watcher_already_stopping_is_only_waited_for() {
    FakeWatcher fake{{WatcherPhase::stopping, WatcherPhase::finished}};
    TAUREON_REQUIRE(run(fake));
    TAUREON_REQUIRE(fake.stops == 0);
}

void a_watcher_that_does_not_finish_is_reported() {
    FakeWatcher fake{{WatcherPhase::running, WatcherPhase::stopping}};
    const auto started = std::chrono::steady_clock::now();
    TAUREON_REQUIRE(!run(fake, 30ms));
    TAUREON_REQUIRE(std::chrono::steady_clock::now() - started >= 30ms);
    TAUREON_REQUIRE(fake.stops == 1);
}

} // namespace

int main() {
    return taureon::test::run([] {
        a_running_watcher_is_stopped_and_waited_for();
        a_watcher_that_never_started_is_not_stopped();
        a_finished_watcher_is_not_stopped_again();
        a_watcher_already_stopping_is_only_waited_for();
        a_watcher_that_does_not_finish_is_reported();
    });
}
