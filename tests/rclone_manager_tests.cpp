#include "rclone_manager.h"
#include "test_assert.h"

void run_rclone_manager_tests()
{
    using namespace rl;

    const std::string sums =
        "1111111111111111111111111111111111111111111111111111111111111111  rclone-v1.76.0-linux-amd64.zip\n"
        "AAAA1111111111111111111111111111111111111111111111111111111111aA  rclone-v1.76.0-windows-amd64.zip\n"
        "3333333333333333333333333333333333333333333333333333333333333333  rclone-v1.76.0-windows-arm64.zip\r\n";
    const std::string h = parse_sha256sums_entry(sums, "rclone-v1.76.0-windows-amd64.zip");
    test_require(h.size() == 64 && h.find_first_not_of("0123456789abcdef") == std::string::npos &&
                     h[0] == 'a' && h.back() == 'a',
                 "parse_sha256sums_entry extracts exact zip hash lowercased ignoring platform variants");
    test_require(parse_sha256sums_entry(sums, "rclone-v1.76.0-windows-386.zip").empty(),
                 "missing zip entry returns empty hash");
    test_require(parse_sha256sums_entry("abcd  rclone-v1.76.0-windows-amd64.zip\n",
                                       "rclone-v1.76.0-windows-amd64.zip").empty(),
                 "short non-64-char hash is rejected");

    test_require(valid_rclone_version_string("v1.76.0") && !valid_rclone_version_string("1.76.0") &&
                     !valid_rclone_version_string("v1.76.0/evil") && !valid_rclone_version_string("v") &&
                     !valid_rclone_version_string(""),
                 "valid_rclone_version_string accepts only strict vX.Y style version tags");

    test_require(resolve_rclone_choice("C:/manual/rclone.exe", true, "C:/managed/rclone.exe", true, "C:/sys/rclone.exe") == "C:/manual/rclone.exe",
                 "manual rclone_path always takes precedence");
    test_require(resolve_rclone_choice("", true, "C:/managed/rclone.exe", true, "C:/sys/rclone.exe") == "C:/managed/rclone.exe",
                 "managed binary used when opted in and present");
    test_require(resolve_rclone_choice("", true, "C:/managed/rclone.exe", false, "C:/sys/rclone.exe") == "C:/sys/rclone.exe",
                 "missing managed binary falls back to auto-detected rclone");
    test_require(resolve_rclone_choice("", false, "C:/managed/rclone.exe", true, "C:/sys/rclone.exe") == "C:/sys/rclone.exe",
                 "auto-detected binary used when managed is disabled");
}
