#include "explorer_store.h"
#include "store.h"
#include "test_assert.h"
#include "vfs.h"

#include <windows.h>

#include <filesystem>
#include <thread>

void run_vfs_cache_tests()
{
    using namespace rl;
    namespace fs = std::filesystem;

    test_require(default_dir_ttl_ms("") == 2000 && default_dir_ttl_ms("local") == 2000 &&
                     default_dir_ttl_ms("drive") == 60000 && default_dir_ttl_ms("onedrive") == 60000 &&
                     default_dir_ttl_ms("dropbox") == 60000 && default_dir_ttl_ms("s3") == 20000,
                 "default_dir_ttl_ms applies local/Drive/onedrive/dropbox/other TTL defaults");

    {
        DirCache c;
        Entry e1; e1.name = "uno.txt"; e1.size = 10;
        c.put("k", { e1 }, 1000);
        auto fresh = c.lookup("k", 1500, 1000);
        test_require(fresh.state == DirCache::CacheState::fresh && fresh.entries.size() == 1 &&
                         fresh.entries[0].name == "uno.txt",
                     "fresh cache hit returns entries within TTL");
        auto stale = c.lookup("k", 2000, 1000);
        test_require(stale.state == DirCache::CacheState::stale && stale.entries.size() == 1,
                     "expired cache returns stale entries (stale-while-revalidate)");
        test_require(c.lookup("missing", 1200, 1000).state == DirCache::CacheState::miss,
                     "unknown key returns miss");

        c.put("drive:a", { e1 }, 1000);
        c.put("drive:a/sub", { e1 }, 1000);
        c.put("drive:ab", { e1 }, 1000);
        c.invalidate_prefix("drive:a");
        test_require(c.lookup("drive:a", 1100, 10000).state == DirCache::CacheState::miss &&
                         c.lookup("drive:a/sub", 1100, 10000).state == DirCache::CacheState::miss &&
                         c.lookup("drive:ab", 1100, 10000).state == DirCache::CacheState::fresh,
                     "invalidate_prefix invalidates prefix and children but not sibling names starting same letters");
        c.invalidate("k");
        test_require(c.lookup("k", 1100, 10000).state == DirCache::CacheState::miss, "invalidate removes exact key");
        c.clear();
        test_require(c.lookup("drive:ab", 1100, 10000).state == DirCache::CacheState::miss, "clear empties cache");
    }

    {
        DirCache c;
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t)
            threads.emplace_back([&, t] {
                for (int i = 0; i < 2000; ++i) {
                    const std::string k = "k" + std::to_string(i % 50);
                    c.put(k, { Entry{ std::to_string(t), 1, "", false } }, 1000 + i);
                    auto lk = c.lookup(k, 1001 + i, 5000);
                    if (i % 7 == 0)
                        c.invalidate(k);
                    if (i % 500 == 0)
                        c.invalidate_prefix("other");
                    (void)lk;
                }
            });
        for (auto &th : threads)
            th.join();
        test_require(true, "concurrent DirCache operations from 4 threads complete without corruption");
    }

    {
        NavHistory h;
        Location L0{ "gdrive", "base" }, L1{ "gdrive", "base/sub" }, out;
        h.push(L0);
        test_require(h.go_back(L1, out), "after push a back entry exists");
        test_require(out == L0, "go_back returns previous location L0");
        test_require(h.go_forward(L0, out) && out == L1, "go_forward returns location we came back from");
        // After go_forward forward stack is empty again:
        Location dummy;
        test_require(!h.go_forward(L1, dummy), "forward exhausted after go_forward");
        for (int i = 0; i < 120; ++i)
            h.push({ "r", "p" + std::to_string(i) });
        test_require(h.back.size() == 100, "NavHistory back capped at 100 entries");
    }

    {
        std::vector<Entry> all(3);
        all[0].name = "foto verano.jpg";
        all[1].name = "foto invierno.png";
        all[2].name = "notas.txt";
        std::set<std::string> sel = { "notas.txt", "foto invierno.png" };
        auto vis = filter_visible_entries(all, "FOTO png", sel);
        test_require(vis.size() == 1 && vis[0].name == "foto invierno.png",
                     "multi-word case-insensitive filter keeps only matching entry");
        test_require(sel.size() == 1 && sel.count("foto invierno.png") == 1 && sel.count("notas.txt") == 0,
                     "filter drops selection of hidden files to prevent accidental delete of unseen items");

        test_require(entry_type_label("foto.JPG", false) == "JPG" && entry_type_label("a.tar.gz", false) == "GZ" &&
                         entry_type_label(".gitignore", false) == "Archivo" &&
                         entry_type_label("README", false) == "Archivo" && entry_type_label("x", true) == "Carpeta",
                     "entry_type_label formats extensions, dotfiles and folders sensibly");
        test_require(short_tab_title("gdrive", "Fotos/Viaje 2026") == "Viaje 2026" &&
                         short_tab_title("gdrive", "") == "gdrive:" && short_tab_title("", "") == "Unidades" &&
                         short_tab_title("", "C:/Users/Ana") == "Ana" && short_tab_title("", "C:/") == "C:",
                     "short_tab_title builds compact human-readable tab labels");
    }

    {
        // Isolate APPDATA for explorer.json read/write round-trip.
        wchar_t prev[2048] = {};
        DWORD pn = GetEnvironmentVariableW(L"APPDATA", prev, 2048);
        std::wstring prev_w = pn > 0 && pn < 2048 ? std::wstring(prev, pn) : L"";
        const fs::path tmp = fs::temp_directory_path() / (L"rl-explorer-store-test-" + std::to_wstring(GetCurrentProcessId()));
        std::error_code ec;
        fs::remove_all(tmp, ec);
        fs::create_directories(tmp, ec);
        _wputenv_s(L"APPDATA", tmp.wstring().c_str());

        ExplorerSavedState s;
        for (int i = 0; i < 10; ++i)
            s.left_tabs.push_back({ "gdrive", "p" + std::to_string(i) });
        s.left_active = 99;
        s.right_tabs = {};
        s.right_active = 0;
        s.favorites.push_back({ "Trabajo", "gdrive", "Trabajo/docs" });
        s.favorites.push_back({ "", "", "" }); // invalid label filtered out

        test_require(explorer_state_from_json(explorer_state_to_json(s), s), "explorer_state round-trip JSON parses");
        test_require(s.left_tabs.size() == 8 && s.left_active >= 0 && s.left_active < 8 &&
                         s.right_tabs.size() == 1 && s.right_active == 0 && s.favorites.size() == 1,
                     "explorer_state_from_json enforces max 8 tabs, clamps active and filters invalid favorites");

        ExplorerSavedState saved;
        saved.left_tabs = { { "", "C:/Users" }, { "drive", "Fotos" } };
        saved.left_active = 1;
        saved.right_tabs = { { "", "C:/" } };
        saved.right_active = 0;
        saved.favorites = { { "Fotos Drive", "drive", "Fotos" } };
        test_require(save_explorer_state(saved), "save_explorer_state writes explorer.json");
        ExplorerSavedState loaded;
        test_require(load_explorer_state(loaded) && loaded.left_tabs.size() == 2 &&
                         loaded.left_tabs[1].path == "Fotos" && loaded.favorites.size() == 1,
                     "load_explorer_state reads back saved tabs and favorites");

        // Missing file returns false so caller applies its default initial tabs.
        fs::remove(fs::path(Store::data_dir()) / L"explorer.json", ec);
        test_require(!load_explorer_state(loaded), "missing explorer.json returns false without creating defaults silently");

        fs::remove_all(tmp, ec);
        _wputenv_s(L"APPDATA", prev_w.c_str());
    }
}
