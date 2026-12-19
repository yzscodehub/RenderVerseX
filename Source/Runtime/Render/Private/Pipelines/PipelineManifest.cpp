#include "Pipelines/PipelineManifest.h"

#include <fstream>
#include <limits>
#include <string>
#include <system_error>
#include <unordered_map>

namespace RVX
{
namespace
{
    constexpr const char* RVX_PIPELINE_MANIFEST_MAGIC = "RVX_PIPELINE_CACHE_MANIFEST";

    bool IsKnownManifestField(const std::string& key)
    {
        return key == "version" ||
               key == "backend" ||
               key == "vertexShaderHash" ||
               key == "pixelShaderHash" ||
               key == "weightedBlendedOITAccumulationPixelShaderHash" ||
               key == "weightedBlendedOITCompositeVertexShaderHash" ||
               key == "weightedBlendedOITCompositePixelShaderHash" ||
               key == "toneMappingVertexShaderHash" ||
               key == "toneMappingPixelShaderHash" ||
               key == "screenSpaceOutlinePixelShaderHash" ||
               key == "screenSpaceOutlineVerifierPixelShaderHash" ||
               key == "bloomVertexShaderHash" ||
               key == "bloomPixelShaderHash" ||
               key == "opaqueSceneColorPyramidVertexShaderHash" ||
               key == "opaqueSceneColorPyramidPixelShaderHash" ||
               key == "gtaoSurfacePixelShaderHash" ||
               key == "gtaoHorizonPixelShaderHash" ||
               key == "gtaoBilateralHorizontalPixelShaderHash" ||
               key == "gtaoBilateralVerticalPixelShaderHash" ||
               key == "gtaoTemporalPixelShaderHash" ||
               key == "ssrHiZBasePixelShaderHash" ||
               key == "ssrHiZReducePixelShaderHash" ||
               key == "ssrTracePixelShaderHash" ||
               key == "ssrResolvePixelShaderHash" ||
               key == "colorGradingVertexShaderHash" ||
               key == "colorGradingPixelShaderHash" ||
               key == "chromaticAberrationVertexShaderHash" ||
               key == "chromaticAberrationPixelShaderHash" ||
               key == "filmGrainVertexShaderHash" ||
               key == "filmGrainPixelShaderHash" ||
               key == "fxaaVertexShaderHash" ||
               key == "fxaaPixelShaderHash" ||
               key == "taaVertexShaderHash" ||
               key == "taaResolvePixelShaderHash" ||
               key == "vignetteVertexShaderHash" ||
               key == "vignettePixelShaderHash" ||
               key == "skyboxVertexShaderHash" ||
               key == "skyboxPixelShaderHash" ||
               key == "uiVertexShaderHash" ||
               key == "uiPixelShaderHash" ||
               key == "renderTargetFormat" ||
               key == "postProcessIntermediateFormat" ||
               key == "toneMappingOutputFormat" ||
               key == "depthStencilFormat" ||
               key == "reverseZ" ||
               key == "opaquePipelineHash" ||
               key == "maskedPipelineHash" ||
               key == "transparentPipelineHash" ||
               key == "skyboxPipelineHash" ||
               key == "toneMappingPipelineHash" ||
               key == "screenSpaceOutlinePipelineHash" ||
               key == "screenSpaceOutlineVerifierPipelineHash" ||
               key == "bloomPipelineHash" ||
               key == "opaqueSceneColorPyramidPipelineHash" ||
               key == "gtaoSurfacePipelineHash" ||
               key == "gtaoHorizonPipelineHash" ||
               key == "gtaoBilateralHorizontalPipelineHash" ||
               key == "gtaoBilateralVerticalPipelineHash" ||
               key == "gtaoTemporalPipelineHash" ||
               key == "ssrHiZBasePipelineHash" ||
               key == "ssrHiZReducePipelineHash" ||
               key == "ssrTracePipelineHash" ||
               key == "ssrResolvePipelineHash" ||
               key == "colorGradingPipelineHash" ||
               key == "chromaticAberrationPipelineHash" ||
               key == "filmGrainPipelineHash" ||
               key == "fxaaPipelineHash" ||
               key == "taaResolvePipelineHash" ||
               key == "vignettePipelineHash" ||
               key == "uiPipelineHash";
    }

    bool ParseManifestUint64(const std::string& value, uint64& out)
    {
        try
        {
            size_t parsed = 0;
            const uint64 parsedValue = std::stoull(value, &parsed, 10);
            if (parsed != value.size())
            {
                return false;
            }

            out = parsedValue;
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    bool ParseManifestUint32(const std::string& value, uint32& out)
    {
        uint64 parsed = 0;
        if (!ParseManifestUint64(value, parsed) ||
            parsed > static_cast<uint64>(std::numeric_limits<uint32>::max()))
        {
            return false;
        }

        out = static_cast<uint32>(parsed);
        return true;
    }

    bool ReadRequiredManifestUint32(const std::unordered_map<std::string, std::string>& fields,
                                    const char* key,
                                    uint32& out)
    {
        auto it = fields.find(key);
        return it != fields.end() && ParseManifestUint32(it->second, out);
    }

    bool ReadRequiredManifestUint64(const std::unordered_map<std::string, std::string>& fields,
                                    const char* key,
                                    uint64& out)
    {
        auto it = fields.find(key);
        return it != fields.end() && ParseManifestUint64(it->second, out);
    }
} // namespace

    bool ReadPipelineManifest(const std::filesystem::path& path, PipelineCacheManifest& manifest)
    {
        std::ifstream file(path);
        if (!file)
        {
            return false;
        }

        std::string line;
        if (!std::getline(file, line) || line != RVX_PIPELINE_MANIFEST_MAGIC)
        {
            return false;
        }

        std::unordered_map<std::string, std::string> fields;
        while (std::getline(file, line))
        {
            if (line.empty())
            {
                return false;
            }

            const size_t separator = line.find('=');
            if (separator == std::string::npos || separator == 0 || separator + 1 >= line.size())
            {
                return false;
            }

            std::string key = line.substr(0, separator);
            std::string value = line.substr(separator + 1);
            if (!IsKnownManifestField(key) || fields.find(key) != fields.end())
            {
                return false;
            }

            fields.emplace(std::move(key), std::move(value));
        }

        if (fields.size() != 70)
        {
            return false;
        }

        if (!ReadRequiredManifestUint32(fields, "version", manifest.version) ||
            !ReadRequiredManifestUint32(fields, "backend", manifest.backend) ||
            !ReadRequiredManifestUint64(fields, "vertexShaderHash", manifest.vertexShaderHash) ||
            !ReadRequiredManifestUint64(fields, "pixelShaderHash", manifest.pixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "weightedBlendedOITAccumulationPixelShaderHash", manifest.weightedBlendedOITAccumulationPixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "weightedBlendedOITCompositeVertexShaderHash", manifest.weightedBlendedOITCompositeVertexShaderHash) ||
            !ReadRequiredManifestUint64(fields, "weightedBlendedOITCompositePixelShaderHash", manifest.weightedBlendedOITCompositePixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "toneMappingVertexShaderHash", manifest.toneMappingVertexShaderHash) ||
            !ReadRequiredManifestUint64(fields, "toneMappingPixelShaderHash", manifest.toneMappingPixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "screenSpaceOutlinePixelShaderHash", manifest.screenSpaceOutlinePixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "screenSpaceOutlineVerifierPixelShaderHash", manifest.screenSpaceOutlineVerifierPixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "bloomVertexShaderHash", manifest.bloomVertexShaderHash) ||
            !ReadRequiredManifestUint64(fields, "bloomPixelShaderHash", manifest.bloomPixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "opaqueSceneColorPyramidVertexShaderHash", manifest.opaqueSceneColorPyramidVertexShaderHash) ||
            !ReadRequiredManifestUint64(fields, "opaqueSceneColorPyramidPixelShaderHash", manifest.opaqueSceneColorPyramidPixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "gtaoSurfacePixelShaderHash", manifest.gtaoSurfacePixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "gtaoHorizonPixelShaderHash", manifest.gtaoHorizonPixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "gtaoBilateralHorizontalPixelShaderHash", manifest.gtaoBilateralHorizontalPixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "gtaoBilateralVerticalPixelShaderHash", manifest.gtaoBilateralVerticalPixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "gtaoTemporalPixelShaderHash", manifest.gtaoTemporalPixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "ssrHiZBasePixelShaderHash", manifest.ssrHiZBasePixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "ssrHiZReducePixelShaderHash", manifest.ssrHiZReducePixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "ssrTracePixelShaderHash", manifest.ssrTracePixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "ssrResolvePixelShaderHash", manifest.ssrResolvePixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "colorGradingVertexShaderHash", manifest.colorGradingVertexShaderHash) ||
            !ReadRequiredManifestUint64(fields, "colorGradingPixelShaderHash", manifest.colorGradingPixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "chromaticAberrationVertexShaderHash", manifest.chromaticAberrationVertexShaderHash) ||
            !ReadRequiredManifestUint64(fields, "chromaticAberrationPixelShaderHash", manifest.chromaticAberrationPixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "filmGrainVertexShaderHash", manifest.filmGrainVertexShaderHash) ||
            !ReadRequiredManifestUint64(fields, "filmGrainPixelShaderHash", manifest.filmGrainPixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "fxaaVertexShaderHash", manifest.fxaaVertexShaderHash) ||
            !ReadRequiredManifestUint64(fields, "fxaaPixelShaderHash", manifest.fxaaPixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "taaVertexShaderHash", manifest.taaVertexShaderHash) ||
            !ReadRequiredManifestUint64(fields, "taaResolvePixelShaderHash", manifest.taaResolvePixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "vignetteVertexShaderHash", manifest.vignetteVertexShaderHash) ||
            !ReadRequiredManifestUint64(fields, "vignettePixelShaderHash", manifest.vignettePixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "skyboxVertexShaderHash", manifest.skyboxVertexShaderHash) ||
            !ReadRequiredManifestUint64(fields, "skyboxPixelShaderHash", manifest.skyboxPixelShaderHash) ||
            !ReadRequiredManifestUint64(fields, "uiVertexShaderHash", manifest.uiVertexShaderHash) ||
            !ReadRequiredManifestUint64(fields, "uiPixelShaderHash", manifest.uiPixelShaderHash) ||
            !ReadRequiredManifestUint32(fields, "renderTargetFormat", manifest.renderTargetFormat) ||
            !ReadRequiredManifestUint32(fields, "postProcessIntermediateFormat", manifest.postProcessIntermediateFormat) ||
            !ReadRequiredManifestUint32(fields, "toneMappingOutputFormat", manifest.toneMappingOutputFormat) ||
            !ReadRequiredManifestUint32(fields, "depthStencilFormat", manifest.depthStencilFormat) ||
            !ReadRequiredManifestUint32(fields, "reverseZ", manifest.reverseZ) ||
            !ReadRequiredManifestUint64(fields, "opaquePipelineHash", manifest.opaquePipelineHash) ||
            !ReadRequiredManifestUint64(fields, "maskedPipelineHash", manifest.maskedPipelineHash) ||
            !ReadRequiredManifestUint64(fields, "transparentPipelineHash", manifest.transparentPipelineHash) ||
            !ReadRequiredManifestUint64(fields, "skyboxPipelineHash", manifest.skyboxPipelineHash) ||
            !ReadRequiredManifestUint64(fields, "toneMappingPipelineHash", manifest.toneMappingPipelineHash) ||
            !ReadRequiredManifestUint64(fields, "screenSpaceOutlinePipelineHash", manifest.screenSpaceOutlinePipelineHash) ||
            !ReadRequiredManifestUint64(fields, "screenSpaceOutlineVerifierPipelineHash", manifest.screenSpaceOutlineVerifierPipelineHash) ||
            !ReadRequiredManifestUint64(fields, "bloomPipelineHash", manifest.bloomPipelineHash) ||
            !ReadRequiredManifestUint64(fields, "opaqueSceneColorPyramidPipelineHash", manifest.opaqueSceneColorPyramidPipelineHash) ||
            !ReadRequiredManifestUint64(fields, "gtaoSurfacePipelineHash", manifest.gtaoSurfacePipelineHash) ||
            !ReadRequiredManifestUint64(fields, "gtaoHorizonPipelineHash", manifest.gtaoHorizonPipelineHash) ||
            !ReadRequiredManifestUint64(fields, "gtaoBilateralHorizontalPipelineHash", manifest.gtaoBilateralHorizontalPipelineHash) ||
            !ReadRequiredManifestUint64(fields, "gtaoBilateralVerticalPipelineHash", manifest.gtaoBilateralVerticalPipelineHash) ||
            !ReadRequiredManifestUint64(fields, "gtaoTemporalPipelineHash", manifest.gtaoTemporalPipelineHash) ||
            !ReadRequiredManifestUint64(fields, "ssrHiZBasePipelineHash", manifest.ssrHiZBasePipelineHash) ||
            !ReadRequiredManifestUint64(fields, "ssrHiZReducePipelineHash", manifest.ssrHiZReducePipelineHash) ||
            !ReadRequiredManifestUint64(fields, "ssrTracePipelineHash", manifest.ssrTracePipelineHash) ||
            !ReadRequiredManifestUint64(fields, "ssrResolvePipelineHash", manifest.ssrResolvePipelineHash) ||
            !ReadRequiredManifestUint64(fields, "colorGradingPipelineHash", manifest.colorGradingPipelineHash) ||
            !ReadRequiredManifestUint64(fields, "chromaticAberrationPipelineHash", manifest.chromaticAberrationPipelineHash) ||
            !ReadRequiredManifestUint64(fields, "filmGrainPipelineHash", manifest.filmGrainPipelineHash) ||
            !ReadRequiredManifestUint64(fields, "fxaaPipelineHash", manifest.fxaaPipelineHash) ||
            !ReadRequiredManifestUint64(fields, "taaResolvePipelineHash", manifest.taaResolvePipelineHash) ||
            !ReadRequiredManifestUint64(fields, "vignettePipelineHash", manifest.vignettePipelineHash) ||
            !ReadRequiredManifestUint64(fields, "uiPipelineHash", manifest.uiPipelineHash))
        {
            return false;
        }

        return manifest.reverseZ <= 1;
    }

    bool WritePipelineManifest(const std::filesystem::path& path, const PipelineCacheManifest& manifest)
    {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec)
        {
            return false;
        }

        const std::filesystem::path tempPath = path.parent_path() / (path.filename().string() + ".tmp");
        {
            std::ofstream file(tempPath, std::ios::trunc);
            if (!file)
            {
                return false;
            }

            file << RVX_PIPELINE_MANIFEST_MAGIC << '\n';
            file << "version=" << manifest.version << '\n';
            file << "backend=" << manifest.backend << '\n';
            file << "vertexShaderHash=" << manifest.vertexShaderHash << '\n';
            file << "pixelShaderHash=" << manifest.pixelShaderHash << '\n';
            file << "weightedBlendedOITAccumulationPixelShaderHash="
                 << manifest.weightedBlendedOITAccumulationPixelShaderHash << '\n';
            file << "weightedBlendedOITCompositeVertexShaderHash="
                 << manifest.weightedBlendedOITCompositeVertexShaderHash << '\n';
            file << "weightedBlendedOITCompositePixelShaderHash="
                 << manifest.weightedBlendedOITCompositePixelShaderHash << '\n';
            file << "toneMappingVertexShaderHash=" << manifest.toneMappingVertexShaderHash << '\n';
            file << "toneMappingPixelShaderHash=" << manifest.toneMappingPixelShaderHash << '\n';
            file << "screenSpaceOutlinePixelShaderHash=" << manifest.screenSpaceOutlinePixelShaderHash << '\n';
            file << "screenSpaceOutlineVerifierPixelShaderHash=" << manifest.screenSpaceOutlineVerifierPixelShaderHash << '\n';
            file << "bloomVertexShaderHash=" << manifest.bloomVertexShaderHash << '\n';
            file << "bloomPixelShaderHash=" << manifest.bloomPixelShaderHash << '\n';
            file << "opaqueSceneColorPyramidVertexShaderHash="
                 << manifest.opaqueSceneColorPyramidVertexShaderHash << '\n';
            file << "opaqueSceneColorPyramidPixelShaderHash="
                 << manifest.opaqueSceneColorPyramidPixelShaderHash << '\n';
            file << "gtaoSurfacePixelShaderHash=" << manifest.gtaoSurfacePixelShaderHash << '\n';
            file << "gtaoHorizonPixelShaderHash=" << manifest.gtaoHorizonPixelShaderHash << '\n';
            file << "gtaoBilateralHorizontalPixelShaderHash=" << manifest.gtaoBilateralHorizontalPixelShaderHash << '\n';
            file << "gtaoBilateralVerticalPixelShaderHash=" << manifest.gtaoBilateralVerticalPixelShaderHash << '\n';
            file << "gtaoTemporalPixelShaderHash=" << manifest.gtaoTemporalPixelShaderHash << '\n';
            file << "ssrHiZBasePixelShaderHash=" << manifest.ssrHiZBasePixelShaderHash << '\n';
            file << "ssrHiZReducePixelShaderHash=" << manifest.ssrHiZReducePixelShaderHash << '\n';
            file << "ssrTracePixelShaderHash=" << manifest.ssrTracePixelShaderHash << '\n';
            file << "ssrResolvePixelShaderHash=" << manifest.ssrResolvePixelShaderHash << '\n';
            file << "colorGradingVertexShaderHash=" << manifest.colorGradingVertexShaderHash << '\n';
            file << "colorGradingPixelShaderHash=" << manifest.colorGradingPixelShaderHash << '\n';
            file << "chromaticAberrationVertexShaderHash=" << manifest.chromaticAberrationVertexShaderHash << '\n';
            file << "chromaticAberrationPixelShaderHash=" << manifest.chromaticAberrationPixelShaderHash << '\n';
            file << "filmGrainVertexShaderHash=" << manifest.filmGrainVertexShaderHash << '\n';
            file << "filmGrainPixelShaderHash=" << manifest.filmGrainPixelShaderHash << '\n';
            file << "fxaaVertexShaderHash=" << manifest.fxaaVertexShaderHash << '\n';
            file << "fxaaPixelShaderHash=" << manifest.fxaaPixelShaderHash << '\n';
            file << "taaVertexShaderHash=" << manifest.taaVertexShaderHash << '\n';
            file << "taaResolvePixelShaderHash=" << manifest.taaResolvePixelShaderHash << '\n';
            file << "vignetteVertexShaderHash=" << manifest.vignetteVertexShaderHash << '\n';
            file << "vignettePixelShaderHash=" << manifest.vignettePixelShaderHash << '\n';
            file << "skyboxVertexShaderHash=" << manifest.skyboxVertexShaderHash << '\n';
            file << "skyboxPixelShaderHash=" << manifest.skyboxPixelShaderHash << '\n';
            file << "uiVertexShaderHash=" << manifest.uiVertexShaderHash << '\n';
            file << "uiPixelShaderHash=" << manifest.uiPixelShaderHash << '\n';
            file << "renderTargetFormat=" << manifest.renderTargetFormat << '\n';
            file << "postProcessIntermediateFormat=" << manifest.postProcessIntermediateFormat << '\n';
            file << "toneMappingOutputFormat=" << manifest.toneMappingOutputFormat << '\n';
            file << "depthStencilFormat=" << manifest.depthStencilFormat << '\n';
            file << "reverseZ=" << manifest.reverseZ << '\n';
            file << "opaquePipelineHash=" << manifest.opaquePipelineHash << '\n';
            file << "maskedPipelineHash=" << manifest.maskedPipelineHash << '\n';
            file << "transparentPipelineHash=" << manifest.transparentPipelineHash << '\n';
            file << "skyboxPipelineHash=" << manifest.skyboxPipelineHash << '\n';
            file << "toneMappingPipelineHash=" << manifest.toneMappingPipelineHash << '\n';
            file << "screenSpaceOutlinePipelineHash=" << manifest.screenSpaceOutlinePipelineHash << '\n';
            file << "screenSpaceOutlineVerifierPipelineHash=" << manifest.screenSpaceOutlineVerifierPipelineHash << '\n';
            file << "bloomPipelineHash=" << manifest.bloomPipelineHash << '\n';
            file << "opaqueSceneColorPyramidPipelineHash="
                 << manifest.opaqueSceneColorPyramidPipelineHash << '\n';
            file << "gtaoSurfacePipelineHash=" << manifest.gtaoSurfacePipelineHash << '\n';
            file << "gtaoHorizonPipelineHash=" << manifest.gtaoHorizonPipelineHash << '\n';
            file << "gtaoBilateralHorizontalPipelineHash=" << manifest.gtaoBilateralHorizontalPipelineHash << '\n';
            file << "gtaoBilateralVerticalPipelineHash=" << manifest.gtaoBilateralVerticalPipelineHash << '\n';
            file << "gtaoTemporalPipelineHash=" << manifest.gtaoTemporalPipelineHash << '\n';
            file << "ssrHiZBasePipelineHash=" << manifest.ssrHiZBasePipelineHash << '\n';
            file << "ssrHiZReducePipelineHash=" << manifest.ssrHiZReducePipelineHash << '\n';
            file << "ssrTracePipelineHash=" << manifest.ssrTracePipelineHash << '\n';
            file << "ssrResolvePipelineHash=" << manifest.ssrResolvePipelineHash << '\n';
            file << "colorGradingPipelineHash=" << manifest.colorGradingPipelineHash << '\n';
            file << "chromaticAberrationPipelineHash=" << manifest.chromaticAberrationPipelineHash << '\n';
            file << "filmGrainPipelineHash=" << manifest.filmGrainPipelineHash << '\n';
            file << "fxaaPipelineHash=" << manifest.fxaaPipelineHash << '\n';
            file << "taaResolvePipelineHash=" << manifest.taaResolvePipelineHash << '\n';
            file << "vignettePipelineHash=" << manifest.vignettePipelineHash << '\n';
            file << "uiPipelineHash=" << manifest.uiPipelineHash << '\n';
            if (!file)
            {
                return false;
            }
        }

        const std::filesystem::path backupPath = path.parent_path() / (path.filename().string() + ".bak");
        bool hasBackup = false;
        if (std::filesystem::exists(path, ec))
        {
            std::filesystem::remove(backupPath, ec);
            if (ec)
            {
                std::filesystem::remove(tempPath, ec);
                return false;
            }

            std::filesystem::rename(path, backupPath, ec);
            if (ec)
            {
                std::filesystem::remove(tempPath, ec);
                return false;
            }
            hasBackup = true;
        }
        else if (ec)
        {
            std::filesystem::remove(tempPath, ec);
            return false;
        }

        ec.clear();
        std::filesystem::rename(tempPath, path, ec);
        if (ec)
        {
            std::filesystem::remove(tempPath, ec);
            if (hasBackup)
            {
                ec.clear();
                std::filesystem::rename(backupPath, path, ec);
            }
            return false;
        }

        if (hasBackup)
        {
            std::filesystem::remove(backupPath, ec);
        }

        return true;
    }

    bool ManifestsMatch(const PipelineCacheManifest& a, const PipelineCacheManifest& b)
    {
        return a.version == b.version &&
               a.backend == b.backend &&
               a.vertexShaderHash == b.vertexShaderHash &&
               a.pixelShaderHash == b.pixelShaderHash &&
               a.weightedBlendedOITAccumulationPixelShaderHash ==
                   b.weightedBlendedOITAccumulationPixelShaderHash &&
               a.weightedBlendedOITCompositeVertexShaderHash ==
                   b.weightedBlendedOITCompositeVertexShaderHash &&
               a.weightedBlendedOITCompositePixelShaderHash ==
                   b.weightedBlendedOITCompositePixelShaderHash &&
               a.toneMappingVertexShaderHash == b.toneMappingVertexShaderHash &&
               a.toneMappingPixelShaderHash == b.toneMappingPixelShaderHash &&
               a.screenSpaceOutlinePixelShaderHash == b.screenSpaceOutlinePixelShaderHash &&
               a.screenSpaceOutlineVerifierPixelShaderHash == b.screenSpaceOutlineVerifierPixelShaderHash &&
                a.bloomVertexShaderHash == b.bloomVertexShaderHash &&
                a.bloomPixelShaderHash == b.bloomPixelShaderHash &&
                a.opaqueSceneColorPyramidVertexShaderHash ==
                    b.opaqueSceneColorPyramidVertexShaderHash &&
                a.opaqueSceneColorPyramidPixelShaderHash ==
                    b.opaqueSceneColorPyramidPixelShaderHash &&
               a.gtaoSurfacePixelShaderHash == b.gtaoSurfacePixelShaderHash &&
               a.gtaoHorizonPixelShaderHash == b.gtaoHorizonPixelShaderHash &&
               a.gtaoBilateralHorizontalPixelShaderHash == b.gtaoBilateralHorizontalPixelShaderHash &&
               a.gtaoBilateralVerticalPixelShaderHash == b.gtaoBilateralVerticalPixelShaderHash &&
               a.gtaoTemporalPixelShaderHash == b.gtaoTemporalPixelShaderHash &&
               a.ssrHiZBasePixelShaderHash == b.ssrHiZBasePixelShaderHash &&
               a.ssrHiZReducePixelShaderHash == b.ssrHiZReducePixelShaderHash &&
               a.ssrTracePixelShaderHash == b.ssrTracePixelShaderHash &&
               a.ssrResolvePixelShaderHash == b.ssrResolvePixelShaderHash &&
               a.colorGradingVertexShaderHash == b.colorGradingVertexShaderHash &&
               a.colorGradingPixelShaderHash == b.colorGradingPixelShaderHash &&
               a.chromaticAberrationVertexShaderHash == b.chromaticAberrationVertexShaderHash &&
               a.chromaticAberrationPixelShaderHash == b.chromaticAberrationPixelShaderHash &&
               a.filmGrainVertexShaderHash == b.filmGrainVertexShaderHash &&
               a.filmGrainPixelShaderHash == b.filmGrainPixelShaderHash &&
               a.fxaaVertexShaderHash == b.fxaaVertexShaderHash &&
               a.fxaaPixelShaderHash == b.fxaaPixelShaderHash &&
               a.taaVertexShaderHash == b.taaVertexShaderHash &&
                a.taaResolvePixelShaderHash == b.taaResolvePixelShaderHash &&
               a.vignetteVertexShaderHash == b.vignetteVertexShaderHash &&
               a.vignettePixelShaderHash == b.vignettePixelShaderHash &&
               a.skyboxVertexShaderHash == b.skyboxVertexShaderHash &&
               a.skyboxPixelShaderHash == b.skyboxPixelShaderHash &&
               a.uiVertexShaderHash == b.uiVertexShaderHash &&
               a.uiPixelShaderHash == b.uiPixelShaderHash &&
               a.renderTargetFormat == b.renderTargetFormat &&
               a.postProcessIntermediateFormat == b.postProcessIntermediateFormat &&
               a.toneMappingOutputFormat == b.toneMappingOutputFormat &&
               a.depthStencilFormat == b.depthStencilFormat &&
               a.reverseZ == b.reverseZ &&
               a.opaquePipelineHash == b.opaquePipelineHash &&
               a.maskedPipelineHash == b.maskedPipelineHash &&
               a.transparentPipelineHash == b.transparentPipelineHash &&
               a.skyboxPipelineHash == b.skyboxPipelineHash &&
               a.toneMappingPipelineHash == b.toneMappingPipelineHash &&
               a.screenSpaceOutlinePipelineHash == b.screenSpaceOutlinePipelineHash &&
               a.screenSpaceOutlineVerifierPipelineHash == b.screenSpaceOutlineVerifierPipelineHash &&
                a.bloomPipelineHash == b.bloomPipelineHash &&
                a.opaqueSceneColorPyramidPipelineHash ==
                    b.opaqueSceneColorPyramidPipelineHash &&
               a.gtaoSurfacePipelineHash == b.gtaoSurfacePipelineHash &&
               a.gtaoHorizonPipelineHash == b.gtaoHorizonPipelineHash &&
               a.gtaoBilateralHorizontalPipelineHash == b.gtaoBilateralHorizontalPipelineHash &&
               a.gtaoBilateralVerticalPipelineHash == b.gtaoBilateralVerticalPipelineHash &&
               a.gtaoTemporalPipelineHash == b.gtaoTemporalPipelineHash &&
               a.ssrHiZBasePipelineHash == b.ssrHiZBasePipelineHash &&
               a.ssrHiZReducePipelineHash == b.ssrHiZReducePipelineHash &&
               a.ssrTracePipelineHash == b.ssrTracePipelineHash &&
               a.ssrResolvePipelineHash == b.ssrResolvePipelineHash &&
               a.colorGradingPipelineHash == b.colorGradingPipelineHash &&
               a.chromaticAberrationPipelineHash == b.chromaticAberrationPipelineHash &&
               a.filmGrainPipelineHash == b.filmGrainPipelineHash &&
               a.fxaaPipelineHash == b.fxaaPipelineHash &&
                a.taaResolvePipelineHash == b.taaResolvePipelineHash &&
               a.vignettePipelineHash == b.vignettePipelineHash &&
               a.uiPipelineHash == b.uiPipelineHash;
    }
} // namespace RVX
