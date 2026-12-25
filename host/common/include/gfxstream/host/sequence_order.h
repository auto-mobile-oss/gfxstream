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

#pragma once

#include <atomic>
#include <cstdint>
#include <list>
#include <mutex>
#include <vector>

#include "gfxstream/Compiler.h"
#include "gfxstream/ThreadAnnotations.h"
#include "render-utils/stream.h"

// The order in which a guest process's Vulkan commands run.
//
// The guest numbers the commands of all its threads from one counter, and each host render thread
// waits until the command before its own has run. That can stop for good: guest thread B takes
// number N and then waits, before it sends the command, for a lock that thread A holds while A
// waits for the reply to a later command.
//
// So a command may run before a lower number that is missing here, if that number is still unsent.
// The guest sends a command before the call that numbered it returns. An unsent number's call
// hasn't returned, so nothing else the application or the driver does can rely on it having run.
//
// A missing number is known to be unsent when no other stream of the process holds anything that
// hasn't run: each is either empty, with its reader holding no bytes, or its reader waits here with
// a higher number. If the call of some lower K did return before this command's call began, then
// K's bytes were in their stream before this command's were in ours. We have read ours, so K is
// seen in its stream, or in the hands of a reader that isn't idle, or it has run.
//
// Time decides nothing about safety. It only keeps the check away from ordinary waits.

namespace gfxstream {
namespace host {

class SequenceOrder;

// A stream of a guest process's commands, as the render threads of its other streams see it.
class SequenceStream {
   public:
    SequenceStream() = default;
    // A subclass calls leave() in its own destructor: hasUnread() may be called until then.
    virtual ~SequenceStream();
    DISALLOW_COPY_ASSIGN_AND_MOVE(SequenceStream);

    // Makes this one of the streams of `process`. Must be done before the guest can write to it.
    void join(uint64_t process);
    // After this returns no other thread looks at the stream.
    void leave();

    // The rest is for the thread that reads the stream.

    // The reader is about to read, and holds no bytes that it read before.
    void setReaderEmpty() { mReaderEmpty = true; }
    // The stream has nothing to read.
    void onNothingToRead() {
        if (mReaderEmpty && mState.load(std::memory_order_relaxed) != State::kIdle) {
            mState.store(State::kIdle, std::memory_order_seq_cst);
        }
    }
    // The reader is about to take bytes. Must come before they are gone from the stream: other
    // threads look at the stream first and at the reader second.
    void onTake() {
        mReaderEmpty = false;
        if (mState.load(std::memory_order_relaxed) != State::kBusy) {
            mState.store(State::kBusy, std::memory_order_seq_cst);
        }
    }

   protected:
    // Whether the guest has written something that wasn't taken yet. Called by any thread. A stream
    // that can't tell says yes, and then no command of the process runs early.
    virtual bool hasUnread() const { return true; }

   private:
    friend class SequenceOrder;
    enum class State : uint32_t {
        // Holds bytes, or runs a command.
        kBusy,
        // Holds nothing, and found nothing when it last looked.
        kIdle,
        // Is one of SequenceOrder::mWaiting. Changes to and from this under its lock.
        kWaiting,
    };

    // Whether every other stream of this one's process is idle or waits for its turn.
    bool othersAreIdleOrWaiting() const;

    std::atomic<State> mState{State::kBusy};
    bool mReaderEmpty = false;
    // 0 is no process. Written under the registry's lock.
    uint64_t mProcess = 0;
};

class SequenceOrder {
    struct Early;

   public:
    // How long the counter must stand still before a command may run early, and how long before the
    // next one may at the same count. Both are choices: long enough that an ordinary wait never
    // checks, short enough that a freeze isn't noticed.
    static constexpr uint64_t kFirstStallUs = 50 * 1000;
    static constexpr uint64_t kNextStallUs = 1000;

    SequenceOrder() = default;
    DISALLOW_COPY_ASSIGN_AND_MOVE(SequenceOrder);

    // The number of the last command that had its turn, in order. Command `n` has its turn when
    // this is `n - 1`, and adds 1 to end it.
    std::atomic<uint32_t>* counter() { return &mCounter; }

    // Moves the counter past the commands that ran early and are next. Whoever waits calls this: a
    // command that ran early doesn't touch the counter. Returns whether the counter moved.
    bool skipEarly() {
        return mEarlyCount.load(std::memory_order_seq_cst) != 0 && skipEarlySlow();
    }

    // One command that runs early, for as long as it runs.
    class EarlyRun {
       public:
        EarlyRun() = default;
        ~EarlyRun() {
            if (mEarly) mOrder->finish(mEarly);
        }
        DISALLOW_COPY_ASSIGN_AND_MOVE(EarlyRun);

        // What the command adds 1 to in place of the counter, at the point where its turn would
        // end. The counter doesn't pass the command before that. If the command ends without
        // adding, it didn't run, and may wait for its turn again.
        std::atomic<uint32_t>* turns() const;
        // Whether no command of the process ran early before.
        bool isFirst() const { return mIsFirst; }

       private:
        friend class SequenceOrder;
        SequenceOrder* mOrder = nullptr;
        Early* mEarly = nullptr;
        bool mIsFirst = false;
    };

    // One command that waits for its turn.
    class Wait {
       public:
        // `stream` is where the command came from. Without one it never runs early.
        Wait(SequenceOrder& order, SequenceStream* stream, uint32_t number)
            : mOrder(order), mStream(stream), mNumber(number) {}
        ~Wait() {
            if (mWaiting) mOrder.stopWaiting(*this);
        }
        DISALLOW_COPY_ASSIGN_AND_MOVE(Wait);

        // Call this now and then while the command waits, but not in the first moments: it takes a
        // lock. If it returns true the command is to run now, as `run`, and no longer waits.
        bool mayRunEarly(uint64_t nowUs, EarlyRun* run);

       private:
        friend class SequenceOrder;
        SequenceOrder& mOrder;
        SequenceStream* const mStream;
        const uint32_t mNumber;
        bool mWaiting = false;
        bool mPolled = false;
        uint32_t mSeenCount = 0;
        uint64_t mStalledSinceUs = 0;
        uint64_t mNextCheckUs = 0;
    };

    // Whether a command ran early that the counter hasn't passed.
    bool hasEarly() const;
    // Saves and loads which commands ran early. No command may be waiting or running.
    void saveEarly(gfxstream::Stream* stream) const;
    bool loadEarly(gfxstream::Stream* stream);

   private:
    // A command that runs early now.
    struct Early {
        explicit Early(uint32_t n) : number(n) {}
        const uint32_t number;
        std::atomic<uint32_t> turns{0};
        // The counter is past it.
        bool passed = false;
    };
    // Commands that ran early, `first` to `last`.
    struct Range {
        uint32_t first;
        uint32_t last;
    };

    bool skipEarlySlow();
    void startWaiting(Wait& wait);
    void stopWaiting(Wait& wait);
    bool tryRunEarly(Wait& wait, uint32_t count, EarlyRun* run);
    void finish(Early* early);

    void removeWaitingLocked(Wait& wait) REQUIRES(mMutex);
    void addDoneLocked(uint32_t number) REQUIRES(mMutex);
    void updateEarlyCountLocked() REQUIRES(mMutex);

    std::atomic<uint32_t> mCounter{0};
    // How many entries mRunning and mDone have.
    std::atomic<uint32_t> mEarlyCount{0};
    // The count at which a command last ran early, or a value no count has.
    std::atomic<uint64_t> mLastEarlyAt{UINT64_MAX};

    mutable std::mutex mMutex;
    std::vector<uint32_t> mWaiting GUARDED_BY(mMutex);
    // A list, since EarlyRun points at its entries.
    std::list<Early> mRunning GUARDED_BY(mMutex);
    // In the order in which the counter gets to them. No two touch.
    std::vector<Range> mDone GUARDED_BY(mMutex);
    bool mAnyRanEarly GUARDED_BY(mMutex) = false;
};

inline std::atomic<uint32_t>* SequenceOrder::EarlyRun::turns() const { return &mEarly->turns; }

}  // namespace host
}  // namespace gfxstream
