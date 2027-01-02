#include "Common/AtmosphereTransferNative.h"
#include "Common/FroxelLightingNative.h"
#include "Common/PhysicalExposureNative.h"
#include "Common/TAAStableGridNative.h"
#include "Common/TemporalReconstructionNative.h"
#include "Common/TransparentTemporalNative.h"

TEST(DX12Validation, TAAReconstructsStableGridWithResetReactiveAndMovingHistory)
{
    RVX::Test::RunTAAStableGridReference(RVX::RHIBackendType::DX12);
}

TEST(DX12Validation, TransparentTemporalResolveMatchesReferenceAndPreservesOpaqueMotion)
{
    RVX::Test::RunTransparentTemporalReference(RVX::RHIBackendType::DX12);
}

TEST(DX12Validation, TransparentTemporalResetRejectsQualifiedSurfaceHistory)
{
    RVX::Test::RunTransparentTemporalReference(RVX::RHIBackendType::DX12, false);
}

TEST(DX12Validation, PhysicalExposureCameraReference)
{
    RVX::Test::PhysicalExposureNative::CheckCamera();
}

TEST(DX12Validation, PhysicalExposureToneMappingCalibration)
{
    RVX::Test::PhysicalExposureNative::CheckToneMapping(RVX::RHIBackendType::DX12);
}

TEST(DX12Validation, TemporalReconstructionDeviceHistoriesAndReactiveRecovery)
{
    RVX::Test::RunTemporalReconstructionReference(RVX::RHIBackendType::DX12);
}

TEST(DX12Validation, AtmosphereTransferLayeredRadianceAndEnergy)
{
    RVX::Test::RunAtmosphereTransferReference(RVX::RHIBackendType::DX12);
}

TEST(DX12Validation, FroxelLightingCascadesPointFacesAndTransfer)
{
    RVX::Test::RunFroxelLightingReference(RVX::RHIBackendType::DX12);
}
