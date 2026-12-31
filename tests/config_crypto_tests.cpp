#include "config_crypto.h"
#include "platform.h"
#include "passwords.h"
#include "secrets.h"
#include "slots.h"
#include "test_assert.h"

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

void run_config_crypto_tests()
{
    using namespace rl;
    namespace fs = std::filesystem;

    ConfigPassPlan p_new;
    p_new.already_encrypted = false; p_new.mode = "set";
    test_require(p_new.plain_for_call(1, "vieja", "nueva") == "nueva", "set on plain config returns new pass on call 1");

    ConfigPassPlan p_change;
    p_change.already_encrypted = true; p_change.mode = "set";
    test_require(p_change.plain_for_call(1, "vieja", "nueva") == "vieja" &&
                     p_change.plain_for_call(2, "vieja", "nueva") == "nueva",
                 "set on encrypted config returns old pass on call 1 and new pass on call 2");

    ConfigPassPlan p_rem; p_rem.mode = "remove";
    test_require(p_rem.plain_for_call(1, "vieja", "") == "vieja", "remove plan returns current password");

    const fs::path tmp = fs::temp_directory_path() / (L"rl-pwtest-" + std::to_wstring(GetCurrentProcessId()) + L"-" + utf8_to_wide(random_hex(4)));
    const std::string state_path = tmp.string() + ".json";
    test_require(write_owner_only_file(state_path, "hola estado"), "write_owner_only_file creates file");

    // Verify file DACL restricts to current user (1 ACE, no Everyone S-1-1-0).
    PSECURITY_DESCRIPTOR psd = nullptr;
    PACL dacl = nullptr;
    BOOL dacl_present = FALSE, dacl_defaulted = FALSE;
    DWORD sec_err = GetNamedSecurityInfoW(utf8_to_wide(state_path).c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                          nullptr, nullptr, nullptr, nullptr, &psd);
    BOOL sec_present = FALSE;
    GetSecurityDescriptorDacl(psd, &sec_present, &dacl, &dacl_defaulted);
    test_require(sec_err == ERROR_SUCCESS && sec_present && dacl && psd, "file has a protected security descriptor");
    ACL_SIZE_INFORMATION acl_info {};
    GetAclInformation(dacl, &acl_info, sizeof(acl_info), AclSizeInformation);
    test_require(acl_info.AceCount == 1, "owner-only file DACL contains exactly one ACE");
    LocalFree(psd);
    std::string content_back;
    test_require(plat::read_text_file(state_path, content_back) && content_back == "hola estado",
                 "current user can read owner-only file");

    // Exercise the DPAPI-backed stateful helper logic across sequential calls.
    nlohmann::json state = {
        { "old_dpapi", dpapi_protect("ClaveAntigua") },
        { "new_dpapi", dpapi_protect("ClaveNuevaSegura") },
        { "already_encrypted", true },
        { "mode", "set" },
        { "calls", 0 }
    };
    test_require(write_owner_only_file(state_path, state.dump()), "write helper state JSON");
    auto c1 = run_config_pass_helper_once(state_path);
    auto c2 = run_config_pass_helper_once(state_path);
    test_require(c1 && *c1 == "ClaveAntigua" && c2 && *c2 == "ClaveNuevaSegura",
                 "helper returns old then new password from DPAPI state file across invocations");

    // Plain set helper state (already_encrypted=false): first call returns new pass.
    state["already_encrypted"] = false;
    state["old_dpapi"] = "";
    state["calls"] = 0;
    write_owner_only_file(state_path, state.dump());
    auto cn = run_config_pass_helper_once(state_path);
    test_require(cn && *cn == "ClaveNuevaSegura", "helper on unencrypted config returns new password immediately");

    // Failure cases: non-existent file -> nullopt without throw.
    std::error_code ec;
    fs::remove(tmp, ec);
    fs::remove(state_path, ec);
    auto missing = run_config_pass_helper_once(state_path);
    test_require(!missing.has_value(), "missing state file returns nullopt");
}
