#include "Common/FilesystemLinkTestSupport.h"
#include "Core/Diagnostics/ContentHash.h"
#include "Core/Log.h"
#include "Geometry/Asset/Material.h"
#include "Geometry/Asset/Mesh.h"
#include "Resource/Cooked/CookedMaterialArtifact.h"
#include "Resource/RenderUploadRequestBuilder.h"
#include "Resource/ResourceManager.h"
#include "Resource/ResourceSubsystem.h"
#include "Resource/RuntimeResourcePolicy.h"
#include "Resource/Types/MaterialResource.h"
#include "Resource/Types/MeshResource.h"
#include "Resource/Types/ModelResource.h"
#include "Resource/Types/ShaderResource.h"
#include "Resource/Types/TextureResource.h"
#include "ShaderContracts/ShaderArtifact.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace RVX;
using namespace RVX::Resource;

namespace
{
    namespace fs = std::filesystem;

    void ExpectEquivalentExistingPath(const std::string& actualPath,
                                      const fs::path& expectedPath)
    {
        std::error_code error;
        const bool equivalent =
            fs::equivalent(fs::path(actualPath), expectedPath, error);
        EXPECT_FALSE(error)
            << "filesystem equivalence failed for actual='" << actualPath
            << "' expected='" << expectedPath.string()
            << "': " << error.message();
        EXPECT_TRUE(equivalent)
            << "paths do not identify the same existing file: actual='"
            << actualPath << "' expected='" << expectedPath.string() << "'";
    }

    class LogEnvironment : public ::testing::Environment
    {
    public:
        void SetUp() override
        {
            Log::Initialize();
        }

        void TearDown() override
        {
            Log::Shutdown();
        }
    };

    [[maybe_unused]] const auto* g_logEnvironment =
        ::testing::AddGlobalTestEnvironment(new LogEnvironment);

    class RecordingResource final : public IResource
    {
    public:
        explicit RecordingResource(ResourceType type)
            : m_type(type)
        {
        }

        ResourceType GetType() const override { return m_type; }

        const char* GetTypeName() const override
        {
            return GetResourceTypeName(m_type);
        }

    private:
        ResourceType m_type = ResourceType::Unknown;
    };

    class RecordingLoader final : public IResourceLoader
    {
    public:
        explicit RecordingLoader(ResourceType type)
            : m_type(type)
        {
        }

        ResourceType GetResourceType() const override { return m_type; }

        std::vector<std::string> GetSupportedExtensions() const override
        {
            return {".png", ".rva"};
        }

        bool Supports(
            const ResourceLoaderRequest& request) const noexcept override
        {
            return request.type == m_type;
        }

        bool Prepare(const ResourceLoadPreparationContext& context,
                     PreparedResourceBundle& outBundle,
                     ResourceLoadError& outError) override
        {
            ++loadCount;
            lastPath = context.resolvedPath;
            auto* resource = new RecordingResource(m_type);
            resource->SetId(context.rootResourceId);
            resource->SetPath(context.requestedPath);
            if (!outBundle.SetRoot(ResourceHandle<IResource>(resource)))
            {
                outError = {ResourceLoadErrorCode::LoaderFailure,
                            "RecordingLoader failed to prepare its root resource."};
                return false;
            }
            return true;
        }

        ResourceType m_type = ResourceType::Unknown;
        uint32 loadCount = 0;
        std::string lastPath;
    };

    class RecordingChangeMonitor final : public IResourceChangeMonitor
    {
    public:
        void Watch(ResourceId resourceId, std::string path) override
        {
            watched[resourceId] = std::move(path);
        }

        void Unwatch(ResourceId resourceId) override
        {
            watched.erase(resourceId);
        }

        std::vector<ResourceSourceChange> Poll() override
        {
            std::vector<ResourceSourceChange> result;
            result.swap(pending);
            return result;
        }

        void Queue(ResourceId resourceId)
        {
            const auto found = watched.find(resourceId);
            ASSERT_NE(found, watched.end());
            pending.push_back({resourceId, found->second});
        }

        std::unordered_map<ResourceId, std::string> watched;
        std::vector<ResourceSourceChange> pending;
    };

    class BlockingLoader final : public IResourceLoader
    {
    public:
        BlockingLoader(std::promise<void>* started, std::shared_future<void> release)
            : m_started(started)
            , m_release(std::move(release))
        {
        }

        ResourceType GetResourceType() const override { return ResourceType::Texture; }

        std::vector<std::string> GetSupportedExtensions() const override
        {
            return {".png"};
        }

        bool Supports(
            const ResourceLoaderRequest& request) const noexcept override
        {
            return request.type == ResourceType::Texture;
        }

        bool Prepare(const ResourceLoadPreparationContext& context,
                     PreparedResourceBundle& outBundle,
                     ResourceLoadError& outError) override
        {
            loadCount.fetch_add(1, std::memory_order_relaxed);
            lastPath = context.resolvedPath;
            loaderThreadId = std::this_thread::get_id();
            if (m_started)
            {
                m_started->set_value();
            }
            m_release.wait();
            if (context.IsCancellationRequested())
            {
                outError = {ResourceLoadErrorCode::Cancelled,
                            "BlockingLoader observed cancellation."};
                return false;
            }

            auto* resource = new RecordingResource(ResourceType::Texture);
            resource->SetId(context.rootResourceId);
            resource->SetPath(context.requestedPath);
            if (!outBundle.SetRoot(ResourceHandle<IResource>(resource)))
            {
                outError = {ResourceLoadErrorCode::LoaderFailure,
                            "BlockingLoader failed to prepare its root resource."};
                return false;
            }
            return true;
        }

        std::atomic<uint32> loadCount{0};
        std::string lastPath;
        std::thread::id loaderThreadId;

    private:
        std::promise<void>* m_started = nullptr;
        std::shared_future<void> m_release;
    };

    class ResourceManagerTestGuard
    {
    public:
        explicit ResourceManagerTestGuard(
            const ResourceManagerConfig& config,
            bool useBuiltinLoaders = false)
            : m_config(config)
        {
            ResourceManagerDependencies dependencies = useBuiltinLoaders
                ? CreateRuntimeResourceManagerDependencies()
                : ResourceManagerDependencies{};
            m_manager.Initialize(config, std::move(dependencies));
        }

        ResourceManagerTestGuard(
            const ResourceManagerConfig& config,
            ResourceManagerDependencies dependencies)
            : m_config(config)
        {
            m_manager.Initialize(config, std::move(dependencies));
        }

        ~ResourceManagerTestGuard()
        {
            m_manager.Shutdown();
        }

        ResourceManager& GetManager() noexcept { return m_manager; }

        bool AddLoader(std::unique_ptr<IResourceLoader> loader)
        {
            m_manager.Shutdown();
            ResourceManagerDependencies dependencies;
            std::string error;
            if (!dependencies.loaderCatalog.Add(std::move(loader), error))
                return false;
            m_manager.Initialize(m_config, std::move(dependencies));
            return m_manager.IsInitialized();
        }

    private:
        ResourceManagerConfig m_config;
        ResourceManager m_manager;
    };

    fs::path MakeTempDirectory(const std::string& name)
    {
        const auto suffix = std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count());
        fs::path directory = fs::temp_directory_path() / ("RVX_ResourceRuntimePolicy_" + name + "_" + suffix);
        fs::create_directories(directory);
        return directory;
    }

    void WriteTextFile(const fs::path& path, const std::string& text)
    {
        fs::create_directories(path.parent_path());
        std::ofstream file(path, std::ios::binary);
        ASSERT_TRUE(file.is_open());
        file << text;
    }

    std::string ReadTextFile(const fs::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return {};
        }

        return std::string(std::istreambuf_iterator<char>(file),
                           std::istreambuf_iterator<char>());
    }

    fs::path FindRepositoryRoot()
    {
        fs::path cursor = fs::current_path();
        for (uint32 i = 0; i < 8; ++i)
        {
            if (fs::exists(cursor / "CMakeLists.txt") &&
                fs::exists(cursor /
                           "Source/Runtime/ResourceRuntime/Include/Resource/ResourceManager.h"))
            {
                return cursor;
            }

            if (!cursor.has_parent_path() || cursor == cursor.parent_path())
                break;

            cursor = cursor.parent_path();
        }

        return {};
    }

    void WriteShaderArtifact(const fs::path& path,
                             const std::vector<uint8>& bytecode,
                             const std::string& glsl,
                             const std::string& msl)
    {
        (void)glsl;
        (void)msl;
        ShaderArtifact artifact;
        artifact.request.logicalAssetId = "Shaders/Fullscreen.ps.hlsl";
        artifact.request.backend = RHIBackendType::DX12;
        artifact.request.stage = RHIShaderStage::Pixel;
        artifact.request.entryPoint = "main";
        artifact.targetProfile = "ps_6_0";
        artifact.runtimeEntryPoint = "main";
        artifact.contentHash = 123456789u;
        artifact.code = bytecode;
        artifact.reflection.valid = true;
        artifact.reflection.resources = {
            {"Frame", 0, 0, RHIBindingType::UniformBuffer, 1},
            {"Texture", 0, 1, RHIBindingType::SampledTexture, 1},
            {"Sampler", 0, 2, RHIBindingType::Sampler, 1},
        };
        std::string error;
        ASSERT_TRUE(WriteShaderArtifactV2(path, artifact, error)) << error;
    }
} // namespace

TEST(ResourceRuntimePolicyValidation, EmptyDependenciesDoNotInstallImplicitLoaders)
{
    ResourceManagerDependencies dependencies;
    std::string error;
    ASSERT_TRUE(dependencies.loaderCatalog.Seal(error)) << error;
    EXPECT_EQ(dependencies.loaderCatalog.Resolve(
                  {ResourceType::Texture, ResourceLoadDomain::Source, "a.png"})
                  .status,
              ResourceLoaderResolveStatus::NotFound);
}

TEST(ResourceRuntimePolicyValidation, BuiltinLoaderCompositionIsExplicit)
{
    ResourceManagerDependencies dependencies =
        CreateRuntimeResourceManagerDependencies();
    std::string error;
    ASSERT_TRUE(dependencies.loaderCatalog.Seal(error)) << error;
    for (const ResourceType type : {
             ResourceType::Texture, ResourceType::Mesh, ResourceType::Shader,
             ResourceType::Model, ResourceType::Environment})
    {
        EXPECT_TRUE(dependencies.loaderCatalog.Resolve(
            {type, ResourceLoadDomain::Cooked, "asset.rva"}).Succeeded());
    }
    const auto materialCooked = dependencies.loaderCatalog.Resolve(
        {ResourceType::Material, ResourceLoadDomain::Cooked, "asset.rvmat"});
    EXPECT_TRUE(materialCooked.Succeeded());
    EXPECT_EQ(materialCooked.matchCount, 1u);
    EXPECT_EQ(dependencies.loaderCatalog.Resolve(
                  {ResourceType::Material, ResourceLoadDomain::Source, "asset.rvmat"})
                  .status,
              ResourceLoaderResolveStatus::NotFound);
    EXPECT_TRUE(dependencies.loaderCatalog.Resolve(
        {ResourceType::Animation,
         ResourceLoadDomain::Cooked,
         "asset.rvxanim"}).Succeeded());

}

TEST(ResourceRuntimePolicyValidation,
     UnschemedParticleEffectProductUsesCookedRuntimeDomain)
{
    ResourceRuntimePolicy policy;
    policy.mode = ResourceRuntimeMode::CookedRuntime;
    policy.allowSourceAssetReads = false;
    policy.requireCookedArtifacts = true;
    policy.cookedRoot = fs::temp_directory_path().string();

    const ResourcePathResolution resolution = ResolveRuntimeResourcePath(
        policy, "", "Vfx/Fire.rvxvfx");
    EXPECT_TRUE(resolution.allowed) << resolution.diagnosticMessage;
    EXPECT_EQ(resolution.domain, ResourceLoadDomain::CookedArtifact);
    EXPECT_TRUE(resolution.cookedArtifactRead);
    EXPECT_FALSE(resolution.sourceAssetRead);
}

TEST(ResourceRuntimePolicyValidation, RejectsSourceAssetsWhenCookedArtifactsAreRequired)
{
    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = ResourceRuntimeMode::CookedRuntime;
    config.runtimePolicy.allowSourceAssetReads = false;
    config.runtimePolicy.requireCookedArtifacts = true;

    ResourceManagerTestGuard guard(config);
    auto& manager = guard.GetManager();

    auto loader = std::make_unique<RecordingLoader>(ResourceType::Texture);
    RecordingLoader* loaderPtr = loader.get();
    ASSERT_TRUE(guard.AddLoader(std::move(loader)));

    EXPECT_EQ(manager.LoadResource("source://textures/albedo.png"), nullptr);
    EXPECT_EQ(loaderPtr->loadCount, 0u);

    const ResourceLoadDiagnostic diagnostic = manager.GetLastLoadDiagnostic();
    EXPECT_TRUE(diagnostic.attempted);
    EXPECT_FALSE(diagnostic.success);
    EXPECT_EQ(diagnostic.domain, ResourceLoadDomain::SourceAsset);
    EXPECT_EQ(diagnostic.failure, ResourceLoadFailureCode::CookedArtifactRequired);
    EXPECT_TRUE(diagnostic.sourceAssetRead);
    EXPECT_FALSE(diagnostic.cookedArtifactRead);
    EXPECT_FALSE(diagnostic.runtimePackageRead);
    EXPECT_NE(diagnostic.message.find("Cooked artifact access is required"), std::string::npos);

    const std::string diagnosticJson = manager.ExportLastLoadDiagnosticJson();
    EXPECT_EQ(diagnosticJson, ExportResourceLoadDiagnosticJson(diagnostic));
    EXPECT_NE(diagnosticJson.find("\"schemaVersion\": 1"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"schemaId\": \"RVX.Resource.LoadDiagnostic\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"id\": \"resourceLoadDiagnosticJson\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"kind\": \"ResourceLoadDiagnosticJson\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"contentType\": \"application/json\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"contentHash\": \"\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"relativePath\": \"\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"attempted\": true"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"success\": false"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"domain\": \"SourceAsset\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"failure\": \"CookedArtifactRequired\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"requestedPath\": \"source://textures/albedo.png\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"message\": \"Cooked artifact access is required by the active resource policy.\""),
              std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"sourceAssetRead\": true"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"cookedArtifactRead\": false"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"runtimePackageRead\": false"), std::string::npos);
    EXPECT_FALSE(manager.SaveLastLoadDiagnosticJson(nullptr));
    EXPECT_FALSE(manager.SaveLastLoadDiagnosticJson(""));

    const fs::path diagnosticPath =
        fs::temp_directory_path() /
        ("RVX_ResourceLoadDiagnostic_Denied_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".json");
    const std::string diagnosticPathString = diagnosticPath.string();
    ASSERT_TRUE(manager.SaveLastLoadDiagnosticJson(diagnosticPathString.c_str()));
    EXPECT_EQ(ReadTextFile(diagnosticPath), diagnosticJson);
    std::error_code removeError;
    fs::remove(diagnosticPath, removeError);
}

TEST(ResourceRuntimePolicyValidation, MapsCookedArtifactsThroughCookedRoot)
{
    const fs::path root = MakeTempDirectory("CookedRoot");
    const fs::path cookedPath = root / "textures" / "albedo.rva";
    WriteTextFile(cookedPath, "RVX_TEXTURE_PREBAKE_V1\n");

    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = ResourceRuntimeMode::CookedRuntime;
    config.runtimePolicy.allowSourceAssetReads = false;
    config.runtimePolicy.requireCookedArtifacts = true;
    config.runtimePolicy.cookedRoot = root.string();

    ResourceManagerTestGuard guard(config);
    auto& manager = guard.GetManager();

    auto loader = std::make_unique<RecordingLoader>(ResourceType::Texture);
    RecordingLoader* loaderPtr = loader.get();
    ASSERT_TRUE(guard.AddLoader(std::move(loader)));

    IResource* resource = manager.LoadResource("cooked://textures/albedo.rva");
    ASSERT_NE(resource, nullptr);
    EXPECT_EQ(loaderPtr->loadCount, 1u);
    ExpectEquivalentExistingPath(loaderPtr->lastPath, cookedPath);

    const ResourceLoadDiagnostic diagnostic = manager.GetLastLoadDiagnostic();
    EXPECT_TRUE(diagnostic.success);
    EXPECT_EQ(diagnostic.domain, ResourceLoadDomain::CookedArtifact);
    EXPECT_EQ(diagnostic.failure, ResourceLoadFailureCode::None);
    EXPECT_FALSE(diagnostic.sourceAssetRead);
    EXPECT_TRUE(diagnostic.cookedArtifactRead);
    EXPECT_FALSE(diagnostic.runtimePackageRead);
    ExpectEquivalentExistingPath(diagnostic.resolvedPath, cookedPath);

    const std::string diagnosticJson = manager.ExportLastLoadDiagnosticJson();
    EXPECT_EQ(diagnosticJson, ExportResourceLoadDiagnosticJson(diagnostic));
    EXPECT_NE(diagnosticJson.find("\"schemaId\": \"RVX.Resource.LoadDiagnostic\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"kind\": \"ResourceLoadDiagnosticJson\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"success\": true"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"domain\": \"CookedArtifact\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"failure\": \"None\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"requestedPath\": \"cooked://textures/albedo.rva\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"resolvedPath\": "), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"message\": \"Resource loaded successfully.\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"sourceAssetRead\": false"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"cookedArtifactRead\": true"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"runtimePackageRead\": false"), std::string::npos);

    const fs::path diagnosticPath = root / "diagnostics" / "load-success.json";
    fs::create_directories(diagnosticPath.parent_path());
    const std::string diagnosticPathString = diagnosticPath.string();
    ASSERT_TRUE(SaveResourceLoadDiagnosticJson(diagnosticPathString.c_str(), diagnostic));
    EXPECT_EQ(ReadTextFile(diagnosticPath), diagnosticJson);

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, RejectsRuntimeSourceAndCookedPathsWithoutMountedRootOrBasePath)
{
    ResourceRuntimePolicy cookedPolicy;
    cookedPolicy.mode = ResourceRuntimeMode::CookedRuntime;
    cookedPolicy.allowSourceAssetReads = false;
    cookedPolicy.requireCookedArtifacts = true;

    const ResourcePathResolution cookedResolution =
        ResolveRuntimeResourcePath(cookedPolicy, "", "cooked://textures/albedo.rva");
    EXPECT_FALSE(cookedResolution.allowed);
    EXPECT_EQ(cookedResolution.domain, ResourceLoadDomain::CookedArtifact);
    EXPECT_EQ(cookedResolution.failure, ResourceLoadFailureCode::ResourceRootMissing);
    EXPECT_FALSE(cookedResolution.sourceAssetRead);
    EXPECT_TRUE(cookedResolution.cookedArtifactRead);
    EXPECT_NE(cookedResolution.diagnosticMessage.find("root is not mounted"), std::string::npos);

    ResourceRuntimePolicy sourcePolicy;
    sourcePolicy.mode = ResourceRuntimeMode::CookedRuntime;
    sourcePolicy.allowSourceAssetReads = true;
    sourcePolicy.requireCookedArtifacts = false;

    const ResourcePathResolution sourceResolution =
        ResolveRuntimeResourcePath(sourcePolicy, "", "source://textures/albedo.png");
    EXPECT_FALSE(sourceResolution.allowed);
    EXPECT_EQ(sourceResolution.domain, ResourceLoadDomain::SourceAsset);
    EXPECT_EQ(sourceResolution.failure, ResourceLoadFailureCode::ResourceRootMissing);
    EXPECT_TRUE(sourceResolution.sourceAssetRead);
    EXPECT_FALSE(sourceResolution.cookedArtifactRead);
    EXPECT_NE(sourceResolution.diagnosticMessage.find("root is not mounted"), std::string::npos);
}

TEST(ResourceRuntimePolicyValidation, ReportsMissingRuntimePackageRoot)
{
    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = ResourceRuntimeMode::PackagedRuntime;
    config.runtimePolicy.allowSourceAssetReads = false;
    config.runtimePolicy.requireRuntimePackage = true;

    ResourceManagerTestGuard guard(config);
    auto& manager = guard.GetManager();

    auto loader = std::make_unique<RecordingLoader>(ResourceType::Shader);
    RecordingLoader* loaderPtr = loader.get();
    ASSERT_TRUE(guard.AddLoader(std::move(loader)));

    EXPECT_EQ(manager.LoadResource("package://Base/shaders/basic.rva"), nullptr);
    EXPECT_EQ(loaderPtr->loadCount, 0u);

    const ResourceLoadDiagnostic diagnostic = manager.GetLastLoadDiagnostic();
    EXPECT_TRUE(diagnostic.attempted);
    EXPECT_FALSE(diagnostic.success);
    EXPECT_EQ(diagnostic.domain, ResourceLoadDomain::RuntimePackage);
    EXPECT_EQ(diagnostic.failure, ResourceLoadFailureCode::PackageRootMissing);
    EXPECT_FALSE(diagnostic.sourceAssetRead);
    EXPECT_FALSE(diagnostic.cookedArtifactRead);
    EXPECT_TRUE(diagnostic.runtimePackageRead);
}

TEST(ResourceRuntimePolicyValidation, MapsRuntimePackageEntriesThroughMountedPackageRoot)
{
    const fs::path root = MakeTempDirectory("PackageRoot");
    const fs::path packageEntryPath = root / "Base" / "shaders" / "basic.rva";
    WriteTextFile(packageEntryPath, "RVX_TEST_COOKED_ARTIFACT\n");

    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = ResourceRuntimeMode::PackagedRuntime;
    config.runtimePolicy.allowSourceAssetReads = false;
    config.runtimePolicy.requireRuntimePackage = true;
    config.runtimePolicy.packageRoot = root.string();

    ResourceManagerTestGuard guard(config);
    auto& manager = guard.GetManager();

    auto loader = std::make_unique<RecordingLoader>(ResourceType::Custom);
    RecordingLoader* loaderPtr = loader.get();
    ASSERT_TRUE(guard.AddLoader(std::move(loader)));

    IResource* resource = manager.LoadResource(
        "package://Base/shaders/basic.rva", ResourceType::Custom);
    ASSERT_NE(resource, nullptr);
    EXPECT_EQ(loaderPtr->loadCount, 1u);
    ExpectEquivalentExistingPath(loaderPtr->lastPath, packageEntryPath);

    const ResourceLoadDiagnostic diagnostic = manager.GetLastLoadDiagnostic();
    EXPECT_TRUE(diagnostic.success);
    EXPECT_EQ(diagnostic.domain, ResourceLoadDomain::RuntimePackage);
    EXPECT_EQ(diagnostic.failure, ResourceLoadFailureCode::None);
    EXPECT_FALSE(diagnostic.sourceAssetRead);
    EXPECT_FALSE(diagnostic.cookedArtifactRead);
    EXPECT_TRUE(diagnostic.runtimePackageRead);
    ExpectEquivalentExistingPath(diagnostic.resolvedPath, packageEntryPath);

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, MapsRuntimePackageEntriesThroughMountTablePriority)
{
    const fs::path lowRoot = MakeTempDirectory("PackageMountLow");
    const fs::path highRoot = MakeTempDirectory("PackageMountHigh");
    const fs::path lowArtifactPath = lowRoot / "compiled" / "basic.rva";
    const fs::path highArtifactPath = highRoot / "compiled" / "basic.rva";
    WriteTextFile(lowArtifactPath, "RVX_TEST_COOKED_ARTIFACT\nlow\n");
    WriteTextFile(highArtifactPath, "RVX_TEST_COOKED_ARTIFACT\nhigh\n");
    const std::string highHash = Diagnostics::ComputeFileContentHash(highArtifactPath);

    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = ResourceRuntimeMode::PackagedRuntime;
    config.runtimePolicy.allowSourceAssetReads = false;
    config.runtimePolicy.requireRuntimePackage = true;
    config.runtimePolicy.packageMounts = {
        ResourcePackageMount{
            "Base",
            0,
            lowRoot.string(),
            {ResourcePackageArtifact{"shaders/basic.rva", "compiled/basic.rva", ""}}},
        ResourcePackageMount{
            "Base",
            10,
            highRoot.string(),
            {ResourcePackageArtifact{"shaders/basic.rva", "compiled/basic.rva", highHash}}},
    };

    ResourceManagerTestGuard guard(config);
    auto& manager = guard.GetManager();

    auto loader = std::make_unique<RecordingLoader>(ResourceType::Custom);
    RecordingLoader* loaderPtr = loader.get();
    ASSERT_TRUE(guard.AddLoader(std::move(loader)));

    IResource* resource = manager.LoadResource(
        "package://Base/shaders/basic.rva", ResourceType::Custom);
    ASSERT_NE(resource, nullptr);
    EXPECT_EQ(loaderPtr->loadCount, 1u);
    ExpectEquivalentExistingPath(loaderPtr->lastPath, highArtifactPath);

    const ResourceLoadDiagnostic diagnostic = manager.GetLastLoadDiagnostic();
    EXPECT_TRUE(diagnostic.success);
    EXPECT_EQ(diagnostic.domain, ResourceLoadDomain::RuntimePackage);
    EXPECT_EQ(diagnostic.failure, ResourceLoadFailureCode::None);
    EXPECT_EQ(diagnostic.packageName, "Base");
    EXPECT_EQ(diagnostic.packageMountPriority, 10);
    EXPECT_EQ(diagnostic.packageLogicalPath, "shaders/basic.rva");
    EXPECT_EQ(diagnostic.packageArtifactPath, "compiled/basic.rva");
    EXPECT_EQ(diagnostic.packageExpectedContentHash, highHash);
    EXPECT_EQ(diagnostic.packageActualContentHash, highHash);
    EXPECT_TRUE(diagnostic.packageHashChecked);
    EXPECT_TRUE(diagnostic.packageHashMatched);

    const std::string diagnosticJson = manager.ExportLastLoadDiagnosticJson();
    EXPECT_NE(diagnosticJson.find("\"packageName\": \"Base\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"packageMountPriority\": 10"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"packageHashMatched\": true"), std::string::npos);

    std::error_code removeError;
    fs::remove_all(lowRoot, removeError);
    fs::remove_all(highRoot, removeError);
}

TEST(ResourceRuntimePolicyValidation, RejectsMissingRuntimePackageMount)
{
    const fs::path root = MakeTempDirectory("PackageMountMissing");

    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = ResourceRuntimeMode::PackagedRuntime;
    config.runtimePolicy.allowSourceAssetReads = false;
    config.runtimePolicy.requireRuntimePackage = true;
    config.runtimePolicy.packageMounts = {
        ResourcePackageMount{"Other", 0, root.string(), {}},
    };

    ResourceManagerTestGuard guard(config);
    auto& manager = guard.GetManager();

    auto loader = std::make_unique<RecordingLoader>(ResourceType::Shader);
    RecordingLoader* loaderPtr = loader.get();
    ASSERT_TRUE(guard.AddLoader(std::move(loader)));

    EXPECT_EQ(manager.LoadResource("package://Base/shaders/basic.rva"), nullptr);
    EXPECT_EQ(loaderPtr->loadCount, 0u);

    const ResourceLoadDiagnostic diagnostic = manager.GetLastLoadDiagnostic();
    EXPECT_TRUE(diagnostic.attempted);
    EXPECT_FALSE(diagnostic.success);
    EXPECT_EQ(diagnostic.domain, ResourceLoadDomain::RuntimePackage);
    EXPECT_EQ(diagnostic.failure, ResourceLoadFailureCode::PackageMountMissing);
    EXPECT_EQ(diagnostic.packageName, "Base");
    EXPECT_EQ(diagnostic.packageLogicalPath, "shaders/basic.rva");

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, RejectsMissingRuntimePackageArtifact)
{
    const fs::path root = MakeTempDirectory("PackageArtifactMissing");

    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = ResourceRuntimeMode::PackagedRuntime;
    config.runtimePolicy.allowSourceAssetReads = false;
    config.runtimePolicy.requireRuntimePackage = true;
    config.runtimePolicy.packageMounts = {
        ResourcePackageMount{
            "Base",
            0,
            root.string(),
            {ResourcePackageArtifact{"shaders/other.rva", "compiled/other.rva", ""}}},
    };

    ResourceManagerTestGuard guard(config);
    auto& manager = guard.GetManager();

    auto loader = std::make_unique<RecordingLoader>(ResourceType::Shader);
    RecordingLoader* loaderPtr = loader.get();
    ASSERT_TRUE(guard.AddLoader(std::move(loader)));

    EXPECT_EQ(manager.LoadResource("package://Base/shaders/basic.rva"), nullptr);
    EXPECT_EQ(loaderPtr->loadCount, 0u);

    const ResourceLoadDiagnostic diagnostic = manager.GetLastLoadDiagnostic();
    EXPECT_TRUE(diagnostic.attempted);
    EXPECT_FALSE(diagnostic.success);
    EXPECT_EQ(diagnostic.domain, ResourceLoadDomain::RuntimePackage);
    EXPECT_EQ(diagnostic.failure, ResourceLoadFailureCode::PackageArtifactMissing);
    EXPECT_EQ(diagnostic.packageName, "Base");
    EXPECT_EQ(diagnostic.packageLogicalPath, "shaders/basic.rva");

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, RejectsRuntimePackageArtifactHashMismatch)
{
    const fs::path root = MakeTempDirectory("PackageArtifactHashMismatch");
    const fs::path artifactPath = root / "compiled" / "basic.rva";
    WriteTextFile(artifactPath, "RVX_TEST_COOKED_ARTIFACT\nhash mismatch\n");

    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = ResourceRuntimeMode::PackagedRuntime;
    config.runtimePolicy.allowSourceAssetReads = false;
    config.runtimePolicy.requireRuntimePackage = true;
    config.runtimePolicy.packageMounts = {
        ResourcePackageMount{
            "Base",
            0,
            root.string(),
            {ResourcePackageArtifact{"shaders/basic.rva", "compiled/basic.rva", "0000000000000000"}}},
    };

    ResourceManagerTestGuard guard(config);
    auto& manager = guard.GetManager();

    auto loader = std::make_unique<RecordingLoader>(ResourceType::Shader);
    RecordingLoader* loaderPtr = loader.get();
    ASSERT_TRUE(guard.AddLoader(std::move(loader)));

    EXPECT_EQ(manager.LoadResource("package://Base/shaders/basic.rva"), nullptr);
    EXPECT_EQ(loaderPtr->loadCount, 0u);

    const ResourceLoadDiagnostic diagnostic = manager.GetLastLoadDiagnostic();
    EXPECT_TRUE(diagnostic.attempted);
    EXPECT_FALSE(diagnostic.success);
    EXPECT_EQ(diagnostic.domain, ResourceLoadDomain::RuntimePackage);
    EXPECT_EQ(diagnostic.failure, ResourceLoadFailureCode::PackageArtifactHashMismatch);
    EXPECT_EQ(diagnostic.packageName, "Base");
    EXPECT_EQ(diagnostic.packageLogicalPath, "shaders/basic.rva");
    EXPECT_EQ(diagnostic.packageExpectedContentHash, "0000000000000000");
    EXPECT_FALSE(diagnostic.packageActualContentHash.empty());
    EXPECT_TRUE(diagnostic.packageHashChecked);
    EXPECT_FALSE(diagnostic.packageHashMatched);

    const std::string diagnosticJson = manager.ExportLastLoadDiagnosticJson();
    EXPECT_NE(diagnosticJson.find("\"failure\": \"PackageArtifactHashMismatch\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"packageHashChecked\": true"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"packageHashMatched\": false"), std::string::npos);

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, RejectsRuntimePackagePathsEscapingMountedRoot)
{
    const fs::path root = MakeTempDirectory("PackageRootEscape");

    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = ResourceRuntimeMode::PackagedRuntime;
    config.runtimePolicy.allowSourceAssetReads = false;
    config.runtimePolicy.requireRuntimePackage = true;
    config.runtimePolicy.packageRoot = root.string();

    ResourceManagerTestGuard guard(config);
    auto& manager = guard.GetManager();

    auto loader = std::make_unique<RecordingLoader>(ResourceType::Shader);
    RecordingLoader* loaderPtr = loader.get();
    ASSERT_TRUE(guard.AddLoader(std::move(loader)));

    EXPECT_EQ(manager.LoadResource("package://Base/../../outside.rva"), nullptr);
    EXPECT_EQ(loaderPtr->loadCount, 0u);

    const ResourceLoadDiagnostic diagnostic = manager.GetLastLoadDiagnostic();
    EXPECT_TRUE(diagnostic.attempted);
    EXPECT_FALSE(diagnostic.success);
    EXPECT_EQ(diagnostic.domain, ResourceLoadDomain::RuntimePackage);
    EXPECT_EQ(diagnostic.failure, ResourceLoadFailureCode::PathEscapesRoot);
    EXPECT_FALSE(diagnostic.sourceAssetRead);
    EXPECT_FALSE(diagnostic.cookedArtifactRead);
    EXPECT_TRUE(diagnostic.runtimePackageRead);
    EXPECT_NE(diagnostic.message.find("escapes"), std::string::npos);

    const std::string diagnosticJson = manager.ExportLastLoadDiagnosticJson();
    EXPECT_NE(diagnosticJson.find("\"failure\": \"PathEscapesRoot\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"runtimePackageRead\": true"), std::string::npos);

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, RejectsCookedAndSourcePathsEscapingMountedRoots)
{
    const fs::path sourceRoot = MakeTempDirectory("SourceRootEscape");
    const fs::path cookedRoot = MakeTempDirectory("CookedRootEscape");

    ResourceRuntimePolicy sourcePolicy;
    sourcePolicy.mode = ResourceRuntimeMode::Editor;
    sourcePolicy.allowSourceAssetReads = true;
    sourcePolicy.sourceRoot = sourceRoot.string();

    const ResourcePathResolution sourceResolution =
        ResolveRuntimeResourcePath(sourcePolicy, "", "source://../outside.png");
    EXPECT_FALSE(sourceResolution.allowed);
    EXPECT_EQ(sourceResolution.domain, ResourceLoadDomain::SourceAsset);
    EXPECT_EQ(sourceResolution.failure, ResourceLoadFailureCode::PathEscapesRoot);
    EXPECT_TRUE(sourceResolution.sourceAssetRead);
    EXPECT_NE(sourceResolution.diagnosticMessage.find("escapes"), std::string::npos);

    ResourceRuntimePolicy cookedPolicy;
    cookedPolicy.mode = ResourceRuntimeMode::CookedRuntime;
    cookedPolicy.allowSourceAssetReads = false;
    cookedPolicy.requireCookedArtifacts = true;
    cookedPolicy.cookedRoot = cookedRoot.string();

    const ResourcePathResolution cookedResolution =
        ResolveRuntimeResourcePath(cookedPolicy, "", "cooked://../outside.rva");
    EXPECT_FALSE(cookedResolution.allowed);
    EXPECT_EQ(cookedResolution.domain, ResourceLoadDomain::CookedArtifact);
    EXPECT_EQ(cookedResolution.failure, ResourceLoadFailureCode::PathEscapesRoot);
    EXPECT_TRUE(cookedResolution.cookedArtifactRead);
    EXPECT_NE(cookedResolution.diagnosticMessage.find("escapes"), std::string::npos);

    std::error_code removeError;
    fs::remove_all(sourceRoot, removeError);
    fs::remove_all(cookedRoot, removeError);
}

TEST(ResourceRuntimePolicyValidation, RejectsMountedRootSymlinkEscapesWhenSupported)
{
    const fs::path sourceRoot = MakeTempDirectory("SourceRootSymlinkEscape");
    const fs::path outsideRoot = MakeTempDirectory("OutsideSourceRootSymlinkTarget");
    const fs::path outsideAssetDirectory = outsideRoot / "assets";
    fs::create_directories(outsideAssetDirectory);

    const fs::path escapedAssetPath = outsideAssetDirectory / "secret.png";
    {
        std::ofstream file(escapedAssetPath, std::ios::binary);
        file << "not actually an image";
    }

    const fs::path symlinkPath = sourceRoot / "external";
    std::error_code linkError;
    ASSERT_TRUE(RVX::TestSupport::CreateDirectoryLink(
        outsideRoot, symlinkPath, linkError)) << linkError.message();
    const RVX::TestSupport::ScopedDirectoryLink linkCleanup(symlinkPath);

    ResourceRuntimePolicy policy;
    policy.mode = ResourceRuntimeMode::Editor;
    policy.allowSourceAssetReads = true;
    policy.sourceRoot = sourceRoot.string();

    const ResourcePathResolution resolution =
        ResolveRuntimeResourcePath(policy, "", "source://external/assets/secret.png");
    EXPECT_FALSE(resolution.allowed);
    EXPECT_EQ(resolution.domain, ResourceLoadDomain::SourceAsset);
    EXPECT_EQ(resolution.failure, ResourceLoadFailureCode::PathEscapesRoot);
    EXPECT_TRUE(resolution.sourceAssetRead);
    EXPECT_NE(resolution.diagnosticMessage.find("outside"), std::string::npos);

    std::error_code removeError;
    fs::remove(symlinkPath, removeError);
    fs::remove_all(sourceRoot, removeError);
    fs::remove_all(outsideRoot, removeError);
}

TEST(ResourceRuntimePolicyValidation, CookedShaderArtifactExposesStableRuntimeContract)
{
    const fs::path root = MakeTempDirectory("ShaderContract");
    const fs::path shaderPath = root / "shaders" / "fullscreen.rva";
    const std::vector<uint8> bytecode = {0x44, 0x58, 0x42, 0x43, 0x00, 0x01, 0x02, 0x03};
    const std::string glsl = "#version 450\nvoid main() {}\n";
    const std::string msl = "fragment float4 main0() { return float4(1.0); }\n";
    WriteShaderArtifact(shaderPath, bytecode, glsl, msl);

    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = ResourceRuntimeMode::CookedRuntime;
    config.runtimePolicy.allowSourceAssetReads = false;
    config.runtimePolicy.requireCookedArtifacts = true;
    config.runtimePolicy.cookedRoot = root.string();

    ResourceManagerTestGuard guard(config, true);
    auto& manager = guard.GetManager();

    IResource* resource = manager.LoadResource("cooked://shaders/fullscreen.rva");
    ASSERT_NE(resource, nullptr);
    ASSERT_EQ(resource->GetType(), ResourceType::Shader);

    auto* shader = dynamic_cast<ShaderResource*>(resource);
    ASSERT_NE(shader, nullptr);
    EXPECT_EQ(shader->GetMetadata().schemaVersion, RVX_SHADER_RESOURCE_METADATA_SCHEMA_VERSION);
    EXPECT_EQ(shader->GetBackend(), ShaderBackendType::DX12);
    EXPECT_EQ(shader->GetStage(), ShaderStage::Pixel);
    EXPECT_EQ(shader->GetEntryPoint(), "main");
    EXPECT_EQ(shader->GetTargetProfile(), "ps_6_0");
    EXPECT_EQ(shader->GetSourceHash(), 123456789u);
    EXPECT_EQ(shader->GetReflectionResourceCount(), 3u);

    const ShaderRuntimeContract& contract = shader->GetRuntimeContract();
    EXPECT_EQ(contract.schemaVersion, RVX_SHADER_RUNTIME_CONTRACT_SCHEMA_VERSION);
    EXPECT_TRUE(contract.valid);
    EXPECT_EQ(contract.status, ShaderRuntimeContractStatus::Valid);
    EXPECT_EQ(contract.sourceHash, 123456789u);
    EXPECT_EQ(contract.reflectionResourceCount, 3u);
    EXPECT_EQ(contract.bytecodeSize, bytecode.size());
    EXPECT_EQ(contract.glslSourceSize, 0u);
    EXPECT_EQ(contract.mslSourceSize, 0u);
    EXPECT_NE(contract.payloadHash, 0u);
    EXPECT_NE(contract.contractHash, 0u);
    EXPECT_EQ(shader->GetRuntimeContractHash(), contract.contractHash);
    EXPECT_TRUE(shader->HasValidRuntimeContract());
    EXPECT_NE(contract.cacheKey.find("backend=DX12"), std::string::npos);
    EXPECT_NE(contract.cacheKey.find("stage=Pixel"), std::string::npos);
    EXPECT_NE(contract.cacheKey.find("entry=main"), std::string::npos);
    EXPECT_NE(contract.cacheKey.find("targetProfile=ps_6_0"), std::string::npos);
    EXPECT_NE(contract.cacheKey.find("reflectionResources=3"), std::string::npos);
    EXPECT_NE(contract.cacheKey.find("bytecodeSize=8"), std::string::npos);

    const std::string contractJson = shader->ExportRuntimeContractJson();
    EXPECT_NE(contractJson.find("\"schemaVersion\": 2"), std::string::npos);
    EXPECT_NE(contractJson.find("\"schemaId\": \"RVX.Resource.ShaderRuntimeContract\""),
              std::string::npos);
    EXPECT_NE(contractJson.find("\"id\": \"shaderRuntimeContractJson\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"kind\": \"ShaderRuntimeContractJson\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"contentType\": \"application/json\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"contentHash\": \"\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"relativePath\": \"\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"resource\": {"), std::string::npos);
    EXPECT_NE(contractJson.find("\"type\": \"Shader\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"metadata\": {"), std::string::npos);
    EXPECT_NE(contractJson.find("\"sourcePath\": \"Shaders/Fullscreen.ps.hlsl\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"backend\": \"DX12\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"stage\": \"Pixel\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"entryPoint\": \"main\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"targetProfile\": \"ps_6_0\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"sourceHash\": 123456789"), std::string::npos);
    EXPECT_NE(contractJson.find("\"reflectionResourceCount\": 3"), std::string::npos);
    EXPECT_NE(contractJson.find("\"contract\": {"), std::string::npos);
    EXPECT_NE(contractJson.find("\"valid\": true"), std::string::npos);
    EXPECT_NE(contractJson.find("\"status\": \"Valid\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"diagnosticMessage\": \"Shader runtime contract is valid.\""),
              std::string::npos);
    EXPECT_NE(contractJson.find("\"cacheKey\": "), std::string::npos);
    EXPECT_NE(contractJson.find("\"contractHash\": " + std::to_string(contract.contractHash)),
              std::string::npos);
    EXPECT_NE(contractJson.find("\"payloadHash\": " + std::to_string(contract.payloadHash)),
              std::string::npos);
    EXPECT_NE(contractJson.find("\"bytecodeSize\": 8"), std::string::npos);
    EXPECT_NE(contractJson.find("\"glslSourceSize\": 0"),
              std::string::npos);
    EXPECT_NE(contractJson.find("\"mslSourceSize\": 0"),
              std::string::npos);
    EXPECT_FALSE(shader->SaveRuntimeContractJson(nullptr));
    EXPECT_FALSE(shader->SaveRuntimeContractJson(""));

    const fs::path contractJsonPath = root / "shaders" / "fullscreen.shader-contract.json";
    const std::string contractJsonPathString = contractJsonPath.string();
    ASSERT_TRUE(shader->SaveRuntimeContractJson(contractJsonPathString.c_str()));
    EXPECT_EQ(ReadTextFile(contractJsonPath), contractJson);

    const ResourceLoadDiagnostic diagnostic = manager.GetLastLoadDiagnostic();
    EXPECT_TRUE(diagnostic.success);
    EXPECT_EQ(diagnostic.domain, ResourceLoadDomain::CookedArtifact);
    EXPECT_EQ(diagnostic.failure, ResourceLoadFailureCode::None);
    EXPECT_TRUE(diagnostic.cookedArtifactRead);
    EXPECT_FALSE(diagnostic.sourceAssetRead);

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, ShaderRuntimeContractJsonReportsInvalidContracts)
{
    ShaderResource shader;
    shader.SetId(701);
    shader.SetName("InvalidShader");
    shader.SetPath("cooked://shaders/invalid.rva");

    ShaderMetadata metadata;
    metadata.backend = ShaderBackendType::DX12;
    metadata.stage = ShaderStage::Pixel;
    metadata.entryPoint = "main";
    metadata.targetProfile = "ps_6_0";
    metadata.sourceHash = 42;
    metadata.reflectionResourceCount = 1;
    shader.SetData({0x44, 0x58, 0x42, 0x43}, {}, {}, metadata);

    const ShaderRuntimeContract& contract = shader.GetRuntimeContract();
    EXPECT_FALSE(contract.valid);
    EXPECT_EQ(contract.status, ShaderRuntimeContractStatus::MissingSourcePath);
    EXPECT_NE(contract.payloadHash, 0u);
    EXPECT_EQ(contract.contractHash, 0u);
    EXPECT_TRUE(contract.cacheKey.empty());

    const std::string contractJson = shader.ExportRuntimeContractJson();
    EXPECT_NE(contractJson.find("\"schemaId\": \"RVX.Resource.ShaderRuntimeContract\""),
              std::string::npos);
    EXPECT_NE(contractJson.find("\"id\": \"shaderRuntimeContractJson\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"kind\": \"ShaderRuntimeContractJson\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"name\": \"InvalidShader\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"path\": \"cooked://shaders/invalid.rva\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"sourcePath\": \"\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"backend\": \"DX12\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"stage\": \"Pixel\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"valid\": false"), std::string::npos);
    EXPECT_NE(contractJson.find("\"status\": \"MissingSourcePath\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"diagnosticMessage\": \"Shader runtime contract is missing source path metadata.\""),
              std::string::npos);
    EXPECT_NE(contractJson.find("\"cacheKey\": \"\""), std::string::npos);
    EXPECT_NE(contractJson.find("\"contractHash\": 0"), std::string::npos);
    EXPECT_NE(contractJson.find("\"payloadHash\": " + std::to_string(contract.payloadHash)),
              std::string::npos);
    EXPECT_NE(contractJson.find("\"bytecodeSize\": 4"), std::string::npos);
}

TEST(ResourceRuntimePolicyValidation, AppModeBuildsEditorPreviewAndRuntimeResourcePolicies)
{
    const ResourceManagerConfig editorConfig =
        MakeResourceManagerConfigForAppMode(AppMode::Editor);
    const ResourceRuntimePolicy editorPolicy =
        editorConfig.runtimePolicy;
    EXPECT_EQ(editorPolicy.mode, ResourceRuntimeMode::Editor);
    EXPECT_TRUE(editorPolicy.allowSourceAssetReads);
    EXPECT_FALSE(editorPolicy.requireCookedArtifacts);
    EXPECT_FALSE(editorPolicy.requireRuntimePackage);
    EXPECT_TRUE(editorConfig.enableHotReload);

    const ResourceManagerConfig previewConfig =
        MakeResourceManagerConfigForAppMode(AppMode::Preview);
    const ResourceRuntimePolicy previewPolicy =
        previewConfig.runtimePolicy;
    EXPECT_EQ(previewPolicy.mode, ResourceRuntimeMode::Editor);
    EXPECT_TRUE(previewPolicy.allowSourceAssetReads);
    EXPECT_FALSE(previewPolicy.requireCookedArtifacts);
    EXPECT_FALSE(previewPolicy.requireRuntimePackage);
    EXPECT_TRUE(previewConfig.enableHotReload);

    const ResourceManagerConfig runtimeConfig =
        MakeResourceManagerConfigForAppMode(AppMode::Runtime);
    const ResourceRuntimePolicy runtimePolicy =
        runtimeConfig.runtimePolicy;
    EXPECT_EQ(runtimePolicy.mode, ResourceRuntimeMode::CookedRuntime);
    EXPECT_FALSE(runtimePolicy.allowSourceAssetReads);
    EXPECT_TRUE(runtimePolicy.requireCookedArtifacts);
    EXPECT_FALSE(runtimePolicy.requireRuntimePackage);
    EXPECT_FALSE(runtimeConfig.enableHotReload);

    const ResourceManagerConfig pieConfig =
        MakeResourceManagerConfigForAppMode(AppMode::PlayInEditor);
    const ResourceRuntimePolicy piePolicy =
        pieConfig.runtimePolicy;
    EXPECT_EQ(piePolicy.mode, ResourceRuntimeMode::CookedRuntime);
    EXPECT_FALSE(piePolicy.allowSourceAssetReads);
    EXPECT_TRUE(piePolicy.requireCookedArtifacts);
    EXPECT_FALSE(piePolicy.requireRuntimePackage);
    EXPECT_FALSE(pieConfig.enableHotReload);

    const ResourceManagerConfig cookConfig =
        MakeResourceManagerConfigForAppMode(AppMode::Cook);
    const ResourceRuntimePolicy cookPolicy =
        cookConfig.runtimePolicy;
    EXPECT_EQ(cookPolicy.mode, ResourceRuntimeMode::Editor);
    EXPECT_TRUE(cookPolicy.allowSourceAssetReads);
    EXPECT_FALSE(cookPolicy.requireCookedArtifacts);
    EXPECT_FALSE(cookPolicy.requireRuntimePackage);
    EXPECT_FALSE(cookConfig.enableHotReload);

    const ResourceManagerConfig testConfig =
        MakeResourceManagerConfigForAppMode(AppMode::Test);
    const ResourceRuntimePolicy testPolicy =
        testConfig.runtimePolicy;
    EXPECT_EQ(testPolicy.mode, ResourceRuntimeMode::Editor);
    EXPECT_TRUE(testPolicy.allowSourceAssetReads);
    EXPECT_FALSE(testPolicy.requireCookedArtifacts);
    EXPECT_FALSE(testPolicy.requireRuntimePackage);
    EXPECT_FALSE(testConfig.enableHotReload);

    const ResourcePathResolution runtimeSource =
        ResolveRuntimeResourcePath(runtimePolicy, "", "source://textures/albedo.png");
    EXPECT_FALSE(runtimeSource.allowed);
    EXPECT_EQ(runtimeSource.failure, ResourceLoadFailureCode::CookedArtifactRequired);

    const ResourcePathResolution editorSource =
        ResolveRuntimeResourcePath(editorPolicy, "", "source://textures/albedo.png");
    EXPECT_TRUE(editorSource.allowed);
    EXPECT_EQ(editorSource.domain, ResourceLoadDomain::SourceAsset);

    const ResourcePathResolution cookSource =
        ResolveRuntimeResourcePath(cookPolicy, "", "source://textures/albedo.png");
    EXPECT_TRUE(cookSource.allowed);
    EXPECT_EQ(cookSource.domain, ResourceLoadDomain::SourceAsset);

    const ResourcePathResolution testSource =
        ResolveRuntimeResourcePath(testPolicy, "", "source://textures/albedo.png");
    EXPECT_TRUE(testSource.allowed);
    EXPECT_EQ(testSource.domain, ResourceLoadDomain::SourceAsset);
}

TEST(ResourceRuntimePolicyValidation, PreparedAsyncPathStaysOnCoreJobSystemContracts)
{
    const fs::path repoRoot = FindRepositoryRoot();
    ASSERT_FALSE(repoRoot.empty());

    const std::string managerHeader = ReadTextFile(
        repoRoot / "Source/Runtime/ResourceRuntime/Include/Resource/ResourceManager.h");
    const std::string managerSource = ReadTextFile(
        repoRoot / "Source/Runtime/ResourceRuntime/Private/ResourceManager.cpp");
    const std::string resourceSource = ReadTextFile(
        repoRoot / "Source/Runtime/ResourceRuntime/Private/IResource.cpp");
    ASSERT_FALSE(managerHeader.empty());
    ASSERT_FALSE(managerSource.empty());
    ASSERT_FALSE(resourceSource.empty());

    // Admission returns an attached subscriber, so a cancelled generation
    // cannot be handed back to a caller that must still subscribe on its own.
    EXPECT_NE(managerHeader.find("ResourceLoadHandle<IResource> RequestPreparedLoad"),
              std::string::npos);
    EXPECT_NE(managerSource.find("Subscribe<IResource>()"), std::string::npos);
    EXPECT_NE(managerSource.find("JobSubmissionDesc desc"), std::string::npos);
    EXPECT_NE(managerSource.find("desc.category = \"Resource.LoadAsync\""),
              std::string::npos);
    EXPECT_NE(managerSource.find("JobSystem::Get().Submit("), std::string::npos);
    EXPECT_NE(managerSource.find("JobSystem::Get().ProcessMainThreadCompletions()"), std::string::npos);

    EXPECT_EQ(managerHeader.find("ThreadPool"), std::string::npos);
    EXPECT_EQ(managerHeader.find("condition_variable"), std::string::npos);
    EXPECT_EQ(managerSource.find("ThreadPool"), std::string::npos);
    EXPECT_EQ(managerSource.find("std::this_thread::sleep_for"), std::string::npos);
    EXPECT_EQ(managerSource.find("std::this_thread::yield"), std::string::npos);

    EXPECT_NE(resourceSource.find("m_stateCondition.wait("), std::string::npos);
    EXPECT_NE(resourceSource.find("m_stateCondition.wait_for("), std::string::npos);
    EXPECT_EQ(resourceSource.find("std::this_thread::sleep_for"), std::string::npos);
    EXPECT_EQ(resourceSource.find("std::this_thread::yield"), std::string::npos);
}

TEST(ResourceRuntimePolicyValidation, LoadAsyncRunsInlineWhenAsyncDisabledAndJobSystemMissing)
{
    JobSystem::Get().Shutdown();

    const fs::path root = MakeTempDirectory("InlineAsync");
    const fs::path sourcePath = root / "textures" / "inline.png";
    WriteTextFile(sourcePath, "source texture placeholder");

    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = ResourceRuntimeMode::Editor;
    config.runtimePolicy.allowSourceAssetReads = true;
    config.runtimePolicy.sourceRoot = root.string();

    ResourceManagerTestGuard guard(config);
    auto& manager = guard.GetManager();

    auto loader = std::make_unique<RecordingLoader>(ResourceType::Texture);
    RecordingLoader* loaderPtr = loader.get();
    ASSERT_TRUE(guard.AddLoader(std::move(loader)));

    std::future<ResourceHandle<RecordingResource>> future =
        manager.LoadAsync<RecordingResource>("source://textures/inline.png");

    EXPECT_EQ(future.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
    manager.ProcessCompletedLoads();
    ASSERT_EQ(future.wait_for(std::chrono::seconds(0)), std::future_status::ready);
    ResourceHandle<RecordingResource> handle = future.get();
    EXPECT_TRUE(handle.IsValid());
    EXPECT_EQ(loaderPtr->loadCount, 1u);
    ExpectEquivalentExistingPath(loaderPtr->lastPath, sourcePath);
    EXPECT_EQ(manager.GetStats().pendingLoads, static_cast<size_t>(0));

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, LoadAsyncUsesCoreJobSystemWhenEnabled)
{
    JobSystem::Get().Shutdown();

    const fs::path root = MakeTempDirectory("AsyncJobSystem");
    const fs::path sourcePath = root / "textures" / "async.png";
    WriteTextFile(sourcePath, "source texture placeholder");

    ResourceManagerConfig config;
    config.asyncThreadCount = 1;
    config.runtimePolicy.mode = ResourceRuntimeMode::Editor;
    config.runtimePolicy.allowSourceAssetReads = true;
    config.runtimePolicy.sourceRoot = root.string();

    std::promise<void> releaseLoadPromise;
    std::shared_future<void> releaseLoadFuture = releaseLoadPromise.get_future().share();
    releaseLoadPromise.set_value();

    ResourceManagerTestGuard guard(config);
    auto& manager = guard.GetManager();

    auto loader = std::make_unique<BlockingLoader>(nullptr, releaseLoadFuture);
    BlockingLoader* loaderPtr = loader.get();
    ASSERT_TRUE(guard.AddLoader(std::move(loader)));

    std::future<ResourceHandle<RecordingResource>> future =
        manager.LoadAsync<RecordingResource>("source://textures/async.png");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (future.wait_for(std::chrono::seconds(0)) != std::future_status::ready &&
           std::chrono::steady_clock::now() < deadline)
    {
        manager.ProcessCompletedLoads();
        std::this_thread::yield();
    }
    ASSERT_EQ(future.wait_for(std::chrono::seconds(0)), std::future_status::ready);
    ResourceHandle<RecordingResource> handle = future.get();
    EXPECT_TRUE(handle.IsValid());
    EXPECT_EQ(loaderPtr->loadCount.load(std::memory_order_relaxed), 1u);
    ExpectEquivalentExistingPath(loaderPtr->lastPath, sourcePath);
    EXPECT_NE(loaderPtr->loaderThreadId, std::this_thread::get_id());
    EXPECT_EQ(manager.GetStats().pendingLoads, static_cast<size_t>(0));

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, LoadAsyncCallbackDispatchesOnlyFromProcessCompletedLoadsThread)
{
    JobSystem::Get().Shutdown();

    const fs::path root = MakeTempDirectory("AsyncCallbackPump");
    const fs::path sourcePath = root / "textures" / "async.png";
    WriteTextFile(sourcePath, "source texture placeholder");

    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = ResourceRuntimeMode::Editor;
    config.runtimePolicy.allowSourceAssetReads = true;
    config.runtimePolicy.sourceRoot = root.string();

    ResourceManagerTestGuard guard(config);
    auto& manager = guard.GetManager();

    auto loader = std::make_unique<RecordingLoader>(ResourceType::Texture);
    RecordingLoader* loaderPtr = loader.get();
    ASSERT_TRUE(guard.AddLoader(std::move(loader)));

    const std::thread::id pumpThreadId = std::this_thread::get_id();
    bool callbackCalled = false;
    std::thread::id callbackThreadId;

    manager.LoadAsync<RecordingResource>(
        "source://textures/async.png",
        [&](ResourceHandle<RecordingResource> handle)
        {
            callbackThreadId = std::this_thread::get_id();
            callbackCalled = true;
            EXPECT_TRUE(handle.IsValid());
        });

    EXPECT_EQ(loaderPtr->loadCount, 1u);
    ExpectEquivalentExistingPath(loaderPtr->lastPath, sourcePath);
    EXPECT_FALSE(callbackCalled);
    EXPECT_EQ(manager.GetStats().pendingLoads, static_cast<size_t>(1));

    manager.ProcessCompletedLoads();
    EXPECT_TRUE(callbackCalled);
    EXPECT_EQ(callbackThreadId, pumpThreadId);
    EXPECT_EQ(manager.GetStats().pendingLoads, static_cast<size_t>(0));

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, ResourceManagerDoesNotOwnPreexistingJobSystem)
{
    JobSystem::Get().Shutdown();
    JobSystem::Get().Initialize(1);
    ASSERT_TRUE(JobSystem::Get().IsInitialized());

    ResourceManagerConfig config;
    config.asyncThreadCount = 2;
    config.runtimePolicy.mode = ResourceRuntimeMode::Editor;
    config.runtimePolicy.allowSourceAssetReads = true;

    {
        ResourceManagerTestGuard guard(config);
        EXPECT_TRUE(JobSystem::Get().IsInitialized());
    }

    EXPECT_TRUE(JobSystem::Get().IsInitialized());
    JobSystem::Get().Shutdown();
}

TEST(ResourceRuntimePolicyValidation, HotReloadRejectedByCookedRuntimePolicy)
{
    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.enableHotReload = true;
    config.runtimePolicy.mode = ResourceRuntimeMode::CookedRuntime;
    config.runtimePolicy.allowSourceAssetReads = false;
    config.runtimePolicy.requireCookedArtifacts = true;

    ResourceManagerTestGuard guard(config);
    auto& manager = guard.GetManager();

    EXPECT_FALSE(manager.IsHotReloadEnabled());

    const ResourceHotReloadDiagnostic diagnostic = manager.GetHotReloadDiagnostic();
    EXPECT_TRUE(diagnostic.requested);
    EXPECT_FALSE(diagnostic.enabled);
    EXPECT_TRUE(diagnostic.sourceAssetAccessRequired);
    EXPECT_EQ(diagnostic.status, ResourceHotReloadStatus::UnsupportedRuntimePolicy);
    EXPECT_STREQ(GetResourceHotReloadStatusName(diagnostic.status), "UnsupportedRuntimePolicy");
    EXPECT_NE(diagnostic.message.find("requires source asset reads"), std::string::npos);
    EXPECT_EQ(diagnostic.watchedFileCount, static_cast<size_t>(0));
    EXPECT_EQ(diagnostic.registeredResourceCount, static_cast<size_t>(0));

    const std::string diagnosticJson = manager.ExportHotReloadDiagnosticJson();
    EXPECT_EQ(diagnosticJson, ExportResourceHotReloadDiagnosticJson(diagnostic));
    EXPECT_NE(diagnosticJson.find("\"schemaVersion\": 1"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"schemaId\": \"RVX.Resource.HotReloadDiagnostic\""),
              std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"id\": \"resourceHotReloadDiagnosticJson\""),
              std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"kind\": \"ResourceHotReloadDiagnosticJson\""),
              std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"contentType\": \"application/json\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"contentHash\": \"\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"relativePath\": \"\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"requested\": true"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"enabled\": false"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"sourceAssetAccessRequired\": true"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"watcherInitialized\": false"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"status\": \"UnsupportedRuntimePolicy\""), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"statusCode\": 2"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"watchedFileCount\": 0"), std::string::npos);
    EXPECT_NE(diagnosticJson.find("\"registeredResourceCount\": 0"), std::string::npos);
    EXPECT_FALSE(manager.SaveHotReloadDiagnosticJson(nullptr));
    EXPECT_FALSE(SaveResourceHotReloadDiagnosticJson("", diagnostic));

    const fs::path diagnosticRoot = MakeTempDirectory("HotReloadRejectedDiagnostic");
    const fs::path diagnosticPath = diagnosticRoot / "hot-reload-diagnostic.json";
    const std::string diagnosticPathString = diagnosticPath.string();
    ASSERT_TRUE(manager.SaveHotReloadDiagnosticJson(diagnosticPathString.c_str()));
    EXPECT_EQ(ReadTextFile(diagnosticPath), diagnosticJson);

    std::error_code removeError;
    fs::remove_all(diagnosticRoot, removeError);
}

TEST(ResourceRuntimePolicyValidation, EditorHotReloadTracksSourceResourceLoads)
{
    const fs::path root = MakeTempDirectory("EditorHotReload");
    const fs::path sourcePath = root / "textures" / "albedo.png";
    WriteTextFile(sourcePath, "source texture placeholder");

    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.enableHotReload = true;
    config.runtimePolicy.mode = ResourceRuntimeMode::Editor;
    config.runtimePolicy.allowSourceAssetReads = true;
    config.runtimePolicy.sourceRoot = root.string();

    {
        ResourceManagerDependencies dependencies;
        auto monitor = std::make_unique<RecordingChangeMonitor>();
        RecordingChangeMonitor* monitorPtr = monitor.get();
        dependencies.changeMonitor = std::move(monitor);
        auto loader = std::make_unique<RecordingLoader>(ResourceType::Texture);
        RecordingLoader* loaderPtr = loader.get();
        std::string loaderError;
        ASSERT_TRUE(dependencies.loaderCatalog.Add(
            std::move(loader), loaderError)) << loaderError;
        ResourceManagerTestGuard guard(config, std::move(dependencies));
        auto& manager = guard.GetManager();

        EXPECT_TRUE(manager.IsHotReloadEnabled());
        EXPECT_EQ(manager.GetHotReloadDiagnostic().status, ResourceHotReloadStatus::Active);

        IResource* resource = manager.LoadResource("source://textures/albedo.png");
        ASSERT_NE(resource, nullptr);
        const ResourceId resourceId = resource->GetId();
        EXPECT_EQ(loaderPtr->loadCount, 1u);
        ExpectEquivalentExistingPath(loaderPtr->lastPath, sourcePath);

        const ResourceHotReloadDiagnostic diagnostic = manager.GetHotReloadDiagnostic();
        EXPECT_TRUE(diagnostic.requested);
        EXPECT_TRUE(diagnostic.enabled);
        EXPECT_TRUE(diagnostic.watcherInitialized);
        EXPECT_EQ(diagnostic.status, ResourceHotReloadStatus::Active);
        EXPECT_STREQ(GetResourceHotReloadStatusName(diagnostic.status), "Active");
        EXPECT_EQ(diagnostic.registeredResourceCount, static_cast<size_t>(1));
        EXPECT_EQ(diagnostic.watchedFileCount, static_cast<size_t>(1));
        EXPECT_NE(diagnostic.message.find("tracking loaded source assets"), std::string::npos);

        const std::string diagnosticJson = manager.ExportHotReloadDiagnosticJson();
        EXPECT_EQ(diagnosticJson, ExportResourceHotReloadDiagnosticJson(diagnostic));
        EXPECT_NE(diagnosticJson.find("\"schemaId\": \"RVX.Resource.HotReloadDiagnostic\""),
                  std::string::npos);
        EXPECT_NE(diagnosticJson.find("\"id\": \"resourceHotReloadDiagnosticJson\""),
                  std::string::npos);
        EXPECT_NE(diagnosticJson.find("\"kind\": \"ResourceHotReloadDiagnosticJson\""),
                  std::string::npos);
        EXPECT_NE(diagnosticJson.find("\"requested\": true"), std::string::npos);
        EXPECT_NE(diagnosticJson.find("\"enabled\": true"), std::string::npos);
        EXPECT_NE(diagnosticJson.find("\"watcherInitialized\": true"), std::string::npos);
        EXPECT_NE(diagnosticJson.find("\"status\": \"Active\""), std::string::npos);
        EXPECT_NE(diagnosticJson.find("\"statusCode\": 1"), std::string::npos);
        EXPECT_NE(diagnosticJson.find("\"watchedFileCount\": 1"), std::string::npos);
        EXPECT_NE(diagnosticJson.find("\"registeredResourceCount\": 1"), std::string::npos);

        const fs::path diagnosticPath = root / "diagnostics" / "hot-reload-diagnostic.json";
        fs::create_directories(diagnosticPath.parent_path());
        const std::string diagnosticPathString = diagnosticPath.string();
        ASSERT_TRUE(SaveResourceHotReloadDiagnosticJson(diagnosticPathString.c_str(), diagnostic));
        EXPECT_EQ(ReadTextFile(diagnosticPath), diagnosticJson);

        uint32 reloadedEvents = 0;
        manager.SetLifecycleEventCallback(
            [&reloadedEvents](const ResourceLifecycleEvent& event)
            {
                if (event.type == ResourceLifecycleEventType::Reloaded)
                {
                    ++reloadedEvents;
                }
            });
        monitorPtr->Queue(resourceId);
        manager.CheckForChanges();
        manager.ProcessCompletedLoads();
        EXPECT_EQ(loaderPtr->loadCount, 2u);
        EXPECT_EQ(reloadedEvents, 1u);
        EXPECT_EQ(manager.GetHotReloadDiagnostic().status, ResourceHotReloadStatus::Active);
        EXPECT_EQ(manager.GetHotReloadDiagnostic().totalReloadCount, 1u);
        EXPECT_EQ(manager.GetHotReloadDiagnostic().successfulReloadCount, 1u);
        EXPECT_EQ(manager.GetHotReloadDiagnostic().failedReloadCount, 0u);
        EXPECT_EQ(manager.Unload(resourceId),
                  AssetResidencyReleaseResult::Unloaded);
        EXPECT_EQ(manager.GetHotReloadDiagnostic().registeredResourceCount, 0u);
        EXPECT_TRUE(monitorPtr->watched.empty());
    }

    {
        ResourceManagerDependencies dependencies;
        dependencies.changeMonitor =
            std::make_unique<RecordingChangeMonitor>();
        ResourceManagerTestGuard guard(config, std::move(dependencies));
        const ResourceHotReloadDiagnostic diagnostic =
            guard.GetManager().GetHotReloadDiagnostic();
        EXPECT_EQ(diagnostic.totalReloadCount, 0u);
        EXPECT_EQ(diagnostic.successfulReloadCount, 0u);
        EXPECT_EQ(diagnostic.failedReloadCount, 0u);
    }

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

namespace
{
    class RenderTextureLoader : public IResourceLoader
    {
    public:
        ResourceType GetResourceType() const override
        {
            return ResourceType::Texture;
        }

        std::vector<std::string> GetSupportedExtensions() const override
        {
            return {".png"};
        }

        bool Supports(
            const ResourceLoaderRequest& request) const noexcept override
        {
            return request.type == ResourceType::Texture;
        }

        TextureResource* BuildTexture()
        {
            auto* texture = new TextureResource();
            TextureMetadata metadata;
            metadata.width = 2;
            metadata.height = 2;
            metadata.format = TextureFormat::RGBA8;
            texture->SetData(std::vector<uint8>(16, ++loadValue), metadata);
            return texture;
        }

        bool Prepare(const ResourceLoadPreparationContext& context,
                     PreparedResourceBundle& outBundle,
                     ResourceLoadError& outError) override
        {
            auto* texture = BuildTexture();
            texture->SetId(context.rootResourceId);
            texture->SetPath(context.requestedPath);
            if (!outBundle.SetRoot(ResourceHandle<IResource>(texture)))
            {
                outError = {ResourceLoadErrorCode::LoaderFailure,
                            "RenderTextureLoader failed to prepare its root resource."};
                return false;
            }
            return true;
        }

        uint8 loadValue = 0;
    };

    class FakeResourceGateway final : public IRenderResourceGateway
    {
    public:
        RenderResourceReserveResult ReserveResource(
            AssetId assetId,
            RenderResourceKind kind) noexcept override
        {
            (void)kind;
            ++reserveAttempts;
            if (shuttingDown)
            {
                return {RenderResourceReserveCode::ShuttingDown, {}, {}};
            }
            const auto existing = assets.find(assetId);
            if (existing != assets.end())
            {
                RenderResourceReserveResult result;
                result.code = RenderResourceReserveCode::Existing;
                result.handle = existing->second;
                result.status = QueryResourceStatus(result.handle);
                return result;
            }

            const RenderResourceHandle handle{nextSlot++, 1};
            assets.emplace(assetId, handle);
            handles.emplace(handle, assetId);
            statuses.emplace(handle,
                             RenderResourceStatus{
                                 RenderResourceStatusCode::Current,
                                 RenderResourcePublicState::Reserved,
                                 RenderResourceFailureCode::None});
            RenderResourceReserveResult result;
            result.code = RenderResourceReserveCode::Reserved;
            result.handle = handle;
            result.status = statuses.at(handle);
            return result;
        }

        RenderUploadEnqueueResult TryEnqueueUpload(
            const ResourceUploadRequestRef& request) noexcept override
        {
            ++enqueueAttempts;
            if (shuttingDown)
                return {RenderUploadEnqueueCode::ShuttingDown};
            if (pressureCount != 0)
            {
                --pressureCount;
                return {pressureCode};
            }
            if (!request)
                return {RenderUploadEnqueueCode::InvalidRequest};

            auto status = statuses.find(request->GetHandle());
            if (status == statuses.end())
                return {RenderUploadEnqueueCode::StaleGeneration};
            const bool replacement = request->GetOperation() ==
                                     RenderResourceContentOperation::Replace;
            const uint64 lastRevision =
                acceptedSourceRevisions[request->GetHandle()];
            if ((replacement &&
                 (status->second.state !=
                      RenderResourcePublicState::GPUReady ||
                  status->second.replacementState !=
                      RenderResourceReplacementState::None ||
                  request->GetSourceRevision() == 0 ||
                  request->GetSourceRevision() <= lastRevision)) ||
                (!replacement &&
                 status->second.state !=
                     RenderResourcePublicState::Reserved))
            {
                return {RenderUploadEnqueueCode::InvalidRequest};
            }
            if (replacement)
            {
                status->second.replacementState =
                    RenderResourceReplacementState::Queued;
                status->second.pendingSourceRevision =
                    request->GetSourceRevision();
            }
            else
            {
                status->second.state =
                    RenderResourcePublicState::UploadQueued;
            }
            acceptedSourceRevisions[request->GetHandle()] =
                request->GetSourceRevision();
            acceptedRequests[request->GetHandle()] = request;
            ++acceptedCount;
            return {RenderUploadEnqueueCode::Accepted};
        }

        RenderReleaseResult RequestRelease(
            RenderResourceHandle handle) noexcept override
        {
            ++releaseAttempts;
            if (shuttingDown || handle == rejectedRelease)
                return {RenderReleaseCode::ShuttingDown};
            auto status = statuses.find(handle);
            if (status == statuses.end())
                return {RenderReleaseCode::StaleGeneration};
            if (status->second.state == RenderResourcePublicState::Evicting ||
                status->second.state == RenderResourcePublicState::Released)
            {
                return {RenderReleaseCode::AlreadyPending};
            }
            status->second.state = RenderResourcePublicState::Evicting;
            const AssetId asset = handles.at(handle);
            assets.erase(asset);
            return {RenderReleaseCode::Accepted};
        }

        RenderResourceStatus QueryResourceStatus(
            RenderResourceHandle handle) const noexcept override
        {
            const auto status = statuses.find(handle);
            if (status == statuses.end())
            {
                return {RenderResourceStatusCode::StaleGeneration,
                        RenderResourcePublicState::Released,
                        RenderResourceFailureCode::None};
            }
            return status->second;
        }

        void PublishTerminal(RenderResourceHandle handle,
                             RenderResourcePublicState state,
                             RenderResourceFailureCode failure =
                                 RenderResourceFailureCode::None)
        {
            auto& status = statuses.at(handle);
            status.state = state;
            status.failure = failure;
            status.replacementState =
                RenderResourceReplacementState::None;
            status.pendingSourceRevision = 0;
            acceptedRequests.erase(handle);
        }

        std::weak_ptr<const ResourceUploadRequest> GetAcceptedRequest(
            RenderResourceHandle handle) const
        {
            const auto request = acceptedRequests.find(handle);
            return request == acceptedRequests.end()
                       ? std::weak_ptr<const ResourceUploadRequest>{}
                       : std::weak_ptr<const ResourceUploadRequest>{request->second};
        }

        uint32 nextSlot = 1;
        uint32 pressureCount = 0;
        RenderUploadEnqueueCode pressureCode =
            RenderUploadEnqueueCode::QueueFullByCount;
        uint32 reserveAttempts = 0;
        uint32 enqueueAttempts = 0;
        uint32 acceptedCount = 0;
        uint32 releaseAttempts = 0;
        RenderResourceHandle rejectedRelease{};
        bool shuttingDown = false;
        std::unordered_map<AssetId, RenderResourceHandle, AssetIdHash> assets;
        std::unordered_map<RenderResourceHandle,
                           AssetId,
                           RenderResourceHandleHash> handles;
        std::unordered_map<RenderResourceHandle,
                           RenderResourceStatus,
                           RenderResourceHandleHash> statuses;
        std::unordered_map<RenderResourceHandle,
                           ResourceUploadRequestRef,
                           RenderResourceHandleHash> acceptedRequests;
        std::unordered_map<RenderResourceHandle,
                           uint64,
                           RenderResourceHandleHash> acceptedSourceRevisions;
    };

    class PreparedRenderTextureLoader final : public RenderTextureLoader
    {
    };

    ResourceManagerConfig MakeRenderResourceTestConfig(const fs::path& root)
    {
        ResourceManagerConfig config;
        config.asyncThreadCount = 0;
        config.runtimePolicy.mode = ResourceRuntimeMode::Editor;
        config.runtimePolicy.allowSourceAssetReads = true;
        config.runtimePolicy.sourceRoot = root.string();
        return config;
    }

    template<typename Loader>
    ResourceManagerDependencies MakeLoaderDependencies()
    {
        ResourceManagerDependencies dependencies;
        std::string error;
        if (!dependencies.loaderCatalog.Add(
                std::make_unique<Loader>(), error))
        {
            throw std::runtime_error(error);
        }
        return dependencies;
    }
} // namespace

TEST(ResourceRuntimePolicyValidation, RenderUploadBuilderOwnsMeshAndTextureBytes)
{
    MeshResource meshResource;
    meshResource.SetId(101);
    auto mesh = std::make_shared<Mesh>();
    const std::vector<Vec3> positions = {
        {-1.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f},
        {0.0f, 1.0f, 0.0f}};
    mesh->SetPositions(positions);
    mesh->SetNormals(std::vector<Vec3>(3, Vec3{0.0f, 0.0f, 1.0f}));
    mesh->SetUVs({{0.0f, 0.0f}, {1.0f, 0.0f}, {0.5f, 1.0f}});
    mesh->SetIndices(std::vector<uint16>{0, 1, 2});
    mesh->SetBoundingBox({-1.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 0.0f});
    meshResource.SetMesh(mesh);

    const RenderUploadRequestBuildResult meshBuild =
        RenderUploadRequestBuilder::Build(
            meshResource, {1, 1}, 1, {});
    ASSERT_EQ(meshBuild.code, RenderUploadRequestBuildCode::Built);
    ASSERT_NE(meshBuild.request, nullptr);
    const auto meshPayload =
        std::get<MeshUploadPayload>(meshBuild.request->GetPayload());
    const std::span<const uint8> meshBytes =
        GetUploadPayloadBytes(meshPayload);
    ASSERT_FALSE(meshPayload.bytes.empty());
    ASSERT_FALSE(meshBytes.empty());
    EXPECT_FALSE(meshPayload.createInfo.hasTangentBasis);
    ASSERT_EQ(meshPayload.tangentRange.stride, sizeof(Vec4));
    ASSERT_EQ(meshPayload.tangentRange.size,
              positions.size() * sizeof(Vec4));
    ASSERT_LE(meshPayload.tangentRange.offset + meshPayload.tangentRange.size,
              meshBytes.size());
    for (size_t vertexIndex = 0; vertexIndex < positions.size(); ++vertexIndex)
    {
        Vec4 tangent{};
        std::memcpy(&tangent,
                    meshBytes.data() + meshPayload.tangentRange.offset +
                        vertexIndex * meshPayload.tangentRange.stride,
                    sizeof(tangent));
        EXPECT_FLOAT_EQ(tangent.x, 1.0f);
        EXPECT_FLOAT_EQ(tangent.y, 0.0f);
        EXPECT_FLOAT_EQ(tangent.z, 0.0f);
        EXPECT_FLOAT_EQ(tangent.w, 1.0f);
    }
    const std::vector<uint8> ownedMeshBytes(meshBytes.begin(), meshBytes.end());

    mesh->SetPositions(std::vector<Vec3>(3, Vec3{42.0f}));
    const std::span<const uint8> retainedMeshBytes = GetUploadPayloadBytes(
        std::get<MeshUploadPayload>(meshBuild.request->GetPayload()));
    EXPECT_EQ(std::vector<uint8>(retainedMeshBytes.begin(),
                                 retainedMeshBytes.end()),
              ownedMeshBytes);

    const std::vector<Vec4> authoredTangents = {
        {0.0f, 1.0f, 0.0f, -1.0f},
        {1.0f, 0.0f, 0.0f, 1.0f},
        {0.0f, 1.0f, 0.0f, 1.0f}};
    mesh->SetTangents(authoredTangents);
    const RenderUploadRequestBuildResult authoredMeshBuild =
        RenderUploadRequestBuilder::Build(meshResource, {3, 1}, 3, {});
    ASSERT_EQ(authoredMeshBuild.code, RenderUploadRequestBuildCode::Built);
    const auto& authoredMeshPayload =
        std::get<MeshUploadPayload>(authoredMeshBuild.request->GetPayload());
    const std::span<const uint8> authoredMeshBytes =
        GetUploadPayloadBytes(authoredMeshPayload);
    EXPECT_TRUE(authoredMeshPayload.createInfo.hasTangentBasis);
    ASSERT_EQ(authoredMeshPayload.tangentRange.stride, sizeof(Vec4));
    ASSERT_EQ(authoredMeshPayload.tangentRange.size,
              authoredTangents.size() * sizeof(Vec4));
    for (size_t vertexIndex = 0; vertexIndex < authoredTangents.size();
         ++vertexIndex)
    {
        Vec4 tangent{};
        std::memcpy(&tangent,
                    authoredMeshBytes.data() +
                        authoredMeshPayload.tangentRange.offset +
                        vertexIndex * authoredMeshPayload.tangentRange.stride,
                    sizeof(tangent));
        EXPECT_FLOAT_EQ(tangent.x, authoredTangents[vertexIndex].x);
        EXPECT_FLOAT_EQ(tangent.y, authoredTangents[vertexIndex].y);
        EXPECT_FLOAT_EQ(tangent.z, authoredTangents[vertexIndex].z);
        EXPECT_FLOAT_EQ(tangent.w, authoredTangents[vertexIndex].w);
    }

    TextureResource texture;
    texture.SetId(102);
    TextureMetadata metadata;
    metadata.width = 2;
    metadata.height = 2;
    metadata.mipLevels = 1;
    metadata.format = TextureFormat::RGBA8;
    texture.SetData(std::vector<uint8>(16, 7), metadata);
    const RenderUploadRequestBuildResult textureBuild =
        RenderUploadRequestBuilder::Build(texture, {2, 1}, 2, {});
    ASSERT_EQ(textureBuild.code, RenderUploadRequestBuildCode::Built);
    const auto& texturePayload =
        std::get<TextureUploadPayload>(textureBuild.request->GetPayload());
    const std::span<const uint8> textureBytes =
        GetUploadPayloadBytes(texturePayload);
    ASSERT_FALSE(texturePayload.bytes.empty());
    ASSERT_EQ(textureBytes.size(), 16U);
    EXPECT_NE(textureBytes.data(), texture.GetData().data());
    ASSERT_EQ(texturePayload.subresources.size(), 1U);
    EXPECT_EQ(texturePayload.subresources.front().rowPitch, 8U);
    EXPECT_EQ(texturePayload.subresources.front().slicePitch, 16U);
    texture.SetData(std::vector<uint8>(16, 99), metadata);
    EXPECT_EQ(GetUploadPayloadBytes(
                  std::get<TextureUploadPayload>(
                      textureBuild.request->GetPayload()))
                  .front(),
              7U);
}

TEST(ResourceRuntimePolicyValidation,
     RenderUploadBuilderSynthesizesMissingUVsAndPreservesAuthoredUVs)
{
    const std::vector<Vec3> positions = {
        {-1.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f},
        {0.0f, 1.0f, 0.0f}};

    MeshResource missingUVResource;
    missingUVResource.SetId(103);
    auto missingUVMesh = std::make_shared<Mesh>();
    missingUVMesh->SetPositions(positions);
    missingUVMesh->SetNormals(std::vector<Vec3>(
        positions.size(), Vec3{0.0f, 0.0f, 1.0f}));
    missingUVMesh->SetIndices(std::vector<uint16>{0, 1, 2});
    missingUVMesh->SetBoundingBox(
        {-1.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 0.0f});
    missingUVResource.SetMesh(missingUVMesh);

    const RenderUploadRequestBuildResult missingUVBuild =
        RenderUploadRequestBuilder::Build(missingUVResource, {4, 1}, 4, {});
    ASSERT_EQ(missingUVBuild.code, RenderUploadRequestBuildCode::Built);
    ASSERT_NE(missingUVBuild.request, nullptr);
    const auto& missingUVPayload =
        std::get<MeshUploadPayload>(missingUVBuild.request->GetPayload());
    const std::span<const uint8> missingUVBytes =
        GetUploadPayloadBytes(missingUVPayload);
    ASSERT_EQ(missingUVPayload.uvRange.stride, sizeof(Vec2));
    ASSERT_EQ(missingUVPayload.uvRange.size,
              positions.size() * sizeof(Vec2));
    ASSERT_LE(missingUVPayload.uvRange.offset + missingUVPayload.uvRange.size,
              missingUVBytes.size());
    for (size_t vertexIndex = 0; vertexIndex < positions.size(); ++vertexIndex)
    {
        Vec2 uv{};
        std::memcpy(&uv,
                    missingUVBytes.data() + missingUVPayload.uvRange.offset +
                        vertexIndex * missingUVPayload.uvRange.stride,
                    sizeof(uv));
        EXPECT_FLOAT_EQ(uv.x, 0.0f);
        EXPECT_FLOAT_EQ(uv.y, 0.0f);
    }
    EXPECT_EQ(missingUVPayload.uv1Range.offset, 0U);
    EXPECT_EQ(missingUVPayload.uv1Range.size, 0U);
    EXPECT_EQ(missingUVPayload.uv1Range.stride, 0U);

    const std::vector<uint8> ownedMissingUVBytes(missingUVBytes.begin(),
                                                  missingUVBytes.end());
    missingUVMesh->SetPositions(std::vector<Vec3>(positions.size(),
                                                   Vec3{42.0f}));
    missingUVMesh->SetUVs(std::vector<Vec2>(positions.size(),
                                             Vec2{9.0f, 9.0f}));
    const std::span<const uint8> retainedMissingUVBytes =
        GetUploadPayloadBytes(std::get<MeshUploadPayload>(
            missingUVBuild.request->GetPayload()));
    EXPECT_EQ(std::vector<uint8>(retainedMissingUVBytes.begin(),
                                 retainedMissingUVBytes.end()),
              ownedMissingUVBytes);

    MeshResource authoredUVResource;
    authoredUVResource.SetId(104);
    auto authoredUVMesh = std::make_shared<Mesh>();
    const std::vector<Vec2> authoredUVs = {
        {0.25f, 0.75f},
        {1.0f, 0.0f},
        {0.5f, 1.0f}};
    authoredUVMesh->SetPositions(positions);
    authoredUVMesh->SetNormals(std::vector<Vec3>(
        positions.size(), Vec3{0.0f, 0.0f, 1.0f}));
    authoredUVMesh->SetUVs(authoredUVs);
    authoredUVMesh->SetIndices(std::vector<uint16>{0, 1, 2});
    authoredUVMesh->SetBoundingBox(
        {-1.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 0.0f});
    authoredUVResource.SetMesh(authoredUVMesh);

    const RenderUploadRequestBuildResult authoredUVBuild =
        RenderUploadRequestBuilder::Build(authoredUVResource, {5, 1}, 5, {});
    ASSERT_EQ(authoredUVBuild.code, RenderUploadRequestBuildCode::Built);
    const auto& authoredUVPayload =
        std::get<MeshUploadPayload>(authoredUVBuild.request->GetPayload());
    const std::span<const uint8> authoredUVBytes =
        GetUploadPayloadBytes(authoredUVPayload);
    ASSERT_EQ(authoredUVPayload.uvRange.stride, sizeof(Vec2));
    ASSERT_EQ(authoredUVPayload.uvRange.size,
              authoredUVs.size() * sizeof(Vec2));
    ASSERT_EQ(std::memcmp(authoredUVBytes.data() + authoredUVPayload.uvRange.offset,
                          authoredUVs.data(),
                          authoredUVPayload.uvRange.size),
              0);

    const std::vector<Vec2> authoredUV1s = {
        {0.0f, 0.125f},
        {0.75f, 0.5f},
        {0.25f, 1.0f}};
    authoredUVMesh->SetUVs(authoredUV1s, VertexBufferNames::UV1);
    const RenderUploadRequestBuildResult authoredUV1Build =
        RenderUploadRequestBuilder::Build(authoredUVResource, {7, 1}, 7, {});
    ASSERT_EQ(authoredUV1Build.code, RenderUploadRequestBuildCode::Built);
    ASSERT_NE(authoredUV1Build.request, nullptr);
    const auto& authoredUV1Payload =
        std::get<MeshUploadPayload>(authoredUV1Build.request->GetPayload());
    const std::span<const uint8> authoredUV1Bytes =
        GetUploadPayloadBytes(authoredUV1Payload);
    ASSERT_EQ(authoredUV1Payload.uv1Range.stride, sizeof(Vec2));
    ASSERT_EQ(authoredUV1Payload.uv1Range.size,
              authoredUV1s.size() * sizeof(Vec2));
    ASSERT_EQ(std::memcmp(authoredUV1Bytes.data() +
                              authoredUV1Payload.uv1Range.offset,
                          authoredUV1s.data(),
                          authoredUV1Payload.uv1Range.size),
              0);

    MeshResource malformedUVResource;
    malformedUVResource.SetId(105);
    auto malformedUVMesh = std::make_shared<Mesh>();
    malformedUVMesh->SetPositions(positions);
    malformedUVMesh->SetNormals(std::vector<Vec3>(
        positions.size(), Vec3{0.0f, 0.0f, 1.0f}));
    malformedUVMesh->AddAttribute(
        VertexBufferNames::UV,
        std::vector<float>{0.0f, 0.0f, 0.0f,
                           1.0f, 0.0f, 0.0f,
                           0.5f, 1.0f, 0.0f},
        3);
    malformedUVMesh->SetIndices(std::vector<uint16>{0, 1, 2});
    malformedUVMesh->SetBoundingBox(
        {-1.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 0.0f});
    malformedUVResource.SetMesh(malformedUVMesh);

    const RenderUploadRequestBuildResult malformedUVBuild =
        RenderUploadRequestBuilder::Build(malformedUVResource, {6, 1}, 6, {});
    EXPECT_EQ(malformedUVBuild.code,
              RenderUploadRequestBuildCode::InvalidResource);
    EXPECT_EQ(malformedUVBuild.request, nullptr);

    MeshResource malformedUV1Resource;
    malformedUV1Resource.SetId(106);
    auto malformedUV1Mesh = std::make_shared<Mesh>();
    malformedUV1Mesh->SetPositions(positions);
    malformedUV1Mesh->SetNormals(std::vector<Vec3>(
        positions.size(), Vec3{0.0f, 0.0f, 1.0f}));
    malformedUV1Mesh->SetUVs(authoredUVs);
    malformedUV1Mesh->AddAttribute(
        VertexBufferNames::UV1,
        std::vector<float>{0.0f, 0.0f, 0.0f,
                           1.0f, 0.0f, 0.0f,
                           0.5f, 1.0f, 0.0f},
        3);
    malformedUV1Mesh->SetIndices(std::vector<uint16>{0, 1, 2});
    malformedUV1Mesh->SetBoundingBox(
        {-1.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 0.0f});
    malformedUV1Resource.SetMesh(malformedUV1Mesh);

    const RenderUploadRequestBuildResult malformedUV1Build =
        RenderUploadRequestBuilder::Build(malformedUV1Resource, {8, 1}, 8, {});
    EXPECT_EQ(malformedUV1Build.code,
              RenderUploadRequestBuildCode::InvalidResource);
    EXPECT_EQ(malformedUV1Build.request, nullptr);
}

TEST(ResourceRuntimePolicyValidation, RenderUploadBuilderResolvesMaterialTextureHandles)
{
    auto* texture = new TextureResource();
    texture->SetId(201);
    TextureMetadata metadata;
    metadata.width = 1;
    metadata.height = 1;
    texture->SetData(std::vector<uint8>(4, 255), metadata);

    MaterialResource material;
    material.SetId(202);
    auto source = std::make_shared<Material>("owned-material");
    source->SetBaseColorTexture(TextureInfo("albedo.png"));
    material.SetMaterialData(source);
    material.SetTexture("albedo", ResourceHandle<TextureResource>(texture));

    const RenderResourceHandle textureHandle{7, 3};
    RenderUploadRequestBuildResult build =
        RenderUploadRequestBuilder::Build(
            material,
            {8, 2},
            3,
            [textureHandle](AssetId assetId, RenderResourceKind kind)
            {
                EXPECT_EQ(assetId, (AssetId{201}));
                EXPECT_EQ(kind, RenderResourceKind::Texture);
                return textureHandle;
            });

    material.SetTexture("albedo", {});
    material.SetMaterialData({});
    source.reset();

    ASSERT_EQ(build.code, RenderUploadRequestBuildCode::Built);
    ASSERT_NE(build.request, nullptr);
    const auto& payload =
        std::get<MaterialUploadPayload>(build.request->GetPayload());
    ASSERT_EQ(payload.textureBindings.size(), 1U);
    EXPECT_EQ(payload.textureBindings.front().texture, textureHandle);
    EXPECT_EQ(build.request->GetDependencies(),
              std::vector<RenderResourceHandle>{textureHandle});
    EXPECT_NE(payload.sourceData.textureFlags, 0U);
}

TEST(ResourceRuntimePolicyValidation,
     RenderUploadBuilderPreservesMaterialStaticDescriptor)
{
    MaterialResource material;
    material.SetId(204);

    MaterialDefinition definition;
    definition.descriptor.shadingModel = MaterialShadingModel::ToonLit;
    definition.descriptor.programFamily =
        std::string(GetMaterialProgramFamily(MaterialShadingModel::ToonLit));
    definition.descriptor.cullMode = MaterialCullMode::NoCull;
    definition.descriptor.shadowPolicy = MaterialShadowPolicy::Receive;
    definition.descriptor.sortPriority = 17;
    definition.parameters.doubleSided = true;
    ASSERT_TRUE(material.SetMaterialDefinition(definition));

    const RenderUploadRequestBuildResult build =
        RenderUploadRequestBuilder::Build(material, {9, 2}, 5, {});
    ASSERT_EQ(build.code, RenderUploadRequestBuildCode::Built);
    ASSERT_NE(build.request, nullptr);

    const auto& payload =
        std::get<MaterialUploadPayload>(build.request->GetPayload());
    const MaterialStaticDescriptor& descriptor = payload.staticDescriptor;
    EXPECT_EQ(descriptor.domain, definition.descriptor.domain);
    EXPECT_EQ(descriptor.shadingModel, definition.descriptor.shadingModel);
    EXPECT_EQ(descriptor.blendMode, definition.descriptor.blendMode);
    EXPECT_EQ(descriptor.cullMode, definition.descriptor.cullMode);
    EXPECT_EQ(descriptor.shadowPolicy, definition.descriptor.shadowPolicy);
    EXPECT_EQ(descriptor.translucencyPhase,
              definition.descriptor.translucencyPhase);
    EXPECT_EQ(descriptor.sortPriority, definition.descriptor.sortPriority);
    EXPECT_EQ(descriptor.featureMask, definition.descriptor.featureMask);
    EXPECT_EQ(descriptor.programFamily, definition.descriptor.programFamily);
    EXPECT_EQ(descriptor.parameterLayoutHash,
              definition.descriptor.parameterLayoutHash);
}

TEST(ResourceRuntimePolicyValidation,
     SourceAndCookedTransparentMaterialDefinitionsUseReceiveOnlyPolicy)
{
    auto source = std::make_shared<Material>("SourceTransparent");
    source->SetAlphaMode(Material::AlphaMode::Blend);
    source->SetDoubleSided(true);

    MaterialResource sourceResource;
    sourceResource.SetId(206);
    ASSERT_TRUE(sourceResource.SetMaterialData(source));
    const MaterialDefinition sourceDefinition =
        sourceResource.GetMaterialDefinition();
    EXPECT_EQ(MaterialBlendMode::AlphaBlend,
              sourceDefinition.descriptor.blendMode);
    EXPECT_EQ(MaterialShadowPolicy::Receive,
              sourceDefinition.descriptor.shadowPolicy);
    EXPECT_EQ(MaterialTranslucencyPhase::Standard,
              sourceDefinition.descriptor.translucencyPhase);
    EXPECT_EQ(MaterialCullMode::NoCull, sourceDefinition.descriptor.cullMode);

    CookedMaterialArtifact artifact;
    artifact.logicalMaterialId = "Materials/SourceTransparent";
    artifact.material = sourceDefinition;
    std::string error;
    ASSERT_TRUE(FinalizeCookedMaterialArtifact(artifact, error)) << error;
    std::vector<uint8> bytes;
    ASSERT_TRUE(SerializeCookedMaterialArtifact(artifact, bytes, error))
        << error;
    CookedMaterialArtifact decoded;
    ASSERT_TRUE(DeserializeCookedMaterialArtifact(bytes, decoded, error))
        << error;

    MaterialResource cookedResource;
    cookedResource.SetId(207);
    ASSERT_TRUE(cookedResource.SetMaterialDefinition(decoded.material));
    const MaterialStaticDescriptor& cooked =
        cookedResource.GetMaterialDefinition().descriptor;
    EXPECT_EQ(sourceDefinition.descriptor.blendMode, cooked.blendMode);
    EXPECT_EQ(sourceDefinition.descriptor.shadowPolicy, cooked.shadowPolicy);
    EXPECT_EQ(sourceDefinition.descriptor.translucencyPhase,
              cooked.translucencyPhase);
    EXPECT_EQ(sourceDefinition.descriptor.cullMode, cooked.cullMode);

    MaterialDefinition disabledTextureBinding = sourceDefinition;
    MaterialTextureSlotDefinition uv1Binding;
    uv1Binding.slot = MaterialTextureSlot::BaseColor;
    uv1Binding.uvSet = 1;
    disabledTextureBinding.textureSlots.push_back(uv1Binding);
    disabledTextureBinding.parameters.textureFlags = 1u;
    // A descriptor-disabled binding may never reach the renderer. This makes
    // the policy resolver's inactive-slot handling a defensive fallback, not
    // a way to accept an incoherent public material contract.
    EXPECT_FALSE(disabledTextureBinding.descriptor.featureMask & 1ull);
    EXPECT_FALSE(cookedResource.SetMaterialDefinition(disabledTextureBinding));
}

TEST(ResourceRuntimePolicyValidation,
     RenderUploadBuilderPreservesAllLegalV2TextureSlotsAndFeatures)
{
    const auto bindTexture = [](MaterialResource& material,
                                const char* slot,
                                ResourceId id)
    {
        auto* texture = new TextureResource();
        texture->SetId(id);
        return material.SetTexture(
            slot, ResourceHandle<TextureResource>(texture));
    };
    const auto buildMaterial = [](const MaterialResource& material,
                                  RenderResourceHandle handle,
                                  uint64 sequence)
    {
        return RenderUploadRequestBuilder::Build(
            material,
            handle,
            sequence,
            [](AssetId assetId, RenderResourceKind kind)
            {
                EXPECT_EQ(kind, RenderResourceKind::Texture);
                return RenderResourceHandle{static_cast<uint32>(assetId.value),
                                            1};
            });
    };

    MaterialResource standard;
    standard.SetId(205);
    MaterialDefinition standardDefinition;
    standardDefinition.parameters.specularFactor = 0.7f;
    standardDefinition.parameters.clearcoatFactor = 0.5f;
    for (const MaterialTextureSlot slot : {
             MaterialTextureSlot::BaseColor,
             MaterialTextureSlot::Normal,
             MaterialTextureSlot::MetallicRoughness,
             MaterialTextureSlot::Occlusion,
             MaterialTextureSlot::Emissive,
             MaterialTextureSlot::Specular,
             MaterialTextureSlot::SpecularColor,
             MaterialTextureSlot::Clearcoat,
             MaterialTextureSlot::ClearcoatRoughness,
             MaterialTextureSlot::ClearcoatNormal})
    {
        standardDefinition.textureSlots.push_back(
            MaterialTextureSlotDefinition{slot});
    }
    standardDefinition.parameters.textureFlags = static_cast<uint32>(
        GetMaterialFeatureMaskV2(
            standardDefinition.parameters, standardDefinition.textureSlots));
    standardDefinition.descriptor.featureMask = GetMaterialFeatureMaskV2(
        standardDefinition.parameters, standardDefinition.textureSlots);
    ASSERT_TRUE(standard.SetMaterialDefinition(standardDefinition));
    ResourceId standardTextureId = 206;
    for (const char* slot : {
             "albedo", "normal", "metallic_roughness", "ao", "emissive",
             "specular", "specular_color", "clearcoat",
             "clearcoat_roughness", "clearcoat_normal"})
    {
        ASSERT_TRUE(bindTexture(standard, slot, standardTextureId++));
    }

    const RenderUploadRequestBuildResult standardBuild = buildMaterial(
        standard, {10, 2}, 6);
    ASSERT_EQ(standardBuild.code, RenderUploadRequestBuildCode::Built);
    ASSERT_NE(standardBuild.request, nullptr);
    const auto& standardPayload =
        std::get<MaterialUploadPayload>(standardBuild.request->GetPayload());
    EXPECT_NE(standardPayload.staticDescriptor.featureMask &
                  RVX_MATERIAL_FEATURE_SPECULAR,
              0u);
    EXPECT_NE(standardPayload.staticDescriptor.featureMask &
                  RVX_MATERIAL_FEATURE_CLEARCOAT,
              0u);
    ASSERT_EQ(standardPayload.textureBindings.size(), 10u);
    EXPECT_EQ(standardPayload.textureBindings[5].slot,
              MaterialUploadTextureSlot::Specular);
    EXPECT_EQ(standardPayload.textureBindings[6].slot,
              MaterialUploadTextureSlot::SpecularColor);
    EXPECT_EQ(standardPayload.textureBindings[7].slot,
              MaterialUploadTextureSlot::Clearcoat);
    EXPECT_EQ(standardPayload.textureBindings[8].slot,
              MaterialUploadTextureSlot::ClearcoatRoughness);
    EXPECT_EQ(standardPayload.textureBindings[9].slot,
              MaterialUploadTextureSlot::ClearcoatNormal);

    MaterialResource transmission;
    transmission.SetId(220);
    MaterialDefinition transmissionDefinition;
    transmissionDefinition.descriptor.shadingModel =
        MaterialShadingModel::ThinTransmission;
    transmissionDefinition.descriptor.programFamily = std::string(
        GetMaterialProgramFamily(MaterialShadingModel::ThinTransmission));
    transmissionDefinition.descriptor.blendMode = MaterialBlendMode::AlphaBlend;
    transmissionDefinition.descriptor.shadowPolicy = MaterialShadowPolicy::Receive;
    transmissionDefinition.descriptor.translucencyPhase =
        MaterialTranslucencyPhase::Standard;
    transmissionDefinition.parameters.alphaMode = MaterialSourceAlphaMode::Blend;
    transmissionDefinition.parameters.transmission = 0.75f;
    transmissionDefinition.textureSlots = {
        MaterialTextureSlotDefinition{MaterialTextureSlot::Transmission},
        MaterialTextureSlotDefinition{MaterialTextureSlot::Thickness}};
    transmissionDefinition.parameters.textureFlags = static_cast<uint32>(
        GetMaterialFeatureMaskV2(
            transmissionDefinition.parameters,
            transmissionDefinition.textureSlots));
    transmissionDefinition.descriptor.featureMask = GetMaterialFeatureMaskV2(
        transmissionDefinition.parameters, transmissionDefinition.textureSlots);
    ASSERT_TRUE(transmission.SetMaterialDefinition(transmissionDefinition));
    ASSERT_TRUE(bindTexture(transmission, "transmission", 221));
    ASSERT_TRUE(bindTexture(transmission, "thickness", 222));
    const RenderUploadRequestBuildResult transmissionBuild = buildMaterial(
        transmission, {11, 2}, 7);
    ASSERT_EQ(transmissionBuild.code, RenderUploadRequestBuildCode::Built);
    const auto& transmissionPayload = std::get<MaterialUploadPayload>(
        transmissionBuild.request->GetPayload());
    EXPECT_NE(transmissionPayload.staticDescriptor.featureMask &
                  RVX_MATERIAL_FEATURE_TRANSMISSION,
              0u);
    EXPECT_NE(transmissionPayload.staticDescriptor.featureMask &
                  RVX_MATERIAL_FEATURE_VOLUME,
              0u);
    ASSERT_EQ(transmissionPayload.textureBindings.size(), 2u);
    EXPECT_EQ(transmissionPayload.textureBindings[0].slot,
              MaterialUploadTextureSlot::Transmission);
    EXPECT_EQ(transmissionPayload.textureBindings[1].slot,
              MaterialUploadTextureSlot::Thickness);

    MaterialResource toon;
    toon.SetId(230);
    MaterialDefinition toonDefinition;
    toonDefinition.descriptor.shadingModel = MaterialShadingModel::ToonLit;
    toonDefinition.descriptor.programFamily = std::string(
        GetMaterialProgramFamily(MaterialShadingModel::ToonLit));
    toonDefinition.textureSlots = {
        MaterialTextureSlotDefinition{MaterialTextureSlot::ToonRamp}};
    toonDefinition.parameters.textureFlags =
        1u << static_cast<uint32>(MaterialTextureSlot::ToonRamp);
    toonDefinition.descriptor.featureMask = GetMaterialFeatureMaskV2(
        toonDefinition.parameters, toonDefinition.textureSlots);
    ASSERT_TRUE(toon.SetMaterialDefinition(toonDefinition));
    ASSERT_TRUE(bindTexture(toon, "toon_ramp", 231));
    const RenderUploadRequestBuildResult toonBuild = buildMaterial(
        toon, {12, 2}, 8);
    ASSERT_EQ(toonBuild.code, RenderUploadRequestBuildCode::Built);
    const auto& toonPayload =
        std::get<MaterialUploadPayload>(toonBuild.request->GetPayload());
    ASSERT_EQ(toonPayload.textureBindings.size(), 1u);
    EXPECT_EQ(toonPayload.textureBindings[0].slot,
              MaterialUploadTextureSlot::ToonRamp);
}

TEST(ResourceRuntimePolicyValidation, RenderUploadBuilderDescribesCubemapMipStorageExactly)
{
    TextureResource texture;
    texture.SetId(203);
    TextureMetadata metadata;
    metadata.width = 2;
    metadata.height = 2;
    metadata.mipLevels = 2;
    metadata.arrayLayers = 6;
    metadata.format = TextureFormat::RGBA8;
    metadata.isCubemap = true;
    texture.SetData(std::vector<uint8>(120, 11), metadata);

    const RenderUploadRequestBuildResult build =
        RenderUploadRequestBuilder::Build(texture, {9, 1}, 4, {});
    ASSERT_EQ(build.code, RenderUploadRequestBuildCode::Built);
    const auto& payload =
        std::get<TextureUploadPayload>(build.request->GetPayload());
    ASSERT_EQ(payload.subresources.size(), 12U);
    EXPECT_EQ(payload.subresources[0].mipLevel, 0U);
    EXPECT_EQ(payload.subresources[0].arrayLayer, 0U);
    EXPECT_EQ(payload.subresources[5].bytes.offset, 80U);
    EXPECT_EQ(payload.subresources[6].mipLevel, 1U);
    EXPECT_EQ(payload.subresources[6].arrayLayer, 0U);
    EXPECT_EQ(payload.subresources[6].bytes.offset, 96U);
    EXPECT_EQ(payload.subresources[11].bytes.offset, 116U);
    EXPECT_EQ(payload.subresources[11].rowPitch, 4U);
    EXPECT_EQ(payload.subresources[11].slicePitch, 4U);
}

TEST(ResourceRuntimePolicyValidation, ResourceLifecycleEventsDrainOnlyFromUpdatePump)
{
    const fs::path root = MakeTempDirectory("LifecyclePump");
    WriteTextFile(root / "textures" / "event.png", "placeholder");
    ResourceManagerTestGuard guard(MakeRenderResourceTestConfig(root));
    auto& manager = guard.GetManager();
    ASSERT_TRUE(guard.AddLoader(std::make_unique<RenderTextureLoader>()));

    const std::thread::id pumpThread = std::this_thread::get_id();
    std::vector<ResourceLifecycleEventType> events;
    manager.SetLifecycleEventCallback(
        [&](const ResourceLifecycleEvent& event)
        {
            EXPECT_EQ(std::this_thread::get_id(), pumpThread);
            events.push_back(event.type);
        });

    ResourceHandle<TextureResource> handle =
        manager.Load<TextureResource>("source://textures/event.png");
    ASSERT_TRUE(handle.IsValid());
    EXPECT_TRUE(events.empty());
    manager.ProcessCompletedLoads();
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events.front(), ResourceLifecycleEventType::Ready);

    manager.Unload(handle.GetId());
    ASSERT_EQ(events.size(), 1U);
    manager.ProcessCompletedLoads();
    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(events.back(), ResourceLifecycleEventType::BeforeUnload);

    manager.SetLifecycleEventCallback({});
    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation,
     ResourceSubsystemPublishesRuntimeCreatedTextureThroughGateway)
{
    const fs::path root = MakeTempDirectory("RuntimeCreatedPublication");
    FakeResourceGateway gateway;
    ResourceSubsystem subsystem;
    subsystem.SetRenderResourceGateway(&gateway);
    subsystem.Initialize(MakeRenderResourceTestConfig(root), {});

    auto* texture = new TextureResource();
    texture->SetId(301);
    TextureMetadata metadata;
    metadata.width = 1;
    metadata.height = 1;
    metadata.format = TextureFormat::RGBA8;
    texture->SetData(std::vector<uint8>{10, 20, 30, 255}, metadata);
    ResourceHandle<TextureResource> textureHandle(texture);

    EXPECT_TRUE(subsystem.PublishRenderResource(textureHandle));
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.reserveAttempts, 1U);
    EXPECT_EQ(gateway.enqueueAttempts, 1U);
    EXPECT_EQ(gateway.acceptedCount, 1U);

    const AssetId id{textureHandle.GetId()};
    const RenderResourceResolveResult resolved =
        subsystem.ResolveRenderResource(id, RenderResourceKind::Texture);
    ASSERT_EQ(resolved.code, RenderResourceResolveCode::Resolved);
    EXPECT_FALSE(subsystem.ResolveAvailableRenderHandle(id, RenderResourceKind::Texture).IsValid());
    gateway.PublishTerminal(resolved.handle,
                            RenderResourcePublicState::GPUReady);
    subsystem.DrainTerminalRenderRequests();
    EXPECT_EQ(subsystem.ResolveAvailableRenderHandle(id, RenderResourceKind::Texture), resolved.handle);
    EXPECT_FALSE(subsystem.ResolveAvailableRenderHandle(id, RenderResourceKind::Mesh).IsValid());
    EXPECT_FALSE(subsystem.ResolveAvailableRenderHandle({}, RenderResourceKind::Texture).IsValid());
    EXPECT_FALSE(subsystem.ResolveAvailableRenderHandle(AssetId{302}, RenderResourceKind::Texture).IsValid());
    subsystem.BeginRenderShutdown();
    subsystem.Deinitialize();

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation,
     ResourcePublicationViewQueriesExactGenerationWithoutMutation)
{
    const fs::path root = MakeTempDirectory("PublicationView");
    FakeResourceGateway gateway;
    ResourceSubsystem subsystem;
    subsystem.SetRenderResourceGateway(&gateway);
    subsystem.Initialize(MakeRenderResourceTestConfig(root), {});

    auto* texture = new TextureResource();
    texture->SetId(302);
    TextureMetadata metadata;
    metadata.width = 1;
    metadata.height = 1;
    metadata.format = TextureFormat::RGBA8;
    texture->SetData(std::vector<uint8>{11, 22, 33, 255}, metadata);
    ResourceHandle<TextureResource> textureHandle(texture);

    ASSERT_TRUE(subsystem.PublishRenderResource(textureHandle));
    subsystem.Tick(0.0f);

    const IResourcePublicationView& publications = subsystem;
    const uint32 reservesBeforeQueries = gateway.reserveAttempts;
    const uint32 enqueuesBeforeQueries = gateway.enqueueAttempts;
    const ResourcePublicationQueryResult known =
        publications.QueryResourcePublication(textureHandle.GetId(),
                                               ResourceType::Texture);
    ASSERT_EQ(known.code, ResourcePublicationQueryCode::Resolved);
    EXPECT_TRUE(known.IsResolved());
    EXPECT_EQ(known.resourceId, textureHandle.GetId());
    EXPECT_EQ(known.kind, RenderResourceKind::Texture);
    EXPECT_TRUE(known.handle.IsValid());
    EXPECT_EQ(known.status.code, RenderResourceStatusCode::Current);

    gateway.PublishTerminal(known.handle, RenderResourcePublicState::GPUReady);
    const ResourcePublicationQueryResult refreshed =
        publications.QueryResourcePublication(textureHandle.GetId(),
                                               ResourceType::Texture);
    EXPECT_EQ(refreshed.code, ResourcePublicationQueryCode::Resolved);
    EXPECT_EQ(refreshed.handle, known.handle);
    EXPECT_EQ(refreshed.status.state, RenderResourcePublicState::GPUReady);

    const ResourcePublicationQueryResult kindMismatch =
        publications.QueryResourcePublication(textureHandle.GetId(),
                                               ResourceType::Material);
    EXPECT_EQ(kindMismatch.code, ResourcePublicationQueryCode::KindMismatch);
    EXPECT_EQ(kindMismatch.resourceId, textureHandle.GetId());
    EXPECT_EQ(kindMismatch.kind, RenderResourceKind::Material);
    EXPECT_FALSE(kindMismatch.handle.IsValid());

    const ResourcePublicationQueryResult missing =
        publications.QueryResourcePublication(999999, ResourceType::Texture);
    EXPECT_EQ(missing.code, ResourcePublicationQueryCode::NotFound);
    EXPECT_EQ(missing.resourceId, 999999U);
    EXPECT_EQ(missing.kind, RenderResourceKind::Texture);

    const ResourcePublicationQueryResult unsupported =
        publications.QueryResourcePublication(textureHandle.GetId(),
                                               ResourceType::Model);
    EXPECT_EQ(unsupported.code,
              ResourcePublicationQueryCode::UnsupportedResourceType);
    EXPECT_EQ(unsupported.resourceId, textureHandle.GetId());
    EXPECT_EQ(unsupported.kind, RenderResourceKind::Invalid);
    EXPECT_FALSE(unsupported.handle.IsValid());

    ResourcePublicationQueryResult workerResult;
    std::thread worker(
        [&]
        {
            workerResult = publications.QueryResourcePublication(
                textureHandle.GetId(), ResourceType::Texture);
        });
    worker.join();
    EXPECT_EQ(workerResult.code, ResourcePublicationQueryCode::WrongThread);
    EXPECT_EQ(workerResult.resourceId, textureHandle.GetId());
    EXPECT_EQ(workerResult.kind, RenderResourceKind::Texture);

    EXPECT_EQ(gateway.reserveAttempts, reservesBeforeQueries);
    EXPECT_EQ(gateway.enqueueAttempts, enqueuesBeforeQueries);
    EXPECT_EQ(subsystem.GetRenderResourceStats().wrongThreadMutations, 0U);

    gateway.statuses.erase(known.handle);
    const ResourcePublicationQueryResult stale =
        publications.QueryResourcePublication(textureHandle.GetId(),
                                               ResourceType::Texture);
    EXPECT_EQ(stale.code, ResourcePublicationQueryCode::StaleGeneration);
    EXPECT_EQ(stale.resourceId, textureHandle.GetId());
    EXPECT_EQ(stale.kind, RenderResourceKind::Texture);
    EXPECT_EQ(stale.handle, known.handle);
    EXPECT_EQ(stale.status.code, RenderResourceStatusCode::StaleGeneration);

    std::atomic_bool keepQuerying{true};
    std::atomic_bool lifecycleQueryContractHeld{true};
    std::thread teardownObserver(
        [&]
        {
            while (keepQuerying.load(std::memory_order_acquire))
            {
                const ResourcePublicationQueryResult observation =
                    publications.QueryResourcePublication(
                        textureHandle.GetId(), ResourceType::Texture);
                if (observation.code !=
                        ResourcePublicationQueryCode::WrongThread &&
                    observation.code !=
                        ResourcePublicationQueryCode::NotInitialized)
                {
                    lifecycleQueryContractHeld.store(
                        false, std::memory_order_release);
                    break;
                }
            }
        });

    subsystem.DrainTerminalRenderRequests();
    subsystem.BeginRenderShutdown();
    subsystem.Deinitialize();
    keepQuerying.store(false, std::memory_order_release);
    teardownObserver.join();
    EXPECT_TRUE(lifecycleQueryContractHeld.load(std::memory_order_acquire));
    EXPECT_EQ(publications.QueryResourcePublication(
                  textureHandle.GetId(), ResourceType::Texture).code,
              ResourcePublicationQueryCode::NotInitialized);

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation,
     ResourceSubsystemReplacesInPlaceAndCoalescesLatestRevision)
{
    const fs::path root = MakeTempDirectory("RuntimeReplacement");
    FakeResourceGateway gateway;
    ResourceSubsystem subsystem;
    subsystem.SetRenderResourceGateway(&gateway);
    subsystem.Initialize(MakeRenderResourceTestConfig(root), {});

    auto* texture = new TextureResource();
    texture->SetId(305);
    TextureMetadata metadata;
    metadata.width = 1;
    metadata.height = 1;
    metadata.format = TextureFormat::RGBA8;
    texture->SetData(std::vector<uint8>{1, 1, 1, 255}, metadata);
    ResourceHandle<TextureResource> textureHandle(texture);

    ASSERT_TRUE(subsystem.PublishRenderResource(textureHandle));
    subsystem.Tick(0.0f);
    const RenderResourceResolveResult resolved =
        subsystem.ResolveRenderResource(AssetId{textureHandle.GetId()},
                                        RenderResourceKind::Texture);
    ASSERT_EQ(resolved.code, RenderResourceResolveCode::Resolved);
    const auto createRequest =
        gateway.GetAcceptedRequest(resolved.handle).lock();
    ASSERT_NE(createRequest, nullptr);
    EXPECT_EQ(createRequest->GetOperation(),
              RenderResourceContentOperation::Create);
    const uint64 createRevision = createRequest->GetSourceRevision();
    ASSERT_NE(createRevision, 0U);
    gateway.PublishTerminal(resolved.handle,
                            RenderResourcePublicState::GPUReady);
    subsystem.Tick(0.0f);

    texture->SetData(std::vector<uint8>{2, 2, 2, 255}, metadata);
    ASSERT_TRUE(subsystem.PublishRenderResource(
        textureHandle,
        RenderResourceContentOperation::Replace));
    subsystem.Tick(0.0f);
    const auto firstReplacement =
        gateway.GetAcceptedRequest(resolved.handle).lock();
    ASSERT_NE(firstReplacement, nullptr);
    EXPECT_EQ(firstReplacement->GetOperation(),
              RenderResourceContentOperation::Replace);
    EXPECT_GT(firstReplacement->GetSourceRevision(), createRevision);
    const auto& firstPayload =
        std::get<TextureUploadPayload>(firstReplacement->GetPayload());
    EXPECT_EQ(GetUploadPayloadBytes(firstPayload).front(), 2U);
    EXPECT_EQ(gateway.QueryResourceStatus(resolved.handle).state,
              RenderResourcePublicState::GPUReady);
    EXPECT_EQ(gateway.QueryResourceStatus(resolved.handle).replacementState,
              RenderResourceReplacementState::Queued);

    texture->SetData(std::vector<uint8>{3, 3, 3, 255}, metadata);
    ASSERT_TRUE(subsystem.PublishRenderResource(
        textureHandle,
        RenderResourceContentOperation::Replace));
    subsystem.Tick(0.0f);
    texture->SetData(std::vector<uint8>{4, 4, 4, 255}, metadata);
    ASSERT_TRUE(subsystem.PublishRenderResource(
        textureHandle,
        RenderResourceContentOperation::Replace));
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.acceptedCount, 2U);

    gateway.PublishTerminal(resolved.handle,
                            RenderResourcePublicState::GPUReady);
    subsystem.Tick(0.0f);
    const auto latestReplacement =
        gateway.GetAcceptedRequest(resolved.handle).lock();
    ASSERT_NE(latestReplacement, nullptr);
    EXPECT_EQ(latestReplacement->GetOperation(),
              RenderResourceContentOperation::Replace);
    EXPECT_GT(latestReplacement->GetSourceRevision(),
              firstReplacement->GetSourceRevision());
    const auto& latestPayload =
        std::get<TextureUploadPayload>(latestReplacement->GetPayload());
    EXPECT_EQ(GetUploadPayloadBytes(latestPayload).front(), 4U);

    gateway.PublishTerminal(resolved.handle,
                            RenderResourcePublicState::GPUReady,
                            RenderResourceFailureCode::RuntimeFailure);
    subsystem.Tick(0.0f);
    const RenderResourceResolveResult afterFailure =
        subsystem.ResolveRenderResource(AssetId{textureHandle.GetId()},
                                        RenderResourceKind::Texture);
    EXPECT_EQ(afterFailure.code, RenderResourceResolveCode::Resolved);
    EXPECT_EQ(afterFailure.handle, resolved.handle);
    EXPECT_EQ(afterFailure.status.state,
              RenderResourcePublicState::GPUReady);
    EXPECT_EQ(afterFailure.status.failure,
              RenderResourceFailureCode::RuntimeFailure);
    EXPECT_EQ(gateway.releaseAttempts, 0U);
    EXPECT_EQ(subsystem.GetRenderResourceStats().replacementsCoalesced, 1U);

    subsystem.BeginRenderShutdown();
    subsystem.Deinitialize();
    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation,
     ResourceSubsystemPublishesCompositeModelDependenciesRecursively)
{
    const fs::path root = MakeTempDirectory("CompositePublication");
    FakeResourceGateway gateway;
    ResourceSubsystem subsystem;
    subsystem.SetRenderResourceGateway(&gateway);
    subsystem.Initialize(MakeRenderResourceTestConfig(root), {});

    auto* texture = new TextureResource();
    texture->SetId(311);
    TextureMetadata textureMetadata;
    textureMetadata.width = 1;
    textureMetadata.height = 1;
    textureMetadata.format = TextureFormat::RGBA8;
    texture->SetData(std::vector<uint8>{255, 255, 255, 255},
                     textureMetadata);
    ResourceHandle<TextureResource> textureHandle(texture);

    auto* material = new MaterialResource();
    material->SetId(312);
    material->SetMaterialData(
        std::make_shared<Material>("CompositeMaterial"));
    material->SetTexture("albedo", textureHandle);
    ResourceHandle<MaterialResource> materialHandle(material);

    auto* mesh = new MeshResource();
    mesh->SetId(313);
    auto meshData = std::make_shared<Mesh>();
    meshData->SetPositions({{-1.0f, 0.0f, 0.0f},
                            {1.0f, 0.0f, 0.0f},
                            {0.0f, 1.0f, 0.0f}});
    meshData->SetNormals(std::vector<Vec3>(3, Vec3{0.0f, 0.0f, 1.0f}));
    meshData->SetUVs({{0.0f, 0.0f}, {1.0f, 0.0f}, {0.5f, 1.0f}});
    meshData->SetIndices(std::vector<uint16>{0, 1, 2});
    meshData->SetBoundingBox({-1.0f, 0.0f, 0.0f},
                             {1.0f, 1.0f, 0.0f});
    mesh->SetMesh(meshData);
    ResourceHandle<MeshResource> meshHandle(mesh);

    auto* model = new ModelResource();
    model->SetId(314);
    model->AddMesh(meshHandle);
    model->AddMaterial(materialHandle);
    ResourceHandle<ModelResource> modelHandle(model);

    ResourceManager& manager = subsystem.GetManager();
    manager.GetCache().Store(texture);
    manager.GetCache().Store(material);
    manager.GetCache().Store(mesh);

    EXPECT_TRUE(subsystem.PublishRenderResource(modelHandle));
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.reserveAttempts, 3U);
    EXPECT_EQ(gateway.enqueueAttempts, 2U);
    EXPECT_EQ(gateway.acceptedCount, 2U);

    const RenderResourceResolveResult textureResolved =
        subsystem.ResolveRenderResource(AssetId{textureHandle.GetId()},
                                        RenderResourceKind::Texture);
    const RenderResourceResolveResult materialResolved =
        subsystem.ResolveRenderResource(AssetId{materialHandle.GetId()},
                                        RenderResourceKind::Material);
    const RenderResourceResolveResult meshResolved =
        subsystem.ResolveRenderResource(AssetId{meshHandle.GetId()},
                                        RenderResourceKind::Mesh);
    ASSERT_EQ(textureResolved.code, RenderResourceResolveCode::Resolved);
    ASSERT_EQ(materialResolved.code, RenderResourceResolveCode::Resolved);
    ASSERT_EQ(meshResolved.code, RenderResourceResolveCode::Resolved);

    EXPECT_TRUE(gateway.GetAcceptedRequest(materialResolved.handle).expired());
    gateway.PublishTerminal(textureResolved.handle,
                            RenderResourcePublicState::GPUReady);
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.enqueueAttempts, 3U);
    EXPECT_EQ(gateway.acceptedCount, 3U);

    const auto materialRequest =
        gateway.GetAcceptedRequest(materialResolved.handle).lock();
    ASSERT_NE(materialRequest, nullptr);
    EXPECT_EQ(materialRequest->GetDependencies(),
              std::vector<RenderResourceHandle>{textureResolved.handle});

    gateway.PublishTerminal(materialResolved.handle,
                            RenderResourcePublicState::GPUReady);
    gateway.PublishTerminal(meshResolved.handle,
                            RenderResourcePublicState::GPUReady);
    subsystem.DrainTerminalRenderRequests();

    // Re-publish the same model while just its material and texture retire.
    // Even a lagging GPUReady status cannot satisfy the new material.
    ResourceClosureRetirementOutcome outcome;
    outcome.rootAssetId = AssetId{modelHandle.GetId()};
    outcome.closureGeneration = 1;
    outcome.reason = ResourceClosureRetirementReason::SceneTeardown;
    outcome.removedResourceIds = {materialHandle.GetId(), textureHandle.GetId()};
    ASSERT_TRUE(subsystem.SubmitClosureRetirement(outcome).IsAccepted());
    gateway.PublishTerminal(textureResolved.handle, RenderResourcePublicState::GPUReady);
    EXPECT_TRUE(subsystem.PublishRenderResource(modelHandle));
    subsystem.Tick(0.0f);
    EXPECT_FALSE(subsystem.ResolveAvailableRenderHandle(
        AssetId{textureHandle.GetId()}, RenderResourceKind::Texture).IsValid());
    EXPECT_EQ(gateway.acceptedCount, 3U);
    gateway.PublishTerminal(materialResolved.handle, RenderResourcePublicState::Released);
    gateway.PublishTerminal(textureResolved.handle, RenderResourcePublicState::Released);
    subsystem.Tick(0.0f);
    const auto nextTexture = subsystem.ResolveRenderResource(
        AssetId{textureHandle.GetId()}, RenderResourceKind::Texture);
    const auto nextMaterial = subsystem.ResolveRenderResource(
        AssetId{materialHandle.GetId()}, RenderResourceKind::Material);
    ASSERT_TRUE(nextTexture.handle.IsValid() && nextMaterial.handle.IsValid());
    EXPECT_NE(nextTexture.handle, textureResolved.handle);
    EXPECT_NE(nextMaterial.handle, materialResolved.handle);
    EXPECT_EQ(gateway.acceptedCount, 4U);
    EXPECT_TRUE(gateway.GetAcceptedRequest(nextMaterial.handle).expired());
    gateway.PublishTerminal(nextTexture.handle, RenderResourcePublicState::GPUReady);
    subsystem.Tick(0.0f);
    const auto rebuilt = gateway.GetAcceptedRequest(nextMaterial.handle).lock();
    ASSERT_TRUE(rebuilt);
    EXPECT_EQ(rebuilt->GetDependencies(),
              std::vector<RenderResourceHandle>{nextTexture.handle});
    EXPECT_EQ(gateway.acceptedCount, 5U);
    gateway.PublishTerminal(nextMaterial.handle, RenderResourcePublicState::GPUReady);
    subsystem.DrainTerminalRenderRequests();
    subsystem.BeginRenderShutdown();
    subsystem.Deinitialize();

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation,
     MaterialReplaceDoesNotReplaceItsTextureDependencies)
{
    const fs::path root = MakeTempDirectory("MaterialRootOnlyReplacement");
    FakeResourceGateway gateway;
    ResourceSubsystem subsystem;
    subsystem.SetRenderResourceGateway(&gateway);
    subsystem.Initialize(MakeRenderResourceTestConfig(root), {});

    auto* texture = new TextureResource();
    texture->SetId(321);
    TextureMetadata textureMetadata;
    textureMetadata.width = 1;
    textureMetadata.height = 1;
    textureMetadata.format = TextureFormat::RGBA8;
    texture->SetData(std::vector<uint8>{255, 255, 255, 255},
                     textureMetadata);
    ResourceHandle<TextureResource> textureHandle(texture);

    auto* material = new MaterialResource();
    material->SetId(322);
    ASSERT_TRUE(material->SetMaterialData(
        std::make_shared<Material>("InitialMaterial")));
    ASSERT_TRUE(material->SetTexture("albedo", textureHandle));
    ResourceHandle<MaterialResource> materialHandle(material);

    subsystem.GetManager().GetCache().Store(texture);
    ASSERT_TRUE(subsystem.PublishRenderResource(materialHandle));
    subsystem.Tick(0.0f);

    const RenderResourceResolveResult textureResolved =
        subsystem.ResolveRenderResource(AssetId{textureHandle.GetId()},
                                        RenderResourceKind::Texture);
    const RenderResourceResolveResult materialResolved =
        subsystem.ResolveRenderResource(AssetId{materialHandle.GetId()},
                                        RenderResourceKind::Material);
    ASSERT_EQ(textureResolved.code, RenderResourceResolveCode::Resolved);
    ASSERT_EQ(materialResolved.code, RenderResourceResolveCode::Resolved);
    ASSERT_EQ(gateway.acceptedCount, 1U);

    gateway.PublishTerminal(textureResolved.handle,
                            RenderResourcePublicState::GPUReady);
    subsystem.Tick(0.0f);
    ASSERT_EQ(gateway.acceptedCount, 2U);
    gateway.PublishTerminal(materialResolved.handle,
                            RenderResourcePublicState::GPUReady);
    subsystem.Tick(0.0f);

    const uint64 acceptedBeforeReplace = gateway.acceptedCount;
    const uint64 enqueueBeforeReplace = gateway.enqueueAttempts;
    ASSERT_TRUE(material->SetMaterialData(
        std::make_shared<Material>("UpdatedMaterial")));
    ASSERT_TRUE(subsystem.PublishRenderResource(
        materialHandle,
        RenderResourceContentOperation::Replace));
    subsystem.Tick(0.0f);

    EXPECT_EQ(gateway.acceptedCount, acceptedBeforeReplace + 1U);
    EXPECT_EQ(gateway.enqueueAttempts, enqueueBeforeReplace + 1U);
    const auto replacement =
        gateway.GetAcceptedRequest(materialResolved.handle).lock();
    ASSERT_NE(replacement, nullptr);
    EXPECT_EQ(replacement->GetOperation(),
              RenderResourceContentOperation::Replace);

    gateway.PublishTerminal(materialResolved.handle,
                            RenderResourcePublicState::GPUReady);
    subsystem.Tick(0.0f);
    subsystem.BeginRenderShutdown();
    subsystem.Deinitialize();

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, ResourceSubsystemRetriesPressureAndEnqueuesGenerationOnce)
{
    const fs::path root = MakeTempDirectory("UploadRetry");
    WriteTextFile(root / "textures" / "retry.png", "placeholder");

    FakeResourceGateway gateway;
    gateway.pressureCount = 1;
    gateway.pressureCode = RenderUploadEnqueueCode::QueueFullByCount;
    ResourceSubsystem subsystem;
    subsystem.SetRenderResourceGateway(&gateway);
    subsystem.Initialize(
        MakeRenderResourceTestConfig(root),
        MakeLoaderDependencies<RenderTextureLoader>());

    ResourceHandle<TextureResource> resource =
        subsystem.Load<TextureResource>("source://textures/retry.png");
    ASSERT_TRUE(resource.IsValid());
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.enqueueAttempts, 1U);
    EXPECT_EQ(gateway.acceptedCount, 0U);
    EXPECT_EQ(subsystem.GetRenderResourceStats().pendingUploadCount, 1U);

    gateway.pressureCount = 1;
    gateway.pressureCode = RenderUploadEnqueueCode::QueueFullByBytes;
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.enqueueAttempts, 2U);
    EXPECT_EQ(gateway.acceptedCount, 0U);
    EXPECT_EQ(subsystem.GetRenderResourceStats().pendingUploadCount, 1U);

    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.enqueueAttempts, 3U);
    EXPECT_EQ(gateway.acceptedCount, 1U);
    const RenderResourceResolveResult resolved = subsystem.ResolveRenderResource(
        AssetId{resource.GetId()}, RenderResourceKind::Texture);
    ASSERT_EQ(resolved.code, RenderResourceResolveCode::Resolved);
    ASSERT_TRUE(resolved.handle.IsValid());
    std::weak_ptr<const ResourceUploadRequest> weak =
        gateway.GetAcceptedRequest(resolved.handle);
    ASSERT_FALSE(weak.expired());

    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.enqueueAttempts, 3U);
    gateway.PublishTerminal(resolved.handle,
                            RenderResourcePublicState::GPUReady);
    EXPECT_FALSE(weak.expired());
    subsystem.DrainTerminalRenderRequests();
    EXPECT_TRUE(weak.expired());

    subsystem.BeginRenderShutdown();
    subsystem.Deinitialize();
    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation,
     SceneClosureReleaseConsumesLeasesAndCapturesRenderHandlesBeforeCpuUnload)
{
    const fs::path root = MakeTempDirectory("SceneClosureRetirement");
    WriteTextFile(root / "textures" / "closure.png", "placeholder");

    FakeResourceGateway gateway;
    ResourceSubsystem subsystem;
    subsystem.SetRenderResourceGateway(&gateway);
    subsystem.Initialize(
        MakeRenderResourceTestConfig(root),
        MakeLoaderDependencies<PreparedRenderTextureLoader>());

    const ResourceHandle<TextureResource> resource =
        subsystem.Load<TextureResource>("source://textures/closure.png");
    ASSERT_TRUE(resource);
    subsystem.Tick(0.0f);
    const RenderResourceResolveResult resolved = subsystem.ResolveRenderResource(
        AssetId{resource.GetId()}, RenderResourceKind::Texture);
    ASSERT_EQ(resolved.code, RenderResourceResolveCode::Resolved);
    gateway.PublishTerminal(resolved.handle, RenderResourcePublicState::GPUReady);
    subsystem.DrainTerminalRenderRequests();

    const std::optional<AssetKey> assetKey =
        subsystem.GetManager().FindPublishedAssetKey(resource.GetId());
    ASSERT_TRUE(assetKey.has_value());
    AssetResidencyLease first =
        subsystem.GetManager().AcquireAssetResidencyLease(*assetKey);
    AssetResidencyLease second =
        subsystem.GetManager().AcquireAssetResidencyLease(*assetKey);
    ASSERT_TRUE(first.IsValid());
    ASSERT_TRUE(second.IsValid());

    const ResourceSceneClosureReleaseBeginResult shared =
        subsystem.BeginSceneAssetClosureRelease(std::move(first));
    ASSERT_TRUE(shared.IsAccepted());
    EXPECT_EQ(shared.receipt.state,
              ResourceSceneClosureReleaseState::CompletedShared);
    EXPECT_EQ(gateway.releaseAttempts, 0U);

    const ResourceSceneClosureReleaseBeginResult final =
        subsystem.BeginSceneAssetClosureRelease(std::move(second));
    ASSERT_TRUE(final.IsAccepted());
    EXPECT_EQ(final.receipt.state, ResourceSceneClosureReleaseState::Queued);
    EXPECT_TRUE(final.receipt.rootAssetId.IsValid());
    EXPECT_NE(final.receipt.closureGeneration, 0U);

    // The manager's pre-commit admission captures `resolved.handle` while
    // it still exists in ResourceSubsystem's tracked map. The legacy
    // BeforeUnload event then observes the closure token and must not issue a
    // second RequestRelease.
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.releaseAttempts, 1U);
    EXPECT_FALSE(subsystem.GetManager().GetCache().Contains(resource.GetId()));
    const std::optional<ResourceSceneClosureReleaseReceipt> awaiting =
        subsystem.QuerySceneAssetClosureRelease(final.receipt.token);
    ASSERT_TRUE(awaiting.has_value());
    EXPECT_EQ(awaiting->state,
              ResourceSceneClosureReleaseState::AwaitingGpuLastUse);
    EXPECT_EQ(awaiting->renderRetirementToken.generation,
              final.receipt.closureGeneration);

    gateway.PublishTerminal(resolved.handle, RenderResourcePublicState::Released);
    subsystem.DrainTerminalRenderRequests();
    const std::optional<ResourceSceneClosureReleaseReceipt> completed =
        subsystem.QuerySceneAssetClosureRelease(final.receipt.token);
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(completed->state, ResourceSceneClosureReleaseState::Completed);
    EXPECT_EQ(subsystem.ResolveRenderResource(AssetId{resource.GetId()},
                                              RenderResourceKind::Texture).code,
              RenderResourceResolveCode::NotFound);

    EXPECT_EQ(subsystem.AcknowledgeSceneAssetClosureRelease(
                  shared.receipt.token).code,
              ResourceSceneClosureReleaseAcknowledgeCode::Acknowledged);
    EXPECT_EQ(subsystem.AcknowledgeSceneAssetClosureRelease(
                  final.receipt.token).code,
              ResourceSceneClosureReleaseAcknowledgeCode::Acknowledged);

    subsystem.BeginRenderShutdown();
    subsystem.Deinitialize();
    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation,
     SyncAndAsyncCacheReacquireSettleQueuedSceneClosure)
{
    for (const bool async : {false, true})
    {
        SCOPED_TRACE(async ? "RequestAsync" : "Load");
        const fs::path root = MakeTempDirectory(
            async ? "AsyncSceneReacquire" : "SyncSceneReacquire");
        WriteTextFile(root / "textures" / "closure.png", "placeholder");
        constexpr const char* path = "source://textures/closure.png";
        FakeResourceGateway gateway;
        ResourceSubsystem subsystem;
        subsystem.SetRenderResourceGateway(&gateway);
        subsystem.Initialize(MakeRenderResourceTestConfig(root),
                             MakeLoaderDependencies<PreparedRenderTextureLoader>());
        ResourceManager& manager = subsystem.GetManager();
        const auto resource = subsystem.Load<TextureResource>(path);
        ASSERT_TRUE(resource);
        subsystem.Tick(0.0f);
        const auto resolved = subsystem.ResolveRenderResource(
            AssetId{resource.GetId()}, RenderResourceKind::Texture);
        ASSERT_EQ(resolved.code, RenderResourceResolveCode::Resolved);
        gateway.PublishTerminal(resolved.handle, RenderResourcePublicState::GPUReady);
        subsystem.DrainTerminalRenderRequests();

        const auto key = manager.FindPublishedAssetKey(resource.GetId());
        ASSERT_TRUE(key.has_value());
        const auto old = subsystem.BeginSceneAssetClosureRelease(
            manager.AcquireAssetResidencyLease(*key));
        ASSERT_TRUE(old.IsAccepted());
        ASSERT_EQ(old.receipt.state, ResourceSceneClosureReleaseState::Queued);

        const auto hit = async ? subsystem.RequestAsync<TextureResource>(path).TryGet()
                               : subsystem.Load<TextureResource>(path);
        ASSERT_EQ(hit.Get(), resource.Get());
        // Supersede a second generation before the owner pumps either one.
        const auto middle = subsystem.BeginSceneAssetClosureRelease(
            manager.AcquireAssetResidencyLease(*key));
        ASSERT_TRUE(middle.IsAccepted());
        ASSERT_EQ(middle.receipt.state, ResourceSceneClosureReleaseState::Queued);
        EXPECT_NE(middle.receipt.closureGeneration, old.receipt.closureGeneration);
        ASSERT_EQ(subsystem.Load<TextureResource>(path).Get(), resource.Get());
        auto successor = manager.AcquireAssetResidencyLease(*key);
        ASSERT_TRUE(successor.IsValid());
        subsystem.Tick(0.0f);
        EXPECT_TRUE(successor.IsValid());
        EXPECT_EQ(gateway.releaseAttempts, 0U);
        const auto shared = subsystem.QuerySceneAssetClosureRelease(old.receipt.token);
        ASSERT_TRUE(shared.has_value());
        EXPECT_EQ(shared->state, ResourceSceneClosureReleaseState::CompletedShared);
        EXPECT_EQ(shared->closureGeneration, old.receipt.closureGeneration);
        EXPECT_FALSE(shared->renderRetirementToken.IsValid());
        const auto second = subsystem.QuerySceneAssetClosureRelease(middle.receipt.token);
        ASSERT_TRUE(second.has_value());
        EXPECT_EQ(second->state, ResourceSceneClosureReleaseState::CompletedShared);
        EXPECT_EQ(second->closureGeneration, middle.receipt.closureGeneration);
        EXPECT_FALSE(second->renderRetirementToken.IsValid());
        const auto middleAck = subsystem.AcknowledgeSceneAssetClosureRelease(
            middle.receipt.token);
        EXPECT_EQ(middleAck.code, ResourceSceneClosureReleaseAcknowledgeCode::Acknowledged);

        const auto next = subsystem.BeginSceneAssetClosureRelease(std::move(successor));
        ASSERT_TRUE(next.IsAccepted());
        EXPECT_EQ(next.receipt.state, ResourceSceneClosureReleaseState::Queued);
        EXPECT_NE(next.receipt.closureGeneration, old.receipt.closureGeneration);
        EXPECT_NE(next.receipt.closureGeneration, middle.receipt.closureGeneration);
        subsystem.Tick(0.0f);
        EXPECT_EQ(gateway.releaseAttempts, 1U);
        gateway.PublishTerminal(resolved.handle, RenderResourcePublicState::Released);
        subsystem.DrainTerminalRenderRequests();
        const auto completed = subsystem.QuerySceneAssetClosureRelease(next.receipt.token);
        ASSERT_TRUE(completed.has_value());
        EXPECT_EQ(completed->state, ResourceSceneClosureReleaseState::Completed);
        EXPECT_EQ(completed->renderRetirementToken.generation, next.receipt.closureGeneration);
        EXPECT_EQ(subsystem.AcknowledgeSceneAssetClosureRelease(next.receipt.token).code,
                  ResourceSceneClosureReleaseAcknowledgeCode::Acknowledged);
        const auto oldAck = subsystem.AcknowledgeSceneAssetClosureRelease(old.receipt.token);
        EXPECT_EQ(oldAck.code, ResourceSceneClosureReleaseAcknowledgeCode::Acknowledged);

        subsystem.BeginRenderShutdown();
        if (oldAck.code == ResourceSceneClosureReleaseAcknowledgeCode::Acknowledged &&
            middleAck.code == ResourceSceneClosureReleaseAcknowledgeCode::Acknowledged)
        {
            subsystem.Deinitialize();
        }
        else
        {
            // A stranded Queued receipt would assert in Deinitialize and hide
            // the other cache-hit path. Detach callbacks before fixture teardown.
            manager.SetLifecycleEventCallback({});
            manager.SetClosureRetirementCallback({});
            manager.Shutdown();
        }
        std::error_code removeError;
        fs::remove_all(root, removeError);
    }
}

TEST(ResourceRuntimePolicyValidation,
     CpuOnlySceneClosureCompletesWithoutRenderGateway)
{
    const fs::path root = MakeTempDirectory("CpuOnlySceneClosure");
    WriteTextFile(root / "textures" / "cpu-only.png", "placeholder");

    ResourceSubsystem subsystem;
    subsystem.Initialize(
        MakeRenderResourceTestConfig(root),
        MakeLoaderDependencies<PreparedRenderTextureLoader>());

    const ResourceHandle<TextureResource> resource =
        subsystem.Load<TextureResource>("source://textures/cpu-only.png");
    ASSERT_TRUE(resource);
    const std::optional<AssetKey> assetKey =
        subsystem.GetManager().FindPublishedAssetKey(resource.GetId());
    ASSERT_TRUE(assetKey.has_value());
    AssetResidencyLease lease =
        subsystem.GetManager().AcquireAssetResidencyLease(*assetKey);
    ASSERT_TRUE(lease.IsValid());

    const ResourceSceneClosureReleaseBeginResult begin =
        subsystem.BeginSceneAssetClosureRelease(std::move(lease));
    ASSERT_TRUE(begin.IsAccepted());
    EXPECT_EQ(begin.receipt.state, ResourceSceneClosureReleaseState::Queued);

    subsystem.Tick(0.0f);
    const std::optional<ResourceSceneClosureReleaseReceipt> completed =
        subsystem.QuerySceneAssetClosureRelease(begin.receipt.token);
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(completed->state, ResourceSceneClosureReleaseState::Completed);
    EXPECT_TRUE(completed->renderRetirementToken.IsValid());
    const ResourceClosureRetirementPollResult polled =
        subsystem.PollClosureRetirement(completed->renderRetirementToken);
    EXPECT_EQ(polled.code, ResourceClosureRetirementPollCode::Updated);
    EXPECT_EQ(polled.receipt.state,
              ResourceClosureRetirementState::Completed);
    EXPECT_FALSE(subsystem.GetManager().GetCache().Contains(resource.GetId()));
    EXPECT_EQ(subsystem.AcknowledgeSceneAssetClosureRelease(
                  begin.receipt.token).code,
              ResourceSceneClosureReleaseAcknowledgeCode::Acknowledged);

    subsystem.BeginRenderShutdown();
    subsystem.Deinitialize();
    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, AsyncWorkersNeverPublishRenderGatewayOperations)
{
    JobSystem::Get().Shutdown();
    const fs::path root = MakeTempDirectory("WorkerMarshal");
    WriteTextFile(root / "textures" / "worker.png", "placeholder");

    ResourceManagerConfig config = MakeRenderResourceTestConfig(root);
    config.asyncThreadCount = 1;
    FakeResourceGateway gateway;
    ResourceSubsystem subsystem;
    subsystem.SetRenderResourceGateway(&gateway);
    subsystem.Initialize(
        config, MakeLoaderDependencies<RenderTextureLoader>());

    std::future<ResourceHandle<TextureResource>> future =
        subsystem.LoadAsync<TextureResource>("source://textures/worker.png");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (future.wait_for(std::chrono::seconds(0)) != std::future_status::ready &&
           std::chrono::steady_clock::now() < deadline)
    {
        subsystem.GetManager().ProcessCompletedLoads();
        std::this_thread::yield();
    }
    ASSERT_EQ(future.wait_for(std::chrono::seconds(0)),
              std::future_status::ready);
    ResourceHandle<TextureResource> resource = future.get();
    ASSERT_TRUE(resource.IsValid());
    EXPECT_EQ(gateway.reserveAttempts, 0U);
    EXPECT_EQ(gateway.enqueueAttempts, 0U);

    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.reserveAttempts, 1U);
    EXPECT_EQ(gateway.enqueueAttempts, 1U);
    const RenderResourceResolveResult resolved = subsystem.ResolveRenderResource(
        AssetId{resource.GetId()}, RenderResourceKind::Texture);
    ASSERT_EQ(resolved.code, RenderResourceResolveCode::Resolved);
    gateway.PublishTerminal(resolved.handle,
                            RenderResourcePublicState::GPUReady);
    subsystem.DrainTerminalRenderRequests();
    subsystem.BeginRenderShutdown();
    subsystem.Deinitialize();
    JobSystem::Get().Shutdown();

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, ResourceSubsystemRejectsWorkerGatewayMutation)
{
    const fs::path root = MakeTempDirectory("GatewayThreadIdentity");
    FakeResourceGateway updateGateway;
    FakeResourceGateway workerGateway;
    ResourceSubsystem subsystem;
    subsystem.Initialize(
        MakeRenderResourceTestConfig(root),
        MakeLoaderDependencies<RenderTextureLoader>());
    subsystem.SetRenderResourceGateway(&updateGateway);

    std::thread worker(
        [&]
        {
            subsystem.SetRenderResourceGateway(&workerGateway);
        });
    worker.join();

    EXPECT_EQ(subsystem.GetRenderResourceStats().wrongThreadMutations, 1U);
    WriteTextFile(root / "textures" / "owner.png", "placeholder");
    ResourceHandle<TextureResource> resource =
        subsystem.Load<TextureResource>("source://textures/owner.png");
    ASSERT_TRUE(resource.IsValid());
    subsystem.Tick(0.0f);
    EXPECT_EQ(updateGateway.reserveAttempts, 1U);
    EXPECT_EQ(workerGateway.reserveAttempts, 0U);

    const RenderResourceResolveResult resolved = subsystem.ResolveRenderResource(
        AssetId{resource.GetId()}, RenderResourceKind::Texture);
    ASSERT_EQ(resolved.code, RenderResourceResolveCode::Resolved);
    updateGateway.PublishTerminal(resolved.handle,
                                  RenderResourcePublicState::GPUReady);
    subsystem.DrainTerminalRenderRequests();
    subsystem.BeginRenderShutdown();
    subsystem.Deinitialize();

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, ResourceSubsystemReclaimsEveryTerminalRequestOnDrain)
{
    const fs::path root = MakeTempDirectory("TerminalReclaim");
    FakeResourceGateway gateway;
    ResourceSubsystem subsystem;
    subsystem.SetRenderResourceGateway(&gateway);
    subsystem.Initialize(
        MakeRenderResourceTestConfig(root),
        MakeLoaderDependencies<RenderTextureLoader>());

    const RenderResourcePublicState terminalStates[] = {
        RenderResourcePublicState::GPUReady,
        RenderResourcePublicState::Failed,
        RenderResourcePublicState::Released,
        RenderResourcePublicState::Released};
    std::vector<ResourceHandle<TextureResource>> resources;
    for (uint32 index = 0; index < 4; ++index)
    {
        const std::string name = "terminal-" + std::to_string(index) + ".png";
        WriteTextFile(root / "textures" / name, "placeholder");
        ResourceHandle<TextureResource> resource =
            subsystem.Load<TextureResource>("source://textures/" + name);
        ASSERT_TRUE(resource.IsValid());
        subsystem.Tick(0.0f);
        const RenderResourceResolveResult resolved =
            subsystem.ResolveRenderResource(AssetId{resource.GetId()},
                                            RenderResourceKind::Texture);
        ASSERT_EQ(resolved.code, RenderResourceResolveCode::Resolved);
        std::weak_ptr<const ResourceUploadRequest> weak =
            gateway.GetAcceptedRequest(resolved.handle);
        ASSERT_FALSE(weak.expired());

        if (index >= 2)
        {
            subsystem.Unload(resource.GetId());
            subsystem.Tick(0.0f);
        }
        gateway.PublishTerminal(
            resolved.handle,
            terminalStates[index],
            index == 1 ? RenderResourceFailureCode::ResourceCreationFailed
                       : RenderResourceFailureCode::None);
        EXPECT_FALSE(weak.expired());
        subsystem.DrainTerminalRenderRequests();
        EXPECT_TRUE(weak.expired());
        resources.push_back(std::move(resource));
    }

    EXPECT_EQ(subsystem.GetRenderResourceStats().terminalRequestsReclaimed,
              4U);
    subsystem.BeginRenderShutdown();
    subsystem.Deinitialize();

    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, DeferredCreateTracksLatestLivePublicationDuringRetirement)
{
    enum class Scenario : uint8
    {
        Reload, Cancel, Supersede, Shutdown, LegacyEvict, LegacyEvictAfterDrain
    };
    for (const auto scenario : {Scenario::Reload, Scenario::Cancel, Scenario::Supersede,
                                Scenario::Shutdown, Scenario::LegacyEvict,
                                Scenario::LegacyEvictAfterDrain})
    {
        SCOPED_TRACE(static_cast<int>(scenario));
        const fs::path root = MakeTempDirectory("DeferredCreate");
        WriteTextFile(root / "textures" / "overlap.png", "placeholder");
        constexpr const char* path = "source://textures/overlap.png";
        FakeResourceGateway gateway;
        ResourceSubsystem subsystem;
        subsystem.SetRenderResourceGateway(&gateway);
        subsystem.Initialize(MakeRenderResourceTestConfig(root),
                             MakeLoaderDependencies<PreparedRenderTextureLoader>());

        const auto first = subsystem.Load<TextureResource>(path);
        ASSERT_TRUE(first);
        const AssetId asset{first.GetId()};
        subsystem.Tick(0.0f);
        const auto original = subsystem.ResolveRenderResource(
            asset, RenderResourceKind::Texture);
        ASSERT_EQ(original.code, RenderResourceResolveCode::Resolved);
        gateway.PublishTerminal(original.handle, RenderResourcePublicState::GPUReady);
        subsystem.DrainTerminalRenderRequests();
        ResourceSceneClosureReleaseToken sceneToken{};
        if (scenario == Scenario::Reload)
        {
            auto& manager = subsystem.GetManager();
            const auto key = manager.FindPublishedAssetKey(first.GetId());
            ASSERT_TRUE(key.has_value());
            const auto release = subsystem.BeginSceneAssetClosureRelease(
                manager.AcquireAssetResidencyLease(*key));
            ASSERT_TRUE(release.IsAccepted());
            sceneToken = release.receipt.token;
        }
        else
        {
            subsystem.Unload(first.GetId());
        }
        subsystem.Tick(0.0f);
        ASSERT_EQ(gateway.QueryResourceStatus(original.handle).state,
                  RenderResourcePublicState::Evicting);
        EXPECT_EQ(subsystem.ResolveRenderResource(asset, RenderResourceKind::Texture).handle,
                  original.handle);

        const auto second = subsystem.Load<TextureResource>(path);
        ASSERT_TRUE(second);
        EXPECT_NE(second.Get(), first.Get());
        EXPECT_EQ(second.GetId(), first.GetId());
        subsystem.Tick(0.0f);
        const auto waiting = subsystem.ResolveRenderResource(asset, RenderResourceKind::Texture);
        EXPECT_EQ(waiting.code, RenderResourceResolveCode::NotFound);
        EXPECT_FALSE(waiting.handle.IsValid());
        if (scenario == Scenario::Cancel || scenario == Scenario::Supersede)
        {
            subsystem.Unload(second.GetId());
            subsystem.Tick(0.0f);
            EXPECT_FALSE(subsystem.GetManager().GetCache().Contains(second.GetId()));
            if (scenario == Scenario::Supersede)
            {
                const auto third = subsystem.Load<TextureResource>(path);
                ASSERT_TRUE(third);
                EXPECT_NE(third.Get(), second.Get());
                subsystem.Tick(0.0f);
            }
        }
        const bool drained = scenario == Scenario::LegacyEvictAfterDrain;
        if (scenario == Scenario::LegacyEvict || drained)
        {
            auto& manager = subsystem.GetManager();
            const auto key = manager.FindPublishedAssetKey(second.GetId());
            ASSERT_TRUE(key.has_value());
            ASSERT_EQ(manager.Evict(*key), AssetResidencyReleaseResult::Unloaded);
            if (drained)
            {
                // A can complete while B is still queued. C must replace B
                // even though the retiring handle is no longer tracked.
                gateway.PublishTerminal(original.handle, RenderResourcePublicState::Released);
                subsystem.DrainTerminalRenderRequests();
            }
            // Publish C before the owner dispatches B's tokenless BeforeUnload.
            RenderTextureLoader loader;
            loader.loadValue = 2;
            ResourceHandle<TextureResource> third(loader.BuildTexture());
            third->SetId(second.GetId());
            ASSERT_TRUE(subsystem.PublishRenderResource(third));
            if (!drained)
                subsystem.Tick(0.0f);
        }
        if (scenario == Scenario::Shutdown)
            subsystem.BeginRenderShutdown();
        EXPECT_EQ(gateway.releaseAttempts, 1U);
        EXPECT_EQ(gateway.reserveAttempts, 1U);
        EXPECT_EQ(gateway.acceptedCount, 1U);
        if (!drained)
            gateway.PublishTerminal(original.handle, RenderResourcePublicState::Released);
        if (scenario == Scenario::Reload)
        {
            const auto scene = subsystem.QuerySceneAssetClosureRelease(sceneToken);
            ASSERT_TRUE(scene.has_value());
            const auto token = scene->renderRetirementToken;
            EXPECT_EQ(subsystem.PollClosureRetirement(token).receipt.state,
                      ResourceClosureRetirementState::Completed);
            EXPECT_EQ(subsystem.AcknowledgeClosureRetirement(token).code,
                      ResourceClosureRetirementAcknowledgeCode::Acknowledged);
            EXPECT_EQ(subsystem.AcknowledgeSceneAssetClosureRelease(sceneToken).code,
                      ResourceSceneClosureReleaseAcknowledgeCode::Acknowledged);
        }
        for (uint32 tick = 0; tick < 4; ++tick)
            subsystem.Tick(0.0f);

        const bool create = scenario == Scenario::Reload || scenario == Scenario::Supersede ||
                            scenario == Scenario::LegacyEvict || drained;
        EXPECT_EQ(gateway.reserveAttempts, create ? 2U : 1U);
        EXPECT_EQ(gateway.acceptedCount, create ? 2U : 1U);
        EXPECT_EQ(gateway.releaseAttempts, 1U);
        const auto current = subsystem.ResolveRenderResource(
            asset, RenderResourceKind::Texture);
        EXPECT_EQ(current.code, create ? RenderResourceResolveCode::Resolved
                                       : RenderResourceResolveCode::NotFound);
        if (create)
        {
            EXPECT_TRUE(current.handle.IsValid());
            EXPECT_NE(current.handle, original.handle);
        }
        if (current.handle.IsValid() && current.handle != original.handle)
        {
            const auto request = gateway.GetAcceptedRequest(current.handle).lock();
            EXPECT_TRUE(request);
            if (request)
            {
                EXPECT_EQ(request->GetOperation(), RenderResourceContentOperation::Create);
                const auto& payload = std::get<TextureUploadPayload>(request->GetPayload());
                EXPECT_EQ(GetUploadPayloadBytes(payload).front(),
                          scenario == Scenario::Reload ? 2U : 3U);
            }
            gateway.PublishTerminal(current.handle, RenderResourcePublicState::GPUReady);
        }
        subsystem.DrainTerminalRenderRequests();
        subsystem.BeginRenderShutdown();
        subsystem.Deinitialize();
        std::error_code removeError;
        fs::remove_all(root, removeError);
    }
}

TEST(ResourceRuntimePolicyValidation, StaleBeforeAdmissionAllowsFreshCreate)
{
    const fs::path root = MakeTempDirectory("StaleBeforeAdmission");
    FakeResourceGateway gateway;
    ResourceSubsystem subsystem;
    subsystem.SetRenderResourceGateway(&gateway);
    subsystem.Initialize(MakeRenderResourceTestConfig(root), {});
    RenderTextureLoader loader;
    ResourceHandle<TextureResource> first(loader.BuildTexture());
    first->SetId(301);
    const AssetId asset{first.GetId()};
    ASSERT_TRUE(subsystem.PublishRenderResource(first));
    subsystem.Tick(0.0f);
    const auto original = gateway.assets.at(asset);
    gateway.PublishTerminal(original, RenderResourcePublicState::GPUReady);
    subsystem.DrainTerminalRenderRequests();
    gateway.statuses.erase(original);
    gateway.assets.erase(asset);
    ResourceClosureRetirementOutcome outcome;
    outcome.rootAssetId = asset;
    outcome.closureGeneration = 1;
    outcome.reason = ResourceClosureRetirementReason::SceneTeardown;
    outcome.removedResourceIds = {first.GetId()};
    EXPECT_EQ(subsystem.SubmitClosureRetirement(outcome).code,
              ResourceClosureRetirementSubmitCode::StaleBeforeAdmission);
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.releaseAttempts, 0U);
    ResourceHandle<TextureResource> next(loader.BuildTexture());
    next->SetId(first.GetId());
    ASSERT_TRUE(subsystem.PublishRenderResource(next));
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.reserveAttempts, 2U);
    EXPECT_EQ(gateway.acceptedCount, 2U);
    if (gateway.assets.contains(asset))
    {
        const auto current = gateway.assets.at(asset);
        EXPECT_NE(current, original);
        gateway.PublishTerminal(current, RenderResourcePublicState::GPUReady);
    }
    subsystem.BeginRenderShutdown();
    subsystem.Deinitialize();
    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, PartialRetirementPreservesUnadmittedHandle)
{
    const fs::path root = MakeTempDirectory("PartialRetirement");
    WriteTextFile(root / "textures" / "a.png", "placeholder");
    WriteTextFile(root / "textures" / "b.png", "placeholder");
    FakeResourceGateway gateway;
    ResourceSubsystem subsystem;
    subsystem.SetRenderResourceGateway(&gateway);
    subsystem.Initialize(MakeRenderResourceTestConfig(root),
                         MakeLoaderDependencies<PreparedRenderTextureLoader>());
    const auto first = subsystem.Load<TextureResource>("source://textures/a.png");
    const auto second = subsystem.Load<TextureResource>("source://textures/b.png");
    ASSERT_TRUE(first && second);
    subsystem.Tick(0.0f);
    const AssetId a{first.GetId()};
    const AssetId b{second.GetId()};
    const auto kind = RenderResourceKind::Texture;
    const auto admitted = subsystem.ResolveRenderResource(a, kind).handle;
    const auto rejected = subsystem.ResolveRenderResource(b, kind).handle;
    ASSERT_TRUE(admitted.IsValid() && rejected.IsValid());
    gateway.PublishTerminal(admitted, RenderResourcePublicState::GPUReady);
    gateway.PublishTerminal(rejected, RenderResourcePublicState::GPUReady);
    subsystem.DrainTerminalRenderRequests();

    gateway.rejectedRelease = rejected;
    ResourceClosureRetirementOutcome outcome;
    outcome.rootAssetId = a;
    outcome.closureGeneration = 1;
    outcome.reason = ResourceClosureRetirementReason::SceneTeardown;
    outcome.removedResourceIds = {first.GetId(), second.GetId()};
    const auto submitted = subsystem.SubmitClosureRetirement(outcome);
    EXPECT_EQ(submitted.code, ResourceClosureRetirementSubmitCode::GatewayRejected);
    EXPECT_EQ(submitted.receipt.releaseAcceptedCount, 1U);
    EXPECT_EQ(subsystem.ResolveAvailableRenderHandle(b, kind), rejected);
    gateway.PublishTerminal(admitted, RenderResourcePublicState::Released);
    subsystem.Tick(0.0f);
    EXPECT_EQ(subsystem.ResolveRenderResource(a, kind).code, RenderResourceResolveCode::NotFound);
    EXPECT_EQ(subsystem.ResolveAvailableRenderHandle(b, kind), rejected);
    subsystem.BeginRenderShutdown();
    subsystem.Deinitialize();
    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, ResourceSubsystemReplacesAfterUnloadAndSealsShutdown)
{
    const fs::path root = MakeTempDirectory("UploadReplacement");
    WriteTextFile(root / "textures" / "replace.png", "placeholder");
    WriteTextFile(root / "textures" / "sealed.png", "placeholder");

    FakeResourceGateway gateway;
    ResourceSubsystem subsystem;
    subsystem.SetRenderResourceGateway(&gateway);
    subsystem.Initialize(
        MakeRenderResourceTestConfig(root),
        MakeLoaderDependencies<RenderTextureLoader>());

    ResourceHandle<TextureResource> first =
        subsystem.Load<TextureResource>("source://textures/replace.png");
    subsystem.Tick(0.0f);
    const RenderResourceResolveResult firstResolved =
        subsystem.ResolveRenderResource(AssetId{first.GetId()},
                                        RenderResourceKind::Texture);
    ASSERT_EQ(firstResolved.code, RenderResourceResolveCode::Resolved);

    subsystem.Unload(first.GetId());
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.releaseAttempts, 1U);
    EXPECT_EQ(subsystem.ResolveRenderResource(AssetId{first.GetId()},
                                              RenderResourceKind::Texture)
                  .code,
              RenderResourceResolveCode::Resolved);

    // CPU publication can retire before the matching GPU generation. Keep
    // the old Render handle resolvable until Render confirms terminal release,
    // then allow a fresh generation to reserve a new handle.
    gateway.PublishTerminal(firstResolved.handle,
                            RenderResourcePublicState::Released);
    subsystem.DrainTerminalRenderRequests();
    EXPECT_EQ(subsystem.ResolveRenderResource(AssetId{first.GetId()},
                                              RenderResourceKind::Texture)
                  .code,
              RenderResourceResolveCode::NotFound);

    ResourceHandle<TextureResource> replacement =
        subsystem.Load<TextureResource>("source://textures/replace.png");
    subsystem.Tick(0.0f);
    const RenderResourceResolveResult secondResolved =
        subsystem.ResolveRenderResource(AssetId{replacement.GetId()},
                                        RenderResourceKind::Texture);
    ASSERT_EQ(secondResolved.code, RenderResourceResolveCode::Resolved);
    EXPECT_NE(secondResolved.handle, firstResolved.handle);
    const uint32 releasesBeforeSeal = gateway.releaseAttempts;
    subsystem.BeginRenderShutdown();
    EXPECT_EQ(gateway.releaseAttempts, releasesBeforeSeal);
    EXPECT_EQ(subsystem.ResolveRenderResource(
                  AssetId{replacement.GetId()},
                  RenderResourceKind::Texture)
                  .code,
              RenderResourceResolveCode::Resolved);
    const uint32 reservesBeforeSeal = gateway.reserveAttempts;
    ResourceHandle<TextureResource> sealed =
        subsystem.Load<TextureResource>("source://textures/sealed.png");
    ASSERT_TRUE(sealed.IsValid());
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.reserveAttempts, reservesBeforeSeal);

    gateway.PublishTerminal(secondResolved.handle,
                            RenderResourcePublicState::Released);
    subsystem.DrainTerminalRenderRequests();
    subsystem.Deinitialize();
    std::error_code removeError;
    fs::remove_all(root, removeError);
}
