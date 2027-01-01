#include "explorer_store.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>

#include "jsonutil.h"
#include "proc.h"
#include "store.h"

namespace fs = std::filesystem;
using nlohmann::json;

namespace rl {

namespace {

json tabs_to_json(const std::vector<SavedTab> &tabs)
{
    json arr = json::array();
    for (const auto &t : tabs)
        arr.push_back({ { "remote", t.remote }, { "path", t.path } });
    return arr;
}

std::vector<SavedTab> tabs_from_json(const json &j)
{
    std::vector<SavedTab> out;
    if (j.is_array())
        for (const auto &e : j)
            if (e.is_object() && e.contains("remote") && e["remote"].is_string() &&
                e.contains("path") && e["path"].is_string())
                out.push_back({ e["remote"].get<std::string>(), e["path"].get<std::string>() });
    if (out.size() > 8)
        out.resize(8);
    return out;
}

} // namespace

json explorer_state_to_json(const ExplorerSavedState &s)
{
    json favs = json::array();
    for (const auto &f : s.favorites)
        favs.push_back({ { "label", f.label }, { "remote", f.remote }, { "path", f.path } });
    return { { "version", 1 },
             { "left_tabs", tabs_to_json(s.left_tabs) },
             { "right_tabs", tabs_to_json(s.right_tabs) },
             { "left_active", s.left_active },
             { "right_active", s.right_active },
             { "favorites", favs } };
}

bool explorer_state_from_json(const json &j, ExplorerSavedState &out)
{
    if (!j.is_object())
        return false;
    ExplorerSavedState tmp;
    tmp.left_tabs = tabs_from_json(j.contains("left_tabs") ? j["left_tabs"] : json::array());
    tmp.right_tabs = tabs_from_json(j.contains("right_tabs") ? j["right_tabs"] : json::array());
    if (tmp.left_tabs.empty())
        tmp.left_tabs.push_back({});
    if (tmp.right_tabs.empty())
        tmp.right_tabs.push_back({ "", "" });
    tmp.left_active = std::clamp(jv(j, "left_active", 0), 0, static_cast<int>(tmp.left_tabs.size()) - 1);
    tmp.right_active = std::clamp(jv(j, "right_active", 0), 0, static_cast<int>(tmp.right_tabs.size()) - 1);
    if (j.contains("favorites") && j["favorites"].is_array()) {
        for (const auto &f : j["favorites"]) {
            if (!f.is_object() || !f.contains("label") || !f["label"].is_string())
                continue;
            FavoriteItem item { f["label"].get<std::string>(), jv(f, "remote", std::string()),
                                jv(f, "path", std::string()) };
            if (item.label.empty())
                continue;
            tmp.favorites.push_back(std::move(item));
            if (tmp.favorites.size() >= 50)
                break;
        }
    }
    out = std::move(tmp);
    return true;
}

bool load_explorer_state(ExplorerSavedState &out)
{
    const fs::path p = fs::path(utf8_to_wide(Store::data_dir())) / L"explorer.json";
    std::ifstream f(p, std::ios::binary);
    if (!f)
        return false;
    std::string text { std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>() };
    auto j = json::parse(text, nullptr, false);
    if (j.is_discarded())
        return false;
    return explorer_state_from_json(j, out);
}

bool save_explorer_state(const ExplorerSavedState &s)
{
    static std::atomic<unsigned long long> seq { 1 };
    const fs::path p = fs::path(utf8_to_wide(Store::data_dir())) / L"explorer.json";
    fs::path tmp = p;
    tmp += L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
           std::to_wstring(seq.fetch_add(1)) + L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << explorer_state_to_json(s).dump(2, ' ', false, json::error_handler_t::replace);
        f.flush();
        if (!f) {
            std::error_code ec;
            fs::remove(tmp, ec);
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code ec;
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

} // namespace rl
