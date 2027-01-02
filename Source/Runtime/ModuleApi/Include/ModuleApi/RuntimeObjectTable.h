#pragma once

/**
 * @file RuntimeObjectTable.h
 * @brief Keeps one run-time object for every entity that needs one.
 */

#include "ECS/Entity.h"
#include "ModuleApi/IModule.h"

#include <functional>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace RVX
{
    /**
     * @brief Creates, updates and frees run-time objects so that they match the entities.
     *
     * A fragment holds plain values. A module often has more for an entity: buffers, a
     * simulation state, a handle of another system. Freeing may fail, for example while
     * the GPU still reads a buffer. The table then keeps the object and tries again.
     */
    template<typename Object>
    class RuntimeObjectTable final
    {
    public:
        /** @brief Free one object. Return false if it has to stay for now. */
        using Free = std::function<bool(Object&)>;

        explicit RuntimeObjectTable(Free free) : m_free(std::move(free)) {}
        ~RuntimeObjectTable()
        {
            for (Entry& entry : m_entries)
            {
                static_cast<void>(m_free(entry.object));
            }
        }
        RuntimeObjectTable(const RuntimeObjectTable&) = delete;
        RuntimeObjectTable& operator=(const RuntimeObjectTable&) = delete;

        /**
         * @brief Match the objects to the entities that need one in this frame.
         * @param create `std::optional<Object>(entity, source)`, nothing if it has to wait
         * @param update `void(entity, source, Object&)`, also called right after create
         */
        template<typename Source, typename Create, typename Update>
        void Synchronize(std::span<const std::pair<ECS::EntityHandle, Source>> sources, Create&& create,
                         Update&& update)
        {
            ++m_pass;
            for (const auto& [entity, source] : sources)
            {
                Entry* entry = FindEntry(entity);
                if (entry == nullptr)
                {
                    std::optional<Object> object = create(entity, source);
                    if (!object.has_value())
                    {
                        continue;
                    }
                    m_index.emplace(entity, m_entries.size());
                    m_entries.push_back({entity, std::move(*object)});
                    entry = &m_entries.back();
                }
                entry->lastPass = m_pass;
                update(entity, source, entry->object);
            }
            for (size_t i = m_entries.size(); i-- > 0;)
            {
                if (m_entries[i].lastPass != m_pass && m_free(m_entries[i].object))
                {
                    Erase(i);
                }
            }
        }

        /** @brief Free the objects of these entities and confirm the ones that have none left. */
        void Release(std::span<const ECS::EntityHandle> entities, ReleaseReceipt& receipt)
        {
            for (const ECS::EntityHandle entity : entities)
            {
                const auto found = m_index.find(entity);
                if (found != m_index.end())
                {
                    if (!m_free(m_entries[found->second].object))
                    {
                        continue;
                    }
                    Erase(found->second);
                }
                receipt.Confirm(entity);
            }
        }

        [[nodiscard]] Object* Find(ECS::EntityHandle entity)
        {
            Entry* entry = FindEntry(entity);
            return entry != nullptr ? &entry->object : nullptr;
        }
        [[nodiscard]] size_t GetCount() const { return m_entries.size(); }

    private:
        struct Entry
        {
            ECS::EntityHandle entity;
            Object object;
            uint64 lastPass = 0;
        };

        [[nodiscard]] Entry* FindEntry(ECS::EntityHandle entity)
        {
            const auto found = m_index.find(entity);
            return found != m_index.end() ? &m_entries[found->second] : nullptr;
        }

        void Erase(size_t position)
        {
            m_index.erase(m_entries[position].entity);
            if (position + 1 != m_entries.size())
            {
                m_entries[position] = std::move(m_entries.back());
                m_index[m_entries[position].entity] = position;
            }
            m_entries.pop_back();
        }

        Free m_free;
        std::vector<Entry> m_entries;
        std::unordered_map<ECS::EntityHandle, size_t> m_index;
        uint64 m_pass = 0;
    };
} // namespace RVX
