#pragma once

#include <functional>
#include <optional>
#include <string>

#include "rclone.h"

namespace rl {

struct ConfigPassPlan {
    bool already_encrypted = false;
    std::string mode = "set"; // set | remove
    std::string plain_for_call(int one_based_call, const std::string &old_p, const std::string &new_p) const;
};

bool write_owner_only_file(const std::string &path, const std::string &content);
std::optional<std::string> run_config_pass_helper_once(const std::string &state_file);
int run_config_pass_helper_main();

using CryptoRunnerFn = std::function<ProcessResult(const std::string &, const std::vector<std::string> &,
                                                   const LineCallback &, const LineCallback &,
                                                   ProcessHandle *, const RunProcessOptions &)>;

OpResult run_config_encryption(const std::string &rclone_exe, const std::string &config_path,
                               const std::string &mode, const std::string &old_pass,
                               const std::string &new_pass, const std::string &helper_exe_path,
                               CryptoRunnerFn runner = {});

} // namespace rl
