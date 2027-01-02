#pragma once

#include "Tools/AssetPipeline.h"

#include <functional>
#include <string_view>
#include <system_error>

namespace RVX::Tools::Detail
{
    // Publication failures occur after staging. Keep injection per invocation,
    // outside both the public AssetPipeline contract and the command line.
    enum class CookPublicationStep : uint8
    {
        PublishExternalManifest,
        RestoreOutput,
        RemoveOutputBackup,
        RemoveManifestBackup
    };

    struct CookPublicationHooks
    {
        std::function<std::error_code(CookPublicationStep, const fs::path&)> before;
        std::function<void(const fs::path&, std::string_view)> warning;
    };

    CookManifest CookDirectory(AssetPipeline& pipeline,
                               const fs::path& sourceDir,
                               const fs::path& outputDir,
                               bool recursive,
                               const fs::path& manifestPath,
                               const CookPublicationHooks& hooks,
                               AssetPipeline::ProgressCallback callback = {},
                               AssetPipeline::ImportOptionsProvider optionsProvider = {},
                               AssetPipeline::StagingMutator stagingMutator = {});
}
