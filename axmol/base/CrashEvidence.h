#pragma once

#include "axmol/platform/PlatformMacros.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ax
{

enum class CrashRecordType : std::uint8_t
{
    Checkpoint = 1,
    Scene = 2,
    Resource = 3,
    Crash = 4,
    Note = 5,
};

enum class CrashStage : std::uint8_t
{
    Unknown = 0,
    Boot = 1,
    EngineInit = 2,
    SceneRequest = 3,
    SceneExit = 4,
    SceneEnter = 5,
    ResourceLookup = 6,
    ResourceOpen = 7,
    ResourceDecode = 8,
    ResourceUpload = 9,
    ResourceReady = 10,
    FrameUpdate = 11,
    FrameRender = 12,
    Shutdown = 13,
    Fault = 14,
};

struct CrashEvidenceFields
{
    std::string_view scene;
    std::string_view phase;
    std::string_view resource;
    std::string_view detail;
};

struct CrashEvidenceConfig
{
    std::string path;
    const std::uint8_t* signingKey = nullptr;
    std::size_t signingKeySize = 0;
    std::uint32_t slotCount = 256;
    std::uint32_t payloadCapacity = 512;
    bool fsyncEachRecord = true;
};

struct CrashEvidenceEntry
{
    std::uint64_t sequence = 0;
    std::int64_t timestampMs = 0;
    CrashRecordType type = CrashRecordType::Checkpoint;
    CrashStage stage = CrashStage::Unknown;
    std::uint16_t flags = 0;
    std::string scene;
    std::string phase;
    std::string resource;
    std::string detail;
    std::array<std::uint8_t, 32> previousMac{};
    std::array<std::uint8_t, 32> mac{};
};

struct CrashEvidenceReport
{
    bool headerValid = false;
    bool intact = false;
    std::uint32_t slotCount = 0;
    std::size_t records = 0;
    std::size_t authenticated = 0;
    std::size_t chainLinks = 0;
    std::uint64_t latestSequence = 0;
    std::vector<std::size_t> invalidSlots;
    std::vector<std::size_t> chainBrokenSlots;
    std::vector<CrashEvidenceEntry> entries;
    std::string error;
};

/**
 * @brief Fixed-size, circular, authenticated crash-state ledger.
 *
 * The file size is bounded by the configured slot count and payload capacity.
 * Every record is sealed with HMAC-SHA256 and linked to the previous record.
 * Verification rejects modified records, reordered slots, and broken chains.
 */
class AX_DLL CrashEvidenceStore
{
public:
    CrashEvidenceStore();
    ~CrashEvidenceStore();

    CrashEvidenceStore(const CrashEvidenceStore&) = delete;
    CrashEvidenceStore& operator=(const CrashEvidenceStore&) = delete;

    bool open(const CrashEvidenceConfig& config);
    void close();
    bool isOpen() const;
    std::string lastError() const;
    std::uint64_t fileCapacityBytes() const;

    std::uint64_t append(CrashRecordType type,
                         CrashStage stage,
                         const CrashEvidenceFields& fields);
    bool flush();

    bool writeCrashMarker(int signalNumber,
                          std::string_view reason,
                          const CrashEvidenceFields& currentState);

    CrashEvidenceReport verify() const;
    static CrashEvidenceReport verifyFile(std::string_view path,
                                          const std::uint8_t* signingKey = nullptr,
                                          std::size_t signingKeySize = 0);

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

/**
 * @brief Process-wide crash trace used by Director and resource loaders.
 */
class AX_DLL CrashTracer
{
public:
    static CrashTracer& instance();

    bool start(const CrashEvidenceConfig& config, bool installSignalHandlers = false);
    void stop();
    bool isActive() const;
    std::string lastError() const;

    void setScene(std::string_view scene,
                  std::string_view phase = {},
                  CrashStage stage = CrashStage::SceneRequest);
    void setStage(CrashStage stage,
                  std::string_view resource = {},
                  std::string_view detail = {});
    void note(std::string_view detail);
    void markCrash(std::string_view reason);

    bool installSignalHandlers();
    void uninstallSignalHandlers();
    void handleCrashSignal(int signalNumber);

    CrashEvidenceReport verify() const;

private:
    CrashTracer();
    ~CrashTracer();
    CrashTracer(const CrashTracer&) = delete;
    CrashTracer& operator=(const CrashTracer&) = delete;

    struct SignalContext;
    std::unique_ptr<SignalContext> _signalContext;
    std::unique_ptr<CrashEvidenceStore> _store;
    mutable std::recursive_mutex _mutex;
    std::string _scene;
    std::string _phase;
    std::string _resource;
    std::string _detail;
    std::string _error;
    CrashStage _stage = CrashStage::Boot;
    bool _signalHandlersInstalled = false;

    void updateSignalContextLocked();
    static void signalTrampoline(int signalNumber);
};

/**
 * @brief RAII marker for application-defined resource loading stages.
 *
 * The constructor records the start stage. If the loading thread crashes before
 * complete() is called, the last durable record still identifies the resource
 * and stage.
 */
class AX_DLL CrashResourceScope
{
public:
    CrashResourceScope(std::string_view resource,
                       CrashStage stage = CrashStage::ResourceDecode,
                       std::string_view detail = {});
    ~CrashResourceScope();

    CrashResourceScope(const CrashResourceScope&) = delete;
    CrashResourceScope& operator=(const CrashResourceScope&) = delete;

    void complete(bool success = true, std::string_view detail = {});

private:
    std::string _resource;
    CrashStage _stage;
    bool _completed = false;
};

}  // namespace ax
