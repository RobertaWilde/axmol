/****************************************************************************
 Copyright (c) 2019-present Simdsoft Limited.

 https://axmol.dev/

 SPDX-License-Identifier: MIT
 ****************************************************************************/

#include <chrono>
#include <thread>

#include <doctest.h>

#include "axmol/2d/ActionInterval.h"
#include "axmol/2d/Transition.h"
#include "axmol/base/Director.h"
#include "axmol/base/EventDispatcher.h"
#include "axmol/base/PointerEvent.h"
#include "axmol/base/PointerEventListener.h"
#include "axmol/base/Scheduler.h"
#include "axmol/scene/Node.h"
#include "axmol/scene/Scene.h"

using namespace ax;

namespace
{
class DirectorTransitionTestAccess : public Director
{
public:
    void applyNextSceneForTest() { setNextScene(); }
    void setCanvasSizeForTest(const Vec2& size) { setCanvasSize(size); }
    void setAxmolThreadForTest() { _axmol_thread_id = std::this_thread::get_id(); }

    void clearRunningSceneForTest()
    {
        clearSceneTransitionState();
        if (_runningScene)
        {
            _runningScene->onExit();
            _runningScene->cleanup();
            _runningScene->release();
            _runningScene = nullptr;
        }
        _nextScene = nullptr;
        _scenesStack.clear();
    }
};

struct DirectorTransitionTestGuard
{
    DirectorTransitionTestAccess* director{static_cast<DirectorTransitionTestAccess*>(Director::getInstance())};
    EventDispatcher* dispatcher{director->getEventDispatcher()};
    Vec2 prevCanvasSize{director->getCanvasSize()};
    bool prevEnabled{dispatcher->isEnabled()};

    DirectorTransitionTestGuard()
    {
        if (prevCanvasSize.width <= 0.0f || prevCanvasSize.height <= 0.0f)
            director->setCanvasSizeForTest(Vec2(800.0f, 600.0f));
        director->clearRunningSceneForTest();
        dispatcher->setEnabled(true);
    }

    ~DirectorTransitionTestGuard()
    {
        director->clearRunningSceneForTest();
        director->setSceneTransitionValidator(nullptr);
        dispatcher->setEnabled(prevEnabled);
        director->setCanvasSizeForTest(prevCanvasSize);
    }
};

Scene* createScene()
{
    auto* scene = Scene::createWithSize(Vec2(800.0f, 600.0f));
    REQUIRE(scene != nullptr);
    return scene;
}

void stepScheduler(int count)
{
    auto* scheduler = Director::getInstance()->getScheduler();
    for (int i = 0; i < count; ++i)
        scheduler->update(0.1f);
}
}  // namespace

TEST_SUITE("base/Director")
{
    TEST_CASE("scene_switch_pauses_old_timers_actions_and_input")
    {
        DirectorTransitionTestGuard guard;
        auto* director   = guard.director;
        auto* dispatcher = guard.dispatcher;

        auto* sceneA = createScene();
        auto* actor  = Node::create();
        actor->setPosition(Vec2::zero);
        sceneA->addChild(actor);

        int timerTicks = 0;
        sceneA->schedule([&timerTicks](float) { ++timerTicks; }, 0.1f, "old-scene-timer");
        actor->runAction(MoveBy::create(2.0f, Vec2(100.0f, 0.0f)));

        CHECK(director->tryPushScene(sceneA));
        director->applyNextSceneForTest();
        stepScheduler(2);
        const auto actionXBeforeSwitch = actor->getPositionX();
        CHECK_GT(timerTicks, 0);

        auto* sceneB = createScene();
        auto* transition = TransitionScene::create(0.4f, sceneB);
        REQUIRE(transition != nullptr);
        CHECK(director->tryReplaceScene(transition));

        CHECK_EQ(director->getSceneTransitionPhase(), SceneTransitionPhase::Pending);
        CHECK_EQ(director->getSceneLifecycleState(sceneA), SceneLifecycleState::TransitionOut);
        CHECK(director->isSceneTimerPaused(sceneA));
        CHECK_FALSE(director->isSceneInputEnabled(sceneA));
        CHECK_FALSE(dispatcher->isEnabled());

        const int ticksAtSwitch = timerTicks;
        stepScheduler(3);
        CHECK_EQ(timerTicks, ticksAtSwitch);
        CHECK_EQ(actor->getPositionX(), actionXBeforeSwitch);

        director->applyNextSceneForTest();
        CHECK_EQ(director->getSceneTransitionPhase(), SceneTransitionPhase::Animating);
        CHECK_EQ(director->getRunningScene(), transition);
        CHECK_EQ(director->getSceneLifecycleState(sceneB), SceneLifecycleState::TransitionIn);
        CHECK(director->isSceneTimerPaused(sceneA));
        CHECK_FALSE(dispatcher->isEnabled());

        auto* sceneC = createScene();
        CHECK_FALSE(director->tryReplaceScene(sceneC));
        CHECK_EQ(director->getRunningScene(), transition);
        CHECK_EQ(director->getSceneLifecycleState(sceneC), SceneLifecycleState::Unregistered);

        transition->finish();
        stepScheduler(2);
        director->applyNextSceneForTest();

        CHECK_EQ(director->getSceneTransitionPhase(), SceneTransitionPhase::Idle);
        CHECK_EQ(director->getRunningScene(), sceneB);
        CHECK_EQ(director->getSceneLifecycleState(sceneB), SceneLifecycleState::Active);
        CHECK_EQ(director->getSceneLifecycleState(sceneA), SceneLifecycleState::Inactive);
        CHECK(dispatcher->isEnabled());
    }

    TEST_CASE("scene_switch_failure_rolls_back_without_mutating_running_scene")
    {
        DirectorTransitionTestGuard guard;
        auto* director = guard.director;

        auto* sceneA = createScene();
        auto* sceneB = createScene();
        int ticks    = 0;
        sceneA->schedule([&ticks](float) { ++ticks; }, 0.1f, "rollback-timer");

        CHECK(director->tryPushScene(sceneA));
        director->applyNextSceneForTest();
        stepScheduler(2);

        director->setSceneTransitionValidator([](Scene*, std::string* reason) {
            *reason = "forced switch failure";
            return false;
        });

        CHECK_FALSE(director->tryReplaceScene(sceneB));
        CHECK_EQ(director->getSceneTransitionPhase(), SceneTransitionPhase::Idle);
        CHECK_EQ(director->getRunningScene(), sceneA);
        CHECK_EQ(director->getSceneLifecycleState(sceneA), SceneLifecycleState::Active);
        CHECK_EQ(director->getSceneLifecycleState(sceneB), SceneLifecycleState::Unregistered);
        CHECK_FALSE(director->isSceneTimerPaused(sceneA));
        CHECK(director->isInputEnabled());
        CHECK_EQ(director->getLastSceneTransitionFailureReason(), std::string("forced switch failure"));

        const int before = ticks;
        stepScheduler(2);
        CHECK_GT(ticks, before);
    }

    TEST_CASE("scene_switch_cancel_restores_saved_state")
    {
        DirectorTransitionTestGuard guard;
        auto* director = guard.director;

        auto* sceneA = createScene();
        auto* sceneB = createScene();
        CHECK(director->tryPushScene(sceneA));
        director->applyNextSceneForTest();

        const auto stateBefore = director->saveSceneTransitionState();
        CHECK_EQ(stateBefore.phase, SceneTransitionPhase::Idle);
        CHECK_EQ(stateBefore.table.size(), static_cast<size_t>(1));

        CHECK(director->tryReplaceScene(sceneB));
        const auto pendingState = director->captureSceneTransitionState();
        CHECK_EQ(pendingState.phase, SceneTransitionPhase::Pending);
        CHECK_FALSE(pendingState.inputDispatchEnabled);
        CHECK_FALSE(director->restoreSceneTransitionState(pendingState));

        CHECK(director->cancelSceneTransition());
        CHECK_EQ(director->getRunningScene(), sceneA);
        CHECK_EQ(director->getSceneLifecycleState(sceneA), SceneLifecycleState::Active);
        CHECK_EQ(director->getSceneLifecycleState(sceneB), SceneLifecycleState::Unregistered);
        CHECK(director->isInputEnabled());
        CHECK(director->restoreSceneTransitionState(stateBefore));
    }

    TEST_CASE("scene_switch_rejects_off_thread_requests")
    {
        DirectorTransitionTestGuard guard;
        auto* director = guard.director;
        director->setAxmolThreadForTest();

        auto* sceneA = createScene();
        CHECK(director->tryPushScene(sceneA));
        director->applyNextSceneForTest();

        auto* sceneB         = createScene();
        bool accepted        = true;
        std::string reason;
        std::thread worker([&] {
            accepted = director->tryReplaceScene(sceneB);
            reason   = director->getLastSceneTransitionFailureReason();
        });
        worker.join();

        CHECK_FALSE(accepted);
        CHECK_EQ(reason, std::string("scene switches must run on the Axmol thread"));
        CHECK_EQ(director->getRunningScene(), sceneA);
        CHECK_EQ(director->getSceneLifecycleState(sceneA), SceneLifecycleState::Active);
    }

    TEST_CASE("scene_switch_retains_target_while_caller_destroys_it")
    {
        DirectorTransitionTestGuard guard;
        auto* director = guard.director;

        auto* sceneA = createScene();
        CHECK(director->tryPushScene(sceneA));
        director->applyNextSceneForTest();

        auto* sceneB = Scene::createWithSize(Vec2(800.0f, 600.0f));
        REQUIRE(sceneB != nullptr);
        sceneB->retain();

        CHECK(director->tryReplaceScene(sceneB));
        CHECK_GT(sceneB->getReferenceCount(), 1u);

        std::thread destroyer([sceneB] { sceneB->release(); });
        destroyer.join();

        CHECK_GT(sceneB->getReferenceCount(), 0u);
        director->applyNextSceneForTest();
        CHECK_EQ(director->getRunningScene(), sceneB);
        CHECK_EQ(director->getSceneLifecycleState(sceneB), SceneLifecycleState::Active);
    }

    TEST_CASE("scene_switch_1000_state_advances_under_100ms")
    {
        DirectorTransitionTestGuard guard;
        auto* director = guard.director;

        auto* sceneA = createScene();
        auto* sceneB = createScene();
        CHECK(director->tryPushScene(sceneA));
        director->applyNextSceneForTest();

        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 1000; ++i)
        {
            auto* next = (i & 1) ? sceneA : sceneB;
            REQUIRE(director->tryReplaceScene(next));
            director->applyNextSceneForTest();
            REQUIRE_EQ(director->getSceneTransitionPhase(), SceneTransitionPhase::Idle);
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - start)
                                 .count();

        CHECK_LT(elapsed, 100);
    }
}  // TEST_SUITE
