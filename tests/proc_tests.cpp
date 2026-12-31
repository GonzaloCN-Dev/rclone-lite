#include <windows.h>

#include "proc.h"
#include "test_assert.h"

#include <chrono>
#include <cwctype>

namespace {

bool contains_ci(const std::wstring &haystack, const std::wstring &needle)
{
    if (needle.empty())
        return true;
    auto lower = [](std::wstring s) {
        for (auto &c : s)
            c = static_cast<wchar_t>(std::towlower(c));
        return s;
    };
    return lower(haystack).find(lower(needle)) != std::wstring::npos;
}

} // namespace

void run_proc_tests()
{
    using namespace rl;

    {
        const std::wstring block = build_environment_block({ { L"FOO_TEST_KEY", L"bar" }, { L"foo_test_key", L"baz" } });
        test_require(block.size() >= 2 && block[block.size() - 1] == L'\0' && block[block.size() - 2] == L'\0',
                     "environment block ends with double NUL");
        size_t count = 0;
        std::wstring found_val;
        size_t i = 0;
        while (i < block.size() && block[i] != L'\0') {
            const size_t len = std::char_traits<wchar_t>::length(block.c_str() + i);
            const std::wstring entry(block.c_str() + i, len);
            if (contains_ci(entry, L"foo_test_key=")) {
                ++count;
                found_val = entry.substr(entry.find(L'=') + 1);
            }
            i += len + 1;
        }
        test_require(count == 1 && found_val == L"baz", "duplicate env keys collapse to latest value case-insensitively");
    }

    const std::vector<std::string> ps = {
        "-NoProfile", "-NonInteractive", "-Command",
        "Write-Output (\"VAL=\" + [string]$env:RCLONE_LITE_ONLY_CHILD_VAR)"
    };
    const auto plain1 = run_process("powershell.exe", ps, {}, {});
    test_require(plain1.started && plain1.exit_code == 0 && plain1.out.find("secreto_xyz") == std::string::npos,
                 "baseline child does not inherit secret override before any override is set");

    RunProcessOptions opts;
    opts.env_overrides.push_back({ L"RCLONE_LITE_ONLY_CHILD_VAR", L"secreto_xyz" });
    const auto overridden = run_process("powershell.exe", ps, {}, {}, nullptr, opts);
    test_require(overridden.started && overridden.exit_code == 0 &&
                     overridden.out.find("VAL=secreto_xyz") != std::string::npos,
                 "child receives env_overrides value in its private environment");

    const auto plain2 = run_process("powershell.exe", ps, {}, {});
    test_require(plain2.exit_code == 0 && plain2.out.find("secreto_xyz") == std::string::npos,
                 "env_overrides do not leak into parent process environment");

    const auto t0 = std::chrono::steady_clock::now();
    RunProcessOptions to;
    to.timeout_ms = 600;
    const auto slow = run_process("powershell.exe",
                                  { "-NoProfile", "-NonInteractive", "-Command", "Start-Sleep -Seconds 15" },
                                  {}, {}, nullptr, to);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    test_require(slow.exit_code != 0 && ms < 6000,
                 "run_process kills and returns when timeout_ms expires instead of waiting forever");

    // Grandchild inheriting pipes outlives its parent process: run_process must not block on pipe EOF for 8 seconds.
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    int slen = WideCharToMultiByte(CP_UTF8, 0, self, -1, nullptr, 0, nullptr, nullptr);
    std::string self_utf8(static_cast<size_t>(slen > 0 ? slen - 1 : 0), '\0');
    if (slen > 0)
        WideCharToMultiByte(CP_UTF8, 0, self, -1, self_utf8.data(), slen, nullptr, nullptr);

    const auto g0 = std::chrono::steady_clock::now();
    const auto gr = run_process(self_utf8, { "--spawn-grandchild-holder" },
                                {}, {}, nullptr, RunProcessOptions { 12000, {} });
    const auto gms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g0).count();
    test_require(gr.exit_code == 0 && gr.out.find("parent done") != std::string::npos && gms < 4500,
                 "run_process returns promptly when child exits even if a grandchild still holds pipe handles");
}
