#pragma once

#include "Core/Hash/SHA256.h"
#include "Render/PostProcess/DisplayCapture.h"
#include "RenderContracts/RenderExposure.h"
#include "SampleTemporalCapture.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace RVX::SampleDisplayStudy
{
    inline constexpr float32 RVX_F_NUMBER = 2.0f;
    inline constexpr float32 RVX_SHUTTER_SECONDS = 1.0f / 60.0f;
    inline constexpr float32 RVX_ISO_SPEED = 12000.0f;

    inline bool IsMode(std::string_view mode)
    {
        return mode == "reference" || mode == "physical" || mode == "white" ||
            mode == "local" || mode == "auto" || mode == "neutral";
    }

    inline bool Configure(RenderPostProcessSettings& post, std::string_view mode)
    {
        if (!IsMode(mode) || post.exposureSettings.mode != RenderExposureMode::ManualEV100 ||
            post.toneMappingOperator != RenderToneMappingOperator::ACES || !post.enabled ||
            !post.enableColorGrading)
            return false;
        // Each trial changes one part of the same real-scene exposure/display chain.
        // The f-number and shutter describe metering only, not optical blur.
        post.captureDisplayInput = true;
        post.displayResponse = {};
        if (mode == "physical")
            return TryCalculatePhysicalCameraEV100(RVX_F_NUMBER, RVX_SHUTTER_SECONDS,
                RVX_ISO_SPEED, post.exposureSettings.manualEV100);
        if (mode == "white")
            post.displayResponse = {0.94489346f, 1.01960327f, 1.33122123f, 0.0f};
        else if (mode == "local")
            post.displayResponse[3] = 1.0f;
        else if (mode == "auto")
            post.exposureSettings.mode = RenderExposureMode::HistogramAuto;
        else if (mode == "neutral")
            post.toneMappingOperator = RenderToneMappingOperator::Neutral;
        return true;
    }

    inline bool Write(const std::filesystem::path& original, std::string_view mode,
                      const RenderPostProcessSettings& post, const RenderDiagnosticsSnapshot& snapshot,
                      uint64 frame, std::string& error)
    {
        const auto& request = snapshot.lastCapture;
        const auto& receipt = snapshot.frameFeatures.executionReceipt;
        if (!frame || !post.captureDisplayInput || !IsMode(mode) ||
            snapshot.lastPresentedFrameSequence != frame || snapshot.lastSubmittedFrameSequence != frame ||
            !request.IsComplete() || request.frameSequence != frame || request.requestId != 1u ||
            !request.displayInput || request.kind != RenderFrameCaptureKind::Color ||
            !receipt.presented || !receipt.succeeded || receipt.frameIdentity.frameSequence != frame ||
            !receipt.postProcess.toneMapExposureStateHash ||
            receipt.postProcess.toneMapExposureStateHash != receipt.postProcess.exposureStateContentHash)
        {
            error = "Missing frame-bound display capture";
            return false;
        }
        const auto& d = *request.displayInput;
        const uint64 pixels = uint64{d.width} * d.height;
        if (d.frameSequence != frame || d.requestId != request.requestId ||
            d.exposureIdentity != receipt.postProcess.exposureStateContentHash ||
            d.width != 2560 || d.height != 1440 || d.width != request.width || d.height != request.height ||
            d.hdrRGBA16F.size() != pixels * 8u || d.toneBytes.size() != pixels * 4u ||
            (d.outputFormat != RHIFormat::RGBA8_UNORM && d.outputFormat != RHIFormat::BGRA8_UNORM))
        {
            error = "Invalid display input, response or exposure";
            return false;
        }
        auto write = [&](const char* suffix, const void* bytes, size_t size)
        {
            auto path = original;
            path.replace_extension();
            path += suffix;
            return SampleTemporalCapture::WriteNew(path, [&](const auto& temporary)
            {
                std::ofstream out(temporary, std::ios::binary);
                out.write(static_cast<const char*>(bytes), static_cast<std::streamsize>(size));
                out.close();
                if (!out)
                    error = "Cannot write the display input evidence";
                return static_cast<bool>(out);
            }, error);
        };
        if (!write("-display.hdr16", d.hdrRGBA16F.data(), d.hdrRGBA16F.size()) ||
            !write("-display.tone8", d.toneBytes.data(), d.toneBytes.size()))
            return false;
        auto hash = [](const auto& bytes)
        {
            return Hash::FormatSHA256Digest(Hash::ComputeSHA256(bytes.data(), bytes.size()));
        };
        const auto& settings = post.exposureSettings;
        const auto& response = post.displayResponse;
        nlohmann::json data{
            {"schema", "RVX.DisplayReadback.v1"}, {"frameSequence", d.frameSequence},
            {"requestId", d.requestId}, {"width", d.width}, {"height", d.height}, {"mode", std::string(mode)},
            {"outputFormat", d.outputFormat == RHIFormat::RGBA8_UNORM ? "rgba8-unorm" : "bgra8-unorm"},
            {"exposureIdentity", d.exposureIdentity}, {"exposureWords", d.exposureWords},
            {"hdrSha256", hash(d.hdrRGBA16F)}, {"toneSha256", hash(d.toneBytes)},
            {"coneGains", {response[0], response[1], response[2]}}, {"localStrength", response[3]},
            {"operator", post.toneMappingOperator == RenderToneMappingOperator::Neutral ? "neutral" : "aces"},
            {"gamma", post.gamma}, {"manualEV100", settings.manualEV100},
            {"exposureMode", settings.mode == RenderExposureMode::HistogramAuto ? "histogram-auto" : "manual-ev100"}
        };
        if (mode == "physical")
            data["physical"] = {{"fNumber", RVX_F_NUMBER}, {"shutterSeconds", RVX_SHUTTER_SECONDS},
                                {"isoSpeed", RVX_ISO_SPEED}};
        const std::string json = data.dump(2) + '\n';
        return write("-display.json", json.data(), json.size());
    }
}
