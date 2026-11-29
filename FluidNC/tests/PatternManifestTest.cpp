// Copyright (c) 2026 - Dune Weaver
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "gtest/gtest.h"
#include "src/PatternManifest.h"

#include <algorithm>
#include <string>

using namespace PatternManifest;

namespace {
    // Apply append() to a whole catalog the way the firmware does: from its last 64 bytes.
    std::string appended(const std::string& file, const std::string& key) {
        size_t      tailAt = file.size() > 64 ? file.size() - 64 : 0;
        size_t      at     = 0;
        std::string text;
        if (!append(file.substr(tailAt), tailAt, quoted(key), at, text)) {
            return "<refused>";
        }
        std::string out = file;
        out.replace(at, std::min(text.size(), out.size() - at), text);
        if (at + text.size() > out.size()) out += text.substr(out.size() - at);
        return out;
    }

    bool found(const std::string& file, const std::string& key, size_t cap) {
        size_t pos  = 0;
        auto   read = [&](char* dst, size_t max) -> size_t {
            size_t n = std::min({ max, size_t(7), file.size() - pos });  // small reads: windows straddle
            memcpy(dst, file.data() + pos, n);
            pos += n;
            return n;
        };
        std::string buf(cap, '\0');
        return contains(read, quoted(key), &buf[0], cap);
    }
}

TEST(PatternManifest, KeyFor) {
    EXPECT_EQ(keyFor("/sd/patterns/owl.thr"), "owl.thr");
    EXPECT_EQ(keyFor("/sd/patterns/custom_patterns/a b.THR"), "custom_patterns/a b.THR");
    EXPECT_EQ(keyFor("/sd/patterns/wipe_in.gcode"), "wipe_in.gcode");
    EXPECT_EQ(keyFor("/sd/patterns/x.nc"), "x.nc");
    EXPECT_EQ(keyFor("/sd/patterns/index.json"), "");
    EXPECT_EQ(keyFor("/sd/patterns/previews/shard-0.zip"), "");
    EXPECT_EQ(keyFor("/sd/patterns/previews/x.thr"), "");
    EXPECT_EQ(keyFor("/sd/playlists/fav.txt"), "");
    EXPECT_EQ(keyFor("/sd/owl.thr"), "");
    EXPECT_EQ(keyFor("/sd/patterns/"), "");
}

TEST(PatternManifest, Quoted) {
    EXPECT_EQ(quoted("owl.thr"), "\"owl.thr\"");
    EXPECT_EQ(quoted("a\"b\\c.thr"), "\"a\\\"b\\\\c.thr\"");
    EXPECT_EQ(quoted(std::string("t\tab.thr")), "\"t\\u0009ab.thr\"");
    EXPECT_EQ(quoted("caf\xc3\xa9.thr"), "\"caf\xc3\xa9.thr\"");  // UTF-8 as is
}

TEST(PatternManifest, AppendsInPlace) {
    EXPECT_EQ(appended("[\"a.thr\",\"b.thr\"]", "c.thr"), "[\"a.thr\",\"b.thr\",\"c.thr\"]");
    EXPECT_EQ(appended("[]", "c.thr"), "[\"c.thr\"]");
    EXPECT_EQ(appended("[ ]\n", "c.thr"), "[ \"c.thr\"]");
    EXPECT_EQ(appended("[\"a.thr\"]\n", "c.thr"), "[\"a.thr\",\"c.thr\"]");
    EXPECT_EQ(appended("[\n  \"a.thr\"\n]\n", "c.thr"), "[\n  \"a.thr\"\n,\"c.thr\"]");
    // A long catalog: only its tail is read.
    std::string big = "[";
    for (int i = 0; i < 500; ++i) big += std::string(i ? "," : "") + "\"pattern-" + std::to_string(i) + ".thr\"";
    big += "]";
    EXPECT_EQ(appended(big, "new.thr"), big.substr(0, big.size() - 1) + ",\"new.thr\"]");
}

TEST(PatternManifest, RefusesWhatIsntACatalog) {
    EXPECT_EQ(appended("", "c.thr"), "<refused>");
    EXPECT_EQ(appended("{\"a\":1}", "c.thr"), "<refused>");
    EXPECT_EQ(appended("[1,2]", "c.thr"), "<refused>");
    EXPECT_EQ(appended("[\"a.thr\"", "c.thr"), "<refused>");  // truncated
    EXPECT_EQ(appended("[\"a.thr\"]" + std::string(40, ' '), "c.thr"), "<refused>");  // more trailing space than the write covers
}

TEST(PatternManifest, Contains) {
    std::string file = "[\"a.thr\",\"owl.thr\",\"custom/owl.thr\",\"owl.thr.bak\"]";
    for (size_t cap : { size_t(16), size_t(64), size_t(512) }) {
        EXPECT_TRUE(found(file, "owl.thr", cap)) << cap;
        EXPECT_TRUE(found(file, "custom/owl.thr", cap)) << cap;
        EXPECT_FALSE(found(file, "wl.thr", cap)) << cap;  // quoted: no partial-name match
        EXPECT_FALSE(found(file, "owl", cap)) << cap;
        EXPECT_FALSE(found(file, "b.thr", cap)) << cap;
    }
    EXPECT_FALSE(found("", "a.thr", 64));
}

namespace {
    // Run removeAll() on `file` in a real FILE* (ftruncate and all); "<failed>" on -1.
    std::string removed(const std::string& file, const std::string& key, size_t cap = 512, int* count = nullptr) {
        FILE* f = tmpfile();
        fwrite(file.data(), 1, file.size(), f);
        fflush(f);
        std::string buf(cap, '\0');
        int         n = removeAll(f, quoted(key), &buf[0], cap);
        if (count) *count = n;
        fseek(f, 0, SEEK_END);
        std::string out(size_t(ftell(f)), '\0');
        fseek(f, 0, SEEK_SET);
        out.resize(fread(&out[0], 1, out.size(), f));
        fclose(f);
        return n < 0 ? "<failed>" : out;
    }
}

TEST(PatternManifest, RemovesInPlace) {
    EXPECT_EQ(removed("[\"a.thr\",\"b.thr\",\"c.thr\"]", "a.thr"), "[\"b.thr\",\"c.thr\"]");
    EXPECT_EQ(removed("[\"a.thr\",\"b.thr\",\"c.thr\"]", "b.thr"), "[\"a.thr\",\"c.thr\"]");
    EXPECT_EQ(removed("[\"a.thr\",\"b.thr\",\"c.thr\"]", "c.thr"), "[\"a.thr\",\"b.thr\"]");
    EXPECT_EQ(removed("[\"a.thr\"]", "a.thr"), "[]");
    EXPECT_EQ(removed("[\"a.thr\"]\n", "a.thr"), "[]\n");
    // Pretty-printed: still an array, whitespace left where it was.
    EXPECT_EQ(removed("[\n  \"a.thr\",\n  \"b.thr\"\n]\n", "b.thr"), "[\n  \"a.thr\"\n]\n");
    EXPECT_EQ(removed("[\n  \"a.thr\",\n  \"b.thr\"\n]\n", "a.thr"), "[\n  \n  \"b.thr\"\n]\n");
    // Exact names only, every copy of one.
    std::string file = "[\"owl.thr\",\"custom/owl.thr\",\"owl.thr.bak\",\"x/owl.thr\",\"owl.thr\"]";
    int         n    = 0;
    EXPECT_EQ(removed(file, "owl.thr", 512, &n), "[\"custom/owl.thr\",\"owl.thr.bak\",\"x/owl.thr\"]");
    EXPECT_EQ(n, 2);
    EXPECT_EQ(removed(file, "custom/owl.thr"), "[\"owl.thr\",\"owl.thr.bak\",\"x/owl.thr\",\"owl.thr\"]");
    EXPECT_EQ(removed(file, "wl.thr", 512, &n), file);
    EXPECT_EQ(n, 0);
    EXPECT_EQ(removed("[\"a\\\"b.thr\",\"c.thr\"]", "a\"b.thr"), "[\"c.thr\"]");  // escaped quote
}

TEST(PatternManifest, RemovesFromALongCatalog) {
    std::string big = "[";
    for (int i = 0; i < 2000; ++i) big += std::string(i ? "," : "") + "\"custom_patterns/pattern-" + std::to_string(i) + ".thr\"";
    big += "]";
    for (size_t cap : { size_t(40), size_t(512) }) {  // 40: every window straddles an entry
        for (int i : { 0, 1, 999, 1998, 1999 }) {
            std::string q    = "\"custom_patterns/pattern-" + std::to_string(i) + ".thr\"";
            size_t      at   = big.find(q);
            std::string want = i == 1999 ? big.substr(0, at - 1) + "]" : big.substr(0, at) + big.substr(at + q.size() + 1);
            EXPECT_EQ(removed(big, "custom_patterns/pattern-" + std::to_string(i) + ".thr", cap), want) << i << " " << cap;
        }
    }
}

TEST(PatternManifest, LeavesWhatIsntACatalogElement) {
    int n = 0;
    EXPECT_EQ(removed("{\"a.thr\":1}", "a.thr", 512, &n), "{\"a.thr\":1}");
    EXPECT_EQ(n, 0);
    EXPECT_EQ(removed("\"a.thr\"", "a.thr", 512, &n), "\"a.thr\"");
    EXPECT_EQ(n, 0);
    EXPECT_EQ(removed("", "a.thr", 512, &n), "");
    EXPECT_EQ(n, 0);
}

TEST(PatternManifest, Cut) {
    size_t from = 0, to = 0;
    std::string w = "xx,\"b.thr\",yy";  // a window from the middle of a big file
    EXPECT_TRUE(cut(w, 1000, 1003, 7, from, to));
    EXPECT_EQ(from, 1003u);
    EXPECT_EQ(to, 1011u);
    EXPECT_FALSE(cut("\"b.thr\",yy", 1000, 1000, 7, from, to));  // can't see what precedes it
    EXPECT_FALSE(cut(",\"b.thr\"", 1000, 1001, 7, from, to));     // nor what follows
    EXPECT_FALSE(cut("[\"b.thr\":1]", 0, 1, 7, from, to));          // an object key
}
