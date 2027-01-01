#pragma once

#include <cstdlib>
#include <iostream>
#include <string>

inline void test_require(bool condition, const std::string &message)
{
    if (!condition) {
        std::cerr << "FAILED: " << message << std::endl;
        std::exit(1);
    }
}

void run_proc_tests();
void run_secrets_tests();
void run_slots_tests();
void run_store_mp_tests();
void run_rclone_config_tests();
void run_rc_tests();
void run_daemon_tests();
void run_queue_tests();
void run_config_crypto_tests();
void run_rclone_manager_tests();
void run_vfs_cache_tests();
void run_vfs_algo_tests();
void run_tabs_tests();
