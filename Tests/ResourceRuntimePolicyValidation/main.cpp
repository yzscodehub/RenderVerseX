#include "Common/FilesystemLinkTestSupport.h"
#include "Core/Diagnostics/ContentHash.h"
#include "Core/Hash/SHA256.h"
#include "Core/Job/JobSystem.h"
#include "Core/Log.h"
#include "Geometry/Asset/Material.h"
#include "Geometry/Asset/Mesh.h"
#include "RenderContracts/RenderWorkBudget.h"
#include "Resource/Cooked/CookedMaterialArtifact.h"
#include "Resource/Cooked/CookedModelArtifact.h"
#include "Resource/Loader/CookedModelLoader.h"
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

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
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
        std::vector<ResourceId> GetRequiredDependencies() const override
        {
            std::vector<ResourceId> result;
            if (requiredChild != InvalidResourceId)
                result.push_back(requiredChild);
            if (additionalChild != InvalidResourceId)
                result.push_back(additionalChild);
            return result;
        }

        ResourceId requiredChild = InvalidResourceId;
        ResourceId additionalChild = InvalidResourceId;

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

    class ReloadFixtureLoader final : public IResourceLoader
    {
    public:
        ResourceType GetResourceType() const override { return ResourceType::Texture; }
        std::vector<std::string> GetSupportedExtensions() const override { return {".png"}; }
        bool Supports(const ResourceLoaderRequest& request) const noexcept override
        {
            return request.type == GetResourceType() &&
                   request.domain == ResourceLoadDomain::SourceAsset;
        }
        bool Prepare(const ResourceLoadPreparationContext& context,
                     PreparedResourceBundle& bundle, ResourceLoadError& error) override
        {
            ++prepareCount;
            const auto choice = mode;
            if (beforeReturn)
                beforeReturn();
            if (choice == "parse-error")
            {
                error = {ResourceLoadErrorCode::LoaderFailure, "Injected source parse failure."};
                return false;
            }
            auto resource = ResourceHandle<RecordingResource>(new RecordingResource(
                choice == "validation-error" ? ResourceType::Mesh : ResourceType::Texture));
            resource->SetId(context.rootResourceId);
            resource->SetPath(context.requestedPath);
            const std::string childPath = context.resourceIdentityPath + childSuffix;
            child = sharedChild != InvalidResourceId ? sharedChild : GenerateResourceId(childPath);
            resource->requiredChild = child;
            resource->additionalChild = additionalChild;
            auto dependency = ResourceHandle<IResource>(new RecordingResource(ResourceType::Texture));
            dependency->SetId(child);
            dependency->SetPath(childPath);
            dependency->SetName(choice);
            return bundle.AddDependency(dependency) &&
                   bundle.SetRoot(ResourceHandle<IResource>(resource.Get()));
        }
        std::function<void()> beforeReturn;
        std::string mode = "old";
        ResourceId child = InvalidResourceId;
        ResourceId sharedChild = InvalidResourceId;
        ResourceId additionalChild = InvalidResourceId;
        std::string childSuffix = "#reload-test";
        uint32 prepareCount = 0;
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

TEST(ResourceRuntimePolicyValidation, InvalidEditPreservesPublicationAndWatch)
{
    const fs::path root = MakeTempDirectory("InvalidSourceReload");
    WriteTextFile(root / "albedo.png", "source");
    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.enableHotReload = true;
    config.runtimePolicy.mode = ResourceRuntimeMode::Editor;
    config.runtimePolicy.allowSourceAssetReads = true;
    config.runtimePolicy.sourceRoot = root.string();

    ResourceManagerDependencies deps;
    auto monitor = std::make_unique<RecordingChangeMonitor>();
    auto* watch = monitor.get();
    deps.changeMonitor = std::move(monitor);
    auto loader = std::make_unique<ReloadFixtureLoader>();
    auto* source = loader.get();
    std::string loaderError;
    ASSERT_TRUE(deps.loaderCatalog.Add(std::move(loader), loaderError)) << loaderError;
    std::vector<ResourceLifecycleEventType> events;
    ResourceManagerTestGuard guard(config, std::move(deps));
    auto& manager = guard.GetManager();
    constexpr auto path = "source://albedo.png";
    const auto* original = manager.LoadResource(path);
    ASSERT_NE(original, nullptr);
    const ResourceId id = original->GetId();
    const ResourceId childId = source->child;
    const auto key = manager.FindPublishedAssetKey(id);
    ASSERT_TRUE(key);
    const auto oldRoot = manager.TryAcquireLoaded<RecordingResource>(id);
    const auto oldChild = manager.TryAcquireLoaded<RecordingResource>(childId);
    ASSERT_TRUE(oldChild);
    EXPECT_EQ(oldChild->GetName(), "old");
    manager.ProcessCompletedLoads();

    manager.SetLifecycleEventCallback([&](const auto& event) { events.push_back(event.type); });
    const auto edit = [&](std::string mode)
    {
        source->mode = std::move(mode);
        watch->Queue(id);
        manager.CheckForChanges();
        manager.ProcessCompletedLoads();
    };
    for (const auto* failure : {"parse-error", "validation-error"})
    {
        edit(failure);
        EXPECT_EQ(manager.TryAcquireLoaded<RecordingResource>(id).Get(), oldRoot.Get());
        EXPECT_EQ(manager.TryAcquireLoaded<RecordingResource>(childId).Get(), oldChild.Get());
        ASSERT_TRUE(watch->watched.contains(id));
        EXPECT_TRUE(events.empty());
    }

    auto lease = manager.AcquireAssetResidencyLease(*key);
    ASSERT_TRUE(lease.IsValid());
    edit("blocked");
    EXPECT_TRUE(manager.IsLoaded(*key));
    EXPECT_EQ(manager.TryAcquireLoaded<RecordingResource>(childId).Get(), oldChild.Get());
    EXPECT_TRUE(events.empty());
    lease.Reset();
    manager.ProcessCompletedLoads();
    EXPECT_EQ(manager.TryAcquireLoaded<RecordingResource>(id).Get(), oldRoot.Get());
    ASSERT_TRUE(watch->watched.contains(id));

    ResourceLoadOptions options;
    options.allowCacheLookup = false;
    auto cancelled = manager.RequestAsync<IResource>(path, options);
    ASSERT_TRUE(cancelled);
    const auto cancelledBefore = manager.GetDiagnosticsSnapshot().cancelledLoadCount;
    ASSERT_TRUE(cancelled.Cancel());
    edit("cancelled");
    EXPECT_FALSE(cancelled);
    EXPECT_FALSE(cancelled.TryGet());
    EXPECT_EQ(manager.GetDiagnosticsSnapshot().cancelledLoadCount, cancelledBefore + 1u);
    EXPECT_EQ(manager.GetHotReloadDiagnostic().pendingReloadCount, 1u);
    EXPECT_EQ(manager.TryAcquireLoaded<RecordingResource>(id).Get(), oldRoot.Get());
    EXPECT_TRUE(events.empty());

    edit("new");
    const auto current = manager.TryAcquireLoaded<RecordingResource>(id);
    const auto currentChild = manager.TryAcquireLoaded<RecordingResource>(childId);
    ASSERT_TRUE(current);
    ASSERT_TRUE(currentChild);
    EXPECT_NE(current.Get(), oldRoot.Get());
    EXPECT_NE(currentChild.Get(), oldChild.Get());
    EXPECT_EQ(currentChild->GetName(), "new");
    EXPECT_EQ(oldChild->GetName(), "old");
    EXPECT_EQ(manager.FindPublishedAssetKey(id), key);
    EXPECT_TRUE(watch->watched.contains(id));
    EXPECT_EQ(events, (std::vector<ResourceLifecycleEventType>{
        ResourceLifecycleEventType::Reloaded, ResourceLifecycleEventType::Reloaded}));

    // Acquire a lease while preparing. Publication must remember that it
    // deferred this edit even after the lease has been released.
    events.clear();
    AssetResidencyLease lateLease;
    source->beforeReturn = [&] { lateLease = manager.AcquireAssetResidencyLease(*key); };
    edit("late-lease");
    ASSERT_TRUE(lateLease.IsValid());
    EXPECT_EQ(manager.GetHotReloadDiagnostic().pendingReloadCount, 1u);
    EXPECT_TRUE(events.empty());
    EXPECT_EQ(manager.TryAcquireLoaded<RecordingResource>(id).Get(), current.Get());
    source->beforeReturn = {};
    lateLease.Reset();
    manager.CheckForChanges();
    manager.ProcessCompletedLoads();
    EXPECT_EQ(manager.GetHotReloadDiagnostic().pendingReloadCount, 0u);
    const auto afterLease = manager.TryAcquireLoaded<RecordingResource>(childId);
    ASSERT_TRUE(afterLease);
    EXPECT_EQ(afterLease->GetName(), "late-lease");
    EXPECT_NE(afterLease.Get(), currentChild.Get());

    // A second active root holds the stable child identity. Replacing the
    // first root cannot make a different child object canonical for that ID.
    source->sharedChild = childId;
    WriteTextFile(root / "second.png", "shared child");
    ASSERT_NE(manager.LoadResource("source://second.png"), nullptr);
    manager.ProcessCompletedLoads();
    events.clear();
    edit("shared-owner-must-keep-canonical-child");
    EXPECT_NE(manager.TryAcquireLoaded<RecordingResource>(id).Get(), current.Get());
    EXPECT_EQ(manager.TryAcquireLoaded<RecordingResource>(childId).Get(), afterLease.Get());
    EXPECT_EQ(events, (std::vector<ResourceLifecycleEventType>{ResourceLifecycleEventType::Reloaded}));
    manager.SetLifecycleEventCallback({});
}

TEST(ResourceRuntimePolicyValidation, SourceReloadRetiresOnlyRemovedOwnedChildren)
{
    const fs::path root = MakeTempDirectory("SourceReloadTopology");
    WriteTextFile(root / "shared-owner.png", "shared owner");
    WriteTextFile(root / "model.png", "editable root");
    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.enableHotReload = true;
    config.runtimePolicy.mode = ResourceRuntimeMode::Editor;
    config.runtimePolicy.allowSourceAssetReads = true;
    config.runtimePolicy.sourceRoot = root.string();

    ResourceManagerDependencies deps;
    auto monitor = std::make_unique<RecordingChangeMonitor>();
    auto* watch = monitor.get();
    deps.changeMonitor = std::move(monitor);
    auto loader = std::make_unique<ReloadFixtureLoader>();
    auto* source = loader.get();
    std::string loaderError;
    ASSERT_TRUE(deps.loaderCatalog.Add(std::move(loader), loaderError)) << loaderError;
    std::vector<ResourceLifecycleEvent> events;
    ResourceManagerTestGuard guard(config, std::move(deps));
    auto& manager = guard.GetManager();

    ASSERT_NE(manager.LoadResource("source://shared-owner.png"), nullptr);
    const ResourceId sharedId = source->child;
    source->additionalChild = sharedId;
    const auto* rootResource = manager.LoadResource("source://model.png");
    ASSERT_NE(rootResource, nullptr);
    const ResourceId rootId = rootResource->GetId();
    const ResourceId obsoleteId = source->child;
    const auto oldRoot = manager.TryAcquireLoaded<RecordingResource>(rootId);
    const auto oldChild = manager.TryAcquireLoaded<RecordingResource>(obsoleteId);
    const auto shared = manager.TryAcquireLoaded<RecordingResource>(sharedId);
    ASSERT_TRUE(oldRoot);
    ASSERT_TRUE(oldChild);
    ASSERT_TRUE(shared);
    manager.ProcessCompletedLoads();
    manager.SetLifecycleEventCallback([&](const auto& event) { events.push_back(event); });
    const auto reload = [&]
    {
        watch->Queue(rootId);
        manager.CheckForChanges();
        manager.ProcessCompletedLoads();
    };

    source->childSuffix = "#different-child";
    source->mode = "validation-error";
    reload();
    ASSERT_TRUE(watch->watched.contains(rootId));
    EXPECT_EQ(manager.TryAcquireLoaded<RecordingResource>(rootId).Get(), oldRoot.Get());
    EXPECT_EQ(manager.TryAcquireLoaded<RecordingResource>(obsoleteId).Get(), oldChild.Get());
    EXPECT_EQ(manager.TryAcquireLoaded<RecordingResource>(sharedId).Get(), shared.Get());
    EXPECT_FALSE(manager.IsLoaded(source->child));
    EXPECT_TRUE(events.empty());

    source->mode = "new topology";
    reload();
    const auto replacement = manager.TryAcquireLoaded<RecordingResource>(rootId);
    const auto newChild = manager.TryAcquireLoaded<RecordingResource>(source->child);
    ASSERT_TRUE(replacement);
    ASSERT_TRUE(newChild);
    EXPECT_NE(replacement.Get(), oldRoot.Get());
    EXPECT_FALSE(manager.IsLoaded(obsoleteId));
    EXPECT_FALSE(manager.TryAcquireLoaded<RecordingResource>(obsoleteId));
    EXPECT_FALSE(manager.GetRegistry()->Contains(obsoleteId));
    EXPECT_TRUE(manager.GetRegistry()->Contains(sharedId));
    EXPECT_EQ(manager.TryAcquireLoaded<RecordingResource>(sharedId).Get(), shared.Get());
    EXPECT_EQ(newChild->GetName(), "new topology");

    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events[0].type, ResourceLifecycleEventType::BeforeUnload);
    EXPECT_EQ(events[0].resourceId, obsoleteId);
    EXPECT_EQ(events[0].resource.Get(), oldChild.Get());
    EXPECT_EQ(events[1].type, ResourceLifecycleEventType::Ready);
    EXPECT_EQ(events[1].resourceId, newChild.GetId());
    EXPECT_EQ(events[2].type, ResourceLifecycleEventType::Reloaded);
    EXPECT_EQ(events[2].resourceId, rootId);
    EXPECT_TRUE(watch->watched.contains(rootId));
    const auto key = manager.FindPublishedAssetKey(rootId);
    ASSERT_TRUE(key);
    auto lease = manager.AcquireAssetResidencyLease(*key);
    ASSERT_TRUE(lease.IsValid());
    const auto& closure = lease.GetDependencyClosure();
    const auto contains = [&closure](ResourceId id)
    {
        return std::find(closure.begin(), closure.end(), id) != closure.end();
    };
    EXPECT_TRUE(contains(newChild.GetId()));
    EXPECT_TRUE(contains(sharedId));
    EXPECT_FALSE(contains(obsoleteId));
    manager.SetLifecycleEventCallback({});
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
            if (reservePressureCount != 0)
            {
                --reservePressureCount;
                return {RenderResourceReserveCode::CapacityExceeded, {}, {}};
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
            const bool virtualUpload = request &&
                request->GetSchemaVersion() == RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_VERSION_V6;
            if (pressureCount != 0 && (!pressureOnlyVirtual || virtualUpload))
            {
                if (virtualUpload)
                    pressuredVirtualRequest = request;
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
        uint32 reservePressureCount = 0;
        uint32 pressureCount = 0;
        bool pressureOnlyVirtual = false;
        std::weak_ptr<const ResourceUploadRequest> pressuredVirtualRequest;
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

namespace
{
    class HotReloadRetirementTexture final : public TextureResource
    {
    public:
        std::vector<ResourceId> GetRequiredDependencies() const override
        {
            return dependencies;
        }

        std::vector<ResourceId> dependencies;
    };

    class HotReloadRetirementLoader final : public RenderTextureLoader
    {
    public:
        bool Supports(const ResourceLoaderRequest& request) const noexcept override
        {
            return RenderTextureLoader::Supports(request) &&
                   request.domain == ResourceLoadDomain::SourceAsset;
        }

        bool Prepare(const ResourceLoadPreparationContext& context,
                     PreparedResourceBundle& bundle,
                     ResourceLoadError& error) override
        {
            ResourceHandle<HotReloadRetirementTexture> root(new HotReloadRetirementTexture());
            root->SetId(context.rootResourceId);
            root->SetPath(context.requestedPath);
            TextureMetadata metadata;
            metadata.width = 2;
            metadata.height = 2;
            metadata.format = TextureFormat::RGBA8;
            root->SetData(std::vector<uint8>(16, ++loadValue), metadata);

            const auto addChild = [&](ResourceId id, const std::string& path)
            {
                ResourceHandle<TextureResource> child(BuildTexture());
                child->SetId(id);
                child->SetPath(path);
                root->dependencies.push_back(id);
                return bundle.AddDependency(ResourceHandle<IResource>(child.Get()));
            };

            // Both source roots own this child. Only the first root owns
            // the versioned child whose GPU generation is being tested.
            const std::string sharedPath = "a11-fixture-shared-child";
            if (!addChild(sharedId, sharedPath))
            {
                error = {ResourceLoadErrorCode::LoaderFailure, "Could not stage the shared texture."};
                return false;
            }
            if (std::filesystem::path(context.resolvedPath).filename() == "first.png")
            {
                const std::string childPath = context.resourceIdentityPath + "#obsolete-texture";
                obsoleteId = GenerateResourceId(childPath);
                if (includeObsolete && !addChild(obsoleteId, childPath))
                {
                    error = {ResourceLoadErrorCode::LoaderFailure, "Could not stage the obsolete texture."};
                    return false;
                }
            }
            if (!bundle.SetRoot(ResourceHandle<IResource>(root.Get())))
            {
                error = {ResourceLoadErrorCode::LoaderFailure, "Could not stage the root texture."};
                return false;
            }
            return true;
        }

        const ResourceId sharedId = GenerateResourceId("a11-fixture-shared-child");
        ResourceId obsoleteId = InvalidResourceId;
        bool includeObsolete = true;
    };

    struct HotReloadRetirementFixture
    {
        fs::path root = MakeTempDirectory("SourceReloadGpuRetirement");
        FakeResourceGateway gateway;
        ResourceSubsystem subsystem;
        bool initialized = false;

        ~HotReloadRetirementFixture()
        {
            if (initialized)
            {
                FinishGpuUploads();
                subsystem.BeginRenderShutdown();
                subsystem.Deinitialize();
            }
            std::error_code ignored;
            fs::remove(root / "first.png", ignored);
            fs::remove(root / "second.png", ignored);
            fs::remove(root, ignored);
        }

        void FinishGpuUploads(RenderResourceHandle failedReplacement = {})
        {
            while (!gateway.acceptedRequests.empty())
            {
                const auto handle = gateway.acceptedRequests.begin()->first;
                const bool failed = handle == failedReplacement;
                if (!failed)
                {
                    ++gateway.statuses.at(handle).committedContentRevision;
                }
                gateway.PublishTerminal(
                    handle, RenderResourcePublicState::GPUReady,
                    failed ? RenderResourceFailureCode::UploadSubmissionFailed
                           : RenderResourceFailureCode::None);
            }
            subsystem.DrainTerminalRenderRequests();
        }
    };
}

TEST(ResourceRuntimePolicyValidation, SourceReloadRestartsFailedInitialGpuCreate)
{
    HotReloadRetirementFixture fixture;
    WriteTextFile(fixture.root / "first.png", "source first");
    auto config = MakeRenderResourceTestConfig(fixture.root);
    config.enableHotReload = true;
    auto dependencies = MakeLoaderDependencies<PreparedRenderTextureLoader>();
    auto monitor = std::make_unique<RecordingChangeMonitor>();
    auto* watch = monitor.get();
    dependencies.changeMonitor = std::move(monitor);
    auto& subsystem = fixture.subsystem;
    auto& gateway = fixture.gateway;
    subsystem.SetRenderResourceGateway(&gateway);
    subsystem.Initialize(config, std::move(dependencies));
    fixture.initialized = true;

    const auto initial = subsystem.Load<TextureResource>("source://first.png");
    ASSERT_TRUE(initial);
    const AssetId asset{initial.GetId()};
    subsystem.Tick(0.0f);
    ASSERT_TRUE(gateway.assets.contains(asset));
    const auto original = gateway.assets.at(asset);
    ASSERT_TRUE(gateway.GetAcceptedRequest(original).lock());
    gateway.PublishTerminal(original, RenderResourcePublicState::Failed,
                            RenderResourceFailureCode::UploadSubmissionFailed);
    subsystem.DrainTerminalRenderRequests();
    watch->Queue(initial.GetId());
    subsystem.Tick(0.0f);
    const auto updated = subsystem.GetManager().TryAcquireLoaded<TextureResource>(initial.GetId());
    ASSERT_TRUE(updated);
    EXPECT_NE(updated.Get(), initial.Get());
    ASSERT_EQ(gateway.releaseAttempts, 1u);
    ASSERT_EQ(gateway.QueryResourceStatus(original).state, RenderResourcePublicState::Evicting);
    gateway.PublishTerminal(original, RenderResourcePublicState::Released);
    for (int i = 0; i < 4 && !gateway.assets.contains(asset); ++i)
        subsystem.Tick(0.0f);
    ASSERT_TRUE(gateway.assets.contains(asset));
    const auto current = gateway.assets.at(asset);
    ASSERT_NE(current, original);
    const auto upload = gateway.GetAcceptedRequest(current).lock();
    ASSERT_TRUE(upload);
    EXPECT_EQ(upload->GetOperation(), RenderResourceContentOperation::Create);
    fixture.FinishGpuUploads();
    EXPECT_EQ(gateway.QueryResourceStatus(current).state, RenderResourcePublicState::GPUReady);
    EXPECT_EQ(gateway.releaseAttempts, 1u);
}

TEST(ResourceRuntimePolicyValidation, SourceReloadReleasesOldGpuContentWhenChildIsRemoved)
{
    for (const bool reissueBeforeDelivery : {false, true})
    {
        SCOPED_TRACE(reissueBeforeDelivery);
        HotReloadRetirementFixture fixture;
        WriteTextFile(fixture.root / "first.png", "source first");
        WriteTextFile(fixture.root / "second.png", "source second");
        auto config = MakeRenderResourceTestConfig(fixture.root);
        config.enableHotReload = true;
        ResourceManagerDependencies dependencies;
        auto monitor = std::make_unique<RecordingChangeMonitor>();
        auto* watch = monitor.get();
        dependencies.changeMonitor = std::move(monitor);
        auto loader = std::make_unique<HotReloadRetirementLoader>();
        auto* source = loader.get();
        std::string error;
        ASSERT_TRUE(dependencies.loaderCatalog.Add(std::move(loader), error)) << error;
        fixture.subsystem.SetRenderResourceGateway(&fixture.gateway);
        fixture.subsystem.Initialize(config, std::move(dependencies));
        fixture.initialized = true;

        auto& manager = fixture.subsystem.GetManager();
        const auto first = fixture.subsystem.Load<TextureResource>("source://first.png");
        const auto second = fixture.subsystem.Load<TextureResource>("source://second.png");
        ASSERT_TRUE(first && second);
        const ResourceId obsoleteId = source->obsoleteId;
        const ResourceId sharedId = source->sharedId;
        ASSERT_NE(obsoleteId, InvalidResourceId);
        const auto oldChild = manager.TryAcquireLoaded<TextureResource>(obsoleteId);
        const auto oldShared = manager.TryAcquireLoaded<TextureResource>(sharedId);
        ASSERT_TRUE(oldChild && oldShared);
        fixture.subsystem.Tick(0.0f);
        ASSERT_TRUE(fixture.gateway.assets.contains(AssetId{obsoleteId}));
        ASSERT_TRUE(fixture.gateway.assets.contains(AssetId{sharedId}));
        const auto obsoleteHandle = fixture.gateway.assets.at(AssetId{obsoleteId});
        const auto sharedHandle = fixture.gateway.assets.at(AssetId{sharedId});
        ASSERT_TRUE(fixture.gateway.GetAcceptedRequest(obsoleteHandle).lock());
        fixture.FinishGpuUploads();
        const auto originalStatus = fixture.gateway.QueryResourceStatus(obsoleteHandle);
        ASSERT_EQ(originalStatus.state, RenderResourcePublicState::GPUReady);
        ASSERT_NE(originalStatus.committedContentRevision, 0u);

        watch->Queue(first.GetId());
        manager.CheckForChanges();
        const auto replacement = manager.TryAcquireLoaded<TextureResource>(obsoleteId);
        ASSERT_TRUE(replacement);
        ASSERT_NE(replacement.Get(), oldChild.Get());
        ASSERT_EQ(manager.TryAcquireLoaded<TextureResource>(sharedId).Get(), oldShared.Get());
        fixture.subsystem.Tick(0.0f);
        {
            const auto upload = fixture.gateway.GetAcceptedRequest(obsoleteHandle).lock();
            ASSERT_TRUE(upload);
            EXPECT_EQ(upload->GetOperation(), RenderResourceContentOperation::Replace);
        }

        // CPU now owns M1, but the matching GPU handle still owns M0.
        fixture.FinishGpuUploads(obsoleteHandle);
        const auto afterFailure = fixture.gateway.QueryResourceStatus(obsoleteHandle);
        ASSERT_EQ(afterFailure.state, RenderResourcePublicState::GPUReady);
        ASSERT_EQ(afterFailure.failure, RenderResourceFailureCode::UploadSubmissionFailed);
        ASSERT_EQ(afterFailure.committedContentRevision, originalStatus.committedContentRevision);
        ASSERT_TRUE(fixture.gateway.GetAcceptedRequest(obsoleteHandle).expired());

        const uint32 releaseAttempts = fixture.gateway.releaseAttempts;
        source->includeObsolete = false;
        watch->Queue(first.GetId());
        manager.CheckForChanges();
        ASSERT_FALSE(manager.TryAcquireLoaded<TextureResource>(obsoleteId));
        ASSERT_EQ(manager.TryAcquireLoaded<TextureResource>(sharedId).Get(), oldShared.Get());

        if (reissueBeforeDelivery)
        {
            // BeforeUnload for the absent generation was queued but has not
            // reached ResourceSubsystem. Reuse the exact CPU ID before dispatch.
            source->includeObsolete = true;
            watch->Queue(first.GetId());
            manager.CheckForChanges();
            const auto current = manager.TryAcquireLoaded<TextureResource>(obsoleteId);
            ASSERT_TRUE(current);
            ASSERT_NE(current.Get(), replacement.Get());
            fixture.subsystem.Tick(0.0f);
            EXPECT_EQ(manager.TryAcquireLoaded<TextureResource>(obsoleteId).Get(), current.Get());
            EXPECT_EQ(fixture.gateway.releaseAttempts, releaseAttempts);
            EXPECT_EQ(fixture.gateway.QueryResourceStatus(obsoleteHandle).state,
                      RenderResourcePublicState::GPUReady);
            EXPECT_TRUE(fixture.gateway.assets.contains(AssetId{obsoleteId}));
            const auto reissued = fixture.gateway.GetAcceptedRequest(obsoleteHandle).lock();
            ASSERT_TRUE(reissued);
            EXPECT_EQ(reissued->GetOperation(), RenderResourceContentOperation::Replace);
            fixture.FinishGpuUploads();
            EXPECT_GT(fixture.gateway.QueryResourceStatus(obsoleteHandle).committedContentRevision,
                      originalStatus.committedContentRevision);
        }
        else
        {
            fixture.subsystem.Tick(0.0f);
            EXPECT_EQ(fixture.gateway.releaseAttempts, releaseAttempts + 1u);
            EXPECT_EQ(fixture.gateway.QueryResourceStatus(obsoleteHandle).state,
                      RenderResourcePublicState::Evicting);
            EXPECT_FALSE(fixture.gateway.assets.contains(AssetId{obsoleteId}));
            if (fixture.gateway.QueryResourceStatus(obsoleteHandle).state ==
                RenderResourcePublicState::Evicting)
            {
                fixture.gateway.PublishTerminal(obsoleteHandle, RenderResourcePublicState::Released);
                fixture.subsystem.DrainTerminalRenderRequests();
            }
        }
        EXPECT_EQ(manager.TryAcquireLoaded<TextureResource>(sharedId).Get(), oldShared.Get());
        EXPECT_EQ(fixture.gateway.QueryResourceStatus(sharedHandle).state,
                  RenderResourcePublicState::GPUReady);
        EXPECT_TRUE(fixture.gateway.assets.contains(AssetId{sharedId}));
    }
}

namespace
{
    // One real prepared model and its V2 companion. This target deliberately
    // uses the runtime loader and gateway without linking an offline cooker.
    struct VirtualGeometryProducerCase
    {
        enum class Data : uint8 { Valid, BadPayload, WrongIndices, WrongMaterial, MultiPage };
        using Bytes = std::vector<uint8>;
        fs::path root = MakeTempDirectory("VirtualGeometryProducer");
        std::shared_ptr<RenderWorkBudget> budget = std::make_shared<RenderWorkBudget>();
        FakeResourceGateway gateway;
        ResourceSubsystem subsystem;
        VirtualGeometryStreamDesc desc;
        ResourceHandle<MeshResource> mesh;
        bool initialized = false;
        bool pool = false;
        std::string error;

        ~VirtualGeometryProducerCase()
        {
            if (initialized)
            {
                while (!gateway.acceptedRequests.empty())
                    gateway.PublishTerminal(gateway.acceptedRequests.begin()->first, RenderResourcePublicState::GPUReady);
                subsystem.DrainTerminalRenderRequests();
                subsystem.BeginRenderShutdown();
                subsystem.Deinitialize();
            }
            if (pool)
                JobSystem::Get().Shutdown();
            std::error_code ignored;
            for (const auto* name : {"model.rva", "meshes.rva", "geometry.rvpages"})
                fs::remove(root / name, ignored);
            fs::remove(root, ignored);
        }

        static bool Write(const fs::path& path, const Bytes& bytes)
        {
            std::ofstream file(path, std::ios::binary | std::ios::trunc);
            file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            file.close();
            return static_cast<bool>(file);
        }

        void Prepare(Data variant = Data::Valid)
        {
            if (!JobSystem::Get().IsInitialized())
            {
                JobSystem::Get().Initialize(2);
                pool = true;
            }
            std::string text =
                "RVX_MESH_PREBAKE_V1\nmeshCount=1\nwrittenLODCount=1\nRVX_MESH_0_BEGIN\n"
                "mesh.0.name=Static\nmesh.0.indexType=UInt32\nmesh.0.primitive=Triangles\n"
                "mesh.0.vertexCount=3\nmesh.0.indexCount=3\nmesh.0.attributeCount=1\n"
                "mesh.0.attribute.0.name=position\nmesh.0.attribute.0.components=3\n"
                "mesh.0.attribute.0.type=Float\nmesh.0.attribute.0.normalized=0\nmesh.0.attribute.0.byteSize=36\n"
                "mesh.0.subMeshCount=1\nmesh.0.writtenLODCount=1\nmesh.0.subMesh.0.indexOffset=0\n"
                "mesh.0.subMesh.0.indexCount=3\nmesh.0.subMesh.0.baseVertex=0\nmesh.0.subMesh.0.materialId=7\n"
                "mesh.0.indexDataSize=12\nRVX_MESH_0_INDEX_DATA_BEGIN\n";
            constexpr uint32 pageFaces = VirtualGeometryPageFormat::RVX_MAX_PAGE_BYTES /
                                         VirtualGeometryPageFormat::RVX_TRIANGLE_BYTES;
            const uint32 faceCount = variant == Data::MultiPage ? pageFaces + 1u : 1u;
            if (variant == Data::MultiPage)
            {
                desc.maxInFlight = 1;
                desc.maxResidentPages = 1;
                const auto replaceCount = [&](const std::string& name, uint32 value)
                {
                    const auto start = text.find(name) + name.size();
                    text.replace(start, text.find('\n', start) - start, std::to_string(value));
                };
                replaceCount("mesh.0.indexCount=", faceCount * 3u);
                replaceCount("mesh.0.subMesh.0.indexCount=", faceCount * 3u);
                replaceCount("mesh.0.indexDataSize=", faceCount * 12u);
            }
            constexpr std::array<uint32, 3> indices{2, 0, 1};
            constexpr std::array<float, 9> positions{0,0,0, 1,0,0, 0,1,0};
            for (uint32 face = 0; face < faceCount; ++face)
                text.append(reinterpret_cast<const char*>(indices.data()), sizeof(indices));
            text += "\nRVX_MESH_0_INDEX_DATA_END\nRVX_MESH_0_ATTRIBUTE_0_DATA_BEGIN name=position\n";
            text.append(reinterpret_cast<const char*>(positions.data()), sizeof(positions));
            text += "\nRVX_MESH_0_ATTRIBUTE_0_DATA_END\nRVX_MESH_0_END\nRVX_MESH_PREBAKE_END\n";
            ASSERT_TRUE(Write(root / "meshes.rva", Bytes(text.begin(), text.end())));

            CookedModelArtifact model;
            model.logicalAssetId = "Models/Static.gltf";
            model.meshArtifactPath = "meshes.rva";
            model.rootNode = std::make_shared<Node>("Root");
            model.bounds = AABB(Vec3(0.0f), Vec3(1.0f));
            Bytes modelBytes;
            ASSERT_TRUE(SerializeCookedModelArtifact(model, modelBytes, error)) << error;
            ASSERT_TRUE(Write(root / "model.rva", modelBytes));
            ResourceLoadPreparationContext context;
            context.requestedPath = context.resolvedPath = (root / "model.rva").string();
            context.assetKey = MakeAssetKey(context.requestedPath, ResourceType::Model);
            context.resourceIdentityPath = context.assetKey.canonicalPath;
            context.rootResourceId = GenerateResourceId(context.resourceIdentityPath);
            CookedModelLoader loader;
            PreparedResourceBundle bundle;
            ResourceLoadError failure;
            ASSERT_TRUE(loader.Prepare(context, bundle, failure)) << failure.message;
            const auto* prepared = dynamic_cast<const ModelResource*>(bundle.GetRoot().Get());
            ASSERT_NE(prepared, nullptr);
            mesh = prepared->GetMesh(0);
            ASSERT_TRUE(mesh);
            const auto identity = mesh->GetCookedSourceIdentity();
            ASSERT_TRUE(identity);
            desc.source = *identity;
            ASSERT_EQ(desc.source.meshDigest, Hash::ComputeSHA256(text));
            ASSERT_EQ(desc.source.modelDigest, Hash::ComputeSHA256(modelBytes.data(), modelBytes.size()));

            namespace V2 = VirtualGeometryPageFormat;
            constexpr uint32 page = V2::RVX_HEADER_BYTES;
            const uint32 pages = (faceCount + pageFaces - 1u) / pageFaces;
            const uint32 leaves = (faceCount + 127u) / 128u;
            const uint32 leaf = page + pages * V2::RVX_PAGE_RECORD_BYTES;
            const uint32 data = leaf + leaves * V2::RVX_CLUSTER_BYTES;
            const uint32 size = data + faceCount * V2::RVX_TRIANGLE_BYTES;
            Bytes bytes(size);
            const auto word = [&](uint32 offset, uint32 value)
            {
                for (uint32 i = 0; i < 4; ++i)
                    bytes.at(offset + i) = static_cast<uint8>(value >> (8u * i));
            };
            std::copy(V2::RVX_MAGIC.begin(), V2::RVX_MAGIC.end(), bytes.begin());
            word(8, 2); word(12, page); word(16, V2::RVX_MAX_PAGE_BYTES); word(20, 128);
            word(24, pages); word(28, leaves); word(32, faceCount); word(36, 1);
            word(40, data); word(48, size);
            std::copy(desc.source.meshDigest.begin(), desc.source.meshDigest.end(), bytes.begin() + 56);
            const uint32 material = variant == Data::WrongMaterial ? 8u : 7u;
            for (uint32 i = 0; i < leaves; ++i)
            {
                const uint32 at = leaf + i * V2::RVX_CLUSTER_BYTES;
                word(at + 8, material);
                word(at + 12, i * 128u);
                word(at + 16, std::min(128u, faceCount - i * 128u));
                word(at + 32, std::bit_cast<uint32>(1.0f)); word(at + 36, std::bit_cast<uint32>(1.0f));
            }
            for (uint32 i = 0; i < faceCount; ++i)
            {
                const uint32 at = data + i * V2::RVX_TRIANGLE_BYTES;
                word(at, faceCount - i - 1u);
                word(at + 4, 2);
                word(at + 8, variant == Data::WrongIndices ? 1u : 0u);
                word(at + 12, variant == Data::WrongIndices ? 0u : 1u);
            }
            for (uint32 i = 0; i < pages; ++i)
            {
                const uint32 at = page + i * V2::RVX_PAGE_RECORD_BYTES;
                const uint32 first = i * pageFaces;
                const uint32 count = std::min(pageFaces, faceCount - first);
                const uint32 offset = data + first * V2::RVX_TRIANGLE_BYTES;
                const uint32 length = count * V2::RVX_TRIANGLE_BYTES;
                word(at + 8, material); word(at + 12, first / 128u);
                word(at + 16, (count + 127u) / 128u); word(at + 20, 3);
                word(at + 28, faceCount); word(at + 32, offset); word(at + 40, length); word(at + 44, count);
                const auto digest = Hash::ComputeSHA256(bytes.data() + offset, length);
                std::copy(digest.begin(), digest.end(), bytes.begin() + at + 48);
            }
            desc.directoryDigest = Hash::ComputeSHA256(bytes.data(), data);
            std::copy(desc.directoryDigest.begin(), desc.directoryDigest.end(),
                      bytes.begin() + V2::RVX_DIRECTORY_HASH_OFFSET);
            if (variant == Data::BadPayload)
                bytes.back() ^= 1u;
            desc.path = root / "geometry.rvpages";
            ASSERT_TRUE(Write(desc.path, bytes));

            ASSERT_TRUE(subsystem.SetRenderWorkBudget(budget));
            subsystem.SetRenderResourceGateway(&gateway);
            subsystem.Initialize(MakeRenderResourceTestConfig(root), {});
            initialized = true;
        }

        ResourceUploadRequestRef Wait()
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline)
            {
                subsystem.Tick(0.0f);
                const auto resource = gateway.assets.find(AssetId{mesh.GetId()});
                if (resource != gateway.assets.end())
                {
                    if (auto ready = gateway.GetAcceptedRequest(resource->second).lock())
                        return ready;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return {};
        }

        bool WaitForFirstEnqueue()
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline)
            {
                subsystem.Tick(0.0f);
                if (gateway.enqueueAttempts)
                    return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return false;
        }
    };
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerPageActivitySurvivesNormalRequestReclamation)
{
    VirtualGeometryProducerCase f;
    EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
    ASSERT_NO_FATAL_FAILURE(f.Prepare(VirtualGeometryProducerCase::Data::MultiPage));
    ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
    EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
    ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
    f.subsystem.Tick(0.0f);
    EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
    auto request = f.Wait();
    ASSERT_TRUE(request) << f.subsystem.GetVirtualGeometryDiagnostic();
    const auto& payload = std::get<MeshUploadPayload>(request->GetPayload());
    ASSERT_TRUE(payload.virtualGeometry);
    const auto metadata = *payload.virtualGeometry;
    ASSERT_EQ(metadata.pageCount, 2u);
    ASSERT_EQ(metadata.triangles.size, 4097u * sizeof(VirtualGeometryUploadTriangle));
    const auto handle = request->GetHandle();
    const auto revision = request->GetSourceRevision();
    const auto epoch = f.budget->GetSnapshot().epoch;
    const auto check = [&](uint64 committed)
    {
        auto activity = f.subsystem.GetVirtualGeometryPageActivity();
        ASSERT_TRUE(activity);
        EXPECT_EQ(activity->assetId, AssetId{f.mesh.GetId()});
        EXPECT_EQ(activity->epoch, epoch);
        EXPECT_EQ(activity->sourceRevision, revision);
        EXPECT_EQ(activity->handle, handle);
        EXPECT_EQ(activity->committedContentRevision, committed);
        activity->handle = {};
        activity->committedContentRevision = 77;
        EXPECT_EQ(activity->streamGeneration, metadata.streamGeneration);
        EXPECT_EQ(activity->meshIndex, f.desc.source.meshIndex);
        EXPECT_EQ(activity->firstPage, metadata.firstPage);
        EXPECT_EQ(activity->pageCount, metadata.pageCount);
        EXPECT_GE(activity->waitTicks, 3u);
        EXPECT_TRUE(activity->copied);
        EXPECT_EQ(activity->pages.submitted, 2u);
        EXPECT_EQ(activity->pages.published, 2u);
        EXPECT_EQ(activity->pages.evicted, 2u);
        EXPECT_EQ(activity->pages.inFlight, 0u);
        EXPECT_EQ(activity->pages.residentPages, 0u);
        EXPECT_EQ(activity->pages.corrupt, 0u);
        EXPECT_EQ(activity->pages.cancelled, 0u);
        activity->pages.submitted = 99; // Queries return independent values.
    };
    ASSERT_EQ(f.gateway.statuses.at(handle).state, RenderResourcePublicState::UploadQueued);
    ASSERT_EQ(f.gateway.statuses.at(handle).pendingSourceRevision, 0u);
    ASSERT_NO_FATAL_FAILURE(check(0));
    ASSERT_NO_FATAL_FAILURE(check(0));
    auto& status = f.gateway.statuses.at(handle);
    status.state = RenderResourcePublicState::Uploading;
    ASSERT_NO_FATAL_FAILURE(check(0));
    // A revision in isolation is not a ready-state publication.
    status.committedContentRevision = 42;
    ASSERT_NE(revision, 42u);
    ASSERT_NO_FATAL_FAILURE(check(0));
    const auto foreign = std::async(std::launch::async, [&f]
    {
        return f.subsystem.GetVirtualGeometryPageActivity();
    }).get();
    EXPECT_FALSE(foreign);

    const auto observed = f.subsystem.GetVirtualGeometryPageActivity();
    ASSERT_TRUE(observed);
    const auto weak = f.gateway.GetAcceptedRequest(handle);
    request.reset();
    f.gateway.PublishTerminal(handle, RenderResourcePublicState::GPUReady);
    ASSERT_NO_FATAL_FAILURE(check(42));
    f.subsystem.DrainTerminalRenderRequests();
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(f.budget->GetSnapshot().used.queued, 0u);
    EXPECT_EQ(f.budget->GetSnapshot().used.decoded, 0u);
    f.subsystem.Tick(0.0f);
    ASSERT_NO_FATAL_FAILURE(check(42));
    ASSERT_NO_FATAL_FAILURE(check(42));
    EXPECT_EQ(observed->committedContentRevision, 0u);
    const auto later = f.subsystem.GetVirtualGeometryPageActivity();
    ASSERT_TRUE(later);
    EXPECT_EQ(later->waitTicks, observed->waitTicks);
    f.gateway.statuses.at(handle).committedContentRevision = 43;
    EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
    f.subsystem.BeginRenderShutdown();
    EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerPageActivityRejectsFailedOrExpiredGenerations)
{
    enum class Fault { Failed, Stale, Epoch, Shutdown };
    for (auto fault : {Fault::Failed, Fault::Stale, Fault::Epoch, Fault::Shutdown})
    {
        VirtualGeometryProducerCase f;
        ASSERT_NO_FATAL_FAILURE(f.Prepare());
        ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
        ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
        const auto request = f.Wait();
        ASSERT_TRUE(request);
        const auto handle = request->GetHandle();
        ASSERT_TRUE(f.subsystem.GetVirtualGeometryPageActivity());
        if (fault == Fault::Failed)
            f.gateway.PublishTerminal(handle, RenderResourcePublicState::Failed,
                                      RenderResourceFailureCode::UploadSubmissionFailed);
        else if (fault == Fault::Stale)
            f.gateway.statuses.at(handle).code = RenderResourceStatusCode::StaleGeneration;
        else if (fault == Fault::Epoch)
            f.budget->Invalidate();
        else
            f.subsystem.BeginRenderShutdown();
        EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
        f.subsystem.DrainTerminalRenderRequests();
        EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
    }
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerRejectsInvalidFirstCommitOrReplacement)
{
    enum class Fault { Zero, PendingSame, PendingOther, Replacement, Superseded, WrongGeneration };
    for (const auto fault : {Fault::Zero, Fault::PendingSame, Fault::PendingOther,
                             Fault::Replacement, Fault::Superseded, Fault::WrongGeneration})
    {
        VirtualGeometryProducerCase f;
        ASSERT_NO_FATAL_FAILURE(f.Prepare());
        ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
        ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
        const auto request = f.Wait();
        ASSERT_TRUE(request);
        const auto handle = request->GetHandle();
        const auto source = request->GetSourceRevision();
        ASSERT_NE(source, 0u);
        auto& status = f.gateway.statuses.at(handle);
        ASSERT_EQ(status.pendingSourceRevision, 0u);
        if (fault == Fault::Superseded)
        {
            ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh, RenderResourceContentOperation::Replace));
            EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
        }
        status.committedContentRevision = fault == Fault::Zero ? 0u : 999u;
        f.gateway.PublishTerminal(handle, RenderResourcePublicState::GPUReady);
        if (fault == Fault::PendingSame || fault == Fault::PendingOther)
            status.pendingSourceRevision = fault == Fault::PendingSame ? source : source + 1u;
        if (fault == Fault::Replacement)
            status.replacementState = RenderResourceReplacementState::Queued;
        if (fault == Fault::WrongGeneration)
            status.code = RenderResourceStatusCode::StaleGeneration;
        EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
        if (fault == Fault::Replacement)
        {
            status.replacementState = RenderResourceReplacementState::Uploading;
            EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
            // A malformed terminal value must not leave the original receipt alive.
            status.replacementState = RenderResourceReplacementState::None;
            status.committedContentRevision = 0;
        }
        f.subsystem.DrainTerminalRenderRequests();
        EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
        status.pendingSourceRevision = 0;
        status.committedContentRevision = 1000;
        status.code = RenderResourceStatusCode::Current;
        EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
    }
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerOwnsVerifiedBytesAndNeverReplacesWithPages)
{
    VirtualGeometryProducerCase f;
    ASSERT_NO_FATAL_FAILURE(f.Prepare());
    const auto base = RenderUploadRequestBuilder::Build(*f.mesh, {1, 1}, 1, {});
    ASSERT_TRUE(base.request);
    ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error)) << f.error;
    EXPECT_FALSE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
    EXPECT_FALSE(f.subsystem.SetRenderWorkBudget(std::make_shared<RenderWorkBudget>()));
    ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
    f.subsystem.Tick(0.0f);
    ASSERT_EQ(f.gateway.reserveAttempts, 1u);
    ASSERT_EQ(f.gateway.enqueueAttempts, 0u);
    const auto reserved = f.gateway.assets.at(AssetId{f.mesh.GetId()});
    EXPECT_EQ(f.gateway.QueryResourceStatus(reserved).state, RenderResourcePublicState::Reserved);
    const auto request = f.Wait();
    ASSERT_TRUE(request) << f.subsystem.GetVirtualGeometryDiagnostic();
    EXPECT_EQ(request->GetHandle(), reserved);
    EXPECT_EQ(f.gateway.reserveAttempts, 1u);
    ASSERT_EQ(request->GetSchemaVersion(), RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_VERSION_V6);
    EXPECT_EQ(f.subsystem.GetVirtualGeometryState(), VirtualGeometryMeshState::Ready);
    EXPECT_TRUE(f.subsystem.GetVirtualGeometryDiagnostic().empty());
    const auto& original = std::get<MeshUploadPayload>(base.request->GetPayload());
    const auto& payload = std::get<MeshUploadPayload>(request->GetPayload());
    ASSERT_TRUE(payload.virtualGeometry);
    const auto& meta = *payload.virtualGeometry;
    EXPECT_EQ(meta.meshDigest, f.desc.source.meshDigest);
    EXPECT_EQ(meta.materialId, 7u);
    EXPECT_EQ(meta.leaves.offset, (original.bytes.size() + 3u) & ~uint64{3});
    EXPECT_EQ(meta.leaves.size, sizeof(VirtualGeometryUploadLeaf));
    EXPECT_EQ(meta.triangles.offset, meta.leaves.offset + meta.leaves.size);
    ASSERT_EQ(meta.triangles.offset + sizeof(VirtualGeometryUploadTriangle), payload.bytes.size());
    ASSERT_GE(payload.bytes.size(), original.bytes.size());
    EXPECT_TRUE(std::equal(original.bytes.begin(), original.bytes.end(), payload.bytes.begin()));
    EXPECT_EQ(request->GetDeclaredPayloadBytes(), payload.bytes.size() + sizeof(MeshUploadSubmesh));
    EXPECT_EQ(f.budget->GetSnapshot().used.queued, request->GetDeclaredPayloadBytes());
    EXPECT_EQ(f.budget->GetSnapshot().used.decoded, 0u);
    constexpr uint64 committed = 2153;
    f.gateway.statuses.at(request->GetHandle()).committedContentRevision = committed;
    f.gateway.PublishTerminal(request->GetHandle(), RenderResourcePublicState::GPUReady);
    f.subsystem.DrainTerminalRenderRequests();
    const auto current = f.subsystem.GetVirtualGeometryPageActivity();
    ASSERT_TRUE(current);
    EXPECT_EQ(current->handle, request->GetHandle());
    EXPECT_EQ(current->committedContentRevision, committed);
    EXPECT_NE(current->sourceRevision, committed);
    ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh, RenderResourceContentOperation::Replace));
    EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
    const auto replacement = f.Wait();
    EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
    ASSERT_TRUE(replacement);
    EXPECT_EQ(replacement->GetOperation(), RenderResourceContentOperation::Replace);
    EXPECT_FALSE(std::get<MeshUploadPayload>(replacement->GetPayload()).virtualGeometry);
    f.mesh->SetMesh(f.mesh->GetMesh());
    VirtualGeometryUploadTriangle face{};
    std::memcpy(&face, payload.bytes.data() + meta.triangles.offset, sizeof(face));
    EXPECT_EQ(face.indices, (std::array<uint32, 3>{2, 0, 1}));
    EXPECT_EQ(face.leafIndex, 0u);
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerDoesNotBlockAnUnrelatedMeshOrOutliveShutdown)
{
    VirtualGeometryProducerCase f;
    ASSERT_NO_FATAL_FAILURE(f.Prepare());
    ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
    ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
    ResourceHandle<MeshResource> other(new MeshResource());
    other->SetId(GenerateResourceId("ordinary-unrelated-mesh"));
    ASSERT_NE(other.GetId(), f.mesh.GetId());
    other->SetMesh(f.mesh->GetMesh());
    ASSERT_TRUE(f.subsystem.PublishRenderResource(other));
    f.subsystem.Tick(0.0f);
    ASSERT_EQ(f.gateway.acceptedCount, 1u);
    const auto id = AssetId{other.GetId()};
    ASSERT_TRUE(f.gateway.assets.contains(id));
    const auto handle = f.gateway.assets.at(id);
    const auto selected = f.gateway.assets.find(AssetId{f.mesh.GetId()});
    ASSERT_NE(selected, f.gateway.assets.end());
    EXPECT_LT(selected->second.slot, handle.slot);
    EXPECT_EQ(f.gateway.QueryResourceStatus(selected->second).state, RenderResourcePublicState::Reserved);
    const auto request = f.gateway.GetAcceptedRequest(handle).lock();
    ASSERT_TRUE(request);
    EXPECT_FALSE(std::get<MeshUploadPayload>(request->GetPayload()).virtualGeometry);
    f.gateway.PublishTerminal(handle, RenderResourcePublicState::GPUReady);
    f.subsystem.DrainTerminalRenderRequests();
    f.subsystem.BeginRenderShutdown();
    EXPECT_EQ(f.subsystem.GetVirtualGeometryState(), VirtualGeometryMeshState::Closed);
    EXPECT_EQ(f.budget->GetSnapshot().used.decoded, 0u);
    EXPECT_EQ(f.budget->GetSnapshot().used.io, 0u);
    EXPECT_EQ(f.gateway.acceptedCount, 1u);
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerWaitsForExactReservationBeforePumping)
{
    VirtualGeometryProducerCase f;
    ASSERT_NO_FATAL_FAILURE(f.Prepare());
    ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
    constexpr uint32 RVX_RESERVE_PRESSURE_TICKS = 121;
    f.gateway.reservePressureCount = RVX_RESERVE_PRESSURE_TICKS;
    ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
    for (uint32 tick = 0; tick < RVX_RESERVE_PRESSURE_TICKS; ++tick)
        f.subsystem.Tick(0.0f);
    EXPECT_EQ(f.gateway.reserveAttempts, RVX_RESERVE_PRESSURE_TICKS);
    EXPECT_EQ(f.gateway.enqueueAttempts, 0u);
    EXPECT_EQ(f.subsystem.GetVirtualGeometryState(), VirtualGeometryMeshState::Streaming);
    const auto waiting = f.budget->GetSnapshot();
    EXPECT_EQ(waiting.peak.io, 0u);
    EXPECT_EQ(waiting.peak.decoded, 0u);

    f.subsystem.Tick(0.0f);
    const auto handle = f.gateway.assets.at(AssetId{f.mesh.GetId()});
    EXPECT_EQ(f.gateway.QueryResourceStatus(handle).state, RenderResourcePublicState::Reserved);
    EXPECT_EQ(f.gateway.enqueueAttempts, 0u);
    EXPECT_EQ(f.budget->GetSnapshot().peak.decoded, 0u);
    const auto request = f.Wait();
    ASSERT_TRUE(request) << f.subsystem.GetVirtualGeometryDiagnostic();
    EXPECT_EQ(request->GetHandle(), handle);
    EXPECT_EQ(request->GetSchemaVersion(), RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_VERSION_V6);
    EXPECT_EQ(f.gateway.reserveAttempts, RVX_RESERVE_PRESSURE_TICKS + 1u);
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerRetainsOrdinaryMeshOnBadInput)
{
    using Data = VirtualGeometryProducerCase::Data;
    for (const auto variant : {Data::BadPayload, Data::WrongIndices, Data::WrongMaterial, Data::Valid})
    {
        VirtualGeometryProducerCase f;
        ASSERT_NO_FATAL_FAILURE(f.Prepare(variant));
        if (variant == Data::Valid)
            f.desc.path += ".missing";
        EXPECT_EQ(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error), variant != Data::Valid);
        ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
        const auto request = f.Wait();
        ASSERT_TRUE(request);
        EXPECT_FALSE(std::get<MeshUploadPayload>(request->GetPayload()).virtualGeometry);
        EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
        EXPECT_EQ(f.subsystem.GetVirtualGeometryState(), VirtualGeometryMeshState::Fallback);
        EXPECT_FALSE(f.subsystem.GetVirtualGeometryDiagnostic().empty());
    }
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerDoesNotPromoteOtherGenerations)
{
    enum class Scenario { Disabled, WrongRoot, Reset, Replace, Superseded, Stale };
    for (const auto scenario : {Scenario::Disabled, Scenario::WrongRoot, Scenario::Reset,
                                Scenario::Replace, Scenario::Superseded, Scenario::Stale})
    {
        VirtualGeometryProducerCase f;
        ASSERT_NO_FATAL_FAILURE(f.Prepare());
        if (scenario == Scenario::WrongRoot)
            f.desc.source.modelDigest[0] ^= 1u;
        if (scenario != Scenario::Disabled)
            ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error)) << f.error;
        const auto create = RenderResourceContentOperation::Create;
        const auto replace = RenderResourceContentOperation::Replace;
        ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh, scenario == Scenario::Replace ? replace : create));
        EXPECT_FALSE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
        if (scenario == Scenario::Reset || scenario == Scenario::Superseded || scenario == Scenario::Stale)
        {
            f.subsystem.Tick(0.0f);
            ASSERT_EQ(f.gateway.acceptedCount, 0u);
            if (scenario == Scenario::Reset)
                f.mesh->SetLODMeshes(f.mesh->GetLODMeshes());
            else
            {
                if (scenario == Scenario::Stale)
                    f.budget->Invalidate();
                ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh,
                    scenario == Scenario::Stale ? create : replace));
            }
        }
        const auto request = f.Wait();
        ASSERT_TRUE(request);
        EXPECT_FALSE(std::get<MeshUploadPayload>(request->GetPayload()).virtualGeometry);
        EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
        if (scenario == Scenario::Disabled)
            EXPECT_EQ(f.subsystem.GetVirtualGeometryState(), VirtualGeometryMeshState::Closed);
    }
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerFallsBackUnderBudgetAndGatewayPressure)
{
    for (const int scenario : {0, 1, 2, 3})
    {
        VirtualGeometryProducerCase f;
        ASSERT_NO_FATAL_FAILURE(f.Prepare());
        const auto base = RenderUploadRequestBuilder::Build(*f.mesh, {1, 1}, 1, {});
        ASSERT_TRUE(base.request);
        if (scenario == 0)
            f.budget->SetLimits({.queued = base.request->GetDeclaredPayloadBytes()});
        else if (scenario == 1)
            f.budget->SetLimits({.decoded = 1});
        else
        {
            f.gateway.pressureCount = 1;
            f.gateway.pressureCode = scenario == 2 ? RenderUploadEnqueueCode::PayloadTooLarge
                                                   : RenderUploadEnqueueCode::QueueFullByBytes;
        }
        ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
        ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
        const auto request = f.Wait();
        ASSERT_TRUE(request);
        EXPECT_FALSE(std::get<MeshUploadPayload>(request->GetPayload()).virtualGeometry);
        EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
        EXPECT_EQ(request->GetDeclaredPayloadBytes(), base.request->GetDeclaredPayloadBytes());
        EXPECT_EQ(f.budget->GetSnapshot().used.queued, request->GetDeclaredPayloadBytes());
        EXPECT_EQ(f.subsystem.GetVirtualGeometryState(), VirtualGeometryMeshState::Fallback);
        EXPECT_FALSE(f.subsystem.GetVirtualGeometryDiagnostic().empty());
    }
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerRetriesWithoutBlockingSmallerUploads)
{
    for (const auto code : {RenderUploadEnqueueCode::QueueFullByCount,
                            RenderUploadEnqueueCode::QueueFullByBytes})
    {
        SCOPED_TRACE(static_cast<uint32>(code));
        VirtualGeometryProducerCase f;
        ASSERT_NO_FATAL_FAILURE(f.Prepare());
        f.desc.maxEnqueueRetries = 121;
        ASSERT_FALSE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
        EXPECT_NE(f.error.find("120"), std::string::npos);
        f.desc.maxEnqueueRetries = 2;
        ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
        f.gateway.pressureCode = code;
        f.gateway.pressureCount = 2;
        f.gateway.pressureOnlyVirtual = true;
        ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
        ASSERT_TRUE(f.WaitForFirstEnqueue());
        ASSERT_EQ(f.gateway.enqueueAttempts, 1u);
        ASSERT_EQ(f.gateway.acceptedCount, 0u);
        const auto retained = f.gateway.pressuredVirtualRequest.lock();
        ASSERT_TRUE(retained);
        ASSERT_EQ(retained->GetSchemaVersion(), RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_VERSION_V6);
        const auto handle = retained->GetHandle();
        const auto first = f.subsystem.GetVirtualGeometryPageActivity();
        ASSERT_TRUE(first);
        ASSERT_EQ(first->handle, handle);
        EXPECT_EQ(first->committedContentRevision, 0u);
        EXPECT_EQ(first->enqueueRetries, 0u);
        EXPECT_GT(first->waitTicks, 0u);
        EXPECT_EQ(f.budget->GetSnapshot().used.queued, retained->GetDerivedPayloadBytes());

        ResourceHandle<MeshResource> other(new MeshResource());
        other->SetId(GenerateResourceId("vg-pressure-fifo-after"));
        other->SetMesh(f.mesh->GetMesh());
        ASSERT_TRUE(f.subsystem.PublishRenderResource(other));
        f.subsystem.Tick(0.0f);
        EXPECT_EQ(f.gateway.enqueueAttempts, 3u);
        EXPECT_EQ(f.gateway.acceptedCount, 1u);
        const auto otherHandle = f.gateway.assets.at(AssetId{other.GetId()});
        EXPECT_LT(handle.slot, otherHandle.slot);
        const auto ordinary = f.gateway.GetAcceptedRequest(otherHandle).lock();
        ASSERT_TRUE(ordinary);
        EXPECT_FALSE(std::get<MeshUploadPayload>(ordinary->GetPayload()).virtualGeometry);
        EXPECT_LT(ordinary->GetDerivedPayloadBytes(), retained->GetDerivedPayloadBytes());
        EXPECT_EQ(f.budget->GetSnapshot().used.queued,
                  ordinary->GetDerivedPayloadBytes() + retained->GetDerivedPayloadBytes());
        EXPECT_EQ(f.gateway.pressuredVirtualRequest.lock(), retained);
        const auto second = f.subsystem.GetVirtualGeometryPageActivity();
        ASSERT_TRUE(second);
        EXPECT_EQ(second->handle, handle);
        EXPECT_EQ(second->enqueueRetries, 1u);
        EXPECT_EQ(second->waitTicks, first->waitTicks);

        f.subsystem.Tick(0.0f);
        EXPECT_EQ(f.gateway.enqueueAttempts, 4u);
        EXPECT_EQ(f.gateway.acceptedCount, 2u);
        EXPECT_EQ(f.gateway.GetAcceptedRequest(handle).lock(), retained);
        const auto accepted = f.subsystem.GetVirtualGeometryPageActivity();
        ASSERT_TRUE(accepted);
        EXPECT_EQ(accepted->enqueueRetries, 2u);
        EXPECT_EQ(accepted->waitTicks, first->waitTicks);
        EXPECT_EQ(f.subsystem.GetVirtualGeometryState(), VirtualGeometryMeshState::Ready);
    }
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerStopsOnRetryExhaustionOrHardRejection)
{
    for (const auto code : {RenderUploadEnqueueCode::QueueFullByCount,
                            RenderUploadEnqueueCode::PayloadTooLarge, RenderUploadEnqueueCode::InvalidRequest})
    {
        SCOPED_TRACE(static_cast<uint32>(code));
        VirtualGeometryProducerCase f;
        ASSERT_NO_FATAL_FAILURE(f.Prepare());
        f.desc.maxEnqueueRetries = 1;
        ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
        const bool temporary = code == RenderUploadEnqueueCode::QueueFullByCount;
        f.gateway.pressureCode = code;
        f.gateway.pressureCount = temporary ? 2u : 1u;
        ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
        ASSERT_TRUE(f.WaitForFirstEnqueue());
        const auto handle = f.gateway.assets.at(AssetId{f.mesh.GetId()});
        if (temporary)
        {
            ASSERT_EQ(f.subsystem.GetVirtualGeometryState(), VirtualGeometryMeshState::Ready);
            ASSERT_FALSE(f.gateway.pressuredVirtualRequest.expired());
            f.subsystem.Tick(0.0f);
        }
        EXPECT_EQ(f.gateway.enqueueAttempts, temporary ? 2u : 1u);
        ASSERT_EQ(f.gateway.acceptedCount, 0u);
        EXPECT_EQ(f.subsystem.GetVirtualGeometryState(), VirtualGeometryMeshState::Fallback);
        EXPECT_TRUE(f.gateway.pressuredVirtualRequest.expired());
        EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
        EXPECT_EQ(f.budget->GetSnapshot().used.queued, 0u);
        const char* reason = temporary ? "retry limit exhausted"
            : code == RenderUploadEnqueueCode::PayloadTooLarge ? "payload limit" : "as invalid";
        EXPECT_NE(f.subsystem.GetVirtualGeometryDiagnostic().find(reason), std::string::npos);

        const auto ordinary = f.Wait();
        ASSERT_TRUE(ordinary);
        EXPECT_EQ(ordinary->GetHandle(), handle);
        EXPECT_FALSE(std::get<MeshUploadPayload>(ordinary->GetPayload()).virtualGeometry);
    }
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerDoesNotRetryExpiredOrReplacedUploads)
{
    enum class Invalidation { Budget, Source, Unload, Replacement, Shutdown };
    for (const auto invalidation : {Invalidation::Budget, Invalidation::Source,
                                    Invalidation::Unload, Invalidation::Replacement, Invalidation::Shutdown})
    {
        SCOPED_TRACE(static_cast<uint32>(invalidation));
        VirtualGeometryProducerCase f;
        ASSERT_NO_FATAL_FAILURE(f.Prepare());
        f.desc.maxEnqueueRetries = 2;
        ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
        f.gateway.pressureCount = 1;
        ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
        ASSERT_TRUE(f.WaitForFirstEnqueue());
        auto original = f.gateway.pressuredVirtualRequest.lock();
        ASSERT_TRUE(original);
        const auto handle = original->GetHandle();
        const auto revision = original->GetSourceRevision();
        original.reset();
        if (invalidation == Invalidation::Budget)
            f.budget->Invalidate();
        else if (invalidation == Invalidation::Source)
            f.mesh->SetLODMeshes(f.mesh->GetLODMeshes());
        else if (invalidation == Invalidation::Unload)
        {
            auto& cache = f.subsystem.GetManager().GetCache();
            cache.Store(f.mesh.Get());
            ASSERT_TRUE(cache.Remove(f.mesh.GetId()));
        }
        else if (invalidation == Invalidation::Replacement)
            ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh, RenderResourceContentOperation::Replace));
        else
            f.subsystem.BeginRenderShutdown();
        f.subsystem.Tick(0.0f);
        f.subsystem.DrainTerminalRenderRequests();
        EXPECT_TRUE(f.gateway.pressuredVirtualRequest.expired());
        EXPECT_FALSE(f.subsystem.GetVirtualGeometryPageActivity());
        if (invalidation == Invalidation::Source)
        {
            EXPECT_EQ(f.gateway.enqueueAttempts, 1u);
            EXPECT_EQ(f.gateway.releaseAttempts, 0u);
            EXPECT_EQ(f.subsystem.GetVirtualGeometryState(), VirtualGeometryMeshState::Fallback);
            const auto ordinary = f.Wait();
            ASSERT_TRUE(ordinary);
            EXPECT_EQ(ordinary->GetHandle(), handle);
            EXPECT_EQ(ordinary->GetSourceRevision(), revision);
            EXPECT_FALSE(std::get<MeshUploadPayload>(ordinary->GetPayload()).virtualGeometry);
        }
        else if (invalidation == Invalidation::Replacement)
        {
            ASSERT_EQ(f.gateway.enqueueAttempts, 2u);
            ASSERT_EQ(f.gateway.acceptedCount, 1u);
            const auto replacement = f.gateway.GetAcceptedRequest(handle).lock();
            ASSERT_TRUE(replacement);
            EXPECT_EQ(replacement->GetOperation(), RenderResourceContentOperation::Create);
            EXPECT_GT(replacement->GetSourceRevision(), revision);
            EXPECT_FALSE(std::get<MeshUploadPayload>(replacement->GetPayload()).virtualGeometry);
        }
        else
        {
            EXPECT_EQ(f.gateway.enqueueAttempts, 1u);
            EXPECT_EQ(f.gateway.acceptedCount, 0u);
            EXPECT_FALSE(f.gateway.GetAcceptedRequest(handle).lock());
            if (invalidation != Invalidation::Shutdown)
                EXPECT_EQ(f.subsystem.GetVirtualGeometryState(), VirtualGeometryMeshState::Fallback);
        }
    }
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerKeepsUnacceptedReservationWithIssuingGateway)
{
    FakeResourceGateway successor;
    VirtualGeometryProducerCase f;
    ASSERT_NO_FATAL_FAILURE(f.Prepare());
    f.desc.maxEnqueueRetries = 2;
    ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
    f.gateway.pressureCount = 1;
    ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
    ASSERT_TRUE(f.WaitForFirstEnqueue());
    auto original = f.gateway.pressuredVirtualRequest.lock();
    ASSERT_TRUE(original);
    const auto handle = original->GetHandle();
    const auto originalBytes = original->GetDerivedPayloadBytes();
    original.reset();

    ResourceHandle<MeshResource> otherMesh(new MeshResource());
    otherMesh->SetId(GenerateResourceId("vg-other-gateway"));
    otherMesh->SetMesh(f.mesh->GetMesh());
    const auto other = successor.ReserveResource(AssetId{otherMesh.GetId()}, RenderResourceKind::Mesh);
    ASSERT_EQ(other.code, RenderResourceReserveCode::Reserved);
    ASSERT_EQ(other.handle, handle);

    const auto rejections = f.subsystem.GetRenderResourceStats().gatewayRejections;
    f.subsystem.SetRenderResourceGateway(&f.gateway);
    EXPECT_EQ(f.subsystem.GetRenderResourceStats().gatewayRejections, rejections);
    f.subsystem.SetRenderResourceGateway(&successor);
    EXPECT_EQ(f.subsystem.GetRenderResourceStats().gatewayRejections, rejections + 1u);
    EXPECT_EQ(f.subsystem.GetVirtualGeometryState(), VirtualGeometryMeshState::Ready);
    EXPECT_TRUE(f.subsystem.GetVirtualGeometryPageActivity());
    EXPECT_FALSE(f.gateway.pressuredVirtualRequest.expired());
    EXPECT_EQ(f.budget->GetSnapshot().used.queued, originalBytes);

    auto& cache = f.subsystem.GetManager().GetCache();
    cache.Store(f.mesh.Get());
    ASSERT_TRUE(cache.Remove(f.mesh.GetId()));
    f.subsystem.Tick(0.0f);
    EXPECT_EQ(f.gateway.enqueueAttempts, 1u);
    EXPECT_EQ(f.gateway.releaseAttempts, 1u);
    EXPECT_EQ(f.gateway.QueryResourceStatus(handle).state, RenderResourcePublicState::Evicting);
    EXPECT_TRUE(f.gateway.pressuredVirtualRequest.expired());
    EXPECT_EQ(f.budget->GetSnapshot().used.queued, 0u);

    f.subsystem.SetRenderResourceGateway(&successor);
    EXPECT_EQ(f.subsystem.GetRenderResourceStats().gatewayRejections, rejections + 2u);
    EXPECT_EQ(successor.enqueueAttempts, 0u);
    EXPECT_EQ(successor.releaseAttempts, 0u);
    EXPECT_EQ(successor.QueryResourceStatus(handle).state, RenderResourcePublicState::Reserved);

    f.gateway.PublishTerminal(handle, RenderResourcePublicState::Released);
    f.subsystem.SetRenderResourceGateway(&successor);
    EXPECT_EQ(f.subsystem.GetRenderResourceStats().gatewayRejections, rejections + 2u);
    ASSERT_TRUE(f.subsystem.PublishRenderResource(otherMesh));
    f.subsystem.Tick(0.0f);
    EXPECT_EQ(f.gateway.enqueueAttempts, 1u);
    EXPECT_EQ(successor.acceptedCount, 1u);
    ASSERT_FALSE(successor.GetAcceptedRequest(handle).expired());
    EXPECT_GT(f.budget->GetSnapshot().used.queued, 0u);
    successor.PublishTerminal(handle, RenderResourcePublicState::GPUReady);
    f.subsystem.DrainTerminalRenderRequests();
    EXPECT_EQ(f.budget->GetSnapshot().used.queued, 0u);

    cache.Store(otherMesh.Get());
    ASSERT_TRUE(cache.Remove(otherMesh.GetId()));
    f.subsystem.Tick(0.0f);
    EXPECT_EQ(f.gateway.releaseAttempts, 1u);
    EXPECT_EQ(successor.releaseAttempts, 1u);
    EXPECT_EQ(successor.QueryResourceStatus(handle).state, RenderResourcePublicState::Evicting);
    successor.PublishTerminal(handle, RenderResourcePublicState::Released);
    f.subsystem.DrainTerminalRenderRequests();
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerKeepsAcceptedUploadWithIssuingGateway)
{
    FakeResourceGateway successor;
    VirtualGeometryProducerCase f;
    ASSERT_NO_FATAL_FAILURE(f.Prepare());
    ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
    ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
    auto request = f.Wait();
    ASSERT_TRUE(request) << f.subsystem.GetVirtualGeometryDiagnostic();
    ASSERT_EQ(request->GetSchemaVersion(), RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_VERSION_V6);
    const auto handle = request->GetHandle();
    const auto bytes = request->GetDerivedPayloadBytes();
    const auto retained = f.gateway.GetAcceptedRequest(handle);
    request.reset();

    const auto other = successor.ReserveResource(AssetId{GenerateResourceId("vg-terminal-in-other-gateway")},
                                                 RenderResourceKind::Mesh);
    ASSERT_EQ(other.code, RenderResourceReserveCode::Reserved);
    ASSERT_EQ(other.handle, handle);
    successor.PublishTerminal(handle, RenderResourcePublicState::GPUReady);

    const auto rejections = f.subsystem.GetRenderResourceStats().gatewayRejections;
    f.subsystem.SetRenderResourceGateway(nullptr);
    f.subsystem.SetRenderResourceGateway(&successor);
    f.subsystem.DrainTerminalRenderRequests();
    EXPECT_EQ(f.subsystem.GetRenderResourceStats().gatewayRejections, rejections + 2u);
    EXPECT_FALSE(retained.expired());
    EXPECT_EQ(f.budget->GetSnapshot().used.queued, bytes);
    EXPECT_EQ(f.gateway.QueryResourceStatus(handle).state, RenderResourcePublicState::UploadQueued);
    EXPECT_EQ(successor.releaseAttempts, 0u);

    f.gateway.PublishTerminal(handle, RenderResourcePublicState::GPUReady);
    EXPECT_FALSE(retained.expired());
    EXPECT_EQ(f.budget->GetSnapshot().used.queued, bytes);
    EXPECT_EQ(f.subsystem.GetRenderResourceStats().retainedRequestCount, 1u);
    f.subsystem.DrainTerminalRenderRequests();
    EXPECT_TRUE(retained.expired());
    EXPECT_EQ(f.budget->GetSnapshot().used.queued, 0u);

    // The upload lease has retired, but the live resource still belongs to the original gateway.
    f.subsystem.SetRenderResourceGateway(&successor);
    EXPECT_EQ(f.subsystem.GetRenderResourceStats().gatewayRejections, rejections + 3u);
    auto& cache = f.subsystem.GetManager().GetCache();
    cache.Store(f.mesh.Get());
    ASSERT_TRUE(cache.Remove(f.mesh.GetId()));
    f.subsystem.Tick(0.0f);
    EXPECT_EQ(f.gateway.releaseAttempts, 1u);
    EXPECT_EQ(successor.releaseAttempts, 0u);
    EXPECT_EQ(successor.QueryResourceStatus(handle).state, RenderResourcePublicState::GPUReady);
    f.gateway.PublishTerminal(handle, RenderResourcePublicState::Released);
    f.subsystem.SetRenderResourceGateway(&successor);
    EXPECT_EQ(f.subsystem.GetRenderResourceStats().gatewayRejections, rejections + 3u);
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerRequiresIssuingGatewayProofAfterInvalidStatus)
{
    FakeResourceGateway successor;
    VirtualGeometryProducerCase f;
    ASSERT_NO_FATAL_FAILURE(f.Prepare());
    ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
    ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
    auto request = f.Wait();
    ASSERT_TRUE(request);
    const auto handle = request->GetHandle();
    const auto bytes = request->GetDerivedPayloadBytes();
    const auto retained = f.gateway.GetAcceptedRequest(handle);
    request.reset();
    // Only the subsystem now owns the upload lease. A missing status on the
    // issuing gateway cannot turn the successor's equal handle into a receipt.
    ASSERT_EQ(f.gateway.acceptedRequests.erase(handle), 1u);
    const auto other = successor.ReserveResource(AssetId{GenerateResourceId("vg-alias")},
                                                 RenderResourceKind::Mesh);
    ASSERT_EQ(handle, other.handle);
    successor.PublishTerminal(handle, RenderResourcePublicState::GPUReady);
    auto& status = f.gateway.statuses.at(handle);
    const auto queued = status;
    status = {};
    const auto rejected = f.subsystem.GetRenderResourceStats().gatewayRejections;
    f.subsystem.DrainTerminalRenderRequests();
    f.subsystem.SetRenderResourceGateway(&successor);
    EXPECT_EQ(f.subsystem.GetRenderResourceStats().gatewayRejections, rejected + 1u);
    EXPECT_FALSE(retained.expired());
    EXPECT_EQ(f.budget->GetSnapshot().used.queued, bytes);
    EXPECT_EQ(f.subsystem.GetRenderResourceStats().retainedRequestCount, 1u);
    status = queued;
    f.gateway.PublishTerminal(handle, RenderResourcePublicState::Released);
    f.subsystem.DrainTerminalRenderRequests();
    EXPECT_TRUE(retained.expired());
    EXPECT_EQ(f.budget->GetSnapshot().used.queued, 0u);
    f.subsystem.SetRenderResourceGateway(&successor);
    EXPECT_EQ(f.subsystem.GetRenderResourceStats().gatewayRejections, rejected + 1u);
    EXPECT_EQ(successor.releaseAttempts, 0u);
}

TEST(ResourceRuntimePolicyValidation, OrdinaryGatewaySwitchRequiresRetirementAndPreservesTheNewMesh)
{
    FakeResourceGateway successor;
    VirtualGeometryProducerCase f;
    ASSERT_NO_FATAL_FAILURE(f.Prepare());
    ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
    auto first = f.Wait();
    ASSERT_TRUE(first);
    const auto handle = first->GetHandle();
    first.reset();
    f.gateway.PublishTerminal(handle, RenderResourcePublicState::GPUReady);
    f.subsystem.DrainTerminalRenderRequests();
    EXPECT_FALSE(f.subsystem.TrySetRenderResourceGateway(&successor));

    auto& cache = f.subsystem.GetManager().GetCache();
    cache.Store(f.mesh.Get());
    ASSERT_TRUE(cache.Remove(f.mesh.GetId()));
    f.subsystem.Tick(0.0f);
    ASSERT_EQ(f.gateway.releaseAttempts, 1u);
    EXPECT_FALSE(f.subsystem.TrySetRenderResourceGateway(nullptr));
    auto& status = f.gateway.statuses.at(handle);
    status = {};
    EXPECT_FALSE(f.subsystem.TrySetRenderResourceGateway(&successor));
    status.code = RenderResourceStatusCode::StaleGeneration;
    ASSERT_TRUE(f.subsystem.TrySetRenderResourceGateway(&successor));

    ResourceHandle<MeshResource> next(new MeshResource());
    next->SetId(f.mesh.GetId());
    next->SetMesh(f.mesh->GetMesh());
    successor.pressureCount = 1;
    ASSERT_TRUE(f.subsystem.PublishRenderResource(next));
    f.subsystem.Tick(0.0f);
    ASSERT_EQ(successor.enqueueAttempts, 1u);
    ASSERT_EQ(successor.QueryResourceStatus(handle).state, RenderResourcePublicState::Reserved);
    EXPECT_FALSE(f.subsystem.TrySetRenderResourceGateway(&f.gateway));
    // A delayed eviction of a previous CPU instance cannot cancel the
    // successor's upload even if both the asset and numeric handle match.
    cache.Store(f.mesh.Get());
    ASSERT_TRUE(cache.Remove(f.mesh.GetId()));
    f.subsystem.Tick(0.0f);
    EXPECT_EQ(successor.acceptedCount, 1u);
    EXPECT_EQ(successor.releaseAttempts, 0u);
    successor.PublishTerminal(handle, RenderResourcePublicState::GPUReady);
    f.subsystem.DrainTerminalRenderRequests();
    cache.Store(next.Get());
    ASSERT_TRUE(cache.Remove(next.GetId()));
    f.subsystem.Tick(0.0f);
    EXPECT_EQ(successor.releaseAttempts, 1u);
    EXPECT_FALSE(f.subsystem.TrySetRenderResourceGateway(nullptr));
    successor.PublishTerminal(handle, RenderResourcePublicState::Released);
    EXPECT_TRUE(f.subsystem.TrySetRenderResourceGateway(nullptr));
}

TEST(ResourceRuntimePolicyValidation, GatewayUnknownReservationRemainsReleasableOnUnload)
{
    FakeResourceGateway successor;
    VirtualGeometryProducerCase f;
    ASSERT_NO_FATAL_FAILURE(f.Prepare());
    f.desc.maxEnqueueRetries = 2;
    ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
    f.gateway.pressureCount = 1;
    ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
    ASSERT_TRUE(f.WaitForFirstEnqueue());
    const auto handle = f.gateway.assets.at(AssetId{f.mesh.GetId()});
    auto& status = f.gateway.statuses.at(handle);
    const auto reserved = status;
    status = {};
    f.subsystem.Tick(0.0f);
    EXPECT_FALSE(f.subsystem.TrySetRenderResourceGateway(&successor));
    EXPECT_EQ(f.gateway.enqueueAttempts, 1u);
    status = reserved;
    auto& cache = f.subsystem.GetManager().GetCache();
    cache.Store(f.mesh.Get());
    ASSERT_TRUE(cache.Remove(f.mesh.GetId()));
    f.subsystem.Tick(0.0f);
    EXPECT_EQ(f.gateway.releaseAttempts, 1u);
    EXPECT_EQ(status.state, RenderResourcePublicState::Evicting);
    EXPECT_EQ(f.budget->GetSnapshot().used.queued, 0u);
    EXPECT_FALSE(f.subsystem.TrySetRenderResourceGateway(&successor));
    f.gateway.PublishTerminal(handle, RenderResourcePublicState::Released);
    EXPECT_TRUE(f.subsystem.TrySetRenderResourceGateway(&successor));
}

TEST(ResourceRuntimePolicyValidation, GatewayRejectedReplacementPreservesOriginalOwner)
{
    for (bool rejectedAfterAdmission : {false, true})
    {
        SCOPED_TRACE(rejectedAfterAdmission);
        FakeResourceGateway successor;
        VirtualGeometryProducerCase f;
        ASSERT_NO_FATAL_FAILURE(f.Prepare());
        ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
        auto first = f.Wait();
        ASSERT_TRUE(first);
        const auto handle = first->GetHandle();
        first.reset();
        f.gateway.PublishTerminal(handle, RenderResourcePublicState::GPUReady);
        f.subsystem.DrainTerminalRenderRequests();

        ResourceHandle<MeshResource> replacement(new MeshResource());
        replacement->SetId(f.mesh.GetId());
        replacement->SetMesh(f.mesh->GetMesh());
        if (!rejectedAfterAdmission)
        {
            f.gateway.pressureCount = 1;
            f.gateway.pressureCode = RenderUploadEnqueueCode::PayloadTooLarge;
        }
        ASSERT_TRUE(f.subsystem.PublishRenderResource(replacement, RenderResourceContentOperation::Replace));
        f.subsystem.Tick(0.0f);
        ASSERT_EQ(f.gateway.enqueueAttempts, 2u);
        ASSERT_EQ(f.gateway.acceptedCount, rejectedAfterAdmission ? 2u : 1u);
        if (rejectedAfterAdmission)
            f.gateway.PublishTerminal(handle, RenderResourcePublicState::GPUReady,
                                      RenderResourceFailureCode::ResourceCreationFailed);
        auto& cache = f.subsystem.GetManager().GetCache();
        // A failed replacement may be unloaded before Tick drains the gateway.
        cache.Store(replacement.Get());
        ASSERT_TRUE(cache.Remove(replacement.GetId()));
        f.subsystem.Tick(0.0f);
        EXPECT_EQ(f.gateway.releaseAttempts, 0u);
        EXPECT_EQ(f.budget->GetSnapshot().used.queued, 0u);
        EXPECT_FALSE(f.subsystem.TrySetRenderResourceGateway(&successor));
        cache.Store(f.mesh.Get());
        ASSERT_TRUE(cache.Remove(f.mesh.GetId()));
        f.subsystem.Tick(0.0f);
        EXPECT_EQ(f.gateway.releaseAttempts, 1u);
        EXPECT_EQ(f.gateway.QueryResourceStatus(handle).state, RenderResourcePublicState::Evicting);
        f.gateway.PublishTerminal(handle, RenderResourcePublicState::Released);
        EXPECT_TRUE(f.subsystem.TrySetRenderResourceGateway(&successor));
    }
}

TEST(ResourceRuntimePolicyValidation, GatewaySuccessfulReplacementTransfersUnloadIdentityOnlyAfterCommit)
{
    FakeResourceGateway successor;
    VirtualGeometryProducerCase f;
    ASSERT_NO_FATAL_FAILURE(f.Prepare());
    ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
    auto first = f.Wait();
    ASSERT_TRUE(first);
    const auto handle = first->GetHandle();
    first.reset();
    f.gateway.PublishTerminal(handle, RenderResourcePublicState::GPUReady);
    f.subsystem.DrainTerminalRenderRequests();
    ResourceHandle<MeshResource> next(new MeshResource());
    next->SetId(f.mesh.GetId());
    next->SetMesh(f.mesh->GetMesh());
    ASSERT_TRUE(f.subsystem.PublishRenderResource(next, RenderResourceContentOperation::Replace));
    f.subsystem.Tick(0.0f);
    ASSERT_EQ(f.gateway.acceptedCount, 2u);
    EXPECT_FALSE(f.subsystem.TrySetRenderResourceGateway(&successor));
    f.gateway.PublishTerminal(handle, RenderResourcePublicState::GPUReady);
    // BeforeUnload can arrive before the next terminal drain.

    auto& cache = f.subsystem.GetManager().GetCache();
    cache.Store(f.mesh.Get());
    ASSERT_TRUE(cache.Remove(f.mesh.GetId()));
    f.subsystem.Tick(0.0f);
    EXPECT_EQ(f.gateway.releaseAttempts, 0u);
    cache.Store(next.Get());
    ASSERT_TRUE(cache.Remove(next.GetId()));
    f.subsystem.Tick(0.0f);
    EXPECT_EQ(f.gateway.releaseAttempts, 1u);
    f.gateway.PublishTerminal(handle, RenderResourcePublicState::Released);
    EXPECT_TRUE(f.subsystem.TrySetRenderResourceGateway(&successor));
}

TEST(ResourceRuntimePolicyValidation, GatewayShutdownRefusesEvenSamePointerAndAllowsEmptyDetach)
{
    FakeResourceGateway successor;
    VirtualGeometryProducerCase f;
    ASSERT_NO_FATAL_FAILURE(f.Prepare());
    ASSERT_TRUE(f.subsystem.TrySetRenderResourceGateway(&f.gateway));
    ASSERT_TRUE(f.subsystem.TrySetRenderResourceGateway(nullptr));
    ASSERT_TRUE(f.subsystem.TrySetRenderResourceGateway(&f.gateway));
    f.subsystem.BeginRenderShutdown();
    const auto before = f.subsystem.GetRenderResourceStats().gatewayRejections;
    f.subsystem.SetRenderResourceGateway(&f.gateway);
    EXPECT_FALSE(f.subsystem.TrySetRenderResourceGateway(&successor));
    EXPECT_EQ(f.subsystem.GetRenderResourceStats().gatewayRejections, before + 2u);
    EXPECT_TRUE(f.subsystem.TrySetRenderResourceGateway(nullptr));
    EXPECT_TRUE(f.subsystem.ConfirmRenderBackendDrained());
}

TEST(ResourceRuntimePolicyValidation, VirtualGeometryProducerIgnoresLateUnloadOfOlderSameIdMesh)
{
    VirtualGeometryProducerCase f;
    ASSERT_NO_FATAL_FAILURE(f.Prepare());
    f.desc.maxEnqueueRetries = 1;
    ASSERT_TRUE(f.subsystem.ConfigureVirtualGeometry(f.desc, f.error));
    f.gateway.pressureCount = 1;
    ASSERT_TRUE(f.subsystem.PublishRenderResource(f.mesh));
    ASSERT_TRUE(f.WaitForFirstEnqueue());
    const auto exact = f.gateway.pressuredVirtualRequest.lock();
    ASSERT_TRUE(exact);

    ResourceHandle<MeshResource> old(new MeshResource());
    old->SetId(f.mesh.GetId());
    old->SetMesh(f.mesh->GetMesh());
    auto& cache = f.subsystem.GetManager().GetCache();
    cache.Store(old.Get());
    ASSERT_EQ(cache.Get(old.GetId()), old.Get());
    ASSERT_TRUE(cache.Remove(old.GetId()));

    f.subsystem.Tick(0.0f);
    EXPECT_EQ(f.gateway.releaseAttempts, 0u);
    EXPECT_EQ(f.gateway.enqueueAttempts, 2u);
    EXPECT_EQ(f.gateway.GetAcceptedRequest(exact->GetHandle()).lock(), exact);
    const auto activity = f.subsystem.GetVirtualGeometryPageActivity();
    ASSERT_TRUE(activity);
    EXPECT_EQ(activity->handle, exact->GetHandle());
    EXPECT_EQ(activity->enqueueRetries, 1u);
}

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
    EXPECT_FALSE(missingUVPayload.createInfo.hasAuthoredUV0);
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
    EXPECT_TRUE(authoredUVPayload.createInfo.hasAuthoredUV0);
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
    auto budget = std::make_shared<RenderWorkBudget>();
    ASSERT_TRUE(subsystem.SetRenderWorkBudget(budget));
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

    const auto queued = budget->GetSnapshot();
    EXPECT_EQ(queued.activeLeases, 2U);
    const auto textureClass = static_cast<size_t>(RenderWorkClass::Texture);
    const auto geometryClass = static_cast<size_t>(RenderWorkClass::Geometry);
    EXPECT_EQ(queued.byClass[geometryClass].queued,
              gateway.acceptedRequests.at(meshResolved.handle)->GetDerivedPayloadBytes());
    EXPECT_EQ(queued.byClass[textureClass].queued,
              gateway.acceptedRequests.at(textureResolved.handle)->GetDerivedPayloadBytes());
    EXPECT_TRUE(gateway.GetAcceptedRequest(materialResolved.handle).expired());
    gateway.PublishTerminal(textureResolved.handle,
                            RenderResourcePublicState::GPUReady);
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.enqueueAttempts, 3U);
    EXPECT_EQ(gateway.acceptedCount, 3U);

    const auto materialRequest =
        gateway.GetAcceptedRequest(materialResolved.handle).lock();
    ASSERT_NE(materialRequest, nullptr);
    EXPECT_GT(materialRequest->GetDerivedPayloadBytes(), 0U);
    EXPECT_EQ(budget->GetSnapshot().byClass[textureClass].queued,
              materialRequest->GetDerivedPayloadBytes());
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

namespace
{
    struct UploadBudgetScenario
    {
        FakeResourceGateway gateway;
        ResourceSubsystem subsystem;
        std::shared_ptr<RenderWorkBudget> budget = std::make_shared<RenderWorkBudget>();
        RenderTextureLoader loader;

        UploadBudgetScenario()
        {
            subsystem.SetRenderResourceGateway(&gateway);
        }

        ~UploadBudgetScenario()
        {
            // Keep failed assertions from leaving fake in-flight requests.
            if (subsystem.GetManager().IsInitialized())
            {
                for (const auto& [handle, status] : gateway.statuses)
                {
                    (void)status;
                    gateway.PublishTerminal(handle, RenderResourcePublicState::Released);
                }
                subsystem.Deinitialize();
            }
        }

        ResourceHandle<TextureResource> Texture(ResourceId id)
        {
            ResourceHandle<TextureResource> texture(loader.BuildTexture());
            texture->SetId(id);
            return texture;
        }
    };
}

TEST(ResourceRuntimePolicyValidation, UploadBudgetBindsOnOwnerBeforePublication)
{
    UploadBudgetScenario test;
    auto& subsystem = test.subsystem;
    const auto offThread = [&] { return subsystem.SetRenderWorkBudget(test.budget); };
    EXPECT_FALSE(std::async(std::launch::async, offThread).get());
    ASSERT_TRUE(subsystem.SetRenderWorkBudget(test.budget));
    subsystem.Initialize(MakeRenderResourceTestConfig(fs::current_path()), {});
    EXPECT_FALSE(std::async(std::launch::async, offThread).get());
    ASSERT_TRUE(subsystem.SetRenderWorkBudget(nullptr));
    ASSERT_TRUE(subsystem.SetRenderWorkBudget(test.budget));
    ASSERT_TRUE(subsystem.PublishRenderResource(test.Texture(301)));
    EXPECT_FALSE(subsystem.SetRenderWorkBudget(nullptr));
    EXPECT_FALSE(subsystem.SetRenderWorkBudget(std::make_shared<RenderWorkBudget>()));

    test.gateway.pressureCount = 1;
    subsystem.Tick(0.0f);
    const auto bytes = test.budget->GetSnapshot().used.queued;
    EXPECT_GT(bytes, 16U); // Includes the subresource table.
    EXPECT_EQ(test.budget->GetSnapshot().activeLeases, 1U);
    subsystem.Tick(0.0f);
    const auto handle = test.gateway.assets.at(AssetId{301});
    auto weak = test.gateway.GetAcceptedRequest(handle);
    auto retained = weak.lock();
    ASSERT_TRUE(retained);
    EXPECT_EQ(retained->GetDerivedPayloadBytes(), bytes);
    EXPECT_EQ(test.budget->GetSnapshot().peak.queued, bytes);
    EXPECT_EQ(subsystem.GetRenderResourceStats().uploadBudgetAdmissions, 1U);
    test.gateway.PublishTerminal(handle, RenderResourcePublicState::GPUReady);
    subsystem.DrainTerminalRenderRequests();
    EXPECT_EQ(subsystem.GetRenderResourceStats().retainedRequestCount, 0U);
    EXPECT_FALSE(subsystem.SetRenderWorkBudget(nullptr));
    subsystem.BeginRenderShutdown();
    EXPECT_FALSE(subsystem.SetRenderWorkBudget(test.budget));
    subsystem.Deinitialize();
    EXPECT_EQ(test.budget->GetSnapshot().used.queued, bytes);
    std::thread release([request = std::move(retained)]() mutable { request.reset(); });
    release.join();
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(test.budget->GetSnapshot().used.queued, 0U);
    EXPECT_EQ(test.budget->GetSnapshot().activeLeases, 0U);
}

TEST(ResourceRuntimePolicyValidation, UploadBudgetBusyRetriesOnlyUnbuiltResources)
{
    UploadBudgetScenario test;
    auto& subsystem = test.subsystem;
    auto& gateway = test.gateway;
    ASSERT_TRUE(subsystem.SetRenderWorkBudget(test.budget));
    subsystem.Initialize(MakeRenderResourceTestConfig(fs::current_path()), {});
    auto first = test.Texture(311);
    const auto probe = RenderUploadRequestBuilder::Build(*first, {1, 1}, 1, {});
    ASSERT_TRUE(probe.request);
    const auto bytes = probe.request->GetDerivedPayloadBytes();
    test.budget->SetLimits({.queued = bytes});
    ASSERT_TRUE(subsystem.PublishRenderResource(first));
    ASSERT_TRUE(subsystem.PublishRenderResource(test.Texture(312)));
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.acceptedCount, 1U);
    EXPECT_EQ(subsystem.GetRenderResourceStats().pendingResourceCount, 1U);
    EXPECT_EQ(subsystem.GetRenderResourceStats().pendingUploadCount, 0U);
    const auto handle = gateway.assets.at(AssetId{311});
    auto pin = gateway.GetAcceptedRequest(handle).lock();
    gateway.PublishTerminal(handle, RenderResourcePublicState::GPUReady);
    subsystem.Tick(0.0f);
    EXPECT_EQ(subsystem.GetRenderResourceStats().uploadBudgetBusy, 2U);
    EXPECT_EQ(gateway.acceptedCount, 1U);
    pin.reset();
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.reserveAttempts, 2U);
    EXPECT_EQ(gateway.acceptedCount, 2U);
    EXPECT_EQ(subsystem.GetRenderResourceStats().pendingResourceCount, 0U);
    EXPECT_EQ(subsystem.GetRenderResourceStats().uploadBudgetAdmissions, 2U);
    EXPECT_EQ(test.budget->GetSnapshot().peak.queued, bytes);
    EXPECT_EQ(test.budget->GetSnapshot().activeLeases, 1U);
    gateway.PublishTerminal(gateway.assets.at(AssetId{312}), RenderResourcePublicState::Failed);
    subsystem.DrainTerminalRenderRequests();
    EXPECT_EQ(test.budget->GetSnapshot().used.queued, 0U);
}

TEST(ResourceRuntimePolicyValidation, UploadBudgetOversizeAndQueueRejectionPreserveReadyGeneration)
{
    UploadBudgetScenario test;
    auto& subsystem = test.subsystem;
    auto& gateway = test.gateway;
    subsystem.Initialize(MakeRenderResourceTestConfig(fs::current_path()), {});
    ASSERT_TRUE(subsystem.SetRenderWorkBudget(test.budget));
    auto first = test.Texture(321);
    auto second = test.Texture(322);
    gateway.pressureCount = 1;
    gateway.pressureCode = RenderUploadEnqueueCode::PayloadTooLarge;
    ASSERT_TRUE(subsystem.PublishRenderResource(first));
    ASSERT_TRUE(subsystem.PublishRenderResource(second));
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.enqueueAttempts, 2U);
    EXPECT_EQ(gateway.acceptedCount, 1U);
    EXPECT_EQ(gateway.releaseAttempts, 1U);
    EXPECT_EQ(subsystem.GetRenderResourceStats().uploadQueueTooLarge, 1U);
    EXPECT_EQ(subsystem.GetDiagnosticsSnapshot().pendingRollbackCount, 1U);
    EXPECT_EQ(test.budget->GetSnapshot().activeLeases, 2U);
    const AssetId asset{322};
    const auto handle = gateway.assets.at(asset);
    gateway.PublishTerminal(handle, RenderResourcePublicState::GPUReady);
    subsystem.DrainTerminalRenderRequests();
    EXPECT_EQ(test.budget->GetSnapshot().used.queued, 0U);

    test.budget->SetLimits({.queued = 1});
    ASSERT_TRUE(subsystem.PublishRenderResource(second, RenderResourceContentOperation::Replace));
    ASSERT_TRUE(subsystem.PublishRenderResource(test.Texture(323)));
    ResourceHandle<MaterialResource> empty(new MaterialResource());
    empty->SetId(324);
    ASSERT_TRUE(empty->SetMaterialData(std::make_shared<Material>("NoBindings")));
    ASSERT_TRUE(subsystem.PublishRenderResource(empty));
    subsystem.Tick(0.0f);
    EXPECT_EQ(subsystem.GetRenderResourceStats().uploadBudgetTooLarge, 2U);
    EXPECT_EQ(subsystem.GetRenderResourceStats().pendingResourceCount, 0U);
    EXPECT_EQ(subsystem.GetRenderResourceStats().replacementFailures, 1U);
    EXPECT_EQ(gateway.releaseAttempts, 2U);
    EXPECT_EQ(gateway.acceptedCount, 2U);
    EXPECT_EQ(subsystem.ResolveAvailableRenderHandle(asset, RenderResourceKind::Texture), handle);
    EXPECT_EQ(test.budget->GetSnapshot().activeLeases, 0U);
    const auto material = gateway.assets.at(AssetId{324});
    EXPECT_EQ(gateway.acceptedRequests.at(material)->GetDerivedPayloadBytes(), 0U);
    gateway.PublishTerminal(material, RenderResourcePublicState::GPUReady);

    test.budget->SetLimits({});
    gateway.pressureCount = 1;
    ASSERT_TRUE(subsystem.PublishRenderResource(second, RenderResourceContentOperation::Replace));
    subsystem.Tick(0.0f);
    EXPECT_EQ(subsystem.GetRenderResourceStats().replacementFailures, 2U);
    EXPECT_EQ(subsystem.GetRenderResourceStats().uploadQueueTooLarge, 2U);
    EXPECT_EQ(subsystem.ResolveAvailableRenderHandle(asset, RenderResourceKind::Texture), handle);
    EXPECT_EQ(gateway.releaseAttempts, 2U);
    subsystem.DrainTerminalRenderRequests();
    EXPECT_EQ(test.budget->GetSnapshot().activeLeases, 0U);
}

TEST(ResourceRuntimePolicyValidation, UploadBudgetShutdownAndEpochCancelBlockedWork)
{
    UploadBudgetScenario test;
    auto& subsystem = test.subsystem;
    auto& gateway = test.gateway;
    subsystem.Initialize(MakeRenderResourceTestConfig(fs::current_path()), {});
    ASSERT_TRUE(subsystem.SetRenderWorkBudget(test.budget));
    gateway.pressureCount = 3;
    ASSERT_TRUE(subsystem.PublishRenderResource(test.Texture(331)));
    subsystem.Tick(0.0f);
    const auto bytes = test.budget->GetSnapshot().used.queued;
    ASSERT_GT(bytes, 0U);
    test.budget->SetLimits({.queued = bytes});
    ASSERT_TRUE(subsystem.PublishRenderResource(test.Texture(332)));
    subsystem.Tick(0.0f);
    ASSERT_EQ(subsystem.GetRenderResourceStats().pendingResourceCount, 1U);
    ASSERT_EQ(subsystem.GetRenderResourceStats().pendingUploadCount, 1U);
    test.budget->Invalidate();
    subsystem.Tick(0.0f);
    EXPECT_EQ(gateway.enqueueAttempts, 2U);
    EXPECT_EQ(gateway.releaseAttempts, 2U);
    EXPECT_EQ(subsystem.GetRenderResourceStats().uploadBudgetStale, 2U);
    EXPECT_EQ(subsystem.GetRenderResourceStats().pendingResourceCount, 0U);
    EXPECT_EQ(subsystem.GetRenderResourceStats().pendingUploadCount, 0U);
    ASSERT_TRUE(subsystem.PublishRenderResource(test.Texture(333)));
    subsystem.Tick(0.0f);
    EXPECT_EQ(test.budget->GetSnapshot().used.queued, bytes);
    subsystem.BeginRenderShutdown();
    EXPECT_EQ(subsystem.GetDiagnosticsSnapshot().pendingRollbackCount, 1U);
    EXPECT_EQ(test.budget->GetSnapshot().used.queued, bytes);
    subsystem.DrainTerminalRenderRequests();
    EXPECT_EQ(test.budget->GetSnapshot().used.queued, 0U);
    EXPECT_EQ(test.budget->GetSnapshot().activeLeases, 0U);
}

TEST(ResourceRuntimePolicyValidation, UploadBudgetUnloadCancelsBeforeGatewayAcceptance)
{
    const fs::path root = MakeTempDirectory("CancelBudgetedUpload");
    WriteTextFile(root / "textures" / "cancel.png", "placeholder");
    UploadBudgetScenario test;
    auto& subsystem = test.subsystem;
    ASSERT_TRUE(subsystem.SetRenderWorkBudget(test.budget));
    subsystem.Initialize(MakeRenderResourceTestConfig(root), MakeLoaderDependencies<RenderTextureLoader>());
    test.gateway.pressureCount = 1;
    auto texture = subsystem.Load<TextureResource>("source://textures/cancel.png");
    ASSERT_TRUE(texture);
    subsystem.Tick(0.0f);
    const auto handle = test.gateway.assets.at(AssetId{texture.GetId()});
    ASSERT_EQ(test.budget->GetSnapshot().activeLeases, 1U);
    subsystem.Unload(texture.GetId());
    subsystem.Tick(0.0f);
    EXPECT_EQ(test.gateway.enqueueAttempts, 1U);
    EXPECT_EQ(test.gateway.acceptedCount, 0U);
    EXPECT_EQ(test.gateway.releaseAttempts, 1U);
    EXPECT_EQ(test.budget->GetSnapshot().used.queued, 0U);
    EXPECT_EQ(subsystem.GetRenderResourceStats().pendingUploadCount, 0U);
    test.gateway.PublishTerminal(handle, RenderResourcePublicState::Released);
    subsystem.DrainTerminalRenderRequests();
    subsystem.Deinitialize();
    std::error_code removeError;
    fs::remove_all(root, removeError);
}

TEST(ResourceRuntimePolicyValidation, UploadBudgetRepublishBeforeTickReplacesOnlyExpiredWork)
{
    for (bool replace : {false, true})
    {
        for (bool queueFull : {false, true})
        {
            SCOPED_TRACE(::testing::Message() << "replace=" << replace << " queueFull=" << queueFull);
            UploadBudgetScenario test;
            auto& subsystem = test.subsystem;
            auto& gateway = test.gateway;
            const AssetId asset{341};
            ASSERT_TRUE(subsystem.SetRenderWorkBudget(test.budget));
            subsystem.Initialize(MakeRenderResourceTestConfig(fs::current_path()), {});
            if (replace)
            {
                ASSERT_TRUE(subsystem.PublishRenderResource(test.Texture(asset.value)));
                subsystem.Tick(0.0f);
                gateway.PublishTerminal(gateway.assets.at(asset), RenderResourcePublicState::GPUReady);
                subsystem.DrainTerminalRenderRequests();
            }

            const auto operation = replace ? RenderResourceContentOperation::Replace
                                           : RenderResourceContentOperation::Create;
            RenderWorkLease blocker;
            test.budget->SetLimits({.queued = 1024});
            if (queueFull)
                gateway.pressureCount = 1;
            else
                ASSERT_EQ(test.budget->TryAcquire(RenderWorkClass::Texture, {.queued = 1024}, blocker),
                          RenderBudgetResult::Accepted);
            ASSERT_TRUE(subsystem.PublishRenderResource(test.Texture(asset.value), operation));
            subsystem.Tick(0.0f);
            const auto handle = gateway.assets.at(asset);
            const auto waiting = subsystem.GetRenderResourceStats();
            ASSERT_EQ(waiting.pendingUploadCount, queueFull ? 1U : 0U);
            ASSERT_EQ(waiting.pendingResourceCount, queueFull ? 0U : 1U);

            test.budget->Invalidate();
            auto latest = test.Texture(asset.value);
            ASSERT_TRUE(subsystem.PublishRenderResource(latest, operation));
            subsystem.Tick(0.0f);
            const auto request = gateway.GetAcceptedRequest(handle).lock();
            ASSERT_TRUE(request);
            EXPECT_EQ(request->GetOperation(), operation);
            EXPECT_EQ(request->GetSourceRevision(), replace ? 3U : 2U);
            const auto& payload = std::get<TextureUploadPayload>(request->GetPayload());
            EXPECT_EQ(GetUploadPayloadBytes(payload).front(), latest->GetData().front());
            EXPECT_EQ(gateway.reserveAttempts, 1U);
            EXPECT_EQ(gateway.releaseAttempts, 0U);
            EXPECT_EQ(gateway.acceptedCount, replace ? 2U : 1U);
            EXPECT_EQ(subsystem.GetRenderResourceStats().uploadBudgetStale, 1U);
            EXPECT_EQ(subsystem.GetRenderResourceStats().replacementFailures, 0U);
            EXPECT_EQ(test.budget->GetSnapshot().used.queued, request->GetDerivedPayloadBytes());
            if (replace)
                EXPECT_EQ(subsystem.ResolveAvailableRenderHandle(asset, RenderResourceKind::Texture), handle);
            gateway.PublishTerminal(handle, RenderResourcePublicState::GPUReady);
            subsystem.Tick(0.0f);
            EXPECT_EQ(subsystem.GetRenderResourceStats().pendingResourceCount, 0U);
            EXPECT_EQ(subsystem.GetRenderResourceStats().pendingUploadCount, 0U);
        }
    }
}

TEST(ResourceRuntimePolicyValidation, UploadBudgetPermanentTextureFailureEndsDependentMaterial)
{
    for (bool hardQueueLimit : {false, true})
    {
        SCOPED_TRACE(hardQueueLimit);
        UploadBudgetScenario test;
        auto& subsystem = test.subsystem;
        auto& gateway = test.gateway;
        ASSERT_TRUE(subsystem.SetRenderWorkBudget(test.budget));
        subsystem.Initialize(MakeRenderResourceTestConfig(fs::current_path()), {});
        if (hardQueueLimit)
        {
            gateway.pressureCode = RenderUploadEnqueueCode::PayloadTooLarge;
            gateway.pressureCount = 1;
        }
        else
        {
            test.budget->SetLimits({.queued = 1});
        }
        auto texture = test.Texture(351);
        subsystem.GetManager().GetCache().Store(texture.Get());
        ResourceHandle<MaterialResource> material(new MaterialResource());
        material->SetId(352);
        ASSERT_TRUE(material->SetMaterialData(std::make_shared<Material>("Dependent")));
        ASSERT_TRUE(material->SetTexture("albedo", texture));
        ASSERT_TRUE(subsystem.PublishRenderResource(material));
        subsystem.Tick(0.0f);
        EXPECT_EQ(subsystem.GetRenderResourceStats().uploadDependencyFailures, 1U);
        EXPECT_EQ(subsystem.GetRenderResourceStats().pendingResourceCount, 0U);
        const auto reservations = gateway.reserveAttempts;
        EXPECT_EQ(reservations, hardQueueLimit ? 2U : 1U);
        EXPECT_EQ(gateway.releaseAttempts, reservations);
        EXPECT_TRUE(gateway.assets.empty());
        for (int i = 0; i < 3; ++i)
            subsystem.Tick(0.0f);
        EXPECT_EQ(subsystem.GetRenderResourceStats().pendingResourceCount, 0U);
        EXPECT_EQ(subsystem.GetRenderResourceStats().pendingUploadCount, 0U);
        EXPECT_EQ(test.budget->GetSnapshot().used.queued, 0U);
        EXPECT_EQ(gateway.reserveAttempts, reservations);
        EXPECT_EQ(gateway.releaseAttempts, reservations);
        EXPECT_EQ(gateway.acceptedCount, 0U);

        // The failure belongs to the refused publication. A new tree can retry.
        test.budget->SetLimits({});
        ASSERT_TRUE(subsystem.PublishRenderResource(material));
        subsystem.Tick(0.0f);
        const auto textureHandle = gateway.assets.at(AssetId{351});
        gateway.PublishTerminal(textureHandle, RenderResourcePublicState::GPUReady);
        subsystem.Tick(0.0f);
        ASSERT_EQ(gateway.acceptedCount, 2U);
        const auto materialHandle = gateway.assets.at(AssetId{352});
        gateway.PublishTerminal(materialHandle, RenderResourcePublicState::GPUReady);
        subsystem.DrainTerminalRenderRequests();
        test.budget->SetLimits({.queued = 1});
        ASSERT_TRUE(subsystem.PublishRenderResource(texture, RenderResourceContentOperation::Replace));
        subsystem.Tick(0.0f);
        EXPECT_EQ(subsystem.GetRenderResourceStats().uploadDependencyFailures, 1U);
        EXPECT_EQ(subsystem.ResolveAvailableRenderHandle(AssetId{351}, RenderResourceKind::Texture), textureHandle);
        EXPECT_EQ(subsystem.ResolveAvailableRenderHandle(AssetId{352}, RenderResourceKind::Material), materialHandle);
        EXPECT_EQ(gateway.releaseAttempts, reservations);
    }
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
