#include "TestSupport.hpp"

#include "transports/wms/WmsEndpointTracker.hpp"

#include <algorithm>
#include <string>
#include <vector>

using namespace taureon::midi;
using taureon::midi::wms::WmsEndpointTracker;

// Issue #35: WMS endpoint watcher events become endpoint changes. No WMS runtime needed.
namespace {

MidiRouteIdentity route(const std::string& endpoint, const std::uint8_t group,
                        const MidiDirection direction) {
    return {MidiBackend::windows_midi_services, direction, WmsRouteIdentity{endpoint, group}};
}

MidiEndpointDescriptor descriptor(const std::string& endpoint, const std::uint8_t group,
                                  const MidiDirection direction, const std::string& name) {
    return {route(endpoint, group, direction), name, MidiProtocol::ump,
            {direction == MidiDirection::input, direction == MidiDirection::output, true, true},
            std::nullopt, std::nullopt};
}

WmsEndpointTracker::Routes synth(const std::string& name = "Synth") {
    return {descriptor("ep-synth", 0, MidiDirection::input, name),
            descriptor("ep-synth", 0, MidiDirection::output, name)};
}

std::size_t count(const std::vector<EndpointChange>& changes, const EndpointChangeKind kind) {
    return static_cast<std::size_t>(std::count_if(
        changes.begin(), changes.end(), [&](const auto& change) { return change.kind == kind; }));
}

// Endpoints that exist when the watcher starts are recorded without notifications.
void the_initial_enumeration_is_silent() {
    WmsEndpointTracker tracker;
    TAUREON_REQUIRE(tracker.added("ep-synth", synth()).empty());
    TAUREON_REQUIRE(tracker.added("ep-loop", {descriptor("ep-loop", 0, MidiDirection::input,
                                                         "Loop")}).empty());
    tracker.enumeration_completed();
    const auto changes = tracker.added("ep-new", {descriptor("ep-new", 2, MidiDirection::output,
                                                             "New")});
    TAUREON_REQUIRE(changes.size() == 1);
    TAUREON_REQUIRE(changes.front().kind == EndpointChangeKind::appeared);
    TAUREON_REQUIRE(changes.front().descriptor &&
                    changes.front().descriptor->display_name == "New");
}

// The open endpoint goes away: one selected_route_unavailable per selected route, a
// plain disappeared for its other routes, and nothing more on a second removal.
void removing_the_open_endpoint_reports_the_selection_once() {
    WmsEndpointTracker tracker;
    static_cast<void>(tracker.added("ep-synth", synth()));
    tracker.enumeration_completed();
    tracker.select(std::nullopt, route("ep-synth", 0, MidiDirection::output));
    TAUREON_REQUIRE(!tracker.selection_lost());

    const auto changes = tracker.removed("ep-synth");
    TAUREON_REQUIRE(count(changes, EndpointChangeKind::selected_route_unavailable) == 1);
    TAUREON_REQUIRE(count(changes, EndpointChangeKind::disappeared) == 1);
    const auto lost = std::find_if(changes.begin(), changes.end(), [](const auto& change) {
        return change.kind == EndpointChangeKind::selected_route_unavailable;
    });
    TAUREON_REQUIRE(lost->identity == route("ep-synth", 0, MidiDirection::output));
    TAUREON_REQUIRE(tracker.selection_lost());
    TAUREON_REQUIRE(tracker.removed("ep-synth").empty());
}

// When it comes back it is reported as appeared, but the selection stays lost: the
// transport does not reopen anything by itself.
void a_returning_endpoint_does_not_restore_the_selection() {
    WmsEndpointTracker tracker;
    static_cast<void>(tracker.added("ep-synth", synth()));
    tracker.enumeration_completed();
    tracker.select(route("ep-synth", 0, MidiDirection::input), std::nullopt);
    static_cast<void>(tracker.removed("ep-synth"));
    const auto back = tracker.added("ep-synth", synth());
    TAUREON_REQUIRE(count(back, EndpointChangeKind::appeared) == 2);
    TAUREON_REQUIRE(count(back, EndpointChangeKind::selected_route_unavailable) == 0);
    TAUREON_REQUIRE(tracker.selection_lost());

    // Only a new selection (a deliberate open) clears it.
    tracker.select(route("ep-synth", 0, MidiDirection::input), std::nullopt);
    TAUREON_REQUIRE(!tracker.selection_lost());
}

// An update that drops the selected group's route loses the selection; other routes
// appear, disappear or change their metadata.
void an_update_is_compared_route_by_route() {
    WmsEndpointTracker tracker;
    static_cast<void>(tracker.added("ep-synth", synth()));
    tracker.enumeration_completed();
    tracker.select(route("ep-synth", 0, MidiDirection::input), std::nullopt);

    auto renamed = synth("Synth (renamed)");
    renamed.push_back(descriptor("ep-synth", 1, MidiDirection::output, "Synth (renamed)"));
    const auto first = tracker.updated("ep-synth", renamed);
    TAUREON_REQUIRE(count(first, EndpointChangeKind::metadata_changed) == 2);
    TAUREON_REQUIRE(count(first, EndpointChangeKind::appeared) == 1);
    TAUREON_REQUIRE(!tracker.selection_lost());

    const auto second = tracker.updated(
        "ep-synth", {descriptor("ep-synth", 1, MidiDirection::output, "Synth (renamed)")});
    TAUREON_REQUIRE(count(second, EndpointChangeKind::selected_route_unavailable) == 1);
    TAUREON_REQUIRE(count(second, EndpointChangeKind::disappeared) == 1);
    TAUREON_REQUIRE(tracker.selection_lost());
}

// A selected route of an endpoint the watcher never reported is lost when that
// endpoint is removed, and an unrelated removal changes nothing.
void the_selection_is_matched_by_endpoint_id_and_group() {
    WmsEndpointTracker tracker;
    tracker.enumeration_completed();
    tracker.select(route("ep-unseen", 3, MidiDirection::input),
                   route("ep-unseen", 3, MidiDirection::output));
    TAUREON_REQUIRE(tracker.removed("ep-other").empty());
    TAUREON_REQUIRE(!tracker.selection_lost());
    const auto changes = tracker.removed("ep-unseen");
    TAUREON_REQUIRE(count(changes, EndpointChangeKind::selected_route_unavailable) == 2);
    TAUREON_REQUIRE(tracker.selection_lost());
    tracker.clear_selection();
    TAUREON_REQUIRE(!tracker.selection_lost());
}

} // namespace

int main() {
    return taureon::test::run([] {
        the_initial_enumeration_is_silent();
        removing_the_open_endpoint_reports_the_selection_once();
        a_returning_endpoint_does_not_restore_the_selection();
        an_update_is_compared_route_by_route();
        the_selection_is_matched_by_endpoint_id_and_group();
    });
}
