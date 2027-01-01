#include "Common/VirtualGeometryNative.h"
#include "Common/VirtualGeometryRasterNative.h"

TEST(VulkanValidation, VirtualGeometryGpuCullingMatchesDirectColorAndDepth)
{
    RVX::Test::VirtualGeometryNative::Run(RVX::RHIBackendType::Vulkan);
}

TEST(VulkanValidation, VirtualGeometryProductionBlocksMatchDirectColorAndDepth)
{
    RVX::Test::VirtualGeometryRasterNative::Run(RVX::RHIBackendType::Vulkan);
}
