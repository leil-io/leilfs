/*
   Copyright 2026 Leil Storage OÜ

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

#include "common/platform.h"

#include <gtest/gtest.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <latch>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "chunkserver-common/cmr_disk.h"
#include "chunkserver-common/global_shared_resources.h"
#include "chunkserver-common/hdd_utils.h"
#include "chunkserver/bgjobs.h"
#include "chunkserver/hddspacemgr.h"
#include "chunkserver/master_connection.h"
#include "chunkserver/master_connection_test_fixture.h"
#include "chunkserver/masterconn.h"
#include "common/chunk_version_with_todel_flag.h"
#include "common/slice_traits.h"
#include "protocol/cstoma.h"
#include "protocol/matocs.h"
#include "unittests/mocks/module_mock.h"
#include "unittests/packet.h"

TEST(MasterConnectionTests, DropsReplyFromPreviousSocket) {
	MasterConn connection("localhost", "9420", "default", nullptr, nullptr);
	connection.setMode(ConnectionMode::CONNECTED);
	auto callback = MasterConn::sauJobFinished(&connection);
	auto *packet = new OutputPacket;
	cstoma::createChunk::serialize(packet->packet, 123, slice_traits::standard::ChunkPartType(),
	                               SAUNAFS_STATUS_OK);

	connection.setMode(ConnectionMode::KILL);
	connection.setMode(ConnectionMode::CONNECTED);
	callback(SAUNAFS_STATUS_OK, packet);
	EXPECT_TRUE(connection.isOutputQueueEmpty());
}

TEST(MasterConnectionTests, DropsLockReplyFromPreviousSocket) {
	MasterConn connection("localhost", "9420", "default", nullptr, nullptr);
	connection.setMode(ConnectionMode::CONNECTED);
	auto callback = MasterConn::sauJobFinishedAndLock(&connection, 123,
	                                                  slice_traits::standard::ChunkPartType(), 1);
	auto *packet = new OutputPacket;
	cstoma::createChunk::serialize(packet->packet, 123, slice_traits::standard::ChunkPartType(),
	                               SAUNAFS_STATUS_OK);

	connection.setMode(ConnectionMode::KILL);
	connection.setMode(ConnectionMode::CONNECTED);
	callback(SAUNAFS_ERROR_NOTDONE, packet);
	EXPECT_TRUE(connection.isOutputQueueEmpty());
}

TEST(MasterConnectionTests, DestroyedConnectionDisarmsPendingReplies) {
	// masterconn_term releases the connection first and the job pools second. Dropping the last
	// pool reference runs the destructor, which flushes any status still queued into the callback
	// that was owed the reply. That callback must not reach the connection that no longer exists.
	//
	// This is a sanitizer reproducer and it asserts nothing on a plain build: the fault it guards
	// is a read of freed memory, which only a sanitizer turns into a failure. Run it under the
	// asan preset to gate the behaviour; a green plain build says only that it did not crash.
	auto pool = std::make_shared<MasterJobPool>("term-test", 1, 10);
	auto connection = std::make_unique<MasterConn>("localhost", "9420", "default", pool, nullptr);
	connection->setMode(ConnectionMode::CONNECTED);

	auto callback = MasterConn::sauJobFinished(connection.get());
	auto *packet = new OutputPacket;
	cstoma::createChunk::serialize(packet->packet, 123, slice_traits::standard::ChunkPartType(),
	                               SAUNAFS_STATUS_OK);

	connection.reset();
	callback(SAUNAFS_STATUS_OK, packet);
}

TEST(MasterConnectionTests, DiscoveredPeerCannotSelectInventory) {
	MasterConn connection("localhost", "9420", "default", nullptr, nullptr, 1, 42);
	connection.setMode(ConnectionMode::CONNECTED);
	auto packet = matocs::registerHost::build(SAUNAFS_STATUS_OK, SAUNAFS_VERSHEX, "default");
	removeHeaderInPlace(packet);
	connection.onRegistered(packet);
	EXPECT_EQ(connection.mode(), ConnectionMode::KILL);
	EXPECT_TRUE(connection.isOutputQueueEmpty());
}

TEST(MasterConnectionTests, LockJobsUseOriginatingListener) {
	auto pool = std::make_shared<MasterJobPool>("connection-test", 1, 10);
	ASSERT_GE(pool->allocateListener(1), 0);
	MasterConn connection("localhost", "9420", "default", pool, nullptr, 1, 42);
	connection.setMode(ConnectionMode::CONNECTED);
	auto packet = matocs::chunkLock::build(123, slice_traits::standard::ChunkPartType());
	removeHeaderInPlace(packet);
	connection.lockChunk(packet);
	EXPECT_TRUE(pool->isListenerIdle(0));
	EXPECT_FALSE(pool->isListenerIdle(1));
	pool->eraseChunkLock(123, slice_traits::standard::ChunkPartType(), 0);
	EXPECT_TRUE(pool->isListenerIdle(1));
}

TEST(MasterConnectionTests, RetiredListenerWaitsForDeferredJob) {
	MasterJobPool pool("connection-test", 1, 10);
	const std::vector<int> descriptors{pool.allocateListener(0), pool.allocateListener(1)};
	const auto chunkType = slice_traits::standard::ChunkPartType();
	ASSERT_EQ(pool.startChunkLock({}, nullptr, 123, chunkType, 0, 0, 0),
	          MasterJobPool::LockStart::kInstalled);
	ASSERT_TRUE(pool.enforceChunkLock(123, chunkType, 0));
	pool.addJobIfNotLocked(
	    {123, chunkType}, JobPool::ChunkOperation::Read, {}, nullptr,
	    []() -> uint8_t { return SAUNAFS_STATUS_OK; }, 1);
	EXPECT_FALSE(pool.isListenerIdle(1));

	pool.eraseChunkLock(123, chunkType, 0);
	pollfd descriptor{descriptors[1], POLLIN, 0};
	ASSERT_EQ(poll(&descriptor, 1, 1000), 1);
	pool.processCompletedJobs(1);
	EXPECT_TRUE(pool.isListenerIdle(1));
}

TEST(MasterConnectionTests, DetachedLockRemainsEnforceable) {
	MasterJobPool pool("connection-test", 1, 10);
	const std::vector<int> descriptors{pool.allocateListener(0), pool.allocateListener(1)};
	const auto chunkType = slice_traits::standard::ChunkPartType();
	constexpr uint64_t chunkId = 123;
	uint32_t callbackListener = kMaxMetadataConnections;
	uint8_t callbackStatus = SAUNAFS_STATUS_OK;
	uint32_t completionCount = 0;

	ASSERT_EQ(pool.startChunkLock({}, new uint32_t(7), chunkId, chunkType, 0, 0, 1),
	          MasterJobPool::LockStart::kInstalled);
	pool.detachLockJobs(
	    [&](ChunkWithType chunk, uint32_t listenerId) {
		    EXPECT_EQ(chunk.id, chunkId);
		    EXPECT_EQ(chunk.type, chunkType);
		    callbackListener = listenerId;
		    return [&](uint8_t status, void *extra) {
			    callbackStatus = status;
			    ++completionCount;
			    delete static_cast<uint32_t *>(extra);
		    };
	    },
	    1, 0);

	EXPECT_TRUE(pool.isListenerIdle(1));
	EXPECT_FALSE(pool.isListenerIdle(0));
	EXPECT_EQ(callbackListener, 0U);
	EXPECT_TRUE(pool.enforceChunkLock(chunkId, chunkType, 0));

	// The completion is delivered by the listener that now owns the lock, not by the caller.
	pool.endChunkLock(chunkId, chunkType, SAUNAFS_ERROR_IO, 0);
	EXPECT_EQ(completionCount, 0U);
	pollfd descriptor{descriptors[0], POLLIN, 0};
	ASSERT_EQ(poll(&descriptor, 1, 1000), 1);
	pool.processCompletedJobs(0);
	EXPECT_EQ(completionCount, 1U);
	EXPECT_EQ(callbackStatus, SAUNAFS_ERROR_IO);
	EXPECT_TRUE(pool.isListenerIdle(0));
}

TEST(MasterConnectionTests, DetachedLockKeepsDeferredListenerBusy) {
	MasterJobPool pool("connection-test", 1, 10);
	const std::vector<int> descriptors{pool.allocateListener(0), pool.allocateListener(1)};
	const auto chunkType = slice_traits::standard::ChunkPartType();
	constexpr uint64_t chunkId = 123;
	uint32_t completionCount = 0;

	ASSERT_EQ(pool.startChunkLock({}, nullptr, chunkId, chunkType, 0, 0, 1),
	          MasterJobPool::LockStart::kInstalled);
	ASSERT_TRUE(pool.enforceChunkLock(chunkId, chunkType, 0));
	pool.addJobIfNotLocked(
	    {chunkId, chunkType}, JobPool::ChunkOperation::Read, {}, nullptr,
	    []() -> uint8_t { return SAUNAFS_STATUS_OK; }, 1);
	pool.detachLockJobs(
	    [&](ChunkWithType, uint32_t) { return [&](uint8_t, void *) { ++completionCount; }; }, 1, 0);
	EXPECT_FALSE(pool.isListenerIdle(1));

	pool.eraseChunkLock(chunkId, chunkType, 0);
	pollfd descriptor{descriptors[1], POLLIN, 0};
	ASSERT_EQ(poll(&descriptor, 1, 1000), 1);
	pool.processCompletedJobs(1);
	EXPECT_TRUE(pool.isListenerIdle(1));
	EXPECT_TRUE(pool.isListenerIdle(0));
	EXPECT_EQ(completionCount, 0U);
}

TEST(MasterConnectionTests, ConfiguredDisconnectKeepsLockCompletionAttached) {
	auto jobPool = std::make_shared<MasterJobPool>("configured-lock", 1, 10);
	auto replicationPool = std::make_shared<MasterJobPool>("configured-lock-repl", 1, 10);
	MasterConn connection("localhost", "9420", "default", jobPool, replicationPool);
	connection.setMode(ConnectionMode::CONNECTED);
	auto packet = matocs::chunkLock::build(123, slice_traits::standard::ChunkPartType());
	removeHeaderInPlace(packet);
	connection.lockChunk(packet);

	connection.setMode(ConnectionMode::KILL);
	masterconn_close_connection(*jobPool, *replicationPool, connection, 0);
	EXPECT_FALSE(jobPool->isListenerIdle(0));
	jobPool->eraseChunkLock(123, slice_traits::standard::ChunkPartType(), 0);
	EXPECT_TRUE(jobPool->isListenerIdle(0));
}

namespace {

// Keeps a worker inside the job until the test releases it, so the job stays in flight.
struct HeldJob {
	std::latch started{1};
	std::latch release{1};

	void releaseWorker() {
		if (!release.try_wait()) { release.count_down(); }
	}
};

// Releases every held worker when an assertion aborts the test, so pool shutdown can join them.
struct HeldJobs {
	std::vector<std::shared_ptr<HeldJob>> jobs;

	~HeldJobs() {
		for (auto &job : jobs) { job->releaseWorker(); }
	}

	std::shared_ptr<HeldJob> add() { return jobs.emplace_back(std::make_shared<HeldJob>()); }
};

uint32_t addHeldJob(MasterJobPool &pool, const std::shared_ptr<HeldJob> &held,
                    JobPool::JobCallback callback, uint32_t listenerId) {
	auto *packet = new OutputPacket;
	cstoma::createChunk::serialize(packet->packet, 100 + listenerId,
	                               slice_traits::standard::ChunkPartType(), SAUNAFS_STATUS_OK);
	return pool.addJob(
	    JobPool::ChunkOperation::Create, std::move(callback), packet,
	    [held]() -> uint8_t {
		    held->started.count_down();
		    held->release.wait();
		    return SAUNAFS_STATUS_OK;
	    },
	    listenerId);
}

void awaitCompletion(int descriptor) {
	pollfd pending{descriptor, POLLIN, 0};
	ASSERT_EQ(poll(&pending, 1, 5000), 1);
}

void connectToMock(MasterConn &connection, const NetworkAddress &address) {
	connection.setMasterAddress(address.ip, address.port);
	connection.setMasterAddressValid(true);
	connection.setMode(ConnectionMode::CONNECTING);
	ASSERT_EQ(connection.initConnect(), 0);

	for (int attempt = 0; attempt < 20 && connection.mode() == ConnectionMode::CONNECTING;
	     ++attempt) {
		std::vector<pollfd> descriptors;
		connection.providePollDescriptors(descriptors, false);
		ASSERT_FALSE(descriptors.empty());
		ASSERT_GE(poll(descriptors.data(), descriptors.size(), 1000), 0);
		connection.handlePollErrors(descriptors);
		connection.servePoll(descriptors);
	}
	ASSERT_EQ(connection.mode(), ConnectionMode::CONNECTED);
}

void queueCompletion(MasterJobPool &jobPool, int descriptor, uint32_t listenerId) {
	auto *packet = new OutputPacket;
	cstoma::createChunk::serialize(packet->packet, 100 + listenerId,
	                               slice_traits::standard::ChunkPartType(), SAUNAFS_STATUS_OK);
	jobPool.addJob(
	    JobPool::ChunkOperation::Create,
	    [](uint8_t /*status*/, void *extra) { MasterConn::deletePacket(extra); }, packet,
	    []() -> uint8_t { return SAUNAFS_STATUS_OK; }, listenerId);
	ASSERT_NO_FATAL_FAILURE(awaitCompletion(descriptor));
}

// Runs in a child process so a lowered descriptor limit cannot affect other test suites.
void checkAdmissionFailure(bool failSecondPool) {
	auto jobPool = std::make_shared<MasterJobPool>("admission", 1, 10);
	auto replicationPool = std::make_shared<MasterJobPool>("admission-repl", 1, 10);
	const std::vector<int> jobDescriptors{jobPool->allocateListener(0)};
	const std::vector<int> replicationDescriptors{replicationPool->allocateListener(0)};
	MasterConn survivor("localhost", "9420", "default", jobPool, replicationPool);
	survivor.setMode(ConnectionMode::CONNECTED);
	auto completions = std::make_shared<int>(0);
	HeldJobs held;
	auto running = held.add();
	addHeldJob(
	    *jobPool, running,
	    [completions, finish = MasterConn::sauJobFinished(&survivor)](uint8_t status,
	                                                                  void *packet) {
		    ++*completions;
		    EXPECT_EQ(status, SAUNAFS_STATUS_OK);
		    finish(status, packet);
	    },
	    0);
	running->started.wait();
	if (failSecondPool) { ASSERT_GE(jobPool->allocateListener(1), 0); }

	struct rlimit original;
	ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &original), 0);
	struct rlimit exhausted = original;
	exhausted.rlim_cur = 0;
	ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &exhausted), 0);
	int jobDescriptor = -1;
	int replicationDescriptor = -1;
	bool admitted = true;
	bool threw = false;
	try {
		admitted = masterconn_prepare_listeners(*jobPool, *replicationPool, 1, jobDescriptor,
		                                        replicationDescriptor);
	} catch (const std::exception &exception) {
		threw = true;
		std::fprintf(stderr, "admission exception escaped: %s\n", exception.what());
	}
	ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &original), 0);
	EXPECT_FALSE(threw);
	EXPECT_FALSE(admitted);
	EXPECT_EQ(jobDescriptor, -1);
	EXPECT_EQ(replicationDescriptor, -1);
	EXPECT_EQ(survivor.mode(), ConnectionMode::CONNECTED);
	EXPECT_EQ(jobPool->allocatedListenerCount(), failSecondPool ? 2U : 1U);
	EXPECT_EQ(replicationPool->allocatedListenerCount(), 1U);

	running->releaseWorker();
	ASSERT_NO_FATAL_FAILURE(awaitCompletion(jobDescriptors[0]));
	jobPool->processCompletedJobs(0);
	EXPECT_EQ(*completions, 1);
	EXPECT_FALSE(survivor.isOutputQueueEmpty());
	EXPECT_TRUE(jobPool->isListenerIdle(0));
	ASSERT_TRUE(masterconn_prepare_listeners(*jobPool, *replicationPool, 1, jobDescriptor,
	                                         replicationDescriptor));
	EXPECT_GE(jobDescriptor, 0);
	EXPECT_GE(replicationDescriptor, 0);
	EXPECT_EQ(jobPool->allocatedListenerCount(), 2U);
	EXPECT_EQ(replicationPool->allocatedListenerCount(), 2U);
}

}  // namespace

TEST(MasterConnectionTests, LegacyCompletionWaitsAfterPollErrorUntilReconnect) {
	gTimeout_ms = 60000;
	ModuleMock master;
	master.init();
	auto jobPool = std::make_shared<MasterJobPool>("legacy-poll", 1, 10);
	auto replicationPool = std::make_shared<MasterJobPool>("legacy-poll-repl", 1, 10);
	const std::vector<int> jobDescriptors{jobPool->allocateListener(0)};
	const std::vector<int> replicationDescriptors{replicationPool->allocateListener(0)};
	MasterConn connection("localhost", "9420", "default", jobPool, replicationPool);
	connectToMock(connection, master.address());
	MasterConn survivor("localhost", "9421", "default", jobPool, replicationPool, 1, 42);
	survivor.setMode(ConnectionMode::CONNECTED);
	queueCompletion(*jobPool, jobDescriptors[0], 0);

	MasterConnCompletionPollPositions positions;
	std::vector<pollfd> descriptors;
	masterconn_add_completion_descriptors(connection, jobDescriptors[0], replicationDescriptors[0],
	                                      positions, descriptors);
	connection.providePollDescriptors(descriptors, false);
	ASSERT_GE(positions.job, 0);
	const auto socketDescriptor = std::find_if(
	    descriptors.begin(), descriptors.end(),
	    [&connection](const auto &descriptor) { return descriptor.fd == connection.socketFD(); });
	ASSERT_NE(socketDescriptor, descriptors.end());
	descriptors[positions.job].revents = POLLIN;
	socketDescriptor->revents = POLLHUP;

	masterconn_serve_connection(*jobPool, *replicationPool, connection, 0, positions, descriptors);
	EXPECT_EQ(connection.mode(), ConnectionMode::FREE);
	EXPECT_FALSE(jobPool->isListenerIdle(0));
	std::array<MasterConn *, 2> connections{&connection, &survivor};
	EXPECT_FALSE(masterconn_can_exit(*jobPool, *replicationPool, connections));

	descriptors.clear();
	masterconn_add_completion_descriptors(connection, jobDescriptors[0], replicationDescriptors[0],
	                                      positions, descriptors);
	EXPECT_TRUE(descriptors.empty());
	EXPECT_EQ(positions.job, -1);

	connection.setMode(ConnectionMode::CONNECTED);
	descriptors.clear();
	masterconn_add_completion_descriptors(connection, jobDescriptors[0], replicationDescriptors[0],
	                                      positions, descriptors);
	connection.providePollDescriptors(descriptors, false);
	ASSERT_GE(positions.job, 0);
	descriptors[positions.job].revents = POLLIN;
	masterconn_serve_connection(*jobPool, *replicationPool, connection, 0, positions, descriptors);
	EXPECT_TRUE(jobPool->isListenerIdle(0));
	EXPECT_TRUE(masterconn_can_exit(*jobPool, *replicationPool, connections));
}

TEST(MasterConnectionTests, DiscoveredCompletionDrainsWhileOffline) {
	auto jobPool = std::make_shared<MasterJobPool>("discovered-poll", 1, 10);
	auto replicationPool = std::make_shared<MasterJobPool>("discovered-poll-repl", 1, 10);
	const std::vector<int> jobDescriptors{jobPool->allocateListener(0),
	                                      jobPool->allocateListener(1)};
	const std::vector<int> replicationDescriptors{replicationPool->allocateListener(0),
	                                              replicationPool->allocateListener(1)};
	MasterConn connection("localhost", "9420", "default", jobPool, replicationPool, 1, 42);
	connection.setMode(ConnectionMode::CONNECTED);
	queueCompletion(*jobPool, jobDescriptors[1], 1);
	connection.setMode(ConnectionMode::KILL);
	masterconn_close_connection(*jobPool, *replicationPool, connection, 1);

	MasterConnCompletionPollPositions positions;
	std::vector<pollfd> descriptors;
	masterconn_add_completion_descriptors(connection, jobDescriptors[1], replicationDescriptors[1],
	                                      positions, descriptors);
	connection.providePollDescriptors(descriptors, false);
	ASSERT_GE(positions.job, 0);
	descriptors[positions.job].revents = POLLIN;
	masterconn_serve_connection(*jobPool, *replicationPool, connection, 1, positions, descriptors);
	EXPECT_TRUE(jobPool->isListenerIdle(1));

	MasterConn survivor("localhost", "9421", "default", jobPool, replicationPool);
	survivor.setMode(ConnectionMode::CONNECTED);
	std::array<MasterConn *, 2> connections{&survivor, &connection};
	EXPECT_TRUE(masterconn_can_exit(*jobPool, *replicationPool, connections));
}

TEST(MasterConnectionTests, IdentityCompletionDrainsAfterReconnectResetsInventoryPolicy) {
	auto jobPool = std::make_shared<MasterJobPool>("identity-poll", 1, 10);
	auto replicationPool = std::make_shared<MasterJobPool>("identity-poll-repl", 1, 10);
	const std::vector<int> jobDescriptors{jobPool->allocateListener(0)};
	const std::vector<int> replicationDescriptors{replicationPool->allocateListener(0)};
	MasterConn connection("localhost", "9420", "default", jobPool, replicationPool);
	connection.setMode(ConnectionMode::CONNECTED);
	connection.setSendInventory(false);
	queueCompletion(*jobPool, jobDescriptors[0], 0);
	connection.setMode(ConnectionMode::KILL);
	masterconn_close_connection(*jobPool, *replicationPool, connection, 0);

	connection.setMode(ConnectionMode::CONNECTED);
	ASSERT_TRUE(connection.sendsInventory());
	ASSERT_TRUE(connection.identityProtocolSelected());
	connection.setMode(ConnectionMode::KILL);
	masterconn_close_connection(*jobPool, *replicationPool, connection, 0);

	MasterConnCompletionPollPositions positions;
	std::vector<pollfd> descriptors;
	masterconn_add_completion_descriptors(connection, jobDescriptors[0], replicationDescriptors[0],
	                                      positions, descriptors);
	connection.providePollDescriptors(descriptors, false);
	ASSERT_GE(positions.job, 0);
	descriptors[positions.job].revents = POLLIN;
	masterconn_serve_connection(*jobPool, *replicationPool, connection, 0, positions, descriptors);
	EXPECT_TRUE(jobPool->isListenerIdle(0));

	MasterConn survivor("localhost", "9421", "default", jobPool, replicationPool, 1, 42);
	survivor.setMode(ConnectionMode::CONNECTED);
	std::array<MasterConn *, 2> connections{&connection, &survivor};
	EXPECT_TRUE(masterconn_can_exit(*jobPool, *replicationPool, connections));
}

TEST(MasterConnectionTests, MovedLockCompletionDrainsWhileConfiguredOffline) {
	auto jobPool = std::make_shared<MasterJobPool>("moved-lock", 1, 10);
	auto replicationPool = std::make_shared<MasterJobPool>("moved-lock-repl", 1, 10);
	const std::vector<int> jobDescriptors{jobPool->allocateListener(0),
	                                      jobPool->allocateListener(1)};
	const std::vector<int> replicationDescriptors{replicationPool->allocateListener(0),
	                                              replicationPool->allocateListener(1)};
	MasterConn configured("localhost", "9420", "default", jobPool, replicationPool);
	configured.setMode(ConnectionMode::CONNECTED);
	configured.setSendInventory(false);
	configured.setMode(ConnectionMode::KILL);
	masterconn_close_connection(*jobPool, *replicationPool, configured, 0);

	// The configured connection is gone when a peer retires with a client still holding its lock.
	const auto chunkType = slice_traits::standard::ChunkPartType();
	constexpr uint64_t chunkId = 123;
	uint32_t completionCount = 0;
	ASSERT_EQ(jobPool->startChunkLock({}, nullptr, chunkId, chunkType, 0, 0, 1),
	          MasterJobPool::LockStart::kInstalled);
	jobPool->detachLockJobs(
	    [&](ChunkWithType, uint32_t) { return [&](uint8_t, void *) { ++completionCount; }; }, 1, 0);
	jobPool->endChunkLock(chunkId, chunkType, SAUNAFS_ERROR_IO, 0);

	MasterConnCompletionPollPositions positions;
	std::vector<pollfd> descriptors;
	masterconn_add_completion_descriptors(configured, jobDescriptors[0], replicationDescriptors[0],
	                                      positions, descriptors);
	configured.providePollDescriptors(descriptors, false);
	ASSERT_GE(positions.job, 0);
	ASSERT_EQ(poll(&descriptors[positions.job], 1, 1000), 1);
	masterconn_serve_connection(*jobPool, *replicationPool, configured, 0, positions, descriptors);
	EXPECT_EQ(completionCount, 1U);
	EXPECT_TRUE(jobPool->isListenerIdle(0));
	EXPECT_TRUE(jobPool->isListenerIdle(1));
}

TEST(MasterConnectionTests, MovedLockCleanupRunsUnderTheHoldersFence) {
	auto fence = std::make_shared<MaintenanceFence>();
	auto jobPool = std::make_shared<MasterJobPool>("moved-lock-fence", 1, 10);
	auto replicationPool = std::make_shared<MasterJobPool>("moved-lock-fence-repl", 1, 10);
	jobPool->setMaintenanceFence(fence);
	replicationPool->setMaintenanceFence(fence);
	jobPool->enableIdentityMode();
	const std::vector<int> jobDescriptors{jobPool->allocateListener(0),
	                                      jobPool->allocateListener(1)};
	ASSERT_GE(replicationPool->allocateListener(0), 0);
	ASSERT_GE(replicationPool->allocateListener(1), 0);
	MasterConn configured("localhost", "9420", "default", jobPool, replicationPool);
	configured.setMode(ConnectionMode::CONNECTED);
	configured.setSendInventory(false);
	configured.setMode(ConnectionMode::KILL);
	masterconn_close_connection(*jobPool, *replicationPool, configured, 0);

	// A peer's client holds a lock when the configured connection comes back, takes the fence
	// and is acknowledged at once: no older replicate or delete runs.
	const auto chunkType = slice_traits::standard::ChunkPartType();
	constexpr uint64_t chunkId = 124;
	ASSERT_EQ(jobPool->startChunkLock({}, nullptr, chunkId, chunkType, 42, 0, 1),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t lockIdentity = jobPool->enforceChunkLock(chunkId, chunkType, 0);
	ASSERT_NE(lockIdentity, 0U);
	configured.setMode(ConnectionMode::CONNECTED);
	auto fencePacket = matocs::maintenanceFence::build(1);
	removeHeaderInPlace(fencePacket);
	configured.maintenanceFence(fencePacket);
	ASSERT_EQ(fence->pair(), std::make_optional(fence->stamp(0)));
	configured.sendPendingMaintenanceFenceAck();
	EXPECT_FALSE(configured.isOutputQueueEmpty());
	configured.resetPackets();

	// The peer retires; its lock moves to the configured listener and ends with an error. The
	// cleanup delete it queues, as masterconn_unwantedLockJobFinished does, is this server's own
	// work: it runs although the holder's fence is in place, as without a fence.
	std::atomic<int> cleanupStatus{-1};
	const auto recordStatus = [](uint8_t status, void *extra) {
		static_cast<std::atomic<int> *>(extra)->store(status);
	};
	const auto cleanupMaker = [&](ChunkWithType chunk, uint32_t statusListener) {
		return [&, chunk, statusListener](uint8_t status, void *) {
			if (status == SAUNAFS_STATUS_OK) { return; }
			jobPool->addJobIfNotLocked(
			    chunk, JobPool::ChunkOperation::Delete, recordStatus, &cleanupStatus,
			    []() -> uint8_t { return SAUNAFS_STATUS_OK; }, statusListener,
			    MaintenanceFence::kOwnWork);
		};
	};
	jobPool->detachLockJobs(cleanupMaker, 1, 0);
	jobPool->endChunkLock(chunkId, chunkType, SAUNAFS_ERROR_IO, lockIdentity);
	ASSERT_NO_FATAL_FAILURE(awaitCompletion(jobDescriptors[0]));
	jobPool->processCompletedJobs(0);
	ASSERT_NO_FATAL_FAILURE(awaitCompletion(jobDescriptors[0]));
	jobPool->processCompletedJobs(0);
	EXPECT_EQ(cleanupStatus.load(), SAUNAFS_STATUS_OK);
	EXPECT_FALSE(fence->othersRunning(fence->stamp(0)));
	EXPECT_TRUE(jobPool->isListenerIdle(0));
	EXPECT_TRUE(jobPool->isListenerIdle(1));
}

TEST(MasterConnectionDeathTest, FirstListenerFailureKeepsExistingJobsAlive) {
	ASSERT_EXIT(
	    {
		    checkAdmissionFailure(false);
		    _exit(::testing::Test::HasFailure() ? 1 : 0);
	    },
	    ::testing::ExitedWithCode(0), "");
}

TEST(MasterConnectionDeathTest, SecondListenerFailureKeepsExistingJobsAlive) {
	ASSERT_EXIT(
	    {
		    checkAdmissionFailure(true);
		    _exit(::testing::Test::HasFailure() ? 1 : 0);
	    },
	    ::testing::ExitedWithCode(0), "");
}

TEST(MasterConnectionTests, ListenerTablePublishesToRunningWorkers) {
	// The listener table is a table of atomic pointers: the event loop publishes a new entry with
	// release semantics in allocateListener, and worker threads load the entry of the job they
	// picked up with acquire semantics. This drives both sides at once, one thread allocating and
	// submitting exactly as the event loop does while four workers drain, so a thread sanitizer
	// sees the pair. It asserts only that every job completes on the listener that owns it.
	constexpr uint32_t kListeners = 8;
	constexpr int kJobsPerListener = 50;

	MasterJobPool pool("race-test", 4, 1000);

	std::vector<int> notifiers{pool.allocateListener(0)};
	std::array<std::atomic<int>, kListeners> completed{};

	for (uint32_t listener = 0; listener < kListeners; ++listener) {
		if (listener > 0) {
			const int notifier = pool.allocateListener(listener);
			ASSERT_GE(notifier, 0);
			notifiers.push_back(notifier);
		}
		for (int job = 0; job < kJobsPerListener; ++job) {
			pool.addJob(
			    JobPool::ChunkOperation::Read,
			    [&completed, listener](uint8_t /*status*/, void * /*extra*/) {
				    completed[listener].fetch_add(1, std::memory_order_relaxed);
			    },
			    nullptr, []() -> uint8_t { return SAUNAFS_STATUS_OK; }, listener);
		}
	}

	// Drain the way the event loop does: poll each notifier, then process that listener only.
	for (int pass = 0; pass < 2000; ++pass) {
		bool allIdle = true;
		for (uint32_t listener = 0; listener < kListeners; ++listener) {
			pollfd descriptor{notifiers[listener], POLLIN, 0};
			if (poll(&descriptor, 1, 10) == 1) { pool.processCompletedJobs(listener); }
			if (!pool.isListenerIdle(listener)) { allIdle = false; }
		}
		if (allIdle) { break; }
	}

	for (uint32_t listener = 0; listener < kListeners; ++listener) {
		EXPECT_TRUE(pool.isListenerIdle(listener)) << "listener " << listener;
		EXPECT_EQ(completed[listener].load(), kJobsPerListener) << "listener " << listener;
	}
}

TEST(MasterConnectionTests, DisconnectLeavesOtherListenerJobInFlight) {
	int survivorCompletions = 0;
	uint8_t survivorStatus = SAUNAFS_ERROR_NOTDONE;
	auto jobPool = std::make_shared<MasterJobPool>("isolation-test", 2, 10);
	auto replicationPool = std::make_shared<MasterJobPool>("isolation-repl", 1, 10);
	const std::vector<int> jobDescriptors{jobPool->allocateListener(0),
	                                      jobPool->allocateListener(1)};
	ASSERT_GE(replicationPool->allocateListener(1), 0);
	MasterConn survivor("localhost", "9420", "default", jobPool, replicationPool);
	MasterConn dropped("localhost", "9421", "default", jobPool, replicationPool, 1, 42);
	survivor.setMode(ConnectionMode::CONNECTED);
	dropped.setMode(ConnectionMode::CONNECTED);
	HeldJobs held;

	// Both workers are inside a job before the disconnect, one job per listener.
	auto droppedJob = held.add();
	auto survivorJob = held.add();
	addHeldJob(*jobPool, droppedJob, MasterConn::sauJobFinished(&dropped), 1);
	auto countingFinish = [&survivorCompletions, &survivorStatus,
	                       finish = MasterConn::sauJobFinished(&survivor)](uint8_t status,
	                                                                       void *packet) {
		++survivorCompletions;
		survivorStatus = status;
		finish(status, packet);
	};
	addHeldJob(*jobPool, survivorJob, countingFinish, 0);
	droppedJob->started.wait();
	survivorJob->started.wait();

	dropped.setMode(ConnectionMode::KILL);
	masterconn_close_connection(*jobPool, *replicationPool, dropped, 1);
	ASSERT_EQ(dropped.mode(), ConnectionMode::FREE);

	// The surviving job completes once, on its own connection, with its real status.
	survivorJob->release.count_down();
	ASSERT_NO_FATAL_FAILURE(awaitCompletion(jobDescriptors[0]));
	jobPool->processCompletedJobs(0);
	EXPECT_EQ(survivorCompletions, 1);
	EXPECT_EQ(survivorStatus, SAUNAFS_STATUS_OK);
	EXPECT_FALSE(survivor.isOutputQueueEmpty());
	EXPECT_TRUE(dropped.isOutputQueueEmpty());
	EXPECT_TRUE(jobPool->isListenerIdle(0));
	EXPECT_FALSE(jobPool->isListenerIdle(1));

	// The dropped connection reconnects before its late completion, which must be discarded.
	dropped.setMode(ConnectionMode::CONNECTED);
	droppedJob->release.count_down();
	ASSERT_NO_FATAL_FAILURE(awaitCompletion(jobDescriptors[1]));
	jobPool->processCompletedJobs(1);
	EXPECT_TRUE(dropped.isOutputQueueEmpty());
	EXPECT_TRUE(jobPool->isListenerIdle(1));
	EXPECT_EQ(survivorCompletions, 1);
}

TEST(MasterConnectionTests, UnsentNegativeReportsSurviveDisconnect) {
	auto jobPool = std::make_shared<MasterJobPool>("report-test", 1, 10);
	auto replicationPool = std::make_shared<MasterJobPool>("report-repl", 1, 10);
	MasterConn connection("localhost", "9420", "default", jobPool, replicationPool);
	connection.setMode(ConnectionMode::CONNECTED);
	connection.setSendInventory(false);
	const auto chunkType = slice_traits::standard::ChunkPartType();
	std::vector<ChunkWithType> reports;
	hddGetLostChunks(reports, 1000);
	hddGetDamagedChunks(reports, 1000);

	// Same queue-to-packet handoff as the report loop, before any socket write.
	hddReportLostChunk(701, chunkType);
	hddGetLostChunks(reports, 1);
	ASSERT_EQ(reports.size(), 1U);
	connection.createAttachedPacket(cstoma::chunkLost::build(reports));
	hddReportDamagedChunk(702, chunkType);
	hddGetDamagedChunks(reports, 1);
	ASSERT_EQ(reports.size(), 1U);
	connection.createAttachedPacket(cstoma::chunkDamaged::build(reports));
	ASSERT_FALSE(connection.isOutputQueueEmpty());

	connection.setMode(ConnectionMode::KILL);
	masterconn_close_connection(*jobPool, *replicationPool, connection, 0);
	connection.setMode(ConnectionMode::CONNECTED);

	// Without an inventory, only the report queues can carry the loss to the next connection.
	hddGetLostChunks(reports, 1);
	ASSERT_EQ(reports.size(), 1U);
	EXPECT_EQ(reports[0].id, 701U);
	hddGetDamagedChunks(reports, 1);
	ASSERT_EQ(reports.size(), 1U);
	EXPECT_EQ(reports[0].id, 702U);
}

TEST(MasterConnectionTests, UnsentReportsDiscardedWhenSendingInventory) {
	auto jobPool = std::make_shared<MasterJobPool>("report-test", 1, 10);
	auto replicationPool = std::make_shared<MasterJobPool>("report-repl", 1, 10);
	MasterConn connection("localhost", "9420", "default", jobPool, replicationPool);
	connection.setMode(ConnectionMode::CONNECTED);
	ASSERT_TRUE(connection.sendsInventory());
	const auto chunkType = slice_traits::standard::ChunkPartType();
	std::vector<ChunkWithType> reports;
	hddGetLostChunks(reports, 1000);
	hddGetDamagedChunks(reports, 1000);

	hddReportLostChunk(703, chunkType);
	hddGetLostChunks(reports, 1);
	ASSERT_EQ(reports.size(), 1U);
	connection.createAttachedPacket(cstoma::chunkLost::build(reports));
	hddReportDamagedChunk(704, chunkType);
	hddGetDamagedChunks(reports, 1);
	ASSERT_EQ(reports.size(), 1U);
	connection.createAttachedPacket(cstoma::chunkDamaged::build(reports));
	ASSERT_FALSE(connection.isOutputQueueEmpty());

	connection.setMode(ConnectionMode::KILL);
	masterconn_close_connection(*jobPool, *replicationPool, connection, 0);

	// A connection that sends full inventory discards unconfirmed reports on disconnect.
	hddGetLostChunks(reports, 1);
	EXPECT_TRUE(reports.empty());
	hddGetDamagedChunks(reports, 1);
	EXPECT_TRUE(reports.empty());
}

TEST(MasterConnectionTests, LateDeleteCompletionAlwaysReportsTheLoss) {
	const auto chunkType = slice_traits::standard::ChunkPartType();
	std::vector<ChunkWithType> reports;
	hddGetLostChunks(reports, 1000);

	// The released build polled job completions only while connected, so this callback ran after
	// the reconnect and its report always reached the metadata server. These pools drain while
	// disconnected, so the report has to be queued whatever the connection is doing.
	auto completion = masterconn_jobDeleteAfterErrorFinished(ChunkWithType(903, chunkType));

	MasterJobPool jobPool("late-delete", 1, 10);
	MasterJobPool replicationPool("late-delete-repl", 1, 10);
	MasterConn connection("localhost", "9420", "default", nullptr, nullptr);
	connection.setMode(ConnectionMode::CONNECTED);
	connection.setMode(ConnectionMode::KILL);
	masterconn_close_connection(jobPool, replicationPool, connection, 0);

	for (const auto mode : {ConnectionMode::FREE, ConnectionMode::CONNECTING,
	                        ConnectionMode::HANDSHAKE, ConnectionMode::CONNECTED}) {
		connection.setMode(mode);
		completion(SAUNAFS_STATUS_OK, nullptr);
		hddGetLostChunks(reports, 1000);
		ASSERT_EQ(reports.size(), 1U);
		EXPECT_EQ(reports.front().id, 903U);
	}

	// A delete that failed leaves the copy where it is, so there is nothing to report.
	completion(SAUNAFS_ERROR_IO, nullptr);
	hddGetLostChunks(reports, 1000);
	EXPECT_TRUE(reports.empty());
}

TEST(MasterConnectionTests, MaintenanceFenceAcksOnceOlderJobsEnd) {
	auto fence = std::make_shared<MaintenanceFence>();
	auto jobPool = std::make_shared<MasterJobPool>("fence-conn", 1, 10);
	auto replicationPool = std::make_shared<MasterJobPool>("fence-conn-repl", 1, 10);
	const int replicationDescriptor = replicationPool->allocateListener(0);
	ASSERT_GE(replicationDescriptor, 0);
	jobPool->setMaintenanceFence(fence);
	replicationPool->setMaintenanceFence(fence);
	const std::vector<int> jobDescriptors{jobPool->allocateListener(0),
	                                      jobPool->allocateListener(1)};
	ASSERT_GE(replicationPool->allocateListener(1), 0);
	MasterConn older("localhost", "9420", "default", jobPool, replicationPool);
	MasterConn holder("localhost", "9421", "default", jobPool, replicationPool, 1, 42);
	older.setMode(ConnectionMode::CONNECTED);
	holder.setMode(ConnectionMode::CONNECTED);
	holder.setSendInventory(false);
	jobPool->enableIdentityMode();
	auto fencePacket = matocs::maintenanceFence::build(1);
	removeHeaderInPlace(fencePacket);

	// A connection that sends an inventory is refused at once; one that selected identity takes
	// the fence and owes an ack.
	older.maintenanceFence(fencePacket);
	EXPECT_FALSE(older.isOutputQueueEmpty());
	older.resetPackets();

	// The old connection's jobs share one stamp across pools, so both must hold the barrier.
	HeldJobs held;
	auto olderDelete = held.add();
	auto olderReplicate = held.add();
	auto *packet = new OutputPacket;
	cstoma::deleteChunk::serialize(packet->packet, 100, slice_traits::standard::ChunkPartType(), 0);
	jobPool->addJob(
	    JobPool::ChunkOperation::Delete, MasterConn::sauJobFinished(&older), packet,
	    [olderDelete]() -> uint8_t {
		    olderDelete->started.count_down();
		    olderDelete->release.wait();
		    return SAUNAFS_STATUS_OK;
	    },
	    0);
	replicationPool->addJob(JobPool::ChunkOperation::Replicate, {}, nullptr,
	                        [olderReplicate]() -> uint8_t {
		                        olderReplicate->started.count_down();
		                        olderReplicate->release.wait();
		                        return SAUNAFS_STATUS_OK;
	                        });
	olderDelete->started.wait();
	olderReplicate->started.wait();
	holder.maintenanceFence(fencePacket);
	holder.sendPendingMaintenanceFenceAck();
	EXPECT_TRUE(holder.isOutputQueueEmpty());

	// The same connection fences a newer epoch meanwhile: the pending one is answered at once as
	// superseded, and only the newer one waits for the older job.
	auto newerFencePacket = matocs::maintenanceFence::build(2);
	removeHeaderInPlace(newerFencePacket);
	holder.maintenanceFence(newerFencePacket);
	EXPECT_FALSE(holder.isOutputQueueEmpty());
	holder.resetPackets();
	holder.sendPendingMaintenanceFenceAck();
	EXPECT_TRUE(holder.isOutputQueueEmpty());

	// A new delete is refused at receipt. Completing the ordinary-pool job alone must not
	// release the shared barrier while replication still runs.
	auto deletePacket = matocs::deleteChunk::build(101, slice_traits::standard::ChunkPartType(), 0);
	removeHeaderInPlace(deletePacket);
	older.deleteChunk(deletePacket);
	EXPECT_FALSE(older.isOutputQueueEmpty());
	olderDelete->release.count_down();
	ASSERT_NO_FATAL_FAILURE(awaitCompletion(jobDescriptors[0]));
	jobPool->processCompletedJobs(0);
	holder.sendPendingMaintenanceFenceAck();
	EXPECT_TRUE(holder.isOutputQueueEmpty());

	// Only the final completion releases the count shared by both pools.
	olderReplicate->releaseWorker();
	ASSERT_NO_FATAL_FAILURE(awaitCompletion(replicationDescriptor));
	replicationPool->processCompletedJobs(0);
	holder.sendPendingMaintenanceFenceAck();
	EXPECT_FALSE(holder.isOutputQueueEmpty());
	EXPECT_TRUE(jobPool->isListenerIdle(0));
	EXPECT_TRUE(replicationPool->isListenerIdle(0));
}

TEST(MasterConnectionTests, WithoutIdentityMaintenanceRunsAcrossAReconnect) {
	auto fence = std::make_shared<MaintenanceFence>();
	auto jobPool = std::make_shared<MasterJobPool>("unfenced", 1, 10);
	auto replicationPool = std::make_shared<MasterJobPool>("unfenced-repl", 1, 10);
	jobPool->setMaintenanceFence(fence);
	replicationPool->setMaintenanceFence(fence);
	MasterConn connection("localhost", "9420", "default", jobPool, replicationPool);
	connection.setMode(ConnectionMode::CONNECTED);
	const auto initialStamp = fence->stamp(0);
	const auto chunkType = slice_traits::standard::ChunkPartType();
	constexpr uint64_t chunkId = 125;
	std::atomic<int> parkedDelete{-1};
	std::atomic<int> newDelete{-1};
	std::atomic<int> replicate{-1};
	const auto record = [](uint8_t status, void *extra) {
		static_cast<std::atomic<int> *>(extra)->store(status);
	};
	const auto noWork = []() -> uint8_t { return SAUNAFS_STATUS_OK; };

	// A delete held behind a write lock survives Master's socket close, as without a tracker.
	ASSERT_EQ(jobPool->startChunkLock({}, nullptr, chunkId, chunkType, 0, 0, 0),
	          MasterJobPool::LockStart::kInstalled);
	const uint64_t lockIdentity = jobPool->enforceChunkLock(chunkId, chunkType, 0);
	ASSERT_NE(lockIdentity, 0U);
	jobPool->addJobIfNotLocked({chunkId, chunkType}, JobPool::ChunkOperation::Delete, record,
	                           &parkedDelete, noWork);
	EXPECT_FALSE(connection.maintenanceFenceRefuses());
	connection.setMode(ConnectionMode::KILL);
	masterconn_close_connection(*jobPool, *replicationPool, connection, 0);
	connection.setMode(ConnectionMode::CONNECTED);

	// The next socket's commands are admitted without enabling stamps or running-job tracking.
	EXPECT_FALSE(connection.maintenanceFenceRefuses());
	EXPECT_FALSE(fence->trackingEnabled());
	EXPECT_EQ(fence->stamp(0), initialStamp);
	jobPool->addJob(JobPool::ChunkOperation::Delete, record, &newDelete, noWork);
	replicationPool->addJob(JobPool::ChunkOperation::Replicate, record, &replicate, noWork);
	jobPool->endChunkLock(chunkId, chunkType, SAUNAFS_STATUS_OK, lockIdentity);
	jobPool->stop();
	replicationPool->stop();
	EXPECT_EQ(parkedDelete.load(), SAUNAFS_STATUS_OK);
	EXPECT_EQ(newDelete.load(), SAUNAFS_STATUS_OK);
	EXPECT_EQ(replicate.load(), SAUNAFS_STATUS_OK);
	EXPECT_FALSE(fence->pair().has_value());
}

TEST(MasterConnectionTests, IdentityTrackingStartsBeforeTheFirstFenceAndPairsCompletions) {
	auto fence = std::make_shared<MaintenanceFence>();
	auto jobPool = std::make_shared<MasterJobPool>("tracking", 1, 10);
	auto replicationPool = std::make_shared<MasterJobPool>("tracking-repl", 1, 10);
	jobPool->setMaintenanceFence(fence);
	replicationPool->setMaintenanceFence(fence);
	const int jobDescriptor = jobPool->allocateListener(0);
	const int replicationDescriptor = replicationPool->allocateListener(0);
	ASSERT_GE(jobPool->allocateListener(1), 0);
	MasterConn holder("localhost", "9420", "default", jobPool, replicationPool, 1, 42);
	holder.setMode(ConnectionMode::CONNECTED);
	HeldJobs held;
	auto untrackedDelete = held.add();
	auto trackedReplicate = held.add();

	// Inactive pools do not account for even a running maintenance job.
	jobPool->addJob(JobPool::ChunkOperation::Delete, {}, nullptr, [untrackedDelete]() -> uint8_t {
		untrackedDelete->started.count_down();
		untrackedDelete->release.wait();
		return SAUNAFS_STATUS_OK;
	});
	untrackedDelete->started.wait();
	EXPECT_FALSE(fence->trackingEnabled());
	EXPECT_FALSE(fence->othersRunning(MaintenanceFence::kOwnWork));

	// Identity selection enables both pools before any fence; this replication must be counted.
	holder.setSendInventory(false);
	jobPool->enableIdentityMode();
	EXPECT_TRUE(replicationPool->maintenanceFence()->trackingEnabled());
	replicationPool->addJob(JobPool::ChunkOperation::Replicate, {}, nullptr,
	                        [trackedReplicate]() -> uint8_t {
		                        trackedReplicate->started.count_down();
		                        trackedReplicate->release.wait();
		                        return SAUNAFS_STATUS_OK;
	                        });
	trackedReplicate->started.wait();
	untrackedDelete->releaseWorker();
	ASSERT_NO_FATAL_FAILURE(awaitCompletion(jobDescriptor));
	jobPool->processCompletedJobs(0);
	EXPECT_TRUE(fence->othersRunning(MaintenanceFence::kOwnWork));

	// The untracked completion must not consume the replication's count at the same stamp.
	auto packet = matocs::maintenanceFence::build(1);
	removeHeaderInPlace(packet);
	holder.maintenanceFence(packet);
	holder.sendPendingMaintenanceFenceAck();
	EXPECT_TRUE(holder.isOutputQueueEmpty());
	trackedReplicate->releaseWorker();
	ASSERT_NO_FATAL_FAILURE(awaitCompletion(replicationDescriptor));
	replicationPool->processCompletedJobs(0);
	holder.sendPendingMaintenanceFenceAck();
	EXPECT_FALSE(holder.isOutputQueueEmpty());
	masterconn_close_connection(*jobPool, *replicationPool, holder, 1);
	EXPECT_TRUE(fence->trackingEnabled());
}

class MasterConnOutputQueueTests : public MasterConnTestFixture {
protected:
	MasterConn masterConn_{"", "", "", std::shared_ptr<MasterJobPool>{},
	                       std::shared_ptr<MasterJobPool>{}};

	MessageBuffer popNextPacket() { return pop(masterConn_); }

	void markOrdinaryHeadPartiallySent() { masterConn_.outputPackets_.front().bytesSent = 1; }

	void prepareTlsClient(BIO *bio, X509 *certificate) {
		masterConn_.socketFD_ = socket(AF_INET, SOCK_STREAM, 0);
		ASSERT_GE(masterConn_.socketFD_, 0);
		masterConn_.tlsSession_ =
		    std::make_unique<TlsSession>(masterConn_.socketFD_, false, "", "", "");
		ASSERT_EQ(1, X509_STORE_add_cert(SSL_CTX_get_cert_store(masterConn_.tlsSession_->context()),
		                                 certificate));
		// Keep ClientHello below the transport capacity, including with newer TLS defaults.
		ASSERT_EQ(1, SSL_set1_groups_list(client(), "P-256"));
		SSL_set_bio(client(), bio, bio);
		SSL_set_connect_state(client());
		masterConn_.setMode(ConnectionMode::CONNECTED);
	}

	SSL *client() { return masterConn_.tlsSession_->session(); }
	size_t ordinaryBytesSent() { return masterConn_.outputPackets_.front().bytesSent; }
};

TEST_F(MasterConnOutputQueueTests, PriorityPacketsAreFifoAndOvertakeUnstartedPackets) {
	masterConn_.createAttachedPacket(MessageBuffer{0});
	masterConn_.createAttachedPriorityPacket(MessageBuffer{1});
	masterConn_.createAttachedPriorityPacket(MessageBuffer{2});

	EXPECT_EQ(MessageBuffer{1}, popNextPacket());
	EXPECT_EQ(MessageBuffer{2}, popNextPacket());
	EXPECT_EQ(MessageBuffer{0}, popNextPacket());
}

TEST_F(MasterConnOutputQueueTests, PartiallySentPacketPrecedesPriorityPackets) {
	masterConn_.createAttachedPacket(MessageBuffer{0, 0});
	markOrdinaryHeadPartiallySent();
	masterConn_.createAttachedPriorityPacket(MessageBuffer{1});
	masterConn_.createAttachedPriorityPacket(MessageBuffer{2});

	EXPECT_EQ((MessageBuffer{0, 0}), popNextPacket());
	EXPECT_EQ(MessageBuffer{1}, popNextPacket());
	EXPECT_EQ(MessageBuffer{2}, popNextPacket());
}

TEST_F(MasterConnOutputQueueTests, UnsentRemovalReportsReplayBeforeNewerReports) {
	// An interrupted mark and its queued clear must both precede the next change of the disk.
	MasterJobPool jobPool("report-test", 1, 10);
	MasterJobPool replicationPool("report-repl", 1, 10);
	masterConn_.setMode(ConnectionMode::CONNECTED);

	// Only a connection without inventory requeues unsent reports at close.
	masterConn_.setSendInventory(false);
	hddDiscardNewChunks();

	// The first report is partially sent. A mark carries the to-delete flag. A clear omits it
	// and passes the filter only as a disk state report.
	const auto chunkType = slice_traits::standard::ChunkPartType();
	const ChunkWithVersionAndType firstMark(701, common::combineVersionWithTodelFlag(3, true),
	                                        chunkType);
	const ChunkWithVersionAndType clearMark(701, 4, chunkType);
	const ChunkWithVersionAndType nextMark(701, common::combineVersionWithTodelFlag(5, true),
	                                       chunkType);
	masterConn_.createAttachedPacket(cstoma::chunkNew::build(std::vector{firstMark}));
	markOrdinaryHeadPartiallySent();
	masterConn_.createAttachedPacket(cstoma::chunkNew::build(std::vector{clearMark}));
	hddEnqueueChunkReport(nextMark, ChunkReportOrigin::kDiskState);

	// The report queue is the only way these entries can reach the next socket.
	masterConn_.setMode(ConnectionMode::KILL);
	masterconn_close_connection(jobPool, replicationPool, masterConn_, 0);

	std::vector<ChunkWithVersionAndType> reports;
	hddGetMarkReports(reports, 4);
	EXPECT_EQ((std::vector{firstMark, clearMark, nextMark}), reports);
	EXPECT_TRUE(masterConn_.isOutputQueueEmpty());
}

class MasterConnTlsOutputQueueTests : public MasterConnOutputQueueTests {
protected:
	void SetUp() override {
		// A self-signed, in-memory peer keeps the test independent of certificate files.
		std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> keyContext{
		    EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), EVP_PKEY_CTX_free};
		ASSERT_NE(nullptr, keyContext);
		ASSERT_EQ(1, EVP_PKEY_keygen_init(keyContext.get()));
		ASSERT_EQ(1, EVP_PKEY_CTX_set_rsa_keygen_bits(keyContext.get(), 2048));
		EVP_PKEY *rawKey = nullptr;
		ASSERT_EQ(1, EVP_PKEY_keygen(keyContext.get(), &rawKey));
		std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{rawKey, EVP_PKEY_free};
		std::unique_ptr<X509, decltype(&X509_free)> certificate{X509_new(), X509_free};
		ASSERT_NE(nullptr, certificate);
		ASSERT_EQ(1, X509_set_version(certificate.get(), 2));
		ASSERT_EQ(1, ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), 1));
		ASSERT_NE(nullptr, X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -60));
		ASSERT_NE(nullptr, X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 3600));
		ASSERT_EQ(1, X509_set_pubkey(certificate.get(), key.get()));
		ASSERT_GT(X509_sign(certificate.get(), key.get(), EVP_sha256()), 0);

		serverContext_.reset(SSL_CTX_new(TLS_server_method()));
		ASSERT_NE(nullptr, serverContext_);
		ASSERT_EQ(1, SSL_CTX_set_min_proto_version(serverContext_.get(), TLS1_3_VERSION));
		ASSERT_EQ(1, SSL_CTX_set_num_tickets(serverContext_.get(), 0));
		ASSERT_EQ(1, SSL_CTX_use_certificate(serverContext_.get(), certificate.get()));
		ASSERT_EQ(1, SSL_CTX_use_PrivateKey(serverContext_.get(), key.get()));
		server_.reset(SSL_new(serverContext_.get()));
		ASSERT_NE(nullptr, server_);

		// The small transport buffer forces SSL_write to retry before bytesSent advances.
		BIO *clientBio = nullptr;
		BIO *serverBio = nullptr;
		ASSERT_EQ(1, BIO_new_bio_pair(&clientBio, 1024, &serverBio, 1024));
		SSL_set_bio(server_.get(), serverBio, serverBio);
		SSL_set_accept_state(server_.get());
		prepareTlsClient(clientBio, certificate.get());
	}

	void completeHandshake() {
		for (int attempt = 0; attempt < 100; ++attempt) {
			for (auto *session : {client(), server_.get()}) {
				const int result = SSL_do_handshake(session);
				if (result == 1) { continue; }
				const int error = SSL_get_error(session, result);
				ASSERT_TRUE(error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE);
			}
			if (SSL_is_init_finished(client()) && SSL_is_init_finished(server_.get())) { return; }
		}
		FAIL() << "In-memory TLS handshake did not finish";
	}

	void drainServer(MessageBuffer &received) {
		std::array<uint8_t, 4096> buffer;
		for (;;) {
			const int result = SSL_read(server_.get(), buffer.data(), buffer.size());
			if (result > 0) {
				received.insert(received.end(), buffer.begin(), buffer.begin() + result);
				continue;
			}
			const int error = SSL_get_error(server_.get(), result);
			ASSERT_TRUE(error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE);
			return;
		}
	}

	void finishQueuedWrites(MessageBuffer &received) {
		for (int attempt = 0; attempt < 200 && !masterConn_.isOutputQueueEmpty(); ++attempt) {
			drainServer(received);
			ASSERT_FALSE(HasFatalFailure());
			masterConn_.writeToSocket();
			ASSERT_EQ(ConnectionMode::CONNECTED, masterConn_.mode());
		}
		drainServer(received);
		ASSERT_TRUE(masterConn_.isOutputQueueEmpty());
	}

	std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> serverContext_{nullptr, SSL_CTX_free};
	std::unique_ptr<SSL, decltype(&SSL_free)> server_{nullptr, SSL_free};
};

TEST_F(MasterConnTlsOutputQueueTests, PriorityReplyDoesNotInterruptUnstartedTlsWriteRetry) {
	completeHandshake();
	ASSERT_FALSE(HasFatalFailure());
	const MessageBuffer ordinary(32768, 0x42);
	masterConn_.createAttachedPacket(ordinary);
	masterConn_.writeToSocket();
	ASSERT_EQ(ConnectionMode::CONNECTED, masterConn_.mode());
	ASSERT_EQ(0U, ordinaryBytesSent());
	ASSERT_TRUE(SSL_want_write(client()));
	ASSERT_GT(BIO_ctrl_pending(SSL_get_rbio(server_.get())), 0U);

	masterConn_.createAttachedPriorityPacket(MessageBuffer{1});
	masterConn_.createAttachedPriorityPacket(MessageBuffer{2});
	MessageBuffer received;
	finishQueuedWrites(received);
	ASSERT_FALSE(HasFatalFailure());
	auto expected = ordinary;
	expected.insert(expected.end(), {1, 2});
	EXPECT_EQ(expected, received);
}

TEST_F(MasterConnTlsOutputQueueTests, ResetDiscardsTlsWriteRetryQueueSelection) {
	completeHandshake();
	ASSERT_FALSE(HasFatalFailure());
	masterConn_.createAttachedPacket(MessageBuffer(32768, 0x42));
	masterConn_.writeToSocket();
	ASSERT_EQ(ConnectionMode::CONNECTED, masterConn_.mode());
	ASSERT_EQ(0U, ordinaryBytesSent());
	masterConn_.resetPackets();
	masterConn_.createAttachedPacket(MessageBuffer{0});
	masterConn_.createAttachedPriorityPacket(MessageBuffer{1});
	EXPECT_EQ(MessageBuffer{1}, popNextPacket());
	EXPECT_EQ(MessageBuffer{0}, popNextPacket());
}

TEST_F(MasterConnTlsOutputQueueTests, PriorityReplyDoesNotInterruptTlsWriteWaitingForRead) {
	const MessageBuffer ordinary(32768, 0x42);
	masterConn_.createAttachedPacket(ordinary);
	// SSL_write starts the handshake and waits for the peer's response.
	masterConn_.writeToSocket();
	ASSERT_EQ(ConnectionMode::CONNECTED, masterConn_.mode());
	ASSERT_EQ(0U, ordinaryBytesSent());
	ASSERT_TRUE(SSL_want_read(client()));
	masterConn_.createAttachedPriorityPacket(MessageBuffer{1});
	masterConn_.createAttachedPriorityPacket(MessageBuffer{2});

	MessageBuffer received;
	finishQueuedWrites(received);
	ASSERT_FALSE(HasFatalFailure());
	auto expected = ordinary;
	expected.insert(expected.end(), {1, 2});
	EXPECT_EQ(expected, received);
}

TEST_F(MasterConnTlsOutputQueueTests, ClosingSocketDiscardsTlsWriteRetryQueueSelection) {
	completeHandshake();
	ASSERT_FALSE(HasFatalFailure());
	const MessageBuffer ordinary(32768, 0x42);
	masterConn_.createAttachedPacket(ordinary);
	masterConn_.writeToSocket();
	ASSERT_EQ(ConnectionMode::CONNECTED, masterConn_.mode());
	ASSERT_EQ(0U, ordinaryBytesSent());
	masterConn_.closeSocketQuietly();
	masterConn_.createAttachedPriorityPacket(MessageBuffer{1});
	EXPECT_EQ(MessageBuffer{1}, popNextPacket());
	EXPECT_EQ(ordinary, popNextPacket());
}

namespace {

class MasterConnQueryTests : public MasterConnOutputQueueTests {
protected:
	static constexpr uint64_t kChunkId = 701;
	static constexpr uint64_t kGeneration = 42;
	static constexpr uint32_t kVersion = 7;
	CmrDisk disk_{"/tmp/query-busy-parts/", "/tmp/query-busy-parts/", false, false};

	void SetUp() override {
		std::lock_guard lock(gChunksMapMutex);
		ASSERT_TRUE(gChunksMap.empty());
		ASSERT_TRUE(gPresentChunkTypes.empty());
	}

	void TearDown() override {
		std::lock_guard lock(gChunksMapMutex);
		while (!gChunksMap.empty()) {
			hddRemoveChunkFromContainers(gChunksMap.begin()->second.get());
		}
		EXPECT_TRUE(gPresentChunkTypes.empty());
	}

	IChunk *addPart(ChunkState state, ChunkPartType type = ChunkPartType()) {
		auto *chunk =
		    hddChunkFindOrCreatePlusLock(&disk_, kChunkId, type, disk::ChunkGetMode::kCreateOnly);
		if (chunk == nullptr) { return nullptr; }
		{
			std::lock_guard lock(gChunksMapMutex);
			chunk->setVersion(kVersion);
			if (state != ChunkState::Available) { chunk->setState(state); }
			std::lock_guard testsLock(gTestsMutex);
			disk_.chunks().insert(chunk);
		}
		if (state == ChunkState::Available) { hddChunkRelease(chunk); }
		return chunk;
	}

	MessageBuffer query(const std::vector<uint64_t> &ids = {kChunkId}) {
		auto request = matocs::queryChunks::build(kGeneration, ids);
		removeHeaderInPlace(request);
		masterConn_.queryChunks(request);
		EXPECT_FALSE(masterConn_.isOutputQueueEmpty());
		if (masterConn_.isOutputQueueEmpty()) { return {}; }
		auto response = popNextPacket();
		verifyHeader(response, SAU_CSTOMA_QUERY_CHUNKS);
		removeHeaderInPlace(response);
		return response;
	}

	struct QueryReply {
		std::vector<ChunkWithVersionAndType> found;
		std::vector<ChunkWithType> busy;
		uint8_t discoveryReady = 0;
	};

	QueryReply decode(const MessageBuffer &response,
	                  const std::vector<uint64_t> &expectedIds = {kChunkId}) {
		uint64_t generation = 0;
		std::vector<uint64_t> ids;
		QueryReply reply;
		cstoma::queryChunks::deserialize(response, generation, ids, reply.found, reply.busy,
		                                 reply.discoveryReady);
		EXPECT_EQ(generation, kGeneration);
		EXPECT_EQ(ids, expectedIds);
		return reply;
	}

	std::vector<ChunkWithVersionAndType> found(const MessageBuffer &response,
	                                           const std::vector<uint64_t> &expectedIds = {
	                                               kChunkId}) {
		return decode(response, expectedIds).found;
	}
};

TEST_F(MasterConnQueryTests, AvailablePartReportsItsCurrentVersion) {
	ASSERT_NE(addPart(ChunkState::Available), nullptr);
	const auto parts = found(query());
	ASSERT_EQ(parts.size(), 1U);
	EXPECT_EQ(parts.front(), ChunkWithVersionAndType(kChunkId, kVersion, ChunkPartType()));
}

TEST_F(MasterConnQueryTests, MissingIdsAreEchoedWithoutInventingLocations) {
	const std::vector<uint64_t> ids{kChunkId, kChunkId + 1};
	EXPECT_TRUE(found(query(ids), ids).empty());
}

TEST_F(MasterConnQueryTests, BusyPartIsDistinguishableFromAGenuineMiss) {
	const auto missing = query();
	auto *part = addPart(ChunkState::Locked);
	ASSERT_NE(part, nullptr);
	const auto busy = query();

	// The master must not accept a temporarily locked, unreported copy as absent
	// when deciding whether discovery permits a version-changing mutation.
	EXPECT_NE(busy, missing) << "busy and absent parts currently produce identical replies";
	const auto reply = decode(busy);
	EXPECT_TRUE(reply.found.empty());
	ASSERT_EQ(reply.busy.size(), 1U);
	EXPECT_EQ(reply.busy.front().id, kChunkId);
	EXPECT_EQ(reply.busy.front().type, ChunkPartType());
	EXPECT_EQ(part->state(), ChunkState::Locked);
}

TEST_F(MasterConnQueryTests, MixedEcReplyDistinguishesBusyTypeFromMissingType) {
	const auto availableType = slice_traits::ec::ChunkPartType(3, 2, 0);
	const auto busyType = slice_traits::ec::ChunkPartType(3, 2, 1);
	ASSERT_NE(addPart(ChunkState::Available, availableType), nullptr);
	const auto missingType = query();
	ASSERT_NE(addPart(ChunkState::Locked, busyType), nullptr);
	const auto busy = query();

	// A positive answer for one EC type must not hide uncertainty about another
	// type of the same chunk ID. Preserve the usable part in that partial reply.
	EXPECT_NE(busy, missingType) << "a found EC part hides a second, busy part";
	const auto reply = decode(busy);
	ASSERT_EQ(reply.found.size(), 1U);
	EXPECT_EQ(reply.found.front(), ChunkWithVersionAndType(kChunkId, kVersion, availableType));
	ASSERT_EQ(reply.busy.size(), 1U);
	EXPECT_EQ(reply.busy.front().id, kChunkId);
	EXPECT_EQ(reply.busy.front().type, busyType);
}

TEST_F(MasterConnQueryTests, CompletedDeletionIsAGenuineMiss) {
	const auto missing = query();
	ASSERT_NE(addPart(ChunkState::Deleted), nullptr);
	EXPECT_EQ(query(), missing);
}

TEST_F(MasterConnQueryTests, PendingDeletionRemainsUnresolved) {
	ASSERT_NE(addPart(ChunkState::ToBeDeleted), nullptr);
	const auto reply = decode(query());
	EXPECT_TRUE(reply.found.empty());
	ASSERT_EQ(reply.busy.size(), 1U);
	EXPECT_EQ(reply.busy.front().id, kChunkId);
	EXPECT_EQ(reply.busy.front().type, ChunkPartType());
}

TEST_F(MasterConnQueryTests, ReleasedPartReportsItsFreshVersionOnRetry) {
	auto *part = addPart(ChunkState::Locked);
	ASSERT_NE(part, nullptr);
	EXPECT_TRUE(found(query()).empty());
	{
		std::lock_guard lock(gChunksMapMutex);
		part->setVersion(kVersion + 1);
	}
	hddChunkRelease(part);

	const auto parts = found(query());
	ASSERT_EQ(parts.size(), 1U);
	EXPECT_EQ(parts.front(), ChunkWithVersionAndType(kChunkId, kVersion + 1, ChunkPartType()));
	EXPECT_TRUE(decode(query()).busy.empty());
}

}  // namespace

// Identity replies distinguish an unscanned miss from a completed scan.
TEST_F(MasterConnQueryTests, ReplyToAnIdentityServerSaysWhetherTheStartupScanHadEnded) {
	const auto scanEndedInReply = [&] {
		uint64_t generation = 0;
		std::vector<uint64_t> ids;
		std::vector<ChunkWithVersionAndType> found;
		std::vector<ChunkWithType> busy;
		uint8_t scanEnded = 0xFF;
		cstoma::queryChunks::deserialize(query(), generation, ids, found, busy, scanEnded);
		EXPECT_EQ(generation, kGeneration);
		EXPECT_TRUE(found.empty());
		return scanEnded;
	};

	// Inventory peers also return an empty result while scanning.
	gScansInProgress.store(1);
	EXPECT_TRUE(found(query()).empty());

	masterConn_.setSendInventory(false);
	EXPECT_EQ(scanEndedInReply(), 0);
	gScansInProgress.store(0);
	EXPECT_EQ(scanEndedInReply(), 1);
}

// Both inventory and identity connections must distinguish an unscanned miss.
TEST_F(MasterConnQueryTests, BothBackendsReceiveScanReadiness) {
	for (const bool sendInventory : {true, false}) {
		masterConn_.setSendInventory(sendInventory);
		gScansInProgress.store(1);
		const auto scanning = decode(query());
		EXPECT_TRUE(scanning.found.empty());
		EXPECT_EQ(scanning.discoveryReady, 0);
		gScansInProgress.store(0);
		const auto completed = decode(query());
		EXPECT_TRUE(completed.found.empty());
		EXPECT_EQ(completed.discoveryReady, 1);
	}
}

TEST_F(MasterConnQueryTests, AvailablePartsRemainVisibleWhileScanning) {
	ASSERT_NE(addPart(ChunkState::Available), nullptr);
	gScansInProgress.store(1);
	const auto reply = decode(query());
	gScansInProgress.store(0);
	ASSERT_EQ(reply.found.size(), 1U);
	EXPECT_EQ(reply.found.front(), ChunkWithVersionAndType(kChunkId, kVersion, ChunkPartType()));
	EXPECT_EQ(reply.discoveryReady, 0);
}
