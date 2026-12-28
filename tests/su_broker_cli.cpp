/* SPDX-License-Identifier: MIT */
/* Test driver for su/su_broker.cpp: one Control() command per stdin line, one
 * JSON answer per stdout line; "pending" prints PendingCount(). */
#include "../su/su_broker.h"

#include <cstdio>
#include <cstdlib>
#include <iostream>

int main(int argc, char** argv) {
    if (argc != 7 && argc != 9) {
        fprintf(stderr, "usage: %s SOCK PID_IDS PACKAGES POLICY PROMPT_MS COOLDOWN_MS [MGR_SOCK MANAGER_PKG]\n", argv[0]);
        return 2;
    }
    svbox_su::BrokerConfig cfg;
    cfg.sockPath = argv[1];
    cfg.pidIdsDir = argv[2];
    cfg.packagesListPath = argv[3];
    cfg.policyPath = argv[4];
    cfg.promptTimeoutMs = atoi(argv[5]);
    cfg.denyCooldownMs = atoi(argv[6]);
    if (argc == 9) {
        cfg.mgrSockPath = argv[7];
        cfg.managerPackage = argv[8];
    }
    svbox_su::SuBroker broker;
    std::string error;
    if (!broker.Start(cfg, &error)) {
        fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    std::cout << "ready" << std::endl;
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line == "pending") std::cout << broker.PendingCount() << std::endl;
        else std::cout << broker.Control(line) << std::endl;
    }
    broker.Stop();
    return 0;
}
