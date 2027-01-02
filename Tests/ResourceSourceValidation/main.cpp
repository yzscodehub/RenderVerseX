#include "AssetImport/SourceResourceLoaders.h"
#include "Core/Log.h"
#include "EngineDevelopmentComposition/EngineDevelopmentComposition.h"
#include "AssetImport/ModelLoader.h"
#include "AssetImport/TextureLoader.h"
#include "Resource/Loader/CookedModelLoader.h"
#include "Resource/Loader/CookedTextureLoader.h"
#include "Resource/ResourceManager.h"
#include "Resource/ResourceSubsystem.h"
#include "Resource/Types/MaterialResource.h"
#include "Resource/Types/ModelResource.h"
#include "Resource/Types/TextureResource.h"
#include "ResourceSource/PollingResourceChangeMonitor.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <type_traits>

namespace
{
    namespace fs = std::filesystem;

    class LogEnvironment final : public ::testing::Environment
    {
    public:
        void SetUp() override { RVX::Log::Initialize(); }
        void TearDown() override { RVX::Log::Shutdown(); }
    };

    [[maybe_unused]] const auto* g_logEnvironment =
        ::testing::AddGlobalTestEnvironment(new LogEnvironment);

    class TemporaryDirectory final
    {
    public:
        TemporaryDirectory()
        {
            const auto suffix = std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count());
            m_path = fs::temp_directory_path() /
                ("RVX_ResourceSourceValidation_" + suffix);
            fs::create_directories(m_path);
        }

        ~TemporaryDirectory()
        {
            std::error_code error;
            fs::remove_all(m_path, error);
        }

        [[nodiscard]] const fs::path& Get() const noexcept { return m_path; }

    private:
        fs::path m_path;
    };

    void WriteFile(const fs::path& path, const std::string& text)
    {
        fs::create_directories(path.parent_path());
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(file.is_open());
        file << text;
        ASSERT_TRUE(file.good());
    }
} // namespace

TEST(ResourceSourceValidation, RuntimeCatalogRejectsSourceTextureAndModel)
{
    auto dependencies =
        RVX::Resource::CreateRuntimeResourceManagerDependencies();
    std::string sealError;
    ASSERT_TRUE(dependencies.loaderCatalog.Seal(sealError)) << sealError;

    const auto sourceTexture = dependencies.loaderCatalog.Resolve({
        RVX::ResourceType::Texture,
        RVX::ResourceLoadDomain::Source,
        "assets/albedo.png"});
    EXPECT_EQ(sourceTexture.status,
              RVX::Resource::ResourceLoaderResolveStatus::NotFound);

    const auto cookedTexture = dependencies.loaderCatalog.Resolve({
        RVX::ResourceType::Texture,
        RVX::ResourceLoadDomain::Cooked,
        "cooked/albedo.rva"});
    ASSERT_TRUE(cookedTexture.Succeeded());
    EXPECT_NE(dynamic_cast<RVX::Resource::CookedTextureLoader*>(
                  cookedTexture.loader.get()),
              nullptr);

    const auto sourceModel = dependencies.loaderCatalog.Resolve({
        RVX::ResourceType::Model,
        RVX::ResourceLoadDomain::Source,
        "assets/scene.gltf"});
    EXPECT_EQ(sourceModel.status,
              RVX::Resource::ResourceLoaderResolveStatus::NotFound);

    const auto packageModel = dependencies.loaderCatalog.Resolve({
        RVX::ResourceType::Model,
        RVX::ResourceLoadDomain::Package,
        "package/scene.rva"});
    ASSERT_TRUE(packageModel.Succeeded());
    EXPECT_NE(dynamic_cast<RVX::Resource::CookedModelLoader*>(
                  packageModel.loader.get()),
              nullptr);
}

TEST(ResourceSourceValidation, DevelopmentCompositionAddsExactSourceLoaders)
{
    auto dependencies = RVX::CreateDevelopmentResourceManagerDependencies();
    std::string sealError;
    ASSERT_TRUE(dependencies.loaderCatalog.Seal(sealError)) << sealError;
    ASSERT_NE(dependencies.changeMonitor, nullptr);

    const auto sourceTexture = dependencies.loaderCatalog.Resolve({
        RVX::ResourceType::Texture,
        RVX::ResourceLoadDomain::Source,
        "assets/albedo.png"});
    ASSERT_TRUE(sourceTexture.Succeeded());
    EXPECT_EQ(sourceTexture.matchCount, 1u);
    EXPECT_NE(dynamic_cast<RVX::AssetImport::SourceTextureLoader*>(
                  sourceTexture.loader.get()),
              nullptr);

    const auto sourceModel = dependencies.loaderCatalog.Resolve({
        RVX::ResourceType::Model,
        RVX::ResourceLoadDomain::Source,
        "assets/scene.glb"});
    ASSERT_TRUE(sourceModel.Succeeded());
    EXPECT_EQ(sourceModel.matchCount, 1u);
    EXPECT_NE(dynamic_cast<RVX::AssetImport::SourceModelLoader*>(
                  sourceModel.loader.get()),
              nullptr);

    const auto cookedModel = dependencies.loaderCatalog.Resolve({
        RVX::ResourceType::Model,
        RVX::ResourceLoadDomain::Cooked,
        "cooked/scene.rva"});
    EXPECT_TRUE(cookedModel.Succeeded());
    EXPECT_EQ(cookedModel.matchCount, 1u);
}

TEST(ResourceSourceValidation, DevelopmentEngineBundleIsCompleteAndMoveOnly)
{
    static_assert(!std::is_copy_constructible_v<RVX::EngineRuntimeDependencies>);
    static_assert(
        std::is_nothrow_move_constructible_v<RVX::EngineRuntimeDependencies>);

    RVX::EngineRuntimeDependencies dependencies =
        RVX::CreateDevelopmentEngineRuntimeDependencies();
    ASSERT_TRUE(dependencies.resourceManager.has_value());
    std::string sealError;
    ASSERT_TRUE(
        dependencies.resourceManager->loaderCatalog.Seal(sealError))
        << sealError;
    EXPECT_TRUE(dependencies.shaderPrograms);
    EXPECT_NE(dependencies.resourceManager->changeMonitor, nullptr);

    const auto sourceTexture = dependencies.resourceManager->loaderCatalog.Resolve({
        RVX::ResourceType::Texture,
        RVX::ResourceLoadDomain::Source,
        "assets/albedo.png"});
    EXPECT_TRUE(sourceTexture.Succeeded());
    EXPECT_EQ(sourceTexture.matchCount, 1u);
}

TEST(ResourceSourceValidation, MonitorOnlyReportsObservedSourceChanges)
{
    TemporaryDirectory root;
    const fs::path source = root.Get() / "asset.txt";
    WriteFile(source, "before");

    RVX::ResourceSource::PollingResourceChangeMonitor monitor;
    monitor.Watch(17, source.string());
    EXPECT_TRUE(monitor.Poll().empty());

    std::error_code error;
    const fs::file_time_type original = fs::last_write_time(source, error);
    ASSERT_FALSE(error);
    WriteFile(source, "after");
    fs::last_write_time(source, original + std::chrono::seconds(2), error);
    ASSERT_FALSE(error);

    const std::vector<RVX::ResourceSourceChange> changes = monitor.Poll();
    ASSERT_EQ(changes.size(), 1u);
    EXPECT_EQ(changes.front().resourceId, 17u);
    EXPECT_TRUE(fs::equivalent(changes.front().path, source, error));
    EXPECT_FALSE(error);

    monitor.Unwatch(17);
    fs::last_write_time(source, original + std::chrono::seconds(4), error);
    ASSERT_FALSE(error);
    EXPECT_TRUE(monitor.Poll().empty());
}

TEST(ResourceSourceValidation, DevelopmentSubsystemReceivesChangeMonitor)
{
    TemporaryDirectory root;
    RVX::Resource::ResourceSubsystem subsystem;
    RVX::Resource::ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.enableHotReload = true;
    config.runtimePolicy.mode = RVX::Resource::ResourceRuntimeMode::Editor;
    config.runtimePolicy.allowSourceAssetReads = true;
    config.runtimePolicy.sourceRoot = root.Get().string();

    subsystem.Initialize(
        config,
        RVX::CreateDevelopmentResourceManagerDependencies());
    EXPECT_TRUE(subsystem.GetManager().IsInitialized());
    EXPECT_TRUE(subsystem.GetManager().IsHotReloadEnabled());
    EXPECT_TRUE(
        subsystem.GetManager().GetHotReloadDiagnostic().watcherInitialized);
    subsystem.Deinitialize();
    EXPECT_FALSE(subsystem.GetManager().IsInitialized());
}

TEST(ResourceSourceValidation, SourceModelBindsEveryTextureItsMaterialUses)
{
    // A slot without its texture keeps the material, and with it the model, from ever being uploaded.
    using namespace RVX::Resource;
    TemporaryDirectory root;
    WriteFile(root.Get() / "glass.gltf",
              R"({
  "asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "extensionsUsed": ["KHR_materials_transmission", "KHR_materials_volume", "KHR_materials_specular"],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2}, "indices": 3, "material": 0}]}],
  "materials": [{"extensions": {
    "KHR_materials_transmission": {"transmissionFactor": 1, "transmissionTexture": {"index": 0}},
    "KHR_materials_volume": {"thicknessFactor": 0.1, "thicknessTexture": {"index": 0}},
    "KHR_materials_specular": {"specularTexture": {"index": 0}}}}],
  "textures": [{"source": 0}],
  "images": [{"uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/p9sAAAAASUVORK5CYII="}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"},
    {"bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC2"},
    {"bufferView": 3, "componentType": 5123, "count": 3, "type": "SCALAR"}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36}, {"buffer": 0, "byteOffset": 36, "byteLength": 36},
    {"buffer": 0, "byteOffset": 72, "byteLength": 24}, {"buffer": 0, "byteOffset": 96, "byteLength": 6}],
  "buffers": [{"byteLength": 102, "uri": "data:application/octet-stream;base64,)"
              "AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/"
              "AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAABAAIA"
              R"("}]})");

    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = ResourceRuntimeMode::Editor;
    config.runtimePolicy.allowSourceAssetReads = true;
    config.runtimePolicy.sourceRoot = root.Get().string();
    ResourceManager manager;
    manager.Initialize(config, RVX::CreateDevelopmentResourceManagerDependencies());
    const auto model = manager.Load<ModelResource>("source://glass.gltf");
    ASSERT_TRUE(model);
    ASSERT_EQ(model->GetMaterials().size(), 1u);
    const auto& material = model->GetMaterials().front();
    EXPECT_EQ(material->GetMaterialDefinition().textureSlots.size(), 3u);
    EXPECT_TRUE(material->GetTexture("transmission"));
    EXPECT_TRUE(material->GetTexture("thickness"));
    EXPECT_TRUE(material->GetTexture("specular"));
}

TEST(ResourceSourceValidation, DamagedTextureRecoversOnTheNextFileEdit)
{
    using namespace RVX::Resource;
    TemporaryDirectory root;
    const auto path = root.Get() / "watch.tga";
    // Minimal uncompressed, top-origin BGR texture with one row.
    const auto pixels = [](unsigned char width) {
        std::string bytes(18, '\0');
        bytes[2] = 2;
        bytes[12] = static_cast<char>(width);
        bytes[14] = 1;
        bytes[16] = 24;
        bytes[17] = 32;
        bytes.append(static_cast<size_t>(width) * 3, '\x65');
        return bytes;
    };
    WriteFile(path, pixels(2));
    const auto originalTime = fs::last_write_time(path);
    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.enableHotReload = true;
    config.runtimePolicy.mode = ResourceRuntimeMode::Editor;
    config.runtimePolicy.allowSourceAssetReads = true;
    config.runtimePolicy.sourceRoot = root.Get().string();
    ResourceManager manager;
    manager.Initialize(config, RVX::CreateDevelopmentResourceManagerDependencies());
    ASSERT_TRUE(manager.IsHotReloadEnabled());
    const auto* initial = manager.LoadResource("source://watch.tga");
    ASSERT_NE(initial, nullptr);
    const auto id = initial->GetId();
    const auto previous = manager.TryAcquireLoaded<TextureResource>(id);
    ASSERT_TRUE(previous);
    ASSERT_EQ(previous->GetWidth(), 2u);
    const auto key = manager.FindPublishedAssetKey(id);
    ASSERT_TRUE(key);
    ASSERT_EQ(manager.GetHotReloadDiagnostic().watchedFileCount, 1u);

    WriteFile(path, "truncated");
    fs::last_write_time(path, originalTime + std::chrono::seconds(2));
    manager.CheckForChanges();
    manager.ProcessCompletedLoads();
    const auto failed = manager.GetHotReloadDiagnostic();
    EXPECT_EQ(failed.failedReloadCount, 1u);
    EXPECT_EQ(failed.watchedFileCount, 1u);
    EXPECT_EQ(manager.TryAcquireLoaded<TextureResource>(id).Get(), previous.Get());
    EXPECT_EQ(manager.FindPublishedAssetKey(id), key);

    WriteFile(path, pixels(3));
    fs::last_write_time(path, originalTime + std::chrono::seconds(4));
    manager.CheckForChanges();
    manager.ProcessCompletedLoads();
    const auto replacement = manager.TryAcquireLoaded<TextureResource>(id);
    ASSERT_TRUE(replacement);
    EXPECT_NE(replacement.Get(), previous.Get());
    EXPECT_EQ(previous->GetWidth(), 2u);
    EXPECT_EQ(replacement->GetWidth(), 3u);
    EXPECT_EQ(manager.FindPublishedAssetKey(id), key);
    manager.CheckForChanges();
    const auto restored = manager.GetHotReloadDiagnostic();
    EXPECT_EQ(restored.totalReloadCount, 2u);
    EXPECT_EQ(restored.successfulReloadCount, 1u);
    EXPECT_EQ(restored.failedReloadCount, 1u);
    EXPECT_EQ(restored.watchedFileCount, 1u);
    // Poll consumes the notification even while a generation is leased.
    // Keep a single dirty record and apply the latest complete edit after release.
    auto lease = manager.AcquireAssetResidencyLease(*key);
    ASSERT_TRUE(lease.IsValid());
    WriteFile(path, pixels(4));
    fs::last_write_time(path, originalTime + std::chrono::seconds(6));
    std::thread nonOwner([&] { manager.CheckForChanges(); });
    nonOwner.join();
    EXPECT_EQ(manager.GetHotReloadDiagnostic().pendingReloadCount, 0u);
    manager.CheckForChanges();
    EXPECT_EQ(manager.GetHotReloadDiagnostic().pendingReloadCount, 1u);
    WriteFile(path, pixels(5));
    fs::last_write_time(path, originalTime + std::chrono::seconds(8));
    manager.CheckForChanges();
    EXPECT_EQ(manager.GetHotReloadDiagnostic().pendingReloadCount, 1u);
    EXPECT_EQ(manager.TryAcquireLoaded<TextureResource>(id).Get(), replacement.Get());
    lease.Reset();
    manager.ProcessCompletedLoads();
    manager.CheckForChanges();
    const auto latest = manager.TryAcquireLoaded<TextureResource>(id);
    ASSERT_TRUE(latest);
    EXPECT_EQ(latest->GetWidth(), 5u);
    EXPECT_EQ(replacement->GetWidth(), 3u);
    const auto done = manager.GetHotReloadDiagnostic();
    EXPECT_EQ(done.pendingReloadCount, 0u);
    EXPECT_EQ(done.totalReloadCount, 3u);
    EXPECT_EQ(done.successfulReloadCount, 2u);
    EXPECT_EQ(done.failedReloadCount, 1u);
    manager.Shutdown();
}
