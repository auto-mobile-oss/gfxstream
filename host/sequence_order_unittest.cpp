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

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "gfxstream/host/mem_stream.h"

namespace gfxstream {
namespace host {
namespace {

constexpr uint64_t kFirst = SequenceOrder::kFirstStallUs;
constexpr uint64_t kNext = SequenceOrder::kNextStallUs;

class FakeStream : public SequenceStream {
   public:
    explicit FakeStream(uint64_t process) { join(process); }
    ~FakeStream() override { leave(); }

    // The reader finds the stream empty.
    void readNothing() {
        setReaderEmpty();
        onNothingToRead();
    }

    std::atomic<bool> unread{false};

   protected:
    bool hasUnread() const override { return unread.load(); }
};

class SequenceOrderTest : public ::testing::Test {
   protected:
    SequenceOrderTest() : mProcess(++sLastProcess) {}

    // What a render thread does for a command whose turn it is.
    void runInOrder(uint32_t number) {
        while (mOrder.skipEarly()) {
        }
        ASSERT_EQ(number - mOrder.counter()->load(), 1u);
        mOrder.counter()->fetch_add(1);
    }

    // Whether the command may run early after it has waited for `stallUs`. If so, it runs.
    bool runsEarly(FakeStream& stream, uint32_t number, uint64_t stallUs = kFirst) {
        SequenceOrder::EarlyRun run;
        SequenceOrder::Wait wait(mOrder, &stream, number);
        EXPECT_FALSE(wait.mayRunEarly(0, &run));
        if (!wait.mayRunEarly(stallUs, &run)) return false;
        run.turns()->fetch_add(1);
        return true;
    }

    uint32_t count() { return mOrder.counter()->load(); }

    static inline std::atomic<uint64_t> sLastProcess{0};
    const uint64_t mProcess;
    SequenceOrder mOrder;
};

TEST_F(SequenceOrderTest, InOrder) {
    FakeStream stream(mProcess);
    for (uint32_t i = 1; i <= 5; ++i) {
        EXPECT_FALSE(runsEarly(stream, i)) << "it's this command's turn";
        runInOrder(i);
    }
    EXPECT_EQ(count(), 5u);
    EXPECT_FALSE(mOrder.skipEarly());
}

TEST_F(SequenceOrderTest, MissingNumberRunsInItsPlaceWhenItArrives) {
    FakeStream stream(mProcess);
    ASSERT_TRUE(runsEarly(stream, 2));
    EXPECT_FALSE(mOrder.skipEarly());
    EXPECT_EQ(count(), 0u);

    runInOrder(1);
    EXPECT_EQ(count(), 1u);
    runInOrder(3);
    EXPECT_EQ(count(), 3u);
    EXPECT_FALSE(mOrder.hasEarly());
}

TEST_F(SequenceOrderTest, WaitsForTheStall) {
    FakeStream stream(mProcess);
    {
        SequenceOrder::EarlyRun run;
        SequenceOrder::Wait wait(mOrder, &stream, 3);
        EXPECT_FALSE(wait.mayRunEarly(1000, &run));
        EXPECT_FALSE(wait.mayRunEarly(1000 + kFirst - 1, &run));
        // The counter moves, so the time starts again.
        mOrder.counter()->store(1);
        EXPECT_FALSE(wait.mayRunEarly(1000 + kFirst, &run));
        EXPECT_FALSE(wait.mayRunEarly(1000 + 2 * kFirst - 1, &run));
        ASSERT_TRUE(wait.mayRunEarly(1000 + 2 * kFirst, &run));
        EXPECT_TRUE(run.isFirst());
        run.turns()->fetch_add(1);
    }
    // At the same count the next one waits for less.
    EXPECT_FALSE(runsEarly(stream, 4, kNext - 1));
    EXPECT_TRUE(runsEarly(stream, 4, kNext));
    // At another count it doesn't.
    runInOrder(2);
    runInOrder(5);
    EXPECT_FALSE(runsEarly(stream, 7, kNext));
}

TEST_F(SequenceOrderTest, OnlyTheLowestWaiter) {
    FakeStream streamA(mProcess);
    FakeStream streamB(mProcess);
    SequenceOrder::EarlyRun runA;
    SequenceOrder::EarlyRun runB;
    SequenceOrder::Wait waitA(mOrder, &streamA, 5);
    SequenceOrder::Wait waitB(mOrder, &streamB, 3);
    EXPECT_FALSE(waitA.mayRunEarly(0, &runA));
    EXPECT_FALSE(waitB.mayRunEarly(0, &runB));
    EXPECT_FALSE(waitA.mayRunEarly(kFirst, &runA));
    ASSERT_TRUE(waitB.mayRunEarly(kFirst, &runB));
    // B still runs, and then reads on.
    EXPECT_FALSE(waitA.mayRunEarly(2 * kFirst, &runA));
    runB.turns()->fetch_add(1);
    EXPECT_FALSE(waitA.mayRunEarly(3 * kFirst, &runA));
    streamB.readNothing();
    ASSERT_TRUE(waitA.mayRunEarly(4 * kFirst, &runA));
    EXPECT_FALSE(runA.isFirst());
}

TEST_F(SequenceOrderTest, NotWhileAnotherStreamHoldsSomething) {
    FakeStream stream(mProcess);
    FakeStream other(mProcess);
    EXPECT_FALSE(runsEarly(stream, 2)) << "the other thread hasn't read yet";

    other.readNothing();
    other.unread = true;
    EXPECT_FALSE(runsEarly(stream, 2)) << "the other stream has unread bytes";

    // It takes a packet, and runs it.
    other.onTake();
    other.unread = false;
    EXPECT_FALSE(runsEarly(stream, 2)) << "the other thread runs a command";

    // It took half a packet and waits for the rest.
    other.onNothingToRead();
    EXPECT_FALSE(runsEarly(stream, 2)) << "the other thread holds part of a packet";

    other.readNothing();
    EXPECT_TRUE(runsEarly(stream, 2));
}

TEST_F(SequenceOrderTest, ANewStreamCountsUntilItLeaves) {
    FakeStream stream(mProcess);
    auto other = std::make_unique<FakeStream>(mProcess);
    FakeStream unrelated(++sLastProcess);
    EXPECT_FALSE(runsEarly(stream, 2));
    other.reset();
    EXPECT_TRUE(runsEarly(stream, 2)) << "another process's stream doesn't count";
}

TEST_F(SequenceOrderTest, NeverWhereAStreamCantTell) {
    FakeStream stream(mProcess);
    SequenceStream cantTell;
    cantTell.join(mProcess);
    cantTell.setReaderEmpty();
    cantTell.onNothingToRead();
    EXPECT_FALSE(runsEarly(stream, 2));
    cantTell.leave();

    FakeStream noProcess(0);
    EXPECT_FALSE(runsEarly(noProcess, 2));

    SequenceOrder::EarlyRun run;
    SequenceOrder::Wait noStream(mOrder, nullptr, 2);
    EXPECT_FALSE(noStream.mayRunEarly(0, &run));
    EXPECT_FALSE(noStream.mayRunEarly(kFirst, &run));
    EXPECT_TRUE(runsEarly(stream, 2));
}

// Command 3 may rely on 2, so it must not start before 2 ends its turn, also if 1 arrives then.
TEST_F(SequenceOrderTest, CounterWaitsForTheEndOfAnEarlyTurn) {
    FakeStream stream(mProcess);
    {
        SequenceOrder::EarlyRun run;
        SequenceOrder::Wait wait(mOrder, &stream, 2);
        EXPECT_FALSE(wait.mayRunEarly(0, &run));
        ASSERT_TRUE(wait.mayRunEarly(kFirst, &run));
        runInOrder(1);
        EXPECT_FALSE(mOrder.skipEarly());
        EXPECT_EQ(count(), 1u);
        // Some commands end their turn before they are done, such as waits.
        run.turns()->fetch_add(1);
        EXPECT_TRUE(mOrder.skipEarly());
        EXPECT_EQ(count(), 2u);
        runInOrder(3);
    }
    EXPECT_FALSE(mOrder.skipEarly());
    EXPECT_FALSE(mOrder.hasEarly());
    EXPECT_EQ(count(), 3u);
}

// The decoder gives a packet back that isn't whole, and decodes it again later.
TEST_F(SequenceOrderTest, CommandThatDidntRunWaitsAgain) {
    FakeStream stream(mProcess);
    {
        SequenceOrder::EarlyRun run;
        SequenceOrder::Wait wait(mOrder, &stream, 2);
        EXPECT_FALSE(wait.mayRunEarly(0, &run));
        ASSERT_TRUE(wait.mayRunEarly(kFirst, &run));
    }
    EXPECT_FALSE(mOrder.hasEarly());
    runInOrder(1);
    EXPECT_FALSE(mOrder.skipEarly());
    runInOrder(2);
    EXPECT_EQ(count(), 2u);
}

TEST_F(SequenceOrderTest, SeveralMissingNumbers) {
    FakeStream stream(mProcess);
    // 1, 4 and 8 are missing.
    for (const uint32_t number : {2, 3, 5, 6, 7, 9}) {
        EXPECT_TRUE(runsEarly(stream, number)) << number;
    }
    runInOrder(1);
    EXPECT_TRUE(mOrder.skipEarly());
    EXPECT_EQ(count(), 3u);
    runInOrder(4);
    EXPECT_TRUE(mOrder.skipEarly());
    EXPECT_EQ(count(), 7u);
    runInOrder(8);
    EXPECT_TRUE(mOrder.skipEarly());
    EXPECT_EQ(count(), 9u);
    EXPECT_FALSE(mOrder.hasEarly());
}

// A missing number itself arrives while one before it is still missing.
TEST_F(SequenceOrderTest, EarlyCommandsJoinUp) {
    FakeStream stream(mProcess);
    for (const uint32_t number : {2, 4, 3, 6}) {
        EXPECT_TRUE(runsEarly(stream, number)) << number;
    }
    runInOrder(1);
    EXPECT_TRUE(mOrder.skipEarly());
    EXPECT_EQ(count(), 4u);
}

TEST_F(SequenceOrderTest, Wrap) {
    FakeStream stream(mProcess);
    mOrder.counter()->store(UINT32_MAX - 2);
    for (const uint32_t number : {UINT32_MAX, 0u, 1u, 3u}) {
        EXPECT_TRUE(runsEarly(stream, number)) << number;
    }
    runInOrder(UINT32_MAX - 1);
    EXPECT_TRUE(mOrder.skipEarly());
    EXPECT_EQ(count(), 1u);
    runInOrder(2);
    EXPECT_TRUE(mOrder.skipEarly());
    EXPECT_EQ(count(), 3u);
}

TEST_F(SequenceOrderTest, NumberThatHadItsTurnNeverRunsEarly) {
    FakeStream stream(mProcess);
    mOrder.counter()->store(10);
    EXPECT_FALSE(runsEarly(stream, 10));
    EXPECT_FALSE(runsEarly(stream, 9));
}

TEST_F(SequenceOrderTest, OnlyOneWaiterSkips) {
    FakeStream stream(mProcess);
    for (int round = 0; round < 500; ++round) {
        const uint32_t base = count();
        ASSERT_TRUE(runsEarly(stream, base + 2));
        ASSERT_TRUE(runsEarly(stream, base + 3, kNext));
        std::atomic<int> skipped{0};
        auto waiter = [&] {
            while (count() != base + 3) {
                if (mOrder.skipEarly()) ++skipped;
            }
        };
        std::thread a(waiter);
        std::thread b(waiter);
        mOrder.counter()->fetch_add(1);
        a.join();
        b.join();
        ASSERT_EQ(count(), base + 3);
        ASSERT_EQ(skipped.load(), 1);
    }
}

TEST_F(SequenceOrderTest, SaveAndLoad) {
    FakeStream stream(mProcess);
    for (const uint32_t number : {2, 3, 5}) {
        ASSERT_TRUE(runsEarly(stream, number));
    }
    ASSERT_TRUE(mOrder.hasEarly());
    MemStream saved;
    mOrder.saveEarly(&saved);

    SequenceOrder loaded;
    loaded.counter()->store(count());
    ASSERT_TRUE(loaded.loadEarly(&saved));
    loaded.counter()->fetch_add(1);
    EXPECT_TRUE(loaded.skipEarly());
    EXPECT_EQ(loaded.counter()->load(), 3u);
    loaded.counter()->fetch_add(1);
    EXPECT_TRUE(loaded.skipEarly());
    EXPECT_EQ(loaded.counter()->load(), 5u);

    MemStream bad;
    bad.putBe32(UINT32_MAX);
    EXPECT_FALSE(loaded.loadEarly(&bad));
}

// Guest threads that number commands before they take a lock, or hold the lock while they wait for
// a reply: the cycle that stops for good if the order is strict. Each has a host thread, as in the
// decoder. No command may run before one whose call had returned when its own call began.
TEST_F(SequenceOrderTest, GuestThreadsWithALockDontStop) {
    constexpr int kThreads = 4;
    constexpr int kCalls = 400;
    struct Command {
        uint32_t number;
        bool reply;
        std::vector<uint32_t> after;
    };
    class QueueStream : public SequenceStream {
       public:
        explicit QueueStream(uint64_t process) { join(process); }
        ~QueueStream() override { leave(); }

        std::mutex mutex;
        std::condition_variable changed;
        std::deque<Command> commands;
        bool closed = false;
        std::atomic<uint32_t> replies{0};

       protected:
        bool hasUnread() const override {
            std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(mutex));
            return !commands.empty();
        }
    };

    std::vector<std::unique_ptr<QueueStream>> streams;
    for (int i = 0; i < kThreads; ++i) streams.push_back(std::make_unique<QueueStream>(mProcess));
    std::vector<std::atomic<bool>> ran(kThreads * kCalls + 1);
    std::vector<std::atomic<bool>> returned(kThreads * kCalls + 1);
    std::atomic<uint32_t> lastNumber{0};
    std::atomic<int> wrongOrder{0};
    std::atomic<int> early{0};
    std::mutex guestLock;

    auto guest = [&](int index) {
        QueueStream& stream = *streams[index];
        std::minstd_rand random(index + 1);
        for (int i = 0; i < kCalls; ++i) {
            Command command;
            for (uint32_t n = 1; n < returned.size(); ++n) {
                if (returned[n]) command.after.push_back(n);
            }
            command.reply = random() % 2;
            std::unique_lock<std::mutex> lock(guestLock, std::defer_lock);
            if (command.reply) lock.lock();
            const uint32_t number = command.number = ++lastNumber;
            if (random() % 4 == 0) std::this_thread::yield();
            if (!lock.owns_lock()) lock.lock();
            const uint32_t replies = stream.replies;
            const bool reply = command.reply;
            {
                std::lock_guard<std::mutex> streamLock(stream.mutex);
                stream.commands.push_back(std::move(command));
            }
            stream.changed.notify_one();
            while (reply && stream.replies == replies) std::this_thread::yield();
            lock.unlock();
            returned[number] = true;
        }
        std::lock_guard<std::mutex> streamLock(stream.mutex);
        stream.closed = true;
        stream.changed.notify_one();
    };
    auto host = [&](int index) {
        QueueStream& stream = *streams[index];
        const auto start = std::chrono::steady_clock::now();
        while (true) {
            Command command;
            {
                std::unique_lock<std::mutex> lock(stream.mutex);
                stream.setReaderEmpty();
                if (stream.commands.empty()) stream.onNothingToRead();
                stream.changed.wait(lock,
                                    [&] { return stream.closed || !stream.commands.empty(); });
                if (stream.commands.empty()) return;
                stream.onTake();
                command = std::move(stream.commands.front());
                stream.commands.pop_front();
            }
            SequenceOrder::EarlyRun run;
            std::atomic<uint32_t>* counter = mOrder.counter();
            if (command.number - counter->load() != 1) {
                SequenceOrder::Wait wait(mOrder, &stream, command.number);
                while (command.number - counter->load() != 1) {
                    if (mOrder.skipEarly()) continue;
                    // Time runs 100 times as fast here.
                    const uint64_t nowUs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               std::chrono::steady_clock::now() - start)
                                               .count() /
                                           10;
                    if (wait.mayRunEarly(nowUs, &run)) {
                        counter = run.turns();
                        ++early;
                        break;
                    }
                    std::this_thread::yield();
                }
            }
            for (const uint32_t number : command.after) {
                if (!ran[number]) ++wrongOrder;
            }
            ran[command.number] = true;
            counter->fetch_add(1);
            if (command.reply) ++stream.replies;
        }
    };

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back(guest, i);
        threads.emplace_back(host, i);
    }
    for (auto& thread : threads) thread.join();
    while (mOrder.skipEarly()) {
    }
    EXPECT_EQ(count(), lastNumber.load());
    EXPECT_EQ(wrongOrder.load(), 0);
    EXPECT_FALSE(mOrder.hasEarly());
    RecordProperty("early", early.load());
}

}  // namespace
}  // namespace host
}  // namespace gfxstream
