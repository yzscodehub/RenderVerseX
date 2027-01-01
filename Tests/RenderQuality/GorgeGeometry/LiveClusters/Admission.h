#pragma once

#include "LiveData.h"

#include <bit>
#include <span>
#include <stdexcept>

namespace RVX::GorgeLab::Live
{
    struct Option
    {
        uint32 node = 0;
        uint32 savedLeaves = 0;
        uint64 pageMask = 0;
    };

    // The group contains at most nine actually submitted instances, so an
    // exact 511-subset search is cheap. A page shared by instances counts once.
    // Evaluate only complete ranges already admitted by the GPU storage limit.
    inline uint32 ChooseRanges(std::span<const Option> choices, uint32 maxPages)
    {
        if (choices.size()>9 || maxPages==0 || maxPages>38)
            throw std::invalid_argument("Unexpected mesh 211 page budget");
        uint32 seen = 0;
        for (const auto& option : choices)
        {
            if (option.node<66 || option.node>82 || option.node%2 || !option.savedLeaves ||
                option.savedLeaves>=LeafCount || !option.pageMask || option.pageMask>>38u)
                throw std::invalid_argument("Unbound mesh 211 candidate");
            const uint32 bit = 1u << ((82u-option.node)/2u);
            if (seen & bit)
                throw std::invalid_argument("Repeated mesh 211 node");
            seen |= bit;
        }

        uint32 best = 0, bestSaved = 0, bestPages = 0, bestCost = 0, bestNodes = 0;
        for (uint32 subset = 1; subset < (1u << choices.size()); ++subset)
        {
            uint64 demand = 0;
            uint32 saved = 0, cost = 0, nodes = 0;
            for (size_t i=0; i<choices.size(); ++i)
            {
                if (!(subset & (1u << i)))
                    continue;
                demand |= choices[i].pageMask;
                saved += choices[i].savedLeaves;
                cost += LeafCount-choices[i].savedLeaves;
                nodes |= 1u << ((82u-choices[i].node)/2u);
            }
            const uint32 pages = static_cast<uint32>(std::popcount(demand));
            // A larger node mask prefers the lower source node at the first
            // difference. Equal savings and equal cost imply equal node count.
            if (pages > maxPages || saved < bestSaved ||
                (saved==bestSaved && (pages>bestPages ||
                 (pages==bestPages && (cost>bestCost || (cost==bestCost && nodes<=bestNodes))))))
                continue;
            best = subset;
            bestSaved = saved;
            bestPages = pages;
            bestCost = cost;
            bestNodes = nodes;
        }
        return best;
    }
}
