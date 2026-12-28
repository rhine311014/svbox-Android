/* SPDX-License-Identifier: MIT */
/* File/script/property modules for the Android container ("module subset").
 *
 * Reads the common subset of the Magisk module layout: module.prop, system/,
 * system.prop, post-fs-data.sh, service.sh and boot-completed.sh. zygisk/,
 * sepolicy.rule are never used; modules with them, or with native code, start
 * disabled, and so do modules whose customize.sh has not run yet.
 *
 * <dataBase>/modules/ holds the unpacked modules and all state. It is outside
 * every guest mount, so guest root cannot change it. Everything is off until
 * the master switch is on, and is applied to the per-boot injection layer
 * only, so disabling or removing a module is undone by a restart. */
#pragma once

#include <functional>
#include <set>
#include <string>
#include <vector>

namespace svbox_mod {

// Guest directory with the script modules (part of the injection layer).
constexpr const char* kGuestDir = "/svbox_modules";

// Host UI commands; the answer is JSON with "ok".
//   list | inspect <zip> | install <zip> | enable <id> | disable <id> |
//   remove <id> | master on|off | safe on|off | zygisk on|off
std::string Control(const std::string& dataBase, const std::string& verb, const std::string& arg);

struct Module {
    std::string id;
    std::string dir; // host directory
    bool postFsData = false, service = false, bootCompleted = false;
};

struct BootPlan {
    std::vector<Module> modules; // enabled ones in the order they apply; empty when inactive
    std::string note;            // for boot.log
    bool zygiskRequested = false; // after master and safe-mode checks, not a readiness signal
};

// customize.sh runs once, after the user agreed, in a guest process of its own
// that alone sees <dataBase>/modules/.run at kInstallGuestDir:
//   PrepareScript() -> run "sh kInstallGuestDir/run.sh" -> FinishScript().
// FinishScript() treats that directory as hostile (no links, checked names and
// sizes) and replaces the module only when `ok`. Both return "" or an error.
constexpr const char* kInstallGuestDir = "/svbox_install";
std::string ScriptHostDir(const std::string& dataBase);
std::string PrepareScript(const std::string& dataBase, const std::string& id);
std::string FinishScript(const std::string& dataBase, const std::string& id, bool ok);

// Call once per boot. Two boots in a row without BootCompleted() put modules
// into safe mode until the user clears it.
BootPlan PrepareBoot(const std::string& dataBase, bool fullBoot = true);
void BootCompleted(const std::string& dataBase);

using Log = std::function<void(const std::string&)>;

// system.prop lines to append to the override file. A later module wins; keys
// already in `managed` belong to SVBox and are skipped.
std::string Props(const BootPlan& plan, const std::set<std::string>& managed, const Log& log);

// Copies module files into the injection layer. Call last: anything SVBox
// already staged there (or hid with a whiteout) is kept. Returns files placed.
int ApplyFiles(const BootPlan& plan, const std::string& injectLayer, const Log& log);

} // namespace svbox_mod
