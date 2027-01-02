#pragma once

#include "EngineDevelopmentComposition/EngineDevelopmentComposition.h"
#include "Render/PipelineCache.h"

#include <gtest/gtest.h>
#include <array>
#include <cstring>
#include <filesystem>

namespace RVX::Test
{
    // Equal-depth, equal-normal surfaces isolate the material boundary. The
    // radiance mode must preserve each constant color; irradiance may mix.
    inline void ValidateIndirectRadianceFilterNative(
        IRHIDevice& device, const std::filesystem::path& shaderDirectory)
    {
        auto provider=CreateDevelopmentShaderProgramProviderFactory(shaderDirectory)();
        ASSERT_TRUE(provider);
        PipelineCache cache(*provider);
        ASSERT_TRUE(cache.Initialize(&device,shaderDirectory.string()));
        auto* pipeline=cache.GetDiffuseGISpatialPipeline();
        auto* layout=cache.GetDiffuseGISpatialSetLayout();
        ASSERT_TRUE(pipeline && layout) << cache.GetLastError();
        constexpr uint32 width=8,height=4,pitch=256;
        for (bool materialized : {false,true})
        for (uint32 step : {1u,2u})
        {
            SCOPED_TRACE(materialized);
            SCOPED_TRACE(step);
            auto commands=device.CreateCommandContext(RHICommandQueueType::Graphics);
            ASSERT_TRUE(commands); commands->Begin();
            const std::array<RHIFormat,4> formats{RHIFormat::RGBA32_FLOAT,
                RHIFormat::R32_FLOAT,RHIFormat::RGBA32_FLOAT,RHIFormat::R32_UINT};
            std::array<RHITextureRef,4> sources;
            std::array<RHITextureViewRef,4> srvs;
            std::array<RHIBufferRef,4> uploads;
            for(uint32 i=0;i<4;++i)
            {
                sources[i]=device.CreateTexture(RHITextureDesc::Texture2D(width,height,formats[i],
                    RHITextureUsage::ShaderResource|RHITextureUsage::CopyDst));
                ASSERT_TRUE(sources[i]);
                RHITextureViewDesc vd;vd.type=RHITextureViewType::ShaderResource;vd.format=formats[i];
                srvs[i]=device.CreateTextureView(sources[i].Get(),vd);ASSERT_TRUE(srvs[i]);
                RHIBufferDesc ud;ud.size=pitch*height;ud.usage=RHIBufferUsage::CopySrc;
                ud.memoryType=RHIMemoryType::Upload;uploads[i]=device.CreateBuffer(ud);ASSERT_TRUE(uploads[i]);
                auto* bytes=static_cast<uint8*>(uploads[i]->Map());ASSERT_TRUE(bytes);
                std::memset(bytes,0,pitch*height);
                for(uint32 y=0;y<height;++y) for(uint32 x=0;x<width;++x)
                {
                    auto* row=reinterpret_cast<float32*>(bytes+y*pitch);
                    if(i==0)
                    {
                        const std::array<float32,4> color=x<width/2 ?
                            std::array<float32,4>{1,0.125f,0.25f,1} : std::array<float32,4>{8,4,2,1};
                        std::memcpy(row+x*4,color.data(),16);
                    }
                    else if(i==1) row[x]=0.75f;
                    else if(i==2)
                    {
                        row[x*4]=row[x*4+1]=0.5f;row[x*4+2]=1;row[x*4+3]=0;
                    }
                    else reinterpret_cast<uint32*>(row)[x]=x<width/2 ? 7u : 8u;
                }
                uploads[i]->Unmap();
                RHIBufferTextureCopyDesc copy;copy.bufferRowPitch=pitch;copy.textureRegion={0,0,width,height};
                commands->TextureBarrier(sources[i].Get(),RHIResourceState::Undefined,RHIResourceState::CopyDest);
                commands->CopyBufferToTexture(uploads[i].Get(),sources[i].Get(),copy);
                commands->TextureBarrier(sources[i].Get(),RHIResourceState::CopyDest,RHIResourceState::ShaderResource);
            }
            // FP32 output isolates the numerical filter from fp16 storage.
            auto output=device.CreateTexture(RHITextureDesc::Texture2D(width,height,RHIFormat::RGBA32_FLOAT,
                RHITextureUsage::UnorderedAccess|RHITextureUsage::CopySrc));ASSERT_TRUE(output);
            RHITextureViewDesc ov;ov.type=RHITextureViewType::UnorderedAccess;ov.format=RHIFormat::RGBA32_FLOAT;
            auto uav=device.CreateTextureView(output.Get(),ov);ASSERT_TRUE(uav);
            struct Parameters{Vec4 projection;std::array<uint32,4> extent;};
            Parameters parameters{Vec4(-1,-0.5f,-1,0),{width,height,step,materialized?1u:0u}};
            RHIBufferDesc cbd;cbd.size=256;cbd.usage=RHIBufferUsage::Constant;cbd.memoryType=RHIMemoryType::Upload;
            auto cb=device.CreateBuffer(cbd);ASSERT_TRUE(cb);auto* ptr=cb->Map();ASSERT_TRUE(ptr);
            std::memset(ptr,0,256);std::memcpy(ptr,&parameters,sizeof(parameters));cb->Unmap();
            RHIDescriptorSetDesc ds;ds.SetLayout(layout).BindTexture(0,srvs[0].Get())
                .BindTexture(1,srvs[1].Get()).BindTexture(2,srvs[2].Get())
                .BindTexture(3,uav.Get()).BindBuffer(4,cb.Get(),0,256).BindTexture(5,srvs[3].Get());
            auto set=device.CreateDescriptorSet(ds);ASSERT_TRUE(set);
            commands->TextureBarrier(output.Get(),RHIResourceState::Undefined,RHIResourceState::UnorderedAccess);
            commands->SetPipeline(pipeline);commands->SetDescriptorSet(0,set.Get());commands->Dispatch(1,1,1);
            RHIBufferDesc rd;rd.size=pitch*height;rd.usage=RHIBufferUsage::CopyDst;rd.memoryType=RHIMemoryType::Readback;
            auto readback=device.CreateBuffer(rd);ASSERT_TRUE(readback);
            commands->TextureBarrier(output.Get(),RHIResourceState::UnorderedAccess,RHIResourceState::CopySource);
            RHIBufferTextureCopyDesc copy;copy.bufferRowPitch=pitch;copy.textureRegion={0,0,width,height};
            commands->CopyTextureToBuffer(output.Get(),readback.Get(),copy);commands->End();
            auto fence=device.CreateFence(0);ASSERT_TRUE(fence);
            const uint64 submitted=device.SubmitCommandContext(commands.Get(),fence.Get());ASSERT_NE(submitted,0u);
            device.WaitForFence(fence.Get(),submitted);ASSERT_GE(fence->GetCompletedValue(),submitted);
            const auto* bytes=static_cast<const uint8*>(readback->Map());ASSERT_TRUE(bytes);
            for(uint32 y=0;y<height;++y) for(uint32 x=0;x<width;++x)
            {
                const auto* color=reinterpret_cast<const float32*>(bytes+y*pitch)+x*4;
                if(materialized)
                {
                    const std::array<float32,3> expected=x<width/2 ?
                        std::array<float32,3>{1,0.125f,0.25f} : std::array<float32,3>{8,4,2};
                    for(uint32 c=0;c<3;++c) EXPECT_NEAR(color[c],expected[c],0.00002f);
                }
                else if(x==width/2-1)
                {
                    EXPECT_GT(color[0],1.1f);EXPECT_LT(color[0],8.0f);
                }
                EXPECT_FLOAT_EQ(color[3],1.0f);
            }
            readback->Unmap();
        }
    }
}
