#include <gtest/gtest.h>

#include "src/RingLogBuf.h"

#include <memory>
#include <string>

namespace {
    std::unique_ptr<RingLogBuf> fresh() { return std::unique_ptr<RingLogBuf>(new RingLogBuf()); }  // zeroed

    void put(RingLogBuf& r, const std::string& s) {
        for (char c : s) {
            r.push(c);
        }
    }

    // Dump the way /sand_log does: fix the end once, copy in small chunks.
    std::string dump(const RingLogBuf& r, size_t chunk = 7) {
        uint32_t    end = r.total;
        uint32_t    pos = r.dumpStart();
        std::string out;
        char        tmp[64];
        size_t      n;
        while ((n = r.read(pos, end, tmp, chunk)) > 0) {
            out.append(tmp, n);
        }
        return out;
    }
}

TEST(RingLogBuf, DumpsEverythingBeforeTheWrap) {
    auto r = fresh();
    put(*r, "one\ntwo\n");
    EXPECT_EQ(dump(*r), "one\ntwo\n");
}

TEST(RingLogBuf, AfterTheWrapStartsOnALineBoundary) {
    auto        r    = fresh();
    std::string line = "0123456789abcde\n";  // 16 bytes
    for (size_t i = 0; i < RingLogBuf::kCap / line.size() + 3; i++) {
        put(*r, line);
    }
    put(*r, "x");  // misalign so the oldest line is partial
    std::string d = dump(*r);
    ASSERT_FALSE(d.empty());
    EXPECT_EQ(d.substr(0, line.size()), line);
    EXPECT_EQ(d.back(), 'x');
    EXPECT_LE(d.size(), RingLogBuf::kCap);
}

TEST(RingLogBuf, LinesWrittenDuringTheDumpAreNotChased) {
    auto r = fresh();
    put(*r, "a\nb\n");
    uint32_t end = r->total;
    uint32_t pos = r->dumpStart();
    char     tmp[2];
    std::string out;
    size_t      n;
    while ((n = r->read(pos, end, tmp, sizeof(tmp))) > 0) {
        out.append(tmp, n);
        put(*r, "late\n");  // e.g. a Low memory warning logged by the send itself
    }
    EXPECT_EQ(out, "a\nb\n");
}

TEST(RingLogBuf, ALappedReaderResyncsToTheNextLine) {
    auto r = fresh();
    put(*r, "first\n");
    uint32_t pos = r->dumpStart();
    // The writer laps the reader by more than the whole ring.
    std::string line = "LINE-xx\n";
    for (size_t i = 0; i < RingLogBuf::kCap / line.size() + 5; i++) {
        put(*r, line);
    }
    put(*r, "tail\n");
    char   tmp[64];
    size_t n = r->read(pos, r->total, tmp, sizeof(tmp));
    ASSERT_GT(n, 0u);
    EXPECT_EQ(std::string(tmp, 8), line);  // whole lines only
}

TEST(RingLogBuf, AReaderLappedPastItsEndStops) {
    auto r = fresh();
    put(*r, "x\n");
    uint32_t end = r->total;
    uint32_t pos = r->dumpStart();
    for (size_t i = 0; i < RingLogBuf::kCap * 2; i++) {
        r->push('y');
    }
    char tmp[8];
    EXPECT_EQ(r->read(pos, end, tmp, sizeof(tmp)), 0u);
}

TEST(RingLogBuf, SurvivesTheTotalCounterWrapping) {
    auto r   = fresh();
    r->total = UINT32_MAX - 3;  // a long-lived board: 4 GiB of log
    put(*r, "ab\ncd\nef\n");
    uint32_t end = r->total;
    uint32_t pos = end - 6;
    char     tmp[16];
    size_t   n = r->read(pos, end, tmp, sizeof(tmp));
    EXPECT_EQ(std::string(tmp, n), "cd\nef\n");
}

TEST(RingLogBuf, LinesBeforeThisBootAreMarkedPrev) {
    auto r = fresh();
    put(*r, "[+7] old\n=== reboot (panic) ===\n");
    r->sessionStart = r->total;
    put(*r, "[+0] new\n");
    uint32_t    end = r->total;
    uint32_t    pos = r->dumpStart();
    std::string out;
    char        tmp[8];  // small chunks: the prefix must not split from its line
    size_t      n;
    while ((n = r->read(pos, end, tmp, sizeof(tmp), true)) > 0) {
        out.append(tmp, n);
    }
    EXPECT_EQ(out, "prev [+7] old\n=== reboot (panic) ===\n[+0] new\n");
    EXPECT_EQ(dump(*r), "[+7] old\n=== reboot (panic) ===\n[+0] new\n");  // files stay raw
}

TEST(RingLogBuf, ABufferTooSmallForThePrefixStillProgresses) {
    auto r = fresh();
    put(*r, "[+7] x\n");
    r->sessionStart = r->total;
    uint32_t    end = r->total;
    uint32_t    pos = r->dumpStart();
    std::string out;
    char        tmp[3];
    size_t      n;
    while ((n = r->read(pos, end, tmp, sizeof(tmp), true)) > 0) {
        out.append(tmp, n);
    }
    EXPECT_EQ(out, "[+7] x\n");  // raw rather than a stall
}
