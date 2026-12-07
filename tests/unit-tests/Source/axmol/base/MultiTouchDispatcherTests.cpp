/****************************************************************************
 Copyright (c) 2019-present Simdsoft Limited.

 https://axmol.dev/

 SPDX-License-Identifier: MIT
 ****************************************************************************/

#include <doctest.h>

#include <chrono>
#include <vector>

#include "axmol/base/MultiTouchDispatcher.h"
#include "axmol/scene/Node.h"

using namespace ax;

namespace
{

using Entry    = MultiTouchDispatcher::TouchDispatchEntry;
using HitChain = MultiTouchDispatcher::HitChain;

void resolveSingle(Node* widget, int32_t depth, intptr_t, HitChain& out)
{
    out.emplace_back(widget, depth);
}

}  // namespace

TEST_SUITE("base/MultiTouchDispatcher")
{
    // Multiple fingers down in one frame arrive in arbitrary order; the dispatch
    // table must be sorted by touch id before dispatching so the order is deterministic.
    TEST_CASE("SimultaneousDowns_SortedByTouchIdBeforeDispatch")
    {
        MultiTouchDispatcher dispatcher;
        auto widget = Node::create();
        dispatcher.setHitChainResolver([widget](intptr_t touchId, HitChain& out) {
            resolveSingle(widget, 0, touchId, out);
        });
        std::vector<intptr_t> delivered;
        dispatcher.setDeliverCallback([&delivered](const Entry& entry) {
            delivered.emplace_back(entry.touchId);
            return false;
        });

        dispatcher.beginBatch();
        dispatcher.addTouch(7);
        dispatcher.addTouch(3);
        dispatcher.addTouch(9);
        dispatcher.addTouch(1);
        dispatcher.dispatchBatch();

        CHECK(delivered == std::vector<intptr_t>{1, 3, 7, 9});

        const auto& table = dispatcher.getDispatchTable();
        REQUIRE_EQ(table.size(), 4u);
        for (uint32_t seq = 0; seq < table.size(); ++seq)
        {
            CHECK_EQ(table[seq].dispatchSeq, seq);
            CHECK_EQ(table[seq].touchId, delivered[seq]);
            CHECK_FALSE(table[seq].consumed);
        }
        CHECK_EQ(dispatcher.getActiveTouchCount(), 4u);
    }

    // Overlapping widgets: the deeper (front-most) widget is served first; once it
    // consumes the touch, bubbling to shallower widgets is blocked.
    TEST_CASE("OverlappingWidgets_DeeperFirstAndConsumeBlocksBubbling")
    {
        MultiTouchDispatcher dispatcher;
        auto back  = Node::create();
        auto front = Node::create();
        dispatcher.setHitChainResolver([back, front](intptr_t, HitChain& out) {
            out.emplace_back(back, 1);   // shallower
            out.emplace_back(front, 9);  // deeper
        });
        std::vector<Node*> delivered;
        dispatcher.setDeliverCallback([&delivered, front](const Entry& entry) {
            auto target = entry.hitTarget.get();
            delivered.emplace_back(target);
            return target == front;  // front widget consumes
        });

        dispatcher.beginBatch();
        dispatcher.addTouch(0);
        dispatcher.dispatchBatch();

        CHECK(delivered == std::vector<Node*>{front});
        CHECK(dispatcher.isTouchConsumed(0));

        const auto& table = dispatcher.getDispatchTable();
        REQUIRE_EQ(table.size(), 2u);
        CHECK_EQ(table[0].hitTarget.get(), front);
        CHECK(table[0].consumed);
        CHECK_EQ(table[1].hitTarget.get(), back);
        CHECK_FALSE(table[1].consumed);  // never reached: bubbling blocked
        CHECK_EQ(dispatcher.getDuplicateConsumeCount(), 0u);
    }

    // When no widget consumes, the event bubbles through the whole hit chain.
    TEST_CASE("OverlappingWidgets_NoConsumeBubblesToShallower")
    {
        MultiTouchDispatcher dispatcher;
        auto back  = Node::create();
        auto front = Node::create();
        dispatcher.setHitChainResolver([back, front](intptr_t, HitChain& out) {
            out.emplace_back(back, 1);
            out.emplace_back(front, 9);
        });
        std::vector<Node*> delivered;
        dispatcher.setDeliverCallback([&delivered](const Entry& entry) {
            delivered.emplace_back(entry.hitTarget.get());
            return false;
        });

        dispatcher.beginBatch();
        dispatcher.addTouch(0);
        dispatcher.dispatchBatch();

        CHECK(delivered == std::vector<Node*>{front, back});
        CHECK_FALSE(dispatcher.isTouchConsumed(0));
    }

    // A widget destroyed while its batch is being dispatched must be skipped
    // instead of dereferenced.
    TEST_CASE("WidgetDestroyedDuringDispatch_SkippedSafely")
    {
        MultiTouchDispatcher dispatcher;
        auto first  = Node::create();
        auto doomed = new Node();  // refcount 1, not autoreleased
        doomed->init();
        dispatcher.setHitChainResolver([first, doomed](intptr_t touchId, HitChain& out) {
            if (touchId == 0)
                out.emplace_back(first, 0);
            else
                out.emplace_back(doomed, 0);
        });
        std::vector<intptr_t> delivered;
        dispatcher.setDeliverCallback([&delivered, doomed](const Entry& entry) {
            delivered.emplace_back(entry.touchId);
            if (entry.touchId == 0)
                doomed->release();  // destroy the other widget mid-dispatch
            return false;
        });

        dispatcher.beginBatch();
        dispatcher.addTouch(0);
        dispatcher.addTouch(1);
        dispatcher.dispatchBatch();

        CHECK(delivered == std::vector<intptr_t>{0});
        dispatcher.reset();
    }

    // After a touch is lifted, its id may be reused by the platform. The reused id
    // must start with a fresh (unconsumed) state, and entries queued for the lifted
    // press must never be delivered.
    TEST_CASE("TouchIdReuseAfterLift_GetsFreshState")
    {
        MultiTouchDispatcher dispatcher;
        auto widget = Node::create();
        dispatcher.setHitChainResolver([widget](intptr_t touchId, HitChain& out) {
            resolveSingle(widget, 0, touchId, out);
        });
        int delivered = 0;
        dispatcher.setDeliverCallback([&delivered](const Entry&) {
            ++delivered;
            return true;  // consume every press
        });

        dispatcher.beginBatch();
        dispatcher.addTouch(5);
        dispatcher.dispatchBatch();
        CHECK_EQ(delivered, 1);
        CHECK(dispatcher.isTouchConsumed(5));

        dispatcher.releaseTouch(5);
        CHECK_FALSE(dispatcher.isTouchConsumed(5));
        CHECK_EQ(dispatcher.getActiveTouchCount(), 0u);

        // Same id pressed again: must be delivered, not blocked by stale state.
        dispatcher.beginBatch();
        dispatcher.addTouch(5);
        dispatcher.dispatchBatch();
        CHECK_EQ(delivered, 2);
        CHECK(dispatcher.isTouchConsumed(5));

        // Lift between queueing and dispatch, then reuse the id in the same batch:
        // only the fresh press may be delivered.
        dispatcher.releaseTouch(5);
        dispatcher.beginBatch();
        dispatcher.addTouch(5);
        dispatcher.releaseTouch(5);
        dispatcher.addTouch(5);
        dispatcher.dispatchBatch();
        CHECK_EQ(delivered, 3);
    }

    // Consuming an already-consumed touch is a bug; it must be detected and counted.
    TEST_CASE("DuplicateConsumption_DetectedAndCounted")
    {
        MultiTouchDispatcher dispatcher;
        auto widget = Node::create();
        dispatcher.setHitChainResolver([widget](intptr_t touchId, HitChain& out) {
            resolveSingle(widget, 0, touchId, out);
        });

        SUBCASE("ExplicitConsumeAfterDeliveryConsume")
        {
            dispatcher.setDeliverCallback([](const Entry&) { return true; });

            dispatcher.beginBatch();
            dispatcher.addTouch(2);
            dispatcher.dispatchBatch();
            CHECK(dispatcher.isTouchConsumed(2));

            CHECK_FALSE(dispatcher.consumeTouch(2));  // already consumed
            CHECK_EQ(dispatcher.getDuplicateConsumeCount(), 1u);
        }

        SUBCASE("ReentrantConsumeInsideDeliverCallback")
        {
            dispatcher.setDeliverCallback([&dispatcher](const Entry& entry) {
                dispatcher.consumeTouch(entry.touchId);  // consumes here
                return true;                             // ...and consumes again via return value
            });

            dispatcher.beginBatch();
            dispatcher.addTouch(3);
            dispatcher.dispatchBatch();

            CHECK(dispatcher.isTouchConsumed(3));
            CHECK_EQ(dispatcher.getDuplicateConsumeCount(), 1u);
        }

        SUBCASE("UnknownTouchConsumeIsNotDuplicate")
        {
            CHECK_FALSE(dispatcher.consumeTouch(999));
            CHECK_EQ(dispatcher.getDuplicateConsumeCount(), 0u);
        }
    }

    // A second press of the same id without a lift self-heals instead of
    // dispatching the stale press.
    TEST_CASE("DuplicateDownWithoutLift_SelfHeals")
    {
        MultiTouchDispatcher dispatcher;
        auto widget = Node::create();
        dispatcher.setHitChainResolver([widget](intptr_t touchId, HitChain& out) {
            resolveSingle(widget, 0, touchId, out);
        });
        int delivered = 0;
        dispatcher.setDeliverCallback([&delivered](const Entry&) {
            ++delivered;
            return false;
        });

        dispatcher.beginBatch();
        dispatcher.addTouch(4);
        dispatcher.addTouch(4);  // anomalous second down for the same id
        dispatcher.dispatchBatch();

        CHECK_EQ(delivered, 1);  // stale press invalidated, fresh press delivered once
        CHECK_EQ(dispatcher.getActiveTouchCount(), 1u);
    }

    // Performance gate: one batch dispatch of 100 touches must stay under 0.3 ms.
    TEST_CASE("Performance_100TouchesDispatchUnderBudget")
    {
        MultiTouchDispatcher dispatcher;
        std::vector<Node*> widgets;
        widgets.reserve(100);
        for (int i = 0; i < 100; ++i)
            widgets.emplace_back(Node::create());

        dispatcher.setHitChainResolver([&widgets](intptr_t touchId, HitChain& out) {
            out.emplace_back(widgets[touchId % widgets.size()], 0);
            out.emplace_back(widgets[(touchId * 7 + 3) % widgets.size()], 5);
        });
        dispatcher.setDeliverCallback([](const Entry&) { return false; });

        auto runBatch = [&dispatcher]() {
            dispatcher.beginBatch();
            for (intptr_t touchId = 0; touchId < 100; ++touchId)
                dispatcher.addTouch(touchId);
            dispatcher.dispatchBatch();
            for (intptr_t touchId = 0; touchId < 100; ++touchId)
                dispatcher.releaseTouch(touchId);
        };

        runBatch();  // warm-up: reserve table/slot capacity
        REQUIRE_EQ(dispatcher.getDispatchTable().size(), 200u);

        constexpr int rounds = 20;
        double totalMs       = 0.0;
        for (int round = 0; round < rounds; ++round)
        {
            const auto start = std::chrono::steady_clock::now();
            runBatch();
            const auto finish = std::chrono::steady_clock::now();
            totalMs += std::chrono::duration<double, std::milli>(finish - start).count();
        }

        const double avgMs = totalMs / rounds;
        MESSAGE("100-touch batch dispatch avg: ", avgMs, " ms");
        CHECK(avgMs < 0.3);
    }
}
