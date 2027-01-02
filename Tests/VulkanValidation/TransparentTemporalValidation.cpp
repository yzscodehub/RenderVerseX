#include "Common/AtmosphereTransferNative.h"
#include "Common/FroxelLightingNative.h"
#include "Common/PhysicalExposureNative.h"
#include "Common/TAAStableGridNative.h"
#include "Common/TemporalReconstructionNative.h"
#include "Common/TransparentTemporalNative.h"

TEST(VulkanValidation, TAAReconstructsStableGridWithResetReactiveAndMovingHistory)
{
    RVX::Test::RunTAAStableGridReference(RVX::RHIBackendType::Vulkan);
}

TEST(VulkanValidation, TransparentTemporalResolveMatchesReferenceAndPreservesOpaqueMotion)
{
    RVX::Test::RunTransparentTemporalReference(RVX::RHIBackendType::Vulkan);
}

TEST(VulkanValidation, TransparentTemporalResetRejectsQualifiedSurfaceHistory)
{
    RVX::Test::RunTransparentTemporalReference(RVX::RHIBackendType::Vulkan, false);
}

TEST(VulkanValidation, PhysicalExposureCameraReference)
{
    RVX::Test::PhysicalExposureNative::CheckCamera();
}

TEST(VulkanValidation, PhysicalExposureToneMappingCalibration)
{
    RVX::Test::PhysicalExposureNative::CheckToneMapping(RVX::RHIBackendType::Vulkan);
}

TEST(VulkanValidation, TemporalReconstructionDeviceHistoriesAndReactiveRecovery)
{
    RVX::Test::RunTemporalReconstructionReference(RVX::RHIBackendType::Vulkan);
}

TEST(VulkanValidation, AtmosphereTransferLayeredRadianceAndEnergy)
{
    RVX::Test::RunAtmosphereTransferReference(RVX::RHIBackendType::Vulkan);
}

TEST(VulkanValidation, FroxelLightingCascadesPointFacesAndTransfer)
{
    RVX::Test::RunFroxelLightingReference(RVX::RHIBackendType::Vulkan);
}
