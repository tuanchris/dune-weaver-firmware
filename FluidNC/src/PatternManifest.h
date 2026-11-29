// Copyright (c) 2026 - Dune Weaver
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

// Keeping /patterns/index.json (the prebuilt catalog GET /sand_patterns serves
// verbatim) in step with uploads and deletes: an uploaded pattern is appended to
// it in place (its final "]" becomes ',"<key>"]'), so a file sent while the app is
// closed (a background sync) still shows in every client's list, and a deleted one
// is cut out of it in place (removeAll). Never a parse or rewrite of the whole
// file in RAM: it is ~20-60 KB on a full card and the heap is tight.
// Std-only, unit-tested (FluidNC/tests/PatternManifestTest.cpp).

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>  // ftruncate

namespace PatternManifest {
    inline bool endsWithNoCase(const std::string& s, const char* suffix) {
        size_t n = strlen(suffix);
        if (s.size() < n) {
            return false;
        }
        for (size_t i = 0; i < n; ++i) {
            char a = s[s.size() - n + i], b = suffix[i];
            if (a >= 'A' && a <= 'Z') a = char(a - 'A' + 'a');
            if (a != b) {
                return false;
            }
        }
        return true;
    }

    // The catalog entry for an uploaded file: its path under /patterns
    // ("/sd/patterns/a/b.thr" -> "a/b.thr"), or "" when the catalog doesn't list
    // it (outside /patterns, not a pattern, index.json itself, the previews bundle).
    inline std::string keyFor(const std::string& sdPath) {
        static const char* const roots[] = { "/sd/patterns/", "/patterns/" };
        std::string              key;
        for (const char* root : roots) {
            if (sdPath.compare(0, strlen(root), root) == 0) {
                key = sdPath.substr(strlen(root));
                break;
            }
        }
        if (key.empty() || key.compare(0, 9, "previews/") == 0) {
            return "";
        }
        if (!(endsWithNoCase(key, ".thr") || endsWithNoCase(key, ".gcode") || endsWithNoCase(key, ".gc") || endsWithNoCase(key, ".nc"))) {
            return "";
        }
        return key;
    }

    // `key` as a JSON string literal.
    inline std::string quoted(const std::string& key) {
        std::string out = "\"";
        for (unsigned char c : key) {
            if (c == '"' || c == '\\') {
                out += '\\';
                out += char(c);
            } else if (c < 0x20) {
                static const char hex[] = "0123456789abcdef";
                out += "\\u00";
                out += hex[c >> 4];
                out += hex[c & 15];
            } else {
                out += char(c);
            }
        }
        return out + "\"";
    }

    inline bool isSpace(char c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t'; }

    // Where and what to write to append `quotedKey`, given the catalog's last
    // bytes `tail` (they start at file offset `tailAt`): `text` goes at offset
    // `at`, over the closing "]" and any whitespace after it. false = the tail
    // doesn't end a JSON array the way a catalog does (leave the file alone).
    inline bool append(const std::string& tail, size_t tailAt, const std::string& quotedKey, size_t& at, std::string& text) {
        size_t end = tail.size();
        while (end && isSpace(tail[end - 1])) {
            --end;
        }
        if (!end || tail[end - 1] != ']') {
            return false;
        }
        size_t close = end - 1;
        size_t prev  = close;
        while (prev && isSpace(tail[prev - 1])) {
            --prev;
        }
        if (!prev) {
            return false;  // can't see what precedes "]": not enough tail
        }
        char before = tail[prev - 1];
        if (before == '[') {
            text = quotedKey + "]";
        } else if (before == '"') {
            text = "," + quotedKey + "]";
        } else {
            return false;
        }
        if (text.size() < tail.size() - close) {
            return false;  // more trailing bytes than the write would cover
        }
        at = tailAt + close;
        return true;
    }

    // Offset of the first `needle` in the stream read(buf, max) -> bytes (0 at
    // the end), or -1; searched in `cap`-byte windows that overlap by
    // needle.size() - 1.
    template <class Read>
    long find(Read read, const std::string& needle, char* buf, size_t cap) {
        size_t n = needle.size();
        if (n == 0 || cap < n) {
            return -1;
        }
        size_t have = 0;
        long   base = 0;  // stream offset of buf[0]
        while (true) {
            size_t got = read(buf + have, cap - have);
            if (got == 0) {
                return -1;
            }
            have += got;
            for (size_t i = 0; i + n <= have; ++i) {
                if (buf[i] == needle[0] && memcmp(buf + i, needle.data(), n) == 0) {
                    return base + long(i);
                }
            }
            size_t keep = n - 1 < have ? n - 1 : have;
            memmove(buf, buf + have - keep, keep);
            base += long(have - keep);
            have = keep;
        }
    }

    // Whether `needle` occurs in the stream (find(), without the offset).
    template <class Read>
    bool contains(Read read, const std::string& needle, char* buf, size_t cap) {
        return find(read, needle, buf, cap) >= 0;
    }

    // The bytes [from, to) to cut to drop the element at [at, at + len) from a
    // catalog array, given `win` = the file's bytes from offset `winAt` around it:
    // the element and the comma joining it to a neighbour (the one after it, else
    // the one before), so what is left is still a JSON array. false = not an
    // element of the array (or more whitespace round it than `win` shows).
    inline bool cut(const std::string& win, size_t winAt, size_t at, size_t len, size_t& from, size_t& to) {
        if (at < winAt || at + len > winAt + win.size()) {
            return false;
        }
        size_t s = at - winAt, e = s + len;
        while (s && isSpace(win[s - 1])) {
            --s;
        }
        while (e < win.size() && isSpace(win[e])) {
            ++e;
        }
        if (!s || e == win.size()) {
            return false;
        }
        char before = win[s - 1], after = win[e];
        if (before != '[' && before != ',') {
            return false;
        }
        if (after == ',') {
            from = at;
            to   = winAt + e + 1;
        } else if (after != ']') {
            return false;
        } else if (before == ',') {
            from = winAt + s - 1;
            to   = at + len;
        } else {
            from = at;  // the only element: "[]" is left
            to   = at + len;
        }
        return true;
    }

    // Cut every `quotedKey` element out of the catalog open in `f` ("r+"), in
    // place: the bytes after it move up over it through `buf` and the file is cut
    // short. Returns how many were removed, or -1 when a read, write or cut
    // failed (0 = not listed, or listed in a way cut() won't touch).
    inline int removeAll(FILE* f, const std::string& quotedKey, char* buf, size_t cap) {
        auto read    = [&](char* dst, size_t max) { return fread(dst, 1, max, f); };
        int  removed = 0;
        while (true) {
            if (fseek(f, 0, SEEK_SET) != 0) {
                return -1;
            }
            long at = find(read, quotedKey, buf, cap);
            if (at < 0) {
                return removed;
            }
            if (fseek(f, 0, SEEK_END) != 0) {
                return -1;
            }
            long        size  = ftell(f);
            long        winAt = at > 64 ? at - 64 : 0;
            long        winTo = at + long(quotedKey.size()) + 64 < size ? at + long(quotedKey.size()) + 64 : size;
            std::string win(size_t(winTo - winAt), '\0');
            size_t      from, to;
            if (fseek(f, winAt, SEEK_SET) != 0 || fread(&win[0], 1, win.size(), f) != win.size()) {
                return -1;
            }
            if (!cut(win, size_t(winAt), size_t(at), quotedKey.size(), from, to)) {
                return removed;  // a longer name's tail, or not an array: leave it
            }
            long r = long(to), w = long(from);
            while (r < size) {
                size_t n = size - r < long(cap) ? size_t(size - r) : cap;
                if (fseek(f, r, SEEK_SET) != 0 || fread(buf, 1, n, f) != n || fseek(f, w, SEEK_SET) != 0 || fwrite(buf, 1, n, f) != n) {
                    return -1;
                }
                r += long(n);
                w += long(n);
            }
            if (fflush(f) != 0) {
                return -1;
            }
            if (ftruncate(fileno(f), w) != 0) {
                // Can't cut it short: blank the stale tail instead (whitespace
                // after the "]" is still the same array).
                memset(buf, ' ', cap);
                for (long p = w; p < size; p += long(cap)) {
                    size_t n = size - p < long(cap) ? size_t(size - p) : cap;
                    if (fseek(f, p, SEEK_SET) != 0 || fwrite(buf, 1, n, f) != n) {
                        return -1;
                    }
                }
                if (fflush(f) != 0) {
                    return -1;
                }
            }
            ++removed;
        }
    }
}
