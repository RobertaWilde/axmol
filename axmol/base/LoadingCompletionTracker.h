#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <string_view>

namespace ax
{

/**
 * @brief Fixed-memory completion judge for a engine loading phase.
 *
 * The tracker is a two-level protocol:
 *  - @ref begin() defines the expected dense resource count and batch epoch.
 *  - @ref registerResource() assigns a dense slot and an unforgeable ticket.
 *  - @ref report() accepts one terminal result per slot. A fixed bitmap makes
 *    duplicate callbacks exact and rejection O(1) without per-resource heap
 *    storage.
 *  - The main loop calls @ref update() once per frame, uses @ref frameProgress()
 *    for the bar, and reads @ref snapshot() or @ref diagnosticAt() for causes.
 *
 * The internal storage is bounded by compile-time constants: a 100000-slot
 * terminal bitmap (12504 bytes) plus a fixed diagnostic ring. No container
 * grows with the resource count.
 *
 * @code
 * LoadingCompletionTracker tracker;
 * tracker.begin(manifest.resourceCount());
 * auto ticket = tracker.registerResource();
 *
 * // Loader/worker validates size and checksum, then reports one terminal result:
 * LoadingCompletionTracker::ResourceResult result{ticket};
 * result.outcome = LoadingCompletionTracker::Outcome::Succeeded;
 * result.integrityVerified = true;
 * tracker.report(result);
 *
 * // Engine main-loop update:
 * const bool finished = tracker.update(deltaSeconds);
 * loadingBar->setPercent(tracker.frameProgress() * 100.0f);
 * if (finished)
 * {
 *     // Enter the scene. If snapshot().failed or stalled is set, show retry
 *     // UI and inspect latestDiagnostic() for the observable reason.
 * }
 * @endcode
 *
 * Threading: registerResource(), report(), snapshot(), frameProgress(), and
 * diagnostic access are thread-safe. begin(), reset(), and update() are
 * lifecycle/main-loop calls and are serialized by the engine loop; worker
 * threads may register and report while the main thread polls progress.
 */
class LoadingCompletionTracker
{
public:
    static constexpr uint32_t kMaxResources         = 100000;
    static constexpr uint32_t kBitmapWords          = (kMaxResources + 63u) / 64u;
    static constexpr uint32_t kDiagnosticCapacity    = 48;
    static constexpr uint32_t kMessageCapacity       = 96;
    static constexpr uint64_t kInvalidResource       = std::numeric_limits<uint64_t>::max();

    enum class State : uint8_t
    {
        Idle,
        Active,
        Completed,
        Failed,
        Stalled
    };

    enum class Outcome : uint8_t
    {
        Succeeded,
        Failed,
        Corrupt
    };

    enum class Reason : uint16_t
    {
        None = 0,
        NotStarted,
        InvalidCount,
        EpochMismatch,
        BatchClosed,
        CountLimit,
        InvalidTicket,
        SlotOutOfRange,
        NotRegistered,
        DuplicateCallback,
        InvalidOutcome,
        IntegrityMismatch,
        ResourceFailed,
        ResourceCorrupt,
        BatchFailed,
        StallTimeout
    };

    enum class ReportStatus : uint8_t
    {
        Accepted,
        CorruptTerminal,
        DuplicateCallback,
        Rejected
    };

    struct Ticket
    {
        uint64_t epoch = 0;
        uint64_t slot  = kInvalidResource;
        uint64_t auth  = 0;

        bool valid() const noexcept { return epoch != 0 && slot < kMaxResources; }
    };

    struct ResourceResult
    {
        Ticket ticket;
        Outcome outcome             = Outcome::Succeeded;
        bool integrityVerified      = true;
        uint64_t expectedSize       = 0;
        uint64_t actualSize         = 0;
        uint64_t expectedChecksum    = 0;
        uint64_t actualChecksum      = 0;
        std::string_view detail{};
    };

    struct Diagnostic
    {
        uint64_t sequence  = 0;
        uint64_t epoch     = 0;
        uint64_t resource  = kInvalidResource;
        Reason reason      = Reason::None;
        State state        = State::Idle;
        char message[kMessageCapacity]{};
    };

    struct Snapshot
    {
        State state       = State::Idle;
        uint64_t epoch    = 0;
        uint64_t expected = 0;
        uint64_t registered = 0;
        uint64_t settled  = 0;
        uint64_t succeeded = 0;
        uint64_t failedCount  = 0;
        uint64_t corruptCount = 0;
        uint64_t rejected = 0;
        uint64_t remaining = 0;
        float progress    = 0.0f;
        bool complete     = false;
        bool failed       = false;
        bool stalled      = false;
    };

    struct Options
    {
        double stallTimeoutSeconds = 0.0;  ///< 0 disables the stall watchdog.
        bool validateEvidence      = true;
    };

    using DiagnosticSink = void (*)(const Diagnostic& diagnostic, void* userData) noexcept;

    LoadingCompletionTracker() noexcept
    {
        for (auto& word : _terminalBits)
            word.store(0, std::memory_order_relaxed);
    }

    LoadingCompletionTracker(const LoadingCompletionTracker&)            = delete;
    LoadingCompletionTracker& operator=(const LoadingCompletionTracker&) = delete;

    /**
     * @brief Start a new loading batch.
     * @param expectedCount Planned resource count; must be in [1, kMaxResources].
     * @return true when the batch was initialized. Invalid input is recorded.
     */
    bool begin(uint64_t expectedCount) noexcept
    {
        return begin(expectedCount, Options{});
    }

    bool begin(uint64_t expectedCount, Options options) noexcept
    {
        std::lock_guard<std::mutex> lock(_lifecycleMutex);
        if (expectedCount == 0 || expectedCount > kMaxResources)
        {
            recordDiagnosticLocked(Reason::InvalidCount, kInvalidResource,
                                    "expected resource count is outside [1,100000]", true);
            return false;
        }

        const uint64_t nextEpoch = _epoch.load(std::memory_order_relaxed) + 1;
        _epoch.store(nextEpoch, std::memory_order_release);
        _expected.store(expectedCount, std::memory_order_release);
        _registered.store(0, std::memory_order_release);
        _settled.store(0, std::memory_order_release);
        _succeeded.store(0, std::memory_order_release);
        _failed.store(0, std::memory_order_release);
        _corrupt.store(0, std::memory_order_release);
        _rejected.store(0, std::memory_order_release);
        _state.store(State::Active, std::memory_order_release);
        _stallTimeoutSeconds.store(options.stallTimeoutSeconds, std::memory_order_release);
        _validateEvidence.store(options.validateEvidence, std::memory_order_release);
        _stallSeconds       = 0.0;
        _lastStallRegistered = 0;
        _lastStallSettled   = 0;
        _completionEdge.store(false, std::memory_order_release);
        _batchSecret = generateBatchSecret();

        for (auto& word : _terminalBits)
            word.store(0, std::memory_order_release);
        clearDiagnosticsLocked();
        return true;
    }

    /// @brief Return the tracker to Idle and release all batch state.
    void reset() noexcept
    {
        std::lock_guard<std::mutex> lock(_lifecycleMutex);
        _epoch.store(0, std::memory_order_release);
        _expected.store(0, std::memory_order_release);
        _registered.store(0, std::memory_order_release);
        _settled.store(0, std::memory_order_release);
        _succeeded.store(0, std::memory_order_release);
        _failed.store(0, std::memory_order_release);
        _corrupt.store(0, std::memory_order_release);
        _rejected.store(0, std::memory_order_release);
        _state.store(State::Idle, std::memory_order_release);
        _stallTimeoutSeconds.store(0.0, std::memory_order_release);
        _validateEvidence.store(true, std::memory_order_release);
        _stallSeconds        = 0.0;
        _lastStallRegistered = 0;
        _lastStallSettled   = 0;
        _completionEdge.store(false, std::memory_order_release);
        _batchSecret = 0;

        for (auto& word : _terminalBits)
            word.store(0, std::memory_order_release);
        clearDiagnosticsLocked();
    }

    /**
     * @brief Register one resource and return its dense-slot ticket.
     *
     * Thread-safe. Registration is bounded by the count passed to @ref begin.
     */
    Ticket registerResource() noexcept
    {
        std::lock_guard<std::mutex> lock(_lifecycleMutex);
        const State state = _state.load(std::memory_order_acquire);
        const uint64_t epoch = _epoch.load(std::memory_order_acquire);
        const uint64_t expected = _expected.load(std::memory_order_acquire);
        const uint64_t registered = _registered.load(std::memory_order_acquire);

        if (epoch == 0 || expected == 0 || state == State::Idle)
        {
            recordDiagnosticLocked(Reason::NotStarted, kInvalidResource,
                                    "registerResource called before begin", true);
            return {};
        }
        if (state != State::Active)
        {
            recordDiagnosticLocked(Reason::BatchClosed, registered,
                                    "registerResource received after the batch reached a terminal state", true);
            return {};
        }
        if (registered >= expected || registered >= kMaxResources)
        {
            recordDiagnosticLocked(Reason::CountLimit, registered,
                                   "registration exceeds the planned resource count", true);
            return {};
        }

        Ticket ticket;
        ticket.epoch = epoch;
        ticket.slot  = registered;
        ticket.auth  = makeTicketAuth(epoch, registered, _batchSecret);
        _registered.store(registered + 1, std::memory_order_release);
        return ticket;
    }

    /**
     * @brief Report a terminal load result for a registered ticket.
     *
     * The first valid terminal result owns the slot. Every later callback for
     * the same slot is an exact duplicate and is rejected. Corrupt or
     * evidence-invalid results never contribute to successful completion.
     */
    ReportStatus report(const ResourceResult& result) noexcept
    {
        const Ticket& ticket = result.ticket;
        if (ticket.epoch == 0)
        {
            recordDiagnostic(Reason::InvalidTicket, ticket.slot,
                             "completion ticket has an invalid epoch or slot", true);
            return ReportStatus::Rejected;
        }
        if (ticket.slot >= kMaxResources)
        {
            recordDiagnostic(Reason::SlotOutOfRange, ticket.slot,
                             "completion slot is outside the fixed resource bitmap", true);
            return ReportStatus::Rejected;
        }

        std::lock_guard<std::mutex> lock(_lifecycleMutex);
        const uint64_t epoch = _epoch.load(std::memory_order_acquire);
        const State state = _state.load(std::memory_order_acquire);
        if (epoch == 0 || state == State::Idle)
        {
            recordDiagnosticLocked(Reason::NotStarted, ticket.slot,
                                   "completion received before begin or after reset", true);
            return ReportStatus::Rejected;
        }
        if (ticket.epoch != epoch)
        {
            recordDiagnosticLocked(Reason::EpochMismatch, ticket.slot,
                                    "completion belongs to a previous or unknown batch", true);
            return ReportStatus::Rejected;
        }

        const uint64_t registered = _registered.load(std::memory_order_acquire);
        if (ticket.slot >= registered)
        {
            recordDiagnosticLocked(Reason::NotRegistered, ticket.slot,
                                    "completion references a slot without registration", true);
            return ReportStatus::Rejected;
        }
        if (ticket.auth != makeTicketAuth(epoch, ticket.slot, _batchSecret))
        {
            recordDiagnosticLocked(Reason::InvalidTicket, ticket.slot,
                                    "completion ticket authentication failed", true);
            return ReportStatus::Rejected;
        }
        if (result.outcome != Outcome::Succeeded && result.outcome != Outcome::Failed &&
            result.outcome != Outcome::Corrupt)
        {
            recordDiagnosticLocked(Reason::InvalidOutcome, ticket.slot,
                                    "completion outcome is outside the supported enum", true);
            return ReportStatus::Rejected;
        }

        const uint32_t wordIndex = static_cast<uint32_t>(ticket.slot >> 6);
        const uint64_t bitMask = 1ULL << (ticket.slot & 63ULL);
        std::atomic<uint64_t>& word = _terminalBits[wordIndex];
        const uint64_t previous = word.fetch_or(bitMask, std::memory_order_acq_rel);
        if ((previous & bitMask) != 0)
        {
            recordDiagnosticLocked(Reason::DuplicateCallback, ticket.slot,
                                    "terminal callback for this resource was already accepted", true);
            return ReportStatus::DuplicateCallback;
        }

        bool evidenceValid = result.integrityVerified;
        if (_validateEvidence.load(std::memory_order_acquire))
        {
            if (result.expectedSize != 0 && result.actualSize != 0 &&
                result.expectedSize != result.actualSize)
            {
                evidenceValid = false;
            }
            if (result.expectedChecksum != 0 && result.actualChecksum != 0 &&
                result.expectedChecksum != result.actualChecksum)
            {
                evidenceValid = false;
            }
        }

        if (result.outcome == Outcome::Succeeded && !evidenceValid)
        {
            _corrupt.fetch_add(1, std::memory_order_acq_rel);
            _settled.fetch_add(1, std::memory_order_acq_rel);
            recordDiagnosticLocked(Reason::IntegrityMismatch, ticket.slot,
                                   "successful callback contradicts size or checksum evidence", true);
            evaluateCompletionLocked();
            return ReportStatus::CorruptTerminal;
        }
        if (result.outcome == Outcome::Succeeded)
        {
            _succeeded.fetch_add(1, std::memory_order_acq_rel);
            _settled.fetch_add(1, std::memory_order_acq_rel);
            evaluateCompletionLocked();
            return ReportStatus::Accepted;
        }
        if (result.outcome == Outcome::Failed)
        {
            _failed.fetch_add(1, std::memory_order_acq_rel);
            _settled.fetch_add(1, std::memory_order_acq_rel);
            recordDiagnosticLocked(Reason::ResourceFailed, ticket.slot,
                                   result.detail.empty() ? "resource load failed" : result.detail, false);
            evaluateCompletionLocked();
            return ReportStatus::Accepted;
        }

        _corrupt.fetch_add(1, std::memory_order_acq_rel);
        _settled.fetch_add(1, std::memory_order_acq_rel);
        recordDiagnosticLocked(Reason::ResourceCorrupt, ticket.slot,
                               result.detail.empty() ? "truncated or replaced resource rejected"
                                                      : result.detail,
                               false);
        evaluateCompletionLocked();
        return ReportStatus::CorruptTerminal;
    }

    /**
     * @brief Main-loop frame entry and watchdog tick.
     *
     * Terminal convergence is finalized atomically by the last accepted
     * report. This frame entry performs only an O(1) state read and the
     * optional stall timer, so its per-frame cost does not grow with the
     * resource count.
     * @return true only while the current batch is in Completed state.
     * @param deltaSeconds Frame delta used by the optional stall watchdog.
     */
    bool update(double deltaSeconds = 0.0) noexcept
    {
        const State state = _state.load(std::memory_order_acquire);
        if (state == State::Completed)
            return true;
        if (state != State::Active)
            return false;
        if (deltaSeconds <= 0.0)
            return false;

        const double timeout = _stallTimeoutSeconds.load(std::memory_order_acquire);
        if (timeout <= 0.0)
            return false;

        const uint64_t registered = _registered.load(std::memory_order_acquire);
        const uint64_t settled = _settled.load(std::memory_order_acquire);
        if (registered != _lastStallRegistered || settled != _lastStallSettled)
        {
            _stallSeconds        = 0.0;
            _lastStallRegistered = registered;
            _lastStallSettled   = settled;
        }
        else
        {
            _stallSeconds += deltaSeconds;
            if (_stallSeconds >= timeout)
            {
                _state.store(State::Stalled, std::memory_order_release);
                recordDiagnostic(Reason::StallTimeout, kInvalidResource,
                                 "no registration or terminal progress before watchdog timeout", false);
            }
        }
        return false;
    }

    /// @brief Run one frame and return a consistent-ish atomic snapshot.
    Snapshot tick(double deltaSeconds = 0.0) noexcept
    {
        update(deltaSeconds);
        return snapshot();
    }

    /// @brief Consume the one-shot transition into Completed.
    bool consumeCompletionEdge() noexcept
    {
        return _completionEdge.exchange(false, std::memory_order_acq_rel);
    }

    Snapshot snapshot() const noexcept
    {
        Snapshot result;
        result.state = _state.load(std::memory_order_acquire);
        result.epoch = _epoch.load(std::memory_order_acquire);
        result.expected = _expected.load(std::memory_order_acquire);
        result.registered = _registered.load(std::memory_order_acquire);
        result.succeeded = _succeeded.load(std::memory_order_acquire);
        result.failedCount = _failed.load(std::memory_order_acquire);
        result.corruptCount = _corrupt.load(std::memory_order_acquire);
        result.rejected = _rejected.load(std::memory_order_acquire);
        result.settled = _settled.load(std::memory_order_acquire);

        const uint64_t missingRegistration =
            result.expected > result.registered ? result.expected - result.registered : 0;
        const uint64_t pendingTerminal =
            result.registered > result.settled ? result.registered - result.settled : 0;
        result.remaining = missingRegistration + pendingTerminal;

        if (result.expected != 0)
        {
            const float ratio = static_cast<float>(result.settled) / static_cast<float>(result.expected);
            result.progress = ratio < 0.0f ? 0.0f : (ratio > 1.0f ? 1.0f : ratio);
        }
        result.complete = result.state == State::Completed;
        result.failed = result.state == State::Failed;
        result.stalled = result.state == State::Stalled;
        return result;
    }

    float progress() const noexcept { return snapshot().progress; }
    float frameProgress() const noexcept
    {
        const uint64_t expected = _expected.load(std::memory_order_acquire);
        if (expected == 0)
            return 0.0f;
        return static_cast<float>(_settled.load(std::memory_order_acquire)) / static_cast<float>(expected);
    }
    uint64_t settledCount() const noexcept { return _settled.load(std::memory_order_acquire); }
    State state() const noexcept { return _state.load(std::memory_order_acquire); }
    bool isComplete() const noexcept { return _state.load(std::memory_order_acquire) == State::Completed; }
    uint64_t epoch() const noexcept { return _epoch.load(std::memory_order_acquire); }

    State getState() const noexcept { return state(); }
    float getProgress() const noexcept { return frameProgress(); }
    bool isCompleted() const noexcept { return isComplete(); }
    Snapshot getSnapshot() const noexcept { return snapshot(); }

    void setDiagnosticSink(DiagnosticSink sink, void* userData = nullptr) noexcept
    {
        _diagnosticSink.store(sink, std::memory_order_release);
        _diagnosticSinkUser.store(userData, std::memory_order_release);
    }

    uint32_t diagnosticCount() const noexcept
    {
        std::lock_guard<std::mutex> lock(_diagnosticMutex);
        return _diagnosticStored;
    }

    /// @brief Read diagnostics newest-first; index 0 is the newest record.
    bool diagnosticAt(uint32_t index, Diagnostic& output) const noexcept
    {
        std::lock_guard<std::mutex> lock(_diagnosticMutex);
        if (index >= _diagnosticStored)
            return false;
        const uint32_t newest = (_diagnosticHead + kDiagnosticCapacity - 1u) % kDiagnosticCapacity;
        const uint32_t position = (newest + kDiagnosticCapacity - index) % kDiagnosticCapacity;
        output = _diagnostics[position];
        return true;
    }

    bool latestDiagnostic(Diagnostic& output) const noexcept { return diagnosticAt(0, output); }

    static constexpr uint32_t diagnosticCapacity() noexcept { return kDiagnosticCapacity; }
    static constexpr size_t fixedStorageBytes() noexcept { return sizeof(LoadingCompletionTracker); }

private:
    void evaluateCompletionLocked() noexcept
    {
        if (_state.load(std::memory_order_acquire) != State::Active)
            return;

        const uint64_t expected = _expected.load(std::memory_order_acquire);
        const uint64_t registered = _registered.load(std::memory_order_acquire);
        const uint64_t settled = _settled.load(std::memory_order_acquire);
        if (expected == 0 || registered != expected || settled != expected)
            return;

        const uint64_t failed = _failed.load(std::memory_order_acquire);
        const uint64_t corrupt = _corrupt.load(std::memory_order_acquire);
        if (failed == 0 && corrupt == 0)
        {
            _state.store(State::Completed, std::memory_order_release);
            _completionEdge.store(true, std::memory_order_release);
        }
        else
        {
            _state.store(State::Failed, std::memory_order_release);
            recordDiagnostic(Reason::BatchFailed, kInvalidResource,
                             "all resources settled; failed or corrupt resources block completion", false);
        }
    }

    static uint64_t mix64(uint64_t value) noexcept
    {
        value += 0x9e3779b97f4a7c15ULL;
        value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
        value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
        return value ^ (value >> 31);
    }

    uint64_t generateBatchSecret() noexcept
    {
        const uint64_t now = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        const uint64_t address = reinterpret_cast<uintptr_t>(this);
        static std::atomic<uint64_t> batchCounter{0};
        const uint64_t sequence = batchCounter.fetch_add(1, std::memory_order_relaxed);
        const uint64_t secret = mix64(now ^ address ^ (sequence + 0xd1b54a32d192ed03ULL));
        return secret != 0 ? secret : 0x123456789abcdef0ULL;
    }

    static uint64_t makeTicketAuth(uint64_t epoch, uint64_t slot, uint64_t secret) noexcept
    {
        const uint64_t slotMix = mix64(epoch + slot * 0x9e3779b97f4a7c15ULL + 0x243f6a8885a308d3ULL);
        return mix64(secret ^ slotMix);
    }

    static void appendMessage(Diagnostic& diagnostic, std::string_view message) noexcept
    {
        const size_t length = message.size() < kMessageCapacity - 1 ? message.size()
                                                                    : kMessageCapacity - 1;
        if (length != 0 && message.data() != nullptr)
            std::memcpy(diagnostic.message, message.data(), length);
        diagnostic.message[length] = '\0';
    }

    void clearDiagnosticsLocked() noexcept
    {
        std::lock_guard<std::mutex> lock(_diagnosticMutex);
        _diagnostics.fill(Diagnostic{});
        _diagnosticHead = 0;
        _diagnosticStored = 0;
        _diagnosticSequence.store(0, std::memory_order_relaxed);
    }

    void recordDiagnosticLocked(Reason reason, uint64_t resource, std::string_view message,
                                bool rejectedSignal) noexcept
    {
        recordDiagnostic(reason, resource, message, rejectedSignal);
    }

    void recordDiagnostic(Reason reason, uint64_t resource, std::string_view message,
                          bool rejectedSignal) noexcept
    {
        Diagnostic diagnostic{};
        diagnostic.sequence = _diagnosticSequence.fetch_add(1, std::memory_order_relaxed) + 1;
        diagnostic.epoch = _epoch.load(std::memory_order_relaxed);
        diagnostic.resource = resource;
        diagnostic.reason = reason;
        diagnostic.state = _state.load(std::memory_order_relaxed);
        appendMessage(diagnostic, message);

        {
            std::lock_guard<std::mutex> lock(_diagnosticMutex);
            _diagnostics[_diagnosticHead] = diagnostic;
            _diagnosticHead = static_cast<uint32_t>((_diagnosticHead + 1u) % kDiagnosticCapacity);
            if (_diagnosticStored < kDiagnosticCapacity)
                ++_diagnosticStored;
        }

        if (rejectedSignal)
            _rejected.fetch_add(1, std::memory_order_relaxed);

        const DiagnosticSink sink = _diagnosticSink.load(std::memory_order_acquire);
        if (sink != nullptr)
            sink(diagnostic, _diagnosticSinkUser.load(std::memory_order_acquire));
    }

    std::mutex _lifecycleMutex;
    mutable std::mutex _diagnosticMutex;

    std::atomic<State> _state{State::Idle};
    std::atomic<uint64_t> _epoch{0};
    std::atomic<uint64_t> _expected{0};
    std::atomic<uint64_t> _registered{0};
    std::atomic<uint64_t> _settled{0};
    std::atomic<uint64_t> _succeeded{0};
    std::atomic<uint64_t> _failed{0};
    std::atomic<uint64_t> _corrupt{0};
    std::atomic<uint64_t> _rejected{0};
    std::atomic<bool> _completionEdge{false};
    std::atomic<double> _stallTimeoutSeconds{0.0};
    std::atomic<bool> _validateEvidence{true};

    std::array<std::atomic<uint64_t>, kBitmapWords> _terminalBits{};

    std::array<Diagnostic, kDiagnosticCapacity> _diagnostics{};
    uint32_t _diagnosticHead = 0;
    uint32_t _diagnosticStored = 0;
    std::atomic<uint64_t> _diagnosticSequence{0};

    std::atomic<DiagnosticSink> _diagnosticSink{nullptr};
    std::atomic<void*> _diagnosticSinkUser{nullptr};

    uint64_t _batchSecret = 0;
    double _stallSeconds = 0.0;
    uint64_t _lastStallRegistered = 0;
    uint64_t _lastStallSettled = 0;
};

}  // namespace ax
