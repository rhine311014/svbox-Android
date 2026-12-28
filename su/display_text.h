/* SPDX-License-Identifier: MIT */
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

namespace svbox_su {

// Text chosen by an app or a module that the user reads in a prompt: valid UTF-8
// on one line, without controls or characters that hide or reorder text.
inline std::string DisplayText(const std::string& in, size_t maxChars = 200) {
    std::string out;
    size_t shown = 0;
    for (size_t i = 0; i < in.size();) {
        if (shown == maxChars) { out += "..."; break; }
        const unsigned char c = static_cast<unsigned char>(in[i]);
        const size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        uint32_t cp = len == 1 ? c : len == 2 ? c & 0x1fu : len == 3 ? c & 0x0fu : c & 0x07u;
        bool ok = len != 0 && i + len <= in.size();
        for (size_t k = 1; ok && k < len; ++k) {
            const unsigned char d = static_cast<unsigned char>(in[i + k]);
            ok = (d & 0xc0) == 0x80;
            cp = (cp << 6) | (d & 0x3fu);
        }
        ok = ok && !(len == 2 && cp < 0x80) && !(len == 3 && cp < 0x800) &&
             !(len == 4 && (cp < 0x10000 || cp > 0x10ffff)) && !(cp >= 0xd800 && cp <= 0xdfff);
        ++shown;
        if (!ok) { out += '?'; ++i; continue; }
        const bool hidden = (cp >= 0x7f && cp < 0xa0) || cp == 0xad || cp == 0x61c ||
                            (cp >= 0x200b && cp <= 0x200f) || (cp >= 0x2028 && cp <= 0x202e) ||
                            (cp >= 0x2060 && cp <= 0x206f) || cp == 0xfeff;
        if (cp < 0x20) out += ' ';
        else if (hidden) out += '?';
        else out.append(in, i, len);
        i += len;
    }
    return out;
}

inline std::string JsonString(const std::string& s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += static_cast<char>(c); }
        else if (c < 0x20) {
            char buf[8];
            snprintf(buf, sizeof(buf), "\\u%04x", c);
            out += buf;
        } else out += static_cast<char>(c);
    }
    return out + "\"";
}

} // namespace svbox_su
