#pragma once

#include <string>

namespace rl {

std::string random_hex(size_t nbytes);
std::string sha256_hex(const std::string &data);
std::string sha256_file_hex(const std::string &path);
std::string pbkdf2_sha256_raw(const std::string &password, const std::string &salt, int iterations);
std::string pbkdf2_sha256_b64(const std::string &password, const std::string &salt, int iterations);
bool constant_time_equals(const std::string &a, const std::string &b);

} // namespace rl
