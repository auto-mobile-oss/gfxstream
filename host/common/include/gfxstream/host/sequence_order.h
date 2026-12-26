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
#include <utility>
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
// hasn't had its turn. Each reader either waits here with a higher number, or its stream is empty
// and it holds no bytes but those of a command whose turn has ended. Such a command may still run,
// as a wait for the GPU does, and what it waits for may be this command.
//
// If the call of some lower K did return before this command's call began, then K's bytes were in
// their stream before this command's were in ours. We have read ours, so K is seen in its stream,
// or in the hands of a reader, or it has had its turn. What a reader takes after we looked at its
// stream came later than that.
//
// This needs to know the process of every stream. Some guests open a stream before they say which
// process it is of. Until then such a stream counts as one of every process.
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

    // Makes this one of the streams of `process`. Must be done before the guest can write to it. If
    // the guest may still say that it is of another process, then `mayMove` is true. The stream
    // counts as one of every process until settle().
    void join(uint64_t process, bool mayMove = false);
    // After this returns no other thread looks at the stream.
    void leave();
    // The stream turns out to be one of `process`. Called by the reader's thread.
    void moveTo(uint64_t process);
    // The stream won't move from here on. Called by the reader's thread, for each command it runs.
    void settle() {
        if (mMayMove.load(std::memory_order_relaxed)) settleSlow();
    }

    // The rest is for the thread that reads the stream.

    // The reader is about to read, and holds no bytes that it read before.
    void setReaderEmpty() { mReaderEmpty = true; }
    // The stream has nothing to read.
    void onNothingToRead() {
        if (mReaderEmpty) setState(State::kIdle);
    }
    // The reader is about to take bytes. Must come before they are gone from the stream: other
    // threads look at the stream first and at the reader second.
    void onTake() {
        mReaderEmpty = false;
        setState(State::kBusy);
    }
    // The reader is about to run command `number`, and holds no bytes after it.
    void onLastPacket(uint32_t number) {
        if (!holdsTaken()) setState(State::kRunning, number);
    }

   protected:
    // Whether the guest has written something that wasn't taken yet. Called by any thread. A stream
    // that can't tell says yes, and then no command of the process runs early.
    virtual bool hasUnread() const { return true; }
    // Whether the stream itself keeps bytes that were taken and that the reader hasn't got yet.
    // Called by the reader's thread.
    virtual bool holdsTaken() const { return false; }

   private:
    friend class SequenceOrder;
    enum class State : uint32_t {
        // Holds bytes that may be a command that hasn't had its turn.
        kBusy,
        // Holds nothing, and found nothing when it last looked.
        kIdle,
        // Is one of SequenceOrder::mWaiting. Changes to and from this under its lock.
        kWaiting,
        // Holds one command, which has its turn or had it.
        kRunning,
    };

    void settleSlow();

    void setState(State state, uint32_t number = 0) {
        const uint64_t packed = static_cast<uint64_t>(state) << 32 | number;
        if (mState.load(std::memory_order_relaxed) != packed) {
            mState.store(packed, std::memory_order_seq_cst);
        }
    }

    // A State, and below it the number of the command if that is kRunning. In one, so that the
    // number is always that state's.
    std::atomic<uint64_t> mState{0};
    bool mReaderEmpty = false;
    // 0 is no process. This and mMayMove are written under the registry's lock.
    uint64_t mProcess = 0;
    std::atomic<bool> mMayMove{false};
};

class SequenceOrder {
    struct Early;

   public:
    // How long the counter must stand still before a command may run early, and how long before the
    // next one may at the same count. Both are choices: long enough that an ordinary wait never
    // checks, short enough that a freeze isn't noticed.
    static constexpr uint64_t kFirstStallUs = 50 * 1000;
    static constexpr uint64_t kNextStallUs = 1000;
    // How many ranges of numbers may have run early that the counter hasn't passed. At that many no
    // more commands run early. Each needs a guest thread that holds a number back, so an ordinary
    // process has a few. The value is a choice: it bounds the memory, and the size of a snapshot.
    static constexpr uint32_t kMaxEarlyRanges = 1024;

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

    // Command `number` will never run: its thread ended before it had its turn. The commands after
    // it go on without it.
    void giveUp(uint32_t number);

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
        // Whether only kMaxEarlyRanges kept the command from running early, for the first time in
        // its process. True once, for the caller to log.
        bool takeLimitReached() { return std::exchange(mLimitReached, false); }

       private:
        friend class SequenceOrder;
        SequenceOrder& mOrder;
        SequenceStream* const mStream;
        const uint32_t mNumber;
        bool mWaiting = false;
        bool mPolled = false;
        bool mLimitReached = false;
        uint32_t mSeenCount = 0;
        uint64_t mStalledSinceUs = 0;
        uint64_t mNextCheckUs = 0;
    };

    // Whether a command ran early that the counter hasn't passed.
    bool hasEarly() const;
    // Saves and loads which commands ran early. No command may be waiting or running. The counter
    // is to be set before the load, which returns false and changes nothing if the list can't be
    // one that was saved at that count.
    void saveEarly(gfxstream::Stream* stream);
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
    // Whether no stream but `mine` holds a command that hasn't had its turn, unless it waits here.
    bool othersHoldNothingLocked(const SequenceStream& mine) const REQUIRES(mMutex);
    bool turnHasEndedLocked(uint32_t number) const REQUIRES(mMutex);
    bool isDoneLocked(uint32_t number) const REQUIRES(mMutex);
    void dropPassedLocked(uint32_t count) REQUIRES(mMutex);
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
    bool mLimitWasReached GUARDED_BY(mMutex) = false;
};

inline std::atomic<uint32_t>* SequenceOrder::EarlyRun::turns() const { return &mEarly->turns; }

}  // namespace host
}  // namespace gfxstream
