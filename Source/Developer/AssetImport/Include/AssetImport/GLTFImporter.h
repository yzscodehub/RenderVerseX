#pragma once

/**
 * @file GLTFImporter.h
 * @brief glTF/GLB format importer
 *
 * Parses glTF 2.0 files and outputs Scene::Model, Mesh, Material,
 * and TextureReference for loading.
 *
 * Key features:
 * - Uses Node indices (meshIndex, materialIndices) instead of MeshComponent
 * - Extracts TextureReferences for lazy loading
 * - Supports both .gltf (JSON + external files) and .glb (binary)
 */

#include "Geometry/Asset/Material.h"
#include "Geometry/Asset/Mesh.h"
#include "Geometry/Asset/Model.h"
#include "Animation/Data/AnimationClip.h"
#include "Animation/Data/Skeleton.h"
#include "Core/Diagnostics/Trace.h"
#include "Resource/Loader/TextureReference.h"
#include "Resource/ResourceContentIdentity.h"
#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <map>
#include <optional>

// Forward declaration for tinygltf
namespace tinygltf
{
    class Model;
    class Value;
    struct Mesh;
    struct Material;
    struct Primitive;
    struct Accessor;
    struct BufferView;
    struct Node;
    struct Scene;
}

namespace RVX::Resource
{
    /** @brief Exact material alpha inputs for one opted-in MASK base-color image. */
    struct GLTFAlphaCoveragePolicy
    {
        float alphaCutoff = 0.5f;
        float baseColorAlpha = 1.0f;

        bool operator==(const GLTFAlphaCoveragePolicy&) const = default;
    };

    /**
     * @brief Result of a glTF import operation
     */
    struct GLTFImportResult
    {
        /// Whether the import succeeded
        bool success = false;

        /// Error message if import failed
        std::string errorMessage;

        /// Warning messages (non-fatal issues)
        std::vector<std::string> warnings;

        /// The imported model with Node tree
        Model::Ptr model;

        /// One mesh per primitive, in glTF mesh and primitive order.
        std::vector<Mesh::Ptr> meshes;

        /// All materials extracted from the file (indexed by glTF material index)
        std::vector<Material::Ptr> materials;

        /// All texture references (indexed by glTF texture index)
        /// These are not loaded yet - the ModelLoader will handle that
        std::vector<TextureReference> textures;

        /// Optional cooked mip policy indexed by image, aligned with textures.
        std::vector<std::optional<GLTFAlphaCoveragePolicy>> textureAlphaCoverage;

        /// Canonical parent-before-child skeleton imported from the single
        /// supported glTF skin.  Multiple skins fail the import explicitly.
        Animation::Skeleton::ConstPtr skeleton;

        /// Named clips in canonical lexical order.  Duplicate source names are
        /// deterministically disambiguated by their source animation index.
        std::map<std::string, Animation::AnimationClip::ConstPtr> animationClips;

        /// Source features used by cook-time capability validation.
        bool hasSkins = false;
        bool hasAnimations = false;
        bool hasMorphTargets = false;
        std::vector<std::string> extensionsUsed;
        std::vector<std::string> extensionsRequired;

        /**
         * @brief Identity of the exact source bytes consumed by TinyGLTF.
         *
         * This is empty only when parsing failed before a complete identity
         * could be established. ModelLoader forwards a valid value into its
         * PreparedResourceBundle for owner-thread verification.
         */
        ResourceContentIdentity observedContentIdentity;

        /// Parallel to meshes. Both source NORMAL and TANGENT were authored,
        /// independently of whether import generated a usable fallback basis.
        std::vector<bool> authoredTangentBases;

        /// Clear all data
        void Clear()
        {
            success = false;
            errorMessage.clear();
            warnings.clear();
            model.reset();
            meshes.clear();
            authoredTangentBases.clear();
            materials.clear();
            textures.clear();
            textureAlphaCoverage.clear();
            skeleton.reset();
            animationClips.clear();
            hasSkins = false;
            hasAnimations = false;
            hasMorphTargets = false;
            extensionsUsed.clear();
            extensionsRequired.clear();
            observedContentIdentity = {};
        }
    };

    /**
     * @brief Import options for glTF files
     */
    struct GLTFImportOptions
    {
        /// Flip UVs vertically. Rejected when KHR_texture_transform is present
        /// because silently composing the two conventions changes its affine
        /// transform semantics.
        bool flipUVs = false;

        /// Generate normals if not present
        bool generateNormals = true;

        /// Generate a missing tangent basis when a normal texture requires one
        /// (requires normals and the normal texture's effective UV set).
        bool generateTangents = true;

        /// Merge meshes with the same material
        bool mergeMeshes = false;

        /// Scale factor for positions
        float scaleFactor = 1.0f;
    };

    /**
     * @brief glTF/GLB format importer
     *
     * This class handles parsing of glTF 2.0 files (both .gltf and .glb formats)
     * and produces Scene module types (Model, Mesh, Material) plus TextureReferences.
     *
     * The importer outputs Node indices rather than attaching MeshComponent objects,
     * following the Prefab/Instantiate pattern for resource management.
     */
    class GLTFImporter
    {
    public:
        GLTFImporter() = default;
        ~GLTFImporter() = default;

        // Non-copyable
        GLTFImporter(const GLTFImporter&) = delete;
        GLTFImporter& operator=(const GLTFImporter&) = delete;

        // =====================================================================
        // Import Interface
        // =====================================================================

        /**
         * @brief Get supported file extensions
         */
        std::vector<std::string> GetSupportedExtensions() const
        {
            return { ".gltf", ".glb" };
        }

        /**
         * @brief Check if a file can be imported
         */
        bool CanImport(const std::string& path) const;

        /**
         * @brief Import a glTF/GLB file
         *
         * @param path Absolute path to the file
         * @param options Import options (optional)
         * @return GLTFImportResult containing the imported data
         */
        GLTFImportResult Import(const std::string& path,
                                 const GLTFImportOptions& options = GLTFImportOptions(),
                                 const Diagnostics::TraceContext& traceContext = {});

        // =====================================================================
        // Progress Callback
        // =====================================================================

        using ProgressCallback = std::function<void(float progress, const std::string& stage)>;

        void SetProgressCallback(ProgressCallback callback) { m_progressCallback = std::move(callback); }

    private:
        // Parsing methods
        bool LoadFile(const std::string& path,
                      tinygltf::Model& gltfModel,
                      std::string& error,
                      std::string& warning,
                      ResourceContentIdentity& outObservedContentIdentity,
                      const Diagnostics::TraceContext& traceContext);

        bool ParseMeshes(const tinygltf::Model& gltf,
                         GLTFImportResult& result,
                         const GLTFImportOptions& options,
                         std::string& error);
        bool ParseMaterials(const tinygltf::Model& gltf,
                            GLTFImportResult& result,
                            std::string& error);
        void ExtractTextures(tinygltf::Model& gltf, const std::string& basePath, GLTFImportResult& result);
        bool ParseNodes(const tinygltf::Model& gltf,
                        GLTFImportResult& result,
                        const GLTFImportOptions& options,
                        std::string& error);
        bool ParseScene(const tinygltf::Model& gltf,
                        GLTFImportResult& result,
                        std::string& error);
        bool ParseSkeletalData(const tinygltf::Model& gltf,
                               GLTFImportResult& result,
                               const GLTFImportOptions& options,
                               std::string& error);

        // Conversion helpers
        Mesh::Ptr ConvertPrimitive(const tinygltf::Model& gltf,
                                   const tinygltf::Primitive& primitive,
                                   const std::string& meshName,
                                   int primitiveIndex,
                                   const GLTFImportOptions& options,
                                   std::vector<std::string>& warnings,
                                   std::string& error);

        Material::Ptr ConvertMaterial(const tinygltf::Model& gltf,
                                       const tinygltf::Material& mat,
                                       int materialIndex,
                                       std::string& error);

        Node::Ptr ConvertNode(const tinygltf::Model& gltf,
                               int nodeIndex,
                               const std::vector<int>& meshToFirstPrimitiveIndex,
                               const GLTFImportOptions& options);

        // Data extraction helpers
        template<typename T>
        std::vector<T> ExtractAccessorData(const tinygltf::Model& gltf, int accessorIndex);

        std::vector<uint32_t> ExtractIndices(const tinygltf::Model& gltf, int accessorIndex);

        bool ExtractTextureInfo(const tinygltf::Model& gltf,
                                int textureIndex,
                                int uvSet,
                                const tinygltf::Value* textureTransform,
                                TextureInfo& outInfo,
                                std::string& error);

        // Utility
        PrimitiveType ConvertPrimitiveMode(int mode);
        void ReportProgress(float progress, const std::string& stage);

        // Member variables
        ProgressCallback m_progressCallback;
        std::string m_currentFilePath;
        std::vector<Node::Ptr> m_parsedNodes;  // Temporary storage during parsing
        std::vector<int> m_skinJointRemap;     // Source skin joint -> canonical skeleton bone
        std::vector<std::string> m_nodeCanonicalPaths;
        std::vector<bool> m_jointNodes;
    };

} // namespace RVX::Resource
