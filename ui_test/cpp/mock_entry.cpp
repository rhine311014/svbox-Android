// UI test build only: a stand-in for the real libentry.so. It has no Android, no svbox and no
// ROOT. It answers the ArkTS pages with made-up states and draws a test picture into app windows.
// default_exports.inc is generated from types/libentry/Index.d.ts by build_ui_test_windows.py.
#include "modules/module_store.h"

#include <ace/xcomponent/native_interface_xcomponent.h>
#include <hilog/log.h>
#include <napi/native_api.h>
#include <native_buffer/native_buffer.h>
#include <native_drawing/drawing_bitmap.h>
#include <native_drawing/drawing_brush.h>
#include <native_drawing/drawing_canvas.h>
#include <native_drawing/drawing_color.h>
#include <native_drawing/drawing_font.h>
#include <native_drawing/drawing_path.h>
#include <native_drawing/drawing_pen.h>
#include <native_drawing/drawing_point.h>
#include <native_drawing/drawing_rect.h>
#include <native_drawing/drawing_text_blob.h>
#include <native_window/external_window.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#undef LOG_TAG
#define LOG_TAG "SvboxUiTest"
#define LOGI(...) OH_LOG_Print(LOG_APP, LOG_INFO, 0x0000, LOG_TAG, __VA_ARGS__)

namespace {

constexpr int64_t kBootMs = 1500;      // Pretend boot time
constexpr int64_t kRedrawMs = 250;     // Android redraws a little after its display changed
constexpr int64_t kSuTimeoutMs = 30000;
constexpr int kMaxSlots = 16;

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct App { const char* pkg; const char* label; int uid; uint32_t color; bool system; int orientation; };
const App kApps[] = {
    { "com.android.settings", "设置", 1000, 0xFF3366CC, true, -1 },
    { "com.uitest.notes", "测试记事本", 10101, 0xFF2E8B57, false, -1 },
    { "com.uitest.rootcheck", "ROOT 测试", 10102, 0xFFC0392B, false, -1 },
    { "com.uitest.game", "横屏游戏", 10103, 0xFF6C3483, false, 0 },
};

const App* FindApp(const std::string& pkg) {
    for (const auto& a : kApps) if (pkg == a.pkg) return &a;
    return nullptr;
}

struct Slot {
    std::string pkg;
    OHNativeWindow* win = nullptr;
    int surfW = 0, surfH = 0;             // Host surface
    int w = 0, h = 0, dpi = 320;          // Android display
    int top = 0, bottom = 0;              // Insets
    int depth = 0;                        // Open screens; 0 = app exited
    int64_t redrawAt = 0;                 // 0 = nothing to draw
    float tapX = -1, tapY = -1;
    int taps = 0;
};

struct SuReq { uint64_t id = 0; int uid = 0; std::string pkg; int64_t deadline = 0; };
struct SuPol { std::string pkg; bool allow = false; int64_t time = 0; };

std::mutex g_mu;
std::condition_variable g_cv;
std::string g_files;
std::string g_runId;                      // Instance that "runs"
int64_t g_startMs = 0;
bool g_muted = false, g_paused = false;
Slot g_slots[kMaxSlots];
std::vector<std::string> g_events;
SuReq g_su;
uint64_t g_suNext = 1;
std::map<int, SuPol> g_policies;
std::vector<std::string> g_suLog;         // Newest first
std::string g_suResult = "还没有申请";
int g_imeSeq = 1, g_imeSlot = 0, g_imeShow = 0, g_cursorSeq = 1;
bool g_imeActive = false;
std::string g_text, g_preedit;

bool Running() { return !g_runId.empty(); }
bool Booted() { return Running() && NowMs() - g_startMs >= kBootMs; }

void Dirty(int slot, int64_t delay = 0) {
    if (slot < 0 || slot >= kMaxSlots) return;
    g_slots[slot].redrawAt = NowMs() + delay;
    g_cv.notify_all();
}

void PopChar(std::string& s) {
    while (!s.empty()) {
        const unsigned char c = static_cast<unsigned char>(s.back());
        s.pop_back();
        if ((c & 0xC0) != 0x80) break;
    }
}

std::string UnBase64(const std::string& in) {
    std::string out;
    uint32_t buf = 0;
    int bits = 0;
    for (char ch : in) {
        int v;
        if (ch >= 'A' && ch <= 'Z') v = ch - 'A';
        else if (ch >= 'a' && ch <= 'z') v = ch - 'a' + 26;
        else if (ch >= '0' && ch <= '9') v = ch - '0' + 52;
        else if (ch == '+') v = 62;
        else if (ch == '/') v = 63;
        else continue;
        buf = (buf << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) { bits -= 8; out += static_cast<char>((buf >> bits) & 0xFF); }
    }
    return out;
}

// ---------------------------------------------------------------- picture

struct Box { float x, y, w, h; bool Has(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; } };
enum { kInput, kRoot, kNext, kOther, kExit, kTurn, kButtons };

float Unit(const Slot& s) { return static_cast<float>(s.dpi) / 160.0f; }

Box ButtonBox(const Slot& s, int i) {
    const float u = Unit(s), pad = 20 * u, gap = 10 * u;
    const bool wide = s.w > s.h;
    const int cols = wide ? 3 : 1;
    const float bw = (static_cast<float>(s.w) - 2 * pad - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
    const float y0 = static_cast<float>(s.top) + (wide ? 150 : 270) * u;
    return { pad + static_cast<float>(i % cols) * (bw + gap), y0 + static_cast<float>(i / cols) * 54 * u, bw, 44 * u };
}

struct Painter {
    OH_Drawing_Canvas* c;
    OH_Drawing_Brush* b = OH_Drawing_BrushCreate();
    OH_Drawing_Font* f = OH_Drawing_FontCreate();
    explicit Painter(OH_Drawing_Canvas* canvas) : c(canvas) { OH_Drawing_BrushSetAntiAlias(b, true); }
    ~Painter() { OH_Drawing_BrushDestroy(b); OH_Drawing_FontDestroy(f); }
    void Color(uint32_t argb) { OH_Drawing_BrushSetColor(b, argb); OH_Drawing_CanvasAttachBrush(c, b); }
    void Rect(const Box& r, uint32_t argb) {
        Color(argb);
        OH_Drawing_Rect* rc = OH_Drawing_RectCreate(r.x, r.y, r.x + r.w, r.y + r.h);
        OH_Drawing_CanvasDrawRect(c, rc);
        OH_Drawing_RectDestroy(rc);
    }
    void Circle(float x, float y, float r, uint32_t argb) {
        Color(argb);
        OH_Drawing_Point* p = OH_Drawing_PointCreate(x, y);
        OH_Drawing_CanvasDrawCircle(c, p, r);
        OH_Drawing_PointDestroy(p);
    }
    void Text(const std::string& s, float x, float y, float size, uint32_t argb) {
        if (s.empty()) return;
        Color(argb);
        OH_Drawing_FontSetTextSize(f, size);
        OH_Drawing_TextBlob* t = OH_Drawing_TextBlobCreateFromString(s.c_str(), f, TEXT_ENCODING_UTF8);
        if (!t) return;
        OH_Drawing_CanvasDrawTextBlob(c, t, x, y);
        OH_Drawing_TextBlobDestroy(t);
    }
};

using Pixels = std::vector<uint32_t>;

Pixels Draw(int w, int h, const std::function<void(Painter&)>& fn) {
    Pixels px(static_cast<size_t>(w) * static_cast<size_t>(h));
    OH_Drawing_Bitmap* bmp = OH_Drawing_BitmapCreate();
    OH_Drawing_BitmapFormat fmt = { COLOR_FORMAT_RGBA_8888, ALPHA_FORMAT_OPAQUE };
    OH_Drawing_BitmapBuild(bmp, static_cast<uint32_t>(w), static_cast<uint32_t>(h), &fmt);
    OH_Drawing_Canvas* c = OH_Drawing_CanvasCreate();
    OH_Drawing_CanvasBind(c, bmp);
    { Painter p(c); fn(p); }
    std::memcpy(px.data(), OH_Drawing_BitmapGetPixels(bmp), px.size() * 4);
    OH_Drawing_CanvasDestroy(c);
    OH_Drawing_BitmapDestroy(bmp);
    return px;
}

void Scene(Painter& p, const Slot& s) {
    const App* a = FindApp(s.pkg);
    const uint32_t col = a ? a->color : 0xFF555555;
    const bool dark = a && a->orientation == 0; // The game has a dark page
    const uint32_t ink = dark ? 0xFFDDDDDD : 0xFF333333;
    const float u = Unit(s), w = static_cast<float>(s.w), h = static_cast<float>(s.h);
    const float top = static_cast<float>(s.top), bot = static_cast<float>(s.bottom);
    p.Rect({ 0, 0, w, h }, dark ? 0xFF10141C : s.depth > 1 ? 0xFFFFF3D6 : 0xFFF4F6F8);
    p.Rect({ 0, 0, w, top + 56 * u }, col);
    p.Text((a ? a->label : s.pkg) + std::string(s.depth > 1 ? " · 第 " + std::to_string(s.depth) + " 页" : " · 首页"),
           20 * u, top + 36 * u, 20 * u, 0xFFFFFFFF);
    p.Text("模拟画面，不是真实安卓", 20 * u, top + 84 * u, 15 * u, 0xFFC0392B);
    std::ostringstream o;
    o << s.w << "×" << s.h << "  dpi " << s.dpi << "  顶 " << s.top << " 底 " << s.bottom;
    p.Text(o.str(), 20 * u, top + 108 * u, 14 * u, ink);
    p.Text("点按 " + std::to_string(s.taps) + " 次   ROOT：" + g_suResult, 20 * u, top + 130 * u, 14 * u, ink);
    // A circle and a square: any stretching shows at once.
    const bool wide = s.w > s.h;
    const float cy = wide ? top + 90 * u : top + 195 * u, cx = wide ? w - 150 * u : 70 * u;
    p.Circle(cx, cy, 45 * u, col);
    p.Rect({ cx + 60 * u, cy - 45 * u, 90 * u, 90 * u }, 0xFF999999);
    const char* labels[kButtons] = { "", "申请 ROOT", "打开下一页", "打开另一个应用", "退出应用", "切换横竖屏" };
    for (int i = 0; i < kButtons; ++i) {
        const Box b = ButtonBox(s, i);
        const bool in = i == kInput;
        p.Rect(b, in ? 0xFFFFFFFF : col);
        std::string t = labels[i];
        if (in) {
            const bool mine = g_imeActive && &s == &g_slots[g_imeSlot];
            t = g_text + (g_preedit.empty() ? "" : "[" + g_preedit + "]") + (mine ? "|" : "");
            if (t.empty()) t = "点这里输入文字";
        }
        p.Text(t, b.x + 12 * u, b.y + 28 * u, 16 * u, in ? 0xFF222222 : 0xFFFFFFFF);
    }
    // Corner marks (red, green, blue, yellow) show whether all edges are visible.
    const float m = 14 * u;
    p.Rect({ 0, 0, m, m }, 0xFFFF0000);
    p.Rect({ w - m, 0, m, m }, 0xFF00C000);
    p.Rect({ 0, h - m, m, m }, 0xFF0000FF);
    p.Rect({ w - m, h - m, m, m }, 0xFFFFC800);
    p.Rect({ 0, h - bot - 2 * u, w, 2 * u }, 0xFFBBBBBB);
    if (s.tapX >= 0) p.Circle(s.tapX, s.tapY, 9 * u, 0xAAFF6600);
}

void Present(Slot& s) {
    if (!s.win || s.w <= 0 || s.h <= 0) return;
    OH_NativeWindow_NativeWindowHandleOpt(s.win, SET_BUFFER_GEOMETRY, s.w, s.h);
    OH_NativeWindow_NativeWindowHandleOpt(s.win, SET_FORMAT, NATIVEBUFFER_PIXEL_FMT_RGBA_8888);
    OH_NativeWindow_NativeWindowHandleOpt(s.win, SET_USAGE,
        static_cast<uint64_t>(NATIVEBUFFER_USAGE_CPU_READ | NATIVEBUFFER_USAGE_CPU_WRITE | NATIVEBUFFER_USAGE_MEM_DMA));
    OHNativeWindowBuffer* buf = nullptr;
    int fence = -1;
    const int rc = OH_NativeWindow_NativeWindowRequestBuffer(s.win, &buf, &fence);
    if (rc != 0 || !buf) { LOGI("request buffer failed %{public}d", rc); return; }
    if (fence >= 0) {
        pollfd p = { fence, POLLIN, 0 };
        poll(&p, 1, 500);
        close(fence);
    }
    BufferHandle* bh = OH_NativeWindow_GetBufferHandleFromNative(buf);
    void* mem = mmap(nullptr, static_cast<size_t>(bh->size), PROT_READ | PROT_WRITE, MAP_SHARED, bh->fd, 0);
    if (mem == MAP_FAILED) {
        LOGI("mmap failed");
        OH_NativeWindow_NativeWindowAbortBuffer(s.win, buf);
        return;
    }
    const Pixels px = Draw(s.w, s.h, [&s](Painter& p) { Scene(p, s); });
    const int rows = std::min(bh->height, s.h);
    const size_t line = static_cast<size_t>(std::min(bh->width, s.w)) * 4;
    for (int y = 0; y < rows; ++y)
        std::memcpy(static_cast<char*>(mem) + static_cast<size_t>(y) * static_cast<size_t>(bh->stride),
                    &px[static_cast<size_t>(y) * static_cast<size_t>(s.w)], line);
    munmap(mem, static_cast<size_t>(bh->size));
    Region region = { nullptr, 0 };
    OH_NativeWindow_NativeWindowFlushBuffer(s.win, buf, -1, region);
}

void DrawLoop() {
    std::unique_lock<std::mutex> lk(g_mu);
    for (;;) {
        int64_t next = INT64_MAX;
        for (auto& s : g_slots) if (s.redrawAt) next = std::min(next, s.redrawAt);
        const int64_t now = NowMs();
        if (next == INT64_MAX) { g_cv.wait(lk); continue; }
        if (next > now) { g_cv.wait_for(lk, std::chrono::milliseconds(next - now)); continue; }
        for (auto& s : g_slots) {
            if (!s.redrawAt || s.redrawAt > now) continue;
            s.redrawAt = 0;
            Present(s);
        }
        g_cv.notify_all(); // WAIT_FRAME
    }
}

// ---------------------------------------------------------------- icons

void Put32(std::string& o, uint32_t v) { for (int i = 24; i >= 0; i -= 8) o += static_cast<char>((v >> i) & 0xFF); }

void PngChunk(std::string& o, const std::string& typeAndData) {
    Put32(o, static_cast<uint32_t>(typeAndData.size() - 4));
    uint32_t crc = 0xFFFFFFFFu;
    for (char ch : typeAndData) {
        crc ^= static_cast<unsigned char>(ch);
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0);
    }
    o += typeAndData;
    Put32(o, ~crc);
}

// PNG with stored (uncompressed) data; small enough for a few test icons.
void WritePng(const std::string& path, const Pixels& px, int n) {
    std::string raw;
    for (int y = 0; y < n; ++y) {
        raw += '\0';
        raw.append(reinterpret_cast<const char*>(&px[static_cast<size_t>(y * n)]), static_cast<size_t>(n) * 4);
    }
    uint32_t a = 1, b = 0;
    for (char ch : raw) { a = (a + static_cast<unsigned char>(ch)) % 65521; b = (b + a) % 65521; }
    std::string z = "\x78\x01";
    for (size_t i = 0; i < raw.size(); i += 65535) {
        const size_t len = std::min<size_t>(65535, raw.size() - i);
        z += static_cast<char>(i + len == raw.size());
        for (size_t v : { len, ~len }) { z += static_cast<char>(v & 0xFF); z += static_cast<char>((v >> 8) & 0xFF); }
        z.append(raw, i, len);
    }
    Put32(z, (b << 16) | a);
    std::string o = "\x89PNG\r\n\x1a\n", ihdr = "IHDR";
    Put32(ihdr, static_cast<uint32_t>(n));
    Put32(ihdr, static_cast<uint32_t>(n));
    ihdr += std::string("\x08\x06\x00\x00\x00", 5);
    PngChunk(o, ihdr);
    PngChunk(o, "IDAT" + z);
    PngChunk(o, "IEND");
    std::ofstream(path, std::ios::binary) << o;
}

std::string IconsDir() { return g_files.empty() ? "" : g_files + "/uitest_icons"; }

// Creates the few files the pages look for: icons and an "installed" Android image.
void Prepare(const std::string& files) {
    if (files.empty() || files == g_files) return;
    g_files = files;
    std::string dir = files;
    for (const char* part : { "/images", "/redroid14", "/rootfs", "/system", "/bin" }) {
        dir += part;
        mkdir(dir.c_str(), 0755);
    }
    const std::string img = files + "/images/redroid14";
    std::ofstream(img + "/rootfs/system/build.prop") << "# UI test placeholder\n";
    std::ofstream(img + "/rootfs/system/bin/surfaceflinger") << "UI test placeholder\n";
    std::ofstream(img + "/.ready") << "uitest\n";
    mkdir(IconsDir().c_str(), 0755);
    for (const auto& a : kApps) {
        const Pixels px = Draw(144, 144, [&a](Painter& p) {
            p.Rect({ 0, 0, 144, 144 }, a.color);
            p.Text(std::string(a.label).substr(0, std::strncmp(a.label, "ROOT", 4) == 0 ? 1 : 3), 36, 98, 72, 0xFFFFFFFF);
        });
        WritePng(IconsDir() + "/" + a.pkg + ".png", px, 144);
    }
    LOGI("prepared placeholders");
}

// ---------------------------------------------------------------- behaviour

int AllocSlot(const std::string& pkg) {
    for (int i = 1; i < kMaxSlots; ++i) if (g_slots[i].pkg == pkg) return i;
    for (int i = 1; i < kMaxSlots; ++i) if (g_slots[i].pkg.empty()) { g_slots[i].pkg = pkg; return i; }
    return -1;
}

void SuLog(int uid, const std::string& pkg, bool allow, const char* reason) {
    std::ostringstream o;
    o << "{\"time\":" << time(nullptr) << ",\"uid\":" << uid << ",\"pkg\":\"" << pkg
      << "\",\"cmd\":\"id\",\"allow\":" << (allow ? "true" : "false") << ",\"reason\":\"" << reason << "\"}";
    g_suLog.insert(g_suLog.begin(), o.str());
    if (g_suLog.size() > 50) g_suLog.pop_back();
    g_suResult = allow ? "已允许" : "已拒绝";
    LOGI("su %{public}s allow=%{public}d reason=%{public}s", pkg.c_str(), allow, reason);
    for (int i = 1; i < kMaxSlots; ++i) if (g_slots[i].depth) Dirty(i);
}

void SuExpire() {
    if (g_su.id && NowMs() >= g_su.deadline) {
        const SuReq r = g_su;
        g_su = {};
        SuLog(r.uid, r.pkg, false, "timeout");
    }
}

void SuRequest(const std::string& pkg) {
    SuExpire();
    const App* a = FindApp(pkg);
    if (!a || g_su.id) return;
    const auto it = g_policies.find(a->uid);
    if (it != g_policies.end()) { SuLog(a->uid, pkg, it->second.allow, "policy"); return; }
    g_su = { g_suNext++, a->uid, pkg, NowMs() + kSuTimeoutMs };
    g_suResult = "等待选择";
}

// No Android here: the real code stages and collects, a fixed result stands in for the script.
std::string g_scriptId, g_scriptBase;
int64_t g_scriptMs = 0;
bool g_scriptDone = false, g_scriptOk = false;
std::string ModScript(const std::string& cmd) {
    if (cmd != "modscript status") {
        g_scriptId = cmd.substr(16);
        const std::string err = svbox_mod::PrepareScript(g_scriptBase, g_scriptId);
        if (!err.empty()) return "{\"ok\":false,\"error\":\"" + err + "\"}";
        g_scriptMs = NowMs();
        g_scriptDone = false;
        return "{\"ok\":true}";
    }
    const bool fail = g_scriptId.find("fail") != std::string::npos;
    if (g_scriptMs && NowMs() - g_scriptMs > 4000) {
        g_scriptMs = 0;
        g_scriptDone = true;
        g_scriptOk = svbox_mod::FinishScript(g_scriptBase, g_scriptId, !fail).empty() && !fail;
    }
    return std::string("{\"ok\":true,\"running\":") + (g_scriptMs ? "true" : "false") + ",\"done\":" + (g_scriptDone ? "true" : "false") +
           ",\"success\":" + (g_scriptOk ? "true" : "false") + ",\"id\":\"\",\"error\":\"" + (g_scriptDone && fail ? "script failed" : "") +
           "\",\"log\":\"- 检查设备\\n- 架构 arm64" + (g_scriptDone ? (fail ? "\\n! 不支持此设备" : "\\n- 完成") : "") + "\\n\"}";
}

std::string SuCtl(const std::string& cmd) {
    if (cmd.rfind("modscript ", 0) == 0) return Running() ? ModScript(cmd) : "{\"ok\":false,\"error\":\"not running\"}";
    SuExpire();
    std::istringstream in(cmd);
    std::string verb, a, b, c;
    in >> verb >> a >> b >> c;
    if (!Running()) return "{\"ok\":false,\"error\":\"not running\"}";
    if (verb == "decide") {
        if (!g_su.id || std::to_string(g_su.id) != a) return "{\"ok\":false,\"error\":\"expired\"}";
        const SuReq r = g_su;
        g_su = {};
        if (c == "always") g_policies[r.uid] = { r.pkg, b == "allow", time(nullptr) };
        SuLog(r.uid, r.pkg, b == "allow", "user");
        return std::string("{\"ok\":true,\"remembered\":") + (c == "always" ? "true}" : "false}");
    }
    if (verb == "policy") {
        const auto it = g_policies.find(atoi(a.c_str()));
        if (it == g_policies.end()) return "{\"ok\":false,\"error\":\"no such policy\"}";
        if (b == "forget") g_policies.erase(it);
        else { it->second.allow = b == "allow"; it->second.time = time(nullptr); }
        return "{\"ok\":true}";
    }
    std::ostringstream o;
    o << "{\"ok\":true,\"pending\":[";
    if (g_su.id) o << "{\"id\":" << g_su.id << ",\"uid\":" << g_su.uid << ",\"toUid\":0,\"pkg\":\"" << g_su.pkg << "\",\"cmd\":\"id\"}";
    o << "],\"policies\":[";
    const char* sep = "";
    for (const auto& kv : g_policies) {
        o << sep << "{\"uid\":" << kv.first << ",\"pkg\":\"" << kv.second.pkg << "\",\"allow\":"
          << (kv.second.allow ? "true" : "false") << ",\"time\":" << kv.second.time << "}";
        sep = ",";
    }
    o << "],\"log\":[";
    sep = "";
    for (const auto& l : g_suLog) { o << sep << l; sep = ","; }
    o << "]}";
    return o.str();
}

void SetIme(bool on, int slot) {
    g_imeActive = on;
    g_imeSlot = slot;
    g_imeSeq++;
    g_cursorSeq++;
    if (on) g_imeShow++;
    else g_preedit.clear();
    Dirty(slot);
}

void ExitApp(int slot) {
    if (g_imeActive && g_imeSlot == slot) SetIme(false, slot);
    g_slots[slot].depth = 0;
    LOGI("app exited slot=%{public}d", slot);
}

void Back(int slot) {
    if (g_imeActive && g_imeSlot == slot) { SetIme(false, slot); return; }
    if (g_slots[slot].depth <= 1) ExitApp(slot);
    else { g_slots[slot].depth--; Dirty(slot); }
}

// Android's screenOrientation values: 0 = landscape, 1 = portrait
void AskOrientation(int slot, int orientation) {
    g_events.push_back("{\"event\":\"APP_ORIENTATION_CHANGED\",\"slot\":" + std::to_string(slot) +
                       ",\"orientation\":" + std::to_string(orientation) + "}");
}

void Tap(int slot, float x, float y) {
    Slot& s = g_slots[slot];
    if (!s.depth || s.surfW <= 0 || s.surfH <= 0) return;
    s.tapX = x * static_cast<float>(s.w) / static_cast<float>(s.surfW);
    s.tapY = y * static_cast<float>(s.h) / static_cast<float>(s.surfH);
    s.taps++;
    int hit = -1;
    for (int i = 0; i < kButtons; ++i) if (ButtonBox(s, i).Has(s.tapX, s.tapY)) hit = i;
    LOGI("tap slot=%{public}d x=%{public}d y=%{public}d button=%{public}d", slot,
         static_cast<int>(s.tapX), static_cast<int>(s.tapY), hit);
    if (hit == kInput) SetIme(true, slot);
    else if (g_imeActive) SetIme(false, slot);
    if (hit == kRoot) SuRequest(s.pkg);
    if (hit == kNext) s.depth++;
    if (hit == kTurn) AskOrientation(slot, s.w > s.h ? 1 : 0);
    if (hit == kExit) { ExitApp(slot); return; }
    if (hit == kOther) {
        const App& o = s.pkg == kApps[1].pkg ? kApps[2] : kApps[1];
        g_events.push_back(std::string("{\"event\":\"CROSS_APP_LAUNCH\",\"packageName\":\"") + o.pkg +
                           "\",\"component\":\"\",\"label\":\"" + o.label + "\",\"taskId\":-1}");
    }
    Dirty(slot);
}

std::string Rpc(const std::string& cmd) {
    static const std::string ok = "{\"ok\":true}", bad = "{\"ok\":false,\"error\":\"uitest\"}";
    std::istringstream in(cmd);
    std::string verb;
    in >> verb;
    std::unique_lock<std::mutex> lk(g_mu);
    if (verb != "GET_TASKS" && verb != "WAIT_FRAME") LOGI("rpc %{public}s", cmd.c_str());
    if (!Booted()) return bad;
    if (verb == "LIST_APPS") {
        std::ostringstream o;
        o << "{\"ok\":true,\"bootCompleted\":true,\"apps\":[";
        const char* sep = "";
        for (const auto& a : kApps) {
            o << sep << "{\"packageName\":\"" << a.pkg << "\",\"component\":\"" << a.pkg << "/.Main\",\"label\":\"" << a.label
              << "\",\"iconFile\":\"" << a.pkg << ".png\",\"resizeable\":true,\"isGame\":" << (a.orientation == 0 ? "true" : "false")
              << ",\"isSystem\":" << (a.system ? "true" : "false") << ",\"orientation\":" << a.orientation
              << ",\"defaultMode\":\"adaptive\"}";
            sep = ",";
        }
        o << "]}";
        return o.str();
    }
    if (verb.rfind("IME_", 0) == 0) {
        std::string arg;
        in >> arg;
        if (verb == "IME_COMMIT") { g_text += UnBase64(arg); g_preedit.clear(); }
        else if (verb == "IME_PREEDIT") g_preedit = arg == "-" ? "" : UnBase64(arg);
        else if (verb == "IME_FINISH_PREEDIT") { g_text += g_preedit; g_preedit.clear(); }
        else if (verb == "IME_DELETE") for (int n = atoi(arg.c_str()); n > 0; --n) PopChar(g_text);
        else if (verb == "IME_ACTION") SetIme(false, g_imeSlot);
        g_cursorSeq++;
        Dirty(g_imeSlot);
        return ok;
    }
    int slot = -1;
    if (verb == "MOVE_TASK") return bad; // The page then falls back to LAUNCH_APP
    in >> slot;
    if (slot < 0 || slot >= kMaxSlots) return ok;
    Slot& s = g_slots[slot];
    if (verb == "CREATE_DISPLAY" || verb == "RESIZE_DISPLAY") {
        in >> s.w >> s.h >> s.dpi;
        Dirty(slot, kRedrawMs);
        return "{\"ok\":true,\"displayId\":" + std::to_string(slot) + "}";
    }
    if (verb == "DESTROY_DISPLAY") { s.depth = 0; s.redrawAt = 0; return ok; }
    if (verb == "SET_INSETS") { in >> s.top >> s.bottom; Dirty(slot, s.redrawAt ? kRedrawMs : 0); return ok; }
    if (verb == "LAUNCH_APP") {
        std::string pkg;
        in >> pkg;
        if (!FindApp(pkg)) return bad;
        if (!s.depth) { s.depth = 1; s.taps = 0; s.tapX = -1; }
        Dirty(slot);
        const App* a = FindApp(pkg);
        if (a->orientation >= 0) AskOrientation(slot, a->orientation);
        return ok;
    }
    if (verb == "CLOSE_APP") { ExitApp(slot); return ok; }
    if (verb == "SEND_KEY") {
        int key = 0;
        in >> key;
        if (key == 4) Back(slot);
        return ok;
    }
    if (verb == "GET_TASKS")
        return s.depth ? "{\"ok\":true,\"tasks\":[{\"packageName\":\"" + s.pkg + "\"}]}" : "{\"ok\":true,\"tasks\":[]}";
    if (verb == "WAIT_FRAME") {
        int ms = 0;
        in >> ms;
        g_cv.wait_for(lk, std::chrono::milliseconds(ms), [&s] { return s.redrawAt == 0; });
        return ok;
    }
    return ok;
}

std::string StatusJson(const std::string& id) {
    SuExpire();
    const bool run = Running() && id == g_runId;
    std::ostringstream o;
    o << "{\"instanceId\":\"" << id << "\",\"running\":" << (run ? "true" : "false");
    if (run)
        o << ",\"pid\":" << getpid() << ",\"paused\":" << (g_paused ? "true" : "false")
          << ",\"wmAgentReady\":" << (Booted() ? "true" : "false") << ",\"frames\":1,\"fps\":60,\"width\":1080,\"height\":2400"
          << ",\"refreshRate\":60,\"guestRotation\":0,\"gpuMode\":\"uitest\",\"gpuRenderer\":\"模拟画面\",\"status\":\""
          << (Booted() ? "运行中（界面测试版）" : "正在启动（界面测试版）") << "\",\"cpuset\":\"\",\"muted\":" << (g_muted ? "true" : "false")
          << ",\"suPending\":" << (g_su.id ? 1 : 0) << ",\"activeProcs\":12,\"containerRssMb\":900,\"hostRssMb\":200,\"graphicsMemMb\":100"
          << ",\"systemCpu\":10,\"appCpu\":5,\"executionTier\":\"tier1s_signed_hsp\"";
    o << "}";
    return o.str();
}

std::string RuntimeJson() {
    std::ostringstream o; // RuntimeStatus describes the old in-process Android, which never runs here
    o << "{\"running\":false,\"paused\":false,\"connected\":false,\"wmAgentReady\":false,\"vsyncActive\":false,\"inputReady\":false,"
         "\"audioActive\":false,\"frames\":0,\"width\":0,\"height\":0,\"fps\":0,\"refreshRate\":60,\"cpuPercent\":0,\"memMb\":0,"
         "\"memLimitMb\":0,\"activeProcs\":0,\"profile\":\"balanced\",\"gpuMode\":\"uitest\",\"syscallMode\":\"adaptive\","
         "\"gpuRenderer\":\"\",\"cpuset\":\"\",\"topology\":\"\",\"statusText\":\"界面测试版\",\"activeInstanceId\":\"\",\"shareDir\":\"\"}";
    return o.str();
}

std::string ImeJson() {
    const Slot& s = g_slots[g_imeSlot];
    const Box b = ButtonBox(s, kInput);
    std::ostringstream o;
    o << "{\"seq\":" << g_imeSeq << ",\"active\":" << (g_imeActive ? "true" : "false") << ",\"slot\":" << g_imeSlot
      << ",\"inputType\":1,\"imeOptions\":6,\"showView\":" << g_imeShow << ",\"cursorSeq\":" << g_cursorSeq
      << ",\"cursorSlot\":" << g_imeSlot << ",\"cursorX\":" << static_cast<int>(b.x + 40) << ",\"cursorY\":" << static_cast<int>(b.y)
      << ",\"cursorH\":" << static_cast<int>(b.h) << ",\"lastTapX\":" << static_cast<int>(s.tapX) << ",\"lastTapY\":"
      << static_cast<int>(s.tapY) << ",\"dispW\":" << s.w << ",\"dispH\":" << s.h << ",\"pkg\":\"" << s.pkg << "\"}";
    return o.str();
}

const char* kCapability =
    "{\"totalCores\":8,\"bigCores\":4,\"mediumCores\":0,\"littleCores\":4,\"maxGuestCores\":6,\"memTotalMb\":12288,"
    "\"memAvailableMb\":6144,\"safeMemBudgetMb\":8192,\"maxSingleInstanceMemMb\":6144,\"freeDiskMb\":32768,\"vulkanSupported\":true,"
    "\"allowNativeResolution\":true,\"perfTier\":\"flagship\",\"executionMode\":\"native\",\"executionTier\":\"tier1s_signed_hsp\","
    "\"executionTierLabel\":\"界面测试版\",\"executionTierDetail\":\"模拟数据，没有真实安卓\",\"phoneTargetBuild\":true,\"wcmAvailable\":false}";

// ---------------------------------------------------------------- NAPI

napi_value Str(napi_env e, const std::string& s) { napi_value v; napi_create_string_utf8(e, s.c_str(), s.size(), &v); return v; }
napi_value Num(napi_env e, double d) { napi_value v; napi_create_double(e, d, &v); return v; }
napi_value Bool(napi_env e, bool b) { napi_value v; napi_get_boolean(e, b, &v); return v; }
napi_value Undef(napi_env e) { napi_value v; napi_get_undefined(e, &v); return v; }
napi_value Json(napi_env e, const std::string& s) {
    napi_value g, j, f, a = Str(e, s), r = nullptr;
    napi_get_global(e, &g);
    napi_get_named_property(e, g, "JSON", &j);
    napi_get_named_property(e, j, "parse", &f);
    napi_call_function(e, j, f, 1, &a, &r);
    return r ? r : Undef(e);
}
napi_value Resolved(napi_env e, napi_value v) {
    napi_deferred d;
    napi_value p;
    napi_create_promise(e, &d, &p);
    napi_resolve_deferred(e, d, v);
    return p;
}

struct Args {
    napi_env env;
    size_t n = 10;
    napi_value v[10] = {};
    Args(napi_env e, napi_callback_info i) : env(e) { napi_get_cb_info(e, i, &n, v, nullptr, nullptr); }
    std::string S(size_t i) const {
        size_t len = 0;
        if (i >= n || napi_get_value_string_utf8(env, v[i], nullptr, 0, &len) != napi_ok) return "";
        std::string s(len, '\0');
        napi_get_value_string_utf8(env, v[i], &s[0], len + 1, &len);
        return s;
    }
    int I(size_t i) const { int32_t x = 0; if (i < n) napi_get_value_int32(env, v[i], &x); return x; }
    bool B(size_t i) const { bool x = false; if (i < n) napi_get_value_bool(env, v[i], &x); return x; }
};

struct Job { napi_async_work work; napi_deferred def; std::function<std::string()> fn; std::string out; };

napi_value Async(napi_env e, std::function<std::string()> fn) {
    auto* j = new Job{ nullptr, nullptr, std::move(fn), "" };
    napi_value p;
    napi_create_promise(e, &j->def, &p);
    napi_create_async_work(e, nullptr, Str(e, "uitest"),
        [](napi_env, void* d) { auto* q = static_cast<Job*>(d); q->out = q->fn(); },
        [](napi_env env, napi_status, void* d) {
            auto* q = static_cast<Job*>(d);
            napi_resolve_deferred(env, q->def, Str(env, q->out));
            napi_delete_async_work(env, q->work);
            delete q;
        }, j, &j->work);
    napi_queue_async_work(e, j->work);
    return p;
}

#define FN(name) napi_value name(napi_env e, napi_callback_info info)
#define LOCK std::lock_guard<std::mutex> lk(g_mu)

FN(F_setSandboxFiles) { Args a(e, info); LOCK; Prepare(a.S(0)); return Undef(e); }
FN(F_getHostCapability) { Args a(e, info); { LOCK; Prepare(a.S(0)); } return Json(e, kCapability); }
FN(F_getStatus) { (void)info; return Json(e, RuntimeJson()); }
FN(F_isWmAgentReady) { (void)info; return Bool(e, false); }
FN(F_daemonStartAsync) {
    Args a(e, info);
    napi_value idv;
    std::string id = "inst_0";
    if (a.n > 0 && napi_get_named_property(e, a.v[0], "instanceId", &idv) == napi_ok) {
        char b[128] = {};
        size_t l = 0;
        if (napi_get_value_string_utf8(e, idv, b, sizeof(b), &l) == napi_ok && l) id = b;
    }
    LOCK;
    g_runId = id;
    g_startMs = NowMs();
    g_paused = false;
    LOGI("start %{public}s", id.c_str());
    return Resolved(e, Str(e, "OK"));
}
void StopAll() {
    g_runId.clear();
    g_su = {};
    g_imeActive = false;
    for (auto& s : g_slots) { s.depth = 0; s.redrawAt = 0; }
}
FN(F_daemonStopAsync) { (void)info; LOCK; StopAll(); return Resolved(e, Str(e, "OK")); }
FN(F_daemonFastKillAll) { (void)info; LOCK; StopAll(); return Undef(e); }
FN(F_daemonIsRunning) { Args a(e, info); LOCK; return Bool(e, Running() && a.S(0) == g_runId); }
FN(F_daemonGetStatus) { Args a(e, info); LOCK; return Str(e, StatusJson(a.S(0))); }
FN(F_daemonListRunning) { (void)info; LOCK; return Str(e, Running() ? "[" + StatusJson(g_runId) + "]" : "[]"); }
FN(F_daemonWmRpcAsync) { Args a(e, info); const std::string c = a.S(1); return Async(e, [c] { return Rpc(c); }); }
FN(F_daemonSuCtl) { Args a(e, info); LOCK; return Str(e, SuCtl(a.S(1))); }
FN(F_moduleCtlAsync) {
    Args a(e, info);
    const std::string base = a.S(0) + "/" + a.S(1), verb = a.S(2), arg = a.S(3);
    { LOCK; g_scriptBase = base; }
    return Async(e, [=] { return svbox_mod::Control(base, verb, arg); });
}
FN(F_daemonPollWmEvents) {
    (void)info;
    LOCK;
    std::string o = "[";
    for (const auto& ev : g_events) o += (o.size() > 1 ? "," : "") + ev;
    g_events.clear();
    return Str(e, o + "]");
}
FN(F_daemonAllocDisplaySlot) { Args a(e, info); LOCK; return Num(e, AllocSlot(a.S(1))); }
FN(F_daemonReleaseDisplaySlot) {
    Args a(e, info);
    LOCK;
    const int i = a.I(1);
    if (i > 0 && i < kMaxSlots) { g_slots[i].pkg.clear(); g_slots[i].depth = 0; }
    return Undef(e);
}
FN(F_daemonSetMuted) { Args a(e, info); LOCK; g_muted = a.B(1); return Undef(e); }
FN(F_daemonSetPausedAsync) { Args a(e, info); LOCK; g_paused = a.B(1); return Resolved(e, Str(e, "OK")); }
FN(F_daemonGetImeState) { (void)info; LOCK; return Str(e, ImeJson()); }
FN(F_getImeState) { (void)info; LOCK; return Json(e, ImeJson()); }
FN(F_daemonGetIconsDir) { (void)info; LOCK; return Str(e, IconsDir()); }
FN(F_getIconsDir) { (void)info; LOCK; return Str(e, IconsDir()); }
FN(F_getDisplayStats) {
    Args a(e, info);
    LOCK;
    const int i = a.I(0);
    const bool in = i >= 0 && i < kMaxSlots && !g_slots[i].pkg.empty();
    const App* p = in ? FindApp(g_slots[i].pkg) : nullptr;
    std::ostringstream o;
    o << "{\"displaySlot\":" << i << ",\"attached\":" << in << ",\"visible\":" << in << ",\"width\":" << (in ? g_slots[i].w : 0)
      << ",\"height\":" << (in ? g_slots[i].h : 0) << ",\"framesPosted\":1,\"fps\":60,\"topBarColor\":"
      << (p ? static_cast<int32_t>(p->color) : 0) << "}";
    return Json(e, o.str());
}
FN(F_getArm32TranslatorInfo) {
    (void)info;
    return Json(e, "{\"installed\":false,\"kind\":\"\",\"name\":\"\",\"version\":\"\",\"license\":\"\",\"path\":\"\",\"sizeBytes\":0,"
                   "\"sha256Short\":\"\",\"builtinQemuReady\":false}");
}

// ---------------------------------------------------------------- XComponent

int SlotOf(OH_NativeXComponent* c) {
    char id[OH_XCOMPONENT_ID_LEN_MAX + 1] = {};
    uint64_t n = sizeof(id);
    if (OH_NativeXComponent_GetXComponentId(c, id, &n) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) return -1;
    const char* p = std::strstr(id, "__slot_");
    const int s = p ? atoi(p + 7) : -1;
    return s < kMaxSlots ? s : -1;
}

void OnSurface(OH_NativeXComponent* c, void* win) {
    const int i = SlotOf(c);
    if (i < 0) return;
    uint64_t w = 0, h = 0;
    OH_NativeXComponent_GetXComponentSize(c, win, &w, &h);
    LOCK;
    Slot& s = g_slots[i];
    s.win = static_cast<OHNativeWindow*>(win);
    s.surfW = static_cast<int>(w);
    s.surfH = static_cast<int>(h);
    LOGI("surface slot=%{public}d %{public}dx%{public}d", i, s.surfW, s.surfH);
    if (!s.w) { s.w = s.surfW; s.h = s.surfH; }
    if (s.depth || i == 0) Dirty(i, s.redrawAt ? kRedrawMs : 0);
}

void OnSurfaceGone(OH_NativeXComponent* c, void* win) {
    const int i = SlotOf(c);
    if (i < 0) return;
    LOCK;
    if (g_slots[i].win == win) g_slots[i].win = nullptr;
}

void OnTouch(OH_NativeXComponent* c, void* win) {
    OH_NativeXComponent_TouchEvent ev = {};
    const int i = SlotOf(c);
    if (i < 0 || OH_NativeXComponent_GetTouchEvent(c, win, &ev) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) return;
    if (ev.type != OH_NATIVEXCOMPONENT_UP) return;
    LOCK;
    Tap(i, ev.x, ev.y);
}

OH_NativeXComponent_Callback g_xc = { OnSurface, OnSurface, OnSurfaceGone, OnTouch };

#include "default_exports.inc"

napi_value Init(napi_env env, napi_value exports) {
    DefineExports(env, exports);
    napi_value xv = nullptr;
    if (napi_get_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &xv) == napi_ok && xv) {
        OH_NativeXComponent* xc = nullptr;
        if (napi_unwrap(env, xv, reinterpret_cast<void**>(&xc)) == napi_ok && xc)
            OH_NativeXComponent_RegisterCallback(xc, &g_xc);
    }
    static std::once_flag once;
    std::call_once(once, [] { std::thread(DrawLoop).detach(); });
    return exports;
}

napi_module g_module = { 1, 0, nullptr, Init, "entry", nullptr, { nullptr } };

} // namespace

extern "C" __attribute__((constructor)) void RegisterEntryModule(void) { napi_module_register(&g_module); }
