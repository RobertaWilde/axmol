#include <doctest.h>

#include <string>
#include <vector>

#include "axmol/3d/Terrain.h"
#include "axmol/base/PointerEvent.h"
#include "axmol/platform/FileUtils.h"
#include "axmol/platform/Image.h"
#include "axmol/rhi/GraphicsCore.h"
#include "axmol/rhi/Program.h"
#include "axmol/rhi/SamplerRegistry.h"
#include "axmol/scene/Camera.h"

using namespace ax;

namespace
{
std::string writeTestImage(std::string_view name, int width, int height, uint8_t value)
{
    std::vector<uint8_t> pixels(static_cast<size_t>(width * height * 4), 255);
    for (size_t i = 0; i < pixels.size(); i += 4)
    {
        pixels[i]     = value;
        pixels[i + 1] = value;
        pixels[i + 2] = value;
        pixels[i + 3] = 255;
    }

    auto fileUtils = FileUtils::getInstance();
    auto writable  = fileUtils->getWritablePath();
    auto filename  = std::string(name);
    auto path      = writable + filename;

    Image image;
    REQUIRE(image.initWithRawData(pixels.data(), static_cast<ssize_t>(pixels.size()), width, height, 8));
    REQUIRE(image.saveToFile(path));
    fileUtils->addSearchPath(writable, true);
    return filename;
}

void checkVec3Near(const Vec3& actual, const Vec3& expected, float epsilon = 0.001f)
{
    CHECK(actual.x == doctest::Approx(expected.x).epsilon(epsilon));
    CHECK(actual.y == doctest::Approx(expected.y).epsilon(epsilon));
    CHECK(actual.z == doctest::Approx(expected.z).epsilon(epsilon));
}
}  // namespace

TEST_CASE("Terrain ray hit keeps local intersection and pointer world hit spaces separate")
{
    if (!rhi::GraphicsCore::device())
    {
        WARN("Terrain GPU resources require an active RHI driver; skipping this environment.");
        return;
    }

    const std::string heightMap = writeTestImage("terrain-hit-height.png", 4, 4, 128);
    const std::string detailMap = writeTestImage("terrain-hit-detail.png", 4, 4, 200);

    Terrain::TerrainData data(heightMap, detailMap, Vec2(2.0f, 2.0f), 10.0f, 1.0f);
    data._detailMapAmount = 1;
    auto terrain          = Terrain::create(data, Terrain::CrackFixedType::INCREASE_LOWER);
    REQUIRE(terrain != nullptr);
    terrain->retain();

    terrain->setPosition3D(Vec3(25.0f, 7.0f, -11.0f));
    terrain->setScale(2.0f);

    Vec3 worldRayOrigin(0.0f, 20.0f, 0.0f);
    terrain->getNodeToWorldTransform().transformPoint(&worldRayOrigin);
    Ray worldRay(worldRayOrigin, Vec3(0.0f, -1.0f, 0.0f));

    Vec3 localHit;
    REQUIRE(terrain->getIntersectionPoint(worldRay, localHit));
    CHECK(localHit.x == doctest::Approx(0.0f).epsilon(0.001f));
    CHECK(localHit.z == doctest::Approx(0.0f).epsilon(0.001f));

    Vec3 expectedWorldHit = localHit;
    terrain->getNodeToWorldTransform().transformPoint(&expectedWorldHit);

    PointerInputState inputState;
    inputState.id   = 42;
    inputState.type = PointerType::Controller;

    PointerEvent event;
    event.setPointerInfo(InputPhase::PointerMove, Vec2::zero, inputState);
    event.setRay(worldRay);

    auto camera = Camera::create();
    camera->configurePerspective(60.0f, 1.0f, 0.1f, 100.0f);
    REQUIRE(camera != nullptr);

    Vec3 pointerWorldHit;
    event.setCamera(camera);
    REQUIRE(terrain->onPointerHitTest(&event, &pointerWorldHit));
    checkVec3Near(pointerWorldHit, expectedWorldHit);

    const float distanceOnRay = (pointerWorldHit - worldRay.origin).dot(worldRay.direction);
    Vec3 closestOnRay         = worldRay.origin + worldRay.direction * distanceOnRay;
    checkVec3Near(pointerWorldHit, closestOnRay);

    terrain->release();
}

TEST_CASE("Terrain grazing-angle sampling uses anisotropic mipmapped samplers")
{
    if (!rhi::GraphicsCore::device())
    {
        WARN("Terrain GPU resources require an active RHI driver; skipping this environment.");
        return;
    }

    // 4x4 RGBA images are enough: mip generation must produce a full chain
    // (base + 2 levels), which is what the grazing-angle fix relies on.
    const std::string heightMap = writeTestImage("terrain-aniso-height.png", 4, 4, 128);
    const std::string detailMap = writeTestImage("terrain-aniso-detail.png", 4, 4, 200);

    Terrain::TerrainData data(heightMap, detailMap, Vec2(2.0f, 2.0f), 10.0f, 1.0f);
    data._detailMapAmount = 1;
    auto terrain          = Terrain::create(data, Terrain::CrackFixedType::SKIRT);
    REQUIRE(terrain != nullptr);
    terrain->retain();

    auto* programState = terrain->getProgramState();
    REQUIRE(programState != nullptr);
    auto* program = programState->getProgram();
    REQUIRE(program != nullptr);

    auto* samplerRegistry = rhi::SamplerRegistry::getInstance();

    // Every sampler the terrain fragment shader declares must be a built-in
    // anisotropic preset with trilinear mip filtering. Deterministic LOD
    // selection plus anisotropy is what keeps grazing-angle pixels stable
    // while the camera rotates.
    for (const auto& sampler : program->getActiveSamplerInfos())
    {
        REQUIRE_MESSAGE(sampler.presetIndex >= 0, "terrain samplers must resolve to built-in presets");

        const auto& desc = samplerRegistry->getSamplerDesc(sampler.samplerId);
        CHECK(desc.minFilter == rhi::SamplerFilter::MIN_ANISOTROPIC);
        CHECK(desc.magFilter == rhi::SamplerFilter::MAG_LINEAR);
        CHECK(desc.mipFilter == rhi::SamplerFilter::MIP_LINEAR);
        CHECK(desc.anisotropy > 0);
    }

    // The detail texture must carry a generated mip chain; otherwise the
    // anisotropic mip sampler would have nothing to filter at grazing angles.
    auto* detailTexture = terrain->getDetailMap(0);
    REQUIRE(detailTexture != nullptr);
    CHECK(detailTexture->hasMipmaps());

    // Sampler resolution must be frame-invariant: re-querying the same
    // binding repeatedly has to return identical sampler ids, otherwise the
    // filtered area would visibly change between frames during rotation.
    const auto samplerCount = program->getActiveSamplerInfos().size();
    for (int repeat = 0; repeat < 3; ++repeat)
    {
        size_t seen = 0;
        for (const auto& sampler : program->getActiveSamplerInfos())
        {
            auto id = program->getTextureSampler(sampler.binding);
            CHECK(id == sampler.samplerId);
            ++seen;
        }
        CHECK(seen == samplerCount);
    }

    terrain->release();
}

TEST_CASE("Terrain light map generates mipmaps for anisotropic sampling")
{
    if (!rhi::GraphicsCore::device())
    {
        WARN("Terrain GPU resources require an active RHI driver; skipping this environment.");
        return;
    }

    const std::string heightMap = writeTestImage("terrain-light-height.png", 4, 4, 128);
    const std::string detailMap = writeTestImage("terrain-light-detail.png", 4, 4, 200);
    const std::string lightMap  = writeTestImage("terrain-light-map.png", 4, 4, 220);

    Terrain::TerrainData data(heightMap, detailMap, Vec2(2.0f, 2.0f), 10.0f, 1.0f);
    data._detailMapAmount = 1;
    auto terrain          = Terrain::create(data, Terrain::CrackFixedType::SKIRT);
    REQUIRE(terrain != nullptr);
    terrain->retain();

    terrain->setLightMap(lightMap);

    // setLightMap must request GPU-generated mipmaps so AnisoClamp cannot
    // sample an incomplete mip chain at grazing view angles.
    auto* lightMapTexture = terrain->getLightMap();
    REQUIRE(lightMapTexture != nullptr);
    CHECK(lightMapTexture->hasMipmaps());

    terrain->release();
}
