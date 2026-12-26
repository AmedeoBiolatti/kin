#include <kin/pathfinding/pathfinding.hpp>

#include <algorithm>
#include <cassert>
#include <random>
#include <vector>

namespace {

kin::TileMap make_map(kin::i32 cols, kin::i32 rows) {
    kin::TileMap map;
    map.resize(cols, rows, 0);
    map.tileset.resize(2);
    map.tileset.tiles[1] = {
        .id = "wall",
        .solid = true,
    };
    return map;
}

void test_straight_path() {
    kin::TileMap map = make_map(5, 1);
    const auto path = kin::find_path(map, {0, 0}, {4, 0});
    assert(path.size() == 5);
    assert((path.front() == kin::Vec2i{0, 0}));
    assert((path.back() == kin::Vec2i{4, 0}));
}

void test_blocked_and_out_of_bounds() {
    kin::TileMap map = make_map(3, 1);
    map.set(1, 0, 1);
    assert(kin::find_path(map, {0, 0}, {2, 0}).empty());
    assert(kin::find_path(map, {-1, 0}, {2, 0}).empty());
    assert(kin::find_path(map, {0, 0}, {99, 0}).empty());
    map.set(0, 0, 1);
    assert(kin::find_path(map, {0, 0}, {2, 0}).empty());
}

void test_start_equals_goal() {
    kin::TileMap map = make_map(3, 3);
    const auto path = kin::find_path(map, {1, 1}, {1, 1});
    assert(path.size() == 1);
    assert((path[0] == kin::Vec2i{1, 1}));
}

void test_four_way_path_around_obstacle() {
    kin::TileMap map = make_map(3, 3);
    map.set(1, 0, 1);
    const auto path = kin::find_path(map, {0, 0}, {2, 0}, {.allow_diagonal = false});
    assert(!path.empty());
    assert((path.front() == kin::Vec2i{0, 0}));
    assert((path.back() == kin::Vec2i{2, 0}));
    for (kin::Vec2i tile : path) {
        assert((tile != kin::Vec2i{1, 0}));
    }
}

void test_diagonal_path_is_shorter_when_allowed() {
    kin::TileMap map = make_map(4, 4);
    const auto diagonal = kin::find_path(map, {0, 0}, {3, 3});
    const auto cardinal = kin::find_path(map, {0, 0}, {3, 3}, {.allow_diagonal = false});
    assert(diagonal.size() == 4);
    assert(cardinal.size() == 7);
}

void test_corner_clipping_can_be_prevented() {
    kin::TileMap map = make_map(3, 3);
    map.set(1, 0, 1);
    map.set(0, 1, 1);

    const auto clipped = kin::find_path(map, {0, 0}, {1, 1}, {.prevent_corner_clipping = false});
    assert(clipped.size() == 2);

    const auto blocked = kin::find_path(map, {0, 0}, {1, 1});
    assert(blocked.empty());
}

void test_grid_nav_callback() {
    bool blocked_tiles[9] = {};
    blocked_tiles[1] = true;
    kin::GridNav nav{
        .cols = 3,
        .rows = 3,
        .blocked = [&blocked_tiles](kin::i32 col, kin::i32 row) {
            return blocked_tiles[row * 3 + col];
        },
    };

    const auto path = kin::find_path(nav, {0, 0}, {2, 0}, {.allow_diagonal = false});
    assert(!path.empty());
    assert((path.front() == kin::Vec2i{0, 0}));
    assert((path.back() == kin::Vec2i{2, 0}));
}

void test_tile_costs_affect_path_choice() {
    kin::TileMap map;
    map.resize(3, 2);
    map.tileset.resize(2);
    map.tileset.tiles[1] = {
        .id = "mud",
        .solid = false,
        .cost = 100,
    };
    map.set(1, 0, 1);

    const auto path = kin::find_path(map, {0, 0}, {2, 0}, {.allow_diagonal = false});
    assert(path.size() == 5);
    assert((path[0] == kin::Vec2i{0, 0}));
    assert((path[1] == kin::Vec2i{0, 1}));
    assert((path[2] == kin::Vec2i{1, 1}));
    assert((path[3] == kin::Vec2i{2, 1}));
    assert((path[4] == kin::Vec2i{2, 0}));
}

kin::i32 path_cost(const kin::GridNav& nav, const std::vector<kin::Vec2i>& path) {
    kin::i32 total = 0;
    for (std::size_t i = 1; i < path.size(); ++i) {
        const bool diagonal = path[i].x != path[i - 1].x && path[i].y != path[i - 1].y;
        total += std::max(1, (diagonal ? 14 : 10) * nav.movement_cost(path[i]) / 10);
    }
    return total;
}

// Tiles cheaper than the default step (issue #192): a cheap row beside a dear one,
// then random costs against a search without a heuristic.
void test_cheap_tiles_need_a_lower_min_step_cost() {
    const kin::GridNav rows{.cols = 5, .rows = 2, .cost = [](kin::i32, kin::i32 row) { return row == 1 ? 1 : 10; }};
    const auto cheapest = kin::find_path(rows, {0, 0}, {4, 0}, {.allow_diagonal = false, .min_step_cost = 1});
    assert(path_cost(rows, cheapest) == 15);
    assert(cheapest.size() == 7);

    std::mt19937 random{192};
    for (int round = 0; round < 200; ++round) {
        constexpr kin::i32 size = 12;
        const kin::i32 lowest = 1 + round % 10;
        std::vector<kin::i32> costs(size * size);
        std::vector<bool> walls(size * size);
        for (std::size_t i = 0; i < costs.size(); ++i) {
            costs[i] = lowest + static_cast<kin::i32>(random() % 20);
            walls[i] = i != 0 && i + 1 != costs.size() && random() % 5 == 0;
        }
        const kin::GridNav nav{
            .cols = size,
            .rows = size,
            .blocked = [&](kin::i32 col, kin::i32 row) { return walls[static_cast<std::size_t>(row * size + col)]; },
            .cost = [&](kin::i32 col, kin::i32 row) { return costs[static_cast<std::size_t>(row * size + col)]; },
        };
        const bool diagonal = round % 4 < 2;
        const kin::Vec2i goal{size - 1, size - 1};
        const auto exact = kin::find_path(nav, {0, 0}, goal, {.allow_diagonal = diagonal, .min_step_cost = 0});
        const auto guided = kin::find_path(nav, {0, 0}, goal, {.allow_diagonal = diagonal, .min_step_cost = lowest});
        assert(exact.empty() == guided.empty());
        assert(path_cost(nav, exact) == path_cost(nav, guided));
    }
}

void test_world_helpers() {
    kin::TileMap map = make_map(4, 4);
    map.tile_w = 16;
    map.tile_h = 8;
    assert((kin::world_to_tile(map, {24.0f, 9.0f}) == kin::Vec2i{1, 1}));
    assert((kin::tile_center(map, {2, 1}) == kin::Vec2f{40.0f, 12.0f}));
}

} // namespace

int main() {
    test_straight_path();
    test_blocked_and_out_of_bounds();
    test_start_equals_goal();
    test_four_way_path_around_obstacle();
    test_diagonal_path_is_shorter_when_allowed();
    test_corner_clipping_can_be_prevented();
    test_grid_nav_callback();
    test_tile_costs_affect_path_choice();
    test_cheap_tiles_need_a_lower_min_step_cost();
    test_world_helpers();
    return 0;
}
