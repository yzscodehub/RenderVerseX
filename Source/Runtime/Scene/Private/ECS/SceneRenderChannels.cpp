#include "Scene/ECS/SceneRenderChannels.h"

namespace RVX::SceneECS
{
RenderChannelSet SceneRenderChannels::Freeze()
{
    RenderChannelSet channels;
    for (const auto& [type, channel] : m_channels)
    {
        channel->Freeze(m_frame, channels);
    }
    ++m_frame;
    return channels;
}

std::unique_ptr<SceneRenderChannels::IChannel>& SceneRenderChannels::FindOrAdd(std::type_index type)
{
    for (auto& [existing, channel] : m_channels)
    {
        if (existing == type)
        {
            return channel;
        }
    }
    return m_channels.emplace_back(type, nullptr).second;
}
} // namespace RVX::SceneECS
