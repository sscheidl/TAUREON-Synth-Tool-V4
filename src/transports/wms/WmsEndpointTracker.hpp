#pragma once

#include <taureon/core/midi/MidiTypes.hpp>

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// Turns Windows MIDI Services endpoint watcher events into the transport's endpoint
// changes. Free of WinRT, so the rules are built and tested on every platform; the
// transport feeds it plain route lists on its worker thread.
namespace taureon::midi::wms {

class WmsEndpointTracker {
public:
    using Routes = std::vector<MidiEndpointDescriptor>;

    // The routes of an open connection. A selection that goes away is reported once as
    // selected_route_unavailable and stays lost until the next select(); the transport
    // never reopens it, also if the endpoint comes back.
    void select(std::optional<MidiRouteIdentity> receive,
                std::optional<MidiRouteIdentity> transmit) {
        selected_.clear();
        if (receive) selected_.push_back({*receive, false});
        if (transmit) selected_.push_back({*transmit, false});
    }

    void clear_selection() { selected_.clear(); }

    [[nodiscard]] bool selection_lost() const {
        return std::any_of(selected_.begin(), selected_.end(),
                           [](const auto& route) { return route.lost; });
    }

    // The watcher first reports every endpoint that already exists. Those are recorded
    // without notifications; changes are reported from enumeration_completed() on.
    void enumeration_completed() { enumerated_ = true; }

    [[nodiscard]] std::vector<EndpointChange> added(const std::string& endpoint_id,
                                                    Routes routes) {
        return updated(endpoint_id, std::move(routes));
    }

    [[nodiscard]] std::vector<EndpointChange> updated(const std::string& endpoint_id,
                                                      Routes routes) {
        std::vector<EndpointChange> changes;
        auto& known = known_[endpoint_id];
        for (const auto& route : known) {
            if (!contains(routes, route.identity)) gone(route.identity, changes);
        }
        if (enumerated_) {
            for (const auto& route : routes) {
                const auto* before = find(known, route.identity);
                if (before == nullptr) {
                    changes.push_back({EndpointChangeKind::appeared, route.identity, route});
                } else if (!(*before == route)) {
                    changes.push_back({EndpointChangeKind::metadata_changed, route.identity, route});
                }
            }
        }
        known = std::move(routes);
        return changes;
    }

    [[nodiscard]] std::vector<EndpointChange> removed(const std::string& endpoint_id) {
        std::vector<EndpointChange> changes;
        const auto known = known_.find(endpoint_id);
        if (known != known_.end()) {
            for (const auto& route : known->second) gone(route.identity, changes);
            known_.erase(known);
        }
        // A selected route of this endpoint that the watcher never reported is lost too.
        for (auto& selected : selected_) {
            const auto* wms = std::get_if<WmsRouteIdentity>(&selected.identity.native);
            if (wms != nullptr && wms->endpoint_device_id == endpoint_id && !selected.lost) {
                selected.lost = true;
                changes.push_back(
                    {EndpointChangeKind::selected_route_unavailable, selected.identity, std::nullopt});
            }
        }
        return changes;
    }

private:
    struct Selected {
        MidiRouteIdentity identity;
        bool lost{};
    };

    static const MidiEndpointDescriptor* find(const Routes& routes,
                                              const MidiRouteIdentity& identity) {
        const auto found = std::find_if(routes.begin(), routes.end(), [&](const auto& route) {
            return route.identity == identity;
        });
        return found == routes.end() ? nullptr : &*found;
    }

    static bool contains(const Routes& routes, const MidiRouteIdentity& identity) {
        return find(routes, identity) != nullptr;
    }

    void gone(const MidiRouteIdentity& identity, std::vector<EndpointChange>& changes) {
        for (auto& selected : selected_) {
            if (!(selected.identity == identity)) continue;
            if (!selected.lost) {
                selected.lost = true;
                changes.push_back(
                    {EndpointChangeKind::selected_route_unavailable, identity, std::nullopt});
            }
            return;
        }
        if (enumerated_) changes.push_back({EndpointChangeKind::disappeared, identity, std::nullopt});
    }

    std::map<std::string, Routes> known_;
    std::vector<Selected> selected_;
    bool enumerated_{};
};

} // namespace taureon::midi::wms
