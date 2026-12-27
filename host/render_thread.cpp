/*
* Copyright (C) 2011 The Android Open Source Project
*
* Licensed under the Apache License, Version 2.0 (the "License");
* you may not use this file except in compliance with the License.
* You may obtain a copy of the License at
*
* http://www.apache.org/licenses/LICENSE-2.0
*
* Unless required by applicable law or agreed to in writing, software
* distributed under the License is distributed on an "AS IS" BASIS,
* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
* See the License for the specific language governing permissions and
* limitations under the License.
*/
#include "render_thread.h"

#include <algorithm>
#include <assert.h>
#include <chrono>
#include <cstring>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <unordered_map>
#include <utility>

#include "channel_stream.h"
#include "frame_buffer.h"
#include "read_buffer.h"
#include "render_channel_impl.h"
#if GFXSTREAM_ENABLE_HOST_GLES
#include "render_control.h"
#endif
#include "gfxstream/common/logging.h"
#include "gfxstream/host/ChecksumCalculatorThreadInfo.h"
#include "gfxstream/host/stream_utils.h"
#include "gfxstream/synchronization/Lock.h"
#include "gfxstream/synchronization/MessageChannel.h"
#include "gfxstream/system/System.h"
#include "goldfish_vk_marshaling.h"
#include "render_thread_info.h"
#include "vulkan/vk_common_operations.h"
#include "vulkan/vk_decoder_context.h"

namespace gfxstream {
namespace host {

using gfxstream::base::AutoLock;
using gfxstream::host::GfxApiLogger;
using vk::VkDecoderContext;

struct RenderThread::SnapshotObjects {
    RenderThreadInfo* threadInfo;
    ChecksumCalculator* checksumCalc;
    ChannelStream* channelStream;
    RingStream* ringStream;
    ReadBuffer* readBuffer;
    std::shared_ptr<const ProcessResources>* processResources;
};

static bool getBenchmarkEnabledFromEnv() {
    auto threadEnabled = gfxstream::base::getEnvironmentVariable("ANDROID_EMUGL_RENDERTHREAD_STATS");
    if (threadEnabled == "1") return true;
    return false;
}

// Start with a smaller buffer to not waste memory on a low-used render threads.
static constexpr int kStreamBufferSize = 128 * 1024;

// Requires this many threads on the system available to run unlimited.
static constexpr int kMinThreadsToRunUnlimited = 5;

// A thread run limiter that limits render threads to run one slice at a time.
static gfxstream::base::Lock sThreadRunLimiter;

static std::atomic<uint32_t> sActiveRenderThreads{0};
static const uint32_t kWarnMaxRenderThreads = 1000;

static void incrementAndCheckRenderThreadCount() {
    uint32_t count = ++sActiveRenderThreads;
    GFXSTREAM_VERBOSE("Created RenderThread. Active RenderThreads: %u", count);
    if (count > kWarnMaxRenderThreads) {
        GFXSTREAM_WARNING("High number of active render threads detected: %u", count);
    }
}

static void decrementRenderThreadCount() {
    uint32_t count = --sActiveRenderThreads;
    GFXSTREAM_VERBOSE("Destroyed RenderThread. Active RenderThreads: %u", count);
}

uint32_t RenderThread::getActiveRenderThreadsCount() {
    return sActiveRenderThreads.load();
}

RenderThread::RenderThread(RenderChannelImpl* channel, gfxstream::Stream* load,
                           uint32_t virtioGpuContextId)
    : gfxstream::base::Thread(gfxstream::base::ThreadFlags::MaskSignals, 2 * 1024 * 1024,
                              virtioGpuContextId == INVALID_CONTEXT_ID
                                  ? "RenderThread"
                                  : "RenderThread-" + std::to_string(virtioGpuContextId)),
      mChannel(channel),
      mRunInLimitedMode(gfxstream::base::getCpuCoreCount() < kMinThreadsToRunUnlimited),
      mContextId(virtioGpuContextId) {
    incrementAndCheckRenderThreadCount();
    joinProcess();
    initFromLoadStream(load);
}

RenderThread::RenderThread(const AsgConsumerCreateInfo& info, Stream* load)
    : gfxstream::base::Thread(
          gfxstream::base::ThreadFlags::MaskSignals, 2 * 1024 * 1024,
          (info.virtioGpuContextId && *info.virtioGpuContextId != INVALID_CONTEXT_ID)
              ? "RenderThread-" + std::to_string(*info.virtioGpuContextId)
              : "RenderThread"),
      mRingStream(new RingStream(info, kStreamBufferSize)),
      mContextId(info.virtioGpuContextId ? *info.virtioGpuContextId : 0),
      mCapsetId(info.virtioGpuCapsetId ? *info.virtioGpuCapsetId : 0),
      mContextName(info.virtioGpuContextName) {
    incrementAndCheckRenderThreadCount();
    joinProcess();
    initFromLoadStream(load);
}

void RenderThread::initFromLoadStream(gfxstream::Stream* load) {
    if (!load) {
        return;
    }
    const uint8_t success = load->getByte();
    if (!success || load->hasErrors()) {
        setFinished();
        return;
    }
    mStream.emplace(0);
    loadStream(load, &*mStream);
    if (load->hasErrors()) {
        mStream.reset();
        setFinished();
        return;
    }
    mState = SnapshotState::StartLoading;
}

// Note: the RenderThread destructor might be called from a different thread
// than from RenderThread::main() so thread specific cleanup likely belongs at
// the end of RenderThread::main().
RenderThread::~RenderThread() {
    sequenceStream().leave();
    decrementRenderThreadCount();
}

SequenceStream& RenderThread::sequenceStream() {
    return mRingStream ? static_cast<SequenceStream&>(*mRingStream) : mChannelSequenceStream;
}

void RenderThread::joinProcess() {
    // As in attachToProcess(). A thread that has no context id yet can't tell its process
    // from here on, so its commands never run early.
    if ((mChannel || mRingStream) && mContextId && mContextId != INVALID_CONTEXT_ID) {
        // A guest whose contexts have no type may yet say that this one is of another's process. A
        // render channel can't tell what it holds, so it isn't one of all processes until then: it
        // would hold back the commands of every process.
        const bool mayMove = mRingStream && mCapsetId == 0;
        sequenceStream().join(mContextId, mayMove);
    }
}

void RenderThread::pausePreSnapshot() {
    AutoLock lock(mLock);
    waitUntilOutOfSnapshotWaitLocked(&lock);
    assert(mState == SnapshotState::Empty);
    ++mSnapshotGeneration;
    mStream.emplace();
    mState = SnapshotState::StartSaving;
    mDecodersShouldStop.store(true, std::memory_order_relaxed);
    if (mRingStream) {
        mRingStream->pausePreSnapshot();
        // mSnapshotSignal.broadcastAndUnlock(&lock);
    }
    if (mChannel) {
        mChannel->pausePreSnapshot();
        mSnapshotSignal.broadcastAndUnlock(&lock);
    }
}

void RenderThread::resume() {
    AutoLock lock(mLock);
    // This function can be called for a thread from pre-snapshot loading
    // state; it doesn't need to do anything.
    if (mState == SnapshotState::Empty) {
        waitUntilOutOfSnapshotWaitLocked(&lock);
        return;
    }
    waitForSnapshotCompletion(&lock);

    mNeedReloadProcessResources.store(true, std::memory_order_release);
    mStream.reset();
    mState = SnapshotState::Empty;
    ++mSnapshotGeneration;
    mDecodersShouldStop.store(false, std::memory_order_relaxed);
    if (mChannel) mChannel->resume();
    if (mRingStream) mRingStream->resume();
    mSnapshotSignal.broadcast();
    waitUntilOutOfSnapshotWaitLocked(&lock);
}

void RenderThread::save(gfxstream::Stream* stream) {
    bool success;
    {
        AutoLock lock(mLock);
        assert(mState == SnapshotState::StartSaving ||
               mState == SnapshotState::InProgress ||
               mState == SnapshotState::Finished);
        waitForSnapshotCompletion(&lock);
        success = mState == SnapshotState::Finished;
    }

    if (success) {
        assert(mStream);
        stream->putByte(1);
        saveStream(stream, *mStream);
    } else {
        stream->putByte(0);
    }
}

void RenderThread::waitForPausePreSnapshot() {
    AutoLock lock(mLock);
    if (mState != SnapshotState::StartSaving &&
        mState != SnapshotState::InProgress) {
        return;
    }
    waitForSnapshotCompletion(&lock);
}

void RenderThread::cancelPausePreSnapshot() {
    AutoLock lock(mLock);
    if (mState == SnapshotState::Empty) {
        waitUntilOutOfSnapshotWaitLocked(&lock);
        return;
    }
    while (mState == SnapshotState::InProgress &&
           !mFinished.load(std::memory_order_relaxed)) {
        mSnapshotSignal.wait(&lock);
    }

    if (mState == SnapshotState::Finished) {
        mNeedReloadProcessResources.store(true, std::memory_order_release);
    }
    mStream.reset();
    mState = SnapshotState::Empty;
    ++mSnapshotGeneration;
    mDecodersShouldStop.store(false, std::memory_order_relaxed);
    if (mChannel) mChannel->resume();
    if (mRingStream) mRingStream->resume();
    mSnapshotSignal.broadcast();
    waitUntilOutOfSnapshotWaitLocked(&lock);
}

void RenderThread::waitForSnapshotCompletion(AutoLock* lock) {
    while (mState != SnapshotState::Finished &&
           !mFinished.load(std::memory_order_relaxed)) {
        mSnapshotSignal.wait(lock);
    }
}

void RenderThread::waitUntilOutOfSnapshotWaitLocked(AutoLock* lock) {
    while (mInSnapshotWait && !mFinished.load(std::memory_order_relaxed)) {
        mSnapshotSignal.wait(lock);
    }
}

bool RenderThread::isPausedForSnapshotLocked() const { return mState != SnapshotState::Empty; }

bool RenderThread::doSnapshotOp(const SnapshotObjects& objects, SnapshotState expectedState,
                                std::function<void()> op, std::function<void()> postResume) {
    AutoLock lock(mLock);

    if (mState != expectedState) {
        return false;
    }
    const uint64_t opGeneration = mSnapshotGeneration;
    mState = SnapshotState::InProgress;
    mSnapshotSignal.broadcastAndUnlock(&lock);

    op();

    lock.lock();

    mState = SnapshotState::Finished;
    mInSnapshotWait = true;
    mSnapshotSignal.broadcast();

    // Only return after we're allowed to proceed.
    while (mSnapshotGeneration == opGeneration && isPausedForSnapshotLocked() &&
           !mFinished.load(std::memory_order_relaxed)) {
        mSnapshotSignal.wait(&lock);
    }
    if (postResume && !mFinished.load(std::memory_order_relaxed)) {
        // Run before clearing mInSnapshotWait so resume() / cancelPausePreSnapshot()
        // synchronously observe the refreshed state on the owning thread.
        lock.unlock();
        postResume();
        lock.lock();
    }
    mInSnapshotWait = false;
    mSnapshotSignal.broadcast();

    return true;
}

// The puid is the guest's word, as it already is for whose GL objects a thread makes. What is
// checked:
// - Both contexts have no type. A guest that gives its contexts a type has one for each process
//   and is as it was.
// - The other context is live. A dead process or a number that is no context, such as one that a
//   host's own GLProcessPipe made up, is never joined.
// - Nothing had its turn in the thread's own order.
//
// The end of a thread's own context never marks the shared resources dead or frees what they hold.
//
// The thread keeps its own context's resources if commands had their turn in that order. This can
// be in a snapshot from before contexts shared an order. Otherwise their count is 0, also after a
// snapshot, and so the same process is found again then.
bool RenderThread::attachToProcess(RenderThreadInfo& threadInfo,
                                   std::shared_ptr<const ProcessResources>* processResources) {
    FrameBuffer* fb = FrameBuffer::getFB();
    const uint64_t puid = threadInfo.getPuid();
    const bool hasPuid = puid && puid != INVALID_CONTEXT_ID;
    if (!mContextId || mContextId == INVALID_CONTEXT_ID) {
        *processResources = fb && hasPuid ? fb->getProcessResources(puid) : nullptr;
        threadInfo.setProcessResources(*processResources);
        return *processResources != nullptr;
    }

    // With virtio-gpu, process resources are keyed by the context id. m_puid may
    // have been overwritten by rcSetPuid() with an unrelated GLProcessPipe id.
    std::shared_ptr<const ProcessResources> own =
        fb ? fb->getProcessResources(mContextId) : nullptr;
    if (own && own->isShareable() && hasPuid && puid != mContextId &&
        own->getSequenceNumberPtr()->load(std::memory_order_seq_cst) == 0 &&
        !own->getSequenceOrder()->hasEarly()) {
        auto shared = fb->getProcessResources(puid);
        if (shared && shared->isShareable() && !shared->isGuestProcessDead()) {
            // The stream first: from here on no command of the process runs early while this
            // thread holds one.
            sequenceStream().moveTo(puid);
            *processResources = shared;
            threadInfo.setProcessResources(std::move(shared), std::move(own));
            return true;
        }
    }
    sequenceStream().moveTo(mContextId);
    *processResources = own;
    threadInfo.setProcessResources(std::move(own));
    return *processResources != nullptr;
}

void RenderThread::giveUpCommands(ReadBuffer& readBuffer,
                                  const ProcessResources* processResources) {
    if (!processResources || processResources->isGuestProcessDead() ||
        !FrameBuffer::getFB()->getFeatures().VulkanQueueSubmitWithCommands.enabled()) {
        return;
    }
    // A packet starts with its opcode and its length, and that of a Vulkan command goes on with the
    // command's number. The last packet may be a part of one: the rest won't come.
    struct {
        uint32_t opcode;
        uint32_t length;
    } header;
    uint32_t number;
    const unsigned char* at = readBuffer.buf();
    size_t left = readBuffer.validData();
    uint32_t count = 0;
    while (left >= sizeof(header)) {
        std::memcpy(&header, at, sizeof(header));
        const bool isVulkan = (header.opcode >= OP_vkFirst && header.opcode < OP_vkLast) ||
                              (header.opcode >= OP_vkFirst_old && header.opcode < OP_vkLast_old);
        if (header.length < sizeof(header)) break;
        if (isVulkan && std::min<size_t>(header.length, left) >= sizeof(header) + sizeof(number)) {
            std::memcpy(&number, at + sizeof(header), sizeof(number));
            processResources->getSequenceOrder()->giveUp(number);
            ++count;
        }
        if (header.length >= left) break;
        at += header.length;
        left -= header.length;
    }
    if (count) {
        GFXSTREAM_WARNING("RenderThread @%p ended before it ran %u Vulkan commands.", this, count);
    }
}

// Every RenderThread that survives a snapshot load passes through doSnapshotOp():
// pre-load channels and ASG consumers are destroyed during preLoad/clear while vCPUs
// are stopped, and surviving threads are either restored from a loadStream (StartLoading)
// or paused in saveSnapshot() (StartSaving) in snapshot-harness tests.
void RenderThread::refreshProcessResourcesOnOwnThread(const SnapshotObjects& objects) {
    if (!mNeedReloadProcessResources.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    attachToProcess(*objects.threadInfo, objects.processResources);
}

bool RenderThread::loadSnapshot(const SnapshotObjects& objects) {
    bool loadOk = false;
    const bool ran = doSnapshotOp(
        objects, SnapshotState::StartLoading,
        [this, &objects, &loadOk] {
            objects.readBuffer->onLoad(&*mStream);
            if (!mStream->hasErrors() && objects.channelStream) {
                objects.channelStream->load(&*mStream);
            }
            if (!mStream->hasErrors() && objects.ringStream) {
                objects.ringStream->load(&*mStream);
            }
            if (!mStream->hasErrors()) {
                objects.checksumCalc->load(&*mStream);
            }
            if (!mStream->hasErrors()) {
                objects.threadInfo->onLoad(&*mStream);
            }
            loadOk = !mStream->hasErrors();
        },
        [this, &objects, &loadOk] {
            if (loadOk) {
                refreshProcessResourcesOnOwnThread(objects);
            } else {
                // Drop any pre-load ProcessResources attached before loadSnapshot()
                // synchronously before resume() / cancelPausePreSnapshot() returns.
                mNeedReloadProcessResources.store(false, std::memory_order_release);
                *objects.processResources = nullptr;
                objects.threadInfo->setProcessResources(nullptr);
            }
        });
    if (ran && !loadOk) {
        GFXSTREAM_ERROR("Failed to load snapshot stream for RenderThread @%p", this);
        setFinished();
    }
    return ran && loadOk;
}

bool RenderThread::saveSnapshot(const SnapshotObjects& objects) {
    return doSnapshotOp(
        objects, SnapshotState::StartSaving,
        [this, &objects] {
#if GFXSTREAM_ENABLE_HOST_GLES
            // Make sure everything this thread submitted to the GPU has landed
            // before FrameBuffer::onSave reads textures back from its own
            // context; see RenderThreadInfoGl::finishBeforeSnapshot().
            if (objects.threadInfo->m_glInfo) {
                objects.threadInfo->m_glInfo->finishBeforeSnapshot();
            }
#endif
            objects.readBuffer->onSave(&*mStream);
            if (objects.channelStream) objects.channelStream->save(&*mStream);
            if (objects.ringStream) objects.ringStream->save(&*mStream);
            objects.checksumCalc->save(&*mStream);
            objects.threadInfo->onSave(&*mStream);
        },
        [this, &objects] { refreshProcessResourcesOnOwnThread(objects); });
}

bool RenderThread::shouldRetryHeldPacket(const SnapshotObjects& objects) {
    if (saveSnapshot(objects)) return true;
    AutoLock lock(mLock);
    return std::exchange(mRetriedGeneration, mSnapshotGeneration) != mSnapshotGeneration;
}

void RenderThread::waitForFinished() {
    mDecodersShouldStop.store(true, std::memory_order_relaxed);
    if (mRingStream) {
        mRingStream->setGuestGone();
    }
    AutoLock lock(mLock);
    while (!mFinished.load(std::memory_order_relaxed)) {
        mFinishedSignal.wait(&lock);
    }
}

bool RenderThread::waitForFinishedGracefully(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    AutoLock lock(mLock);
    while (!mFinished.load(std::memory_order_acquire)) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return false;
        }
        const auto remainingUs =
            std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
        // Bound each timedWait slice so a wall-clock jump cannot stall the wait,
        // and keep the slice >= 1 ms so Windows millisecond rounding does not spin.
        const uint64_t waitSliceUs = static_cast<uint64_t>(
            std::min<int64_t>(std::max<int64_t>(remainingUs, 1000), 100000));
        mFinishedSignal.timedWait(&mLock, gfxstream::base::getUnixTimeUs() + waitSliceUs);
    }
    return true;
}

void RenderThread::sendExitSignal() {
    AutoLock lock(mLock);
    if (!mFinished.load(std::memory_order_relaxed)) {
        GFXSTREAM_FATAL("RenderThread exit signal sent before finished");
    }
    mDecodersShouldStop.store(true, std::memory_order_relaxed);
    mCanExit.store(true, std::memory_order_relaxed);
    mExitSignal.broadcastAndUnlock(&lock);
}

void RenderThread::addressSpaceGraphicsReloadRingConfig() {
    if (mRingStream) {
        mRingStream->reloadRingConfig();
    }
}

void RenderThread::setFinished() {
    // Nobody reads the stream any more. The object may live on for as long as its context does, and
    // meanwhile a new process can get the old one's number.
    sequenceStream().leave();
    // Make sure it never happens that we wait forever for the thread to
    // save to snapshot while it was not even going to.
    {
        AutoLock lock(mLock);
        mFinished.store(true, std::memory_order_release);
        if (mState != SnapshotState::Empty || mInSnapshotWait) {
            mSnapshotSignal.broadcastAndUnlock(&lock);
        }
    }
    {
        AutoLock lock(mLock);
        mFinishedSignal.broadcastAndUnlock(&lock);
    }
}

void RenderThread::waitForExitSignal() {
    AutoLock lock(mLock);
    GFXSTREAM_DEBUG("Waiting for exit signal RenderThread @%p", this);
    while (!mCanExit.load(std::memory_order_relaxed)) {
        mExitSignal.wait(&lock);
    }
}

intptr_t RenderThread::main() {
    if (mFinished.load(std::memory_order_relaxed)) {
        GFXSTREAM_ERROR("Error: fail loading a RenderThread @%p", this);
        return 0;
    }

    std::unique_ptr<RenderThreadInfo> tInfo = std::make_unique<RenderThreadInfo>();
    ChecksumCalculator& checksumCalc = ChecksumCalculatorThreadInfo::get();
    bool needRestoreFromSnapshot = false;

    if (!FrameBuffer::getFB()) {
        GFXSTREAM_ERROR("Invalid framebuffer for RenderThread @%p", this);
        setFinished();
        return 0;
    }

    //
    // initialize decoders
#if GFXSTREAM_ENABLE_HOST_GLES
    if (FrameBuffer::getFB()->hasEmulationGl()) {
        tInfo->initGl(FrameBuffer::getFB()->getEmulationGl());
    }

    initRenderControlContext(&(tInfo->m_rcDec));
#endif

    if (!mChannel && !mRingStream) {
        GFXSTREAM_DEBUG("Exited a loader RenderThread @%p", this);
        setFinished();
        return 0;
    }

    ChannelStream stream(mChannel, RenderChannel::Buffer::kSmallSize);
    IOStream* ioStream =
        mChannel ? (IOStream*)&stream : (IOStream*)mRingStream.get();

    ReadBuffer readBuf(kStreamBufferSize);
    if (mRingStream) {
        readBuf.setNeededFreeTailSize(0);
    }

    std::shared_ptr<const ProcessResources> processResources;
    const SnapshotObjects snapshotObjects = {
        tInfo.get(), &checksumCalc, &stream, mRingStream.get(), &readBuf, &processResources,
    };
    // The stream outlives this function and `processResources` doesn't, so forget it on every exit.
    struct GuestProcessScope {
        RingStream* stream;
        ~GuestProcessScope() {
            if (stream) stream->setGuestProcess(nullptr);
        }
    } guestProcessScope{mRingStream.get()};
    if (mRingStream) {
        mRingStream->setGuestProcess(&processResources, &tInfo->m_contextResources);
    }

    // Framebuffer initialization is asynchronous, so we need to make sure
    // it's completely initialized before running any GL commands.
    if (!FrameBuffer::waitUntilInitialized() || !FrameBuffer::getFB()) {
        GFXSTREAM_ERROR("RenderThread: FrameBuffer failed to initialize; exiting.");
        setFinished();
        tInfo.reset();
        waitForExitSignal();
        return 0;
    }

    if (FrameBuffer::getFB()->hasEmulationVk()) {
        tInfo->m_vkInfo.emplace();
    }

    if (mContextId && mContextId != INVALID_CONTEXT_ID) {
        tInfo->setPuid(mContextId);
        processResources = FrameBuffer::getFB()->getProcessResources(mContextId);
        tInfo->setProcessResources(processResources);
    }

    // This is the only place where we try loading from snapshot.
    // But the context bind / restoration will be delayed after receiving
    // the first GL command.
    if (loadSnapshot(snapshotObjects)) {
        GFXSTREAM_DEBUG("Loaded RenderThread @%p from snapshot", this);
        needRestoreFromSnapshot = true;
    } else if (isFinished()) {
        tInfo.reset();
        waitForExitSignal();
        return 0;
    } else {
        // Not loading from a snapshot: continue regular startup, read
        // the |flags|.
        uint32_t flags = 0;
        sequenceStream().setReaderEmpty();
        while (ioStream->read(&flags, sizeof(flags)) != sizeof(flags)) {
            // Stream read may fail because of a pending or canceled snapshot.
            const bool abortedForSnapshot =
                mRingStream && mRingStream->consumeAbortedReadForSnapshot();
            if (!saveSnapshot(snapshotObjects) && !abortedForSnapshot) {
                setFinished();
                tInfo.reset();
                waitForExitSignal();
                GFXSTREAM_DEBUG("Exited a RenderThread @%p early", this);
                return 0;
            }
        }

        // |flags| used to mean something, now they're not used.
        (void)flags;
    }

    int stats_totalBytes = 0;
    uint64_t stats_progressTimeUs = 0;
    auto stats_t0 = gfxstream::base::getHighResTimeUs() / 1000;
    bool benchmarkEnabled = getBenchmarkEnabledFromEnv();

    GfxApiLogger gfxLogger;

    // What the buffer holds is tried again after a snapshot, before more is read. A Vulkan command
    // that waits for its turn stops waiting when the thread is paused, and the guest may send
    // nothing more until it has the reply.
    bool tryHeldPacket = needRestoreFromSnapshot;
    bool anyProgress = false;
    while (true) {
        // Let's make sure we read enough data for at least some processing.
        uint32_t packetSize;
        if (readBuf.validData() >= 8) {
            // We know that packet size is the second uint32_t from the start.
            std::memcpy(&packetSize, readBuf.buf() + 4, sizeof(uint32_t));
            if (!packetSize) {
                // Emulator will get live-stuck here if packet size is read to be zero;
                // crash right away so we can see these events.
                // emugl::emugl_crash_reporter(
                //     "Guest should never send a size-0 GL packet\n");
            }
        } else {
            // Read enough data to at least be able to get the packet size next
            // time.
            packetSize = 8;
        }
        if (!anyProgress && !std::exchange(tryHeldPacket, false)) {
            // If we didn't make any progress last time, then make sure we read at least one
            // extra byte.
            packetSize = std::max(packetSize, static_cast<uint32_t>(readBuf.validData() + 1));
        }
        int stat = 0;
        if (packetSize > readBuf.validData()) {
            if (readBuf.validData() == 0) sequenceStream().setReaderEmpty();
            stat = readBuf.getData(ioStream, packetSize);
            const bool abortedForSnapshot =
                mRingStream && mRingStream->consumeAbortedReadForSnapshot();
            if (stat <= 0) {
                if (saveSnapshot(snapshotObjects) || abortedForSnapshot) {
                    tryHeldPacket = true;
                    continue;
                } else {
                    break;
                }
            }
            if (abortedForSnapshot &&
                (saveSnapshot(snapshotObjects) || readBuf.validData() < packetSize)) {
                tryHeldPacket = true;
                continue;
            }
        }
        if (needRestoreFromSnapshot) {
            // If we're using RingStream that might load before FrameBuffer
            // restores the contexts from the handles, so check again here.

            tInfo->postLoadRefreshCurrentContextSurfacePtrs();
            needRestoreFromSnapshot = false;
        }
        if (mNeedReloadProcessResources.exchange(false, std::memory_order_acq_rel)) {
            processResources = nullptr;
            tInfo->setProcessResources(nullptr);
        }

        //
        // log received bandwidth statistics
        //
        if (benchmarkEnabled) {
            stats_totalBytes += readBuf.validData();
            auto dt = gfxstream::base::getHighResTimeUs() / 1000 - stats_t0;
            if (dt > 1000) {
                float dts = (float)dt / 1000.0f;
                GFXSTREAM_INFO("Used Bandwidth %5.3f MB/s, time in progress %f ms total %f ms\n",
                               ((float)stats_totalBytes / dts) / (1024.0f * 1024.0f),
                               stats_progressTimeUs / 1000.0f, (float)dt);
                stats_t0 = gfxstream::base::getHighResTimeUs() / 1000;
                stats_progressTimeUs = 0;
                stats_totalBytes = 0;
            }
        }

        bool progress = false;
        anyProgress = false;
        do {
            anyProgress |= progress;

            const char* contextName = nullptr;
            if (mContextName) {
                contextName = mContextName->c_str();
            }

            if (!tInfo->m_puid && mContextId && mContextId != INVALID_CONTEXT_ID) {
                tInfo->setPuid(mContextId);
            }

            if (!processResources) {
                attachToProcess(*tInfo, &processResources);
            }

            progress = false;
            size_t last = 0;

            //
            // try to process some of the command buffer using the
            // Vulkan decoder
            //
            // Note: It's risky to limit Vulkan decoding to one thread,
            // so we do it outside the limiter
            if (tInfo->m_vkInfo) {
                VkDecoderContext context = {
                    .processName = contextName,
                    .gfxApiLogger = &gfxLogger,
                    .shouldExit = &mDecodersShouldStop,
                    .sequenceStream = &sequenceStream(),
                };
                last = tInfo->m_vkInfo->m_vkDec.decode(readBuf.buf(), readBuf.validData(), ioStream,
                                                      processResources.get(), context);
                if (last > 0) {
                    if (!processResources) {
                        GFXSTREAM_ERROR(
                            "Processed some Vulkan packets without process resources created. "
                            "That's problematic.");
                    }
                    readBuf.consume(last);
                    progress = true;
                    sequenceStream().settle();
                }
            }

            std::optional<gfxstream::base::AutoLock> limitedModeLock;
            if (mRunInLimitedMode) {
                limitedModeLock.emplace(sThreadRunLimiter);
            }

            // try to process some of the command buffer using the GLESv1
            // decoder
            //
            // DRIVER WORKAROUND:
            // On Linux with NVIDIA GPU's at least, we need to avoid performing
            // GLES ops while someone else holds the FrameBuffer write lock.
            //
            // To be more specific, on Linux with NVIDIA Quadro K2200 v361.xx,
            // we get a segfault in the NVIDIA driver when glTexSubImage2D
            // is called at the same time as glXMake(Context)Current.
            //
            // To fix, this driver workaround avoids calling
            // any sort of GLES call when we are creating/destroying EGL
            // contexts.
            {
                FrameBuffer::getFB()->lockContextStructureRead();
            }

#if GFXSTREAM_ENABLE_HOST_GLES
            if (tInfo->m_glInfo) {
                {
                    last = tInfo->m_glInfo->m_glDec.decode(
                            readBuf.buf(), readBuf.validData(), ioStream, &checksumCalc);
                    if (last > 0) {
                        progress = true;
                        readBuf.consume(last);
                        sequenceStream().settle();
                    }
                }

                //
                // try to process some of the command buffer using the GLESv2
                // decoder
                //
                {
                    last = tInfo->m_glInfo->m_gl2Dec.decode(readBuf.buf(), readBuf.validData(),
                                                           ioStream, &checksumCalc);

                    if (last > 0) {
                        progress = true;
                        readBuf.consume(last);
                        sequenceStream().settle();
                    }
                }
            }
#endif

            FrameBuffer::getFB()->unlockContextStructureRead();
            //
            // try to process some of the command buffer using the
            // renderControl decoder
            //
#if GFXSTREAM_ENABLE_HOST_GLES
            {
                last = tInfo->m_rcDec.decode(readBuf.buf(), readBuf.validData(),
                                            ioStream, &checksumCalc);
                if (last > 0) {
                    readBuf.consume(last);
                    progress = true;
                }
                // Before the next command, which may be a Vulkan one that has a number already.
                if (std::exchange(tInfo->m_puidReceived, false)) {
                    attachToProcess(*tInfo, &processResources);
                    sequenceStream().settle();
                }
            }
#endif
        } while (progress);

        if (processResources && processResources->isGuestProcessDead()) {
            break;
        }
        // Only for a whole packet. For a part of one the thread has to read on in any case.
        // packetSize doesn't say it: it is 8 when the length wasn't known before the read.
        uint32_t heldSize = 0;
        if (readBuf.validData() >= 8) {
            std::memcpy(&heldSize, readBuf.buf() + 4, sizeof(uint32_t));
        }
        if (!anyProgress && heldSize != 0 && heldSize <= readBuf.validData()) {
            tryHeldPacket = shouldRetryHeldPacket(snapshotObjects);
        }
    }

#if GFXSTREAM_ENABLE_HOST_GLES
    if (tInfo->m_glInfo) {
        FrameBuffer::getFB()->drainGlRenderThreadResources();
    }
#endif

    giveUpCommands(readBuf, processResources.get());
    setFinished();
    // Since we now control when the thread exits, we must make sure the RenderThreadInfo is
    // destroyed after the RenderThread is finished, as the RenderThreadInfo cleanup thread is
    // waiting on the object to be destroyed.
    tInfo.reset();
    waitForExitSignal();

    GFXSTREAM_DEBUG("Exited a RenderThread @%p", this);
    return 0;
}

}  // namespace host
}  // namespace gfxstream
