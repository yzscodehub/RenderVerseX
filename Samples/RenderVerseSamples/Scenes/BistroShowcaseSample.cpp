#include "Scenes/BistroShowcaseSample.h"

#include "Samples/SampleContext.h"
#include "Samples/SampleRenderPathPolicy.h"
#include "Samples/SampleRenderQualityDiagnostics.h"
#include "Samples/SampleShowcase.h"

namespace RVX
{
    const SampleInfo& BistroShowcaseSample::GetInfo() const noexcept
    {
        static const SampleInfo info = []
        {
            SampleInfo value{
                "bistro-showcase", "Bistro at Dusk",
                "A Paris corner cafe at sunset, from the terrace to the dining room",
                "bistro-v1", SampleAssetPolicy::Fixed,
                "courtyard-environment-v1", SampleEnvironmentPolicy::Required,
                true, SampleRenderPath::Auto};
            value.requiredCookedAssetIds = {value.defaultAssetId, value.defaultEnvironmentId};
            return value;
        }();
        return info;
    }

    bool BistroShowcaseSample::Setup(SampleContext& context, std::string& outError)
    {
        m_failure.clear();
        const SampleShowcaseDefinition* definition =
            FindSampleShowcaseDefinition(GetInfo().id, outError);
        if (definition == nullptr)
        {
            return false;
        }
        const SampleShowcaseStyle& style = GetSampleShowcaseStyle(
            *definition, context.options.showcaseProfile);
        m_renderPath = context.options.renderPath;
        if (!ApplySampleRenderPathPolicy(m_renderPath, context.renderSettings.gpuCulling, outError))
        {
            return false;
        }

        const SampleInfo& info = GetInfo();
        if (!context.models.RequestByAssetId(info.defaultAssetId, m_bistro, outError))
        {
            return false;
        }
        SampleEnvironmentLoadOptions environment;
        environment.quality = context.options.quality;
        environment.smoke = context.options.smoke;
        if (!context.environments.RequestByAssetId(info.defaultEnvironmentId, environment, m_environment, outError))
        {
            Shutdown(context);
            return false;
        }

        for (const SampleShowcaseLight& light : definition->lights)
        {
            if (!CreateSampleShowcaseLight(context, light).IsValid())
            {
                outError = "Could not create the Bistro lighting rig";
                Shutdown(context);
                return false;
            }
        }
        ApplySampleShowcaseStyle(context, style);
        return true;
    }

    void BistroShowcaseSample::Update(SampleContext& context, float)
    {
        if (!m_failure.empty())
        {
            return;
        }
        context.models.PollReadiness(m_bistro);
        const auto& model = m_bistro.status;
        if (model.IsTerminal())
        {
            m_failure = "Bistro model loading failed: " + model.diagnostic;
            return;
        }
        const auto environment = context.environments.UpdateReadiness(m_environment);
        if (environment.IsTerminal())
        {
            m_failure = "Bistro environment loading failed: " + environment.diagnostic;
        }
    }

    SampleReadiness BistroShowcaseSample::GetReadiness(const SampleRenderDiagnostics& diagnostics) const
    {
        if (!m_failure.empty())
        {
            return SampleReadiness::Failed(m_failure);
        }
        if (!m_bistro.IsFullyResident() || !m_environment.IsValid())
        {
            return SampleReadiness::Pending("Waiting for the complete Bistro scene and environment");
        }
        if (!HasSampleRenderQualityPresentedScene(diagnostics, 1) ||
            !IsSampleRenderPathExecutionQualified(m_renderPath, diagnostics))
        {
            return SampleReadiness::Pending("Waiting for a presented Bistro frame");
        }
        return SampleReadiness::Ready();
    }

    bool BistroShowcaseSample::ValidateResult(const SampleRenderDiagnostics& diagnostics,
                                             std::string& outError) const
    {
        const auto readiness = GetReadiness(diagnostics);
        outError = readiness.reason;
        return readiness.IsReady();
    }

    void BistroShowcaseSample::AppendReport(SampleFeatureReporter& reporter) const
    {
        if (m_bistro.IsFullyResident())
        {
            reporter.Enable("BistroFullyResident");
            const auto& metadata = m_bistro.status.modelMetadata;
            reporter.ResourceDiagnostic("bistro.source_nodes=" + std::to_string(metadata.sourceNodeCount));
            reporter.ResourceDiagnostic("bistro.materials=" + std::to_string(metadata.materialAssetIds.size()));
        }
        reporter.ResourceDiagnostic("Amazon Lumberyard Bistro, NVIDIA ORCA, CC BY 4.0; NVIDIA RTXGI glTF");
        reporter.ResourceDiagnostic("Bistro at dusk, courtyard IBL, late sun, pendant and lantern lighting, manual EV100=0.85");
        if (!m_failure.empty())
        {
            reporter.Fallback(m_failure);
        }
    }

    void BistroShowcaseSample::Shutdown(SampleContext& context)
    {
        static_cast<void>(context.models.Cancel(m_bistro));
        static_cast<void>(context.environments.Cancel(m_environment));
    }
}
