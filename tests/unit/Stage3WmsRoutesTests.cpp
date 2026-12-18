#include "TestSupport.hpp"

#include "transports/wms/WmsRoutes.hpp"

#include <algorithm>
#include <string>
#include <vector>

using namespace taureon::midi;
using taureon::midi::wms::BlockInfo;
using taureon::midi::wms::routes_from_blocks;

// WMS routes come from function blocks when an endpoint declares them, otherwise from
// group terminal blocks, never from both. No WMS runtime needed.
namespace {

bool has(const std::vector<MidiEndpointDescriptor>& routes, const std::uint8_t group,
         const MidiDirection direction) {
    return std::any_of(routes.begin(), routes.end(), [&](const auto& route) {
        const auto& wms = std::get<WmsRouteIdentity>(route.identity.native);
        return wms.group == group && route.identity.direction == direction;
    });
}

void terminal_blocks_are_used_without_function_blocks() {
    const auto routes = routes_from_blocks(
        "ep", "USB Synth", {},
        {{0, 1, BlockInfo::Direction::bidirectional, true, "Port 1"},
         {1, 1, BlockInfo::Direction::input, true, "Port 2"}});
    TAUREON_REQUIRE(routes.size() == 3);
    TAUREON_REQUIRE(has(routes, 0, MidiDirection::input) && has(routes, 0, MidiDirection::output));
    // The device's input is our output.
    TAUREON_REQUIRE(has(routes, 1, MidiDirection::output) && !has(routes, 1, MidiDirection::input));
    TAUREON_REQUIRE(std::all_of(routes.begin(), routes.end(), [](const auto& route) {
        return route.display_name == "USB Synth" && !route.function_block_name;
    }));
}

void function_blocks_take_precedence_and_are_never_merged() {
    const auto routes = routes_from_blocks(
        "ep", "MIDI 2.0 Synth",
        {{2, 2, BlockInfo::Direction::bidirectional, true, "Main"},
         {5, 1, BlockInfo::Direction::output, true, "Clock"}},
        {{0, 16, BlockInfo::Direction::bidirectional, true, "All groups"}});
    TAUREON_REQUIRE(routes.size() == 5);
    TAUREON_REQUIRE(has(routes, 2, MidiDirection::input) && has(routes, 3, MidiDirection::output));
    TAUREON_REQUIRE(has(routes, 5, MidiDirection::input) && !has(routes, 5, MidiDirection::output));
    TAUREON_REQUIRE(!has(routes, 0, MidiDirection::input));
    const auto main = std::find_if(routes.begin(), routes.end(), [](const auto& route) {
        return std::get<WmsRouteIdentity>(route.identity.native).group == 2;
    });
    TAUREON_REQUIRE(main->function_block_name == std::string("Main"));
}

void inactive_function_blocks_offer_no_route_and_overlaps_give_one() {
    const auto routes = routes_from_blocks(
        "ep", "Synth",
        {{0, 2, BlockInfo::Direction::bidirectional, true, "First"},
         {1, 2, BlockInfo::Direction::bidirectional, true, "Second"},
         {7, 1, BlockInfo::Direction::bidirectional, false, "Off"}},
        {});
    TAUREON_REQUIRE(routes.size() == 6); // groups 0, 1, 2, both directions
    TAUREON_REQUIRE(!has(routes, 7, MidiDirection::input));
    const auto group1 = std::count_if(routes.begin(), routes.end(), [](const auto& route) {
        return std::get<WmsRouteIdentity>(route.identity.native).group == 1 &&
               route.identity.direction == MidiDirection::input;
    });
    TAUREON_REQUIRE(group1 == 1);
}

// Only inactive function blocks: still no fallback to the terminal blocks.
void declared_but_inactive_function_blocks_still_win() {
    const auto routes = routes_from_blocks(
        "ep", "Synth", {{0, 1, BlockInfo::Direction::bidirectional, false, "Off"}},
        {{0, 1, BlockInfo::Direction::bidirectional, true, "Port"}});
    TAUREON_REQUIRE(routes.empty());
}

void groups_beyond_fifteen_are_ignored() {
    const auto routes = routes_from_blocks(
        "ep", "Synth", {}, {{14, 4, BlockInfo::Direction::output, true, "Edge"}});
    TAUREON_REQUIRE(routes.size() == 2);
    TAUREON_REQUIRE(has(routes, 14, MidiDirection::input) && has(routes, 15, MidiDirection::input));
}

} // namespace

int main() {
    return taureon::test::run([] {
        terminal_blocks_are_used_without_function_blocks();
        function_blocks_take_precedence_and_are_never_merged();
        inactive_function_blocks_offer_no_route_and_overlaps_give_one();
        declared_but_inactive_function_blocks_still_win();
        groups_beyond_fifteen_are_ignored();
    });
}
