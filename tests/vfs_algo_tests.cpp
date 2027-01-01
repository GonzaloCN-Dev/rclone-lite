#include "test_assert.h"
#include "vfs.h"

#include <algorithm>
#include <map>
#include <set>
#include <cmath>
#include <thread>

void run_vfs_algo_tests()
{
    using namespace rl;

    // In-memory fake directory tree for BFS.
    const std::map<std::string, std::vector<Entry>> tree = {
        { "drive:root", { { "raiz.txt", 100, "", false }, { "A", 0, "", true }, { "B", 0, "", true } } },
        { "drive:root/A", { { "a1.txt", 200, "", false }, { "Sub", 0, "", true } } },
        { "drive:root/A/Sub", { { "s1.txt", 300, "", false } } },
        { "drive:root/B", { { "b1.log", 50, "", false } } },
    };
    ListDirFn mock_list = [&](const std::string &spec, std::string &err) -> std::optional<std::vector<Entry>> {
        std::string key = spec;
        while (key.size() > 1 && key.back() == '/')
            key.pop_back();
        auto it = tree.find(key);
        if (it == tree.end()) {
            err = "not found: " + spec;
            return std::nullopt;
        }
        return it->second;
    };

    // All files with filter .txt for saved results.
    std::atomic<bool> never_cancel{ false };
    WalkResult wr = bfs_walk_files("drive:root", mock_list, [](const std::string &n) { return n.size() >= 4 && n.substr(n.size() - 4) == ".txt"; },
                                   200000, &never_cancel);
    test_require(!wr.cancelled && !wr.truncated, "BFS completes clean fake tree without truncation");
    std::set<std::string> names;
    for (const auto &f : wr.files)
        names.insert(f.name);
    test_require(names == std::set<std::string>({ "raiz.txt", "A/a1.txt", "A/Sub/s1.txt" }),
                 "BFS saved relative POSIX paths only for keep_name matching files");
    test_require(wr.top_dir_bytes.at("A") == 500 && wr.top_dir_bytes.at("B") == 50 &&
                     wr.top_dir_bytes.count("raiz.txt") == 0,
                 "top_dir_bytes aggregates immediate child folder sizes including non-keep_name files");
    for (const auto &f : wr.files)
        test_require(join_path("drive:root", f.name).rfind("drive:root/", 0) == 0,
                     "join_path(root, relative_name) reconstructs exact remote file spec");

    // Root trailing slash normalization.
    WalkResult wr_slash = bfs_walk_files("drive:root/", mock_list, {}, 200000, &never_cancel);
    test_require(wr_slash.files.size() == 4 && !wr_slash.truncated, "BFS handles root spec with trailing slash");

    // Truncation by max_files.
    WalkResult capped = bfs_walk_files("drive:root", mock_list, {}, 2, &never_cancel);
    test_require(capped.truncated && capped.files.size() <= 2, "BFS stops and marks truncated at max_files cap");

    // Missing subfolder listing does not abort the rest of the tree.
    ListDirFn partial_list = [&](const std::string &spec, std::string &err) -> std::optional<std::vector<Entry>> {
        std::string key = spec;
        while (key.size() > 1 && key.back() == '/') key.pop_back();
        if (key == "drive:root/A/Sub") { err = "denied"; return std::nullopt; }
        return mock_list(spec, err);
    };
    WalkResult partial = bfs_walk_files("drive:root", partial_list, {}, 1000, &never_cancel);
    bool has_a1 = false, has_b1 = false;
    for (const auto &f : partial.files) {
        if (f.name == "A/a1.txt") has_a1 = true;
        if (f.name == "B/b1.log") has_b1 = true;
    }
    test_require(has_a1 && has_b1, "BFS continues siblings when one subfolder cannot be listed");

    // Cancellation triggered from progress callback.
    std::atomic<bool> cancel_mid{ false };
    bool got_progress = false;
    WalkResult cancelled = bfs_walk_files("drive:root", mock_list, {}, 200000, &cancel_mid,
        [&](const WalkProgress &) { got_progress = true; cancel_mid.store(true); });
    test_require(got_progress && cancelled.cancelled, "BFS stops promptly when cancel flag set from progress callback");

    // parent_rel_path helper.
    test_require(parent_rel_path("a/b/c") == "a/b" && parent_rel_path("a") == "" && parent_rel_path("") == "" &&
                     parent_rel_path("a/b/") == "a",
                 "parent_rel_path returns parent relative prefix");

    // tree_children_for_prefix aggregation.
    std::vector<Entry> flat = {
        { "a.txt", 10, "", false }, { "sub/x.bin", 20, "", false },
        { "sub/deep/y.bin", 30, "", false }, { "sub2/z.bin", 5, "", false }
    };
    auto root_items = tree_children_for_prefix(flat, "");
    test_require(root_items.size() == 3, "root view groups into 1 file and 2 folder items");
    int64_t sub_size = -1;
    for (const auto &it : root_items)
        if (it.rel_path == "sub") { sub_size = it.size; test_require(it.is_dir, "sub is folder item"); }
    test_require(sub_size == 50, "sub folder sums sizes recursively (20+30)");
    auto sub_items = tree_children_for_prefix(flat, "sub");
    test_require(sub_items.size() == 2, "drilled prefix lists immediate children of sub");

    // Squarified treemap geometry.
    test_require(squarify_layout({}, 0, 0, 1000, 600).empty(), "empty treemap yields no cells");
    test_require(squarify_layout({ { "z", "z", 0, false } }, 0, 0, 1000, 600).empty(), "zero-size treemap yields no cells");
    auto cells = squarify_layout({ { "a", "a", 60, false }, { "b", "b", 30, false }, { "c", "c", 10, false } },
                                 0, 0, 1000, 600);
    test_require(cells.size() == 3, "squarify produces 3 cells for 3 positive items");
    double sum_area = 0, area0 = cells[0].w * cells[0].h;
    for (const auto &c : cells) {
        test_require(c.x >= -0.01f && c.y >= -0.01f && c.x + c.w <= 1000.05f && c.y + c.h <= 600.05f,
                     "each treemap cell lies inside container bounds");
        sum_area += c.w * c.h;
    }
    for (size_t i = 0; i < cells.size(); ++i)
        for (size_t j = i + 1; j < cells.size(); ++j) {
            const float ix = std::max(0.f, std::min(cells[i].x + cells[i].w, cells[j].x + cells[j].w) -
                                            std::max(cells[i].x, cells[j].x));
            const float iy = std::max(0.f, std::min(cells[i].y + cells[i].h, cells[j].y + cells[j].h) -
                                            std::max(cells[i].y, cells[j].y));
            test_require(ix * iy < 1.0f, "no pairwise overlapping area between treemap cells");
        }
    test_require(sum_area > 0 && std::abs(area0 / sum_area - 0.6) < 0.01,
                 "largest item area is proportional to its 60% share");

    std::vector<TreeItem> many(5000);
    for (size_t i = 0; i < many.size(); ++i)
        many[i] = { "item", "item" + std::to_string(i), static_cast<int64_t>((5000 - i)), false };
    auto capped_cells = squarify_layout(many, 0, 0, 1000, 600, 500);
    test_require(capped_cells.size() <= 500, "squarify caps cell count at max_cells");
    int64_t total_orig = 0, total_cell = 0;
    for (const auto &m : many) total_orig += m.size;
    for (const auto &c : capped_cells) total_cell += c.size;
    test_require(total_orig == total_cell, "squarify 'Otros' aggregation preserves total bytes");

    // Fuzzy palette ranking.
    test_require(fuzzy_score("treemap", "Treemap de ocupación") > fuzzy_score("tm", "Treemap de ocupación") &&
                     fuzzy_score("tm", "Treemap de ocupación") >= 0,
                 "fuzzy_score ranks prefix higher than loose subsequence");
    test_require(fuzzy_score("zzzzz", "Treemap de ocupación") == -1, "fuzzy_score returns -1 for non-matches");
    std::vector<CommandItem> cmds = {
        { "b", "Abrir Ajustes", "Configuración", 5 },
        { "a", "Abrir Ajustes", "Preferencias", 10 },
        { "c", "Treemap de ocupación", "Mapa de carpetas", 1 },
    };
    auto ranked = rank_commands(cmds, "ajustes", 10);
    test_require(ranked.size() == 2 && ranked[0].id == "a",
                 "rank_commands filters matches and breaks ties by higher priority");
    auto top1 = rank_commands(cmds, "", 1);
    test_require(top1.size() == 1, "rank_commands respects max_results on empty query");

    // PowerShell command quoting safety.
    test_require(quote_ps_arg("foto de Ana's $test.txt") == "'foto de Ana''s $test.txt'",
                 "quote_ps_arg wraps in single quotes and doubles internal single quotes");
    const std::string ps = build_ps_rclone_command("C:\\Program Files\\rclone\\rclone.exe",
                                                   "D:\\mi conf\\rclone.conf", "copy",
                                                   "C:\\carpeta origen", "gdrive:destino", true);
    test_require(ps.rfind("& 'C:\\Program Files\\rclone\\rclone.exe' 'copy'", 0) == 0 &&
                     ps.find("'C:\\carpeta origen'") != std::string::npos &&
                     ps.find("'gdrive:destino'") != std::string::npos &&
                     ps.find("'--config' 'D:\\mi conf\\rclone.conf'") != std::string::npos &&
                     ps.find("--dry-run") != std::string::npos,
                 "build_ps_rclone_command formats safe PowerShell command with quoted config and dry-run");

    // Important 3: command copy target matches GUI semantics (folder inside dest, file via copyto).
    {
        std::vector<Entry> one_dir = { { "Fotos", 0, "", true } };
        auto t1 = build_command_copy_target(one_dir, "C:/Orig", "C:/Dest");
        test_require(t1.ok && t1.verb == "copy" && t1.src == "C:/Orig/Fotos" && t1.dst == "C:/Dest/Fotos",
                     "copy command for selected folder targets D/Fotos so rclone copy creates folder inside dest");

        std::vector<Entry> one_file = { { "a.txt", 12, "", false } };
        auto t2 = build_command_copy_target(one_file, "C:/Orig", "C:/Dest");
        test_require(t2.ok && t2.verb == "copyto" && t2.src == "C:/Orig/a.txt" && t2.dst == "C:/Dest/a.txt",
                     "copy command for single file uses copyto to exact destination file path like GUI");

        std::vector<Entry> two = { { "a.txt", 1, "", false }, { "sub", 0, "", true } };
        auto t3 = build_command_copy_target(two, "C:/Orig", "C:/Dest");
        test_require(t3.ok && t3.verb == "copy" && t3.src == "C:/Orig" && t3.dst == "C:/Dest",
                     "multi-selection command copies folder contents like GUI multi-item step");

        auto bad = build_command_copy_target(one_file, "C:/Orig", "C:/Orig");
        test_require(!bad.ok, "command target rejects identical source and destination folders");
    }

    // Minor 2: rename from recursive search results stays inside original subfolder for plain filename.
    test_require(resolve_rename_destination("gdrive:root", "sub/a.txt", "b.txt") == "gdrive:root/sub/b.txt" &&
                     resolve_rename_destination("gdrive:root", "a.txt", "b.txt") == "gdrive:root/b.txt" &&
                     resolve_rename_destination("C:/local", "dir/sub/a.txt", "nuevo.txt") == "C:/local/dir/sub/nuevo.txt",
                 "resolve_rename_destination keeps plain filename next to original relative entry");

    // WalkLimiter cap, timeout, cancellation and RAII release.
    {
        auto limiter = std::make_shared<WalkLimiter>(2);
        std::atomic<bool> no_cancel{ false };
        {
            WalkPermit p1(limiter->state(), no_cancel, 100);
            WalkPermit p2(limiter->state(), no_cancel, 100);
            test_require(p1.acquired() && p2.acquired(), "first two walk permits acquired");
            WalkPermit p3_timeout(limiter->state(), no_cancel, 80);
            test_require(!p3_timeout.acquired(), "third walk permit times out while 2 slots busy");
            std::atomic<bool> third_cancel{ false };
            std::thread canceller([&] { std::this_thread::sleep_for(std::chrono::milliseconds(40)); third_cancel.store(true); });
            WalkPermit p3_cancel(limiter->state(), third_cancel, 5000);
            canceller.join();
            test_require(!p3_cancel.acquired(), "walk permit waiting on full limiter aborts promptly on cancel flag");
        } // p1 and p2 release via RAII here
        WalkPermit after(limiter->state(), no_cancel, 500);
        test_require(after.acquired(), "walk permits are released on RAII scope exit");
    }

    // Treemap edge cases: 1 item, max_cells=1, tiny mixed with large.
    {
        auto one = squarify_layout({ { "solo", "solo", 42, false } }, 10, 20, 300, 200);
        test_require(one.size() == 1 && one[0].w * one[0].h > 59000, "single item fills container area");
        auto mc1 = squarify_layout({ { "a", "a", 10, false }, { "b", "b", 20, false } }, 0, 0, 100, 100, 1);
        test_require(mc1.size() == 1 && mc1[0].size == 30 && mc1[0].label.find("Otros") != std::string::npos,
                     "max_cells=1 groups everything into a single Otros cell");
    }

    // More quote_ps_arg adversarial strings.
    test_require(quote_ps_arg("a\"b&c;d`$e:path") == "'a\"b&c;d`$e:path'",
                 "quote_ps_arg leaves double quotes, ampersand, semicolon, backtick and $ inert inside single quotes");
}
