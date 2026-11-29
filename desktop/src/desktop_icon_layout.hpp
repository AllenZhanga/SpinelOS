#pragma once

#include <algorithm>
#include <cmath>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace spinel::desktop {

inline constexpr int cell_width = 104;
inline constexpr int cell_height = 112;

struct Cell {
    int column = 0;
    int row = 0;
    bool operator==(const Cell &) const = default;
};

inline Cell snap_cell(double x, double y, int columns, int rows) {
    return {static_cast<int>(std::clamp(std::floor(x / cell_width), 0.0, double(std::max(1, columns) - 1))),
            static_cast<int>(std::clamp(std::floor(y / cell_height), 0.0, double(std::max(1, rows) - 1)))};
}

// Reserve saved positions first so newly installed applications fill empty cells.
inline std::vector<Cell> arrange_cells(const std::vector<std::optional<Cell>> &saved, int columns, int rows) {
    columns = std::max(1, columns);
    rows = std::max({1, rows, static_cast<int>((saved.size() + columns - 1) / columns)});
    std::vector<std::optional<Cell>> placed(saved.size());
    std::set<std::pair<int, int>> occupied;
    for (std::size_t i = 0; i < saved.size(); ++i) {
        if (!saved[i]) continue;
        Cell cell{std::clamp(saved[i]->column, 0, columns - 1), std::clamp(saved[i]->row, 0, rows - 1)};
        if (occupied.emplace(cell.column, cell.row).second) placed[i] = cell;
    }
    std::vector<Cell> result;
    std::size_t next = 0;
    for (const auto &cell : placed) {
        if (cell) {
            result.push_back(*cell);
            continue;
        }
        while (occupied.contains({static_cast<int>(next / rows), static_cast<int>(next % rows)})) ++next;
        Cell free{static_cast<int>(next / rows), static_cast<int>(next % rows)};
        occupied.emplace(free.column, free.row);
        result.push_back(free);
        ++next;
    }
    return result;
}

}  // namespace spinel::desktop
