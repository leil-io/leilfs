/*
   Copyright 2025 Leil Storage OÜ

   This file is part of LeilFS.

   LeilFS is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, version 3.

   LeilFS is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with LeilFS. If not, see <http://www.gnu.org/licenses/>.
*/

#include "chunkserver/bgjobs.h"
#include "errors/leil_error_codes.h"

#include <sys/poll.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <latch>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include "common/slice_traits.h"

#include "gtest/gtest.h"

void mockJobCallback(uint8_t /*status*/, void *extra) {
	auto *counter = static_cast<std::atomic<int> *>(extra);
	counter->fetch_add(1);
}

void mockJobCallbackDoubling(uint8_t /*status*/, void *extra) {
	auto *counter = static_cast<std::atomic<int> *>(extra);
	counter->fetch_add(counter->load());
}

constexpr uint32_t kWaitTimeMs = 100;

// Test fixture for JobPool tests
class JobPoolTest : public ::testing::Test {
private:
	void servePoll(uint32_t listenerId) {
		std::vector<pollfd> wakeupDescPollFDs = {
		    pollfd{wakeupDescVec[listenerId], POLLIN, 0},
		    pollfd{masterWakeupDescVec[listenerId], POLLIN, 0},
		    pollfd{clientSwitchModeWakeupDescVec[listenerId], POLLIN, 0},
		    pollfd{clientFifoModeWakeupDescVec[listenerId], POLLIN, 0}};

		while (!terminate) {
			int ret = poll(&wakeupDescPollFDs[0], wakeupDescPollFDs.size(), kWaitTimeMs);
			if (ret > 0) {
				if (wakeupDescPollFDs[0].revents & POLLIN) {
					processingCount[listenerId].fetch_add(1);
					jobPool->processCompletedJobs(listenerId);
				}
				if (wakeupDescPollFDs[1].revents & POLLIN) {
					processingCount[listenerId].fetch_add(1);
					masterJobPool->processCompletedJobs(listenerId);
				}
				if (wakeupDescPollFDs[2].revents & POLLIN) {
					processingCount[listenerId].fetch_add(1);
					clientJobPoolSwitch->processCompletedJobs(listenerId);
				}
				if (wakeupDescPollFDs[3].revents & POLLIN) {
					processingCount[listenerId].fetch_add(1);
					clientJobPoolFifo->processCompletedJobs(listenerId);
				}
			}
		}
	}

protected:
	void SetUp() override {
		jobPool = std::make_unique<JobPool>("TestPool", kNrWorkers, 10);
		jobPool->startWorkers();

		masterJobPool = std::make_unique<MasterJobPool>("TestMasterPool", 4, 10);

		// For the ClientJobPool, we want to test both IOPriorityMode::Fifo and
		// IOPriorityMode::Switch, so we will initialize it in the test cases instead of here. For
		// now, we can just initialize it with Switch mode as default.
		clientJobPoolSwitch =
		    std::make_unique<ClientJobPool>("TestClientPoolSwitch", 1, 10, IOPriorityMode::Switch);
		clientJobPoolFifo =
		    std::make_unique<ClientJobPool>("TestClientPoolFifo", 1, 10, IOPriorityMode::Fifo);

		// Let's create some listeners for every pool
		for (uint32_t i = 0; i < kNrListeners; ++i) {
			wakeupDescVec.push_back(jobPool->allocateListener(i));
			masterWakeupDescVec.push_back(masterJobPool->allocateListener(i));
			clientSwitchModeWakeupDescVec.push_back(clientJobPoolSwitch->allocateListener(i));
			clientFifoModeWakeupDescVec.push_back(clientJobPoolFifo->allocateListener(i));
		}

		for (uint32_t i = 0; i < kNrListeners; ++i) { processingCount[i] = 0; }
		for (uint32_t i = 0; i < kNrOperationTypes; ++i) { counters[i] = 0; }
		startServePoll();
	}

	void TearDown() override {
		stopServePoll();
		jobPool.reset();
	}

	void startServePoll() {
		terminate = false;
		for (uint32_t i = 0; i < kNrListeners; ++i) {
			servePollThreads.emplace_back(&JobPoolTest::servePoll, this, i);
		}
	}

	void stopServePoll() {
		std::unique_lock lock(mutex_);
		terminate = true;
		lock.unlock();

		for (auto &thread : servePollThreads) {
			if (thread.joinable()) { thread.join(); }
		}
		servePollThreads.clear();
	}

	/// @brief Polls a predicate until it holds or the timeout expires.
	///
	/// Preferred over a fixed sleep, which a loaded machine can overrun.
	/// @return True if the predicate held before the timeout expired.
	template <typename Predicate>
	static bool waitUntil(Predicate predicate,
	                      std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (std::chrono::steady_clock::now() < deadline) {
			if (predicate()) { return true; }
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return predicate();
	}

	JobPool::ProcessJobCallback mockProcessJob = []() -> uint8_t {
		usleep(1000);  // Simulate some work by sleeping for 1ms
		return 0;      // Return success status
	};

	std::unique_ptr<JobPool> jobPool;
	std::vector<int> wakeupDescVec;
	std::unique_ptr<MasterJobPool> masterJobPool;
	std::vector<int> masterWakeupDescVec;
	std::unique_ptr<ClientJobPool> clientJobPoolSwitch;
	std::vector<int> clientSwitchModeWakeupDescVec;
	std::unique_ptr<ClientJobPool> clientJobPoolFifo;
	std::vector<int> clientFifoModeWakeupDescVec;

	std::vector<std::thread> servePollThreads;
	bool terminate;
	std::mutex mutex_;
	static constexpr uint32_t kNrListeners = 4;
	static constexpr uint8_t kNrWorkers = 4;
	static constexpr uint32_t kNrOperationTypes = 10;
	std::atomic<int> processingCount[kNrListeners];
	std::atomic<int> counters[kNrOperationTypes];
};

// Test job addition
TEST_F(JobPoolTest, AddJob) {
	// Create a JobPool instance without workers to disable automatic job dispatching
	auto jobPool = std::make_unique<JobPool>("TestPool", 0, 5);

	jobPool->addJob(JobPool::ChunkOperation::Read, mockJobCallback, &counters[0], mockProcessJob);

	EXPECT_EQ(jobPool->getJobCount(), 1U);
}

// Test job processing
TEST_F(JobPoolTest, ProcessJob) {
	const int nrJobsToProcess = 10;
	std::vector<int> expectedCounters(kNrOperationTypes, 0);
	std::vector<int> expectedProcessingCount(kNrListeners, 0);

	std::srand(42);  // Seed for random number generation
	for (int i = 0; i < nrJobsToProcess; ++i) {
		auto opType = std::rand() % kNrOperationTypes;
		auto targetListener = std::rand() % kNrListeners;
		jobPool->addJob(JobPool::ChunkOperation::Read, mockJobCallback, &counters[opType],
		                mockProcessJob, targetListener);

		// Update expected counters
		expectedCounters[opType]++;
		expectedProcessingCount[targetListener]++;

		// Wait for the job to be processed
		std::this_thread::sleep_for(std::chrono::milliseconds(kWaitTimeMs));

		for (uint32_t j = 0; j < kNrOperationTypes; ++j) {
			EXPECT_EQ(counters[j].load(), expectedCounters[j]);
		}
		for (uint32_t j = 0; j < kNrListeners; ++j) {
			EXPECT_EQ(processingCount[j].load(), expectedProcessingCount[j]);
		}
	}
}

// Test job disabling
TEST_F(JobPoolTest, DisableJob) {
	JobPool::JobCallback mockedJobCallback = [](uint8_t status, void *extra) -> void {
		auto *counter = static_cast<std::atomic<int> *>(extra);
		counter->store(status);
	};

	const uint32_t kOpToDisable = 0;           // Index of the operation to disable
	const uint32_t kOpToNotDisable = 1;        // Index of the operation to not disable
	const uint32_t kListenerToDisable = 0;     // Listener ID to disable the job for
	const uint32_t kListenerToNotDisable = 1;  // Listener ID to not disable the job for

	// SAUNAFS_STATUS_OK is 0, the value SetUp() leaves in the counters, so a callback that never
	// ran would look like one reporting success. Start from a value no status can produce.
	constexpr int kCallbackNotCalled = -1;
	counters[kOpToDisable] = kCallbackNotCalled;
	counters[kOpToNotDisable] = kCallbackNotCalled;

	// disableJob() only moves a job from Enabled to Disabled, so a worker that claims it first
	// makes the call a silent no-op and the job completes with STATUS_OK. The fixture's workers
	// are already running, so use a pool whose workers start only after the job is disabled.
	auto pool = std::make_unique<JobPool>("TestDisableJobPool", kNrWorkers, 10);

	// Listener 0 exists from construction; the second must be created, or addJob() falls back to
	// listener 0 and both jobs share a jobId sequence.
	ASSERT_GE(pool->allocateListener(kListenerToDisable), 0);
	ASSERT_GE(pool->allocateListener(kListenerToNotDisable), 0);

	uint32_t jobIdToNotDisable =
	    pool->addJob(JobPool::ChunkOperation::Read, mockedJobCallback, &counters[kOpToNotDisable],
	                 mockProcessJob, kListenerToNotDisable);
	uint32_t jobIdToDisable =
	    pool->addJob(JobPool::ChunkOperation::Read, mockedJobCallback, &counters[kOpToDisable],
	                 mockProcessJob, kListenerToDisable);

	// Note the jobIds are equal, but we would only disable the job with the specified listener ID
	EXPECT_EQ(jobIdToDisable, jobIdToNotDisable);

	pool->disableJob(jobIdToDisable, kListenerToDisable);

	// Only now can a worker pick either job up.
	pool->startWorkers();

	auto bothCallbacksRan = [&] {
		pool->processCompletedJobs(kListenerToDisable);
		pool->processCompletedJobs(kListenerToNotDisable);
		return counters[kOpToDisable].load() != kCallbackNotCalled &&
		       counters[kOpToNotDisable].load() != kCallbackNotCalled;
	};

	// Wait for both callbacks rather than sleeping for a fixed time.
	ASSERT_TRUE(waitUntil(bothCallbacksRan))
	    << "timed out waiting for the callbacks: disabled job reported "
	    << counters[kOpToDisable].load() << ", other job reported "
	    << counters[kOpToNotDisable].load();

	EXPECT_EQ(counters[kOpToDisable].load(), SAUNAFS_ERROR_NOTDONE);
	EXPECT_EQ(counters[kOpToNotDisable].load(), SAUNAFS_STATUS_OK);
}

// Test changing callbacks
TEST_F(JobPoolTest, ChangeCallback) {
	const uint32_t kOriginalOpType = 0;     // Index of the operation to change the callback for
	const uint32_t kNewOpType = 1;          // Index of the operation to change the callback to
	const uint32_t kNotChangingOpType = 2;  // Index of the operation to not change the callback for
	const uint32_t kChangingListenerId = 0;     // Listener ID to change the callback for
	const uint32_t kNotChangingListenerId = 1;  // Listener ID to not change the callback for

	uint32_t jobIdToNotChange =
	    jobPool->addJob(JobPool::ChunkOperation::Read, mockJobCallback,
	                    &counters[kNotChangingOpType], mockProcessJob, kNotChangingListenerId);
	uint32_t jobIdToChange =
	    jobPool->addJob(JobPool::ChunkOperation::Read, mockJobCallback, &counters[kOriginalOpType],
	                    mockProcessJob, kChangingListenerId);

	// Note the jobIds are equal, but we would only change the callback for the specified listener
	// ID
	EXPECT_EQ(jobIdToChange, jobIdToNotChange);

	jobPool->changeCallback(jobIdToChange, mockJobCallback, &counters[kNewOpType],
	                        kChangingListenerId);

	// Wait for the job to be processed
	std::this_thread::sleep_for(std::chrono::milliseconds(kWaitTimeMs));

	EXPECT_EQ(counters[kOriginalOpType].load(), 0);
	EXPECT_EQ(counters[kNewOpType].load(), 1);
	EXPECT_EQ(counters[kNotChangingOpType].load(), 1);
}

// Test job status handling
TEST_F(JobPoolTest, JobStatusHandling) {
	// Stop the servePoll thread to disable automatic job dispatching
	stopServePoll();

	for (uint32_t i = 0; i < kNrOperationTypes; ++i) {
		jobPool->addJob(JobPool::ChunkOperation::Read, mockJobCallback, &counters[i],
		                mockProcessJob);
	}

	// Wait for the job to be processed
	std::this_thread::sleep_for(std::chrono::milliseconds(kWaitTimeMs));

	jobPool->processCompletedJobs();
	for (uint32_t i = 0; i < kNrOperationTypes; ++i) {
		EXPECT_EQ(counters[i].load(), 1);  // Each job should have been processed once
	}
}

TEST_F(JobPoolTest, ChunkLocking) {
	const uint64_t chunkId1 = 12345;
	const uint64_t chunkId2 = 123456;
	const uint64_t chunkId3 = 1234567;
	const uint64_t chunkId4 = 12345678;
	const ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	ChunkWithType chunkWithType1{chunkId1, chunkType};
	ChunkWithType chunkWithType2{chunkId2, chunkType};
	ChunkWithType chunkWithType3{chunkId3, chunkType};
	ChunkWithType chunkWithType4{chunkId4, chunkType};

	masterJobPool->startChunkLock(mockJobCallback, &counters[0], chunkId1, chunkType, 0, 0, 0);
	masterJobPool->startChunkLock(mockJobCallback, &counters[0], chunkId2, chunkType, 0, 0, 0);
	masterJobPool->startChunkLock(mockJobCallback, nullptr, chunkId4, chunkType, 0, 0, 0);
	masterJobPool->enforceChunkLock(chunkId1, chunkType, 0);
	masterJobPool->enforceChunkLock(chunkId4, chunkType, 0);

	masterJobPool->addJobIfNotLocked(chunkWithType1, JobPool::ChunkOperation::Read, mockJobCallback,
	                                 &counters[0], mockProcessJob);
	std::this_thread::sleep_for(std::chrono::milliseconds(kWaitTimeMs));
	// Job should not be processed because chunk is locked and enforced
	EXPECT_EQ(counters[0].load(), 0);

	masterJobPool->addJobIfNotLocked(chunkWithType2, JobPool::ChunkOperation::Read, mockJobCallback,
	                                 &counters[0], mockProcessJob);
	std::this_thread::sleep_for(std::chrono::milliseconds(kWaitTimeMs));
	// Job should be processed because chunk is locked but not enforced
	EXPECT_EQ(counters[0].load(), 1);

	masterJobPool->addJobIfNotLocked(chunkWithType3, JobPool::ChunkOperation::Read, mockJobCallback,
	                                 &counters[0], mockProcessJob);
	std::this_thread::sleep_for(std::chrono::milliseconds(kWaitTimeMs));
	// Job should be processed because chunk is not locked
	EXPECT_EQ(counters[0].load(), 2);

	masterJobPool->addJobIfNotLocked(chunkWithType4, JobPool::ChunkOperation::Read, mockJobCallback,
	                                 &counters[0], mockProcessJob);
	masterJobPool->addJobIfNotLocked(chunkWithType4, JobPool::ChunkOperation::Read, mockJobCallback,
	                                 &counters[0], mockProcessJob);
	std::this_thread::sleep_for(std::chrono::milliseconds(kWaitTimeMs));
	// Job should not be processed because chunk is locked and enforced
	EXPECT_EQ(counters[0].load(), 2);

	masterJobPool->endChunkLock(chunkId1, chunkType, SAUNAFS_STATUS_OK, 0);
	std::this_thread::sleep_for(std::chrono::milliseconds(kWaitTimeMs));
	// Now the job for chunkWithType1 should be processed because the lock is released and the
	// callback for the lock job should be called
	EXPECT_EQ(counters[0].load(), 4);

	masterJobPool->endChunkLock(chunkId2, chunkType, SAUNAFS_STATUS_OK, 0);
	std::this_thread::sleep_for(std::chrono::milliseconds(kWaitTimeMs));
	// Now the callback for the lock job of chunkWithType2 should be called
	EXPECT_EQ(counters[0].load(), 5);

	masterJobPool->eraseChunkLock(chunkId4, chunkType, 0);
	std::this_thread::sleep_for(std::chrono::milliseconds(kWaitTimeMs));
	// Now the jobs for chunkWithType4 should be processed because the lock is released, but the
	// callback for the lock job should not be called
	EXPECT_EQ(counters[0].load(), 7);
}

TEST_F(JobPoolTest, IOPriorityMode) {
	const int kInitialSwitchCounterValue = 5;
	const int kInitialFifoCounterValue = 7;
	counters[0] = kInitialSwitchCounterValue;
	counters[1] = kInitialFifoCounterValue;

	// Add a series of Read and Write jobs to the ClientJobPool in Switch mode and check the
	// processing order by the final value.
	for (int i = 0; i < 5; ++i) {
		clientJobPoolSwitch->addJob(JobPool::ChunkOperation::Read, mockJobCallback, &counters[0],
		                            mockProcessJob);
	}
	for (int i = 0; i < 5; ++i) {
		clientJobPoolSwitch->addJob(JobPool::ChunkOperation::Write, mockJobCallbackDoubling,
		                            &counters[0], mockProcessJob);
	}

	std::this_thread::sleep_for(std::chrono::milliseconds(kWaitTimeMs));

	// In Switch mode, the Read and Write jobs should be processed in an alternating manner, so
	// the final value should reflect the interleaving of the operations.
	int switchCounterExpectedFinalValue = kInitialSwitchCounterValue;
	for (int i = 0; i < 5; ++i) {
		// Each Read job adds 1, and each Write job doubles the current value.
		switchCounterExpectedFinalValue = (switchCounterExpectedFinalValue + 1) * 2;
	}

	EXPECT_EQ(counters[0].load(), switchCounterExpectedFinalValue);

	// Add a series of Read and Write jobs to the ClientJobPool in Fifo mode and check the
	// processing order by the final value.
	for (int i = 0; i < 5; ++i) {
		clientJobPoolFifo->addJob(JobPool::ChunkOperation::Read, mockJobCallback, &counters[1],
		                          mockProcessJob);
	}
	for (int i = 0; i < 5; ++i) {
		clientJobPoolFifo->addJob(JobPool::ChunkOperation::Write, mockJobCallbackDoubling,
		                          &counters[1], mockProcessJob);
	}

	std::this_thread::sleep_for(std::chrono::milliseconds(kWaitTimeMs));

	// In Fifo mode, the Read jobs should be processed first followed by the Write jobs, so the
	// final value should reflect the sequential processing of the operations.
	int fifoCounterExpectedFinalValue = kInitialFifoCounterValue;
	for (int i = 0; i < 5; ++i) {
		// Each Read job adds 1.
		fifoCounterExpectedFinalValue++;
	}
	for (int i = 0; i < 5; ++i) {
		// Each Write job doubles the current value.
		fifoCounterExpectedFinalValue *= 2;
	}

	EXPECT_EQ(counters[1].load(), fifoCounterExpectedFinalValue);
}

TEST_F(JobPoolTest, AllocatesSingleListenerInitiallyAndExpandsOnDemand) {
	auto testPool = std::make_unique<JobPool>("LazyTestPool", 1, 10);
	EXPECT_EQ(testPool->allocatedListenerCount(), 1U);
	EXPECT_GE(testPool->allocateListener(0), 0);
	EXPECT_EQ(testPool->allocatedListenerCount(), 1U);
	EXPECT_TRUE(testPool->isEmpty());

	// Expand to listener 1 on demand
	int fd1 = testPool->allocateListener(1);
	EXPECT_GE(fd1, 0);
	EXPECT_EQ(testPool->allocatedListenerCount(), 2U);
	EXPECT_TRUE(testPool->isEmpty());

	// Re-allocating the same listener returns the same fd
	EXPECT_EQ(testPool->allocateListener(1), fd1);
	EXPECT_EQ(testPool->allocatedListenerCount(), 2U);

	// Start workers and submit a job on listener 1 to verify end-to-end completion
	testPool->startWorkers();
	std::atomic<int> callbackRan = 0;
	testPool->addJob(
	    JobPool::ChunkOperation::Read,
	    [](uint8_t status, void *extra) {
		    EXPECT_EQ(status, SAUNAFS_STATUS_OK);
		    auto *counter = static_cast<std::atomic<int> *>(extra);
		    counter->fetch_add(1);
	    },
	    &callbackRan, []() -> uint8_t { return SAUNAFS_STATUS_OK; }, 1);

	// Wait for worker to notify on listener 1's fd
	pollfd pfd{fd1, POLLIN, 0};
	int ret = poll(&pfd, 1, 1000);
	EXPECT_GT(ret, 0);
	EXPECT_TRUE(pfd.revents & POLLIN);

	testPool->processCompletedJobs(1);
	EXPECT_EQ(callbackRan.load(), 1);
	EXPECT_TRUE(testPool->isEmpty());
}

namespace {

constexpr uint64_t kLockedChunk = 123;
constexpr uint32_t kServerA = 1;
constexpr uint32_t kServerB = 2;

/// Delivers the completions of @p listenerId once one is queued, within a second.
bool deliverCompletions(MasterJobPool &pool, int descriptor, uint32_t listenerId) {
	pollfd ready{descriptor, POLLIN, 0};
	if (poll(&ready, 1, 1000) != 1) { return false; }
	pool.processCompletedJobs(listenerId);
	return true;
}

}  // namespace

TEST(ChunkLockOwnershipTest, NewerLockOfAnotherServerReplacesTheLock) {
	MasterJobPool pool("lock-ownership", 1, 10);
	const std::vector<int> descriptors{pool.allocateListener(0), pool.allocateListener(1)};
	pool.enableIdentityMode();
	const auto chunkType = slice_traits::standard::ChunkPartType();
	uint32_t noticesOfA = 0;
	uint32_t noticesOfB = 0;
	uint32_t deferredRuns = 0;
	const JobPool::JobCallback noticeA = [&](uint8_t, void *) { ++noticesOfA; };
	const JobPool::JobCallback noticeB = [&](uint8_t, void *) { ++noticesOfB; };

	// A's lock at version 3, reporting through listener 1, with a write session and a command
	// deferred behind it.
	ASSERT_EQ(pool.startChunkLock(noticeA, nullptr, kLockedChunk, chunkType, kServerA, 3, 1),
	          MasterJobPool::LockStart::kInstalled);
	ASSERT_NE(pool.enforceChunkLock(kLockedChunk, chunkType, 3), 0U);
	pool.addJobIfNotLocked(
	    {kLockedChunk, chunkType}, JobPool::ChunkOperation::ChangeVersion,
	    [&](uint8_t, void *) { ++deferredRuns; }, nullptr,
	    []() -> uint8_t { return SAUNAFS_STATUS_OK; }, 1);

	// A's lock again is a retransmission; B's at the same or an older version is refused.
	EXPECT_EQ(pool.startChunkLock(noticeA, nullptr, kLockedChunk, chunkType, kServerA, 3, 1),
	          MasterJobPool::LockStart::kExisting);
	EXPECT_EQ(pool.startChunkLock(noticeB, nullptr, kLockedChunk, chunkType, kServerB, 3, 0),
	          MasterJobPool::LockStart::kRefused);
	EXPECT_EQ(pool.startChunkLock(noticeB, nullptr, kLockedChunk, chunkType, kServerB, 2, 0),
	          MasterJobPool::LockStart::kRefused);

	// B's lock at a newer version replaces it: the deferred command runs, A gets no notice.
	ASSERT_EQ(pool.startChunkLock(noticeB, nullptr, kLockedChunk, chunkType, kServerB, 4, 0),
	          MasterJobPool::LockStart::kInstalled);
	ASSERT_TRUE(deliverCompletions(pool, descriptors[1], 1));
	EXPECT_EQ(deferredRuns, 1U);
	EXPECT_TRUE(pool.isListenerIdle(1));

	// The lock is B's now, and the end of the write under it notifies B.
	EXPECT_EQ(pool.startChunkLock(noticeB, nullptr, kLockedChunk, chunkType, kServerB, 4, 0),
	          MasterJobPool::LockStart::kExisting);
	const uint64_t joined = pool.enforceChunkLock(kLockedChunk, chunkType, 4);
	ASSERT_NE(joined, 0U);
	pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_STATUS_OK, joined);
	ASSERT_TRUE(deliverCompletions(pool, descriptors[0], 0));
	EXPECT_EQ(noticesOfB, 1U);
	EXPECT_EQ(noticesOfA, 0U);
	EXPECT_TRUE(pool.isListenerIdle(0));
}

TEST(ChunkLockOwnershipTest, SessionJoinsOnlyALockAtItsVersionAndEndsOnlyThatLock) {
	MasterJobPool pool("lock-session", 1, 10);
	const std::vector<int> descriptors{pool.allocateListener(0), pool.allocateListener(1)};
	pool.enableIdentityMode();
	const auto chunkType = slice_traits::standard::ChunkPartType();
	uint32_t noticesOfB = 0;
	const JobPool::JobCallback noticeB = [&](uint8_t, void *) { ++noticesOfB; };

	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 3, 1),
	          MasterJobPool::LockStart::kInstalled);
	EXPECT_EQ(pool.enforceChunkLock(kLockedChunk, chunkType, 2), 0U);
	const uint64_t joinedA = pool.enforceChunkLock(kLockedChunk, chunkType, 3);
	ASSERT_NE(joinedA, 0U);

	// B's newer lock replaces A's: the session that joined A's lock cannot end B's.
	ASSERT_EQ(pool.startChunkLock(noticeB, nullptr, kLockedChunk, chunkType, kServerB, 4, 0),
	          MasterJobPool::LockStart::kInstalled);
	pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_STATUS_OK, joinedA);
	EXPECT_FALSE(pool.isListenerIdle(0));

	const uint64_t joinedB = pool.enforceChunkLock(kLockedChunk, chunkType, 4);
	ASSERT_NE(joinedB, 0U);
	EXPECT_NE(joinedB, joinedA);
	pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_STATUS_OK, joinedB);
	ASSERT_TRUE(deliverCompletions(pool, descriptors[0], 0));
	EXPECT_EQ(noticesOfB, 1U);
	EXPECT_TRUE(pool.isListenerIdle(0));
}

TEST(ChunkLockOwnershipTest, ReservationHoldsRequestsBackUntilTheOpenSettles) {
	// No worker runs: a request let through stays queued, one held back by a lock is not queued.
	MasterJobPool pool("lock-reservation", 0, 10);
	ASSERT_GE(pool.allocateListener(0), 0);
	pool.enableIdentityMode();
	const auto chunkType = slice_traits::standard::ChunkPartType();
	const auto request = [&] {
		pool.addJobIfNotLocked(
		    {kLockedChunk, chunkType}, JobPool::ChunkOperation::ChangeVersion, {}, nullptr,
		    []() -> uint8_t { return SAUNAFS_STATUS_OK; }, 0);
	};

	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 3, 0),
	          MasterJobPool::LockStart::kInstalled);
	EXPECT_EQ(pool.reserveChunkLock(kLockedChunk, chunkType, 2), 0U);

	// Two sessions at the lock's version: a request waits until both opens found the part at
	// another version.
	const uint64_t reserved = pool.reserveChunkLock(kLockedChunk, chunkType, 3);
	ASSERT_NE(reserved, 0U);
	ASSERT_EQ(pool.reserveChunkLock(kLockedChunk, chunkType, 3), reserved);
	request();
	pool.releaseChunkLockReservation(kLockedChunk, chunkType, reserved);
	EXPECT_EQ(pool.getJobCount(), 0U);
	pool.releaseChunkLockReservation(kLockedChunk, chunkType, reserved);
	EXPECT_EQ(pool.getJobCount(), 1U);

	// A session whose open joined the lock holds requests back until its end.
	ASSERT_EQ(pool.reserveChunkLock(kLockedChunk, chunkType, 3), reserved);
	ASSERT_EQ(pool.enforceChunkLock(kLockedChunk, chunkType, 3), reserved);
	pool.releaseChunkLockReservation(kLockedChunk, chunkType, reserved);
	request();
	EXPECT_EQ(pool.getJobCount(), 1U);
	pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_STATUS_OK, reserved);
	EXPECT_EQ(pool.getJobCount(), 2U);

	// The reservation of a lock replaced meanwhile releases nothing of the new lock.
	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 3, 0),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t replaced = pool.reserveChunkLock(kLockedChunk, chunkType, 3);
	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerB, 4, 0),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t current = pool.reserveChunkLock(kLockedChunk, chunkType, 4);
	ASSERT_NE(current, 0U);
	request();
	pool.releaseChunkLockReservation(kLockedChunk, chunkType, replaced);
	EXPECT_EQ(pool.getJobCount(), 2U);
	pool.releaseChunkLockReservation(kLockedChunk, chunkType, current);
	EXPECT_EQ(pool.getJobCount(), 3U);
}

TEST(ChunkLockOwnershipTest, OnlyTheInstallingServerUnlocks) {
	MasterJobPool pool("lock-unlock", 1, 10);
	ASSERT_GE(pool.allocateListener(0), 0);
	pool.enableIdentityMode();
	const auto chunkType = slice_traits::standard::ChunkPartType();

	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 3, 0),
	          MasterJobPool::LockStart::kInstalled);
	pool.eraseChunkLock(kLockedChunk, chunkType, kServerB);
	EXPECT_FALSE(pool.isListenerIdle(0));
	pool.eraseChunkLock(kLockedChunk, chunkType, kServerA);
	EXPECT_TRUE(pool.isListenerIdle(0));
}

// A client whose grant ended before it opened the part never opens it: its metadata server asks for
// the lock's release, which happens only if no session joined the lock or is opening it.
TEST(ChunkLockOwnershipTest, AnUnusedLockIsReleasedAndALaterOpenFindsNoLock) {
	MasterJobPool pool("lock-unused", 1, 10);
	ASSERT_GE(pool.allocateListener(0), 0);
	pool.enableIdentityMode();
	const auto chunkType = slice_traits::ec::ChunkPartType(2, 1, 0);

	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 3, 0),
	          MasterJobPool::LockStart::kInstalled);
	EXPECT_EQ(pool.releaseUnusedChunkLock(kLockedChunk, chunkType, kServerA, 0),
	          UnusedChunkLockRelease::kReleased);
	EXPECT_TRUE(pool.isListenerIdle(0));

	// The late open of the client that left joins nothing, as after any lock's end.
	EXPECT_EQ(pool.reserveChunkLock(kLockedChunk, chunkType, 3), 0U);
	EXPECT_EQ(pool.releaseUnusedChunkLock(kLockedChunk, chunkType, kServerA, 0),
	          UnusedChunkLockRelease::kAbsent);
}

// Acknowledged data may still be flushing under a lock a session holds: such a lock stays until
// the session's own end, which removes it.
TEST(ChunkLockOwnershipTest, ALockAnOpenOrASessionHoldsIsNotReleased) {
	MasterJobPool pool("lock-busy", 1, 10);
	ASSERT_GE(pool.allocateListener(0), 0);
	pool.enableIdentityMode();
	const auto chunkType = slice_traits::ec::ChunkPartType(2, 1, 0);
	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 3, 0),
	          MasterJobPool::LockStart::kInstalled);

	// An open counted at write init, before its disk open ran.
	const uint64_t reserved = pool.reserveChunkLock(kLockedChunk, chunkType, 3);
	ASSERT_NE(reserved, 0U);
	EXPECT_EQ(pool.releaseUnusedChunkLock(kLockedChunk, chunkType, kServerA, 0),
	          UnusedChunkLockRelease::kBusy);

	// Once the open joined the lock and dropped its reservation, the session alone keeps it.
	ASSERT_EQ(pool.enforceChunkLock(kLockedChunk, chunkType, 3), reserved);
	pool.releaseChunkLockReservation(kLockedChunk, chunkType, reserved);
	EXPECT_EQ(pool.releaseUnusedChunkLock(kLockedChunk, chunkType, kServerA, 0),
	          UnusedChunkLockRelease::kBusy);

	pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_STATUS_OK, reserved);
	EXPECT_EQ(pool.releaseUnusedChunkLock(kLockedChunk, chunkType, kServerA, 0),
	          UnusedChunkLockRelease::kAbsent);
}

// With several metadata servers a lock names the one that installed it, and only that one can ask
// for its release.
TEST(ChunkLockOwnershipTest, AnotherServersLockIsNotReleased) {
	MasterJobPool pool("lock-other-owner", 1, 10);
	ASSERT_GE(pool.allocateListener(0), 0);
	pool.enableIdentityMode();
	const auto chunkType = slice_traits::ec::ChunkPartType(2, 1, 0);

	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerB, 4, 0),
	          MasterJobPool::LockStart::kInstalled);
	EXPECT_EQ(pool.releaseUnusedChunkLock(kLockedChunk, chunkType, kServerA, 0),
	          UnusedChunkLockRelease::kOtherOwner);
	EXPECT_NE(pool.reserveChunkLock(kLockedChunk, chunkType, 4), 0U);
}

// Without identity mode (one metadata server, as with Master) a lock keeps the version it was taken
// at while the part's version moves, and a session joins it anyway: the lock is judged by its use,
// never by its version.
TEST(ChunkLockOwnershipTest, WithoutIdentityModeALockAtAnOlderVersionIsJudgedByItsUse) {
	MasterJobPool pool("lock-legacy-unused", 1, 10);
	ASSERT_GE(pool.allocateListener(0), 0);
	const auto chunkType = slice_traits::ec::ChunkPartType(2, 1, 0);

	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, 0, 0, 0),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t joined = pool.enforceChunkLock(kLockedChunk, chunkType, 4);
	ASSERT_NE(joined, 0U);
	EXPECT_EQ(pool.releaseUnusedChunkLock(kLockedChunk, chunkType, 0, 0),
	          UnusedChunkLockRelease::kBusy);
	pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_STATUS_OK, joined);
	EXPECT_EQ(pool.releaseUnusedChunkLock(kLockedChunk, chunkType, 0, 0),
	          UnusedChunkLockRelease::kAbsent);

	// A lock no session joined goes, whatever its version
	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, 0, 0, 0),
	          MasterJobPool::LockStart::kInstalled);
	EXPECT_EQ(pool.releaseUnusedChunkLock(kLockedChunk, chunkType, 0, 0),
	          UnusedChunkLockRelease::kReleased);
}

// The metadata server takes an Absent answer for an OK write end, so the notice of a lock that just
// ended with its session, a failed one included, must reach it before that answer does.
TEST(ChunkLockOwnershipTest, AnAbsentAnswerComesAfterTheNoticeOfTheSessionThatEndedTheLock) {
	MasterJobPool pool("lock-notice-first", 1, 10);
	ASSERT_GE(pool.allocateListener(0), 0);
	const auto chunkType = slice_traits::ec::ChunkPartType(2, 1, 0);
	std::optional<uint8_t> notice;
	ASSERT_EQ(pool.startChunkLock([&notice](uint8_t status, void *) { notice = status; }, nullptr,
	                              kLockedChunk, chunkType, 0, 0, 0),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t joined = pool.enforceChunkLock(kLockedChunk, chunkType, 0);
	ASSERT_NE(joined, 0U);

	// The session's flush failed; its notice waits in the connection's queue.
	pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_ERROR_IO, joined);
	ASSERT_FALSE(notice.has_value());

	EXPECT_EQ(pool.releaseUnusedChunkLock(kLockedChunk, chunkType, 0, 0),
	          UnusedChunkLockRelease::kAbsent);
	EXPECT_EQ(notice, SAUNAFS_ERROR_IO);
}

// Server A's write session failed, so A's notice waits on A's connection; server B then locked the
// part. A's release request finds B's lock: that answer comes after A's notice, or A would take it
// for an OK end of the failed write.
TEST(ChunkLockOwnershipTest, AnotherServersLockIsAnsweredAfterTheAskersPendingNotice) {
	MasterJobPool pool("lock-other-owner-notice", 1, 10);
	ASSERT_GE(pool.allocateListener(0), 0);
	ASSERT_GE(pool.allocateListener(1), 0);
	pool.enableIdentityMode();
	const auto chunkType = slice_traits::ec::ChunkPartType(2, 1, 0);
	std::optional<uint8_t> noticeOfA;
	ASSERT_EQ(pool.startChunkLock([&noticeOfA](uint8_t status, void *) { noticeOfA = status; },
	                              nullptr, kLockedChunk, chunkType, kServerA, 3, 0),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t joined = pool.enforceChunkLock(kLockedChunk, chunkType, 3);
	ASSERT_NE(joined, 0U);

	// A's session failed; then B locked the part.
	pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_ERROR_IO, joined);
	ASSERT_FALSE(noticeOfA.has_value());
	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerB, 4, 1),
	          MasterJobPool::LockStart::kInstalled);

	EXPECT_EQ(pool.releaseUnusedChunkLock(kLockedChunk, chunkType, kServerA, 0),
	          UnusedChunkLockRelease::kOtherOwner);
	EXPECT_EQ(noticeOfA, SAUNAFS_ERROR_IO);
	EXPECT_NE(pool.reserveChunkLock(kLockedChunk, chunkType, 4), 0U);
}

// A lock whose connection closed moves to the stable listener, whose callback handles its notice on
// the chunkserver. Draining the old listener before an Absent answer loses nothing: the failed end
// still reaches the stable listener's callback.
TEST(ChunkLockOwnershipTest, ADetachedLockKeepsItsNoticeWhenItsOldListenerIsDrained) {
	MasterJobPool pool("lock-detached-notice", 1, 10);
	ASSERT_GE(pool.allocateListener(0), 0);
	ASSERT_GE(pool.allocateListener(1), 0);
	const auto chunkType = slice_traits::ec::ChunkPartType(2, 1, 0);
	std::optional<uint8_t> notice;
	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, 0, 0, 1),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t joined = pool.enforceChunkLock(kLockedChunk, chunkType, 0);
	ASSERT_NE(joined, 0U);
	pool.detachLockJobs(
	    [&notice](ChunkWithType, uint32_t) {
		    return [&notice](uint8_t status, void *) { notice = status; };
	    },
	    1, 0);

	pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_ERROR_IO, joined);
	EXPECT_EQ(pool.releaseUnusedChunkLock(kLockedChunk, chunkType, 0, 1),
	          UnusedChunkLockRelease::kAbsent);
	EXPECT_FALSE(notice.has_value());

	pool.processCompletedJobs(0);
	EXPECT_EQ(notice, SAUNAFS_ERROR_IO);
}

// Until a connection learns which metadata server it reached, a request on it cannot be told from
// another server's: no lock is released for it.
TEST(ChunkLockOwnershipTest, AMetadataServerNotIdentifiedYetReleasesNoLock) {
	MasterJobPool pool("lock-unidentified", 1, 10);
	ASSERT_GE(pool.allocateListener(0), 0);
	pool.enableIdentityMode();
	const auto chunkType = slice_traits::ec::ChunkPartType(2, 1, 0);
	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 3, 0),
	          MasterJobPool::LockStart::kInstalled);

	EXPECT_EQ(pool.releaseUnusedChunkLock(kLockedChunk, chunkType, 0, 0),
	          UnusedChunkLockRelease::kBusy);
	EXPECT_NE(pool.reserveChunkLock(kLockedChunk, chunkType, 3), 0U);
}

TEST(ChunkLockOwnershipTest, LockFollowsOnlyItsOwnersVersionChange) {
	MasterJobPool pool("lock-version", 1, 10);
	ASSERT_GE(pool.allocateListener(0), 0);
	pool.enableIdentityMode();
	const auto chunkType = slice_traits::standard::ChunkPartType();

	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 3, 0),
	          MasterJobPool::LockStart::kInstalled);
	pool.followChunkLockVersion(kLockedChunk, chunkType, kServerA, 4);
	pool.followChunkLockVersion(kLockedChunk, chunkType, kServerB, 9);
	EXPECT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerB, 4, 0),
	          MasterJobPool::LockStart::kRefused);
	EXPECT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerB, 5, 0),
	          MasterJobPool::LockStart::kInstalled);
}

TEST(ChunkLockOwnershipTest, DetachedLockKeepsItsOwner) {
	MasterJobPool pool("lock-detach", 1, 10);
	const std::vector<int> descriptors{pool.allocateListener(0), pool.allocateListener(1)};
	pool.enableIdentityMode();
	const auto chunkType = slice_traits::standard::ChunkPartType();
	uint32_t noticesOfA = 0;

	// A's connection retires and its lock moves to listener 0, which B's connection may share.
	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 3, 1),
	          MasterJobPool::LockStart::kInstalled);
	pool.detachLockJobs(
	    [&](ChunkWithType, uint32_t) { return [&](uint8_t, void *) { ++noticesOfA; }; }, 1, 0);

	EXPECT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerB, 3, 0),
	          MasterJobPool::LockStart::kRefused);
	EXPECT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerB, 4, 0),
	          MasterJobPool::LockStart::kInstalled);
	pool.eraseChunkLock(kLockedChunk, chunkType, kServerB);
	EXPECT_TRUE(pool.isListenerIdle(0));
	EXPECT_EQ(noticesOfA, 0U);
}

TEST(ChunkLockOwnershipTest, LockOfAClosedConnectionIsNotInstalled) {
	MasterJobPool pool("lock-closed", 1, 10);
	const std::vector<int> descriptors{pool.allocateListener(0), pool.allocateListener(1)};
	pool.enableIdentityMode();
	const auto chunkType = slice_traits::standard::ChunkPartType();
	const auto offline = [](ChunkWithType, uint32_t) { return [](uint8_t, void *) {}; };

	// The connection closes while its lock job still waits for the part: the job's late
	// installation leaves no lock with the closed connection's callback.
	uint32_t requested = pool.lockConnectionEpoch(1);
	pool.changeLockJobsCallback(offline, 1);
	EXPECT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 3, 1, requested),
	          MasterJobPool::LockStart::kRefused);
	EXPECT_TRUE(pool.isListenerIdle(1));

	// So does one whose connection retired, its slot to be reused.
	requested = pool.lockConnectionEpoch(1);
	pool.detachLockJobs(offline, 1, 0);
	EXPECT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 3, 1, requested),
	          MasterJobPool::LockStart::kRefused);
	EXPECT_TRUE(pool.isListenerIdle(1));

	// A lock requested on the listener's next connection is installed.
	requested = pool.lockConnectionEpoch(1);
	EXPECT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 3, 1, requested),
	          MasterJobPool::LockStart::kInstalled);
	EXPECT_FALSE(pool.isListenerIdle(1));
}

TEST(ChunkLockOwnershipTest, WithoutIdentityModeEveryLockBehavesAsUnderMaster) {
	MasterJobPool pool("lock-legacy", 1, 10);
	ASSERT_GE(pool.allocateListener(0), 0);
	const auto chunkType = slice_traits::standard::ChunkPartType();

	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, 0, 0, 0),
	          MasterJobPool::LockStart::kInstalled);
	EXPECT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerB, 4, 0),
	          MasterJobPool::LockStart::kExisting);
	pool.followChunkLockVersion(kLockedChunk, chunkType, 0, 4);
	pool.eraseChunkLock(kLockedChunk, chunkType, kServerB);
	EXPECT_TRUE(pool.isListenerIdle(0));
}

TEST(ChunkLockOwnershipTest, LockLeftByAClosedConnectionReportsToTheNextOne) {
	MasterJobPool pool("lock-orphan", 1, 10);
	const std::vector<int> descriptors{pool.allocateListener(0)};
	const auto chunkType = slice_traits::standard::ChunkPartType();
	uint32_t noticesOffline = 0;
	uint32_t noticesOfNext = 0;
	uint32_t deferredRuns = 0;
	const auto offline = [&](ChunkWithType, uint32_t) {
		return [&](uint8_t, void *) { ++noticesOffline; };
	};
	const JobPool::JobCallback noticeOfNext = [&](uint8_t, void *) { ++noticesOfNext; };

	// Master's lock, with a write session under it and a command deferred behind it, loses its
	// connection: the lock stays, reporting to nobody.
	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, 0, 0, 0),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t joined = pool.enforceChunkLock(kLockedChunk, chunkType, 0);
	ASSERT_NE(joined, 0U);
	pool.addJobIfNotLocked(
	    {kLockedChunk, chunkType}, JobPool::ChunkOperation::ChangeVersion,
	    [&](uint8_t, void *) { ++deferredRuns; }, nullptr,
	    []() -> uint8_t { return SAUNAFS_STATUS_OK; }, 0);
	pool.changeLockJobsCallback(offline, 0);

	// The next master's lock of the part adopts it instead of passing for a retransmission: the
	// write session and the deferred command stay, and only a repeated request is one.
	EXPECT_EQ(pool.startChunkLock(noticeOfNext, nullptr, kLockedChunk, chunkType, 0, 0, 0),
	          MasterJobPool::LockStart::kInstalled);
	EXPECT_EQ(pool.startChunkLock(noticeOfNext, nullptr, kLockedChunk, chunkType, 0, 0, 0),
	          MasterJobPool::LockStart::kExisting);
	EXPECT_EQ(pool.enforceChunkLock(kLockedChunk, chunkType, 0), joined);
	EXPECT_EQ(deferredRuns, 0U);

	// The end of the write under it notifies the next master, not the closed connection, and
	// releases the deferred command.
	pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_STATUS_OK, joined);
	for (int attempt = 0; attempt < 10 && (noticesOfNext == 0 || deferredRuns == 0); ++attempt) {
		deliverCompletions(pool, descriptors[0], 0);
	}
	EXPECT_EQ(noticesOfNext, 1U);
	EXPECT_EQ(noticesOffline, 0U);
	EXPECT_EQ(deferredRuns, 1U);
	EXPECT_TRUE(pool.isListenerIdle(0));
}

TEST(ChunkLockOwnershipTest, WriteErrorUnderAnAdoptedLockReachesTheNextConnection) {
	MasterJobPool pool("lock-orphan-error", 1, 10);
	const std::vector<int> descriptors{pool.allocateListener(0)};
	const auto chunkType = slice_traits::standard::ChunkPartType();
	uint32_t noticesOffline = 0;
	std::vector<uint8_t> statusesOfNext;
	const auto offline = [&](ChunkWithType, uint32_t) {
		return [&](uint8_t, void *) { ++noticesOffline; };
	};
	const JobPool::JobCallback noticeOfNext = [&](uint8_t status, void *) {
		statusesOfNext.push_back(status);
	};

	// A write session under Master's lock loses its connection; the next master adopts the lock.
	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, 0, 0, 0),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t joined = pool.enforceChunkLock(kLockedChunk, chunkType, 0);
	ASSERT_NE(joined, 0U);
	pool.changeLockJobsCallback(offline, 0);
	ASSERT_EQ(pool.startChunkLock(noticeOfNext, nullptr, kLockedChunk, chunkType, 0, 0, 0),
	          MasterJobPool::LockStart::kInstalled);

	// The write fails: the next master, which marks the part as being written, hears the error
	// itself, as it is, once; the closed connection's damaged-part cleanup no longer stands in.
	pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_ERROR_IO, joined);
	ASSERT_TRUE(deliverCompletions(pool, descriptors[0], 0));
	EXPECT_EQ(statusesOfNext, std::vector<uint8_t>{SAUNAFS_ERROR_IO});
	EXPECT_EQ(noticesOffline, 0U);
	EXPECT_TRUE(pool.isListenerIdle(0));
}

/// Adoption races the end of the write under the lock and the closing of its connection, as it
/// does on a chunkserver, where a versioned lock is installed by a pool worker while a network
/// worker ends the session and the main thread closes connections. Whichever order the threads
/// take, the end of the write is reported exactly once, to a live connection or to the closed
/// one's callback, and nothing stays behind. Run under ThreadSanitizer to check the locking.
TEST(ChunkLockOwnershipTest, AdoptionRacesWriteEndAndConnectionClosure) {
	MasterJobPool pool("lock-adopt-race", 2, 10);
	const std::vector<int> descriptors{pool.allocateListener(0), pool.allocateListener(1)};
	pool.enableIdentityMode();
	const auto chunkType = slice_traits::standard::ChunkPartType();
	std::atomic<uint32_t> noticesOfA{0};
	std::atomic<uint32_t> noticesOffline{0};
	const JobPool::JobCallback noticeA = [&](uint8_t, void *) { ++noticesOfA; };
	const auto offline = [&](ChunkWithType, uint32_t) {
		return [&](uint8_t, void *) { ++noticesOffline; };
	};
	const auto drainUntil = [&](auto done) {
		for (int attempt = 0; attempt < 50 && !done(); ++attempt) {
			pollfd ready{descriptors[1], POLLIN, 0};
			if (poll(&ready, 1, 20) == 1) { pool.processCompletedJobs(1); }
		}
		return done();
	};

	constexpr uint32_t kRounds = 256;
	uint32_t adoptions = 0;
	for (uint32_t round = 0; round < kRounds; ++round) {
		ASSERT_EQ(pool.startChunkLock(noticeA, nullptr, kLockedChunk, chunkType, kServerA, 3, 1),
		          MasterJobPool::LockStart::kInstalled);
		const uint64_t joined = pool.enforceChunkLock(kLockedChunk, chunkType, 3);
		ASSERT_NE(joined, 0U);

		// A's connection closes and A locks the part again on its next connection, while the
		// write under the lock ends; the second lock either adopts it or is a new lock. Ending
		// is the cheaper step, so each thread starts with its own small offset, spread over
		// the rounds, for both orders to happen.
		std::latch start{2};
		const auto offset = [](uint32_t steps) { return std::chrono::microseconds(10 * steps); };
		std::thread reconnect([&] {
			start.arrive_and_wait();
			std::this_thread::sleep_for(offset((round / 8) % 8));
			pool.changeLockJobsCallback(offline, 1);
			EXPECT_EQ(
			    pool.startChunkLock(noticeA, nullptr, kLockedChunk, chunkType, kServerA, 3, 1),
			    MasterJobPool::LockStart::kInstalled);
		});
		std::thread writer([&] {
			start.arrive_and_wait();
			std::this_thread::sleep_for(offset(round % 8));
			pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_STATUS_OK, joined);
		});
		reconnect.join();
		writer.join();

		// One notice per write end, whichever callback was current when it ended
		ASSERT_TRUE(drainUntil([&] { return noticesOfA + noticesOffline == round + 1; }))
		    << "round " << round;

		// A new lock installed after the end is A's and idle, and is erased here; an adopted
		// one ended with the write and left nothing. Either way the part is free again.
		const uint64_t leftover = pool.reserveChunkLock(kLockedChunk, chunkType, 3);
		if (leftover == 0) {
			++adoptions;
		} else {
			pool.releaseChunkLockReservation(kLockedChunk, chunkType, leftover);
			pool.eraseChunkLock(kLockedChunk, chunkType, kServerA);
		}
		ASSERT_TRUE(pool.isListenerIdle(1)) << "round " << round;
	}
	EXPECT_EQ(noticesOfA + noticesOffline, kRounds);
	EXPECT_TRUE(pool.isListenerIdle(0));
	// How the race went, for the record: neither order is required, both are expected to show
	RecordProperty("adoptions", adoptions);
	RecordProperty("fresh_installs", kRounds - adoptions);
}

/// After a restart or a failover, Master's first write start on a chunk raises its version along
/// with the lock. A write session that joined the dead master's lock may still be flushing; the
/// version change waits behind it, so the next master's lock is a new one, installed once that
/// session ended, and never a share of the orphaned lock.
TEST(ChunkLockOwnershipTest, NextMastersVersionChangeWaitsForTheSessionUnderAnOrphanedLock) {
	MasterJobPool pool("lock-orphan-session", 1, 10);
	const std::vector<int> descriptors{pool.allocateListener(0)};
	const auto chunkType = slice_traits::standard::ChunkPartType();
	uint32_t noticesOffline = 0;
	uint32_t noticesOfNext = 0;
	uint32_t versionChanges = 0;
	const auto offline = [&](ChunkWithType, uint32_t) {
		return [&](uint8_t, void *) { ++noticesOffline; };
	};
	const JobPool::JobCallback noticeOfNext = [&](uint8_t, void *) { ++noticesOfNext; };
	const auto drain = [&](auto done) {
		for (int attempt = 0; attempt < 10 && !done(); ++attempt) {
			deliverCompletions(pool, descriptors[0], 0);
		}
	};

	// Write A joined the first master's lock, and the master's connection closed.
	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, 0, 0, 0),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t sessionA = pool.enforceChunkLock(kLockedChunk, chunkType, 0);
	ASSERT_NE(sessionA, 0U);
	pool.changeLockJobsCallback(offline, 0);

	// The next master's version change, sent with its lock, waits while A's session is open.
	pool.addJobIfNotLocked(
	    {kLockedChunk, chunkType}, JobPool::ChunkOperation::ChangeVersion,
	    [&](uint8_t, void *) { ++versionChanges; }, nullptr,
	    []() -> uint8_t { return SAUNAFS_STATUS_OK; }, 0);
	pool.processCompletedJobs(0);
	EXPECT_EQ(versionChanges, 0U);

	// A's end goes to the closed connection and lets the version change go ahead.
	pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_STATUS_OK, sessionA);
	drain([&] { return noticesOffline == 1 && versionChanges == 1; });
	EXPECT_EQ(noticesOffline, 1U);
	EXPECT_EQ(versionChanges, 1U);
	EXPECT_EQ(noticesOfNext, 0U);

	// The lock installed after the version change is a new one: write B's session gets another
	// identity, and its end reaches the next master.
	ASSERT_EQ(pool.startChunkLock(noticeOfNext, nullptr, kLockedChunk, chunkType, 0, 0, 0),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t sessionB = pool.enforceChunkLock(kLockedChunk, chunkType, 0);
	ASSERT_NE(sessionB, 0U);
	EXPECT_NE(sessionB, sessionA);
	pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_STATUS_OK, sessionB);
	drain([&] { return noticesOfNext == 1; });
	EXPECT_EQ(noticesOfNext, 1U);
	EXPECT_EQ(noticesOffline, 1U);
	EXPECT_TRUE(pool.isListenerIdle(0));
}

/// Two write sessions on one part share its single lock entry, with or without a master
/// restart in between: the first end releases the lock and is the only one reported, so the
/// metadata server takes the part for idle while the second session still writes. This pins
/// down that known limit of the entry-per-part design and shows that adopting an orphaned lock
/// keeps it where it was, neither wider nor narrower.
TEST(ChunkLockOwnershipTest, TwoSessionsOnOnePartShareTheLockAndOnlyTheFirstEndIsReported) {
	for (const bool masterRestarts : {false, true}) {
		SCOPED_TRACE(masterRestarts ? "the master restarts between the sessions"
		                            : "the sessions run under the same master");
		MasterJobPool pool("lock-two-sessions", 1, 10);
		const std::vector<int> descriptors{pool.allocateListener(0)};
		const auto chunkType = slice_traits::standard::ChunkPartType();
		uint32_t noticesOfFirst = 0;
		uint32_t noticesOfNext = 0;
		uint32_t noticesOffline = 0;
		uint32_t deferredRuns = 0;
		uint32_t lateRuns = 0;
		const JobPool::JobCallback noticeOfFirst = [&](uint8_t, void *) { ++noticesOfFirst; };
		const JobPool::JobCallback noticeOfNext = [&](uint8_t, void *) { ++noticesOfNext; };
		const auto offline = [&](ChunkWithType, uint32_t) {
			return [&](uint8_t, void *) { ++noticesOffline; };
		};
		const auto addMasterJob = [&](uint32_t &runs) {
			pool.addJobIfNotLocked(
			    {kLockedChunk, chunkType}, JobPool::ChunkOperation::ChangeVersion,
			    [&runs](uint8_t, void *) { ++runs; }, nullptr,
			    []() -> uint8_t { return SAUNAFS_STATUS_OK; }, 0);
		};
		const auto drain = [&](auto reported) {
			for (int attempt = 0; attempt < 10 && !reported(); ++attempt) {
				deliverCompletions(pool, descriptors[0], 0);
			}
		};

		// Session A joins the master's lock.
		ASSERT_EQ(pool.startChunkLock(noticeOfFirst, nullptr, kLockedChunk, chunkType, 0, 0, 0),
		          MasterJobPool::LockStart::kInstalled);
		const uint64_t joinedA = pool.enforceChunkLock(kLockedChunk, chunkType, 0);
		ASSERT_NE(joinedA, 0U);

		// Under one master the part stays marked as being written, so no second lock is sent;
		// after a restart the next master locks the part again and adopts the orphaned entry.
		if (masterRestarts) {
			pool.changeLockJobsCallback(offline, 0);
			ASSERT_EQ(
			    pool.startChunkLock(noticeOfNext, nullptr, kLockedChunk, chunkType, 0, 0, 0),
			    MasterJobPool::LockStart::kInstalled);
		}

		// Session B on the same part joins the very same lock: the entry cannot tell them apart.
		const uint64_t joinedB = pool.enforceChunkLock(kLockedChunk, chunkType, 0);
		EXPECT_EQ(joinedB, joinedA);
		addMasterJob(deferredRuns);
		EXPECT_EQ(deferredRuns, 0U);

		// A's end releases the lock while B still writes: the deferred job runs, the end is
		// reported to the current master, and a job received from now on is not held back.
		pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_STATUS_OK, joinedA);
		drain([&] { return deferredRuns == 1 && noticesOfFirst + noticesOfNext == 1; });
		EXPECT_EQ(deferredRuns, 1U);
		EXPECT_EQ(noticesOfFirst, masterRestarts ? 0U : 1U);
		EXPECT_EQ(noticesOfNext, masterRestarts ? 1U : 0U);
		EXPECT_EQ(noticesOffline, 0U);
		addMasterJob(lateRuns);
		drain([&] { return lateRuns == 1; });
		EXPECT_EQ(lateRuns, 1U);

		// B's end finds no lock to end: nothing more is reported.
		pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_STATUS_OK, joinedB);
		EXPECT_TRUE(pool.isListenerIdle(0));
		EXPECT_EQ(noticesOfFirst + noticesOfNext + noticesOffline, 1U);
	}
}

TEST(ChunkLockOwnershipTest, DetachedLockIsAdoptedByItsOwnersNextConnection) {
	MasterJobPool pool("lock-adopt", 1, 10);
	const std::vector<int> descriptors{pool.allocateListener(0), pool.allocateListener(1),
	                                   pool.allocateListener(2)};
	pool.enableIdentityMode();
	const auto chunkType = slice_traits::standard::ChunkPartType();
	uint32_t noticesOffline = 0;
	uint32_t noticesOfA = 0;
	const auto offline = [&](ChunkWithType, uint32_t) {
		return [&](uint8_t, void *) { ++noticesOffline; };
	};
	const JobPool::JobCallback noticeA = [&](uint8_t, void *) { ++noticesOfA; };

	// A's lock with a write session under it; A's connection retires, the lock moving to
	// listener 0.
	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 3, 1),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t joined = pool.enforceChunkLock(kLockedChunk, chunkType, 3);
	ASSERT_NE(joined, 0U);
	pool.detachLockJobs(offline, 1, 0);

	// A's next connection, in another slot, adopts its lock, which still judges B's request.
	EXPECT_EQ(pool.startChunkLock(noticeA, nullptr, kLockedChunk, chunkType, kServerA, 3, 2),
	          MasterJobPool::LockStart::kInstalled);
	EXPECT_TRUE(pool.isListenerIdle(0));
	EXPECT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerB, 3, 0),
	          MasterJobPool::LockStart::kRefused);

	// The session that joined the lock still ends it, and A hears of it on its new connection.
	pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_STATUS_OK, joined);
	ASSERT_TRUE(deliverCompletions(pool, descriptors[2], 2));
	EXPECT_EQ(noticesOfA, 1U);
	EXPECT_EQ(noticesOffline, 0U);
	EXPECT_TRUE(pool.isListenerIdle(2));
}

TEST(ChunkLockOwnershipTest, AdoptionNeverTakesTheLockBackToAnOlderVersion) {
	MasterJobPool pool("lock-adopt-version", 1, 10);
	const std::vector<int> descriptors{pool.allocateListener(0), pool.allocateListener(1)};
	pool.enableIdentityMode();
	const auto chunkType = slice_traits::standard::ChunkPartType();
	const auto offline = [](ChunkWithType, uint32_t) { return [](uint8_t, void *) {}; };

	// A's lock at version 4 loses its connection, and A's next request names an older version.
	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 4, 1),
	          MasterJobPool::LockStart::kInstalled);
	pool.changeLockJobsCallback(offline, 1);
	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 3, 1),
	          MasterJobPool::LockStart::kInstalled);

	// The adopted lock stays at version 4: a session at that version joins it, one at 3 does not.
	EXPECT_EQ(pool.enforceChunkLock(kLockedChunk, chunkType, 3), 0U);
	const uint64_t joined = pool.enforceChunkLock(kLockedChunk, chunkType, 4);
	ASSERT_NE(joined, 0U);

	// A newer request after the next closure moves the lock forward, as the part moved.
	pool.changeLockJobsCallback(offline, 1);
	ASSERT_EQ(pool.startChunkLock({}, nullptr, kLockedChunk, chunkType, kServerA, 5, 1),
	          MasterJobPool::LockStart::kInstalled);
	EXPECT_EQ(pool.enforceChunkLock(kLockedChunk, chunkType, 4), 0U);
	EXPECT_EQ(pool.enforceChunkLock(kLockedChunk, chunkType, 5), joined);

	// The session that joined at version 4 still ends the lock.
	pool.endChunkLock(kLockedChunk, chunkType, SAUNAFS_STATUS_OK, joined);
	ASSERT_TRUE(deliverCompletions(pool, descriptors[1], 1));
	EXPECT_TRUE(pool.isListenerIdle(1));
}

namespace {

/// Drains both listeners' completions until every status in @p statuses was reported.
bool drainUntilReported(MasterJobPool &pool, std::vector<std::atomic<int> *> statuses) {
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (std::chrono::steady_clock::now() < deadline) {
		pool.processCompletedJobs(0);
		pool.processCompletedJobs(1);
		if (std::all_of(statuses.begin(), statuses.end(),
		                [](const auto *status) { return status->load() != -1; })) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return false;
}

JobPool::JobCallback recordStatus() {
	return
	    [](uint8_t status, void *extra) { static_cast<std::atomic<int> *>(extra)->store(status); };
}

}  // namespace

TEST(MaintenanceFenceTest, RefusesReplicateAndDeleteOfOtherConnectionsAtDequeue) {
	auto fence = std::make_shared<MaintenanceFence>();
	fence->enableTracking();
	MasterJobPool pool("fence-dequeue", 1, 10);
	pool.setMaintenanceFence(fence);
	ASSERT_GE(pool.allocateListener(1), 0);
	ASSERT_TRUE(fence->fence(1, fence->stamp(0)));
	std::atomic<int> otherDelete{-1};
	std::atomic<int> otherReplicate{-1};
	std::atomic<int> ownDelete{-1};
	std::atomic<int> otherCreate{-1};
	const auto noWork = []() -> uint8_t { return SAUNAFS_STATUS_OK; };

	pool.addJob(JobPool::ChunkOperation::Delete, recordStatus(), &otherDelete, noWork, 1);
	pool.addJob(JobPool::ChunkOperation::Replicate, recordStatus(), &otherReplicate, noWork, 1);
	pool.addJob(JobPool::ChunkOperation::Delete, recordStatus(), &ownDelete, noWork, 0);
	pool.addJob(JobPool::ChunkOperation::Create, recordStatus(), &otherCreate, noWork, 1);
	ASSERT_TRUE(
	    drainUntilReported(pool, {&otherDelete, &otherReplicate, &ownDelete, &otherCreate}));

	// Only the fenced kinds of another connection are refused; the pair's own and every other
	// kind run as before.
	EXPECT_EQ(otherDelete.load(), SAUNAFS_ERROR_NOTDONE);
	EXPECT_EQ(otherReplicate.load(), SAUNAFS_ERROR_NOTDONE);
	EXPECT_EQ(ownDelete.load(), SAUNAFS_STATUS_OK);
	EXPECT_EQ(otherCreate.load(), SAUNAFS_STATUS_OK);
}

TEST(MaintenanceFenceTest, ThisServersOwnDeleteIsNeverFenced) {
	auto fence = std::make_shared<MaintenanceFence>();
	fence->enableTracking();
	MasterJobPool pool("fence-own-work", 1, 10);
	pool.setMaintenanceFence(fence);
	ASSERT_GE(pool.allocateListener(1), 0);
	ASSERT_TRUE(fence->fence(1, fence->stamp(0)));
	std::atomic<int> cleanup{-1};
	std::atomic<int> maintenanceDelete{-1};
	std::promise<void> started;
	std::latch release{1};
	const auto noWork = []() -> uint8_t { return SAUNAFS_STATUS_OK; };

	// The cleanup of a failed write runs on another connection's listener while the pair holds
	// the fence, and holds no fence acknowledgement while it runs. A refused job never starts.
	pool.addJob(
	    JobPool::ChunkOperation::Delete, recordStatus(), &cleanup,
	    [&]() -> uint8_t {
		    started.set_value();
		    release.wait();
		    return SAUNAFS_STATUS_OK;
	    },
	    1, MaintenanceFence::kOwnWork);
	const bool ran =
	    started.get_future().wait_for(std::chrono::seconds(10)) == std::future_status::ready;
	EXPECT_TRUE(ran);
	if (ran) { EXPECT_FALSE(fence->othersRunning(fence->stamp(0))); }
	release.count_down();

	// A metadata server's delete on that listener is still refused.
	pool.addJob(JobPool::ChunkOperation::Delete, recordStatus(), &maintenanceDelete, noWork, 1);
	ASSERT_TRUE(drainUntilReported(pool, {&cleanup, &maintenanceDelete}));
	EXPECT_EQ(cleanup.load(), SAUNAFS_STATUS_OK);
	EXPECT_EQ(maintenanceDelete.load(), SAUNAFS_ERROR_NOTDONE);
}

TEST(MaintenanceFenceTest, LaterEpochOnTheSameSocketWaitsForAndRefusesTheOlderJobs) {
	auto fence = std::make_shared<MaintenanceFence>();
	fence->enableTracking();
	MasterJobPool pool("fence-reconnect", 1, 10);
	pool.setMaintenanceFence(fence);
	ASSERT_GE(pool.allocateListener(1), 0);
	const ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	constexpr uint64_t kChunk = 78;
	ASSERT_TRUE(fence->fence(1, fence->stamp(0)));
	std::atomic<int> olderDelete{-1};
	std::atomic<int> parkedDelete{-1};
	std::atomic<int> lockNotice{-1};
	std::latch started{1};
	std::latch release{1};
	const auto noWork = []() -> uint8_t { return SAUNAFS_STATUS_OK; };
	pool.addJob(
	    JobPool::ChunkOperation::Delete, recordStatus(), &olderDelete,
	    [&]() -> uint8_t {
		    started.count_down();
		    release.wait();
		    return SAUNAFS_STATUS_OK;
	    },
	    0);
	started.wait();
	EXPECT_FALSE(fence->othersRunning(fence->stamp(0)));
	// A second delete of the same claim waits behind a write lock.
	ASSERT_EQ(pool.startChunkLock(recordStatus(), &lockNotice, kChunk, chunkType, 1, 3, 0),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t lockIdentity = pool.enforceChunkLock(kChunk, chunkType, 3);
	ASSERT_NE(lockIdentity, 0U);
	pool.addJobIfNotLocked({kChunk, chunkType}, JobPool::ChunkOperation::Delete, recordStatus(),
	                       &parkedDelete, noWork, 0);

	// A later claim on the same socket: the running job of the earlier claim holds the ack, the
	// parked one is refused when the lock releases it, and a lower epoch is refused.
	ASSERT_TRUE(fence->fence(2, fence->stamp(0)));
	EXPECT_EQ(fence->pair(), std::make_optional(fence->stamp(0)));
	EXPECT_TRUE(fence->othersRunning(fence->stamp(0)));
	EXPECT_FALSE(fence->fence(1, fence->stamp(1)));
	pool.endChunkLock(kChunk, chunkType, SAUNAFS_STATUS_OK, lockIdentity);
	release.count_down();
	ASSERT_TRUE(drainUntilReported(pool, {&olderDelete, &parkedDelete, &lockNotice}));
	EXPECT_EQ(olderDelete.load(), SAUNAFS_STATUS_OK);
	EXPECT_EQ(parkedDelete.load(), SAUNAFS_ERROR_NOTDONE);
	EXPECT_FALSE(fence->othersRunning(fence->stamp(0)));

	// The same listener reconnects at the current epoch: its successor takes the pair.
	fence->connectionClosed(0);
	ASSERT_TRUE(fence->fence(2, fence->stamp(0)));
	EXPECT_EQ(fence->pair(), std::make_optional(fence->stamp(0)));
}

TEST(MaintenanceFenceTest, AParkedDeleteStaysRefusedAcrossClaimsOnTheSameSocket) {
	auto fence = std::make_shared<MaintenanceFence>();
	fence->enableTracking();
	MasterJobPool pool("fence-claims", 1, 10);
	pool.setMaintenanceFence(fence);
	ASSERT_GE(pool.allocateListener(1), 0);
	const ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	constexpr uint64_t kChunk = 79;
	std::atomic<int> lockNotice{-1};
	std::atomic<int> parkedDelete{-1};
	const auto noWork = []() -> uint8_t { return SAUNAFS_STATUS_OK; };

	// Listener 1 holds the claim and parks a delete behind a write lock.
	ASSERT_TRUE(fence->fence(1, fence->stamp(1)));
	ASSERT_EQ(pool.startChunkLock(recordStatus(), &lockNotice, kChunk, chunkType, 1, 3, 1),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t lockIdentity = pool.enforceChunkLock(kChunk, chunkType, 3);
	ASSERT_NE(lockIdentity, 0U);
	pool.addJobIfNotLocked({kChunk, chunkType}, JobPool::ChunkOperation::Delete, recordStatus(),
	                       &parkedDelete, noWork, 1);

	// Listener 0 takes the claim, then listener 1 takes it back on its still-open socket; the
	// delete parked under the first claim belongs to neither and is refused when released.
	ASSERT_TRUE(fence->fence(2, fence->stamp(0)));
	ASSERT_TRUE(fence->fence(3, fence->stamp(1)));
	pool.endChunkLock(kChunk, chunkType, SAUNAFS_STATUS_OK, lockIdentity);
	ASSERT_TRUE(drainUntilReported(pool, {&lockNotice, &parkedDelete}));
	EXPECT_EQ(parkedDelete.load(), SAUNAFS_ERROR_NOTDONE);
}

TEST(MaintenanceFenceTest, OneEpochAdmitsOneLiveConnection) {
	MaintenanceFence fence;
	// Epoch 0 is no fence: the jobs received before any fence carry it.
	EXPECT_FALSE(fence.fence(0, fence.stamp(0)));
	EXPECT_FALSE(fence.pair().has_value());
	ASSERT_TRUE(fence.fence(1, fence.stamp(0)));
	// The paired connection again: a repeat. Another live connection at the same epoch: refused,
	// or its jobs would come back after the paired one's ack.
	EXPECT_TRUE(fence.fence(1, fence.stamp(0)));
	EXPECT_FALSE(fence.fence(1, fence.stamp(1)));
	EXPECT_EQ(fence.pair(), std::make_optional(fence.stamp(0)));
	// The paired connection's successor on the same listener, once it closed: accepted.
	fence.connectionClosed(0);
	EXPECT_FALSE(fence.admits(fence.stamp(0)));
	EXPECT_TRUE(fence.fence(1, fence.stamp(0)));
	EXPECT_TRUE(fence.admits(fence.stamp(0)));
	EXPECT_FALSE(fence.fence(0, fence.stamp(0)));

	// The same server back on another listener after its paired connection closed: accepted, and
	// the closed connection's jobs stay refused.
	const auto closed = fence.stamp(0);
	fence.connectionClosed(0);
	EXPECT_TRUE(fence.fence(1, fence.stamp(1)));
	EXPECT_EQ(fence.pair(), std::make_optional(fence.stamp(1)));
	EXPECT_FALSE(fence.admits(closed));
}

TEST(MaintenanceFenceTest, ADeleteReleasedByAChunkLockKeepsTheStampItWasReceivedWith) {
	auto fence = std::make_shared<MaintenanceFence>();
	fence->enableTracking();
	MasterJobPool pool("fence-lock", 1, 10);
	pool.setMaintenanceFence(fence);
	ASSERT_GE(pool.allocateListener(1), 0);
	const ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	constexpr uint64_t kChunk = 77;
	std::atomic<int> lockNotice{-1};
	std::atomic<int> deferredDelete{-1};
	const auto noWork = []() -> uint8_t { return SAUNAFS_STATUS_OK; };

	// A delete received on listener 1 waits behind a write lock.
	ASSERT_EQ(pool.startChunkLock(recordStatus(), &lockNotice, kChunk, chunkType, 1, 3, 1),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t lockIdentity = pool.enforceChunkLock(kChunk, chunkType, 3);
	ASSERT_NE(lockIdentity, 0U);
	pool.addJobIfNotLocked({kChunk, chunkType}, JobPool::ChunkOperation::Delete, recordStatus(),
	                       &deferredDelete, noWork, 1);
	EXPECT_EQ(deferredDelete.load(), -1);

	// Listener 1 reconnects and takes the fence; the lock ends and releases the delete, which
	// still carries the stamp of the connection that sent it.
	fence->connectionClosed(1);
	ASSERT_TRUE(fence->fence(1, fence->stamp(1)));
	pool.endChunkLock(kChunk, chunkType, SAUNAFS_STATUS_OK, lockIdentity);
	ASSERT_TRUE(drainUntilReported(pool, {&lockNotice, &deferredDelete}));
	EXPECT_EQ(deferredDelete.load(), SAUNAFS_ERROR_NOTDONE);
}
