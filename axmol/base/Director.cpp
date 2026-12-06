/****************************************************************************
Copyright (c) 2008-2010 Ricardo Quesada
Copyright (c) 2010-2013 cocos2d-x.org
Copyright (c) 2011      Zynga Inc.
Copyright (c) 2013-2016 Chukong Technologies Inc.
Copyright (c) 2017-2018 Xiamen Yaji Software Co., Ltd.
Copyright (c) 2019-present Simdsoft Limited.

https://axmol.dev/

SPDX-License-Identifier: MIT
****************************************************************************/

// axmol includes
#include "axmol/base/Director.h"

// standard includes
#include <algorithm>
#include <string>
#include <utility>

#include "axmol/2d/SpriteFrameCache.h"
#include "axmol/platform/FileUtils.h"

#include "axmol/2d/ActionManager.h"
#include "axmol/2d/FontFNT.h"
#include "axmol/2d/FontAtlasCache.h"
#include "axmol/2d/AnimationCache.h"
#include "axmol/2d/Transition.h"
#include "axmol/2d/ProtectedNode.h"
#include "axmol/2d/FontFreeType.h"
#include "axmol/2d/Label.h"
#include "axmol/2d/LabelAtlas.h"
#include "axmol/renderer/TextureCache.h"
#include "axmol/renderer/Renderer.h"
#include "axmol/renderer/RenderState.h"
#include "axmol/scene/SceneCompositor.h"
#include "axmol/scene/Camera.h"
#include "axmol/scene/Scene.h"
#include "axmol/base/UserDefault.h"
#include "axmol/base/Utils.h"
#include "axmol/base/FPSImages.h"
#include "axmol/base/Scheduler.h"
#include "axmol/base/Macros.h"
#include "axmol/base/Profiling.h"
#include "axmol/base/EventDispatcher.h"
#include "axmol/base/InputSystem.h"
#include "axmol/base/CustomEvent.h"
#include "axmol/base/Logging.h"
#include "axmol/base/AutoreleasePool.h"
#include "axmol/base/Environment.h"
#include "axmol/base/ObjectFactory.h"
#include "axmol/base/RefPtr.h"
#include "axmol/platform/Application.h"
#if defined(AX_ENABLE_AUDIO)
#    include "axmol/audio/AudioEngine.h"
#endif

#if AX_ENABLE_SCRIPT_BINDING
#    include "axmol/base/ScriptSupport.h"
#endif

#include "axmol/rhi/SamplerRegistry.h"
#include "axmol/rhi/GraphicsCore.h"
#include "axmol/renderer/VertexLayoutManager.h"

#if defined(AX_ENABLE_3D)
#    include "axmol/3d/VertexInputBinding.h"
#    include "axmol/3d/MeshDataCache.h"
#endif

namespace ax
{
#define kDefaultFPS 60  // 60 frames per second

namespace
{
void setNodeTreePaused(Node* node, bool paused)
{
    if (!node)
        return;

    if (paused)
        node->pause();
    else
        node->resume();

    for (auto* child : node->getChildren())
        setNodeTreePaused(child, paused);

    if (auto* protectedNode = dynamic_cast<ProtectedNode*>(node))
    {
        for (auto* child : protectedNode->getProtectedChildren())
            setNodeTreePaused(child, paused);
    }
}
}  // namespace

std::string_view Director::EVENT_BEFORE_SET_NEXT_SCENE = "director_before_set_next_scene"sv;
std::string_view Director::EVENT_AFTER_SET_NEXT_SCENE  = "director_after_set_next_scene"sv;

std::string_view Director::EVENT_AFTER_DRAW      = "director_after_draw"sv;
std::string_view Director::EVENT_AFTER_VISIT     = "director_after_visit"sv;
std::string_view Director::EVENT_BEFORE_UPDATE   = "director_before_update"sv;
std::string_view Director::EVENT_AFTER_UPDATE    = "director_after_update"sv;
std::string_view Director::EVENT_BEFORE_DRAW     = "director_before_draw"sv;
std::string_view Director::EVENT_RESET           = "director_reset"sv;
std::string_view Director::EVENT_DISPOSING       = "director_disposing"sv;
std::string_view Director::EVENT_BEFORE_GFX_DROP = "director_before_gfx_drop"sv;
std::string_view Director::EVENT_AFTER_GFX_DROP  = "director_after_gfx_drop"sv;

// clang-format off
static constexpr std::string_view kWindowPlatformNameMap[] = {
    "Unknown"sv,
    "Win32"sv,
    "CoreWindow"sv,
    "Cocoa"sv,
    "X11"sv,
    "Wayland"sv,
    "UIKit"sv,
    "Android"sv,
    "Web"sv,
};
// clang-format on

Director* Director::s_SharedDirector = nullptr;

Director* Director::getInstance()
{
    if (!s_SharedDirector)
    {
        s_SharedDirector = new Director();
        AXASSERT(s_SharedDirector, "FATAL: Not enough memory");
        s_SharedDirector->init();
    }

    return s_SharedDirector;
}

void Director::destroyInstance()
{
    if (s_SharedDirector)
    {
        s_SharedDirector->dispatchDisposing();
        AX_SAFE_DELETE(s_SharedDirector);
    }
}

Director::Director() {}

void Director::notifySceneDestroyed(Scene* scene)
{
    if (!scene || !s_SharedDirector)
        return;

    auto* director = s_SharedDirector;
    std::lock_guard<std::recursive_mutex> lock(director->_sceneTransitionMutex);
    director->removeSceneLifecycleRecord(scene);
}

bool Director::init()
{

    _poolManager = PoolManager::getInstance();

    setDefaultValues();

    _scenesStack.reserve(15);
    _sceneLifecycleTable.reserve(16);
    _sceneStackBeforeSwitch.reserve(15);

    // FPS
    _lastUpdate = std::chrono::steady_clock::now();

    auto concurrency = Environment::getInstance()->getValue("axmol.concurrency", Value{-1}).asInt();
    _jobSystem       = new JobSystem(concurrency);

    // scheduler
    _scheduler = new Scheduler();
    // action manager
    _actionManager = new ActionManager();
    _scheduler->scheduleUpdate(_actionManager, Scheduler::PRIORITY_SYSTEM, false);

    _eventDispatcher = new EventDispatcher();

    _beforeSetNextScene = new CustomEvent(EVENT_BEFORE_SET_NEXT_SCENE);
    _beforeSetNextScene->setUserData(this);
    _afterSetNextScene = new CustomEvent(EVENT_AFTER_SET_NEXT_SCENE);
    _afterSetNextScene->setUserData(this);
    _eventAfterDraw = new CustomEvent(EVENT_AFTER_DRAW);
    _eventAfterDraw->setUserData(this);
    _eventBeforeDraw = new CustomEvent(EVENT_BEFORE_DRAW);
    _eventBeforeDraw->setUserData(this);
    _eventAfterVisit = new CustomEvent(EVENT_AFTER_VISIT);
    _eventAfterVisit->setUserData(this);
    _eventBeforeUpdate = new CustomEvent(EVENT_BEFORE_UPDATE);
    _eventBeforeUpdate->setUserData(this);
    _eventAfterUpdate = new CustomEvent(EVENT_AFTER_UPDATE);
    _eventAfterUpdate->setUserData(this);
    _eventDirectorReset = new CustomEvent(EVENT_RESET);
    _eventDirectorReset->setUserData(this);
    _eventDirectorDisposing = new CustomEvent(EVENT_DISPOSING);
    _eventDirectorDisposing->setUserData(this);

    _eventBeforeGfxDrop = new CustomEvent(EVENT_BEFORE_GFX_DROP);
    _eventBeforeGfxDrop->setUserData(this);
    _eventAfterGfxDrop = new CustomEvent(EVENT_AFTER_GFX_DROP);
    _eventAfterGfxDrop->setUserData(this);

    // init TextureCache
    initTextureCache();

    _renderer = new Renderer();

#if AX_ENABLE_CONTEXT_LOSS_RECOVERY
    // listen the event that renderer was recreated on Android/WP8
    _rendererRecreatedListener = CustomEventListener::create(EVENT_RENDERER_RECREATED, [this](CustomEvent*) {
        _isStatusLabelUpdated = true;  // Force recreation of textures
        rhi::SamplerRegistry::getInstance()->rebuild();
        rhi::ShaderCache::getInstance()->recompileAll();
    });

    _eventDispatcher->addEventListenerWithFixedPriority(_rendererRecreatedListener, -2);
#endif

    return true;
}

Director::~Director()
{
    AXLOGD("deallocing Director: {}", fmt::ptr(this));

    clearSceneSwitchTransaction();
    _sceneLifecycleTable.clear();

#if AX_ENABLE_CONTEXT_LOSS_RECOVERY
    _eventDispatcher->removeEventListener(_rendererRecreatedListener);
    _rendererRecreatedListener = nullptr;
#endif

    AX_SAFE_RELEASE(_scheduler);

    AX_SAFE_RELEASE(_actionManager);

    AX_SAFE_RELEASE(_beforeSetNextScene);
    AX_SAFE_RELEASE(_afterSetNextScene);
    AX_SAFE_RELEASE(_eventBeforeUpdate);
    AX_SAFE_RELEASE(_eventAfterUpdate);
    AX_SAFE_RELEASE(_eventAfterDraw);
    AX_SAFE_RELEASE(_eventBeforeDraw);
    AX_SAFE_RELEASE(_eventAfterVisit);
    AX_SAFE_RELEASE(_eventDirectorReset);
    AX_SAFE_RELEASE(_eventDirectorDisposing);
    AX_SAFE_RELEASE(_eventBeforeGfxDrop);
    AX_SAFE_RELEASE(_eventAfterGfxDrop);
    InputSystem::destroyInstance();
    _eventDispatcher->removeAllEventListeners();
    AX_SAFE_RELEASE(_eventDispatcher);

    Environment::destroyInstance();
    ObjectFactory::destroyInstance();
    QuadCommand::destroyIsolatedIndices();

#if AX_ENABLE_SCRIPT_BINDING
    // !!!All ax::Object instances depends on ScriptEngineManager when script bind enabled
    ScriptEngineManager::destroyInstance();
#endif

    AX_SAFE_DELETE(_jobSystem);
    AX_SAFE_RELEASE_NULL(_overlayCamera);
    AX_SAFE_RELEASE_NULL(_offscreenCamera);

    /** clean auto release pool. */
    PoolManager::destroyInstance();

    s_SharedDirector = nullptr;
}

void Director::dispatchDisposing()
{
    _eventDispatcher->dispatchEvent(_eventDirectorDisposing);
}

void Director::setDefaultValues()
{
    auto env = Environment::getInstance();

    // default FPS
    float fps             = env->getValue("axmol.fps", Value(kDefaultFPS)).asFloat();
    _oldAnimationInterval = _animationInterval = 1.0f / fps;

    // Display FPS
    _statsDisplay = env->getValue("axmol.display_fps", Value(false)).asBool();

    /* !!!Notes
    ** All compressed image should do PMA at texture convert tools(such as astcenc-2.2+ with -pp-premultiply)
    ** or GPU fragment shader
    */

    // PVR v2 has alpha premultiplied ?
    bool pvr_alpha_premultiplied = env->getValue("axmol.texture.pvrv2_has_alpha_premultiplied", Value(false)).asBool();
    Image::setCompressedImagesHavePMA(Image::CompressedImagePMAFlag::PVR, pvr_alpha_premultiplied);

    // ASTC has alpha premultiplied ?
    bool astc_alpha_premultiplied = env->getValue("axmol.texture.astc_has_pma", Value{true}).asBool();
    Image::setCompressedImagesHavePMA(Image::CompressedImagePMAFlag::ASTC, astc_alpha_premultiplied);

    // ETC2 has alpha premultiplied ?
    // Note: no suitable tools(etc2comp, Mali Texture Compression Tool, PVRTexTool) support do PMA currently, so set
    // etc2 PMA default to `false`
    bool etc2_alpha_premultiplied = env->getValue("axmol.texture.etc2_has_pma", Value{false}).asBool();
    Image::setCompressedImagesHavePMA(Image::CompressedImagePMAFlag::ETC2, etc2_alpha_premultiplied);
}

void Director::setRenderDefaults()
{
    // This method SHOULD be called only after _renderView was initialized
    AXASSERT(_renderView, "render view should not be null");

    _renderer->setDepthTest(false);
    _renderer->setDepthCompareFunc(rhi::CompareFunc::LESS_EQUAL);
}

void Director::calculateDeltaTime()
{
    // new delta time. Re-fixed issue #1277
    if (_nextDeltaTimeZero)
    {
        _deltaTime         = 1e-6f;
        _nextDeltaTimeZero = false;
        _lastUpdate        = std::chrono::steady_clock::now();
    }
    else
    {
        // delta time may passed by invoke stepFrame(dt)
        if (!_deltaTimePassedByCaller)
        {
            auto now    = std::chrono::steady_clock::now();
            _deltaTime  = std::chrono::duration_cast<std::chrono::microseconds>(now - _lastUpdate).count() / 1000000.0f;
            _lastUpdate = now;
        }
        _deltaTime = std::clamp(_deltaTime, 1e-6f, _maxDeltaTime);
    }
}

float Director::getDeltaTime() const
{
    return _deltaTime;
}

void Director::setMaxDeltaTime(float maxDeltaTime)
{
    _maxDeltaTime = MAX(maxDeltaTime, 1.0f / 60);
}

void Director::setRenderView(RenderViewCore* renderView)
{
    AXASSERT(renderView, "RenderView should not be null");

    if (_renderView != renderView)
    {
        // Environment. Gather GPU info
        auto env = Environment::getInstance();
        env->gatherGPUInfo();
        auto windowPlatformName = kWindowPlatformNameMap[static_cast<int>(renderView->getWindowPlatform())];
        env->setValue("window.platform", Value{windowPlatformName});
        AXLOGI("{}\n", env->getInfo());

        if (_renderView)
            _renderView->release();
        _renderView = renderView;
        _renderView->retain();

        // set canvas size equals to designResolutionSize
        setCanvasSize(_renderView->getDesignResolutionSize());

        _renderer->init();

        if (_renderView)
        {
            setRenderDefaults();
        }

        _eventDispatcher->setEnabled(true);
    }
}

void Director::setCanvasSize(const Vec2& canvasSize)
{
    if (_canvasSizeInPoints.equals(canvasSize))
        return;

    _canvasSizeInPoints   = canvasSize;
    _isStatusLabelUpdated = true;

    updateOverlayCamera();
    updateOffscreenCamera();

    if (_runningScene)
    {
        if (auto* camera = _runningScene->getDefaultCamera())
            camera->onCanvasSizeChanged(canvasSize);
    }
}

TextureCache* Director::getTextureCache() const
{
    return _textureCache;
}

void Director::initTextureCache()
{
    _textureCache = new TextureCache();
}

void Director::destroyTextureCache()
{
    if (_textureCache)
    {
        _textureCache->waitForQuit();
        AX_SAFE_RELEASE_NULL(_textureCache);
    }
}

void Director::setViewport()
{
    if (_renderView)
    {
        _renderView->setViewportInPoints(0, 0, _canvasSizeInPoints.width, _canvasSizeInPoints.height);
    }
}

Camera* Director::getOverlayCamera()
{
    if (!_overlayCamera)
    {
        _overlayCamera = Camera::create(CameraMode::Ortho);
        _overlayCamera->retain();
        _overlayCamera->setCameraFlag(CameraFlag::DEFAULT);
        _overlayCamera->setDepth(127);
    }

    return _overlayCamera;
}

Camera* Director::getOffscreenCamera()
{
    if (!_offscreenCamera)
    {
        _offscreenCamera = Camera::create(CameraMode::Ortho);
        _offscreenCamera->retain();
        _offscreenCamera->setCameraFlag(CameraFlag::DEFAULT);
        _offscreenCamera->setDepth(0);
    }
    return _offscreenCamera;
}

void Director::updateOverlayCamera()
{
    if (_canvasSizeInPoints.width <= 0 || _canvasSizeInPoints.height <= 0 || !_overlayCamera)
        return;

    _overlayCamera->configureOrthographicView(_canvasSizeInPoints, -1024.0f, 1024.0f);
}

void Director::updateOffscreenCamera()
{
    if (_canvasSizeInPoints.width <= 0 || _canvasSizeInPoints.height <= 0 || !_offscreenCamera)
        return;

    _offscreenCamera->configureOrthographicView(_canvasSizeInPoints, -1024.0f, 1024.0f);
}

void Director::setNextDeltaTimeZero(bool nextDeltaTimeZero)
{
    _nextDeltaTimeZero = nextDeltaTimeZero;
}

void Director::purgeCachedData()
{
    FontFNT::purgeCachedData();
    FontAtlasCache::purgeCachedData();

    if (s_SharedDirector->getRenderView())
    {
        SpriteFrameCache::getInstance()->removeUnusedSpriteFrames();
        _textureCache->removeUnusedTextures();

        // Note: some tests such as ActionsTest are leaking refcounted textures
        // There should be no test textures left in the cache
        AXLOGD("{}\n", _textureCache->getCachedTextureInfo());
    }
    FileUtils::getInstance()->purgeCachedEntries();
}

float Director::getZEye() const
{
    return (_canvasSizeInPoints.height / 1.154700538379252f);  //(2 * tanf(M_PI/6))
}

void Director::setClearColor(const Color& clearColor)
{
    _clearColor = clearColor;
}

Vec2 Director::canvasToPixels(const Vec2& size) const
{
    return size * _contentScaleFactor;
}

const Vec2& Director::getCanvasSize() const
{
    return _canvasSizeInPoints;
}

Vec2 Director::getCanvasSizeInPixels() const
{
    return _canvasSizeInPoints * _contentScaleFactor;
}

Vec2 Director::screenToCanvas(const Vec2& screenPoint) const
{
    if (!_renderView)
        return screenPoint;

    const auto& viewport = _renderView->getViewportRect();
    const auto& scale    = _renderView->getScale();

    if (scale.x == 0.0f || scale.y == 0.0f)
        return Vec2::zero;

    // Screen coordinates use a top-left origin, while viewport.origin
    // is expressed with a bottom-left origin.
    const float viewportTop = _renderView->getRenderSize().height - (viewport.origin.y + viewport.size.height);

    return Vec2{
        (screenPoint.x - viewport.origin.x) / scale.x,
        _canvasSizeInPoints.height - (screenPoint.y - viewportTop) / scale.y,
    };
}

Vec2 Director::getVisibleSize() const
{
    if (_renderView)
    {
        return _renderView->getVisibleSize();
    }
    else
    {
        return Vec2::zero;
    }
}

Vec2 Director::getVisibleOrigin() const
{
    if (_renderView)
    {
        return _renderView->getVisibleOrigin();
    }
    else
    {
        return Vec2::zero;
    }
}

Rect Director::getSafeAreaRect() const
{
    if (_renderView)
    {
        return _renderView->getSafeAreaRect();
    }
    else
    {
        return Rect::zero;
    }
}

SceneLifecycleRecord* Director::findSceneLifecycleRecord(Scene* scene)
{
    auto it = std::find_if(_sceneLifecycleTable.begin(), _sceneLifecycleTable.end(),
                           [scene](const SceneLifecycleRecord& record) { return record.scene == scene; });
    return it != _sceneLifecycleTable.end() ? &*it : nullptr;
}

const SceneLifecycleRecord* Director::findSceneLifecycleRecord(Scene* scene) const
{
    auto it = std::find_if(_sceneLifecycleTable.begin(), _sceneLifecycleTable.end(),
                           [scene](const SceneLifecycleRecord& record) { return record.scene == scene; });
    return it != _sceneLifecycleTable.end() ? &*it : nullptr;
}

SceneLifecycleRecord& Director::upsertSceneLifecycleRecord(Scene* scene)
{
    AXASSERT(scene != nullptr, "scene must not be null");
    if (auto* record = findSceneLifecycleRecord(scene))
        return *record;

    SceneLifecycleRecord record;
    record.scene = scene;
    _sceneLifecycleTable.emplace_back(record);
    return _sceneLifecycleTable.back();
}

void Director::removeSceneLifecycleRecord(Scene* scene)
{
    _sceneLifecycleTable.erase(std::remove_if(_sceneLifecycleTable.begin(), _sceneLifecycleTable.end(),
                                              [scene](const SceneLifecycleRecord& record) {
                                                  return record.scene == scene;
                                              }),
                               _sceneLifecycleTable.end());

    if (_sceneSwitchSource == scene)
        _sceneSwitchSource = nullptr;
    if (_sceneSwitchTarget == scene)
        _sceneSwitchTarget = nullptr;
    if (_sceneSwitchFinalTarget == scene)
        _sceneSwitchFinalTarget = nullptr;
    if (_sceneSwitchPreviousNext == scene)
        _sceneSwitchPreviousNext = nullptr;
}

void Director::setSceneTimersPaused(Node* node, bool paused)
{
    setNodeTreePaused(node, paused);
}

void Director::setSceneInputEnabled(Scene* scene, bool enabled)
{
    if (auto* record = findSceneLifecycleRecord(scene))
        record->inputEnabled = enabled;
}

void Director::setInputDispatchEnabled(bool enabled)
{
    if (_eventDispatcher)
        _eventDispatcher->setEnabled(enabled);
}

SceneLifecycleRecord Director::getSceneLifecycleRecord(Scene* scene) const
{
    std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);
    if (const auto* record = findSceneLifecycleRecord(scene))
        return *record;
    return {};
}

SceneLifecycleState Director::getSceneLifecycleState(Scene* scene) const
{
    return getSceneLifecycleRecord(scene).lifecycle;
}

bool Director::isSceneTimerPaused(Scene* scene) const
{
    return getSceneLifecycleRecord(scene).timersPaused;
}

bool Director::isSceneInputEnabled(Scene* scene) const
{
    return getSceneLifecycleRecord(scene).inputEnabled;
}

bool Director::isInputEnabled() const
{
    return _eventDispatcher && _eventDispatcher->isEnabled();
}

SceneTransitionSaveState Director::saveSceneTransitionState() const
{
    std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);

    SceneTransitionSaveState state;
    state.phase                     = _sceneTransitionPhase;
    state.transitionId              = _activeSceneTransitionId;
    state.sourceScene               = _sceneSwitchSource;
    state.targetScene               = _sceneSwitchFinalTarget ? _sceneSwitchFinalTarget : _sceneSwitchTarget;
    state.inputDispatchEnabled      = isInputEnabled();
    state.inputDisabledByTransition = _sceneTransitionPhase != SceneTransitionPhase::Idle;
    state.table                     = _sceneLifecycleTable;
    return state;
}

bool Director::restoreSceneTransitionState(const SceneTransitionSaveState& state)
{
    std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);
    if (_sceneTransitionPhase != SceneTransitionPhase::Idle || state.phase != SceneTransitionPhase::Idle)
        return false;

    for (auto& record : _sceneLifecycleTable)
    {
        auto it = std::find_if(state.table.begin(), state.table.end(),
                               [scene = record.scene](const SceneLifecycleRecord& saved) {
                                   return saved.scene == scene;
                               });
        if (it == state.table.end())
            continue;

        const auto wasPaused = record.timersPaused;
        record              = *it;
        if (record.timersPaused != wasPaused)
            setSceneTimersPaused(record.scene, record.timersPaused);
    }

    setInputDispatchEnabled(state.inputDispatchEnabled);
    return true;
}

void Director::setSceneTransitionValidator(SceneTransitionValidator validator)
{
    std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);
    _sceneTransitionValidator = std::move(validator);
}

void Director::clearSceneTransitionState()
{
    std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);
    if (_sceneTransitionPhase == SceneTransitionPhase::Pending ||
        _sceneTransitionPhase == SceneTransitionPhase::Animating)
    {
        cancelSceneTransition();
    }
    clearSceneSwitchTransaction();
    _sceneLifecycleTable.clear();
    _lastSceneTransitionFailureReason.clear();
    _sceneTransitionValidator = nullptr;
}

bool Director::beginSceneSwitch(SceneSwitchKind kind, Scene* source, Scene* target)
{
    std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);

    _lastSceneTransitionFailureReason.clear();

    if (!target)
    {
        _lastSceneTransitionFailureReason = "target scene is null";
        return false;
    }

    if (_axmol_thread_id != std::thread::id{} && std::this_thread::get_id() != _axmol_thread_id)
    {
        _lastSceneTransitionFailureReason = "scene switches must run on the Axmol thread";
        return false;
    }

    if (_sceneTransitionPhase != SceneTransitionPhase::Idle)
    {
        _lastSceneTransitionFailureReason = "another scene switch is already in progress";
        return false;
    }

    if (target == _runningScene || target == _nextScene || target == source)
    {
        _lastSceneTransitionFailureReason = "target scene is already active or pending";
        return false;
    }

    if (_sceneTransitionValidator)
    {
        std::string reason;
        if (!_sceneTransitionValidator(target, &reason))
        {
            _lastSceneTransitionFailureReason =
                reason.empty() ? "scene switch rejected by validator" : std::move(reason);
            return false;
        }
    }

    _sceneStackBeforeSwitch = _scenesStack;
    _sceneSwitchSaveTable   = _sceneLifecycleTable;
    _sceneSwitchSource      = source;
    _sceneSwitchTarget      = target;
    _sceneSwitchPreviousNext = _nextScene;
    _inputWasEnabledBeforeSwitch = isInputEnabled();
    _sendCleanupBeforeSwitch     = _sendCleanupToScene;
    _activeSceneTransitionId     = _nextSceneTransitionId++;
    _sceneSwitchKind             = kind;
    _sceneTransitionPhase        = SceneTransitionPhase::Pending;

    AX_SAFE_RETAIN(_sceneSwitchSource);
    AX_SAFE_RETAIN(_sceneSwitchTarget);
    AX_SAFE_RETAIN(_sceneSwitchPreviousNext);

    if (source)
    {
        auto& sourceRecord            = upsertSceneLifecycleRecord(source);
        sourceRecord.lifecycle        = kind == SceneSwitchKind::Push ? SceneLifecycleState::Paused
                                                                      : SceneLifecycleState::TransitionOut;
        sourceRecord.timersPaused     = true;
        sourceRecord.inputEnabled     = false;
        sourceRecord.transitionId     = _activeSceneTransitionId;
        setSceneTimersPaused(source, true);
    }

    auto& targetRecord        = upsertSceneLifecycleRecord(target);
    targetRecord.lifecycle    = SceneLifecycleState::TransitionIn;
    targetRecord.timersPaused = false;
    targetRecord.inputEnabled = source ? false : isInputEnabled();
    targetRecord.transitionId = _activeSceneTransitionId;

    if (source)
        setInputDispatchEnabled(false);

    return true;
}

void Director::restoreSceneSwitchSavePoint()
{
    auto* source = _sceneSwitchSource;

    _sceneLifecycleTable = _sceneSwitchSaveTable;
    _scenesStack         = _sceneStackBeforeSwitch;
    _runningScene        = source;
    _nextScene           = _sceneSwitchPreviousNext;
    _sendCleanupToScene  = _sendCleanupBeforeSwitch;

    if (source)
    {
        if (auto* record = findSceneLifecycleRecord(source))
            record->transitionId = 0;
        setSceneTimersPaused(source, false);
        setSceneInputEnabled(source, true);
    }

    setInputDispatchEnabled(_inputWasEnabledBeforeSwitch);
    clearSceneSwitchTransaction();
}

bool Director::rollbackSceneSwitch(std::string reason)
{
    std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);
    if (_sceneTransitionPhase != SceneTransitionPhase::Pending &&
        _sceneTransitionPhase != SceneTransitionPhase::Committing)
        return false;

    _sceneTransitionPhase = SceneTransitionPhase::RollingBack;
    _lastSceneTransitionFailureReason =
        reason.empty() ? "scene switch rolled back" : std::move(reason);
    restoreSceneSwitchSavePoint();
    _sceneTransitionPhase = SceneTransitionPhase::Idle;
    return true;
}

bool Director::rollbackActiveTransition(std::string reason)
{
    std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);
    if (_sceneTransitionPhase != SceneTransitionPhase::Animating)
        return false;

    _sceneTransitionPhase = SceneTransitionPhase::RollingBack;
    _lastSceneTransitionFailureReason =
        reason.empty() ? "scene transition rolled back" : std::move(reason);

    auto* transition = dynamic_cast<TransitionScene*>(_runningScene);
    Scene* target    = transition ? transition->getInScene() : _sceneSwitchFinalTarget;

    if (target && target->isRunning())
    {
        target->onExitTransitionDidStart();
        target->onExit();
        target->cleanup();
    }

    if (transition)
    {
        transition->stopAllActions();
        transition->unscheduleAllCallbacks();
        static_cast<Node*>(transition)->Node::onExit();
    }

    _runningScene = nullptr;
    restoreSceneSwitchSavePoint();
    _sceneTransitionPhase = SceneTransitionPhase::Idle;
    return true;
}

bool Director::cancelSceneTransition()
{
    std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);
    if (_sceneTransitionPhase == SceneTransitionPhase::Pending)
        return rollbackSceneSwitch("scene switch cancelled");
    if (_sceneTransitionPhase == SceneTransitionPhase::Animating)
        return rollbackActiveTransition("scene transition cancelled");
    return false;
}

void Director::clearSceneSwitchTransaction()
{
    AX_SAFE_RELEASE_NULL(_sceneSwitchSource);
    AX_SAFE_RELEASE_NULL(_sceneSwitchTarget);
    AX_SAFE_RELEASE_NULL(_sceneSwitchFinalTarget);
    AX_SAFE_RELEASE_NULL(_sceneSwitchPreviousNext);

    _sceneStackBeforeSwitch.clear();
    _sceneSwitchSaveTable.clear();
    _sceneSwitchKind      = SceneSwitchKind::None;
    _activeSceneTransitionId = 0;
    _sceneTransitionPhase = SceneTransitionPhase::Idle;
}

bool Director::finishPendingSceneSwitch()
{
    _eventDispatcher->dispatchEvent(_beforeSetNextScene);

    auto* outgoing = _runningScene;
    auto* incoming = _nextScene;
    if (!incoming)
    {
        rollbackSceneSwitch("next scene disappeared before commit");
        return false;
    }

    _sceneTransitionPhase = SceneTransitionPhase::Committing;
    _runningScene         = incoming;
    _nextScene            = nullptr;

    const bool outgoingIsTransition = dynamic_cast<TransitionScene*>(outgoing) != nullptr;
    const bool incomingIsTransition = dynamic_cast<TransitionScene*>(incoming) != nullptr;

    if (incomingIsTransition)
    {
        if (outgoing)
            outgoing->release();

        _runningScene->retain();
        _runningScene->onEnter();

        auto* transition = static_cast<TransitionScene*>(_runningScene);
        auto* finalScene = transition->getInScene();
        _sceneSwitchFinalTarget = finalScene;
        AX_SAFE_RETAIN(_sceneSwitchFinalTarget);

        if (outgoing)
        {
            if (auto* record = findSceneLifecycleRecord(outgoing))
            {
                record->lifecycle    = SceneLifecycleState::TransitionOut;
                record->timersPaused = true;
                record->inputEnabled = false;
            }
        }

        if (auto* record = findSceneLifecycleRecord(incoming))
        {
            record->lifecycle      = SceneLifecycleState::Active;
            record->timersPaused   = false;
            record->inputEnabled   = false;
            record->timerDuration  = transition->getDuration();
            record->timerElapsed   = 0.0;
        }

        if (finalScene)
        {
            auto& finalRecord          = upsertSceneLifecycleRecord(finalScene);
            finalRecord.lifecycle      = SceneLifecycleState::TransitionIn;
            finalRecord.timersPaused   = false;
            finalRecord.inputEnabled   = false;
            finalRecord.timerDuration  = transition->getDuration();
            finalRecord.transitionId   = _activeSceneTransitionId;
        }

        setInputDispatchEnabled(false);
        _sceneTransitionPhase = SceneTransitionPhase::Animating;
        _sceneSwitchKind      = SceneSwitchKind::Replace;
    }
    else
    {
        if (outgoing)
        {
            outgoing->onExitTransitionDidStart();
            outgoing->onExit();
            if (_sendCleanupToScene)
                outgoing->cleanup();
            outgoing->release();
        }

        if (_runningScene)
        {
            _runningScene->retain();
            if (!outgoingIsTransition)
            {
                _runningScene->onEnter();
                _runningScene->onEnterTransitionDidFinish();
            }
        }

        if (outgoing)
        {
            if (auto* record = findSceneLifecycleRecord(outgoing))
            {
                record->lifecycle    = SceneLifecycleState::Inactive;
                record->timersPaused = true;
                record->inputEnabled = false;
            }
        }

        if (incoming)
        {
            if (auto* record = findSceneLifecycleRecord(incoming))
            {
                record->lifecycle      = SceneLifecycleState::Active;
                record->timersPaused   = false;
                record->inputEnabled   = _inputWasEnabledBeforeSwitch;
                record->transitionId   = 0;
                record->timerElapsed   = 0.0;
                record->timerDuration  = 0.0;
            }
        }

        setInputDispatchEnabled(_inputWasEnabledBeforeSwitch);
        clearSceneSwitchTransaction();
    }

    _eventDispatcher->dispatchEvent(_afterSetNextScene);
    return true;
}

bool Director::finishTransitionSceneSwitch()
{
    _eventDispatcher->dispatchEvent(_beforeSetNextScene);

    auto* outgoing = _runningScene;
    auto* incoming = _nextScene;
    if (!incoming)
    {
        rollbackActiveTransition("transition target disappeared before commit");
        return false;
    }

    _sceneTransitionPhase = SceneTransitionPhase::Committing;
    _runningScene         = incoming;
    _nextScene            = nullptr;

    incoming->retain();

    if (outgoing)
    {
        outgoing->onExit();
        outgoing->cleanup();
        outgoing->release();
    }

    for (auto& record : _sceneLifecycleTable)
    {
        if (record.scene == outgoing)
        {
            record.lifecycle    = SceneLifecycleState::Inactive;
            record.timersPaused = true;
            record.inputEnabled = false;
        }
        else if (record.scene == _sceneSwitchSource)
        {
            record.lifecycle    = SceneLifecycleState::Inactive;
            record.timersPaused = true;
            record.inputEnabled = false;
        }
    }

    if (auto* record = findSceneLifecycleRecord(incoming))
    {
        record->lifecycle     = SceneLifecycleState::Active;
        record->timersPaused  = false;
        record->inputEnabled  = _inputWasEnabledBeforeSwitch;
        record->transitionId  = 0;
        record->timerElapsed  = record->timerDuration;
    }

    setInputDispatchEnabled(_inputWasEnabledBeforeSwitch);
    clearSceneSwitchTransaction();
    _eventDispatcher->dispatchEvent(_afterSetNextScene);
    return true;
}

// scene management

void Director::runWithScene(Scene* scene)
{
    (void)tryRunWithScene(scene);
}

bool Director::tryRunWithScene(Scene* scene)
{
    std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);
    if (!scene || _runningScene)
    {
        _lastSceneTransitionFailureReason =
            !scene ? "scene is null" : "a running scene already exists";
        return false;
    }

    if (!tryPushScene(scene))
        return false;
    activate();
    return true;
}

void Director::replaceScene(Scene* scene)
{
    (void)tryReplaceScene(scene);
}

bool Director::tryReplaceScene(Scene* scene)
{
    std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);

    if (!scene)
    {
        _lastSceneTransitionFailureReason = "scene is null";
        return false;
    }

    if (_runningScene == nullptr)
        return tryRunWithScene(scene);

    if (_sceneTransitionPhase == SceneTransitionPhase::Animating)
    {
        auto* transition = dynamic_cast<TransitionScene*>(_runningScene);
        if (transition && scene == transition->getInScene() && _nextScene == nullptr)
        {
            if (_sceneTransitionValidator)
            {
                std::string reason;
                if (!_sceneTransitionValidator(scene, &reason))
                {
                    rollbackActiveTransition(
                        reason.empty() ? "transition commit rejected by validator" : std::move(reason));
                    return false;
                }
            }

            AX_SAFE_RELEASE_NULL(_sceneSwitchFinalTarget);
            _sceneSwitchFinalTarget = scene;
            AX_SAFE_RETAIN(_sceneSwitchFinalTarget);

            const ssize_t index = _scenesStack.size() - 1;
            if (index >= 0)
                _scenesStack.replace(index, scene);

            _nextScene          = scene;
            _sceneSwitchKind    = SceneSwitchKind::FinishTransition;
            _sceneTransitionPhase = SceneTransitionPhase::Animating;
            return true;
        }

        _lastSceneTransitionFailureReason = "cannot switch to another scene while a transition is animating";
        return false;
    }

    if (_sceneTransitionPhase != SceneTransitionPhase::Idle)
    {
        _lastSceneTransitionFailureReason = "another scene switch is already in progress";
        return false;
    }

    if (scene == _runningScene || scene == _nextScene)
    {
        _lastSceneTransitionFailureReason = "target scene is already active or pending";
        return false;
    }

    if (!beginSceneSwitch(SceneSwitchKind::Replace, _runningScene, scene))
        return false;

    const ssize_t index = _scenesStack.size() - 1;
    if (index < 0)
    {
        rollbackSceneSwitch("scene stack is empty");
        return false;
    }

    _sendCleanupToScene = true;
#if AX_ENABLE_GC_FOR_NATIVE_OBJECTS
    auto sEngine = ScriptEngineManager::getInstance()->getScriptEngine();
    if (sEngine)
    {
        sEngine->retainScriptObject(this, scene);
        sEngine->releaseScriptObject(this, _scenesStack.at(index));
    }
#endif  // AX_ENABLE_GC_FOR_NATIVE_OBJECTS
    _scenesStack.replace(index, scene);

    _nextScene = scene;
    return true;
}

void Director::pushScene(Scene* scene)
{
    (void)tryPushScene(scene);
}

bool Director::tryPushScene(Scene* scene)
{
    std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);

    if (!scene)
    {
        _lastSceneTransitionFailureReason = "scene is null";
        return false;
    }

    if (_sceneTransitionPhase != SceneTransitionPhase::Idle ||
        (!_runningScene && scene == _nextScene))
    {
        _lastSceneTransitionFailureReason = "another scene switch is already in progress";
        return false;
    }

    auto kind = _runningScene ? SceneSwitchKind::Push : SceneSwitchKind::Run;
    if (!beginSceneSwitch(kind, _runningScene, scene))
        return false;

    _sendCleanupToScene = false;
#if AX_ENABLE_GC_FOR_NATIVE_OBJECTS
    auto sEngine = ScriptEngineManager::getInstance()->getScriptEngine();
    if (sEngine)
    {
        sEngine->retainScriptObject(this, scene);
    }
#endif  // AX_ENABLE_GC_FOR_NATIVE_OBJECTS
    _scenesStack.pushBack(scene);
    _nextScene = scene;
    return true;
}

void Director::popScene()
{
    (void)tryPopScene();
}

bool Director::tryPopScene()
{
    std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);
    if (!_runningScene || _sceneTransitionPhase != SceneTransitionPhase::Idle)
    {
        _lastSceneTransitionFailureReason = !_runningScene ? "no running scene"
                                                          : "another scene switch is already in progress";
        return false;
    }

    const ssize_t c = _scenesStack.size();
    if (c <= 1)
    {
        end();
        return true;
    }

    auto* target = _scenesStack.at(c - 2);
    if (!beginSceneSwitch(SceneSwitchKind::Pop, _runningScene, target))
        return false;

#if AX_ENABLE_GC_FOR_NATIVE_OBJECTS
    auto sEngine = ScriptEngineManager::getInstance()->getScriptEngine();
    if (sEngine)
    {
        sEngine->releaseScriptObject(this, _scenesStack.back());
    }
#endif  // AX_ENABLE_GC_FOR_NATIVE_OBJECTS
    _scenesStack.popBack();
    _sendCleanupToScene = true;
    _nextScene          = target;
    return true;
}

void Director::popToRootScene()
{
    (void)tryPopToRootScene();
}

bool Director::tryPopToRootScene()
{
    return tryPopToSceneStackLevel(1);
}

void Director::popToSceneStackLevel(int level)
{
    (void)tryPopToSceneStackLevel(level);
}

bool Director::tryPopToSceneStackLevel(int level)
{
    std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);
    if (!_runningScene || _sceneTransitionPhase != SceneTransitionPhase::Idle)
    {
        _lastSceneTransitionFailureReason = !_runningScene ? "no running scene"
                                                          : "another scene switch is already in progress";
        return false;
    }

    ssize_t c = _scenesStack.size();

    // level 0? -> end
    if (level == 0)
    {
        end();
        return true;
    }

    // current level or lower -> nothing
    if (level >= c)
        return false;

    auto* target = _scenesStack.at(level - 1);
    if (!beginSceneSwitch(SceneSwitchKind::PopToLevel, _runningScene, target))
        return false;

    auto firstOnStackScene = _scenesStack.back();
    if (firstOnStackScene == _runningScene)
    {
#if AX_ENABLE_GC_FOR_NATIVE_OBJECTS
        auto sEngine = ScriptEngineManager::getInstance()->getScriptEngine();
        if (sEngine)
        {
            sEngine->releaseScriptObject(this, _scenesStack.back());
        }
#endif  // AX_ENABLE_GC_FOR_NATIVE_OBJECTS
        _scenesStack.popBack();
        --c;
    }

    // pop stack until reaching desired level
    while (c > level)
    {
        auto current = _scenesStack.back();

        if (current->isRunning())
        {
            current->onExit();
        }

        current->cleanup();
        if (auto* record = findSceneLifecycleRecord(current))
        {
            record->lifecycle    = SceneLifecycleState::Inactive;
            record->timersPaused = true;
            record->inputEnabled = false;
        }
#if AX_ENABLE_GC_FOR_NATIVE_OBJECTS
        auto sEngine = ScriptEngineManager::getInstance()->getScriptEngine();
        if (sEngine)
        {
            sEngine->releaseScriptObject(this, _scenesStack.back());
        }
#endif  // AX_ENABLE_GC_FOR_NATIVE_OBJECTS
        _scenesStack.popBack();
        --c;
    }

    _nextScene = _scenesStack.back();

    // cleanup running scene
    _sendCleanupToScene = true;
    return true;
}

Scene* Director::popPreviousSceneOut()
{
    if (_sceneTransitionPhase != SceneTransitionPhase::Idle || _nextScene)
    {
        return nullptr;
    }

    const auto numScenes = _scenesStack.size();

    if (numScenes < 2)
    {
        return nullptr;
    }

    const auto previousSceneIndex = numScenes - 2;

    auto previousScene = _scenesStack.at(previousSceneIndex);
    previousScene->retain();
    previousScene->autorelease();

#if AX_ENABLE_GC_FOR_NATIVE_OBJECTS
    auto sEngine = ScriptEngineManager::getInstance()->getScriptEngine();
    if (sEngine)
    {
        sEngine->releaseScriptObject(this, previousScene);
    }
#endif  // AX_ENABLE_GC_FOR_NATIVE_OBJECTS

    _scenesStack.erase(previousSceneIndex);

    return previousScene;
}

void Director::end()
{
    auto app = Application::getInstance();
    if (app)
        app->applicationWillQuit();
    _cleanupDirectorInNextLoop = true;
}

void Director::restart()
{
    _restartDirectorInNextLoop = true;
}

void Director::reset()
{
    {
        std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);
        clearSceneSwitchTransaction();
        _sceneLifecycleTable.clear();
        setInputDispatchEnabled(true);
    }

#if AX_ENABLE_GC_FOR_NATIVE_OBJECTS
    auto sEngine = ScriptEngineManager::getInstance()->getScriptEngine();
#endif  // AX_ENABLE_GC_FOR_NATIVE_OBJECTS

    if (_runningScene)
    {
#if AX_ENABLE_GC_FOR_NATIVE_OBJECTS
        if (sEngine)
        {
            sEngine->releaseScriptObject(this, _runningScene);
        }
#endif  // AX_ENABLE_GC_FOR_NATIVE_OBJECTS
        _runningScene->onExit();

        // Ensure incoming scene is correctly deactivated if the
        // director is reset during a scene transition
        auto transition = dynamic_cast<TransitionScene*>(_runningScene);
        if (transition)
            transition->getInScene()->onExit();

        _runningScene->cleanup();
        _runningScene->release();
    }

    _runningScene = nullptr;
    _nextScene    = nullptr;

    _eventDispatcher->dispatchEvent(_eventDirectorReset);

#if defined(AX_ENABLE_AUDIO)
    // Fix github issue: https://github.com/axmolengine/axmol/issues/550
    // !!!The AudioEngine hold scheduler must end before Director destroyed, otherwise, just lead app crash
    AudioEngine::end();
#endif

    // cleanup scheduler
    getScheduler()->unscheduleAll();

    if (_notificationNode)
    {
        _notificationNode->onExit();
        _notificationNode->cleanup();
        _notificationNode->release();
    }

    _notificationNode = nullptr;

    // remove all objects, but don't release it.
    // runWithScene might be executed after 'end'.
#if AX_ENABLE_GC_FOR_NATIVE_OBJECTS
    if (sEngine)
    {
        for (const auto& scene : _scenesStack)
        {
            if (scene)
                sEngine->releaseScriptObject(this, scene);
        }
    }
#endif  // AX_ENABLE_GC_FOR_NATIVE_OBJECTS

    while (!_scenesStack.empty())
    {
        _scenesStack.popBack();
    }

    deactivate();

    AX_SAFE_RELEASE_NULL(_FPSLabel);
    AX_SAFE_RELEASE_NULL(_drawnBatchesLabel);
    AX_SAFE_RELEASE_NULL(_drawnVerticesLabel);
    AX_SAFE_RELEASE_NULL(_VRModeLabel);
    _isStatusLabelUpdated = true;

    // purge bitmap cache
    FontFNT::purgeCachedData();
    FontAtlasCache::purgeCachedData();

    FontFreeType::shutdownFreeType();

    // purge all managed caches
    AnimationCache::destroyInstance();
    SpriteFrameCache::destroyInstance();
    FileUtils::destroyInstance();

    ProgramStateRegistry::destroyInstance();

    // axmol specific data structures
    UserDefault::destroyInstance();

    destroyTextureCache();

#if defined(AX_ENABLE_3D)
    VertexInputBinding::purgeCache();
    MeshDataCache::destroyInstance();
    MeshMaterial::releaseBuiltInMaterial();
    MeshMaterial::releaseCachedMaterial();
#endif

    rhi::SamplerRegistry::destroyInstance();
}

void Director::cleanupDirector()
{
    reset();

    _eventDispatcher->dispatchEvent(_eventBeforeGfxDrop);

    // Before destory RHI, clear current pool once
    _poolManager->getCurrentPool()->clear();

    // RenderViewCore owns the SceneCompositor and runtime presentation resources;
    // release them before dropping the graphics backend.
    if (_renderView)
        _renderView->onGfxDestory();

    // If any graphics resources not cleanup or leaked, will crash on linux when destroy graphics context,
    // so we should cleanup any graphics resources.
    AX_SAFE_DELETE(_renderer);

    ProgramManager::destroyInstance();
    VertexLayoutManager::destroyInstance();

    rhi::GraphicsCore::shutdown();

    if (_renderView)
    {
        _renderView->end();
        _renderView = nullptr;
    }

    _eventDispatcher->dispatchEvent(_eventAfterGfxDrop);

#if AX_TARGET_PLATFORM == AX_PLATFORM_IOS || AX_TARGET_PLATFORM == AX_PLATFORM_ANDROID
    utils::killCurrentProcess();
#endif
}

void Director::restartDirector()
{
    reset();

    // Texture cache need to be reinitialized
    initTextureCache();

    // Reschedule for action manager
    getScheduler()->scheduleUpdate(getActionManager(), Scheduler::PRIORITY_SYSTEM, false);

    // release the objects
    _poolManager->getCurrentPool()->clear();

    // Restart animation
    activate();

    // Real restart in script level
#if AX_ENABLE_SCRIPT_BINDING
    ScriptEvent scriptEvent(kRestartGame, nullptr);
    ScriptEngineManager::sendEventToLua(scriptEvent);
#endif

    setRenderDefaults();

#if AX_ENABLE_CONTEXT_LOSS_RECOVERY
    // listen the event that renderer was recreated on Android/WP8
    _rendererRecreatedListener = CustomEventListener::create(EVENT_RENDERER_RECREATED, [this](CustomEvent*) {
        _isStatusLabelUpdated = true;  // Force recreation of textures
    });

    _eventDispatcher->addEventListenerWithFixedPriority(_rendererRecreatedListener, -1);
#endif
}

void Director::setNextScene()
{
    std::lock_guard<std::recursive_mutex> lock(_sceneTransitionMutex);

    if (_sceneTransitionPhase == SceneTransitionPhase::Animating &&
        _sceneSwitchKind == SceneSwitchKind::FinishTransition)
    {
        finishTransitionSceneSwitch();
        return;
    }

    if (_sceneTransitionPhase == SceneTransitionPhase::Pending)
    {
        finishPendingSceneSwitch();
        return;
    }
}

void Director::pause()
{
    if (_paused)
    {
        return;
    }

    _oldAnimationInterval = _animationInterval;

#if AX_REDUCE_PAUSED_CPU_USAGE
    // when paused, don't consume CPU
    setAnimationInterval(1 / 4.0, SetIntervalReason::BY_DIRECTOR_PAUSE);
#endif
    _paused = true;
}

void Director::resume()
{
    if (!_paused)
    {
        return;
    }

#if AX_REDUCE_PAUSED_CPU_USAGE
    setAnimationInterval(_oldAnimationInterval, SetIntervalReason::BY_ENGINE);
#endif

    _paused    = false;
    _deltaTime = 1e-6f;
    // fix issue #3509, skip one fps to avoid incorrect time calculation.
    setNextDeltaTimeZero(true);
}

void Director::updateFrameRate()
{
    // Frame rate should be the real value of current frame.
    _frameRate = 1.0f / _deltaTime;
}

#if !AX_STRIP_FPS

// display the FPS using a LabelAtlas
// updates the FPS every frame
void Director::showStats()
{
    if (_isStatusLabelUpdated)
    {
        createStatsLabel();
        _isStatusLabelUpdated = false;
    }

    static uint32_t prevCalls = 0;
    static uint32_t prevVerts = 0;

    ++_frames;
    _accumDt += _deltaTime;

    if (_statsDisplay && _FPSLabel && _drawnBatchesLabel && _drawnVerticesLabel)
    {
        char buffer[30];

        // Probably we don't need this anymore since
        // the framerate is using a low-pass filter
        // to make the FPS stable
        if (_accumDt > AX_DIRECTOR_STATS_INTERVAL)
        {
            auto msg = fmt::format_to_z(buffer, "{:.1f} / {:.3f}", _frames / _accumDt, _secondsPerFrame);
            _FPSLabel->setString(msg);
            _accumDt = 0;
            _frames  = 0;
        }

        auto* overlayCamera = getOverlayCamera();
        if (overlayCamera)
        {
            overlayCamera->apply();
        }

        auto currentCalls = (uint32_t)_renderer->getDrawnBatches();
        auto currentVerts = (uint32_t)_renderer->getDrawnVertices();
        if (currentCalls != prevCalls)
        {
            auto msg = fmt::format_to_z(buffer, "Draw calls:{:6d}", currentCalls);
            _drawnBatchesLabel->setString(msg);
            prevCalls = currentCalls;
        }

        if (currentVerts != prevVerts)
        {
            auto msg = fmt::format_to_z(buffer, "Vertices:  {:6d}", currentVerts);
            _drawnVerticesLabel->setString(msg);
            prevVerts = currentVerts;
        }

        const Mat4& identity = Mat4::identity;
        if (overlayCamera)
        {
            SceneRenderState overlayState(_renderer, overlayCamera);
            _drawnVerticesLabel->visit(overlayState, identity, 0);
            _drawnBatchesLabel->visit(overlayState, identity, 0);
            _FPSLabel->visit(overlayState, identity, 0);
        }
    }
}

void Director::showVRModeIndicator()
{
    if (!_renderView->isVRActive())
    {
        AX_SAFE_RELEASE_NULL(_VRModeLabel);
        return;
    }

    if (!_VRModeLabel)
    {
        _VRModeLabel = Label::createWithSystemFont("VR Mode Active", "Arial", 28);
        _VRModeLabel->retain();
        _VRModeLabel->setAnchorPoint(Vec2(0.5f, 0.5f));
        auto safeSize = getSafeAreaRect().size;
        _VRModeLabel->setPosition(Vec2(safeSize.width * 0.5f, safeSize.height * 0.5f));
        _VRModeLabel->enableOutline(Color32::black, 2);
    }

    auto* overlayCamera = getOverlayCamera();
    if (overlayCamera)
    {
        overlayCamera->apply();
        SceneRenderState overlayState(_renderer, overlayCamera);
        _VRModeLabel->visit(overlayState, Mat4::identity, 0);
    }
}

void Director::calculateMPF()
{
    static float prevSecondsPerFrame = 0;
    static const float MPF_FILTER    = 0.10f;

    _secondsPerFrame    = _deltaTime * MPF_FILTER + (1 - MPF_FILTER) * prevSecondsPerFrame;
    prevSecondsPerFrame = _secondsPerFrame;
}

// returns the FPS image data pointer and len
void Director::getFPSImageData(unsigned char** datapointer, ssize_t* length)
{
    // FIXME: fixed me if it should be used
    *datapointer = ax_fps_images_png;
    *length      = ax_fps_images_len();
}

void Director::createStatsLabel()
{
    Texture2D* texture             = nullptr;
    std::string fpsString          = "00.0";
    std::string drawBatchString    = "000";
    std::string drawVerticesString = "00000";
    if (_FPSLabel)
    {
        fpsString          = _FPSLabel->getString();
        drawBatchString    = _drawnBatchesLabel->getString();
        drawVerticesString = _drawnVerticesLabel->getString();

        AX_SAFE_RELEASE_NULL(_FPSLabel);
        AX_SAFE_RELEASE_NULL(_drawnBatchesLabel);
        AX_SAFE_RELEASE_NULL(_drawnVerticesLabel);
        _textureCache->removeTextureForKey("/ax_fps_images");
        FileUtils::getInstance()->purgeCachedEntries();
    }

    unsigned char* data = nullptr;
    ssize_t dataLength  = 0;
    getFPSImageData(&data, &dataLength);

    Image* image = new Image();
    bool isOK    = image->initWithImageData(data, dataLength, false);
    if (!isOK)
    {
        delete image;
        AXLOGE("{}", "Fails: init fps_images");
        return;
    }

    texture = _textureCache->addImage(image, "/ax_fps_images");
    AX_SAFE_RELEASE(image);

    /*
     We want to use an image which is stored in the file named ccFPSImage.c
     for any design resolutions and all resource resolutions.

     To achieve this, we need to ignore 'contentScaleFactor' in 'AtlasNode' and 'LabelAtlas'.
     So I added a new method called 'setIgnoreContentScaleFactor' for 'AtlasNode',
     this is not exposed to game developers, it's only used for displaying FPS now.
     */
    float scaleFactor = 1 / AX_CONTENT_SCALE_FACTOR();

    _FPSLabel = LabelAtlas::create(fpsString, texture, 12, 32, '.');
    _FPSLabel->retain();
    _FPSLabel->setIgnoreContentScaleFactor(true);
    _FPSLabel->setScale(scaleFactor);

    _drawnBatchesLabel = LabelAtlas::create(drawBatchString, texture, 12, 32, '.');
    _drawnBatchesLabel->retain();
    _drawnBatchesLabel->setIgnoreContentScaleFactor(true);
    _drawnBatchesLabel->setScale(scaleFactor);

    _drawnVerticesLabel = LabelAtlas::create(drawVerticesString, texture, 12, 32, '.');
    _drawnVerticesLabel->retain();
    _drawnVerticesLabel->setIgnoreContentScaleFactor(true);
    _drawnVerticesLabel->setScale(scaleFactor);

    setStatsAnchor();
}

void Director::setStatsAnchor(AnchorPreset anchor)
{
    if (!_statsDisplay)
        return;

    // Initialize stat counters
    if (!_FPSLabel)
        showStats();

    {
        static Vec2 _fpsPosition = {0, 0};
        auto safeOrigin          = getSafeAreaRect().origin;
        auto safeSize            = getSafeAreaRect().size;
        const int height_spacing = (int)(22 / AX_CONTENT_SCALE_FACTOR());

        switch (anchor)
        {
        case AnchorPreset::BOTTOM_LEFT:
            _fpsPosition = Vec2(0, 0);
            _drawnVerticesLabel->setAnchorPoint({0, 0});
            _drawnBatchesLabel->setAnchorPoint({0, 0});
            _FPSLabel->setAnchorPoint({0, 0});
            break;
        case AnchorPreset::CENTER_LEFT:
            _fpsPosition = Vec2(0, safeSize.height / 2 - height_spacing * 1.5);
            _drawnVerticesLabel->setAnchorPoint({0, 0.0});
            _drawnBatchesLabel->setAnchorPoint({0, 0.0});
            _FPSLabel->setAnchorPoint({0, 0});
            break;
        case AnchorPreset::TOP_LEFT:
            _fpsPosition = Vec2(0, safeSize.height - height_spacing * 3);
            _drawnVerticesLabel->setAnchorPoint({0, 0});
            _drawnBatchesLabel->setAnchorPoint({0, 0});
            _FPSLabel->setAnchorPoint({0, 0});
            break;
        case AnchorPreset::BOTTOM_RIGHT:
            _fpsPosition = Vec2(safeSize.width, 0);
            _drawnVerticesLabel->setAnchorPoint({1, 0});
            _drawnBatchesLabel->setAnchorPoint({1, 0});
            _FPSLabel->setAnchorPoint({1, 0});
            break;
        case AnchorPreset::CENTER_RIGHT:
            _fpsPosition = Vec2(safeSize.width, safeSize.height / 2 - height_spacing * 1.5);
            _drawnVerticesLabel->setAnchorPoint({1, 0.0});
            _drawnBatchesLabel->setAnchorPoint({1, 0.0});
            _FPSLabel->setAnchorPoint({1, 0.0});
            break;
        case AnchorPreset::TOP_RIGHT:
            _fpsPosition = Vec2(safeSize.width, safeSize.height - height_spacing * 3);
            _drawnVerticesLabel->setAnchorPoint({1, 0});
            _drawnBatchesLabel->setAnchorPoint({1, 0});
            _FPSLabel->setAnchorPoint({1, 0});
            break;
        case AnchorPreset::BOTTOM_CENTER:
            _fpsPosition = Vec2(safeSize.width / 2, 0);
            _drawnVerticesLabel->setAnchorPoint({0.5, 0});
            _drawnBatchesLabel->setAnchorPoint({0.5, 0});
            _FPSLabel->setAnchorPoint({0.5, 0});
            break;
        case AnchorPreset::CENTER:
            _fpsPosition = Vec2(safeSize.width / 2, safeSize.height / 2 - height_spacing * 1.5);
            _drawnVerticesLabel->setAnchorPoint({0.5, 0.0});
            _drawnBatchesLabel->setAnchorPoint({0.5, 0.0});
            _FPSLabel->setAnchorPoint({0.5, 0.0});
            break;
        case AnchorPreset::TOP_CENTER:
            _fpsPosition = Vec2(safeSize.width / 2, safeSize.height - height_spacing * 3);
            _drawnVerticesLabel->setAnchorPoint({0.5, 0});
            _drawnBatchesLabel->setAnchorPoint({0.5, 0});
            _FPSLabel->setAnchorPoint({0.5, 0});
            break;
        default:  // FPSPosition::BOTTOM_LEFT
            _fpsPosition = Vec2(0, 0);
            _drawnVerticesLabel->setAnchorPoint({0, 0});
            _drawnBatchesLabel->setAnchorPoint({0, 0});
            _FPSLabel->setAnchorPoint({0, 0});
            break;
        }

        _drawnVerticesLabel->setPosition(Vec2(0, height_spacing * 2.0f) + _fpsPosition + safeOrigin);
        _drawnBatchesLabel->setPosition(Vec2(0, height_spacing * 1.0f) + _fpsPosition + safeOrigin);
        _FPSLabel->setPosition(Vec2(0, height_spacing * 0.0f) + _fpsPosition + safeOrigin);
    }
}

#endif  // #if !AX_STRIP_FPS

void Director::setContentScaleFactor(float scaleFactor)
{
    if (scaleFactor != _contentScaleFactor)
    {
        _contentScaleFactor   = scaleFactor;
        _isStatusLabelUpdated = true;
    }
}

void Director::setNotificationNode(Node* node)
{
    if (_notificationNode != nullptr)
    {
        _notificationNode->onExitTransitionDidStart();
        _notificationNode->onExit();
        _notificationNode->cleanup();
    }
    AX_SAFE_RELEASE(_notificationNode);

    _notificationNode = node;
    if (node == nullptr)
        return;
    _notificationNode->onEnter();
    _notificationNode->onEnterTransitionDidFinish();
    AX_SAFE_RETAIN(_notificationNode);
}

void Director::setScheduler(Scheduler* scheduler)
{
    if (_scheduler != scheduler)
    {
        AX_SAFE_RETAIN(scheduler);
        AX_SAFE_RELEASE(_scheduler);
        _scheduler = scheduler;
    }
}

JobHandle Director::runAsync(std::function<void()> task, std::function<void()> done)
{
    if (!task)
        return {};

    return _jobSystem->enqueue([task = std::move(task), done = std::move(done), this]() mutable {
        task();
        if (done)
            this->postTask(std::move(done));
    });
}

void Director::setActionManager(ActionManager* actionManager)
{
    if (_actionManager != actionManager)
    {
        AX_SAFE_RETAIN(actionManager);
        AX_SAFE_RELEASE(_actionManager);
        _actionManager = actionManager;
    }
}

void Director::setEventDispatcher(EventDispatcher* dispatcher)
{
    assert(dispatcher);
    if (!dispatcher)
        return;
    if (_eventDispatcher != dispatcher)
    {
        AX_SAFE_RETAIN(dispatcher);
        AX_SAFE_RELEASE(_eventDispatcher);
        _eventDispatcher = dispatcher;
    }
}

void Director::activate()
{
    activate(SetIntervalReason::BY_ENGINE);
}

void Director::activate(SetIntervalReason reason)
{
    _lastUpdate = std::chrono::steady_clock::now();

    _active = true;

    _axmol_thread_id = std::this_thread::get_id();

    AX_PROFILER_THREAD_NAME("MainThread");

    Application::getInstance()->setAnimationInterval(_animationInterval);

    // fix issue #3509, skip one fps to avoid incorrect time calculation.
    setNextDeltaTimeZero(true);
}

void Director::postTask(std::function<void()> task, TaskTiming timing)
{
    if (!task) [[unlikely]]
        return;

    if (timing == TaskTiming::NextUpdate)
        _nextUpdateTasks.enqueue(std::move(task));
    else
    {
        _frameBoundaryTasks.enqueue(std::move(task));
        ApplicationCore* axmolApp = Application::getInstance();
        axmolApp->postBoundaryTaskSignal();
    }
}

void Director::clearPendingTasks(TaskTiming timing)
{
    FrameTaskQueue dummyQueue;
    if (timing == TaskTiming::NextUpdate)
        _nextUpdateTasks.swap(dummyQueue);
    else
        _frameBoundaryTasks.swap(dummyQueue);
}

void Director::performFrameBoundaryTasks()
{
    performFrameTasks(_frameBoundaryTasks);
}

void Director::performFrameTasks(FrameTaskQueue& frameTasks)
{
    size_t count = frameTasks.size_approx();
    if (count > 0)
    {
        std::function<void()> op;
        while (count-- > 0 && frameTasks.try_dequeue(op))
        {
            op();
            op = nullptr;
        }
    }
}

void Director::renderFrame()
{
    if (_renderView)
        _renderView->pollEvents();

    if (_cleanupDirectorInNextLoop) [[unlikely]]
    {
        _cleanupDirectorInNextLoop = false;
        cleanupDirector();
        return;
    }

    if (_restartDirectorInNextLoop) [[unlikely]]
    {
        _restartDirectorInNextLoop = false;
        restartDirector();
        return;
    }

    if (!_active) [[unlikely]]
        return;

    AX_PROFILER_ZONE_SCOPED;

    const auto canRender = _renderer->beginFrame();

    // calculate "global" dt
    calculateDeltaTime();

    // tick before glClear: issue #533
    if (!_paused)
    {
        _eventDispatcher->dispatchEvent(_eventBeforeUpdate);
        _scheduler->update(_deltaTime);
        performFrameTasks(_nextUpdateTasks);
        _eventDispatcher->dispatchEvent(_eventAfterUpdate);
    }

    if (canRender) [[likely]]
    {
        _renderer->clear(ClearFlag::ALL, _clearColor, 1, 0, -10000.0);

        _eventDispatcher->dispatchEvent(_eventBeforeDraw);

        /* to avoid flickr, nextScene MUST be here: after tick and before draw.
         * FIXME: Which bug is this one. It seems that it can't be reproduced with v0.9
         */
        if (_nextScene)
        {
            setNextScene();
        }

        if (_runningScene)
        {
            _runningScene->tick(_deltaTime);

            // clear draw stats
            _renderer->clearDrawStats();

            // render the scene
            _renderView->renderScene(_renderer, _runningScene);

            _eventDispatcher->dispatchEvent(_eventAfterVisit);
        }

        // draw the notifications node
        if (_notificationNode)
        {
            auto* overlayCamera = getOverlayCamera();
            if (overlayCamera)
            {
                overlayCamera->apply();
                SceneRenderState overlayState(_renderer, overlayCamera);
                _notificationNode->visit(overlayState, Mat4::identity, 0);
            }
        }

        updateFrameRate();

        if (_statsDisplay)
        {
#if !AX_STRIP_FPS
            showStats();
#endif
        }

#ifdef AX_ENABLE_OPENXR
        showVRModeIndicator();
#endif

        _renderer->render();

        _eventDispatcher->dispatchEvent(_eventAfterDraw);

        _totalFrames++;

        // swap buffers
        if (_renderView)
        {
            _renderView->swapBuffers();
        }

        _renderer->endFrame();
    }

    if (_statsDisplay)
    {
#if !AX_STRIP_FPS
        calculateMPF();
#endif
    }

    _poolManager->getCurrentPool()->clear();

    AX_PROFILER_FRAME_MARK;
}

void Director::renderFrame(float dt)
{
    _deltaTime               = dt;
    _deltaTimePassedByCaller = true;
    renderFrame();
}

void Director::deactivate()
{
    _active = false;
}

void Director::setAnimationInterval(float interval)
{
    setAnimationInterval(interval, SetIntervalReason::BY_GAME);
}

void Director::setAnimationInterval(float interval, SetIntervalReason reason)
{
    _animationInterval = interval;
    if (_active)
    {
        deactivate();
        activate(reason);
    }
}

}  // namespace ax
