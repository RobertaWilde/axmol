#include <doctest.h>

#include "axmol/base/CrashEvidence.h"

#include <array>
#include <csignal>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <cstdint>
#include <string>
#include <vector>

using namespace ax;

namespace fs = std::filesystem;

namespace
{

std::array<std::uint8_t, 32> makeTestKey(std::uint8_t seed = 1)
{
    std::array<std::uint8_t, 32> key{};
    for (std::size_t i = 0; i < key.size(); ++i)
        key[i] = static_cast<std::uint8_t>(seed + i * 7u);
    return key;
}

struct TemporaryLedger
{
    fs::path directory;
    std::string path;
    std::array<std::uint8_t, 32> key = makeTestKey();

    TemporaryLedger()
    {
        const auto timestamp =
            std::chrono::steady_clock::now().time_since_epoch().count();
        directory = fs::temp_directory_path() /
                    ("axmol-crash-evidence-" + std::to_string(timestamp) + "-" +
                     std::to_string(reinterpret_cast<std::uintptr_t>(this)));
        fs::create_directories(directory);
        path = (directory / "crash-evidence.axce").string();
    }

    ~TemporaryLedger()
    {
        std::error_code error;
        fs::remove_all(directory, error);
    }

    CrashEvidenceConfig config(std::uint32_t slotCount = 8, std::uint32_t payloadCapacity = 128)
    {
        CrashEvidenceConfig result;
        result.path = path;
        result.signingKey = key.data();
        result.signingKeySize = key.size();
        result.slotCount = slotCount;
        result.payloadCapacity = payloadCapacity;
        result.fsyncEachRecord = false;
        return result;
    }

    void flipByteAt(std::size_t offset) const
    {
        std::FILE* file = std::fopen(path.c_str(), "r+b");
        REQUIRE(file != nullptr);
        REQUIRE(std::fseek(file, static_cast<long>(offset), SEEK_SET) == 0);
        const int byte = std::fgetc(file);
        REQUIRE(byte != EOF);
        REQUIRE(std::fseek(file, static_cast<long>(offset), SEEK_SET) == 0);
        REQUIRE(std::fputc(byte ^ 0xFF, file) != EOF);
        REQUIRE(std::fclose(file) == 0);
    }

    void zeroSlot(std::size_t slotIndex, std::uint32_t payloadCapacity = 128) const
    {
        const std::size_t slotSize = 74u + payloadCapacity + 32u;
        const std::uint64_t offset = 64u + static_cast<std::uint64_t>(slotIndex) * slotSize;
        std::vector<std::uint8_t> zeros(slotSize, 0);
        std::FILE* file = std::fopen(path.c_str(), "r+b");
        REQUIRE(file != nullptr);
        REQUIRE(std::fseek(file, static_cast<long>(offset), SEEK_SET) == 0);
        REQUIRE(std::fwrite(zeros.data(), 1, zeros.size(), file) == zeros.size());
        REQUIRE(std::fclose(file) == 0);
    }
};

bool hasRecordType(const CrashEvidenceReport& report, CrashRecordType type)
{
    for (const CrashEvidenceEntry& entry : report.entries)
    {
        if (entry.type == type)
            return true;
    }
    return false;
}

}  // namespace

TEST_SUITE("base/CrashEvidence")
{
    TEST_CASE("records scene and resource state with authenticated chain")
    {
        TemporaryLedger ledger;
        CrashEvidenceStore store;
        REQUIRE(store.open(ledger.config()));
        CHECK_EQ(store.fileCapacityBytes(), 64u + 8u * (74u + 128u + 32u));

        REQUIRE_EQ(store.append(CrashRecordType::Scene, CrashStage::SceneRequest,
                                CrashEvidenceFields{"BattleScene", "replace-requested", "", "start"}),
                   1u);
        REQUIRE_EQ(store.append(CrashRecordType::Resource, CrashStage::ResourceDecode,
                                CrashEvidenceFields{"BattleScene", "scene-entered",
                                                    "assets/textures/hero.png", "decode"}),
                   2u);

        const CrashEvidenceReport report = store.verify();
        CHECK(report.headerValid);
        CHECK(report.intact);
        CHECK_EQ(report.records, 2u);
        CHECK_EQ(report.authenticated, 2u);
        CHECK_EQ(report.chainLinks, 1u);
        CHECK_EQ(report.latestSequence, 2u);
        CHECK_EQ(report.entries[0].scene, "BattleScene");
        CHECK_EQ(report.entries[1].resource, "assets/textures/hero.png");
        CHECK_EQ(report.entries[1].stage, CrashStage::ResourceDecode);
        store.close();

        const CrashEvidenceReport reopened =
            CrashEvidenceStore::verifyFile(ledger.path, ledger.key.data(), ledger.key.size());
        CHECK(reopened.headerValid);
        CHECK(reopened.intact);
        CHECK_EQ(reopened.records, 2u);
    }

    TEST_CASE("continues the sealed chain after restart")
    {
        TemporaryLedger ledger;
        const auto config = ledger.config(4, 96);

        {
            CrashEvidenceStore store;
            REQUIRE(store.open(config));
            for (std::uint64_t sequence = 1; sequence <= 3; ++sequence)
            {
                REQUIRE_NE(store.append(CrashRecordType::Checkpoint, CrashStage::FrameUpdate,
                                        CrashEvidenceFields{"Scene", "frame", "", std::to_string(sequence)}),
                           0u);
            }
            REQUIRE(store.verify().intact);
        }

        {
            CrashEvidenceStore store;
            REQUIRE(store.open(config));
            CHECK_EQ(store.verify().latestSequence, 3u);
            REQUIRE_EQ(store.append(CrashRecordType::Scene, CrashStage::SceneEnter,
                                    CrashEvidenceFields{"NextScene", "entered", "", ""}),
                       4u);
            const CrashEvidenceReport report = store.verify();
            CHECK(report.intact);
            CHECK_EQ(report.chainLinks, 3u);
            CHECK_EQ(report.entries.back().scene, "NextScene");
        }
    }

    TEST_CASE("keeps file and memory-facing record capacity bounded by ring slots")
    {
        TemporaryLedger ledger;
        const auto config = ledger.config(4, 96);
        CrashEvidenceStore store;
        REQUIRE(store.open(config));

        for (int index = 1; index <= 12; ++index)
        {
            const std::string scene = "scene-" + std::to_string(index);
            REQUIRE_NE(store.append(CrashRecordType::Scene, CrashStage::SceneEnter,
                                    CrashEvidenceFields{scene, "phase", "resource", "detail"}),
                       0u);
        }

        const std::uint64_t expectedFileSize = store.fileCapacityBytes();
        CHECK_EQ(static_cast<std::uint64_t>(fs::file_size(ledger.path)), expectedFileSize);

        const CrashEvidenceReport report = store.verify();
        CHECK(report.intact);
        CHECK_EQ(report.records, 4u);
        CHECK_EQ(report.latestSequence, 12u);
        CHECK_EQ(report.entries.front().sequence, 9u);
        CHECK_EQ(report.entries.back().sequence, 12u);
        CHECK_EQ(report.chainLinks, 3u);
    }

    TEST_CASE("truncates oversized fields instead of growing the slot")
    {
        TemporaryLedger ledger;
        CrashEvidenceStore store;
        REQUIRE(store.open(ledger.config(4, 64)));

        const std::string oversizedScene(500, 'x');
        REQUIRE_NE(store.append(CrashRecordType::Scene, CrashStage::SceneRequest,
                                CrashEvidenceFields{oversizedScene, "", "", ""}),
                   0u);

        const CrashEvidenceReport report = store.verify();
        CHECK(report.intact);
        CHECK_EQ(report.records, 1u);
        CHECK((report.entries[0].flags & 1u) != 0);
        CHECK_EQ(report.entries[0].scene.size(), 56u);
    }

    TEST_CASE("rejects tampered bytes and records sealed with another key")
    {
        TemporaryLedger ledger;
        CrashEvidenceStore store;
        REQUIRE(store.open(ledger.config()));
        REQUIRE_NE(store.append(CrashRecordType::Scene, CrashStage::SceneEnter,
                                CrashEvidenceFields{"Original", "", "", ""}),
                   0u);
        store.close();

        ledger.flipByteAt(64 + 74);
        const CrashEvidenceReport tampered =
            CrashEvidenceStore::verifyFile(ledger.path, ledger.key.data(), ledger.key.size());
        CHECK(tampered.headerValid);
        CHECK_FALSE(tampered.intact);
        CHECK_FALSE(tampered.invalidSlots.empty());

        TemporaryLedger otherLedger;
        CrashEvidenceStore otherStore;
        REQUIRE(otherStore.open(otherLedger.config()));
        REQUIRE_NE(otherStore.append(CrashRecordType::Scene, CrashStage::SceneEnter,
                                     CrashEvidenceFields{"Secret", "", "", ""}),
                   0u);
        otherStore.close();

        const std::array<std::uint8_t, 32> wrongKey = makeTestKey(99);
        const CrashEvidenceReport wrongKeyReport =
            CrashEvidenceStore::verifyFile(otherLedger.path, wrongKey.data(), wrongKey.size());
        CHECK_FALSE(wrongKeyReport.intact);
        CHECK_EQ(wrongKeyReport.invalidSlots.size(), 1u);
    }

    TEST_CASE("imports an authenticated crash marker into the chain")
    {
        TemporaryLedger ledger;
        const auto config = ledger.config(4, 128);
        CrashEvidenceStore store;
        REQUIRE(store.open(config));
        REQUIRE_NE(store.append(CrashRecordType::Scene, CrashStage::SceneEnter,
                                CrashEvidenceFields{"BeforeCrashScene", "", "before.png", ""}),
                   0u);
        REQUIRE(store.writeCrashMarker(
            SIGSEGV, "signal=11",
            CrashEvidenceFields{"BeforeCrashScene", "render", "boss-texture.pvr", "signal=11"}));
        store.close();

        const fs::path markerPath = fs::path(ledger.path + ".crash");
        CHECK(fs::exists(markerPath));

        CrashEvidenceStore importer;
        REQUIRE(importer.open(config));
        const CrashEvidenceReport report = importer.verify();
        CHECK(report.intact);
        CHECK(hasRecordType(report, CrashRecordType::Crash));

        bool foundSignal = false;
        for (const CrashEvidenceEntry& entry : report.entries)
        {
            if (entry.type == CrashRecordType::Crash)
            {
                CHECK_EQ(entry.stage, CrashStage::Fault);
                CHECK(entry.detail.find("signal=11") != std::string::npos);
                CHECK_EQ(entry.resource, "boss-texture.pvr");
                foundSignal = true;
            }
        }
        CHECK(foundSignal);
        importer.close();
        CHECK_EQ(fs::file_size(markerPath), 0u);
    }

    TEST_CASE("rejects a deleted record that breaks the hash chain")
    {
        TemporaryLedger ledger;
        CrashEvidenceStore store;
        REQUIRE(store.open(ledger.config(8, 128)));
        for (std::uint64_t sequence = 1; sequence <= 3; ++sequence)
        {
            REQUIRE_NE(store.append(CrashRecordType::Checkpoint, CrashStage::FrameUpdate,
                                    CrashEvidenceFields{"Scene", "phase", "resource",
                                                       std::to_string(sequence)}),
                       0u);
        }
        store.close();

        ledger.zeroSlot(1);
        const CrashEvidenceReport report =
            CrashEvidenceStore::verifyFile(ledger.path, ledger.key.data(), ledger.key.size());
        CHECK(report.headerValid);
        CHECK_FALSE(report.intact);
        CHECK_FALSE(report.chainBrokenSlots.empty());
    }

    TEST_CASE("tracer singleton exposes current scene and resource stage")
    {
        TemporaryLedger ledger;
        REQUIRE(CrashTracer::instance().start(ledger.config(4, 128)));

        CrashTracer::instance().setScene("TracerBattle", "scene-entered");
        CrashTracer::instance().setStage(CrashStage::ResourceDecode, "tracer-asset.png", "decode");
        CrashTracer::instance().markCrash("simulated fatal error");

        const CrashEvidenceReport report = CrashTracer::instance().verify();
        CHECK(report.intact);
        CHECK(hasRecordType(report, CrashRecordType::Crash));

        bool foundResource = false;
        bool foundDecodeStage = false;
        for (const CrashEvidenceEntry& entry : report.entries)
        {
            if (entry.resource == "tracer-asset.png")
            {
                foundResource = true;
                CHECK_EQ(entry.scene, "TracerBattle");
                if (entry.stage == CrashStage::ResourceDecode)
                    foundDecodeStage = true;
            }
        }
        CHECK(foundResource);
        CHECK(foundDecodeStage);
        CrashTracer::instance().stop();
    }

    TEST_CASE("signal context writes and imports a sealed crash marker")
    {
        TemporaryLedger ledger;
        const auto config = ledger.config(4, 128);
        REQUIRE(CrashTracer::instance().start(config));

        CrashTracer::instance().setScene("SignalScene", "frame-render");
        CrashTracer::instance().setStage(CrashStage::ResourceDecode, "signal-asset.png", "decode");
        CrashTracer::instance().handleCrashSignal(SIGSEGV);
        CrashTracer::instance().stop();

        const fs::path markerPath = fs::path(ledger.path + ".crash");
        REQUIRE(fs::file_size(markerPath) > 0u);

        CrashEvidenceStore importer;
        REQUIRE(importer.open(config));
        const CrashEvidenceReport report = importer.verify();
        CHECK(report.intact);
        CHECK(hasRecordType(report, CrashRecordType::Crash));

        bool foundSignalResource = false;
        for (const CrashEvidenceEntry& entry : report.entries)
        {
            if (entry.resource == "signal-asset.png" && entry.type == CrashRecordType::Crash)
            {
                foundSignalResource = true;
                CHECK_EQ(entry.scene, "SignalScene");
                CHECK(entry.detail.find("signal=11") != std::string::npos);
            }
        }
        CHECK(foundSignalResource);
        importer.close();
    }
}
