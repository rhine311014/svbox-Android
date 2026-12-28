/* SPDX-License-Identifier: MIT */
/* Host-side authorization broker for the guest `su` (svbox_su.c).
 *
 * The broker never grants privilege itself: the set-user-ID `su` holds it and
 * only acts on the answer. A client pretending to be `su` therefore gains
 * nothing from an "allow". Callers are identified by SO_PEERCRED's pid plus
 * the container credentials svbox publishes for it, and remembered answers
 * are bound to uid *and* package, as Android reuses uids after an uninstall.
 *
 * Plain POSIX C++ without HarmonyOS dependencies so it can be tested on any
 * Linux host. */
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace svbox_su {

struct BrokerConfig {
    std::string sockPath;         // Host path of the guest's /dev/socket/svbox_su
    std::string mgrSockPath;      // Host path of /dev/socket/svbox_su_mgr; empty disables it
    std::string managerPackage = "org.svbox.rootmanager";
    std::function<std::string()> moduleList; // JSON for the manager's read-only module list
    std::string pidIdsDir;        // <mount-scratch>/.pid_ids
    std::string packagesListPath; // Host path of /data/system/packages.list
    std::string policyPath;       // Remembered answers; outside every guest mount
    int promptTimeoutMs = 30000;
    int denyCooldownMs = 10000;   // No new prompt this soon after "deny once"
};

class SuBroker {
public:
    SuBroker() = default;
    ~SuBroker() { Stop(); }
    SuBroker(const SuBroker&) = delete;
    SuBroker& operator=(const SuBroker&) = delete;

    bool Start(const BrokerConfig& cfg, std::string* error = nullptr);
    void Stop();

    // Prompts waiting for the user; cheap enough for every status poll.
    int PendingCount() const;

    // Text commands from the UI, JSON answers:
    //   state
    //   decide <promptId> <allow|deny> <once|always>
    //   policy <uid> <allow|deny|forget>
    std::string Control(const std::string& command);

private:
    struct Client {
        int fd = -1;
        uint32_t uid = 0;
        uint32_t toUid = 0;
        std::string pkg;
        std::string cmd;
        std::string buf;
        int64_t deadlineMs = 0;
        uint64_t promptId = 0; // Non-zero while waiting for the user
        int decision = -1;     // SVBOX_SU_* once known
    };
    struct Policy {
        std::string pkg;
        bool allow = false;
        int64_t timeS = 0;
    };
    struct MgrClient {
        int fd = -1;
        uint32_t uid = 0;
        std::string buf;
        int64_t deadlineMs = 0;
    };
    struct LogEntry {
        int64_t timeS = 0;
        uint32_t uid = 0;
        std::string pkg;
        std::string cmd;
        bool allow = false;
        std::string reason;
    };

    void Loop();
    void AcceptLocked();
    void AcceptMgrLocked();
    void ReadMgrLocked(MgrClient& c);
    std::string ControlLocked(const std::string& command, bool guestManager);
    void ReadLocked(Client& c);
    void EvaluateLocked(Client& c);
    void DecideLocked(Client& c, bool allow, const char* reason);
    bool PeerUid(int fd, uint32_t& uid) const;
    bool PeerIds(int fd, uint32_t& ruid, uint32_t& euid) const;
    std::vector<std::string> PackagesOf(uint32_t uid) const;
    void LoadPoliciesLocked();
    bool SavePoliciesLocked() const;
    std::string StateJsonLocked() const;
    void Wake() const;

    std::mutex lifeMu_; // Serializes Start/Stop
    mutable std::mutex mu_;
    BrokerConfig cfg_;
    bool running_ = false;
    int listenFd_ = -1;
    int mgrListenFd_ = -1;
    int wakeFd_[2] = { -1, -1 };
    std::thread thread_;
    std::vector<Client> clients_;
    std::vector<MgrClient> mgrClients_;
    std::map<uint32_t, Policy> policies_;
    std::map<uint32_t, int64_t> cooldownUntilMs_;
    std::deque<LogEntry> log_;
    uint64_t nextPromptId_ = 1;
};

} // namespace svbox_su
