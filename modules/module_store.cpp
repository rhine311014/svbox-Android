/* SPDX-License-Identifier: MIT */
#include "module_store.h"

#include "../su/display_text.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

namespace svbox_mod {
namespace {

using svbox_su::DisplayText;
using svbox_su::JsonString;

constexpr uint64_t kMaxZipBytes = 256ull << 20;
constexpr uint64_t kMaxTotalBytes = 512ull << 20;
constexpr size_t kMaxEntries = 4000;
constexpr uint64_t kMaxDirBytes = 8ull << 20;
constexpr size_t kMaxTextFile = 64 * 1024;
constexpr int kMaxFailedBoots = 2;
constexpr const char* kStateHeader = "svbox-modules-v1";

std::mutex gMu; // Control() may run on several worker threads

// The UI and the device's own process both change the repository.
class RepoLock {
public:
    explicit RepoLock(const std::string& repo) : lk_(gMu) {
        fd_ = open((repo + "/.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        while (fd_ >= 0 && flock(fd_, LOCK_EX) != 0 && errno == EINTR) {}
    }
    ~RepoLock() { if (fd_ >= 0) close(fd_); }

private:
    std::lock_guard<std::mutex> lk_;
    int fd_ = -1;
};

std::string ErrorJson(const std::string& what) {
    return "{\"ok\":false,\"error\":" + JsonString(what) + "}";
}

bool StartsWith(const std::string& s, const std::string& p) { return s.compare(0, p.size(), p) == 0; }
bool EndsWith(const std::string& s, const std::string& p) {
    return s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0;
}

bool IsFile(const std::string& p) {
    struct stat st = {};
    return lstat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}
bool Exists(const std::string& p) {
    struct stat st = {};
    return lstat(p.c_str(), &st) == 0;
}

bool MakeDirs(const std::string& path) {
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i != path.size() && path[i] != '/') continue;
        mkdir(path.substr(0, i).c_str(), 0755);
    }
    struct stat st = {};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

void RemoveTree(const std::string& path) {
    struct stat st = {};
    if (lstat(path.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        if (DIR* d = opendir(path.c_str())) {
            while (struct dirent* e = readdir(d)) {
                if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) RemoveTree(path + "/" + e->d_name);
            }
            closedir(d);
        }
        rmdir(path.c_str());
    } else {
        unlink(path.c_str());
    }
}

bool WriteAll(int fd, const uint8_t* p, size_t n) {
    while (n) {
        const ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= static_cast<size_t>(w);
    }
    return true;
}

bool ReadAt(int fd, void* buf, size_t n, uint64_t off) {
    auto* p = static_cast<uint8_t*>(buf);
    while (n) {
        const ssize_t r = pread(fd, p, n, static_cast<off_t>(off));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        p += r;
        off += static_cast<uint64_t>(r);
        n -= static_cast<size_t>(r);
    }
    return true;
}

std::string ReadText(const std::string& path) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return "";
    std::string out(kMaxTextFile, '\0');
    size_t n = 0;
    ssize_t r = 0;
    while (n < out.size() && (r = read(fd, &out[n], out.size() - n)) > 0) n += static_cast<size_t>(r);
    close(fd);
    out.resize(n);
    return out;
}

bool WriteText(const std::string& path, const std::string& text) {
    const std::string tmp = path + ".tmp";
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    bool ok = WriteAll(fd, reinterpret_cast<const uint8_t*>(text.data()), text.size()) && fsync(fd) == 0;
    ok = close(fd) == 0 && ok;
    ok = ok && rename(tmp.c_str(), path.c_str()) == 0;
    if (!ok) unlink(tmp.c_str());
    return ok;
}

bool CopyFile(const std::string& src, const std::string& dst, mode_t mode) {
    const int in = open(src.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (in < 0) return false;
    const int out = open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, mode);
    bool ok = out >= 0;
    uint8_t buf[65536];
    while (ok) {
        const ssize_t r = read(in, buf, sizeof(buf));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { ok = r == 0; break; }
        ok = WriteAll(out, buf, static_cast<size_t>(r));
    }
    close(in);
    if (out >= 0) {
        ok = fchmod(out, mode) == 0 && ok;
        ok = close(out) == 0 && ok;
        if (!ok) unlink(dst.c_str());
    }
    return ok;
}

// ------------------------------------------------------------------- zip

struct Entry {
    std::string name;
    bool dir = false;
    uint16_t method = 0;
    uint32_t crc = 0;
    uint64_t comp = 0, size = 0, offset = 0;
};

uint32_t U16(const uint8_t* p) { return p[0] | static_cast<uint32_t>(p[1]) << 8; }
uint32_t U32(const uint8_t* p) { return U16(p) | U16(p + 2) << 16; }

// Relative, normalized, printable, and free of the overlay's ".wh." names.
bool SafeName(const std::string& n) {
    if (n.empty() || n.size() > 1024) return false;
    for (unsigned char c : n) if (c < 0x20 || c == 0x7f || c == '\\') return false;
    size_t start = 0;
    for (;;) {
        const size_t slash = n.find('/', start);
        const std::string seg = n.substr(start, slash == std::string::npos ? slash : slash - start);
        if (seg.empty() || seg == "." || seg == ".." || seg.size() > 255 || StartsWith(seg, ".wh.")) return false;
        if (slash == std::string::npos) return true;
        start = slash + 1;
    }
}

class Zip {
public:
    ~Zip() { if (fd_ >= 0) close(fd_); }

    std::string Open(const std::string& path) { // "" or an error
        fd_ = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        struct stat st = {};
        if (fd_ < 0 || fstat(fd_, &st) != 0 || !S_ISREG(st.st_mode)) return "cannot open file";
        fileSize_ = static_cast<uint64_t>(st.st_size);
        if (fileSize_ < 22) return "not a zip file";
        if (fileSize_ > kMaxZipBytes) return "file too large";
        std::vector<uint8_t> tail(static_cast<size_t>(std::min<uint64_t>(fileSize_, 65557)));
        const uint64_t tailOff = fileSize_ - tail.size();
        if (!ReadAt(fd_, tail.data(), tail.size(), tailOff)) return "cannot read file";
        size_t e = tail.size() - 22;
        while (U32(&tail[e]) != 0x06054b50u) {
            if (e-- == 0) return "not a zip file";
        }
        const size_t count = U16(&tail[e + 10]);
        const uint64_t cdSize = U32(&tail[e + 12]), cdOff = U32(&tail[e + 16]);
        if (count == 0 || count > kMaxEntries) return "too many files";
        if (cdSize > kMaxDirBytes || cdOff + cdSize > tailOff + e) return "damaged zip file";
        std::vector<uint8_t> cd(static_cast<size_t>(cdSize));
        if (!ReadAt(fd_, cd.data(), cd.size(), cdOff)) return "cannot read file";

        uint64_t total = 0;
        size_t p = 0;
        std::set<std::string> files, dirs;
        for (size_t i = 0; i < count; ++i) {
            if (p + 46 > cd.size() || U32(&cd[p]) != 0x02014b50u) return "damaged zip file";
            const uint8_t* h = &cd[p];
            const size_t nameLen = U16(h + 28), next = 46 + nameLen + U16(h + 30) + U16(h + 32);
            if (p + next > cd.size()) return "damaged zip file";
            Entry n;
            n.name.assign(reinterpret_cast<const char*>(h + 46), nameLen);
            n.method = static_cast<uint16_t>(U16(h + 10));
            n.crc = U32(h + 16);
            n.comp = U32(h + 20);
            n.size = U32(h + 24);
            n.offset = U32(h + 42);
            p += next;
            if (!n.name.empty() && n.name.back() == '/') { n.dir = true; n.name.pop_back(); }
            if (!SafeName(n.name)) return "unsafe file name";
            const uint32_t type = (U32(h + 38) >> 16) & S_IFMT; // 0 when not made on Unix
            if (h[5] == 3 && type != 0 && type != S_IFREG && type != S_IFDIR) return "links are not allowed";
            if (U16(h + 8) & 1) return "encrypted zip";
            if (n.method != 0 && n.method != 8) return "unsupported compression";
            if (!n.dir) {
                total += n.size;
                if (total > kMaxTotalBytes) return "contents too large";
                if (!files.insert(n.name).second) return "duplicate file";
            } else {
                dirs.insert(n.name);
            }
            for (size_t s = n.name.find('/'); s != std::string::npos; s = n.name.find('/', s + 1))
                dirs.insert(n.name.substr(0, s));
            entries.push_back(std::move(n));
        }
        for (const auto& f : files) if (dirs.count(f)) return "duplicate file";
        return "";
    }

    // Streams an entry; checks its declared size and CRC.
    bool Read(const Entry& e, const std::function<bool(const uint8_t*, size_t)>& sink) const {
        uint8_t h[30];
        if (e.offset + 30 > fileSize_ || !ReadAt(fd_, h, sizeof(h), e.offset) || U32(h) != 0x04034b50u) return false;
        uint64_t off = e.offset + 30 + U16(h + 26) + U16(h + 28), left = e.comp, made = 0;
        if (off + left > fileSize_ || (e.method == 0 && e.comp != e.size)) return false;
        z_stream z = {};
        if (e.method == 8 && inflateInit2(&z, -MAX_WBITS) != Z_OK) return false;
        uLong crc = crc32(0, nullptr, 0);
        auto give = [&](const uint8_t* p, size_t n) {
            made += n;
            if (made > e.size) return false;
            crc = crc32(crc, p, static_cast<uInt>(n));
            return n == 0 || sink(p, n);
        };
        bool ok = true, end = e.method == 0;
        uint8_t in[32768], out[65536];
        while (ok && left) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(left, sizeof(in)));
            ok = ReadAt(fd_, in, n, off);
            off += n;
            left -= n;
            if (!ok) break;
            if (e.method == 0) { ok = give(in, n); continue; }
            z.next_in = in;
            z.avail_in = static_cast<uInt>(n);
            do {
                z.next_out = out;
                z.avail_out = sizeof(out);
                const int rc = inflate(&z, Z_NO_FLUSH);
                end = rc == Z_STREAM_END;
                ok = (rc == Z_OK || end || rc == Z_BUF_ERROR) && give(out, sizeof(out) - z.avail_out);
            } while (ok && !end && z.avail_out == 0);
            if (end) break;
        }
        if (e.method == 8) inflateEnd(&z);
        return ok && end && made == e.size && static_cast<uint32_t>(crc) == e.crc;
    }

    std::vector<Entry> entries;

private:
    int fd_ = -1;
    uint64_t fileSize_ = 0;
};

// --------------------------------------------------------- module metadata

bool ValidId(const std::string& s) {
    if (s.size() < 2 || s.size() > 64) return false;
    const auto alpha = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    if (!alpha(s[0])) return false;
    return std::all_of(s.begin(), s.end(), [&](char c) {
        return alpha(c) || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    });
}

std::vector<std::pair<std::string, std::string>> ParseProps(const std::string& text) {
    std::vector<std::pair<std::string, std::string>> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const size_t a = line.find_first_not_of(" \t");
        const size_t eq = line.find('=');
        if (a == std::string::npos || line[a] == '#' || eq == std::string::npos || eq <= a) continue;
        std::string k = line.substr(a, eq - a), v = line.substr(eq + 1);
        while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
        k.erase(k.find_last_not_of(" \t") + 1);
        out.emplace_back(std::move(k), std::move(v));
    }
    return out;
}

struct Info {
    std::string id, name, version, author, description;
};

Info ParseInfo(const std::string& text) {
    Info i;
    for (const auto& kv : ParseProps(text)) {
        if (kv.first == "id") i.id = kv.second;
        else if (kv.first == "name") i.name = DisplayText(kv.second, 60);
        else if (kv.first == "version") i.version = DisplayText(kv.second, 30);
        else if (kv.first == "author") i.author = DisplayText(kv.second, 60);
        else if (kv.first == "description") i.description = DisplayText(kv.second, 200);
    }
    if (i.name.empty()) i.name = i.id;
    return i;
}

std::string InfoJson(const Info& i) {
    return "\"id\":" + JsonString(i.id) + ",\"name\":" + JsonString(i.name) + ",\"version\":" + JsonString(i.version) +
           ",\"author\":" + JsonString(i.author) + ",\"description\":" + JsonString(i.description);
}

// What the module contains, for the user's decision. "risky" flags keep it
// disabled after installation because part of it will not work.
std::set<std::string> Flags(const std::vector<std::string>& files) {
    std::set<std::string> f;
    for (const auto& n : files) {
        if (n == "post-fs-data.sh" || n == "service.sh" || n == "boot-completed.sh") f.insert("scripts");
        else if (n == "system.prop") f.insert("props");
        else if (n == "customize.sh") f.insert("customize");
        else if (n == "sepolicy.rule") f.insert("sepolicy");
        else if (StartsWith(n, "zygisk/")) {
            f.insert("zygisk");
            // Only the names declared in the package. No ELF is executed or trusted.
            if (n == "zygisk/arm64-v8a.so") f.insert("zygisk_arm64");
            if (n == "zygisk/armeabi-v7a.so") f.insert("zygisk_arm32");
        } else if (StartsWith(n, "system/product/") || StartsWith(n, "system/system_ext/")) f.insert("product");
        else if (StartsWith(n, "system/")) {
            f.insert("files");
            if (EndsWith(n, ".so") || n.find("/bin/") != std::string::npos || n.find("/xbin/") != std::string::npos)
                f.insert("native");
        }
    }
    return f;
}

bool Risky(const std::set<std::string>& f) {
    for (const char* r : { "customize", "sepolicy", "zygisk", "product", "native" }) if (f.count(r)) return true;
    return false;
}

std::string FlagsJson(const std::set<std::string>& f) {
    std::string o = "[";
    for (const auto& s : f) o += (o.size() > 1 ? ",\"" : "\"") + s + "\"";
    return o + "]";
}

std::vector<std::string> TreeFiles(const std::string& root, const std::string& rel = "") {
    std::vector<std::string> out;
    const std::string dir = rel.empty() ? root : root + "/" + rel;
    if (DIR* d = opendir(dir.c_str())) {
        while (struct dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n == "." || n == "..") continue;
            const std::string r = rel.empty() ? n : rel + "/" + n;
            struct stat st = {};
            if (lstat((root + "/" + r).c_str(), &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) {
                auto sub = TreeFiles(root, r);
                out.insert(out.end(), sub.begin(), sub.end());
            } else if (S_ISREG(st.st_mode)) {
                out.push_back(r);
            }
        }
        closedir(d);
    }
    std::sort(out.begin(), out.end());
    return out;
}

// Copies a tree the guest could write. Every level is opened relative to its
// parent without following links, so nothing outside `src` is ever read.
struct Collect {
    size_t entries = 0;
    uint64_t bytes = 0;
    std::string error;

    void Run(int src, const std::string& dst, const std::string& rel) { // closes src
        DIR* d = fdopendir(src);
        if (!d) { close(src); error = "cannot read result"; return; }
        while (struct dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n == "." || n == "..") continue;
            const std::string r = rel.empty() ? n : rel + "/" + n;
            struct stat st = {};
            if (++entries > kMaxEntries) error = "too many files";
            else if (!SafeName(r)) error = "unsafe file name";
            else if (fstatat(dirfd(d), n.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) error = "cannot read result";
            else if (S_ISDIR(st.st_mode)) {
                const int fd = openat(dirfd(d), n.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (fd < 0 || !MakeDirs(dst + "/" + r)) { if (fd >= 0) close(fd); error = "cannot read result"; }
                else Run(fd, dst, r);
            } else if (S_ISREG(st.st_mode)) {
                File(dirfd(d), n, dst + "/" + r);
            } else {
                error = "links are not allowed";
            }
            if (!error.empty()) break;
        }
        closedir(d);
    }

private:
    void File(int dir, const std::string& name, const std::string& dst) {
        const int in = openat(dir, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        const int out = in < 0 ? -1 : open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        struct stat st = {};
        bool ok = out >= 0 && fstat(in, &st) == 0 && S_ISREG(st.st_mode);
        uint8_t buf[65536];
        while (ok) {
            const ssize_t r = read(in, buf, sizeof(buf));
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) { ok = r == 0; break; }
            bytes += static_cast<uint64_t>(r);
            if (bytes > kMaxTotalBytes) { error = "contents too large"; break; }
            ok = WriteAll(out, buf, static_cast<size_t>(r));
        }
        if (in >= 0) close(in);
        if (out >= 0) ok = close(out) == 0 && ok;
        if (!ok && error.empty()) error = "cannot read result";
    }
};

// Install environment for customize.sh. MAGISK_VER_CODE states the module
// format that is understood (v20.4, before Zygisk), not that Magisk is here.
constexpr const char* kRunner = R"SH(umask 022
export MODPATH=/svbox_install/mod TMPDIR=/svbox_install/tmp ZIPFILE=/svbox_install/module.zip
export BOOTMODE=true ARCH=arm64 ABI=arm64-v8a IS64BIT=true ARM=false ARM64=true X86=false X64=false
export MAGISK_VER=SVBox MAGISK_VER_CODE=20400 SVBOX_MODULES=1
API=$(getprop ro.build.version.sdk); export API
REPLACE=
ui_print() { echo "$1"; }
abort() { ui_print "$1"; exit 1; }
set_perm() { chown "$2:$3" "$1" && chmod "$4" "$1"; }
set_perm_recursive() {
  find "$1" -type d 2>/dev/null | while read -r p; do set_perm "$p" "$2" "$3" "$4"; done
  find "$1" -type f 2>/dev/null | while read -r p; do set_perm "$p" "$2" "$3" "$5"; done
}
mktouch() { mkdir -p "${1%/*}" 2>/dev/null; if [ -z "$2" ]; then : > "$1"; else echo "$2" > "$1"; fi; }
grep_prop() { k=$1; shift; [ $# -eq 0 ] && set -- /system/build.prop; sed -n "s/^$k=//p" "$@" 2>/dev/null | head -n 1; }
cd "$TMPDIR" || exit 1
. "$MODPATH/customize.sh"
for t in $REPLACE; do mktouch "$MODPATH$t/.replace"; done
exit 0
)SH";

// ------------------------------------------------------------------ state

std::string Repo(const std::string& dataBase) { return dataBase + "/modules"; }

struct State {
    bool master = false, safe = false, zygisk = false;
    std::map<std::string, bool> modules; // id -> enabled, in the order they apply
};

State Load(const std::string& dataBase) {
    State s;
    std::ifstream in(Repo(dataBase) + "/state.tsv");
    std::string line;
    if (!std::getline(in, line) || line != kStateHeader) return s;
    while (std::getline(in, line)) {
        std::istringstream f(line);
        std::string kind, a, b;
        std::getline(f, kind, '\t');
        std::getline(f, a, '\t');
        std::getline(f, b, '\t');
        if (kind == "master") s.master = a == "1";
        else if (kind == "safe") s.safe = a == "1";
        else if (kind == "zygisk") s.zygisk = a == "1";
        else if (kind == "mod" && ValidId(a) && IsFile(Repo(dataBase) + "/" + a + "/module.prop")) s.modules[a] = b == "1";
    }
    return s;
}

bool Save(const std::string& dataBase, const State& s) {
    std::string o = std::string(kStateHeader) + "\nmaster\t" + (s.master ? "1" : "0") + "\nsafe\t" + (s.safe ? "1" : "0") + "\n";
    o += std::string("zygisk\t") + (s.zygisk ? "1\n" : "0\n");
    for (const auto& m : s.modules) o += "mod\t" + m.first + "\t" + (m.second ? "1" : "0") + "\n";
    return MakeDirs(Repo(dataBase)) && WriteText(Repo(dataBase) + "/state.tsv", o);
}

std::string GuardPath(const std::string& dataBase) { return Repo(dataBase) + "/failed_boots"; }

// The counter includes the boot in progress. A second attempt is not itself a
// recovery boot. Mark recovery only when a later boot actually skips modules.
const std::string kRecoveryGuard = std::to_string(kMaxFailedBoots) + " safe\n";
bool AutoSafe(const std::string& guard) { return guard == kRecoveryGuard; }

int FailedBoots(const std::string& guard) {
    if (AutoSafe(guard)) return kMaxFailedBoots;
    return guard.empty() || guard[0] < '0' || guard[0] > '9' ? 0 : guard[0] - '0';
}

std::string LastDecisionPath(const std::string& dataBase) { return Repo(dataBase) + "/last_zygisk_decision"; }

std::string ListJson(const std::string& dataBase) {
    const State s = Load(dataBase);
    const bool autoSafe = AutoSafe(ReadText(GuardPath(dataBase)));
    std::string o = std::string("{\"ok\":true,\"master\":") + (s.master ? "true" : "false") + ",\"safe\":" +
                    (s.safe || autoSafe ? "true" : "false") + ",\"autoSafe\":" + (autoSafe ? "true" : "false") +
                    ",\"zygisk\":" + (s.zygisk ? "true" : "false") +
                    ",\"lastZygiskDecision\":" + JsonString(ReadText(LastDecisionPath(dataBase))) + ",\"modules\":[";
    bool first = true;
    for (const auto& m : s.modules) {
        const std::string dir = Repo(dataBase) + "/" + m.first;
        Info i = ParseInfo(ReadText(dir + "/module.prop"));
        i.id = m.first;
        const auto flags = Flags(TreeFiles(dir));
        o += (first ? "{" : ",{") + InfoJson(i) + ",\"enabled\":" + (m.second ? "true" : "false") +
             ",\"hasZygisk\":" + (flags.count("zygisk") ? "true" : "false") +
             ",\"flags\":" + FlagsJson(flags) + "}";
        first = false;
    }
    return o + "]}";
}

// Opens and checks a package. Returns "" or an error.
std::string Inspect(Zip& zip, const std::string& path, Info& info, std::set<std::string>& flags) {
    std::string err = zip.Open(path);
    if (!err.empty()) return err;
    std::vector<std::string> names;
    const Entry* prop = nullptr;
    for (const auto& e : zip.entries) {
        if (e.dir) continue;
        names.push_back(e.name);
        if (e.name == "module.prop") prop = &e;
    }
    std::string text;
    if (!prop || prop->size > kMaxTextFile ||
        !zip.Read(*prop, [&](const uint8_t* p, size_t n) { text.append(reinterpret_cast<const char*>(p), n); return true; }))
        return "module.prop missing";
    info = ParseInfo(text);
    if (!ValidId(info.id)) return "invalid module id";
    flags = Flags(names);
    return "";
}

// The package itself, kept until customize.sh has run ($ZIPFILE).
std::string KeptZip(const std::string& dataBase, const std::string& id) { return Repo(dataBase) + "/.zip-" + id; }

// Puts <repo>/.new in place of the module. Returns "" or an error.
std::string Commit(const std::string& dataBase, const std::string& id, bool enabled) {
    const std::string repo = Repo(dataBase), dst = repo + "/" + id, tmp = repo + "/.new", old = repo + "/.old";
    RemoveTree(old);
    const bool had = Exists(dst);
    if (had && rename(dst.c_str(), old.c_str()) != 0) { RemoveTree(tmp); return "cannot write"; }
    if (rename(tmp.c_str(), dst.c_str()) != 0) {
        if (had) (void)!rename(old.c_str(), dst.c_str());
        RemoveTree(tmp);
        return "cannot write";
    }
    State s = Load(dataBase);
    s.modules[id] = enabled;
    if (!Save(dataBase, s)) {
        RemoveTree(dst);
        if (had) (void)!rename(old.c_str(), dst.c_str());
        return "cannot save";
    }
    RemoveTree(old);
    return "";
}

std::string Install(const std::string& dataBase, const std::string& path) {
    Zip zip;
    Info info;
    std::set<std::string> flags;
    const std::string err = Inspect(zip, path, info, flags);
    if (!err.empty()) return ErrorJson(err);

    // Module ids start with a letter, so no dot name in the repository is one.
    const std::string tmp = Repo(dataBase) + "/.new";
    RemoveTree(tmp);
    if (!MakeDirs(tmp)) return ErrorJson("cannot write");
    for (const auto& e : zip.entries) {
        if (StartsWith(e.name, "META-INF")) continue;
        const std::string out = tmp + "/" + e.name;
        if (!MakeDirs(e.dir ? out : out.substr(0, out.rfind('/')))) { RemoveTree(tmp); return ErrorJson("cannot write"); }
        if (e.dir) continue;
        const int fd = open(out.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        bool ok = fd >= 0 && zip.Read(e, [&](const uint8_t* p, size_t n) { return WriteAll(fd, p, n); });
        if (fd >= 0) ok = close(fd) == 0 && ok;
        if (!ok) { RemoveTree(tmp); return ErrorJson("damaged zip file or no space left"); }
    }
    const std::string zipCopy = KeptZip(dataBase, info.id);
    unlink(zipCopy.c_str());
    if (flags.count("customize") && !CopyFile(path, zipCopy, 0600)) { RemoveTree(tmp); return ErrorJson("cannot write"); }
    const std::string failed = Commit(dataBase, info.id, !Risky(flags));
    if (!failed.empty()) { unlink(zipCopy.c_str()); return ErrorJson(failed); }
    return "{\"ok\":true,\"enabled\":" + std::string(Risky(flags) ? "false" : "true") + "}";
}

} // namespace

std::string Control(const std::string& dataBase, const std::string& verb, const std::string& arg) {
    if (dataBase.empty()) return ErrorJson("no device");
    const RepoLock lk(Repo(dataBase));
    if (verb == "list") return ListJson(dataBase);
    if (verb == "inspect") {
        Zip zip;
        Info info;
        std::set<std::string> flags;
        const std::string err = Inspect(zip, arg, info, flags);
        if (!err.empty()) return ErrorJson(err);
        return "{\"ok\":true," + InfoJson(info) + ",\"flags\":" + FlagsJson(flags) + ",\"willEnable\":" +
               (Risky(flags) ? "false" : "true") + ",\"update\":" +
               (Load(dataBase).modules.count(info.id) ? "true" : "false") + "}";
    }
    if (verb == "install") return Install(dataBase, arg);

    State s = Load(dataBase);
    if (verb == "enable" || verb == "disable" || verb == "remove") {
        const auto it = s.modules.find(arg);
        if (it == s.modules.end()) return ErrorJson("no such module");
        if (verb == "remove") s.modules.erase(it);
        else it->second = verb == "enable";
    } else if ((verb == "master" || verb == "safe" || verb == "zygisk") && (arg == "on" || arg == "off")) {
        if (verb == "master") s.master = arg == "on";
        else if (verb == "zygisk") s.zygisk = arg == "on";
        else s.safe = arg == "on";
    } else {
        return ErrorJson("unknown command");
    }
    if (!Save(dataBase, s)) return ErrorJson("cannot save");
    if (verb == "safe" && arg == "off" && unlink(GuardPath(dataBase).c_str()) != 0 && errno != ENOENT)
        return ErrorJson("cannot clear boot counter");
    if (verb == "remove") {
        RemoveTree(Repo(dataBase) + "/" + arg);
        unlink(KeptZip(dataBase, arg).c_str());
    }
    return "{\"ok\":true}";
}

std::string ScriptHostDir(const std::string& dataBase) { return Repo(dataBase) + "/.run"; }

std::string PrepareScript(const std::string& dataBase, const std::string& id) {
    if (dataBase.empty()) return "no device";
    const RepoLock lk(Repo(dataBase));
    const std::string dir = Repo(dataBase) + "/" + id, run = ScriptHostDir(dataBase);
    if (!Load(dataBase).modules.count(id)) return "no such module";
    if (!IsFile(dir + "/customize.sh") || !IsFile(KeptZip(dataBase, id))) return "no install script";
    // As in Magisk, a line SKIPUNZIP=1 means the script unpacks $ZIPFILE itself.
    bool skip = false;
    std::istringstream in(ReadText(dir + "/customize.sh"));
    for (std::string line; std::getline(in, line);) skip = skip || line == "SKIPUNZIP=1";

    RemoveTree(run);
    bool ok = MakeDirs(run + "/mod") && MakeDirs(run + "/tmp") && WriteText(run + "/run.sh", kRunner) &&
              CopyFile(KeptZip(dataBase, id), run + "/module.zip", 0644);
    for (const auto& rel : TreeFiles(dir)) {
        if (!ok) break;
        if (skip && rel != "customize.sh" && rel != "module.prop") continue;
        const std::string dst = run + "/mod/" + rel;
        ok = MakeDirs(dst.substr(0, dst.rfind('/'))) && CopyFile(dir + "/" + rel, dst, 0644);
    }
    if (ok) return "";
    RemoveTree(run);
    return "cannot write";
}

std::string FinishScript(const std::string& dataBase, const std::string& id, bool ok) {
    if (dataBase.empty()) return "no device";
    const RepoLock lk(Repo(dataBase));
    const std::string dir = Repo(dataBase) + "/" + id, tmp = Repo(dataBase) + "/.new", run = Repo(dataBase) + "/.ran";
    // Away from the guest's mount: a process the script left behind loses its path to it.
    RemoveTree(run);
    if (rename(ScriptHostDir(dataBase).c_str(), run.c_str()) != 0) return ok ? "cannot read result" : "";
    std::string err;
    if (ok) {
        RemoveTree(tmp);
        Collect c;
        const int src = open((run + "/mod").c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (!Load(dataBase).modules.count(id)) c.error = "no such module";
        else if (src < 0 || !MakeDirs(tmp)) c.error = "cannot read result";
        if (c.error.empty()) c.Run(src, tmp, "");
        else if (src >= 0) close(src);
        err = c.error;
        if (err.empty()) {
            unlink((tmp + "/customize.sh").c_str()); // done
            // The script may reword module.prop but not turn into another module.
            if (ParseInfo(ReadText(tmp + "/module.prop")).id != id) {
                RemoveTree(tmp + "/module.prop");
                if (!CopyFile(dir + "/module.prop", tmp + "/module.prop", 0600)) err = "cannot write";
            }
        }
        if (err.empty()) err = Commit(dataBase, id, !Risky(Flags(TreeFiles(tmp))));
        else RemoveTree(tmp);
        if (err.empty()) unlink(KeptZip(dataBase, id).c_str());
    }
    RemoveTree(run);
    return err;
}

BootPlan PrepareBoot(const std::string& dataBase, bool fullBoot) {
    const RepoLock lk(Repo(dataBase));
    BootPlan plan;
    const State s = Load(dataBase);
    const std::string guard = ReadText(GuardPath(dataBase));
    const int failed = FailedBoots(guard);
    // Keep the boot decision independent from preferences changed while Android is running.
    const auto record = [&](const std::string& reason) {
        if (!fullBoot) return;
        const auto path = LastDecisionPath(dataBase);
        if (!s.zygisk && !Exists(path)) return;
        const std::string decision = s.zygisk ? reason : "off";
        if (ReadText(path) != decision && !WriteText(path, decision)) {
            unlink(path.c_str());
            plan.note += " (cannot save Zygisk status)";
        }
    };
    if (!s.master) {
        plan.note = "off";
        record("modules_off");
        return plan;
    }
    if (s.safe || failed >= kMaxFailedBoots) {
        plan.note = s.safe ? "safe mode" : "safe mode (previous boots did not finish)";
        if (!s.safe && fullBoot && !AutoSafe(guard) && !WriteText(GuardPath(dataBase), kRecoveryGuard))
            plan.note += " (cannot save recovery status)";
        record(s.safe ? "safe" : "auto_safe");
        return plan;
    }
    for (const auto& m : s.modules) {
        if (!m.second) continue;
        Module x;
        x.id = m.first;
        x.dir = Repo(dataBase) + "/" + m.first;
        x.postFsData = IsFile(x.dir + "/post-fs-data.sh");
        x.service = IsFile(x.dir + "/service.sh");
        x.bootCompleted = IsFile(x.dir + "/boot-completed.sh");
        plan.modules.push_back(std::move(x));
    }
    // Without a working counter a bad module could never be recovered from.
    if (fullBoot && !plan.modules.empty() && !WriteText(GuardPath(dataBase), std::to_string(failed + 1) + "\n")) {
        plan.modules.clear();
        plan.note = "off (cannot write boot counter)";
        record("counter_error");
        return plan;
    }
    plan.zygiskRequested = fullBoot && s.zygisk;
    plan.note = std::to_string(plan.modules.size()) + " enabled";
    record("unavailable");
    return plan;
}

void BootCompleted(const std::string& dataBase) {
    const RepoLock lk(Repo(dataBase));
    const auto path = GuardPath(dataBase);
    if (!AutoSafe(ReadText(path))) unlink(path.c_str());
}

std::string Props(const BootPlan& plan, const std::set<std::string>& managed, const Log& log) {
    std::map<std::string, std::string> out;
    for (const auto& m : plan.modules) {
        for (const auto& kv : ParseProps(ReadText(m.dir + "/system.prop"))) {
            const bool nameOk = kv.first.size() <= 128 && std::all_of(kv.first.begin(), kv.first.end(), [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                       c == '.' || c == '_' || c == '-' || c == ':' || c == '@';
            });
            const bool valueOk = kv.second.find('\0') == std::string::npos &&
                                 (kv.second.size() < 92 || StartsWith(kv.first, "ro."));
            if (!nameOk || !valueOk) log("module " + m.id + ": invalid property skipped");
            else if (managed.count(kv.first)) log("module " + m.id + ": property managed by SVBox skipped: " + kv.first);
            else out[kv.first] = kv.second;
        }
    }
    std::string text;
    for (const auto& kv : out) text += kv.first + "=" + kv.second + "\n";
    return text;
}

int ApplyFiles(const BootPlan& plan, const std::string& injectLayer, const Log& log) {
    std::set<std::string> placed; // by an earlier module; a later one may replace them
    for (const auto& m : plan.modules) {
        int kept = 0, unsupported = 0, failed = 0, count = 0;
        const bool scripts = m.postFsData || m.service || m.bootCompleted;
        int skippedZygisk = 0;
        for (const std::string& rel : TreeFiles(m.dir)) {
            if (StartsWith(rel, "zygisk/")) {
                ++skippedZygisk;
                continue;
            }
            std::string dst = rel;
            mode_t mode = 0644;
            if (StartsWith(rel, "system/product/") || StartsWith(rel, "system/system_ext/")) {
                ++unsupported; // bound from the image, not from the layer
                continue;
            } else if (StartsWith(rel, "system/")) {
                if (StartsWith(rel, "system/vendor/")) dst = rel.substr(7);
                if (dst.find("/bin/") != std::string::npos || dst.find("/xbin/") != std::string::npos) mode = 0755;
            } else if (scripts) {
                dst = std::string(kGuestDir + 1) + "/" + m.id + "/" + rel;
                mode = 0755;
            } else {
                continue;
            }
            const size_t slash = dst.rfind('/');
            const std::string dir = injectLayer + "/" + dst.substr(0, slash), base = dst.substr(slash + 1);
            if (base == ".replace") {
                // Hide the image's version of this directory.
                if (!MakeDirs(dir) || !WriteText(dir + "/.wh..wh..opq", "")) ++failed;
                continue;
            }
            if ((Exists(dir + "/" + base) && !placed.count(dst)) || Exists(dir + "/.wh." + base)) {
                ++kept;
                continue;
            }
            if (!MakeDirs(dir) || !CopyFile(m.dir + "/" + rel, dir + "/" + base, mode)) { ++failed; continue; }
            if (!placed.insert(dst).second) log("module " + m.id + ": replaces an earlier module's " + dst);
            ++count;
        }
        if (skippedZygisk > 0)
            log("module " + m.id + ": skipped " + std::to_string(skippedZygisk) + " Zygisk files (no loader)");
        log("module " + m.id + ": files=" + std::to_string(count) + " keptSvbox=" + std::to_string(kept) +
            " unsupported=" + std::to_string(unsupported) + " failed=" + std::to_string(failed));
    }
    return static_cast<int>(placed.size());
}

} // namespace svbox_mod
