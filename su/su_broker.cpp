/* SPDX-License-Identifier: MIT */
#include "su_broker.h"

#include "display_text.h"
#include "su_proto.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <set>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

namespace svbox_su {
namespace {

constexpr size_t kMaxClients = 64;
constexpr size_t kMaxClientsPerUid = 8;
constexpr size_t kMaxMgrClients = 4;
constexpr size_t kMaxMgrLine = 8192;
constexpr size_t kMaxLog = 100;
constexpr int kReadTimeoutMs = 3000;
constexpr uint32_t kUserRange = 100000;
constexpr uint32_t kShellUid = 2000;
constexpr const char* kPolicyHeader = "svbox-su-policy-v1";

int64_t NowMs() {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

int64_t WallS() { return static_cast<int64_t>(time(nullptr)); }

// Only ordinary apps (of any Android user) and the adb shell can be granted
// root. Isolated and other system uids never prompt.
bool Promptable(uint32_t uid) {
    const uint32_t appId = uid % kUserRange;
    return uid == kShellUid || (appId >= 10000 && appId <= 19999);
}

bool ValidPackage(const std::string& s) {
    if (s.empty() || s.size() > 255) return false;
    return std::all_of(s.begin(), s.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '.' || c == '_';
    });
}

std::string ErrorJson(const std::string& what) {
    return "{\"ok\":false,\"error\":" + JsonString(what) + "}";
}

bool ParseU64(const std::string& s, uint64_t& out) {
    if (s.empty() || s.size() > 19) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<uint64_t>(c - '0');
    }
    out = v;
    return true;
}

bool ParseUid(const std::string& s, uint32_t& out) {
    uint64_t v = 0;
    if (!ParseU64(s, v) || v > 0xfffffffeull) return false;
    out = static_cast<uint32_t>(v);
    return true;
}

} // namespace

bool SuBroker::Start(const BrokerConfig& cfg, std::string* error) {
    std::lock_guard<std::mutex> life(lifeMu_);
    auto fail = [&](const std::string& what) {
        if (error) *error = what + ": " + strerror(errno);
        if (listenFd_ >= 0) close(listenFd_);
        if (mgrListenFd_ >= 0) close(mgrListenFd_);
        if (wakeFd_[0] >= 0) close(wakeFd_[0]);
        if (wakeFd_[1] >= 0) close(wakeFd_[1]);
        listenFd_ = mgrListenFd_ = wakeFd_[0] = wakeFd_[1] = -1;
        return false;
    };
    if (thread_.joinable()) {
        errno = EALREADY;
        if (error) *error = "broker already running";
        return false;
    }
    struct sockaddr_un sa = {};
    sa.sun_family = AF_UNIX;
    if (cfg.sockPath.empty() || cfg.sockPath.size() >= sizeof(sa.sun_path)) {
        errno = ENAMETOOLONG;
        return fail("socket path");
    }
    std::memcpy(sa.sun_path, cfg.sockPath.c_str(), cfg.sockPath.size() + 1);
    if (pipe2(wakeFd_, O_CLOEXEC | O_NONBLOCK) != 0) return fail("pipe");
    listenFd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listenFd_ < 0) return fail("socket");
    unlink(cfg.sockPath.c_str());
    if (bind(listenFd_, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) != 0) return fail("bind");
    // Container root only: `su` connects with effective uid 0.
    if (chmod(cfg.sockPath.c_str(), 0600) != 0) return fail("chmod");
    if (listen(listenFd_, 16) != 0) return fail("listen");
    if (!cfg.mgrSockPath.empty()) {
        if (cfg.mgrSockPath.size() >= sizeof(sa.sun_path) || !ValidPackage(cfg.managerPackage)) {
            errno = ENAMETOOLONG;
            return fail("manager socket path");
        }
        std::memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        std::memcpy(sa.sun_path, cfg.mgrSockPath.c_str(), cfg.mgrSockPath.size() + 1);
        mgrListenFd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (mgrListenFd_ < 0) return fail("manager socket");
        unlink(cfg.mgrSockPath.c_str());
        if (bind(mgrListenFd_, reinterpret_cast<struct sockaddr*>(&sa), sizeof(sa)) != 0)
            return fail("manager bind");
        // The manager runs as an ordinary app uid; identity is checked from
        // peer credentials and packages.list on accept, not file mode.
        if (chmod(cfg.mgrSockPath.c_str(), 0666) != 0) return fail("manager chmod");
        if (listen(mgrListenFd_, 4) != 0) return fail("manager listen");
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        cfg_ = cfg;
        clients_.clear();
        mgrClients_.clear();
        cooldownUntilMs_.clear();
        log_.clear();
        LoadPoliciesLocked();
        running_ = true;
    }
    thread_ = std::thread(&SuBroker::Loop, this);
    return true;
}

void SuBroker::Stop() {
    std::lock_guard<std::mutex> life(lifeMu_);
    if (!thread_.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        running_ = false;
        Wake();
    }
    thread_.join();
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& c : clients_) close(c.fd); // EOF: `su` denies
    clients_.clear();
    for (auto& c : mgrClients_) close(c.fd);
    mgrClients_.clear();
    close(listenFd_);
    if (mgrListenFd_ >= 0) close(mgrListenFd_);
    close(wakeFd_[0]);
    close(wakeFd_[1]);
    listenFd_ = mgrListenFd_ = wakeFd_[0] = wakeFd_[1] = -1;
    unlink(cfg_.sockPath.c_str());
    if (!cfg_.mgrSockPath.empty()) unlink(cfg_.mgrSockPath.c_str());
}

void SuBroker::Wake() const {
    if (wakeFd_[1] >= 0) (void)!write(wakeFd_[1], "x", 1);
}

void SuBroker::Loop() {
    for (;;) {
        std::vector<struct pollfd> pfds;
        int timeout = -1;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!running_) return;
            pfds.push_back({ listenFd_, POLLIN, 0 });
            pfds.push_back({ wakeFd_[0], POLLIN, 0 });
            pfds.push_back({ mgrListenFd_, POLLIN, 0 });
            const int64_t now = NowMs();
            for (const auto& c : clients_) {
                pfds.push_back({ c.fd, POLLIN, 0 });
                const int64_t left = std::max<int64_t>(0, c.deadlineMs - now);
                if (timeout < 0 || left < timeout) timeout = static_cast<int>(left);
            }
            for (const auto& c : mgrClients_) {
                pfds.push_back({ c.fd, POLLIN, 0 });
                const int64_t left = std::max<int64_t>(0, c.deadlineMs - now);
                if (timeout < 0 || left < timeout) timeout = static_cast<int>(left);
            }
        }
        const int ready = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), timeout);
        if (ready < 0 && errno != EINTR) usleep(100000);

        std::lock_guard<std::mutex> lk(mu_);
        if (!running_) return;
        if (ready > 0) {
            char sink[64];
            if (pfds[1].revents) while (read(wakeFd_[0], sink, sizeof(sink)) > 0) {}
            // Only this thread adds or removes clients, so the indexes still
            // match the poll set.
            const size_t suCount = clients_.size();
            for (size_t i = 0; i < suCount; ++i) {
                if (pfds[i + 3].revents) ReadLocked(clients_[i]);
            }
            for (size_t i = 0; i < mgrClients_.size(); ++i) {
                if (pfds[3 + suCount + i].revents) ReadMgrLocked(mgrClients_[i]);
            }
            if (pfds[0].revents & POLLIN) AcceptLocked();
            if (mgrListenFd_ >= 0 && (pfds[2].revents & POLLIN)) AcceptMgrLocked();
        }
        const int64_t now = NowMs();
        for (auto& c : clients_) {
            if (c.fd < 0 || c.decision >= 0 || now < c.deadlineMs) continue;
            if (c.promptId) cooldownUntilMs_[c.uid] = now + cfg_.denyCooldownMs;
            DecideLocked(c, false, c.promptId ? "timeout" : "protocol");
        }
        for (auto& c : clients_) {
            if (c.fd < 0 || c.decision < 0) continue;
            const struct sv_su_reply reply = { SVBOX_SU_MAGIC, static_cast<uint32_t>(c.decision) };
            (void)send(c.fd, &reply, sizeof(reply), MSG_NOSIGNAL | MSG_DONTWAIT);
            close(c.fd);
            c.fd = -1;
        }
        clients_.erase(std::remove_if(clients_.begin(), clients_.end(),
                                      [](const Client& c) { return c.fd < 0; }),
                       clients_.end());
        for (auto& c : mgrClients_) {
            if (c.fd >= 0 && now >= c.deadlineMs) { close(c.fd); c.fd = -1; }
        }
        mgrClients_.erase(std::remove_if(mgrClients_.begin(), mgrClients_.end(),
                                         [](const MgrClient& c) { return c.fd < 0; }),
                          mgrClients_.end());
    }
}

int SuBroker::PendingCount() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::set<uint64_t> ids;
    for (const auto& c : clients_) {
        if (c.fd >= 0 && c.promptId && c.decision < 0) ids.insert(c.promptId);
    }
    return static_cast<int>(ids.size());
}

// The caller's container uid. svbox publishes {r,e,s,fs uid, r,e,s,fs gid}
// for each process; the set-user-ID `su` shows the app as real and root as
// effective uid. Anything else is not `su`.
bool SuBroker::PeerIds(int fd, uint32_t& ruid, uint32_t& euid) const {
    struct ucred cred = {};
    socklen_t len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || cred.pid <= 0) return false;
    if (cred.uid != getuid()) return false;
    const std::string path = cfg_.pidIdsDir + "/" + std::to_string(cred.pid);
    const int f = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (f < 0) return false;
    uint32_t ids[8] = {};
    const ssize_t n = read(f, ids, sizeof(ids));
    close(f);
    if (n != static_cast<ssize_t>(sizeof(ids))) return false;
    ruid = ids[0];
    euid = ids[1];
    return true;
}

bool SuBroker::PeerUid(int fd, uint32_t& uid) const {
    uint32_t euid = 0;
    return PeerIds(fd, uid, euid) && euid == 0;
}

void SuBroker::AcceptMgrLocked() {
    for (;;) {
        const int fd = accept4(mgrListenFd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) return;
        uint32_t ruid = 0, euid = 0;
        const auto pkgs = PeerIds(fd, ruid, euid) ? PackagesOf(ruid) : std::vector<std::string>{};
        // Only the preinstalled manager in the primary user may manage
        // policies, and only as itself: a set-user-ID helper must not lend
        // it another identity.
        const bool ok = ruid == euid && ruid < kUserRange && Promptable(ruid) &&
                        std::find(pkgs.begin(), pkgs.end(), cfg_.managerPackage) != pkgs.end() &&
                        mgrClients_.size() < kMaxMgrClients;
        if (!ok) { close(fd); continue; }
        MgrClient c;
        c.fd = fd;
        c.uid = ruid;
        c.deadlineMs = NowMs() + kReadTimeoutMs;
        mgrClients_.push_back(std::move(c));
    }
}

void SuBroker::ReadMgrLocked(MgrClient& c) {
    if (c.fd < 0) return;
    char buf[4096];
    const ssize_t n = recv(c.fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
    if (n <= 0) { close(c.fd); c.fd = -1; return; }
    c.buf.append(buf, static_cast<size_t>(n));
    c.deadlineMs = NowMs() + kReadTimeoutMs;
    for (;;) {
        const size_t nl = c.buf.find('\n');
        if (nl == std::string::npos) {
            if (c.buf.size() > kMaxMgrLine) { close(c.fd); c.fd = -1; }
            return;
        }
        std::string line = c.buf.substr(0, nl);
        c.buf.erase(0, nl + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string answer = ControlLocked(line, true) + "\n";
        size_t done = 0;
        while (done < answer.size()) {
            const ssize_t sent = send(c.fd, answer.data() + done, answer.size() - done,
                                      MSG_NOSIGNAL | MSG_DONTWAIT);
            if (sent < 0 && errno == EINTR) continue;
            if (sent <= 0) { close(c.fd); c.fd = -1; return; }
            done += static_cast<size_t>(sent);
        }
    }
}

void SuBroker::AcceptLocked() {
    for (;;) {
        const int fd = accept4(listenFd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) return;
        Client c;
        c.fd = fd;
        if (clients_.size() >= kMaxClients || !PeerUid(fd, c.uid)) { close(fd); continue; }
        const auto same = std::count_if(clients_.begin(), clients_.end(), [&](const Client& o) {
            return o.fd >= 0 && o.uid == c.uid;
        });
        if (static_cast<size_t>(same) >= kMaxClientsPerUid) { close(fd); continue; }
        c.deadlineMs = NowMs() + kReadTimeoutMs;
        clients_.push_back(std::move(c));
    }
}

void SuBroker::ReadLocked(Client& c) {
    if (c.fd < 0 || c.decision >= 0) return;
    char buf[sizeof(struct sv_su_request)];
    const ssize_t n = recv(c.fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
    if (n <= 0) { // `su` was killed or gave up: withdraw its prompt
        close(c.fd);
        c.fd = -1;
        return;
    }
    if (c.promptId) return; // Nothing more is expected
    c.buf.append(buf, static_cast<size_t>(n));
    if (c.buf.size() < sizeof(struct sv_su_request)) return;
    struct sv_su_request req;
    std::memcpy(&req, c.buf.data(), sizeof(req));
    c.buf.clear();
    if (req.magic != SVBOX_SU_MAGIC || req.version != SVBOX_SU_VERSION || req.cmd_len > SVBOX_SU_CMD_MAX) {
        DecideLocked(c, false, "protocol");
        return;
    }
    c.toUid = req.to_uid;
    c.cmd = DisplayText(std::string(req.cmd, req.cmd_len));
    EvaluateLocked(c);
}

void SuBroker::EvaluateLocked(Client& c) {
    if (c.uid == 0) { DecideLocked(c, true, "root"); return; }
    if (!Promptable(c.uid)) { DecideLocked(c, false, "unsupported-uid"); return; }

    const auto pkgs = PackagesOf(c.uid);
    if (!pkgs.empty()) c.pkg = pkgs.front();
    const auto it = policies_.find(c.uid);
    if (it != policies_.end()) {
        if (std::find(pkgs.begin(), pkgs.end(), it->second.pkg) != pkgs.end()) {
            c.pkg = it->second.pkg;
            DecideLocked(c, it->second.allow, "policy");
            return;
        }
        // The uid now belongs to another app; its answer must not carry over.
        // An unreadable package list proves nothing, so then only ask again.
        if (!pkgs.empty()) {
            policies_.erase(it);
            (void)SavePoliciesLocked();
        }
    }
    const int64_t now = NowMs();
    const auto cd = cooldownUntilMs_.find(c.uid);
    if (cd != cooldownUntilMs_.end()) {
        if (now < cd->second) { DecideLocked(c, false, "cooldown"); return; }
        cooldownUntilMs_.erase(cd);
    }
    // One prompt per app: later requests wait for the same answer.
    for (const auto& o : clients_) {
        if (o.fd >= 0 && o.promptId && o.decision < 0 && o.uid == c.uid) {
            c.promptId = o.promptId;
            c.deadlineMs = o.deadlineMs;
            return;
        }
    }
    c.promptId = nextPromptId_++;
    c.deadlineMs = now + cfg_.promptTimeoutMs;
}

void SuBroker::DecideLocked(Client& c, bool allow, const char* reason) {
    c.decision = allow ? SVBOX_SU_ALLOW : SVBOX_SU_DENY;
    log_.push_back({ WallS(), c.uid, c.pkg, c.cmd, allow, reason });
    if (log_.size() > kMaxLog) log_.pop_front();
}

// Packages sharing this uid, from PackageManager's "<pkg> <appId> ..." list.
std::vector<std::string> SuBroker::PackagesOf(uint32_t uid) const {
    if (uid == kShellUid) return { "com.android.shell" };
    std::vector<std::string> out;
    std::ifstream in(cfg_.packagesListPath);
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string pkg, idText;
        uint32_t id = 0;
        if (!(ls >> pkg >> idText) || !ValidPackage(pkg) || !ParseUid(idText, id)) continue;
        if (id % kUserRange == uid % kUserRange) out.push_back(pkg);
    }
    std::sort(out.begin(), out.end());
    return out;
}

void SuBroker::LoadPoliciesLocked() {
    policies_.clear();
    std::ifstream in(cfg_.policyPath);
    std::string line;
    if (!std::getline(in, line) || line != kPolicyHeader) return;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string uidText, pkg, action, timeText;
        uint32_t uid = 0;
        uint64_t when = 0;
        if (!(ls >> uidText >> pkg >> action >> timeText) || !ParseUid(uidText, uid) ||
            !Promptable(uid) || !ValidPackage(pkg) || !ParseU64(timeText, when) ||
            (action != "allow" && action != "deny"))
            continue;
        policies_[uid] = { pkg, action == "allow", static_cast<int64_t>(when) };
    }
}

bool SuBroker::SavePoliciesLocked() const {
    std::string text = std::string(kPolicyHeader) + "\n";
    for (const auto& kv : policies_) {
        text += std::to_string(kv.first) + "\t" + kv.second.pkg + "\t" +
                (kv.second.allow ? "allow" : "deny") + "\t" + std::to_string(kv.second.timeS) + "\n";
    }
    const std::string tmp = cfg_.policyPath + ".tmp";
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool ok = true;
    for (size_t done = 0; ok && done < text.size();) {
        const ssize_t n = write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR) continue;
        ok = n > 0;
        if (ok) done += static_cast<size_t>(n);
    }
    ok = ok && fsync(fd) == 0;
    ok = close(fd) == 0 && ok;
    ok = ok && rename(tmp.c_str(), cfg_.policyPath.c_str()) == 0;
    if (!ok) unlink(tmp.c_str());
    return ok;
}

std::string SuBroker::StateJsonLocked() const {
    std::ostringstream o;
    o << "{\"ok\":true,\"pending\":[";
    bool first = true;
    std::set<uint64_t> seen;
    for (const auto& c : clients_) {
        if (c.fd < 0 || !c.promptId || c.decision >= 0 || !seen.insert(c.promptId).second) continue;
        o << (first ? "" : ",") << "{\"id\":" << c.promptId << ",\"uid\":" << c.uid
          << ",\"toUid\":" << c.toUid << ",\"pkg\":" << JsonString(c.pkg)
          << ",\"cmd\":" << JsonString(c.cmd) << "}";
        first = false;
    }
    o << "],\"policies\":[";
    first = true;
    for (const auto& kv : policies_) {
        o << (first ? "" : ",") << "{\"uid\":" << kv.first << ",\"pkg\":" << JsonString(kv.second.pkg)
          << ",\"allow\":" << (kv.second.allow ? "true" : "false") << ",\"time\":" << kv.second.timeS << "}";
        first = false;
    }
    o << "],\"log\":[";
    first = true;
    for (auto it = log_.rbegin(); it != log_.rend(); ++it) { // Newest first
        o << (first ? "" : ",") << "{\"time\":" << it->timeS << ",\"uid\":" << it->uid
          << ",\"pkg\":" << JsonString(it->pkg) << ",\"cmd\":" << JsonString(it->cmd)
          << ",\"allow\":" << (it->allow ? "true" : "false")
          << ",\"reason\":" << JsonString(it->reason) << "}";
        first = false;
    }
    o << "]}";
    return o.str();
}

std::string SuBroker::Control(const std::string& command) {
    std::lock_guard<std::mutex> lk(mu_);
    return ControlLocked(command, false);
}

std::string SuBroker::ControlLocked(const std::string& command, bool guestManager) {
    std::istringstream in(command);
    std::string verb, a, b, c, extra;
    in >> verb >> a >> b >> c >> extra;
    if (!running_) return ErrorJson("not running");
    // The guest manager may inspect and change remembered policies, but
    // approving a live prompt stays with the host UI.
    if (guestManager && verb != "state" && verb != "policy" && verb != "modules") return ErrorJson("forbidden");
    if (verb == "state" && a.empty()) return StateJsonLocked();

    // Read-only: modules are installed and switched in the host UI.
    if (verb == "modules" && a.empty())
        return cfg_.moduleList ? cfg_.moduleList() : ErrorJson("unavailable");

    if (verb == "decide" && extra.empty()) {
        uint64_t id = 0;
        if (!ParseU64(a, id) || id == 0 || (b != "allow" && b != "deny") || (c != "once" && c != "always"))
            return ErrorJson("bad arguments");
        const bool allow = b == "allow";
        bool found = false, remembered = false;
        for (auto& cl : clients_) {
            if (cl.fd < 0 || cl.promptId != id || cl.decision >= 0) continue;
            if (!found) {
                found = true;
                // The prompt named cl.pkg; remember the answer for exactly
                // that. Without a package it could outlive the app.
                if (c == "always" && !cl.pkg.empty()) {
                    policies_[cl.uid] = { cl.pkg, allow, WallS() };
                    remembered = SavePoliciesLocked();
                } else if (!allow) {
                    cooldownUntilMs_[cl.uid] = NowMs() + cfg_.denyCooldownMs;
                }
            }
            DecideLocked(cl, allow, "user");
        }
        if (!found) return ErrorJson("expired");
        Wake();
        return std::string("{\"ok\":true,\"remembered\":") + (remembered ? "true" : "false") + "}";
    }

    if (verb == "policy" && c.empty()) {
        uint32_t uid = 0;
        if (!ParseUid(a, uid) || (b != "allow" && b != "deny" && b != "forget")) return ErrorJson("bad arguments");
        const auto it = policies_.find(uid);
        if (it == policies_.end()) return ErrorJson("no such policy");
        if (b == "forget") policies_.erase(it);
        else { it->second.allow = b == "allow"; it->second.timeS = WallS(); }
        if (!SavePoliciesLocked()) return ErrorJson("cannot save");
        return "{\"ok\":true}";
    }
    return ErrorJson("unknown command");
}

} // namespace svbox_su
