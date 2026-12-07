/****************************************************************************
 Copyright (c) 2019-present Simdsoft Limited.

 https://axmol.dev/

 SPDX-License-Identifier: MIT
 ****************************************************************************/

#include "axmol/base/MultiTouchDispatcher.h"

#include <algorithm>
#include <new>

#include "axmol/base/Logging.h"
#include "axmol/base/Profiling.h"

namespace ax
{

MultiTouchDispatcher::MultiTouchDispatcher()
{
    // Pre-reserve so a 100-touch batch never reallocates on the hot path.
    _dispatchTable.reserve(256);
    _hitChain.reserve(8);
}

MultiTouchDispatcher::~MultiTouchDispatcher() = default;

MultiTouchDispatcher* MultiTouchDispatcher::create()
{
    auto ret = new (std::nothrow) MultiTouchDispatcher();
    if (ret)
        ret->autorelease();
    return ret;
}

MultiTouchDispatcher::TouchSlot* MultiTouchDispatcher::findSlot(intptr_t touchId)
{
    auto iter = _touchSlots.find(touchId);
    return iter != _touchSlots.end() ? &iter->second : nullptr;
}

const MultiTouchDispatcher::TouchSlot* MultiTouchDispatcher::findSlot(intptr_t touchId) const
{
    auto iter = _touchSlots.find(touchId);
    return iter != _touchSlots.end() ? &iter->second : nullptr;
}

MultiTouchDispatcher::TouchSlot& MultiTouchDispatcher::ensureSlot(intptr_t touchId)
{
    return _touchSlots.try_emplace(touchId).first->second;
}

void MultiTouchDispatcher::beginBatch()
{
    AXASSERT(!_dispatching, "beginBatch() must not be called from a deliver callback");
    _dispatchTable.clear();
    _batching = true;
}

bool MultiTouchDispatcher::addTouch(intptr_t touchId)
{
    AXASSERT(!_dispatching, "addTouch() must not be called from a deliver callback");
    if (!_batching || _dispatching)
        return false;

    auto& slot = ensureSlot(touchId);
    if (slot.active)
    {
        // Same touch id pressed again without a lift (OS gesture interception,
        // platform id recycling). Invalidate the stale press and re-arm the slot.
        AXLOGW("[MultiTouchDispatcher] Touch {} pressed again without lift; invalidating stale press.", touchId);
        ++slot.generation;
        slot.consumed = false;
    }
    slot.active = true;

    _hitChain.clear();
    if (_hitChainResolver)
        _hitChainResolver(touchId, _hitChain);

    // Re-fetch: the resolver may have touched the slot map and invalidated the reference.
    const auto* refreshed = findSlot(touchId);
    const auto generation = refreshed ? refreshed->generation : 0;

    for (const auto& hit : _hitChain)
    {
        if (!hit.first)
            continue;
        _dispatchTable.emplace_back(
            TouchDispatchEntry{touchId, WeakPtr<Node>{hit.first}, hit.second, 0, false, generation});
    }
    return true;
}

void MultiTouchDispatcher::dispatchBatch()
{
    AX_PROFILER_ZONE_SCOPED;

    if (!_batching)
        return;
    _batching = false;

    // Sort BEFORE dispatching: touch id ascending, then hit depth descending
    // (front-most widget first). Stable so equal keys keep insertion order.
    std::stable_sort(_dispatchTable.begin(), _dispatchTable.end(),
                     [](const TouchDispatchEntry& lhs, const TouchDispatchEntry& rhs) {
                         if (lhs.touchId != rhs.touchId)
                             return lhs.touchId < rhs.touchId;
                         return lhs.hitDepth > rhs.hitDepth;
                     });

    // Assign the dispatch sequence in sorted order.
    const uint32_t count = static_cast<uint32_t>(_dispatchTable.size());
    for (uint32_t seq = 0; seq < count; ++seq)
        _dispatchTable[seq].dispatchSeq = seq;

    if (!_deliverCallback)
        return;

    _dispatching = true;
    for (auto& entry : _dispatchTable)
    {
        const auto* slot = findSlot(entry.touchId);
        if (!slot || slot->generation != entry.generation)
            continue;  // Stale: the press was lifted (and the id possibly reused) mid-batch.
        if (slot->consumed)
            continue;  // Already consumed: block bubbling to shallower widgets.
        if (entry.hitTarget.expired())
            continue;  // Widget destroyed during dispatch.

        if (_deliverCallback(entry))
        {
            entry.consumed = true;
            // Re-fetch after the callback: it may have released or re-pressed the touch.
            auto* mutableSlot = findSlot(entry.touchId);
            if (mutableSlot && mutableSlot->generation == entry.generation)
            {
                if (mutableSlot->consumed)
                {
                    // The callback already consumed this touch reentrantly.
                    ++_duplicateConsumeCount;
                    AXLOGW("[MultiTouchDispatcher] Duplicate consumption of touch {} detected during dispatch.",
                           entry.touchId);
                }
                mutableSlot->consumed = true;
            }
        }
    }
    _dispatching = false;
}

void MultiTouchDispatcher::cancelBatch()
{
    _batching = false;
    _dispatchTable.clear();
}

bool MultiTouchDispatcher::consumeTouch(intptr_t touchId)
{
    auto* slot = findSlot(touchId);
    if (!slot || !slot->active)
        return false;
    if (slot->consumed)
    {
        ++_duplicateConsumeCount;
        AXLOGW("[MultiTouchDispatcher] Duplicate consumption of touch {} detected.", touchId);
        return false;
    }
    slot->consumed = true;
    return true;
}

bool MultiTouchDispatcher::isTouchConsumed(intptr_t touchId) const
{
    const auto* slot = findSlot(touchId);
    return slot && slot->active && slot->consumed;
}

void MultiTouchDispatcher::releaseTouch(intptr_t touchId)
{
    auto* slot = findSlot(touchId);
    if (!slot)
        return;
    slot->active   = false;
    slot->consumed = false;
    ++slot->generation;  // A reused id must never observe this press's state.
}

void MultiTouchDispatcher::reset()
{
    _batching   = false;
    _dispatching = false;
    _dispatchTable.clear();
    _touchSlots.clear();
    _duplicateConsumeCount = 0;
}

size_t MultiTouchDispatcher::getActiveTouchCount() const
{
    size_t count = 0;
    for (const auto& pair : _touchSlots)
    {
        if (pair.second.active)
            ++count;
    }
    return count;
}

}  // namespace ax
