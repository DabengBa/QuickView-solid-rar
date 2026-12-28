/*
 * QuickView Solid RAR/CBR Raw-Byte LRU Cache - Unit & Perf Tests
 * Copyright (C) 2026-Present QuickView Contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "pch.h"
#include "gtest/gtest.h"
#include "ArchiveVFS.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <vector>

namespace QuickView {

struct SolidRarTestAccess {
    static bool IsSolid(const RarArchive& arc) {
        return arc.m_isSolid;
    }

    static bool HasSolidState(const RarArchive& arc) {
        std::lock_guard<std::mutex> lock(arc.m_solidMutex);
        return arc.m_solidState != nullptr;
    }

    static size_t CurrentIndex(const RarArchive& arc) {
        std::lock_guard<std::mutex> lock(arc.m_solidMutex);
        if (!arc.m_solidState) return static_cast<size_t>(-1);
        return arc.m_solidState->currentIndex;
    }

    static size_t CachedCount(const RarArchive& arc) {
        std::lock_guard<std::mutex> lock(arc.m_solidMutex);
        if (!arc.m_solidState) return 0;
        size_t count = 0;
        for (const auto& s : arc.m_solidState->cacheSlots) {
            if (s.occupied) ++count;
        }
        return count;
    }

    static size_t CachedBytes(const RarArchive& arc) {
        std::lock_guard<std::mutex> lock(arc.m_solidMutex);
        if (!arc.m_solidState) return 0;
        return arc.m_solidState->cacheTotalBytes;
    }

    static bool IsEntryCached(const RarArchive& arc, size_t entryIndex) {
        std::lock_guard<std::mutex> lock(arc.m_solidMutex);
        if (!arc.m_solidState) return false;
        for (const auto& s : arc.m_solidState->cacheSlots) {
            if (s.occupied && s.entryIndex == entryIndex) return true;
        }
        return false;
    }

    static uint64_t EntryLruSeq(const RarArchive& arc, size_t entryIndex) {
        std::lock_guard<std::mutex> lock(arc.m_solidMutex);
        if (!arc.m_solidState) return 0;
        for (const auto& s : arc.m_solidState->cacheSlots) {
            if (s.occupied && s.entryIndex == entryIndex) return s.lruSeq;
        }
        return 0;
    }

    static bool InjectCacheEntry(const RarArchive& arc, size_t entryIndex, const uint8_t* data, size_t size) {
        std::lock_guard<std::mutex> lock(arc.m_solidMutex);
        if (!arc.m_solidState) {
            arc.m_solidState = std::make_unique<RarArchive::SolidState>();
            arc.m_solidState->Reset(arc.m_mappedFile.data(), arc.m_mappedFile.size());
        }
        return arc.m_solidState->StoreCache(entryIndex, data, size);
    }

    static size_t LookupCacheDirect(const RarArchive& arc, size_t entryIndex, uint8_t* outBuf, size_t outSize) {
        std::lock_guard<std::mutex> lock(arc.m_solidMutex);
        if (!arc.m_solidState) return 0;
        return arc.m_solidState->LookupCache(entryIndex, outBuf, outSize);
    }

    static constexpr size_t MaxCachedEntries() {
        return RarArchive::SolidState::kMaxCachedEntries;
    }

    static constexpr size_t MaxCachedBytes() {
        return RarArchive::SolidState::kMaxCachedBytes;
    }
};

} // namespace QuickView

namespace {

namespace fs = std::filesystem;
using QuickView::IArchive;
using QuickView::RarArchive;
using QuickView::SolidRarTestAccess;
using QuickView::ZipArchive;

std::vector<uint8_t> ReadAllBytes(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) return {};
    const auto sz = ifs.tellg();
    if (sz <= 0) return {};
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(buf.data()), sz)) return {};
    return buf;
}

fs::path FindFixturesDir() {
    std::error_code ec;
#ifdef QV_TEST_SOURCE_DIR
    {
        fs::path p = fs::path(QV_TEST_SOURCE_DIR) / L"tests" / L"fixtures" / L"solid-rar";
        if (fs::is_directory(p, ec) && !ec) return p;
    }
#endif
    auto searchUp = [&](fs::path dir) -> fs::path {
        for (int depth = 0; depth < 8 && !dir.empty(); ++depth) {
            fs::path candidate = dir / L"tests" / L"fixtures" / L"solid-rar";
            if (fs::is_directory(candidate, ec) && !ec) return candidate;
            fs::path parent = dir.parent_path();
            if (parent == dir) break;
            dir = std::move(parent);
        }
        return {};
    };

    wchar_t exePath[MAX_PATH]{};
    DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        fs::path found = searchUp(fs::path(exePath).parent_path());
        if (!found.empty()) return found;
    }
    fs::path cwd = fs::current_path(ec);
    if (!ec) {
        fs::path found = searchUp(cwd);
        if (!found.empty()) return found;
    }
    return {};
}

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::wstring& prefix) {
        std::error_code ec;
        const auto base = fs::temp_directory_path(ec);
        const auto tick = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        const auto pid = static_cast<uint64_t>(GetCurrentProcessId());
        m_dir = base / (prefix + L"_" + std::to_wstring(pid) + L"_" + std::to_wstring(tick));
        fs::create_directories(m_dir, ec);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(m_dir, ec);
    }

    const fs::path& Path() const { return m_dir; }

private:
    fs::path m_dir;
};

fs::path ExpectedPagePath(const fs::path& fixturesDir, size_t index) {
    wchar_t name[32]{};
    swprintf_s(name, L"%03zu.bmp", index);
    return fixturesDir / L"expected" / name;
}

double ComputeMedian(std::vector<double> values) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const size_t n = values.size();
    if (n % 2 == 1) return values[n / 2];
    return 0.5 * (values[n / 2 - 1] + values[n / 2]);
}

} // namespace

// ============================================================================
// R1: Solid RAR/CBR Backward Hit Correctness, Sequential Cursor Preservation,
//     Instance Isolation, and Non-Solid / ZIP Regression
// ============================================================================

TEST(SolidRarRead, BackwardHitPreservesCursorAndMatchesBytesForCbrAndRar) {
    const fs::path fixtures = FindFixturesDir();
    ASSERT_FALSE(fixtures.empty()) << "tests/fixtures/solid-rar not found";

    const fs::path srcCbr = fixtures / L"solid_pages.cbr";
    ASSERT_TRUE(fs::is_regular_file(srcCbr)) << "Missing fixture: " << srcCbr.string();

    ScopedTempDir tmp(L"qv_solid_r1");
    const fs::path copyCbr = tmp.Path() / L"solid_pages.cbr";
    const fs::path copyRar = tmp.Path() / L"solid_pages.rar";
    std::error_code ec;
    ASSERT_TRUE(fs::copy_file(srcCbr, copyCbr, fs::copy_options::overwrite_existing, ec));
    ASSERT_TRUE(fs::copy_file(srcCbr, copyRar, fs::copy_options::overwrite_existing, ec));

    constexpr size_t kIdxA = 1;
    constexpr size_t kIdxB = 5;
    constexpr size_t kIdxC = 6;

    const auto expectedA = ReadAllBytes(ExpectedPagePath(fixtures, kIdxA));
    const auto expectedB = ReadAllBytes(ExpectedPagePath(fixtures, kIdxB));
    const auto expectedC = ReadAllBytes(ExpectedPagePath(fixtures, kIdxC));
    ASSERT_FALSE(expectedA.empty());
    ASSERT_FALSE(expectedB.empty());
    ASSERT_FALSE(expectedC.empty());

    const fs::path paths[2] = { copyCbr, copyRar };
    for (const auto& archivePath : paths) {
        SCOPED_TRACE(archivePath.string());
        auto arc = IArchive::OpenCached(archivePath.wstring());
        ASSERT_NE(arc, nullptr);
        ASSERT_TRUE(arc->IsValid());
        auto* rar = static_cast<RarArchive*>(arc.get());
        ASSERT_NE(rar, nullptr);
        ASSERT_TRUE(SolidRarTestAccess::IsSolid(*rar));
        ASSERT_GE(rar->GetEntryCount(), 20u);
        ASSERT_NE(rar->GetEntry(kIdxA).method, 0u) << "Fixture entry A must be compressed";
        ASSERT_NE(rar->GetEntry(kIdxB).method, 0u) << "Fixture entry B must be compressed";
        ASSERT_NE(rar->GetEntry(kIdxC).method, 0u) << "Fixture entry C must be compressed";

        rar->PurgeState();

        const size_t maxBufSize = (std::max)({ expectedA.size(), expectedB.size(), expectedC.size() }) + 64;
        std::vector<uint8_t> sharedBuf(maxBufSize, 0xCC);

        // Read A (cold)
        std::fill(sharedBuf.begin(), sharedBuf.end(), 0x11);
        const size_t writtenA1 = rar->ExtractEntry(kIdxA, sharedBuf.data(), sharedBuf.size());
        ASSERT_EQ(writtenA1, expectedA.size());
        EXPECT_EQ(std::memcmp(sharedBuf.data(), expectedA.data(), expectedA.size()), 0);
        EXPECT_EQ(SolidRarTestAccess::CurrentIndex(*rar), kIdxA);
        EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(*rar, kIdxA));

        // Mutate caller buffer to ensure cache owns its own bytes
        std::fill(sharedBuf.begin(), sharedBuf.end(), 0xEE);

        // Read B (forward sequential, skipping intermediate entries)
        const size_t writtenB = rar->ExtractEntry(kIdxB, sharedBuf.data(), sharedBuf.size());
        ASSERT_EQ(writtenB, expectedB.size());
        EXPECT_EQ(std::memcmp(sharedBuf.data(), expectedB.data(), expectedB.size()), 0);
        EXPECT_EQ(SolidRarTestAccess::CurrentIndex(*rar), kIdxB);
        EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(*rar, kIdxB));
        // Skipped entries between A and B must NOT be cached
        for (size_t skipped = kIdxA + 1; skipped < kIdxB; ++skipped) {
            EXPECT_FALSE(SolidRarTestAccess::IsEntryCached(*rar, skipped));
        }

        // Read A again (backward jump -> MUST hit cache and preserve cursor at B)
        std::fill(sharedBuf.begin(), sharedBuf.end(), 0xDD);
        const size_t writtenA2 = rar->ExtractEntry(kIdxA, sharedBuf.data(), sharedBuf.size());
        ASSERT_EQ(writtenA2, expectedA.size());
        EXPECT_EQ(std::memcmp(sharedBuf.data(), expectedA.data(), expectedA.size()), 0);
        EXPECT_EQ(SolidRarTestAccess::CurrentIndex(*rar), kIdxB)
            << "Cache hit on backward read must preserve Solid sequential cursor at B";

        // Read C (forward sequential from B -> C)
        std::fill(sharedBuf.begin(), sharedBuf.end(), 0xAA);
        const size_t writtenC = rar->ExtractEntry(kIdxC, sharedBuf.data(), sharedBuf.size());
        ASSERT_EQ(writtenC, expectedC.size());
        EXPECT_EQ(std::memcmp(sharedBuf.data(), expectedC.data(), expectedC.size()), 0);
        EXPECT_EQ(SolidRarTestAccess::CurrentIndex(*rar), kIdxC);
        EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(*rar, kIdxC));
    }
}

TEST(SolidRarRead, IndependentInstancesHaveIsolatedCacheAndCursor) {
    const fs::path fixtures = FindFixturesDir();
    ASSERT_FALSE(fixtures.empty());
    const fs::path srcCbr = fixtures / L"solid_pages.cbr";
    ASSERT_TRUE(fs::is_regular_file(srcCbr));

    const auto expected2 = ReadAllBytes(ExpectedPagePath(fixtures, 2));
    const auto expected4 = ReadAllBytes(ExpectedPagePath(fixtures, 4));
    ASSERT_FALSE(expected2.empty());
    ASSERT_FALSE(expected4.empty());

    RarArchive arc1(srcCbr.wstring());
    RarArchive arc2(srcCbr.wstring());
    ASSERT_TRUE(arc1.IsValid());
    ASSERT_TRUE(arc2.IsValid());
    ASSERT_TRUE(SolidRarTestAccess::IsSolid(arc1));
    ASSERT_TRUE(SolidRarTestAccess::IsSolid(arc2));

    std::vector<uint8_t> buf(expected2.size() + expected4.size(), 0);
    ASSERT_EQ(arc1.ExtractEntry(2, buf.data(), buf.size()), expected2.size());
    EXPECT_EQ(SolidRarTestAccess::CurrentIndex(arc1), 2u);
    EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(arc1, 2));

    // arc2 must start completely cold with no shared cache or cursor
    EXPECT_FALSE(SolidRarTestAccess::HasSolidState(arc2));
    EXPECT_EQ(SolidRarTestAccess::CachedCount(arc2), 0u);
    EXPECT_EQ(SolidRarTestAccess::CurrentIndex(arc2), static_cast<size_t>(-1));

    // Advance arc2 independently to index 4
    ASSERT_EQ(arc2.ExtractEntry(4, buf.data(), buf.size()), expected4.size());
    EXPECT_EQ(std::memcmp(buf.data(), expected4.data(), expected4.size()), 0);
    EXPECT_EQ(SolidRarTestAccess::CurrentIndex(arc2), 4u);
    EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(arc2, 4));
    EXPECT_FALSE(SolidRarTestAccess::IsEntryCached(arc2, 2));

    // arc1 cursor and cache must remain unaffected
    EXPECT_EQ(SolidRarTestAccess::CurrentIndex(arc1), 2u);
    EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(arc1, 2));
    EXPECT_FALSE(SolidRarTestAccess::IsEntryCached(arc1, 4));
}

TEST(SolidRarRead, NonSolidRarAndZipStillExtractCorrectly) {
    const fs::path fixtures = FindFixturesDir();
    ASSERT_FALSE(fixtures.empty());

    const fs::path nonSolidCbr = fixtures / L"non_solid_pages.cbr";
    const fs::path zipCbz = fixtures / L"zip_pages.cbz";
    ASSERT_TRUE(fs::is_regular_file(nonSolidCbr));
    ASSERT_TRUE(fs::is_regular_file(zipCbz));

    const auto expected0 = ReadAllBytes(ExpectedPagePath(fixtures, 0));
    const auto expected3 = ReadAllBytes(ExpectedPagePath(fixtures, 3));
    ASSERT_FALSE(expected0.empty());
    ASSERT_FALSE(expected3.empty());

    {
        RarArchive nonSolid(nonSolidCbr.wstring());
        ASSERT_TRUE(nonSolid.IsValid());
        EXPECT_FALSE(SolidRarTestAccess::IsSolid(nonSolid));
        std::vector<uint8_t> buf((std::max)(expected0.size(), expected3.size()), 0);
        ASSERT_EQ(nonSolid.ExtractEntry(3, buf.data(), buf.size()), expected3.size());
        EXPECT_EQ(std::memcmp(buf.data(), expected3.data(), expected3.size()), 0);
        ASSERT_EQ(nonSolid.ExtractEntry(0, buf.data(), buf.size()), expected0.size());
        EXPECT_EQ(std::memcmp(buf.data(), expected0.data(), expected0.size()), 0);
        EXPECT_FALSE(SolidRarTestAccess::HasSolidState(nonSolid));
    }

    {
        ZipArchive zip(zipCbz.wstring());
        ASSERT_TRUE(zip.IsValid());
        std::vector<uint8_t> buf((std::max)(expected0.size(), expected3.size()), 0);
        ASSERT_EQ(zip.ExtractEntry(3, buf.data(), buf.size()), expected3.size());
        EXPECT_EQ(std::memcmp(buf.data(), expected3.data(), expected3.size()), 0);
        ASSERT_EQ(zip.ExtractEntry(0, buf.data(), buf.size()), expected0.size());
        EXPECT_EQ(std::memcmp(buf.data(), expected0.data(), expected0.size()), 0);
    }
}

// ============================================================================
// R2: LRU Eviction Order, 16-Entry / 24 MiB Caps, Oversize Bypass,
//     Short Buffer Sentinel & Invalid Inputs, Failure Non-Caching,
//     Miss Reset Preserves Other Entries, PurgeState Cold Read
// ============================================================================

TEST(SolidRarCache, LruEvictionRespectsRecentTouchAt16EntryCap) {
    const fs::path fixtures = FindFixturesDir();
    ASSERT_FALSE(fixtures.empty());
    const fs::path srcCbr = fixtures / L"solid_pages.cbr";
    ASSERT_TRUE(fs::is_regular_file(srcCbr));

    RarArchive rar(srcCbr.wstring());
    ASSERT_TRUE(rar.IsValid());
    ASSERT_TRUE(SolidRarTestAccess::IsSolid(rar));
    ASSERT_GE(rar.GetEntryCount(), 18u);
    ASSERT_EQ(SolidRarTestAccess::MaxCachedEntries(), 16u);

    std::vector<uint8_t> buf(64 * 1024, 0);

    // Fill all 16 slots with entries 0..15
    for (size_t i = 0; i < 16; ++i) {
        const auto exp = ReadAllBytes(ExpectedPagePath(fixtures, i));
        ASSERT_FALSE(exp.empty());
        ASSERT_EQ(rar.ExtractEntry(i, buf.data(), buf.size()), exp.size());
        EXPECT_EQ(std::memcmp(buf.data(), exp.data(), exp.size()), 0);
    }
    EXPECT_EQ(SolidRarTestAccess::CachedCount(rar), 16u);
    EXPECT_EQ(SolidRarTestAccess::CurrentIndex(rar), 15u);

    // Touch oldest entry (0) to promote its recency
    const uint64_t seqBeforeTouch = SolidRarTestAccess::EntryLruSeq(rar, 0);
    const auto exp0 = ReadAllBytes(ExpectedPagePath(fixtures, 0));
    ASSERT_EQ(rar.ExtractEntry(0, buf.data(), buf.size()), exp0.size());
    EXPECT_EQ(std::memcmp(buf.data(), exp0.data(), exp0.size()), 0);
    EXPECT_GT(SolidRarTestAccess::EntryLruSeq(rar, 0), seqBeforeTouch);
    EXPECT_EQ(SolidRarTestAccess::CurrentIndex(rar), 15u);

    // Extract entry 16 -> must evict entry 1 (now LRU), keeping entry 0
    const auto exp16 = ReadAllBytes(ExpectedPagePath(fixtures, 16));
    ASSERT_EQ(rar.ExtractEntry(16, buf.data(), buf.size()), exp16.size());
    EXPECT_EQ(std::memcmp(buf.data(), exp16.data(), exp16.size()), 0);

    EXPECT_EQ(SolidRarTestAccess::CachedCount(rar), 16u);
    EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(rar, 0));
    EXPECT_FALSE(SolidRarTestAccess::IsEntryCached(rar, 1));
    EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(rar, 16));
    EXPECT_EQ(SolidRarTestAccess::CurrentIndex(rar), 16u);

    // Backward jump to evicted entry 1 -> miss triggers Reset(), cursor moves to 1,
    // while other cached entries (e.g. 16 and 0) remain cached and still hit!
    const auto exp1 = ReadAllBytes(ExpectedPagePath(fixtures, 1));
    ASSERT_EQ(rar.ExtractEntry(1, buf.data(), buf.size()), exp1.size());
    EXPECT_EQ(std::memcmp(buf.data(), exp1.data(), exp1.size()), 0);
    EXPECT_EQ(SolidRarTestAccess::CurrentIndex(rar), 1u);
    EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(rar, 1));
    EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(rar, 16));

    // Reading cached entry 16 after miss-reset must still hit and keep cursor at 1
    std::fill(buf.begin(), buf.end(), 0x55);
    ASSERT_EQ(rar.ExtractEntry(16, buf.data(), buf.size()), exp16.size());
    EXPECT_EQ(std::memcmp(buf.data(), exp16.data(), exp16.size()), 0);
    EXPECT_EQ(SolidRarTestAccess::CurrentIndex(rar), 1u);
}

TEST(SolidRarCache, ByteBudget24MiBAndOversizeBypass) {
    const fs::path fixtures = FindFixturesDir();
    ASSERT_FALSE(fixtures.empty());
    const fs::path srcCbr = fixtures / L"solid_pages.cbr";
    ASSERT_TRUE(fs::is_regular_file(srcCbr));

    RarArchive rar(srcCbr.wstring());
    ASSERT_TRUE(rar.IsValid());
    ASSERT_EQ(SolidRarTestAccess::MaxCachedBytes(), 24u * 1024u * 1024u);

    constexpr size_t k8MiB = 8u * 1024u * 1024u;
    std::vector<uint8_t> block(k8MiB, 0x31);

    // Insert 3 x 8 MiB = 24 MiB exactly
    block[0] = 0xA1;
    ASSERT_TRUE(SolidRarTestAccess::InjectCacheEntry(rar, 100, block.data(), k8MiB));
    block[0] = 0xB2;
    ASSERT_TRUE(SolidRarTestAccess::InjectCacheEntry(rar, 101, block.data(), k8MiB));
    block[0] = 0xC3;
    ASSERT_TRUE(SolidRarTestAccess::InjectCacheEntry(rar, 102, block.data(), k8MiB));

    EXPECT_EQ(SolidRarTestAccess::CachedCount(rar), 3u);
    EXPECT_EQ(SolidRarTestAccess::CachedBytes(rar), 24u * 1024u * 1024u);

    // Touch entry 100 so entry 101 becomes oldest
    std::vector<uint8_t> out(k8MiB, 0);
    ASSERT_EQ(SolidRarTestAccess::LookupCacheDirect(rar, 100, out.data(), out.size()), k8MiB);
    EXPECT_EQ(out[0], 0xA1);

    // Insert 4th 8 MiB entry -> must evict 101 to keep total <= 24 MiB
    block[0] = 0xD4;
    ASSERT_TRUE(SolidRarTestAccess::InjectCacheEntry(rar, 103, block.data(), k8MiB));
    EXPECT_EQ(SolidRarTestAccess::CachedCount(rar), 3u);
    EXPECT_EQ(SolidRarTestAccess::CachedBytes(rar), 24u * 1024u * 1024u);
    EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(rar, 100));
    EXPECT_FALSE(SolidRarTestAccess::IsEntryCached(rar, 101));
    EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(rar, 102));
    EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(rar, 103));

    // Oversize entry (> 24 MiB) must NOT be cached and must NOT evict existing entries
    std::vector<uint8_t> oversize(24u * 1024u * 1024u + 1u, 0x77);
    EXPECT_FALSE(SolidRarTestAccess::InjectCacheEntry(rar, 200, oversize.data(), oversize.size()));
    EXPECT_EQ(SolidRarTestAccess::CachedCount(rar), 3u);
    EXPECT_EQ(SolidRarTestAccess::CachedBytes(rar), 24u * 1024u * 1024u);
    EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(rar, 100));
    EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(rar, 102));
    EXPECT_TRUE(SolidRarTestAccess::IsEntryCached(rar, 103));

    // Invalid inputs to StoreCache must be rejected cleanly
    EXPECT_FALSE(SolidRarTestAccess::InjectCacheEntry(rar, 201, nullptr, 1024));
    EXPECT_FALSE(SolidRarTestAccess::InjectCacheEntry(rar, 202, block.data(), 0));
    EXPECT_EQ(SolidRarTestAccess::CachedCount(rar), 3u);
}

TEST(SolidRarCache, ShortBufferSentinelAndInvalidInputsDoNotCorruptState) {
    const fs::path fixtures = FindFixturesDir();
    ASSERT_FALSE(fixtures.empty());
    const fs::path srcCbr = fixtures / L"solid_pages.cbr";
    ASSERT_TRUE(fs::is_regular_file(srcCbr));

    RarArchive rar(srcCbr.wstring());
    ASSERT_TRUE(rar.IsValid());

    const auto exp2 = ReadAllBytes(ExpectedPagePath(fixtures, 2));
    ASSERT_GT(exp2.size(), 16u);

    // Cold short buffer: sentinel bytes untouched, state not even needed/corrupted
    std::vector<uint8_t> shortBuf(exp2.size() - 1, 0xA5);
    EXPECT_EQ(rar.ExtractEntry(2, shortBuf.data(), shortBuf.size()), 0u);
    EXPECT_TRUE(std::all_of(shortBuf.begin(), shortBuf.end(), [](uint8_t b) { return b == 0xA5; }));
    EXPECT_FALSE(SolidRarTestAccess::IsEntryCached(rar, 2));

    // Zero buffer size and nullptr and out-of-range index
    EXPECT_EQ(rar.ExtractEntry(2, shortBuf.data(), 0), 0u);
    EXPECT_EQ(rar.ExtractEntry(2, nullptr, exp2.size()), 0u);
    EXPECT_EQ(rar.ExtractEntry(rar.GetEntryCount(), shortBuf.data(), shortBuf.size()), 0u);

    // Populate entry 2 normally
    std::vector<uint8_t> fullBuf(exp2.size(), 0);
    ASSERT_EQ(rar.ExtractEntry(2, fullBuf.data(), fullBuf.size()), exp2.size());
    const uint64_t seqBefore = SolidRarTestAccess::EntryLruSeq(rar, 2);

    // Cached short buffer: still returns 0, sentinel untouched, LRU seq untouched
    std::fill(shortBuf.begin(), shortBuf.end(), 0x5A);
    EXPECT_EQ(rar.ExtractEntry(2, shortBuf.data(), shortBuf.size()), 0u);
    EXPECT_TRUE(std::all_of(shortBuf.begin(), shortBuf.end(), [](uint8_t b) { return b == 0x5A; }));
    EXPECT_EQ(SolidRarTestAccess::EntryLruSeq(rar, 2), seqBefore);
    EXPECT_EQ(SolidRarTestAccess::CurrentIndex(rar), 2u);
}

TEST(SolidRarCache, TruncatedOrIncompleteExtractionIsNotCached) {
    const fs::path fixtures = FindFixturesDir();
    ASSERT_FALSE(fixtures.empty());
    const fs::path srcCbr = fixtures / L"solid_pages.cbr";
    const auto fullArchive = ReadAllBytes(srcCbr);
    ASSERT_GT(fullArchive.size(), 256u);

    // Create a truncated copy that still parses early headers but fails mid-stream
    ScopedTempDir tmp(L"qv_solid_trunc");
    const fs::path truncPath = tmp.Path() / L"truncated.cbr";
    {
        std::ofstream ofs(truncPath, std::ios::binary);
        const size_t cutSize = fullArchive.size() / 2;
        ofs.write(reinterpret_cast<const char*>(fullArchive.data()), static_cast<std::streamsize>(cutSize));
    }

    RarArchive truncRar(truncPath.wstring());
    if (truncRar.IsValid() && truncRar.GetEntryCount() > 0) {
        const size_t lastIdx = truncRar.GetEntryCount() - 1;
        const size_t expectedSize = truncRar.GetEntry(lastIdx).uncompSize;
        std::vector<uint8_t> buf(expectedSize + 64, 0);
        const size_t written = truncRar.ExtractEntry(lastIdx, buf.data(), buf.size());
        if (written != expectedSize) {
            EXPECT_FALSE(SolidRarTestAccess::IsEntryCached(truncRar, lastIdx));
        }
    }
}

TEST(SolidRarCache, PurgeStateReleasesCacheAndForcesColdRead) {
    const fs::path fixtures = FindFixturesDir();
    ASSERT_FALSE(fixtures.empty());
    const fs::path srcCbr = fixtures / L"solid_pages.cbr";
    ASSERT_TRUE(fs::is_regular_file(srcCbr));

    RarArchive rar(srcCbr.wstring());
    ASSERT_TRUE(rar.IsValid());

    const auto exp3 = ReadAllBytes(ExpectedPagePath(fixtures, 3));
    ASSERT_FALSE(exp3.empty());
    std::vector<uint8_t> buf(exp3.size(), 0);

    ASSERT_EQ(rar.ExtractEntry(3, buf.data(), buf.size()), exp3.size());
    EXPECT_TRUE(SolidRarTestAccess::HasSolidState(rar));
    EXPECT_EQ(SolidRarTestAccess::CachedCount(rar), 1u);
    EXPECT_EQ(SolidRarTestAccess::CachedBytes(rar), exp3.size());

    rar.PurgeState();
    EXPECT_FALSE(SolidRarTestAccess::HasSolidState(rar));
    EXPECT_EQ(SolidRarTestAccess::CachedCount(rar), 0u);
    EXPECT_EQ(SolidRarTestAccess::CachedBytes(rar), 0u);
    EXPECT_EQ(SolidRarTestAccess::CurrentIndex(rar), static_cast<size_t>(-1));

    // Cold read after PurgeState must still produce exact bytes and re-populate cache
    std::fill(buf.begin(), buf.end(), 0x7E);
    ASSERT_EQ(rar.ExtractEntry(3, buf.data(), buf.size()), exp3.size());
    EXPECT_EQ(std::memcmp(buf.data(), exp3.data(), exp3.size()), 0);
    EXPECT_TRUE(SolidRarTestAccess::HasSolidState(rar));
    EXPECT_EQ(SolidRarTestAccess::CachedCount(rar), 1u);
    EXPECT_EQ(SolidRarTestAccess::CurrentIndex(rar), 3u);
}

// ============================================================================
// R3: Real Solid RAR/CBR Paired Benchmark (QV_SOLID_BOOK env var required)
// ============================================================================

TEST(SolidRarPerf, Backward) {
    wchar_t envBuf[1024]{};
    const DWORD envLen = GetEnvironmentVariableW(L"QV_SOLID_BOOK", envBuf, 1024);
    if (envLen == 0 || envLen >= 1024) {
        GTEST_SKIP() << "QV_SOLID_BOOK environment variable not set";
    }

    const fs::path rarPath(envBuf);
    ASSERT_TRUE(fs::is_regular_file(rarPath)) << "QV_SOLID_BOOK not found: " << rarPath.string();

    ScopedTempDir tmp(L"qv_solid_perf");
    fs::path cbrPath = rarPath;
    cbrPath.replace_extension(L".cbr");
    if (!fs::is_regular_file(cbrPath)) {
        cbrPath = tmp.Path() / L"book.cbr";
        std::error_code ec;
        ASSERT_TRUE(fs::copy_file(rarPath, cbrPath, fs::copy_options::overwrite_existing, ec));
    }

    constexpr size_t kPrevIdx = 62;
    constexpr size_t kLastIdx = 63;
    constexpr int kPairs = 11;

    const fs::path targets[2] = { rarPath, cbrPath };
    for (const auto& bookPath : targets) {
        SCOPED_TRACE(bookPath.string());
        RarArchive arc(bookPath.wstring());
        ASSERT_TRUE(arc.IsValid());
        ASSERT_TRUE(SolidRarTestAccess::IsSolid(arc)) << "Perf book must be a Solid RAR";
        ASSERT_GE(arc.GetEntryCount(), 64u);
        ASSERT_NE(arc.GetEntry(kPrevIdx).method, 0u) << "Entry 062 must be compressed";
        ASSERT_NE(arc.GetEntry(kLastIdx).method, 0u) << "Entry 063 must be compressed";

        const size_t sz62 = arc.GetEntry(kPrevIdx).uncompSize;
        const size_t sz63 = arc.GetEntry(kLastIdx).uncompSize;
        ASSERT_GT(sz62, 0u);
        ASSERT_GT(sz63, 0u);

        // Reference bytes for entry 062
        std::vector<uint8_t> ref62(sz62, 0);
        arc.PurgeState();
        ASSERT_EQ(arc.ExtractEntry(kPrevIdx, ref62.data(), ref62.size()), sz62);

        std::vector<uint8_t> buf62(sz62, 0);
        std::vector<uint8_t> buf63(sz63, 0);

        auto runPair = [&](double& outHitMs, double& outReplayMs) {
            // Hit round: PurgeState -> read 062 (cached) -> read 063 -> time backward read 062
            arc.PurgeState();
            ASSERT_EQ(arc.ExtractEntry(kPrevIdx, buf62.data(), buf62.size()), sz62);
            ASSERT_EQ(arc.ExtractEntry(kLastIdx, buf63.data(), buf63.size()), sz63);
            ASSERT_EQ(SolidRarTestAccess::CurrentIndex(arc), kLastIdx);
            std::fill(buf62.begin(), buf62.end(), 0xAA);

            const auto t0 = std::chrono::steady_clock::now();
            const size_t hitWritten = arc.ExtractEntry(kPrevIdx, buf62.data(), buf62.size());
            const auto t1 = std::chrono::steady_clock::now();

            ASSERT_EQ(hitWritten, sz62);
            ASSERT_EQ(std::memcmp(buf62.data(), ref62.data(), sz62), 0);
            ASSERT_EQ(SolidRarTestAccess::CurrentIndex(arc), kLastIdx);
            outHitMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

            // Replay control round: PurgeState -> skip 062 by reading 063 directly -> time backward read 062
            arc.PurgeState();
            ASSERT_EQ(arc.ExtractEntry(kLastIdx, buf63.data(), buf63.size()), sz63);
            ASSERT_FALSE(SolidRarTestAccess::IsEntryCached(arc, kPrevIdx));
            ASSERT_EQ(SolidRarTestAccess::CurrentIndex(arc), kLastIdx);
            std::fill(buf62.begin(), buf62.end(), 0x55);

            const auto t2 = std::chrono::steady_clock::now();
            const size_t replayWritten = arc.ExtractEntry(kPrevIdx, buf62.data(), buf62.size());
            const auto t3 = std::chrono::steady_clock::now();

            ASSERT_EQ(replayWritten, sz62);
            ASSERT_EQ(std::memcmp(buf62.data(), ref62.data(), sz62), 0);
            ASSERT_EQ(SolidRarTestAccess::CurrentIndex(arc), kPrevIdx);
            outReplayMs = std::chrono::duration<double, std::milli>(t3 - t2).count();
        };

        // 1 warmup pair
        double warmHit = 0.0, warmReplay = 0.0;
        runPair(warmHit, warmReplay);

        std::vector<double> hitSamples;
        std::vector<double> replaySamples;
        hitSamples.reserve(kPairs);
        replaySamples.reserve(kPairs);

        std::error_code ec;
        const auto fileBytes = fs::file_size(bookPath, ec);
        std::cout << "[SolidRarPerf] ext=" << bookPath.extension().string()
                  << " archiveBytes=" << fileBytes
                  << " entry062Bytes=" << sz62
                  << " warmup(hit=" << std::fixed << std::setprecision(4) << warmHit
                  << "ms, replay=" << warmReplay << "ms)\n";

        for (int i = 0; i < kPairs; ++i) {
            double hitMs = 0.0, replayMs = 0.0;
            runPair(hitMs, replayMs);
            hitSamples.push_back(hitMs);
            replaySamples.push_back(replayMs);
            std::cout << "  pair[" << i << "] hit=" << std::fixed << std::setprecision(4) << hitMs
                      << " ms, replay=" << replayMs << " ms, ratio="
                      << std::setprecision(1) << (hitMs > 0.0 ? (replayMs / hitMs) : 0.0) << "x\n";
        }

        const double hitMedian = ComputeMedian(hitSamples);
        const double replayMedian = ComputeMedian(replaySamples);
        const double speedup = (hitMedian > 0.0) ? (replayMedian / hitMedian) : 0.0;

        std::cout << "[SolidRarPerf] SUMMARY ext=" << bookPath.extension().string()
                  << " hit_median=" << std::fixed << std::setprecision(4) << hitMedian << " ms"
                  << " replay_median=" << replayMedian << " ms"
                  << " speedup=" << std::setprecision(1) << speedup << "x"
                  << " reached_100x=" << (speedup >= 100.0 ? "YES" : "NO") << "\n";

        EXPECT_LT(hitMedian, 1.0);
        EXPECT_GE(speedup, 10.0);
    }
}
