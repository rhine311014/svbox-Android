/* SPDX-License-Identifier: MIT */
#pragma once

#include <string>
#include <vector>

namespace svbox {

// Keep the separator in the command so a retry can append it to BaseSvboxArgs
// without guessing where the guest executable starts.
inline std::vector<std::string> StockZygote64(int zfd, int ufd, bool adaptive) {
    std::vector<std::string> cmd;
    if (adaptive) cmd.push_back("--no-inline-patch");
    cmd.insert(cmd.end(), {
        "-e", "ANDROID_SOCKET_zygote=" + std::to_string(zfd),
        "-e", "ANDROID_SOCKET_usap_pool_primary=" + std::to_string(ufd),
        "--", "system/bin/app_process64", "-Xzygote", "/system/bin",
        "--zygote", "--start-system-server", "--socket-name=zygote"
    });
    return cmd;
}

// Leave the patch mode to the selected 32-bit translator.
inline std::vector<std::string> StockZygote32(int zfd, int ufd) {
    return {
        "-e", "ANDROID_SOCKET_zygote_secondary=" + std::to_string(zfd),
        "-e", "ANDROID_SOCKET_usap_pool_secondary=" + std::to_string(ufd),
        "--", "system/bin/app_process32", "-Xzygote", "/system/bin",
        "--zygote", "--socket-name=zygote_secondary", "--enable-lazy-preload"
    };
}

} // namespace svbox
