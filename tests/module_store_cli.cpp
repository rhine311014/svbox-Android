/* SPDX-License-Identifier: MIT */
/* Drives modules/module_store.cpp for tests/test_modules.py. */
#include "../modules/module_store.h"

#include <cstdio>
#include <iostream>

int main(int argc, char** argv) {
    const std::string base = argc > 1 ? argv[1] : "", verb = argc > 2 ? argv[2] : "", arg = argc > 3 ? argv[3] : "";
    if (verb == "boot") { // boot <layer> [managed keys...]
        const auto log = [](const std::string& s) { std::cout << "log " << s << "\n"; };
        const auto plan = svbox_mod::PrepareBoot(base);
        std::cout << "note " << plan.note << "\n";
        if (plan.zygiskRequested) std::cout << "zygisk requested\n";
        std::set<std::string> managed;
        for (int i = 4; i < argc; ++i) managed.insert(argv[i]);
        std::cout << svbox_mod::Props(plan, managed, log);
        const int placed = svbox_mod::ApplyFiles(plan, arg, log);
        std::cout << "placed " << placed << "\n";
    } else if (verb == "prepare") {
        std::cout << svbox_mod::PrepareScript(base, arg) << "\n";
    } else if (verb == "finish" || verb == "failed") {
        std::cout << svbox_mod::FinishScript(base, arg, verb == "finish") << "\n";
    } else if (verb == "booted") {
        svbox_mod::BootCompleted(base);
    } else {
        std::cout << svbox_mod::Control(base, verb, arg) << "\n";
    }
}
