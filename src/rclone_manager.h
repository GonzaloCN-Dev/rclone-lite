#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "rclone.h"

namespace rl {

std::string parse_sha256sums_entry(const std::string &sums_text, const std::string &zip_filename);
bool valid_rclone_version_string(const std::string &version);
std::string resolve_rclone_choice(const std::string &manual_path, bool use_managed,
                                  const std::string &managed_path, bool managed_exists,
                                  const std::string &auto_detected);

std::string managed_rclone_dir();
std::string managed_rclone_exe_for(const std::string &version);
struct Settings;
std::string rclone_path_for_settings(const Settings &s);

// Downloads pinned rclone for windows-amd64 from downloads.rclone.org over HTTPS, verifies SHA-256 from
// SHA256SUMS, extracts with native tar.exe and installs into managed_rclone_dir()/<version>/rclone.exe.
OpResult install_managed_rclone(const std::string &version,
                                const std::function<void(int64_t, int64_t)> &progress,
                                std::string &installed_exe_out);

} // namespace rl
