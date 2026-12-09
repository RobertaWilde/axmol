#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

#include <doctest.h>

#include "axmol/base/LoadingCompletionTracker.h"

using namespace ax;

namespace
{

bool hasDiagnosticReason(const LoadingCompletionTracker& tracker, LoadingCompletionTracker::Reason reason)
{
    const uint32_t count = tracker.diagnosticCount();
    for (uint32_t index = 0; index < count; ++index)
    {
        LoadingCompletionTracker::Diagnostic diagnostic{};
        if (tracker.diagnosticAt(index, diagnostic) && diagnostic.reason == reason)
            return true;
    }
    return false;
}

bool containsValue(const std::vector<uint64_t>& values, uint64_t value)
{
    for (const uint64_t candidate : values)
    {
        if (candidate == value)
            return true;
    }
    return false;
}

}  // namespace

TEST_SUITE("base/LoadingCompletionTracker")
{
    TEST_CASE("converges for resource counts from ten to one hundred thousand")
    {
        const std::vector<uint64_t> counts = {10, 100, 1000, 100000};
        for (const uint64_t count : counts)
        {
            LoadingCompletionTracker tracker;
            CHECK(tracker.begin(count));

            for (uint64_t resource = 0; resource < count; ++resource)
            {
                const LoadingCompletionTracker::Ticket ticket = tracker.registerResource();
                REQUIRE(ticket.valid());
                CHECK(tracker.report(LoadingCompletionTracker::ResourceResult{ticket}) ==
                      LoadingCompletionTracker::ReportStatus::Accepted);
            }

            const LoadingCompletionTracker::Snapshot snapshot = tracker.snapshot();
            CHECK(snapshot.expected == count);
            CHECK(snapshot.registered == count);
            CHECK(snapshot.succeeded == count);
            CHECK(snapshot.settled == count);
            CHECK(snapshot.remaining == 0);
            CHECK(snapshot.progress == doctest::Approx(1.0f));
            CHECK(tracker.update(0.0));
            CHECK(tracker.isComplete());
            CHECK(tracker.isCompleted());
            CHECK(tracker.getState() == LoadingCompletionTracker::State::Completed);
            CHECK(tracker.getProgress() == doctest::Approx(1.0f));
            CHECK(tracker.getSnapshot().complete);
        }

        CHECK(LoadingCompletionTracker::fixedStorageBytes() <= 32u * 1024u);
        MESSAGE("LoadingCompletionTracker fixed object storage: ",
                LoadingCompletionTracker::fixedStorageBytes(), " bytes");
    }

    TEST_CASE("reports intermediate progress without completing early")
    {
        LoadingCompletionTracker tracker;
        REQUIRE(tracker.begin(1000));

        for (uint64_t resource = 0; resource < 500; ++resource)
        {
            const auto ticket = tracker.registerResource();
            REQUIRE(tracker.report({ticket}) == LoadingCompletionTracker::ReportStatus::Accepted);
        }

        const auto snapshot = tracker.snapshot();
        CHECK(snapshot.progress == doctest::Approx(0.5f));
        CHECK(tracker.frameProgress() == doctest::Approx(0.5f));
        CHECK(tracker.settledCount() == 500);
        CHECK_FALSE(tracker.update());
        CHECK_FALSE(tracker.isComplete());
        CHECK(snapshot.remaining == 500);
    }

    TEST_CASE("truncated and replaced resources converge to failure not completion")
    {
        constexpr uint64_t count = 1000;
        const std::vector<uint64_t> truncated = {3, 17, 999};
        const std::vector<uint64_t> replaced  = {42, 512};

        LoadingCompletionTracker tracker;
        REQUIRE(tracker.begin(count));

        for (uint64_t resource = 0; resource < count; ++resource)
        {
            const LoadingCompletionTracker::Ticket ticket = tracker.registerResource();
            REQUIRE(ticket.valid());

            if (containsValue(truncated, resource))
            {
                LoadingCompletionTracker::ResourceResult result{
                    ticket, LoadingCompletionTracker::Outcome::Corrupt, false};
                result.detail = "truncated resource payload";
                CHECK(tracker.report(result) == LoadingCompletionTracker::ReportStatus::CorruptTerminal);
            }
            else if (containsValue(replaced, resource))
            {
                LoadingCompletionTracker::ResourceResult result;
                result.ticket             = ticket;
                result.outcome            = LoadingCompletionTracker::Outcome::Succeeded;
                result.integrityVerified  = false;
                result.expectedSize       = 4096;
                result.actualSize         = 64;
                result.expectedChecksum   = 0x1111111111111111ULL;
                result.actualChecksum     = 0x2222222222222222ULL;
                result.detail             = "replaced resource has mismatched identity";
                CHECK(tracker.report(result) == LoadingCompletionTracker::ReportStatus::CorruptTerminal);
            }
            else
            {
                CHECK(tracker.report({ticket}) == LoadingCompletionTracker::ReportStatus::Accepted);
            }
        }

        CHECK_FALSE(tracker.update());
        const auto snapshot = tracker.snapshot();
        CHECK(snapshot.state == LoadingCompletionTracker::State::Failed);
        CHECK(snapshot.failed);
        CHECK_FALSE(snapshot.complete);
        CHECK(snapshot.succeeded == count - truncated.size() - replaced.size());
        CHECK(snapshot.corruptCount == truncated.size() + replaced.size());
        CHECK(snapshot.failedCount == 0);
        CHECK(snapshot.remaining == 0);
        CHECK(hasDiagnosticReason(tracker, LoadingCompletionTracker::Reason::ResourceCorrupt));
        CHECK(hasDiagnosticReason(tracker, LoadingCompletionTracker::Reason::IntegrityMismatch));
        CHECK(hasDiagnosticReason(tracker, LoadingCompletionTracker::Reason::BatchFailed));

        CHECK_FALSE(tracker.update());
        CHECK(tracker.state() == LoadingCompletionTracker::State::Failed);
    }

    TEST_CASE("stall watchdog gives an observable blocked verdict")
    {
        LoadingCompletionTracker::Options options;
        options.stallTimeoutSeconds = 0.02;

        LoadingCompletionTracker tracker;
        REQUIRE(tracker.begin(10, options));

        for (uint64_t resource = 0; resource < 9; ++resource)
        {
            const auto ticket = tracker.registerResource();
            REQUIRE(tracker.report({ticket}) == LoadingCompletionTracker::ReportStatus::Accepted);
        }

        bool stalled = false;
        for (int frame = 0; frame < 100; ++frame)
        {
            tracker.update(0.001);
            if (tracker.state() == LoadingCompletionTracker::State::Stalled)
            {
                stalled = true;
                break;
            }
        }

        CHECK(stalled);
        const auto snapshot = tracker.snapshot();
        CHECK(snapshot.stalled);
        CHECK_FALSE(snapshot.complete);
        CHECK(snapshot.remaining == 1);
        CHECK(hasDiagnosticReason(tracker, LoadingCompletionTracker::Reason::StallTimeout));
    }

    TEST_CASE("forged signals and repeated callbacks are rejected safely")
    {
        LoadingCompletionTracker tracker;

        CHECK(tracker.report(LoadingCompletionTracker::ResourceResult{}) ==
              LoadingCompletionTracker::ReportStatus::Rejected);
        CHECK(hasDiagnosticReason(tracker, LoadingCompletionTracker::Reason::InvalidTicket));

        CHECK(tracker.report({LoadingCompletionTracker::Ticket{1, 0, 0}}) ==
              LoadingCompletionTracker::ReportStatus::Rejected);
        CHECK(hasDiagnosticReason(tracker, LoadingCompletionTracker::Reason::NotStarted));

        REQUIRE(tracker.begin(10));
        const uint64_t epoch = tracker.epoch();

        CHECK(tracker.report({LoadingCompletionTracker::Ticket{epoch + 1, 0, 0}}) ==
              LoadingCompletionTracker::ReportStatus::Rejected);
        CHECK(hasDiagnosticReason(tracker, LoadingCompletionTracker::Reason::EpochMismatch));

        CHECK(tracker.report({LoadingCompletionTracker::Ticket{epoch, LoadingCompletionTracker::kMaxResources, 0}}) ==
              LoadingCompletionTracker::ReportStatus::Rejected);
        CHECK(hasDiagnosticReason(tracker, LoadingCompletionTracker::Reason::SlotOutOfRange));

        CHECK(tracker.report({LoadingCompletionTracker::Ticket{epoch, 50, 0}}) ==
              LoadingCompletionTracker::ReportStatus::Rejected);
        CHECK(hasDiagnosticReason(tracker, LoadingCompletionTracker::Reason::NotRegistered));

        const LoadingCompletionTracker::Ticket realTicket = tracker.registerResource();
        CHECK(tracker.report({LoadingCompletionTracker::Ticket{epoch, 0, 0}}) ==
              LoadingCompletionTracker::ReportStatus::Rejected);
        CHECK(hasDiagnosticReason(tracker, LoadingCompletionTracker::Reason::InvalidTicket));

        CHECK(tracker.report({realTicket}) == LoadingCompletionTracker::ReportStatus::Accepted);

        LoadingCompletionTracker::ResourceResult invalidOutcome{
            realTicket, static_cast<LoadingCompletionTracker::Outcome>(99)};
        CHECK(tracker.report(invalidOutcome) == LoadingCompletionTracker::ReportStatus::Rejected);
        CHECK(hasDiagnosticReason(tracker, LoadingCompletionTracker::Reason::InvalidOutcome));

        const uint64_t rejectedBeforeDuplicates = tracker.snapshot().rejected;
        for (int repetition = 0; repetition < 100; ++repetition)
        {
            CHECK(tracker.report({realTicket}) ==
                  LoadingCompletionTracker::ReportStatus::DuplicateCallback);
        }
        CHECK(tracker.snapshot().rejected == rejectedBeforeDuplicates + 100);
        CHECK(tracker.snapshot().succeeded == 1);
        CHECK_FALSE(tracker.isComplete());

        for (uint32_t repetition = 0;
             repetition < LoadingCompletionTracker::diagnosticCapacity() * 3u; ++repetition)
        {
            CHECK(tracker.report({realTicket}) ==
                  LoadingCompletionTracker::ReportStatus::DuplicateCallback);
        }
        CHECK(tracker.diagnosticCount() == LoadingCompletionTracker::diagnosticCapacity());

        LoadingCompletionTracker::Diagnostic newest{};
        REQUIRE(tracker.latestDiagnostic(newest));
        CHECK(newest.reason == LoadingCompletionTracker::Reason::DuplicateCallback);

        struct SinkCapture
        {
            int calls = 0;
            LoadingCompletionTracker::Reason lastReason = LoadingCompletionTracker::Reason::None;
        };
        SinkCapture capture;
        const auto sink = [](const LoadingCompletionTracker::Diagnostic& diagnostic, void* userData) noexcept {
            auto* state = static_cast<SinkCapture*>(userData);
            ++state->calls;
            state->lastReason = diagnostic.reason;
        };
        tracker.setDiagnosticSink(sink, &capture);
        CHECK(tracker.report({realTicket}) ==
              LoadingCompletionTracker::ReportStatus::DuplicateCallback);
        CHECK(capture.calls > 0);
        CHECK(capture.lastReason == LoadingCompletionTracker::Reason::DuplicateCallback);
        tracker.setDiagnosticSink(nullptr, nullptr);
    }

    TEST_CASE("one hundred level enter-exit cycles leave no state residue")
    {
        constexpr uint32_t cycles = 100;
        constexpr uint64_t resourcesPerLevel = 100;
        LoadingCompletionTracker tracker;

        for (uint32_t cycle = 0; cycle < cycles; ++cycle)
        {
            REQUIRE(tracker.begin(resourcesPerLevel));
            for (uint64_t resource = 0; resource < resourcesPerLevel; ++resource)
            {
                const auto ticket = tracker.registerResource();
                REQUIRE(ticket.valid());
                REQUIRE(tracker.report({ticket}) == LoadingCompletionTracker::ReportStatus::Accepted);
            }

            REQUIRE(tracker.update());
            REQUIRE(tracker.isComplete());
            CHECK(tracker.consumeCompletionEdge());
            CHECK_FALSE(tracker.consumeCompletionEdge());

            tracker.reset();
            const auto resetSnapshot = tracker.snapshot();
            CHECK(resetSnapshot.state == LoadingCompletionTracker::State::Idle);
            CHECK(resetSnapshot.epoch == 0);
            CHECK(resetSnapshot.expected == 0);
            CHECK(resetSnapshot.registered == 0);
            CHECK(resetSnapshot.succeeded == 0);
            CHECK(resetSnapshot.failedCount == 0);
            CHECK(resetSnapshot.corruptCount == 0);
            CHECK(resetSnapshot.rejected == 0);
            CHECK(resetSnapshot.progress == 0.0f);
            CHECK(tracker.diagnosticCount() == 0);
        }

        REQUIRE(tracker.begin(1));
        const auto ticket = tracker.registerResource();
        REQUIRE(tracker.report({ticket}) == LoadingCompletionTracker::ReportStatus::Accepted);
        CHECK(tracker.update());
        CHECK_FALSE(tracker.registerResource().valid());
        CHECK(hasDiagnosticReason(tracker, LoadingCompletionTracker::Reason::BatchClosed));
    }

    TEST_CASE("concurrent registration reporting and progress queries are race free")
    {
        constexpr uint32_t threadCount = 8;
        constexpr uint64_t perThread = 12500;
        constexpr uint64_t count = threadCount * perThread;

        LoadingCompletionTracker tracker;
        REQUIRE(tracker.begin(count));

        std::atomic<size_t> unexpectedStatuses{0};
        std::atomic<bool> stopQueries{false};

        auto worker = [&]() {
            for (uint64_t index = 0; index < perThread; ++index)
            {
                const auto ticket = tracker.registerResource();
                if (!ticket.valid() ||
                    tracker.report(LoadingCompletionTracker::ResourceResult{ticket}) !=
                        LoadingCompletionTracker::ReportStatus::Accepted)
                {
                    unexpectedStatuses.fetch_add(1, std::memory_order_relaxed);
                }
            }
        };

        std::vector<std::thread> workers;
        workers.reserve(threadCount);
        for (uint32_t thread = 0; thread < threadCount; ++thread)
            workers.emplace_back(worker);

        std::thread queryThread([&]() {
            while (!stopQueries.load(std::memory_order_relaxed))
            {
                const auto snapshot = tracker.snapshot();
                (void)snapshot.progress;
                (void)tracker.progress();
                (void)tracker.state();
            }
        });

        for (auto& thread : workers)
            thread.join();
        stopQueries.store(true, std::memory_order_release);
        queryThread.join();

        CHECK(unexpectedStatuses.load() == 0);
        const auto snapshot = tracker.snapshot();
        CHECK(snapshot.registered == count);
        CHECK(snapshot.succeeded == count);
        CHECK(snapshot.settled == count);
        CHECK(snapshot.remaining == 0);
        CHECK(tracker.update());
        CHECK(tracker.isComplete());
    }

    TEST_CASE("concurrent duplicate and forged callbacks do not corrupt counters")
    {
        constexpr uint64_t count = 512;
        constexpr uint32_t threadCount = 8;

        LoadingCompletionTracker tracker;
        REQUIRE(tracker.begin(count));

        std::vector<LoadingCompletionTracker::Ticket> tickets(count);
        for (uint64_t index = 0; index < count; ++index)
        {
            tickets[index] = tracker.registerResource();
            REQUIRE(tickets[index].valid());
            REQUIRE(tracker.report({tickets[index]}) == LoadingCompletionTracker::ReportStatus::Accepted);
        }
        REQUIRE(tracker.update());

        std::atomic<size_t> unexpected{0};
        auto worker = [&](uint32_t threadId) {
            for (uint32_t iteration = 0; iteration < 2000; ++iteration)
            {
                const uint64_t index = (iteration + threadId) % count;
                if (tracker.report({tickets[index]}) !=
                    LoadingCompletionTracker::ReportStatus::DuplicateCallback)
                {
                    unexpected.fetch_add(1, std::memory_order_relaxed);
                }

                const LoadingCompletionTracker::Ticket forged{
                    tracker.epoch(), (static_cast<uint64_t>(iteration) * 37u + threadId) % count, 0};
                const auto status = tracker.report({forged});
                if (status == LoadingCompletionTracker::ReportStatus::Accepted ||
                    status == LoadingCompletionTracker::ReportStatus::CorruptTerminal)
                {
                    unexpected.fetch_add(1, std::memory_order_relaxed);
                }
            }
        };

        std::vector<std::thread> threads;
        threads.reserve(threadCount);
        for (uint32_t thread = 0; thread < threadCount; ++thread)
            threads.emplace_back(worker, thread);
        for (auto& thread : threads)
            thread.join();

        CHECK(unexpected.load() == 0);
        const auto snapshot = tracker.snapshot();
        CHECK(snapshot.succeeded == count);
        CHECK(snapshot.corruptCount == 0);
        CHECK(snapshot.failedCount == 0);
        CHECK(tracker.isComplete());
    }
}
