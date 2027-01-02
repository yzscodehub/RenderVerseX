#pragma once

/**
 * @file RenderChannel.h
 * @brief Carries values of any type from the scene to the renderer.
 */

#include "RenderContracts/RenderFrameTypes.h"

#include <memory>
#include <span>
#include <typeindex>
#include <utility>
#include <vector>

namespace RVX
{
    /** @brief What one entity hands to the renderer. */
    template<typename T>
    struct RenderChannelItem
    {
        RenderSceneObjectSourceIdentity source;
        /** Changes whenever the value does. */
        uint64 revision = 0;
        T value;
    };

    class RenderChannelData
    {
    public:
        virtual ~RenderChannelData() = default;
    };

    /** @brief All items of one type. Frames share it until an item changes. */
    template<typename T>
    class RenderChannelItems final : public RenderChannelData
    {
    public:
        explicit RenderChannelItems(std::vector<RenderChannelItem<T>> values) : items(std::move(values)) {}

        const std::vector<RenderChannelItem<T>> items;
    };

    /**
     * @brief The channels of one frame. Nothing in it changes, so threads can share it.
     *
     * The type of the value names the channel. A value that does not have a fixed size
     * keeps its data in a shared read-only block.
     */
    class RenderChannelSet final
    {
    public:
        /** @brief Empty if nothing was published. Valid as long as this set or a copy of it. */
        template<typename T>
        [[nodiscard]] std::span<const RenderChannelItem<T>> Get() const
        {
            for (const auto& [type, data] : m_channels)
            {
                if (type == typeid(T))
                {
                    return static_cast<const RenderChannelItems<T>&>(*data).items;
                }
            }
            return {};
        }

        template<typename T>
        void Set(std::shared_ptr<const RenderChannelItems<T>> data)
        {
            m_channels.emplace_back(typeid(T), std::move(data));
        }

        [[nodiscard]] size_t GetChannelCount() const { return m_channels.size(); }

    private:
        std::vector<std::pair<std::type_index, std::shared_ptr<const RenderChannelData>>> m_channels;
    };
} // namespace RVX
