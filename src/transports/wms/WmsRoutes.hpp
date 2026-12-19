#pragma once

#include <taureon/core/midi/MidiTypes.hpp>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// The routes of one Windows MIDI Services endpoint, from its blocks. Free of WinRT, so
// the precedence rules are built and tested on every platform; the transport copies the
// block properties into BlockInfo.
namespace taureon::midi::wms {

struct BlockInfo {
    // From the device's perspective, as WMS reports it: the device's input is our output.
    enum class Direction { undefined, input, output, bidirectional };

    std::uint8_t first_group{};
    std::uint8_t group_count{};
    Direction direction{Direction::bidirectional};
    bool active{true};
    std::optional<std::string> name;
};

// Function blocks, when the endpoint declares any, take precedence over group terminal
// blocks; the two are never merged (Microsoft's guidance for MIDI libraries). Inactive
// function blocks offer no route. A group a direction is offered by several blocks gives
// one route; it keeps the name of the first block.
[[nodiscard]] inline std::vector<MidiEndpointDescriptor> routes_from_blocks(
    const std::string& endpoint_id, const std::string& endpoint_name,
    const std::vector<BlockInfo>& function_blocks,
    const std::vector<BlockInfo>& group_terminal_blocks) {
    const bool use_function_blocks = !function_blocks.empty();
    const auto& blocks = use_function_blocks ? function_blocks : group_terminal_blocks;
    std::vector<MidiEndpointDescriptor> routes;
    const auto add = [&](const std::uint8_t group, const MidiDirection direction,
                         const std::optional<std::string>& block_name) {
        const MidiRouteIdentity identity{MidiBackend::windows_midi_services, direction,
                                         WmsRouteIdentity{endpoint_id, group}};
        if (std::any_of(routes.begin(), routes.end(),
                        [&](const auto& route) { return route.identity == identity; })) {
            return;
        }
        routes.push_back({identity, endpoint_name, MidiProtocol::ump,
                          {direction == MidiDirection::input,
                           direction == MidiDirection::output, true, true},
                          std::nullopt,
                          use_function_blocks ? block_name : std::nullopt});
    };
    for (const auto& block : blocks) {
        if (use_function_blocks && !block.active) continue;
        for (std::uint8_t offset = 0; offset < block.group_count; ++offset) {
            const unsigned group = block.first_group + offset;
            if (group > 15) break;
            const auto g = static_cast<std::uint8_t>(group);
            switch (block.direction) {
            case BlockInfo::Direction::input: add(g, MidiDirection::output, block.name); break;
            case BlockInfo::Direction::output: add(g, MidiDirection::input, block.name); break;
            case BlockInfo::Direction::undefined:
            case BlockInfo::Direction::bidirectional:
                add(g, MidiDirection::input, block.name);
                add(g, MidiDirection::output, block.name);
                break;
            }
        }
    }
    return routes;
}

} // namespace taureon::midi::wms
