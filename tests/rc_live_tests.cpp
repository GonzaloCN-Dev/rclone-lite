#include "config_crypto.h"
#include "daemon.h"
#include "passwords.h"
#include "proc.h"
#include "rc.h"

#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <thread>

#pragma comment(lib, "ws2_32.lib")

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

struct LiveFailure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void live_require(bool ok, const char *msg)
{
    if (!ok)
        throw LiveFailure(msg);
}

void write_file_small(const fs::path &p, const std::string &s)
{
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << s;
}

std::string read_file_small(const fs::path &p)
{
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

int pick_free_port()
{
    WSADATA wsa {};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    int port = 0;
    if (s != INVALID_SOCKET && bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0) {
        int len = sizeof(addr);
        if (getsockname(s, reinterpret_cast<sockaddr *>(&addr), &len) == 0)
            port = ntohs(addr.sin_port);
    }
    if (s != INVALID_SOCKET)
        closesocket(s);
    return port;
}

} // namespace

void run_rc_live_body(const std::string &rclone_exe);

void run_rc_live_tests(const std::string &rclone_exe)
{
    try {
        run_rc_live_body(rclone_exe);
    } catch (const std::exception &e) {
        // Stack has already unwound here -> Cleanup killed rcd and joined the thread.
        fprintf(stderr, "RC LIVE FAILED: %s\n", e.what());
        fflush(stderr);
        exit(1);
    }
}

void run_rc_live_body(const std::string &rclone_exe)
{
    using namespace rl;
    const fs::path root = fs::temp_directory_path() / (L"RcloneLiteRcLive_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / L"src", ec);
    fs::create_directories(root / L"dst", ec);
    {
        std::ofstream f(root / L"empty.conf", std::ios::binary | std::ios::trunc);
        f << "# isolated test config\n";
    }
    {
        std::ofstream f(root / L"src" / L"a.txt", std::ios::binary); f << "contenido A";
    }
    {
        std::ofstream f(root / L"src" / L"b.txt", std::ios::binary); f << "contenido B";
    }
    {
        std::ofstream f(root / L"src" / L"notas.tmp", std::ios::binary); f << "temporal";
    }

    const int port = pick_free_port();
    live_require(port > 0, "picked a free loopback port");
    const std::string pass = random_hex(16);
    const std::string base_url = "http://127.0.0.1:" + std::to_string(port);

    ProcessHandle daemon_handle;
    std::vector<std::string> args = {
        "rcd", "--rc-addr=127.0.0.1:" + std::to_string(port), "--rc-user=liveuser",
        "--rc-pass=" + pass, "--rc-job-expire-duration=1h",
        "--config=" + (root / L"empty.conf").string()
    };
    std::thread daemon_thread([&] {
        run_process(rclone_exe, args, {}, {}, &daemon_handle);
    });
    struct Cleanup {
        ProcessHandle *h;
        std::thread *t;
        ~Cleanup()
        {
            if (!t)
                return;
            h->kill();
            if (t->joinable())
                t->join();
        }
    } cleanup { &daemon_handle, &daemon_thread };

    RcClient client(base_url, "liveuser", pass);
    bool ready = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < deadline) {
        HttpResponse r = client.post("core/version", json::object(), 2000);
        if (r.ok && r.status == 200) {
            ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    live_require(ready, "rcd answered /core/version with HTTP 200 using auth");

    // Unauthenticated access must be refused on loopback too.
    HttpTransport transport = make_winhttp_transport();
    HttpResponse unauth = transport("POST", base_url + "/core/version", "{}", "", "", 3000);
    live_require(unauth.ok && unauth.status == 401, "rcd refuses unauthenticated requests (401)");

    TransferOptions opt;
    opt.mode = "copy";
    opt.filters = "- *.tmp\n";
    std::string why;
    auto blocks = rc_options_blocks(opt, why);
    live_require(blocks.has_value(), "rc_options_blocks accepted filter config");
    json payload = { { "srcFs", (root / L"src").string() }, { "dstFs", (root / L"dst").string() } };
    for (auto it = blocks->begin(); it != blocks->end(); ++it)
        payload[it.key()] = it.value();

    std::string err;
    const int64_t jobid = client.start_async_job("sync/copy", payload, "rl/live-grp1", err);
    live_require(jobid > 0, ("start_async_job sync/copy failed: " + err).c_str());

    bool finished_ok = false;
    bool saw_stats_ok = false;
    const auto job_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < job_deadline) {
        if (client.stats_for_group("rl/live-grp1").has_value())
            saw_stats_ok = true;
        auto st = client.job_status(jobid);
        if (st.ok && st.finished) {
            live_require(st.success, ("RC sync/copy failed: " + st.error).c_str());
            finished_ok = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }
    live_require(finished_ok && saw_stats_ok, "RC copy job finished and reported stats group");
    live_require(fs::exists(root / L"dst" / L"a.txt") && fs::exists(root / L"dst" / L"b.txt") &&
                     !fs::exists(root / L"dst" / L"notas.tmp"),
                 "RC async copy honored _filter filter rules on real rclone");

    auto bw1 = client.set_bwlimit_live("2M");
    live_require(bw1.ok, ("set_bwlimit_live(2M) failed: " + bw1.message).c_str());
    auto bw_off = client.set_bwlimit_live("");
    live_require(bw_off.ok, ("set_bwlimit_live('') to off failed: " + bw_off.message).c_str());

    // Stop the first manual rcd cleanly before testing RcdDaemon's own lifecycle.
    cleanup.h->kill();
    if (cleanup.t->joinable())
        cleanup.t->join();
    cleanup.t = nullptr;

    {
        RcdDaemon managed;
        managed.start(rclone_exe, (root / L"empty.conf").string());
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (managed.state() != DaemonState::ready && std::chrono::steady_clock::now() < dl)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        live_require(managed.state() == DaemonState::ready, "RcdDaemon with real rclone rcd reaches ready state");
        RcClient mc("", "", "");
        live_require(managed.get_client(mc), "RcdDaemon get_client returns live client");
        auto vr = mc.post("core/version", json::object(), 5000);
        live_require(vr.ok && vr.status == 200, "managed daemon serves real authenticated RC requests");
        managed.stop();
        live_require(managed.state() == DaemonState::stopped, "RcdDaemon.stop stops real rclone rcd cleanly");
    }

    // Automated E2E: run_config_encryption with the real RcloneLite.exe helper located in a path with spaces.
    {
        wchar_t self[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        fs::path build_dir = fs::path(self).parent_path();
        fs::path src_exe = build_dir / L"RcloneLite.exe";
        fs::path src_dll = build_dir / L"slint_cpp.dll";
        fs::path spaced_dir = root / L"Rclone Lite Helper Space Test";
        std::error_code ec2;
        fs::create_directories(spaced_dir, ec2);
        live_require(fs::exists(src_exe) && fs::exists(src_dll), "RcloneLite.exe and slint_cpp.dll exist next to test exe");
        fs::copy_file(src_exe, spaced_dir / L"RcloneLite.exe", fs::copy_options::overwrite_existing, ec2);
        fs::copy_file(src_dll, spaced_dir / L"slint_cpp.dll", fs::copy_options::overwrite_existing, ec2);

        fs::path cfg_path = root / L"enc-probe.conf";
        write_file_small(cfg_path, "[localtest]\ntype = local\n");
        const std::string cfg_s = cfg_path.string();
        const std::string helper_s = (spaced_dir / L"RcloneLite.exe").string();

        auto e1 = run_config_encryption(rclone_exe, cfg_s, "set", "", "AutoPassUno1", helper_s);
        live_require(e1.ok, ("E2E config encryption set failed: " + e1.message).c_str());
        live_require(read_file_small(cfg_path).find("type = local") == std::string::npos,
                     "config file is encrypted on disk after set");

        auto bad = run_config_encryption(rclone_exe, cfg_s, "set", "WrongOldPass", "OtherPass9", helper_s);
        live_require(!bad.ok, "wrong current password is rejected before re-encrypting");

        auto e2 = run_config_encryption(rclone_exe, cfg_s, "set", "AutoPassUno1", "AutoPassDos2", helper_s);
        live_require(e2.ok, ("E2E config encryption rotate failed: " + e2.message).c_str());

        auto e3 = run_config_encryption(rclone_exe, cfg_s, "remove", "AutoPassDos2", "", helper_s);
        live_require(e3.ok, ("E2E config encryption remove failed: " + e3.message).c_str());
        live_require(read_file_small(cfg_path).find("type = local") != std::string::npos,
                     "config file is readable plain text after remove");
    }

    fs::remove_all(root, ec);
}
