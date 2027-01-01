#include "Common/VirtualGeometryNative.h"
#include "Common/VirtualGeometryRasterNative.h"

TEST(DX12Validation, VirtualGeometryGpuCullingMatchesDirectColorAndDepth)
{
    RVX::Test::VirtualGeometryNative::Run(RVX::RHIBackendType::DX12);
}

TEST(DX12Validation, VirtualGeometryProductionBlocksMatchDirectColorAndDepth)
{
    RVX::Test::VirtualGeometryRasterNative::Run(RVX::RHIBackendType::DX12);
}
