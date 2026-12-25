// Copyright 2019 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
#include "gfxstream/host/external_object_manager.h"

#include <iterator>
#include <utility>
#include <vector>

#include "gfxstream/host/process_resources.h"

namespace gfxstream {
namespace host {

namespace {

// The functions below hand back what they remove, for the caller to destroy once it has released
// the lock: that can close a descriptor.

template <typename Map, typename Predicate>
std::vector<typename Map::node_type> extractIf(Map& map, Predicate predicate) {
    std::vector<typename Map::node_type> removed;
    for (auto it = map.begin(); it != map.end();) {
        const auto next = std::next(it);
        if (predicate(*it)) {
            removed.push_back(map.extract(it));
        }
        it = next;
    }
    return removed;
}

// Removes the record at `key` unless it was made from the allocation `memoryId`.
template <typename Map>
typename Map::node_type extractOlder(Map& map, const typename Map::key_type& key,
                                     uint64_t memoryId) {
    const auto found = map.find(key);
    if (found == map.end() || (memoryId != 0 && found->second.memoryId == memoryId)) {
        return {};
    }
    return map.extract(found);
}

// Called with the lock held. A process is marked dead before `removeContextRecords()` takes the
// lock, so a record is either refused here or removed there.
bool isDead(const ProcessResources* process) { return process && process->isGuestProcessDead(); }

}  // namespace

static ExternalObjectManager* sMapping() {
    static ExternalObjectManager* s = new ExternalObjectManager;
    return s;
}

// static
ExternalObjectManager* ExternalObjectManager::get() { return sMapping(); }

void ExternalObjectManager::addMapping(uint32_t ctxId, uint64_t blobId, void* addr, uint64_t size,
                                       uint32_t caching, uint64_t memoryId,
                                       const ProcessResources* process) {
    struct HostMemInfo info = {
        .addr = addr,
        .size = size,
        .caching = caching,
        .memoryId = memoryId,
    };

    auto key = std::make_pair(ctxId, blobId);
    decltype(mBlobDescriptorInfos)::node_type olderDescriptor;
    std::lock_guard<std::mutex> lock(mMutex);
    if (isDead(process)) {
        return;
    }
    olderDescriptor = extractOlder(mBlobDescriptorInfos, key, memoryId);
    extractOlder(mHostMemInfos, key, memoryId);
    mHostMemInfos.try_emplace(key, info);
}

std::optional<HostMemInfo> ExternalObjectManager::removeMapping(uint32_t ctxId, uint64_t blobId) {
    auto key = std::make_pair(ctxId, blobId);
    std::lock_guard<std::mutex> lock(mMutex);
    auto found = mHostMemInfos.find(key);
    if (found != mHostMemInfos.end()) {
        std::optional<HostMemInfo> ret = found->second;
        mHostMemInfos.erase(found);
        return ret;
    }

    return std::nullopt;
}

void ExternalObjectManager::addBlobDescriptorInfo(uint32_t ctxId, uint64_t blobId,
                                                  BlobDescriptorValueType descriptor,
                                                  uint32_t streamHandleType, uint32_t caching,
                                                  std::optional<VulkanInfo> vulkanInfoOpt,
                                                  uint64_t size, uint64_t memoryId,
                                                  const ProcessResources* process) {
    struct BlobDescriptorInfo info = {
        .descriptorInfo =
            {
                .descriptor = std::move(descriptor),
                .streamHandleType = streamHandleType,
            },
        .caching = caching,
        .vulkanInfoOpt = vulkanInfoOpt,
        .size = size,
        .memoryId = memoryId,
    };

    auto key = std::make_pair(ctxId, blobId);
    decltype(mBlobDescriptorInfos)::node_type olderDescriptor;
    std::lock_guard<std::mutex> lock(mMutex);
    if (isDead(process)) {
        return;
    }
    olderDescriptor = extractOlder(mBlobDescriptorInfos, key, memoryId);
    extractOlder(mHostMemInfos, key, memoryId);
    // Leaves `info` as it is if there is a record of the same allocation.
    mBlobDescriptorInfos.try_emplace(key, std::move(info));
}

std::optional<BlobDescriptorInfo> ExternalObjectManager::removeBlobDescriptorInfo(uint32_t ctxId,
                                                                                  uint64_t blobId) {
    auto key = std::make_pair(ctxId, blobId);
    std::lock_guard<std::mutex> lock(mMutex);
    auto found = mBlobDescriptorInfos.find(key);
    if (found != mBlobDescriptorInfos.end()) {
        std::optional<BlobDescriptorInfo> ret = std::move(found->second);
        mBlobDescriptorInfos.erase(found);
        return ret;
    }

    return std::nullopt;
}

void ExternalObjectManager::addSyncDescriptorInfo(uint32_t ctxId, uint64_t syncId,
                                                  ManagedDescriptor descriptor,
                                                  uint32_t streamHandleType,
                                                  const ProcessResources* process) {
    SyncDescriptorInfo info = {
        .descriptor = std::move(descriptor),
        .streamHandleType = streamHandleType,
    };

    auto key = std::make_pair(ctxId, syncId);
    decltype(mSyncDescriptorInfos)::node_type older;
    std::lock_guard<std::mutex> lock(mMutex);
    if (isDead(process)) {
        return;
    }
    older = mSyncDescriptorInfos.extract(key);
    mSyncDescriptorInfos.try_emplace(key, std::move(info));
}

std::optional<SyncDescriptorInfo> ExternalObjectManager::removeSyncDescriptorInfo(uint32_t ctxId,
                                                                                  uint64_t syncId) {
    auto key = std::make_pair(ctxId, syncId);
    std::lock_guard<std::mutex> lock(mMutex);
    auto found = mSyncDescriptorInfos.find(key);
    if (found != mSyncDescriptorInfos.end()) {
        std::optional<SyncDescriptorInfo> ret = std::move(found->second);
        mSyncDescriptorInfos.erase(found);
        return ret;
    }

    return std::nullopt;
}

void ExternalObjectManager::removeMemoryRecords(uint64_t memoryId) {
    if (memoryId == 0) {
        return;
    }
    const auto madeFromMemory = [memoryId](const auto& entry) {
        return entry.second.memoryId == memoryId;
    };
    std::vector<decltype(mBlobDescriptorInfos)::node_type> descriptors;
    std::lock_guard<std::mutex> lock(mMutex);
    extractIf(mHostMemInfos, madeFromMemory);
    descriptors = extractIf(mBlobDescriptorInfos, madeFromMemory);
}

void ExternalObjectManager::removeContextRecords(uint32_t ctxId) {
    const auto inContext = [ctxId](const auto& entry) { return entry.first.first == ctxId; };
    std::vector<decltype(mBlobDescriptorInfos)::node_type> descriptors;
    std::vector<decltype(mSyncDescriptorInfos)::node_type> syncs;
    std::lock_guard<std::mutex> lock(mMutex);
    extractIf(mHostMemInfos, inContext);
    descriptors = extractIf(mBlobDescriptorInfos, inContext);
    syncs = extractIf(mSyncDescriptorInfos, inContext);
}

}  // namespace host
}  // namespace gfxstream
