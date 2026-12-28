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
        else if (StartsWith(n, "zygisk/")) f.insert("zygisk");
        else if (StartsWith(n, "system/product/") || StartsWith(n, "system/system_ext/")) f.insert("product");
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

// ------------------------------------------------------------------ state

std::string Repo(const std::string& dataBase) { return dataBase + "/modules"; }

struct State {
    bool master = false, safe = false;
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
        else if (kind == "mod" && ValidId(a) && IsFile(Repo(dataBase) + "/" + a + "/module.prop")) s.modules[a] = b == "1";
    }
    return s;
}

bool Save(const std::string& dataBase, const State& s) {
    std::string o = std::string(kStateHeader) + "\nmaster\t" + (s.master ? "1" : "0") + "\nsafe\t" + (s.safe ? "1" : "0") + "\n";
    for (const auto& m : s.modules) o += "mod\t" + m.first + "\t" + (m.second ? "1" : "0") + "\n";
    return MakeDirs(Repo(dataBase)) && WriteText(Repo(dataBase) + "/state.tsv", o);
}

std::string GuardPath(const std::string& dataBase) { return Repo(dataBase) + "/failed_boots"; }

int FailedBoots(const std::string& dataBase) {
    const std::string t = ReadText(GuardPath(dataBase));
    return t.empty() || t[0] < '0' || t[0] > '9' ? 0 : t[0] - '0';
}

std::string ListJson(const std::string& dataBase) {
    const State s = Load(dataBase);
    const bool autoSafe = FailedBoots(dataBase) >= kMaxFailedBoots;
    std::string o = std::string("{\"ok\":true,\"master\":") + (s.master ? "true" : "false") + ",\"safe\":" +
                    (s.safe || autoSafe ? "true" : "false") + ",\"autoSafe\":" + (autoSafe ? "true" : "false") + ",\"modules\":[";
    bool first = true;
    for (const auto& m : s.modules) {
        const std::string dir = Repo(dataBase) + "/" + m.first;
        Info i = ParseInfo(ReadText(dir + "/module.prop"));
        i.id = m.first;
        o += (first ? "{" : ",{") + InfoJson(i) + ",\"enabled\":" + (m.second ? "true" : "false") +
             ",\"flags\":" + FlagsJson(Flags(TreeFiles(dir))) + "}";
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

std::string Install(const std::string& dataBase, const std::string& path) {
    Zip zip;
    Info info;
    std::set<std::string> flags;
    const std::string err = Inspect(zip, path, info, flags);
    if (!err.empty()) return ErrorJson(err);

    const std::string repo = Repo(dataBase), dst = repo + "/" + info.id;
    // Module ids start with a letter, so these cannot be one.
    const std::string tmp = repo + "/.new", old = repo + "/.old";
    RemoveTree(tmp);
    RemoveTree(old);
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
    const bool had = Exists(dst);
    if (had && rename(dst.c_str(), old.c_str()) != 0) { RemoveTree(tmp); return ErrorJson("cannot write"); }
    State s = Load(dataBase);
    if (rename(tmp.c_str(), dst.c_str()) != 0) {
        if (had) (void)!rename(old.c_str(), dst.c_str());
        RemoveTree(tmp);
        return ErrorJson("cannot write");
    }
    s.modules[info.id] = !Risky(flags);
    if (!Save(dataBase, s)) {
        RemoveTree(dst);
        if (had) (void)!rename(old.c_str(), dst.c_str());
        return ErrorJson("cannot save");
    }
    RemoveTree(old);
    return "{\"ok\":true,\"enabled\":" + std::string(Risky(flags) ? "false" : "true") + "}";
}

} // namespace

std::string Control(const std::string& dataBase, const std::string& verb, const std::string& arg) {
    std::lock_guard<std::mutex> lk(gMu);
    if (dataBase.empty()) return ErrorJson("no device");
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
    } else if ((verb == "master" || verb == "safe") && (arg == "on" || arg == "off")) {
        (verb == "master" ? s.master : s.safe) = arg == "on";
        if (verb == "safe" && arg == "off") unlink(GuardPath(dataBase).c_str());
    } else {
        return ErrorJson("unknown command");
    }
    if (!Save(dataBase, s)) return ErrorJson("cannot save");
    if (verb == "remove") RemoveTree(Repo(dataBase) + "/" + arg);
    return "{\"ok\":true}";
}

BootPlan PrepareBoot(const std::string& dataBase) {
    BootPlan plan;
    const State s = Load(dataBase);
    const int failed = FailedBoots(dataBase);
    if (!s.master) { plan.note = "off"; return plan; }
    if (s.safe || failed >= kMaxFailedBoots) {
        plan.note = s.safe ? "safe mode" : "safe mode (previous boots did not finish)";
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
    if (!plan.modules.empty() && !WriteText(GuardPath(dataBase), std::to_string(failed + 1) + "\n")) {
        plan.modules.clear();
        plan.note = "off (cannot write boot counter)";
        return plan;
    }
    plan.note = std::to_string(plan.modules.size()) + " enabled";
    return plan;
}

void BootCompleted(const std::string& dataBase) { unlink(GuardPath(dataBase).c_str()); }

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
        for (const std::string& rel : TreeFiles(m.dir)) {
            std::string dst = rel;
            mode_t mode = 0644;
            if (StartsWith(rel, "system/product/") || StartsWith(rel, "system/system_ext/")) {
                ++unsupported; // bound from the image, not from the layer
                continue;
            } else if (StartsWith(rel, "system/")) {
                if (StartsWith(rel, "system/vendor/")) dst = rel.substr(7);
                if (dst.find("/bin/") != std::string::npos || dst.find("/xbin/") != std::string::npos) mode = 0755;
            } else if (scripts && !StartsWith(rel, "zygisk/")) {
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
        log("module " + m.id + ": files=" + std::to_string(count) + " keptSvbox=" + std::to_string(kept) +
            " unsupported=" + std::to_string(unsupported) + " failed=" + std::to_string(failed));
    }
    return static_cast<int>(placed.size());
}

} // namespace svbox_mod
