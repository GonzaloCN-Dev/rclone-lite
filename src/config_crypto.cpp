#include "config_crypto.h"

#include <windows.h>
#include <sddl.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <sstream>

#include "passwords.h"
#include "secrets.h"
#include "slots.h"

namespace fs = std::filesystem;

namespace {

std::wstring widen(const std::string &s)
{
    return rl::utf8_to_wide(s);
}

uint64_t fnv64(const std::string &s)
{
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

struct TempFileCleanup {
    fs::path p;
    ~TempFileCleanup()
    {
        std::error_code ec;
        fs::remove(p, ec);
    }
};

} // namespace

namespace rl {

std::string ConfigPassPlan::plain_for_call(int one_based_call, const std::string &old_p,
                                           const std::string &new_p) const
{
    if (mode == "remove")
        return old_p;
    if (!already_encrypted)
        return new_p;
    return one_based_call <= 1 ? old_p : new_p;
}

bool write_owner_only_file(const std::string &path, const std::string &content)
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    DWORD need = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &need);
    std::vector<char> tbuf(need);
    bool got_user = need > 0 && GetTokenInformation(token, TokenUser, tbuf.data(), need, &need) != 0;
    CloseHandle(token);
    if (!got_user)
        return false;

    wchar_t *sid_text = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<PSID>(*reinterpret_cast<TOKEN_USER **>(tbuf.data())), &sid_text))
        return false;
    const std::wstring sddl = std::wstring(L"D:P(A;;GA;;;") + sid_text + L")";
    LocalFree(sid_text);

    PSECURITY_DESCRIPTOR psd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &psd, nullptr))
        return false;
    SECURITY_ATTRIBUTES sa { sizeof(sa), psd, FALSE };
    const std::wstring wp = widen(path);
    HANDLE f = CreateFileW(wp.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    LocalFree(psd);
    if (f == INVALID_HANDLE_VALUE)
        return false;

    DWORD written_total = 0;
    bool ok = true;
    while (written_total < content.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(content.size() - written_total, 65536));
        DWORD wrote = 0;
        if (!WriteFile(f, content.data() + written_total, chunk, &wrote, nullptr) || wrote == 0) {
            ok = false;
            break;
        }
        written_total += wrote;
    }
    CloseHandle(f);
    return ok && written_total == content.size();
}

std::optional<std::string> run_config_pass_helper_once(const std::string &state_file)
{
    const uint64_t h = fnv64(state_file);
    wchar_t mname[80];
    swprintf(mname, 80, L"Local\\RcloneLitePwState_%016llx", static_cast<unsigned long long>(h));
    auto lock = acquire_named_mutex(mname, 10000);
    if (!lock)
        return std::nullopt;

    std::ifstream in(widen(state_file), std::ios::binary);
    if (!in)
        return std::nullopt;
    std::stringstream ss;
    ss << in.rdbuf();
    in.close();

    auto j = nlohmann::json::parse(ss.str(), nullptr, false);
    if (!j.is_object())
        return std::nullopt;

    const std::string mode = j.value("mode", std::string("set"));
    const bool already = j.value("already_encrypted", false);
    const int calls = j.value("calls", 0);
    const std::string old_enc = j.value("old_dpapi", std::string());
    const std::string new_enc = j.value("new_dpapi", std::string());

    std::string old_plain, new_plain;
    if (!old_enc.empty()) {
        auto p = dpapi_unprotect(old_enc);
        if (!p)
            return std::nullopt;
        old_plain = *p;
    }
    if (!new_enc.empty()) {
        auto p = dpapi_unprotect(new_enc);
        if (!p)
            return std::nullopt;
        new_plain = *p;
    }

    ConfigPassPlan plan { already, mode };
    const std::string answer = plan.plain_for_call(calls + 1, old_plain, new_plain);

    j["calls"] = calls + 1;
    std::ofstream out(widen(state_file), std::ios::binary | std::ios::trunc);
    if (!out)
        return std::nullopt;
    out << j.dump();
    out.flush();
    if (!out)
        return std::nullopt;
    return answer;
}

int run_config_pass_helper_main()
{
    wchar_t buf[MAX_PATH * 4] = {};
    DWORD n = GetEnvironmentVariableW(L"RCLONE_LITE_PWSTATE_FILE", buf, MAX_PATH * 4);
    if (n == 0 || n >= MAX_PATH * 4) {
        std::cerr << "rclone config helper: estado no configurado\n";
        return 1;
    }
    auto plain = run_config_pass_helper_once(wide_to_utf8(std::wstring(buf, n)));
    if (!plain) {
        std::cerr << "rclone config helper: no se pudo leer la credencial\n";
        return 1;
    }
    std::cout << *plain << '\n';
    std::cout.flush();
    return 0;
}

OpResult run_config_encryption(const std::string &rclone_exe, const std::string &config_path,
                               const std::string &mode, const std::string &old_pass,
                               const std::string &new_pass, const std::string &helper_exe_path,
                               CryptoRunnerFn runner)
{
    if (mode != "set" && mode != "remove")
        return { false, "Operación de cifrado no reconocida." };
    if (mode == "set" && new_pass.empty())
        return { false, "La nueva contraseña no puede estar vacía." };
    if (!rclone_exe.empty()) {
        std::error_code ec;
        if (!fs::exists(fs::path(widen(rclone_exe)), ec))
            return { false, "No se encontró rclone.exe en la ruta configurada." };
    }
    if (!config_path.empty()) {
        std::error_code ec;
        if (!fs::exists(fs::path(widen(config_path)), ec))
            return { false, "No existe el archivo de configuración: " + config_path };
    }

    auto run_rc = [&](const std::vector<std::string> &tail, const std::string &pass_env, int timeout_ms) {
        std::vector<std::string> args = tail;
        if (!config_path.empty())
            args.push_back("--config=" + config_path);
        RunProcessOptions opts;
        opts.timeout_ms = timeout_ms;
        opts.env_overrides.push_back({ L"RCLONE_CONFIG_PASS", widen(pass_env) });
        if (runner)
            return runner(rclone_exe, args, {}, {}, nullptr, opts);
        return run_process(rclone_exe, args, {}, {}, nullptr, opts);
    };

    auto base_check = run_rc({ "config", "encryption", "check" }, "", 20000);
    if (!base_check.started)
        return { false, "No se pudo ejecutar rclone para revisar el cifrado." };
    const bool already_encrypted = base_check.exit_code != 2;

    if (already_encrypted) {
        if (old_pass.empty())
            return { false, "El archivo de configuración está cifrado. Introduce la contraseña actual primero." };
        auto verify_old = run_rc({ "config", "encryption", "check" }, old_pass, 20000);
        if (verify_old.exit_code != 0)
            return { false, "La contraseña actual de la configuración no es correcta." };
    }

    if (mode == "remove") {
        run_rc({ "config", "encryption", "remove" }, old_pass, 30000);
        auto post = run_rc({ "config", "encryption", "check" }, "", 20000);
        if (post.exit_code == 2)
            return { true, {} };
        return { false, "No se pudo quitar el cifrado del archivo de configuración." };
    }

    if (helper_exe_path.empty())
        return { false, "No se encontró la ruta del programa auxiliar de contraseñas." };

    const fs::path state_path = fs::temp_directory_path() /
        ("rclone-lite-pw-" + random_hex(8) + ".json");
    TempFileCleanup guard { state_path };

    nlohmann::json state = {
        { "old_dpapi", already_encrypted ? dpapi_protect(old_pass) : std::string() },
        { "new_dpapi", dpapi_protect(new_pass) },
        { "already_encrypted", already_encrypted },
        { "mode", "set" },
        { "calls", 0 }
    };
    if (!write_owner_only_file(wide_to_utf8(state_path.wstring()), state.dump()))
        return { false, "No se pudo preparar el almacén temporal protegido de contraseñas." };

    std::vector<std::string> set_args = {
        "config", "encryption", "set",
        "--password-command=\"" + helper_exe_path + "\" --config-pass-helper"
    };
    if (!config_path.empty())
        set_args.push_back("--config=" + config_path);
    RunProcessOptions opts;
    opts.timeout_ms = 60000;
    opts.env_overrides.push_back({ L"RCLONE_CONFIG_PASS", L"" });
    opts.env_overrides.push_back({ L"RCLONE_LITE_PWSTATE_FILE", state_path.wstring() });
    if (runner)
        runner(rclone_exe, set_args, {}, {}, nullptr, opts);
    else
        run_process(rclone_exe, set_args, {}, {}, nullptr, opts);

    // Outcome verification beats trusting 'set' exit codes alone.
    auto post = run_rc({ "config", "encryption", "check" }, new_pass, 20000);
    if (post.exit_code == 0)
        return { true, {} };
    return { false, "No se pudo completar el cifrado o verificarlo con la nueva contraseña." };
}

} // namespace rl
#pragma comment(lib, "advapi32.lib")
