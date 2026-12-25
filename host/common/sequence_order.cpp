// Copyright 2026 The Android Open Source Project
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

#include "gfxstream/host/sequence_order.h"

#include <algorithm>
#include <unordered_map>

namespace gfxstream {
namespace host {
namespace {

// The streams of each process. Its lock may be taken with a SequenceOrder's held, never the other
// way round.
struct StreamRegistry {
    std::mutex mutex;
    std::unordered_map<uint64_t, std::vector<SequenceStream*>> streams GUARDED_BY(mutex);
};

StreamRegistry& registry() {
    static StreamRegistry* const sRegistry = new StreamRegistry;
    return *sRegistry;
}

// How many commands have their turn before `number` when the counter is `count`. Commands that are
// still to come give less than kPassed, also around the wrap of the 32 bit numbers.
uint32_t before(uint32_t number, uint32_t count) { return number - count - 1; }
constexpr uint32_t kPassed = 1u << 31;

// Every range but the last ends at a number that some guest thread still holds back.
constexpr uint32_t kMaxSavedRanges = 1u << 16;

}  // namespace

SequenceStream::~SequenceStream() { leave(); }

void SequenceStream::join(uint64_t process) {
    leave();
    if (!process) return;
    StreamRegistry& all = registry();
    std::lock_guard<std::mutex> lock(all.mutex);
    all.streams[process].push_back(this);
    mProcess = process;
}

void SequenceStream::leave() {
    StreamRegistry& all = registry();
    std::lock_guard<std::mutex> lock(all.mutex);
    if (!mProcess) return;
    auto it = all.streams.find(mProcess);
    auto& streams = it->second;
    streams.erase(std::remove(streams.begin(), streams.end(), this), streams.end());
    if (streams.empty()) all.streams.erase(it);
    mProcess = 0;
}

bool SequenceStream::othersAreIdleOrWaiting() const {
    StreamRegistry& all = registry();
    std::lock_guard<std::mutex> lock(all.mutex);
    if (!mProcess) return false;
    for (const SequenceStream* stream : all.streams[mProcess]) {
        if (stream == this || stream->mState.load(std::memory_order_seq_cst) == State::kWaiting) {
            continue;
        }
        // In this order. If the reader takes the bytes in between, it says it is busy first.
        if (stream->hasUnread() ||
            stream->mState.load(std::memory_order_seq_cst) != State::kIdle) {
            return false;
        }
    }
    return true;
}

bool SequenceOrder::Wait::mayRunEarly(uint64_t nowUs, EarlyRun* run) {
    if (!mStream) return false;
    if (!mWaiting) mOrder.startWaiting(*this);

    const uint32_t count = mOrder.mCounter.load(std::memory_order_seq_cst);
    if (!mPolled || count != mSeenCount) {
        mPolled = true;
        mSeenCount = count;
        mStalledSinceUs = nowUs;
        return false;
    }
    const bool isNext = mOrder.mLastEarlyAt.load(std::memory_order_relaxed) == count;
    if (nowUs - mStalledSinceUs < (isNext ? kNextStallUs : kFirstStallUs) || nowUs < mNextCheckUs) {
        return false;
    }
    mNextCheckUs = nowUs + kNextStallUs;
    return mOrder.tryRunEarly(*this, count, run);
}

void SequenceOrder::startWaiting(Wait& wait) {
    std::lock_guard<std::mutex> lock(mMutex);
    mWaiting.push_back(wait.mNumber);
    wait.mStream->mState.store(SequenceStream::State::kWaiting, std::memory_order_seq_cst);
    wait.mWaiting = true;
}

void SequenceOrder::stopWaiting(Wait& wait) {
    std::lock_guard<std::mutex> lock(mMutex);
    removeWaitingLocked(wait);
}

void SequenceOrder::removeWaitingLocked(Wait& wait) {
    mWaiting.erase(std::find(mWaiting.begin(), mWaiting.end(), wait.mNumber));
    wait.mStream->mState.store(SequenceStream::State::kBusy, std::memory_order_seq_cst);
    wait.mWaiting = false;
}

bool SequenceOrder::tryRunEarly(Wait& wait, uint32_t count, EarlyRun* run) {
    std::lock_guard<std::mutex> lock(mMutex);
    const uint32_t mine = before(wait.mNumber, count);
    if (mine == 0 || mine >= kPassed) return false;
    // Only the lowest: a lower one that waits here was sent.
    for (const uint32_t number : mWaiting) {
        if (before(number, count) < mine) return false;
    }
    if (!wait.mStream->othersAreIdleOrWaiting()) return false;
    // If a lower number came and ran since `count` was read, it may be this command's turn.
    if (mCounter.load(std::memory_order_seq_cst) != count) return false;

    removeWaitingLocked(wait);
    run->mOrder = this;
    run->mEarly = &mRunning.emplace_back(wait.mNumber);
    run->mIsFirst = !mAnyRanEarly;
    mAnyRanEarly = true;
    mLastEarlyAt.store(count, std::memory_order_relaxed);
    updateEarlyCountLocked();
    return true;
}

void SequenceOrder::finish(Early* early) {
    std::lock_guard<std::mutex> lock(mMutex);
    if (!early->passed && early->turns.load(std::memory_order_seq_cst) != 0) {
        addDoneLocked(early->number);
    }
    mRunning.remove_if([early](const Early& e) { return &e == early; });
    updateEarlyCountLocked();
}

void SequenceOrder::addDoneLocked(uint32_t number) {
    // The counter can't pass `number` while we hold the lock, and so not what is in mDone either.
    const uint32_t count = mCounter.load(std::memory_order_seq_cst);
    auto next = std::find_if(mDone.begin(), mDone.end(), [&](const Range& range) {
        return before(range.first, count) > before(number, count);
    });
    const bool joinsNext = next != mDone.end() && next->first == number + 1;
    const bool joinsPrevious = next != mDone.begin() && std::prev(next)->last + 1 == number;
    if (joinsPrevious && joinsNext) {
        std::prev(next)->last = next->last;
        mDone.erase(next);
    } else if (joinsPrevious) {
        std::prev(next)->last = number;
    } else if (joinsNext) {
        next->first = number;
    } else {
        mDone.insert(next, Range{number, number});
    }
}

bool SequenceOrder::skipEarlySlow() {
    std::lock_guard<std::mutex> lock(mMutex);
    bool moved = false;
    while (true) {
        uint32_t count = mCounter.load(std::memory_order_seq_cst);
        const uint32_t next = count + 1;
        if (!mDone.empty() && mDone.front().first == next) {
            // Nothing else moves the counter now: command `next` had its turn.
            if (!mCounter.compare_exchange_strong(count, mDone.front().last)) continue;
            mDone.erase(mDone.begin());
            moved = true;
            continue;
        }
        const auto early = std::find_if(mRunning.begin(), mRunning.end(), [next](const Early& e) {
            return e.number == next && !e.passed && e.turns.load(std::memory_order_seq_cst) != 0;
        });
        if (early == mRunning.end()) break;
        if (!mCounter.compare_exchange_strong(count, next)) continue;
        early->passed = true;
        moved = true;
    }
    updateEarlyCountLocked();
    return moved;
}

void SequenceOrder::updateEarlyCountLocked() {
    mEarlyCount.store(static_cast<uint32_t>(mRunning.size() + mDone.size()),
                      std::memory_order_seq_cst);
}

bool SequenceOrder::hasEarly() const {
    std::lock_guard<std::mutex> lock(mMutex);
    return !mDone.empty();
}

void SequenceOrder::saveEarly(gfxstream::Stream* stream) const {
    std::lock_guard<std::mutex> lock(mMutex);
    stream->putBe32(static_cast<uint32_t>(mDone.size()));
    for (const Range& range : mDone) {
        stream->putBe32(range.first);
        stream->putBe32(range.last);
    }
}

bool SequenceOrder::loadEarly(gfxstream::Stream* stream) {
    std::lock_guard<std::mutex> lock(mMutex);
    const uint32_t count = stream->getBe32();
    if (count > kMaxSavedRanges) return false;
    mDone.clear();
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t first = stream->getBe32();
        const uint32_t last = stream->getBe32();
        mDone.push_back(Range{first, last});
    }
    updateEarlyCountLocked();
    return true;
}

}  // namespace host
}  // namespace gfxstream
