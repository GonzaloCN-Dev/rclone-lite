#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace rl {

struct FavoriteItem {
    std::string label, remote, path;
};

struct SavedTab {
    std::string remote, path;
};

struct ExplorerSavedState {
    std::vector<SavedTab> left_tabs, right_tabs;
    int left_active = 0, right_active = 0;
    std::vector<FavoriteItem> favorites;
};

nlohmann::json explorer_state_to_json(const ExplorerSavedState &s);
bool explorer_state_from_json(const nlohmann::json &j, ExplorerSavedState &out);
bool load_explorer_state(ExplorerSavedState &out);
bool save_explorer_state(const ExplorerSavedState &s);

} // namespace rl
