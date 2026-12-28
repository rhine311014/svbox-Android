/* SPDX-License-Identifier: MIT */
// Standalone C++17 test. No Android or HarmonyOS headers required.
#include "../hap/entry/src/main/cpp/zygote_command.h"

#include <iostream>

int main() {
    std::vector<std::string> primary = {
        "-e", "ANDROID_SOCKET_zygote=12", "-e", "ANDROID_SOCKET_usap_pool_primary=131",
        "--", "system/bin/app_process64", "-Xzygote", "/system/bin",
        "--zygote", "--start-system-server", "--socket-name=zygote"
    };
    const std::vector<std::string> secondary = {
        "-e", "ANDROID_SOCKET_zygote_secondary=32", "-e", "ANDROID_SOCKET_usap_pool_secondary=43",
        "--", "system/bin/app_process32", "-Xzygote", "/system/bin",
        "--zygote", "--socket-name=zygote_secondary", "--enable-lazy-preload"
    };
    if (svbox::StockZygote64(12, 131, false) != primary) {
        std::cerr << "unexpected primary zygote command\n";
        return 1;
    }
    primary.insert(primary.begin(), "--no-inline-patch");
    if (svbox::StockZygote64(12, 131, true) != primary) {
        std::cerr << "unexpected adaptive zygote command\n";
        return 1;
    }
    if (svbox::StockZygote32(32, 43) != secondary) {
        std::cerr << "unexpected secondary zygote command\n";
        return 1;
    }
}
