/*
   Copyright 2026      Leil Storage OÜ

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

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "common/event_loop.h"
#include "common/goal.h"
#include "common/saunafs_version.h"
#include "common/slice_traits.h"
#include "common/sockets.h"
#include "config/cfg.h"
#include "errors/leil_error_codes.h"
#include "master/chunk_operations_in_memory.h"
#include "master/chunks.h"
#include "master/chunkserver_db.h"
#include "master/filesystem.h"
#include "master/filesystem_node.h"
#include "master/filesystem_operations.h"
#include "master/matocsserv.h"
#include "protocol/cstoma.h"
#include "protocol/matocs.h"
#include "unittests/packet.h"

// Exercise the existing packet handlers while keeping the connection definition private.
void matocsserv_sau_register_host(matocsserventry *, const std::vector<uint8_t> &);
void matocsserv_sau_register_chunks(matocsserventry *, const std::vector<uint8_t> &);
void matocsserv_sau_register_space(matocsserventry *, const std::vector<uint8_t> &);
void matocsserv_sau_register_chunks_end(matocsserventry *, const std::vector<uint8_t> &);
void matocsserv_pull_registration_budget_tick();
void matocsserv_flush_chunk_queries();
void matocsserv_pending_chunk_queries_check();
void matocsserv_serve(const std::vector<pollfd> &);

// A chunkserver drops the connection on any packet larger than
// kMaxMasterToChunkserverPacketSize, so the master must never build a
// SAU_MATOCS_QUERY_CHUNKS packet past it. The number of chunks waiting on a
// location is bounded only by ON_DEMAND_CHUNK_QUERY_LIMIT (10000 by default),
// and at eight bytes an id that is eight times the packet limit.
//
// The system tests cannot reach this: a batch only fills with chunks blocked
// between two event-loop iterations, and the loop flushes constantly, so
// filling one takes a cluster's worth of clients blocking at the same instant.
// Measured on a four-mount setup with 1600 concurrent readers, the largest
// batch observed was six ids. Hence the unit test.

namespace {

/// Size of the packet the master would actually put on the wire for \p ids.
size_t serializedQueryPacketSize(const std::vector<uint64_t> &ids) {
	MessageBuffer packet;
	matocs::queryChunks::serialize(packet, 1, ids);
	return packet.size();
}

std::vector<uint64_t> makeChunkIds(size_t count) {
	std::vector<uint64_t> ids(count);
	std::iota(ids.begin(), ids.end(), 1);
	return ids;
}

}  // namespace

TEST(PromotionMutationGuardTest, RefusesVersionMovesUntilFixedDeadline) {
	PromotionMutationGuard guard;
	const SteadyTimePoint start = SteadyTimePoint{} + std::chrono::seconds(100);
	ChunkMutationPlan plan;
	plan.chunkId = plan.targetChunkId = 17;
	plan.chunkVersion = 3;
	plan.targetVersion = 4;
	EXPECT_FALSE(guard.blocks(plan, start));
	guard.start(std::chrono::seconds(15), 18, start);
	EXPECT_TRUE(guard.blocks(plan, start + std::chrono::seconds(14)));
	EXPECT_FALSE(guard.blocks(plan, start + std::chrono::seconds(15)));
}

TEST(PromotionMutationGuardTest, LeavesCreatesLocksAndFailuresAloneButProtectsECZeroing) {
	PromotionMutationGuard guard;
	const SteadyTimePoint start = SteadyTimePoint{} + std::chrono::seconds(100);
	guard.start(std::chrono::seconds(15), 18, start);
	ChunkMutationPlan plan;
	plan.targetChunkId = 17;
	plan.targetVersion = 1;
	EXPECT_FALSE(guard.blocks(plan, start));
	plan.chunkId = 17;
	plan.chunkVersion = 1;
	EXPECT_FALSE(guard.blocks(plan, start));
	plan.status = SAUNAFS_ERROR_LOCKED;
	EXPECT_FALSE(guard.blocks(plan, start));
	plan.status = SAUNAFS_ERROR_NOTPOSSIBLE;
	EXPECT_TRUE(guard.blocks(plan, start));
	EXPECT_FALSE(guard.blocks(plan, start + std::chrono::seconds(15)));
}

TEST(PromotionMutationGuardTest, AllowsNewChunksToChangeVersionAndTruncateDuringTheWindow) {
	PromotionMutationGuard guard;
	const SteadyTimePoint start = SteadyTimePoint{} + std::chrono::seconds(100);
	guard.start(std::chrono::seconds(15), 18, start);
	ChunkMutationPlan plan;
	plan.chunkVersion = 1;
	plan.targetVersion = 2;
	// Test the first new ID and a later one, after their creation has completed.
	for (uint64_t id : {uint64_t{18}, uint64_t{19}}) {
		plan.chunkId = plan.targetChunkId = id;
		plan.status = SAUNAFS_STATUS_OK;
		EXPECT_FALSE(guard.blocks(plan, start));
		plan.status = SAUNAFS_ERROR_NOTPOSSIBLE;
		EXPECT_FALSE(guard.blocks(plan, start));
	}
}

TEST(PromotionMutationGuardTest, ProtectsFormerlyNewChunksAfterAnotherActivation) {
	PromotionMutationGuard guard;
	const SteadyTimePoint start = SteadyTimePoint{} + std::chrono::seconds(100);
	ChunkMutationPlan plan;
	plan.chunkId = plan.targetChunkId = 18;
	plan.chunkVersion = 1;
	plan.targetVersion = 2;
	guard.start(std::chrono::seconds(15), 18, start);
	EXPECT_FALSE(guard.blocks(plan, start));

	// Another promotion must protect chunks created under the previous master.
	const auto nextActivation = start + std::chrono::seconds(30);
	guard.start(std::chrono::seconds(15), 19, nextActivation);
	EXPECT_TRUE(guard.blocks(plan, nextActivation));
	EXPECT_FALSE(guard.blocks(plan, nextActivation + std::chrono::seconds(15)));
}

TEST(PromotionMutationGuardTest, KeepsProtectionWhenIdsAreNotMonotonic) {
	PromotionMutationGuard guard;
	const SteadyTimePoint start = SteadyTimePoint{} + std::chrono::seconds(100);
	guard.start(std::chrono::seconds(15), 0, start);
	ChunkMutationPlan plan;
	plan.chunkId = plan.targetChunkId = 18;
	plan.chunkVersion = 1;
	plan.targetVersion = 2;
	EXPECT_TRUE(guard.blocks(plan, start));
	plan.status = SAUNAFS_ERROR_NOTPOSSIBLE;
	EXPECT_TRUE(guard.blocks(plan, start));
}

TEST(MatocsservChunkQuerySplitTests, EmptyInputProducesNoPackets) {
	EXPECT_TRUE(matocsserv_split_chunk_query_ids({}).empty());
}

TEST(MatocsservChunkQuerySplitTests, EverySerializedPacketFitsTheReceiverLimit) {
	// 10000 is ON_DEMAND_CHUNK_QUERY_LIMIT's default, i.e. the largest batch
	// the master can accumulate; the rest bracket the boundary.
	for (const size_t idCount : {size_t{1}, size_t{100}, size_t{1247}, size_t{1248}, size_t{1249},
	                             size_t{5000}, size_t{10000}}) {
		const auto groups = matocsserv_split_chunk_query_ids(makeChunkIds(idCount));

		ASSERT_FALSE(groups.empty()) << "no packets produced for " << idCount << " ids";
		for (const auto &group : groups) {
			EXPECT_FALSE(group.empty()) << "empty packet produced for " << idCount << " ids";
			EXPECT_LE(serializedQueryPacketSize(group), kMaxMasterToChunkserverPacketSize)
			    << "packet over the chunkserver's limit for " << idCount << " ids: the "
			    << "connection would be dropped instead of answering the query";
		}
	}
}

TEST(MatocsservChunkQuerySplitTests, EveryIdIsSentExactlyOnceInOrder) {
	// Splitting must not lose a chunk: an id dropped here is a client left
	// waiting for a location nobody was ever asked about.
	const auto ids = makeChunkIds(10000);
	const auto groups = matocsserv_split_chunk_query_ids(ids);

	std::vector<uint64_t> rejoined;
	for (const auto &group : groups) {
		rejoined.insert(rejoined.end(), group.begin(), group.end());
	}

	EXPECT_EQ(rejoined, ids);
}

TEST(MatocsservChunkQuerySplitTests, PacksIdsRatherThanSendingThemOneByOne) {
	// Splitting per id would be correct but would turn one packet into ten
	// thousand. Anything close to the limit is fine; one id per packet is not.
	const auto groups = matocsserv_split_chunk_query_ids(makeChunkIds(10000));

	ASSERT_FALSE(groups.empty());
	EXPECT_GT(groups.front().size(), 1000U)
	    << "expected the packet budget to be used, got " << groups.front().size() << " ids";
}

TEST(MatocsservChunkRegistrationConfigTests, CapsRecordsInFlightPerChunkserver) {
	EXPECT_EQ(4U, matocsserv_limit_chunk_registration_bulks_in_flight(1000, 4));
	EXPECT_EQ(100U, matocsserv_limit_chunk_registration_bulks_in_flight(1000, 1000));
	EXPECT_EQ(1U, matocsserv_limit_chunk_registration_bulks_in_flight(100000, 2));
}

namespace {

class QueryEvidenceOperations : public ChunkOperationsInMemory {
public:
	bool identity = false;
	unsigned callbacks = 0;
	unsigned registrations = 0;
	bool ready = true;
	uint64_t receivedGeneration = 0;
	std::vector<ChunkWithVersionAndType> found;
	std::vector<ChunkWithType> busy;
	bool requestsChunkserverIdentity() const override { return identity; }
	void gotChunkQueryAnswer(matocsserventry *, uint64_t generation,
	                         const std::vector<uint64_t> &ids,
	                         const std::vector<ChunkWithVersionAndType> &parts,
	                         const std::vector<ChunkWithType> &busyParts,
	                         bool discoveryReady) override {
		EXPECT_EQ(ids, std::vector<uint64_t>{17});
		++callbacks;
		receivedGeneration = generation;
		found = parts;
		busy = busyParts;
		ready = discoveryReady;
	}
	void serverHasChunks(matocsserventry *,
	                     const std::vector<ChunkWithVersionAndType> &parts) override {
		EXPECT_EQ(parts, found);
		++registrations;
	}
};

class MatocsservQueryReplyTest : public ::testing::Test {
protected:
	void SetUp() override {
		previous = std::move(gChunkOperations);
		auto operations = std::make_unique<QueryEvidenceOperations>();
		evidence = operations.get();
		gChunkOperations = std::move(operations);
		connection = matocsserv_test_connection(&server, 1, 9422, SAUNAFS_VERSHEX);
	}
	void TearDown() override {
		matocsserv_test_connection_free(connection);
		gChunkOperations = std::move(previous);
	}
	void deliver(MessageBuffer packet) {
		removeHeaderInPlace(packet);
		matocsserv_got_querychunks(connection, packet);
	}
	csdbentry server{};
	matocsserventry *connection = nullptr;
	QueryEvidenceOperations *evidence = nullptr;
	std::unique_ptr<IChunkOperations> previous;
};

TEST_F(MatocsservQueryReplyTest, LegacyReplyKeepsReadinessUnknownAndPreservesPositiveLocations) {
	const std::vector<ChunkWithVersionAndType> parts{{17, 3, ChunkPartType()}};
	deliver(cstoma::queryChunks::build(42, std::vector<uint64_t>{17}, parts,
	                                   std::vector<ChunkWithType>{}));
	EXPECT_EQ(evidence->callbacks, 1U);
	EXPECT_EQ(evidence->receivedGeneration, 42U);
	EXPECT_FALSE(evidence->ready);
	EXPECT_EQ(evidence->found, parts);
	EXPECT_EQ(evidence->registrations, 1U);
}

TEST_F(MatocsservQueryReplyTest, BothBackendsReceiveTheSameScanningAndBusyEvidence) {
	const std::vector<ChunkWithVersionAndType> parts{{17, 3, ChunkPartType()}};
	const std::vector<ChunkWithType> busy{{17, slice_traits::ec::ChunkPartType(3, 2, 0)}};
	for (const bool identity : {false, true}) {
		evidence->identity = identity;
		for (const uint8_t ready : {uint8_t{0}, uint8_t{1}}) {
			deliver(cstoma::queryChunks::build(42, std::vector<uint64_t>{17}, parts, busy, ready));
			EXPECT_EQ(evidence->ready, ready != 0);
			EXPECT_EQ(evidence->found, parts);
			ASSERT_EQ(evidence->busy.size(), busy.size());
			EXPECT_EQ(evidence->busy.front().id, busy.front().id);
			EXPECT_EQ(evidence->busy.front().type, busy.front().type);
		}
	}
	EXPECT_EQ(evidence->callbacks, 4U);
	// Only the inventory backend registers positive locations directly.
	EXPECT_EQ(evidence->registrations, 2U);
	EXPECT_FALSE(matocsserv_query_chunk_location(17));
}

class InventoryOperations : public ChunkOperationsInMemory {
public:
	bool requestsChunkserverIdentity() const override { return identity; }
	bool identity{false};
};

class MatocsservInventoryTest : public testing::Test {
protected:
	void SetUp() override {
		previousOperations = std::move(gChunkOperations);
		gChunkOperations = std::make_unique<InventoryOperations>();
		previousClusterId = std::exchange(gClusterId, "inventory-test");
		ASSERT_FALSE(matocsserv_has_incomplete_chunk_registration());
	}

	void TearDown() override {
		for (std::size_t index = 0; index < connections.size(); ++index) { disconnect(index); }
		EXPECT_FALSE(matocsserv_has_incomplete_chunk_registration());
		gChunkOperations = std::move(previousOperations);
		gClusterId = std::move(previousClusterId);
	}

	matocsserventry *connect(uint32_t version = kFirstVersionWithPullChunkRegistration,
	                         bool listed = false) {
		const auto port = static_cast<uint16_t>(21000 + connections.size());
		auto *server = matocsserv_test_connection(nullptr, kAddress, port, version, listed);
		connections.push_back(server);
		auto packet = cstoma::registerHost::build(kAddress, port, 60000, version, gClusterId);
		removeHeaderInPlace(packet);
		matocsserv_sau_register_host(server, packet);
		return server;
	}

	void disconnect(std::size_t index) {
		if (connections[index] == nullptr) { return; }
		matocsserv_test_connection_free(std::exchange(connections[index], nullptr));
		csdb_remove_server(kAddress, static_cast<uint16_t>(21000 + index));
	}

	void space(matocsserventry *server) {
		auto packet = cstoma::registerSpace::build(0, 0, 0, 0, 0, 0);
		removeHeaderInPlace(packet);
		matocsserv_sau_register_space(server, packet);
	}

	void end(matocsserventry *server) {
		auto packet = cstoma::registerChunksEnd::build(0);
		removeHeaderInPlace(packet);
		matocsserv_sau_register_chunks_end(server, packet);
	}

	static constexpr uint32_t kAddress = 0x0a000001;
	std::unique_ptr<IChunkOperations> previousOperations;
	std::string previousClusterId;
	std::vector<matocsserventry *> connections;
};

class MatocsservRegistrationCreditTest : public MatocsservInventoryTest {
protected:
	void SetUp() override {
		MatocsservInventoryTest::SetUp();
		// Start a fresh budget window, then keep the cached event-loop time fixed.
		eventloop_updatetime();
		const auto previousSecond = eventloop_time();
		while (eventloop_time() == previousSecond) {
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			eventloop_updatetime();
		}
	}

	matocsserventry *peer() {
		auto *server = connect(kFirstVersionWithPullChunkRegistration, true);
		matocsserv_test::take_output_packets(server);
		return server;
	}

	static void bulk(matocsserventry *server) {
		auto packet = cstoma::registerChunks::build(std::vector<ChunkWithVersionAndType>{});
		removeHeaderInPlace(packet);
		matocsserv_sau_register_chunks(server, packet);
	}

	static uint32_t credits(matocsserventry *server) {
		uint32_t total = 0;
		for (auto &packet : matocsserv_test::take_output_packets(server)) {
			verifyHeader(packet, SAU_MATOCS_REGISTER_CHUNKS_CREDIT);
			removeHeaderInPlace(packet);
			uint32_t granted = 0;
			matocs::registerChunksCredit::deserialize(packet, granted);
			total += granted;
		}
		return total;
	}
};

class MatocsservQueryAccountingTest : public MatocsservInventoryTest {
protected:
	void SetUp() override {
		MatocsservInventoryTest::SetUp();
		first = connect(kFirstVersionWithPullChunkRegistration, true);
		second = connect(kFirstVersionWithPullChunkRegistration, true);
		matocsserv_test::take_output_packets(first);
		matocsserv_test::take_output_packets(second);
	}

	uint64_t start(uint64_t chunkId) {
		EXPECT_TRUE(matocsserv_query_chunk_location(chunkId));
		matocsserv_flush_chunk_queries();
		uint64_t generation = 0;
		for (auto *server : {first, second}) {
			auto packets = matocsserv_test::take_output_packets(server);
			EXPECT_EQ(packets.size(), 1U);
			if (packets.empty()) { continue; }
			verifyHeader(packets.front(), SAU_MATOCS_QUERY_CHUNKS);
			removeHeaderInPlace(packets.front());
			uint64_t peerGeneration = 0;
			std::vector<uint64_t> ids;
			matocs::queryChunks::deserialize(packets.front(), peerGeneration, ids);
			EXPECT_EQ(ids, std::vector<uint64_t>{chunkId});
			if (generation != 0) { EXPECT_EQ(peerGeneration, generation); }
			generation = peerGeneration;
		}
		return generation;
	}

	void reply(matocsserventry *server, uint64_t chunkId, uint64_t generation) {
		auto packet = cstoma::queryChunks::build(
		    generation, std::vector<uint64_t>{chunkId}, std::vector<ChunkWithVersionAndType>{},
		    std::vector<ChunkWithType>{}, uint8_t{1});
		removeHeaderInPlace(packet);
		matocsserv_got_querychunks(server, packet);
	}

	void expectStillPending(uint64_t chunkId) {
		// Joining the same attempt must not send another query to either peer.
		EXPECT_TRUE(matocsserv_query_chunk_location(chunkId));
		matocsserv_flush_chunk_queries();
		EXPECT_TRUE(matocsserv_test::take_output_packets(first).empty());
		EXPECT_TRUE(matocsserv_test::take_output_packets(second).empty());
	}

	matocsserventry *first = nullptr;
	matocsserventry *second = nullptr;
};

}  // namespace

TEST_F(MatocsservQueryAccountingTest, ZeroReplyCountRecoversAndAllowsTheSameChunkAgain) {
	const auto generation = start(17);
	matocsserv_test::clear_chunk_query_reply_count(17);
	reply(first, 17, generation);
	EXPECT_FALSE(matocsserv_is_killed(first));
	EXPECT_FALSE(matocsserv_is_killed(second));

	// Both peers must receive a fresh attempt, including the peer which never answered.
	const auto nextGeneration = start(17);
	EXPECT_NE(nextGeneration, generation);
	reply(second, 17, generation);
	expectStillPending(17);
	reply(first, 17, nextGeneration);
	reply(second, 17, nextGeneration);
}

TEST_F(MatocsservQueryAccountingTest, ZeroReplyCountLeavesOtherQueriesPending) {
	const auto generation = start(17);
	const auto otherGeneration = start(18);
	matocsserv_test::clear_chunk_query_reply_count(17);
	reply(first, 17, generation);

	// Recovery is limited to chunk 17; neither a late nor duplicate reply can finish 18.
	reply(second, 17, generation);
	reply(first, 18, otherGeneration);
	reply(first, 18, otherGeneration);
	expectStillPending(18);
	reply(second, 18, otherGeneration);
	const auto nextGeneration = start(18);
	EXPECT_NE(nextGeneration, otherGeneration);
	reply(first, 18, nextGeneration);
	reply(second, 18, nextGeneration);
}

TEST_F(MatocsservInventoryTest, PullSpaceKeepsDiscoveryOpenUntilEnd) {
	auto *server = connect();
	ASSERT_FALSE(matocsserv_is_killed(server));
	ASSERT_TRUE(matocsserv_has_incomplete_chunk_registration());
	space(server);
	EXPECT_TRUE(matocsserv_has_incomplete_chunk_registration());
	end(server);
	EXPECT_FALSE(matocsserv_has_incomplete_chunk_registration());
	// Duplicate completion and later space updates must not decrement twice.
	end(server);
	space(server);
	EXPECT_FALSE(matocsserv_has_incomplete_chunk_registration());
}

TEST_F(MatocsservRegistrationCreditTest, GrantsInitialAndReplacementCreditsFairly) {
	auto *first = peer();
	auto *second = peer();
	space(first);
	space(second);

	// Each peer receives its default four-bulk allowance, one credit per tick.
	for (unsigned tick = 0; tick < 4; ++tick) {
		matocsserv_pull_registration_budget_tick();
		EXPECT_EQ(credits(first), 1U);
		EXPECT_EQ(credits(second), 1U);
	}
	matocsserv_pull_registration_budget_tick();
	EXPECT_EQ(credits(first), 0U);
	EXPECT_EQ(credits(second), 0U);

	bulk(first);
	matocsserv_pull_registration_budget_tick();
	EXPECT_EQ(credits(first), 1U);
	EXPECT_EQ(credits(second), 0U);
}

TEST_F(MatocsservRegistrationCreditTest, PullEndDiscardsCreditsWhileAnotherPeerRegisters) {
	auto *finished = peer();
	auto *registering = peer();
	space(finished);
	end(finished);
	EXPECT_TRUE(matocsserv_inventory_complete(finished));
	ASSERT_TRUE(matocsserv_has_incomplete_chunk_registration());

	// Repeated completion, later space reports and bulks cannot revive the debt.
	end(finished);
	space(finished);
	bulk(finished);
	matocsserv_pull_registration_budget_tick();
	EXPECT_EQ(credits(finished), 0U);
	EXPECT_EQ(credits(registering), 0U);

	space(registering);
	matocsserv_pull_registration_budget_tick();
	EXPECT_EQ(credits(finished), 0U);
	EXPECT_EQ(credits(registering), 1U);
}

TEST_F(MatocsservRegistrationCreditTest, PushFallbackDiscardsDeferredInitialCredits) {
	auto *fallback = peer();
	auto *registering = peer();
	// Chunks before SPACE identify a push stream despite the master's START.
	bulk(fallback);
	space(fallback);
	EXPECT_TRUE(matocsserv_inventory_complete(fallback));
	ASSERT_TRUE(matocsserv_has_incomplete_chunk_registration());

	space(fallback);
	bulk(fallback);
	space(registering);
	matocsserv_pull_registration_budget_tick();
	EXPECT_EQ(credits(fallback), 0U);
	EXPECT_EQ(credits(registering), 1U);
}

TEST_F(MatocsservRegistrationCreditTest, CreditDeliveryResumesAfterDisconnectAndIdleTicks) {
	auto *disconnected = peer();
	space(disconnected);
	disconnect(0);
	ASSERT_FALSE(matocsserv_has_incomplete_chunk_registration());
	matocsserv_pull_registration_budget_tick();

	auto *finished = peer();
	space(finished);
	end(finished);
	ASSERT_FALSE(matocsserv_has_incomplete_chunk_registration());
	matocsserv_pull_registration_budget_tick();
	EXPECT_EQ(credits(finished), 0U);

	auto *fresh = peer();
	space(fresh);
	for (unsigned tick = 0; tick < 4; ++tick) {
		matocsserv_pull_registration_budget_tick();
		EXPECT_EQ(credits(fresh), 1U);
		EXPECT_EQ(credits(finished), 0U);
	}
	matocsserv_pull_registration_budget_tick();
	EXPECT_EQ(credits(fresh), 0U);
}

TEST_F(MatocsservInventoryTest, LegacySpaceRemovesOnlyTheUnqueryableInventory) {
	auto *legacy = connect(saunafsVersion(5, 12, 0));
	auto *current = connect();
	ChunkMutationPlan plan;
	plan.chunkId = plan.targetChunkId = 17;
	plan.chunkVersion = 3;
	plan.targetVersion = 4;
	ChunkMutationDiscovery discovery;
	ASSERT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_ERROR_NOCHUNKSERVERS);
	discovery.complete = true;
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_ERROR_NOCHUNKSERVERS);

	space(legacy);
	ASSERT_TRUE(matocsserv_has_incomplete_chunk_registration());
	discovery.complete = true;
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_STATUS_OK);
	end(current);
	EXPECT_FALSE(matocsserv_has_incomplete_chunk_registration());
}

TEST_F(MatocsservInventoryTest, DisconnectClearsUnfinishedInventories) {
	connect(saunafsVersion(5, 12, 0));
	connect();
	disconnect(0);
	EXPECT_TRUE(matocsserv_has_incomplete_chunk_registration());
	disconnect(1);
	EXPECT_FALSE(matocsserv_has_incomplete_chunk_registration());
}

TEST_F(MatocsservInventoryTest, UnansweredDiscoveryRemainsRefusedAfterLastPeerDisconnects) {
	connect();
	ChunkMutationPlan plan;
	plan.chunkId = plan.targetChunkId = 17;
	plan.chunkVersion = 3;
	plan.targetVersion = 4;
	ChunkMutationDiscovery discovery;
	ASSERT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_ERROR_NOCHUNKSERVERS);

	disconnect(0);
	ASSERT_FALSE(matocsserv_has_incomplete_chunk_registration());
	// Rechecking the same request must not turn its lost reply into confirmation.
	for (unsigned attempt = 0; attempt < 2; ++attempt) {
		EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery),
		          SAUNAFS_ERROR_NOCHUNKSERVERS);
	}
	ChunkMutationDiscovery freshRequest;
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, freshRequest), SAUNAFS_STATUS_OK);
}

TEST_F(MatocsservInventoryTest, UnansweredDiscoveryStillAllowsNewAllocation) {
	connect();
	ChunkMutationPlan plan;
	plan.chunkId = plan.targetChunkId = 17;
	plan.chunkVersion = 3;
	plan.targetVersion = 4;
	ChunkMutationDiscovery discovery;
	ASSERT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_ERROR_NOCHUNKSERVERS);
	disconnect(0);

	// The replay may find a different plan. A new allocation needs no inventory evidence.
	plan.chunkId = 0;
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_STATUS_OK);
}

TEST_F(MatocsservInventoryTest, RepairDestinationsFollowTheRegisteringPeerPolicy) {
	auto *complete = connect(kFirstVersionWithPullChunkRegistration, true);
	auto *registering = connect(kFirstVersionWithPullChunkRegistration, true);
	for (auto *server : {complete, registering}) {
		// Pull peers report capacity before their inventories finish.
		auto packet = cstoma::registerSpace::build(1ULL << 30, 100ULL << 30, 0, 0, 0, 0);
		removeHeaderInPlace(packet);
		matocsserv_sau_register_space(server, packet);
	}
	end(complete);
	ASSERT_TRUE(matocsserv_has_incomplete_chunk_registration());

	const auto destinations = [](RegisteringReplicationDestinations policy, int &unavailable) {
		std::vector<matocsserventry *> servers;
		int totalMatching = 0;
		int returnedMatching = 0;
		matocsserv_getservers_lessrepl(MediaLabel::kWildcard, kFirstECVersion, 10, {}, servers,
		                               totalMatching, returnedMatching, unavailable, policy);
		std::sort(servers.begin(), servers.end());
		return servers;
	};
	auto both = std::vector<matocsserventry *>{complete, registering};
	std::sort(both.begin(), both.end());

	int unavailable = -1;
	EXPECT_EQ(destinations(RegisteringReplicationDestinations::kAllowed, unavailable), both);
	EXPECT_EQ(unavailable, 0);
	// A peer that answered the chunk's query is a safe destination.
	EXPECT_EQ(destinations(RegisteringReplicationDestinations::kQueryableOnly, unavailable), both);
	EXPECT_EQ(unavailable, 0);
	// Without an answer, the registering peer is treated like a busy one.
	EXPECT_EQ(destinations(RegisteringReplicationDestinations::kExcluded, unavailable),
	          std::vector<matocsserventry *>{complete});
	EXPECT_EQ(unavailable, 1);
}

TEST_F(MatocsservInventoryTest, IdentityRegistrationDoesNotRequireAnInventory) {
	static_cast<InventoryOperations *>(gChunkOperations.get())->identity = true;
	auto *server = connect(kFirstVersionWithChunkserverIdentity);
	ASSERT_FALSE(matocsserv_is_killed(server));
	EXPECT_FALSE(matocsserv_has_incomplete_chunk_registration());
}

TEST_F(MatocsservInventoryTest, RejectedHostDoesNotOpenDiscovery) {
	auto *server = connect(kFirstECVersion - 1);
	EXPECT_TRUE(matocsserv_is_killed(server));
	EXPECT_FALSE(matocsserv_has_incomplete_chunk_registration());
}

namespace {

class TwoCopiesFilesystemOperations : public FilesystemOperationsBase {
public:
	explicit TwoCopiesFilesystemOperations(unsigned copies = 2)
	    : FilesystemOperationsBase(std::make_unique<FilesystemNodeOperationsBase>()),
	      goal_("2") {
		Goal::Slice slice{Goal::Slice::Type(Goal::Slice::Type::kStandard)};
		slice[0][MediaLabel::kWildcard] = copies;
		goal_.setSlice(slice);
	}

	const Goal &getGoalDefinition(uint8_t) const override { return goal_; }

private:
	Goal goal_;
};

/// Background repair of chunk 17, which wants two copies and has one on a chunkserver that
/// finished registering, while other chunkservers are still sending their inventories.
class RepairDiscoveryTest : public MatocsservInventoryTest {
protected:
	void SetUp() override {
		MatocsservInventoryTest::SetUp();
		std::ofstream(configPath) << "OPERATIONS_DELAY_INIT = 0\nOPERATIONS_DELAY_DISCONNECT = 0\n";
		ASSERT_EQ(cfg_load(configPath.c_str(), 0), 0);
		eventloop_updatetime();
		const uint32_t takeover = eventloop_time();
		ASSERT_EQ(chunk_strinit(), 1);
		// Repair starts in the first second after the master took over.
		while (eventloop_time() <= takeover) {
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			eventloop_updatetime();
		}
		previousFilesystem = std::move(gFSOperations);
		gFSOperations = std::make_unique<TwoCopiesFilesystemOperations>();
		chunk_invalidate_goal_cache();
		chunk_create_with_goal_counters(kChunkId, kVersion, {{1, 1}}, 0, 0);
		holder = peer(true);
		chunk_server_has_chunk(holder, kChunkId, kVersion, ChunkPartType());
	}

	void TearDown() override {
		// Use production disconnect accounting for listed peers, including pending
		// query targets and replication counters, before the next test reuses IDs.
		for (std::size_t index = 0; index < connections.size(); ++index) { retirePeer(index); }
		MatocsservInventoryTest::TearDown();
		// Peers are gone, so any query still queued resolves without targets.
		matocsserv_flush_chunk_queries();
		chunk_unload();
		chunk_invalidate_goal_cache();
		gFSOperations = std::move(previousFilesystem);
		cfg_term();
		std::remove(configPath.c_str());
	}

	void retirePeer(std::size_t index) {
		if (connections[index] == nullptr) { return; }
		matocsserv_request_disconnect(std::exchange(connections[index], nullptr));
		matocsserv_serve(std::vector<pollfd>(1));
		csdb_remove_server(kAddress, static_cast<uint16_t>(21000 + index));
	}

	/// A pull-registering chunkserver that has reported its capacity.
	matocsserventry *peer(bool inventoryComplete) {
		auto *server = connect(kFirstVersionWithPullChunkRegistration, true);
		auto packet = cstoma::registerSpace::build(1ULL << 30, 100ULL << 30, 0, 0, 0, 0);
		removeHeaderInPlace(packet);
		matocsserv_sau_register_space(server, packet);
		if (inventoryComplete) { end(server); }
		matocsserv_test::take_output_packets(server);
		return server;
	}

	static std::vector<std::vector<uint8_t>> packetsOfType(matocsserventry *server,
	                                                       PacketHeader::Type type) {
		std::vector<std::vector<uint8_t>> matching;
		for (auto &packet : matocsserv_test::take_output_packets(server)) {
			PacketHeader header;
			deserializePacketHeader(packet, header);
			if (header.type == type) { matching.push_back(std::move(packet)); }
		}
		return matching;
	}

	/// Generation of the location query this chunkserver received. Returns 0 if none.
	static uint64_t queried(matocsserventry *server) {
		auto packets = packetsOfType(server, SAU_MATOCS_QUERY_CHUNKS);
		if (packets.empty()) { return 0; }
		EXPECT_EQ(packets.size(), 1U);
		removeHeaderInPlace(packets.front());
		uint64_t generation = 0;
		std::vector<uint64_t> ids;
		matocs::queryChunks::deserialize(packets.front(), generation, ids);
		EXPECT_EQ(ids, std::vector<uint64_t>{kChunkId});
		return generation;
	}

	static std::size_t replications(matocsserventry *server) {
		return packetsOfType(server, SAU_MATOCS_REPLICATE_CHUNK).size();
	}

	static void answer(matocsserventry *server, uint64_t generation, bool holdsCopy,
	                   bool scanned = true) {
		std::vector<ChunkWithVersionAndType> parts;
		if (holdsCopy) { parts.push_back({kChunkId, kVersion, ChunkPartType()}); }
		auto packet = cstoma::queryChunks::build(generation, std::vector<uint64_t>{kChunkId},
		                                         parts, std::vector<ChunkWithType>{},
		                                         static_cast<uint8_t>(scanned ? 1 : 0));
		removeHeaderInPlace(packet);
		matocsserv_got_querychunks(server, packet);
	}

	/// Plans repair once and returns the generation of the query sent to @p registering.
	static uint64_t planAndExpectQuery(matocsserventry *registering) {
		chunk_test_plan_jobs(kChunkId, kServerCount);
		matocsserv_flush_chunk_queries();
		const uint64_t generation = queried(registering);
		EXPECT_NE(generation, 0U);
		return generation;
	}

	static std::size_t knownCopies() {
		std::vector<ChunkPartLocation> parts;
		EXPECT_EQ(chunk_get_mutation_parts(kChunkId, kVersion, parts, 255), SAUNAFS_STATUS_OK);
		return parts.size();
	}

	static constexpr uint64_t kChunkId = 17;
	static constexpr uint32_t kVersion = 1;
	static constexpr uint16_t kServerCount = 3;
	matocsserventry *holder = nullptr;
	std::unique_ptr<IFilesystemOperations> previousFilesystem;
	const std::string configPath = ::testing::TempDir() + "repair_discovery_test.cfg";
};

/// A and B have completed inventories and already hold the two required copies.
class ScanningMutationDiscoveryTest : public RepairDiscoveryTest {
protected:
	void SetUp() override {
		RepairDiscoveryTest::SetUp();
		secondHolder = peer(true);
		ASSERT_EQ(chunk_replace_part_locations(
		              kChunkId, kVersion, 0, 0,
		              {{matocsserv_get_csdb(holder), {}}, {matocsserv_get_csdb(secondHolder), {}}},
		              255, {{1, 1}}, true),
		          SAUNAFS_STATUS_OK);
	}

	static ChunkMutationPlan mutationPlan() { return chunk_plan_modify(kChunkId, 0, 1, false, 0); }
	matocsserventry *secondHolder = nullptr;
};

class LegacyMutationDiscoveryTest : public RepairDiscoveryTest {
protected:
	void SetUp() override {
		RepairDiscoveryTest::SetUp();
		secondHolder = peer(true);
		legacy = connect(saunafsVersion(5, 12, 0), true);
		ASSERT_EQ(chunk_replace_part_locations(
		              kChunkId, kVersion, 0, 0,
		              {{matocsserv_get_csdb(holder), {}}, {matocsserv_get_csdb(secondHolder), {}}},
		              255, {{1, 1}}, true),
		          SAUNAFS_STATUS_OK);
	}
	static ChunkMutationPlan mutationPlan() { return chunk_plan_modify(kChunkId, 0, 1, false, 0); }
	matocsserventry *secondHolder = nullptr;
	matocsserventry *legacy = nullptr;
};

class CountingTwoCopiesFilesystemOperations : public TwoCopiesFilesystemOperations {
public:
	const Goal &getGoalDefinition(uint8_t goal) const override {
		++goalLookups;
		return TwoCopiesFilesystemOperations::getGoalDefinition(goal);
	}
	mutable unsigned goalLookups = 0;
};

}  // namespace

TEST_F(ScanningMutationDiscoveryTest, FullGoalDoesNotWaitForAnUnrelatedModernInventory) {
	peer(false);  // C has connected, but has not finished reporting its inventory.
	ASSERT_TRUE(matocsserv_has_incomplete_chunk_registration());
	for (const auto &plan :
	     {mutationPlan(), chunk_plan_truncate(kChunkId, 0, 1000, 1, false, false)}) {
		ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
		ASSERT_TRUE(chunk_mutation_has_full_goal(plan));
		ChunkMutationDiscovery discovery;
		EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_STATUS_OK);
	}
}

TEST_F(ScanningMutationDiscoveryTest, FullGoalSurvivesAnUnreadyReplyFromAnUnrelatedPeer) {
	auto *scanning = peer(false);
	const auto plan = mutationPlan();
	ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
	ASSERT_TRUE(chunk_mutation_has_full_goal(plan));

	// Exercise the real reply handler. C's unfinished scan supplies no negative
	// evidence, but A and B already meet the full goal without any copy from C.
	ASSERT_TRUE(matocsserv_query_chunk_location(kChunkId, true));
	matocsserv_flush_chunk_queries();
	const auto generation = queried(scanning);
	ASSERT_NE(generation, 0U);
	answer(scanning, generation, false, false);
	ASSERT_EQ(knownCopies(), 2U);
	ASSERT_TRUE(matocsserv_has_incomplete_chunk_registration());

	ChunkMutationDiscovery discovery{kChunkId, kVersion,
	                                 matocsserv_get_chunk_query_connection_generation(), false};
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_STATUS_OK);
}

TEST_F(ScanningMutationDiscoveryTest, UnderGoalWaitsBeforeUsingOnlyKnownCopies) {
	auto *scanning = peer(false);
	chunk_lost(secondHolder, kChunkId, {});
	const auto plan = mutationPlan();
	ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
	ASSERT_FALSE(chunk_mutation_has_full_goal(plan));

	ChunkMutationDiscovery discovery;
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_ERROR_NOCHUNKSERVERS);
	ASSERT_TRUE(matocsserv_query_chunk_location(kChunkId, true));
	matocsserv_flush_chunk_queries();
	const auto generation = queried(scanning);
	ASSERT_NE(generation, 0U);
	answer(scanning, generation, false, false);

	// An unready reply alone is not permission to change A's version.
	EXPECT_EQ(knownCopies(), 1U);
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_ERROR_NOCHUNKSERVERS);
	ChunkPartState part;
	ASSERT_TRUE(chunk_get_part_state(holder, kChunkId, {}, part));
	EXPECT_EQ(part.chunkVersion, kVersion);
	EXPECT_EQ(part.partVersion, kVersion);

	// After the scan-only wait expires, the ordinary writable plan can proceed.
	discovery.scanWaitExpired = true;
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_STATUS_OK);
	EXPECT_FALSE(discovery.complete);
}

TEST_F(ScanningMutationDiscoveryTest, ScanOnlyWriteQueryWaitsForItsOriginalDeadline) {
	auto *scanning = peer(false);
	ASSERT_TRUE(matocsserv_query_chunk_location(kChunkId, true, true));
	matocsserv_flush_chunk_queries();
	const auto generation = queried(scanning);
	ASSERT_NE(generation, 0U);
	answer(scanning, generation, false, false);

	// Later reads and repair already have all answers and need no extra wait.
	EXPECT_FALSE(matocsserv_query_chunk_location(kChunkId));
	EXPECT_FALSE(matocsserv_query_chunk_location(kChunkId, true));

	// Joining after the reply neither ends the wait nor restarts its deadline.
	ASSERT_TRUE(matocsserv_query_chunk_location(kChunkId, true, true));
	matocsserv_flush_chunk_queries();
	EXPECT_EQ(queried(scanning), 0U);
	std::this_thread::sleep_for(std::chrono::milliseconds(
	    matocsserv_get_on_demand_chunk_query_timeout_ms() + 10));
	matocsserv_pending_chunk_queries_check();
	ASSERT_TRUE(matocsserv_query_chunk_location(kChunkId, true, true));
	matocsserv_flush_chunk_queries();
	const auto nextGeneration = queried(scanning);
	ASSERT_NE(nextGeneration, 0U);
	EXPECT_NE(nextGeneration, generation);
	answer(scanning, nextGeneration, false);
}

TEST_F(ScanningMutationDiscoveryTest, ScanRepliesDoNotHoldReadOrRepairQueries) {
	auto *scanning = peer(false);
	for (const bool registeringOnly : {false, true}) {
		ASSERT_TRUE(matocsserv_query_chunk_location(kChunkId, registeringOnly));
		matocsserv_flush_chunk_queries();
		const auto generation = queried(scanning);
		ASSERT_NE(generation, 0U);
		if (!registeringOnly) {
			answer(holder, queried(holder), false);
			answer(secondHolder, queried(secondHolder), false);
		}
		answer(scanning, generation, false, false);
		ASSERT_TRUE(matocsserv_query_chunk_location(kChunkId, true));
		matocsserv_flush_chunk_queries();
		const auto nextGeneration = queried(scanning);
		ASSERT_NE(nextGeneration, 0U);
		EXPECT_NE(nextGeneration, generation);
		answer(scanning, nextGeneration, false);
	}
}

TEST_F(ScanningMutationDiscoveryTest, BusyEvidencePreventsScanOnlyWriteWaiting) {
	auto *first = peer(false);
	auto *second = peer(false);
	for (const bool busyFirst : {false, true}) {
		ASSERT_TRUE(matocsserv_query_chunk_location(kChunkId, true, true));
		matocsserv_flush_chunk_queries();
		const auto generation = queried(first);
		ASSERT_NE(generation, 0U);
		EXPECT_EQ(queried(second), generation);
		const auto busyReply = [&] {
			auto packet = cstoma::queryChunks::build(
			    generation, std::vector<uint64_t>{kChunkId},
			    std::vector<ChunkWithVersionAndType>{},
			    std::vector<ChunkWithType>{{kChunkId, {}}}, uint8_t{0});
			removeHeaderInPlace(packet);
			matocsserv_got_querychunks(second, packet);
		};
		if (busyFirst) { busyReply(); }
		answer(first, generation, false, false);
		if (!busyFirst) { busyReply(); }

		// A mixed busy/scanning result resolves as failure immediately, in either order.
		ASSERT_TRUE(matocsserv_query_chunk_location(kChunkId, true));
		matocsserv_flush_chunk_queries();
		const auto nextGeneration = queried(first);
		ASSERT_NE(nextGeneration, 0U);
		EXPECT_NE(nextGeneration, generation);
		EXPECT_EQ(queried(second), nextGeneration);
		answer(first, nextGeneration, false);
		answer(second, nextGeneration, false);
	}
}

TEST_F(ScanningMutationDiscoveryTest, LegacyReadinessIsNotAnExplicitScanningReply) {
	auto *scanning = peer(false);
	ASSERT_TRUE(matocsserv_query_chunk_location(kChunkId, true, true));
	matocsserv_flush_chunk_queries();
	const auto generation = queried(scanning);
	auto packet = cstoma::queryChunks::build(
	    generation, std::vector<uint64_t>{kChunkId}, std::vector<ChunkWithVersionAndType>{},
	    std::vector<ChunkWithType>{});
	removeHeaderInPlace(packet);
	matocsserv_got_querychunks(scanning, packet);
	ASSERT_TRUE(matocsserv_query_chunk_location(kChunkId, true));
	matocsserv_flush_chunk_queries();
	const auto nextGeneration = queried(scanning);
	ASSERT_NE(nextGeneration, 0U);
	EXPECT_NE(nextGeneration, generation);
	answer(scanning, nextGeneration, false);
}

TEST_F(ScanningMutationDiscoveryTest, LateExtraCopyStaysStaleAfterTheFullGoalWrite) {
	auto *scanning = peer(false);
	const auto plan = mutationPlan();
	ChunkMutationDiscovery discovery;
	ASSERT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_STATUS_OK);
	uint8_t operation = 0;
	ASSERT_TRUE(chunk_apply_mutation_plan(plan, operation));
	for (auto *server : {holder, secondHolder}) {
		chunk_got_setversion_status(server, kChunkId, {}, SAUNAFS_STATUS_OK);
	}

	// C's delayed copy is extra. It must not replace either updated copy or
	// count toward the goal at the old version when its scan finds it later.
	chunk_server_has_chunk(scanning, kChunkId, kVersion, {});
	ChunkPartState extra;
	ASSERT_TRUE(chunk_get_part_state(scanning, kChunkId, {}, extra));
	EXPECT_EQ(extra.chunkVersion, kVersion + 1);
	EXPECT_EQ(extra.partVersion, kVersion);
	EXPECT_FALSE(extra.valid);
	for (auto *server : {holder, secondHolder}) {
		ChunkPartState current;
		ASSERT_TRUE(chunk_get_part_state(server, kChunkId, {}, current));
		EXPECT_TRUE(current.valid);
		EXPECT_EQ(current.partVersion, kVersion + 1);
	}
}

TEST_F(LegacyMutationDiscoveryTest, CompleteInventoriesSkipFullGoalEvaluation) {
	space(legacy);
	ASSERT_FALSE(matocsserv_has_incomplete_chunk_registration());
	const auto plan = mutationPlan();
	auto filesystem = std::make_unique<CountingTwoCopiesFilesystemOperations>();
	auto *counter = filesystem.get();
	gFSOperations = std::move(filesystem);
	chunk_invalidate_goal_cache();
	ChunkMutationDiscovery discovery;
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_STATUS_OK);
	EXPECT_EQ(counter->goalLookups, 0U);

	// Positive control: the same uncached goal is evaluated once legacy recovery resumes.
	connect(saunafsVersion(5, 12, 0), true);
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_STATUS_OK);
	EXPECT_GT(counter->goalLookups, 0U);
}

TEST_F(LegacyMutationDiscoveryTest, ModernRegistrationEvaluatesTheFullGoal) {
	space(legacy);
	peer(false);
	const auto plan = mutationPlan();
	auto filesystem = std::make_unique<CountingTwoCopiesFilesystemOperations>();
	auto *counter = filesystem.get();
	gFSOperations = std::move(filesystem);
	chunk_invalidate_goal_cache();
	ChunkMutationDiscovery discovery;
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_STATUS_OK);
	EXPECT_GT(counter->goalLookups, 0U);
}

TEST_F(LegacyMutationDiscoveryTest, FullGoalAllowsWritesAndTruncates) {
	for (const auto &plan :
	     {mutationPlan(), chunk_plan_truncate(kChunkId, 0, 1000, 1, false, false)}) {
		ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
		ChunkMutationDiscovery discovery;
		EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_STATUS_OK);
		EXPECT_EQ(discovery.chunkId, 0U);
	}
}

TEST_F(LegacyMutationDiscoveryTest, UnderGoalStillRefusesEvenWithQueryableConfirmation) {
	chunk_lost(secondHolder, kChunkId, {});
	const auto plan = mutationPlan();
	ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
	ChunkMutationDiscovery discovery{kChunkId, kVersion,
	                                 matocsserv_get_chunk_query_connection_generation(), true, true};
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_ERROR_NOCHUNKSERVERS);
	EXPECT_FALSE(discovery.complete);
	EXPECT_FALSE(discovery.scanWaitExpired);
	space(legacy);
	ChunkMutationDiscovery retry;
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, retry), SAUNAFS_STATUS_OK);
}

TEST_F(LegacyMutationDiscoveryTest, FullGoalAllowsMixedPeersWithoutQueryConfirmation) {
	peer(false);
	const auto plan = mutationPlan();
	ASSERT_TRUE(chunk_mutation_has_full_goal(plan));
	ChunkMutationDiscovery discovery;
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_STATUS_OK);
	EXPECT_EQ(discovery.chunkId, 0U);

	// The full goal supplies independent proof even when an older query attempt
	// was inconclusive and a new peer has since changed the connection set.
	discovery = {kChunkId, kVersion, matocsserv_get_chunk_query_connection_generation(), false};
	peer(false);
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_STATUS_OK);
	EXPECT_FALSE(discovery.complete);
	EXPECT_TRUE(matocsserv_has_incomplete_chunk_registration());
}

TEST_F(LegacyMutationDiscoveryTest, DisconnectDoesNotTurnAnUnansweredAttemptIntoPermission) {
	space(legacy);
	chunk_lost(secondHolder, kChunkId, {});
	peer(false);
	const auto plan = mutationPlan();
	ChunkMutationDiscovery discovery;
	ASSERT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_ERROR_NOCHUNKSERVERS);
	retirePeer(connections.size() - 1);
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_ERROR_NOCHUNKSERVERS);
	ChunkMutationDiscovery retry;
	EXPECT_EQ(matocsserv_check_mutation_discovery(plan, retry), SAUNAFS_STATUS_OK);
}

TEST_F(LegacyMutationDiscoveryTest, LateOldCopyIsInvalidAndScheduledForDeletion) {
	const auto plan = mutationPlan();
	ChunkMutationDiscovery discovery;
	ASSERT_EQ(matocsserv_check_mutation_discovery(plan, discovery), SAUNAFS_STATUS_OK);
	uint8_t operation = 0;
	ASSERT_TRUE(chunk_apply_mutation_plan(plan, operation));
	for (auto *server : {holder, secondHolder}) {
		chunk_got_setversion_status(server, kChunkId, {}, SAUNAFS_STATUS_OK);
	}

	// This extra legacy replica was not one of the goal's two write destinations.
	chunk_server_has_chunk(legacy, kChunkId, kVersion, {});
	ChunkPartState stale;
	ASSERT_TRUE(chunk_get_part_state(legacy, kChunkId, {}, stale));
	EXPECT_EQ(stale.chunkVersion, kVersion + 1);
	EXPECT_EQ(stale.partVersion, kVersion);
	EXPECT_FALSE(stale.valid);
	for (auto *server : {holder, secondHolder}) {
		ChunkPartState current;
		ASSERT_TRUE(chunk_get_part_state(server, kChunkId, {}, current));
		EXPECT_TRUE(current.valid);
		EXPECT_EQ(current.partVersion, kVersion + 1);
	}
	chunk_test_plan_jobs(kChunkId, kServerCount);
	EXPECT_EQ(packetsOfType(legacy, SAU_MATOCS_DELETE_CHUNK).size(), 1U);
	chunk_got_delete_status(legacy, kChunkId, {}, SAUNAFS_STATUS_OK);
	EXPECT_FALSE(chunk_get_part_state(legacy, kChunkId, {}, stale));
}

TEST_F(RepairDiscoveryTest, UnreportedCopyCancelsTheRepair) {
	auto *registering = peer(false);
	auto *spare = peer(true);
	const auto generation = planAndExpectQuery(registering);
	// The query alone must not start a copy anywhere.
	EXPECT_EQ(replications(registering) + replications(spare), 0U);

	answer(registering, generation, true);
	EXPECT_EQ(knownCopies(), 2U);
	EXPECT_EQ(chunk_test_plan_answered_repairs(kServerCount), 1U);
	EXPECT_EQ(replications(registering) + replications(spare), 0U);
}

TEST_F(RepairDiscoveryTest, ConfirmedAbsenceAllowsTheRegisteringChunkserver) {
	// The registering chunkserver is the only possible destination.
	auto *registering = peer(false);
	const auto generation = planAndExpectQuery(registering);
	EXPECT_EQ(replications(registering), 0U);

	answer(registering, generation, false);
	EXPECT_EQ(chunk_test_plan_answered_repairs(kServerCount), 1U);
	EXPECT_EQ(replications(registering), 1U);
}

TEST_F(RepairDiscoveryTest, InconclusiveAnswerKeepsRegisteringChunkserversOut) {
	auto *registering = peer(false);
	auto *spare = peer(true);
	const auto generation = planAndExpectQuery(registering);

	// A peer still scanning its disks cannot prove that a part is absent.
	answer(registering, generation, false, false);
	EXPECT_EQ(chunk_test_plan_answered_repairs(kServerCount), 1U);
	EXPECT_EQ(replications(registering), 0U);
	EXPECT_EQ(replications(spare), 1U);
}

TEST_F(RepairDiscoveryTest, ChangedPeersRequireAFreshAnswer) {
	auto *registering = peer(false);
	const auto generation = planAndExpectQuery(registering);
	answer(registering, generation, false);

	// Another chunkserver starts registering after the answer, so it was never asked.
	auto *late = peer(false);
	EXPECT_EQ(chunk_test_plan_answered_repairs(kServerCount), 1U);
	EXPECT_EQ(replications(registering) + replications(late), 0U);
	matocsserv_flush_chunk_queries();
	EXPECT_NE(queried(late), 0U);
}

TEST_F(RepairDiscoveryTest, SteadyStateRepairDoesNotQuery) {
	auto *spare = peer(true);
	ASSERT_FALSE(matocsserv_has_incomplete_chunk_registration());
	chunk_test_plan_jobs(kChunkId, kServerCount);
	matocsserv_flush_chunk_queries();
	std::size_t queries = 0;
	std::size_t copies = 0;
	for (const auto &packet : matocsserv_test::take_output_packets(spare)) {
		PacketHeader header;
		deserializePacketHeader(packet, header);
		queries += header.type == SAU_MATOCS_QUERY_CHUNKS ? 1 : 0;
		copies += header.type == SAU_MATOCS_REPLICATE_CHUNK ? 1 : 0;
	}
	EXPECT_EQ(queries, 0U);
	EXPECT_EQ(copies, 1U);
}

TEST_F(RepairDiscoveryTest, ReplacementQueryAnswerStillWakesRepair) {
	auto *registering = peer(false);
	const auto original = planAndExpectQuery(registering);
	answer(registering, original, false);

	// Replanning must ask again when a new peer joins after the first answer.
	auto *late = peer(false);
	ASSERT_EQ(chunk_test_plan_answered_repairs(kServerCount), 1U);
	matocsserv_flush_chunk_queries();
	const auto replacement = queried(late);
	ASSERT_NE(replacement, 0U);
	EXPECT_EQ(queried(registering), replacement);
	answer(registering, replacement, false);
	answer(late, replacement, false);

	// The replacement answer must remain tracked and promptly schedule repair.
	EXPECT_EQ(chunk_test_plan_answered_repairs(kServerCount), 1U);
	EXPECT_EQ(replications(registering) + replications(late), 1U);
}

TEST_F(RepairDiscoveryTest, DisconnectWhileWaitingStillRepairsOntoACompletePeer) {
	auto *registering = peer(false);
	auto *spare = peer(true);
	ASSERT_NE(planAndExpectQuery(registering), 0U);
	retirePeer(1);
	// The pre-existing disconnect grace uses whole seconds and a strict expiry.
	const auto disconnectedAt = eventloop_time();
	while (eventloop_time() <= disconnectedAt) {
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		eventloop_updatetime();
	}
	EXPECT_EQ(chunk_test_plan_answered_repairs(kServerCount), 1U);
	EXPECT_EQ(replications(spare), 1U);
}

TEST_F(RepairDiscoveryTest, InventoryFinishingBeforeQueryFlushDoesNotStrandRepair) {
	auto *registering = peer(false);
	auto *spare = peer(true);
	chunk_test_plan_jobs(kChunkId, kServerCount);
	end(registering);
	matocsserv_flush_chunk_queries();
	EXPECT_EQ(chunk_test_plan_answered_repairs(kServerCount), 1U);
	EXPECT_EQ(replications(registering) + replications(spare), 1U);
}

TEST_F(RepairDiscoveryTest, TimedOutDiscoveryStillRepairsOntoACompletePeer) {
	auto *registering = peer(false);
	auto *spare = peer(true);
	ASSERT_NE(planAndExpectQuery(registering), 0U);
	std::this_thread::sleep_for(std::chrono::milliseconds(
	    matocsserv_get_on_demand_chunk_query_timeout_ms() + 10));
	matocsserv_pending_chunk_queries_check();
	EXPECT_EQ(chunk_test_plan_answered_repairs(kServerCount), 1U);
	EXPECT_EQ(replications(registering), 0U);
	EXPECT_EQ(replications(spare), 1U);
}

TEST_F(RepairDiscoveryTest, UnrelatedRegistrationDoesNotStopMarkedDiskEvacuation) {
	// One healthy copy on a disk marked for removal, plus an empty completed peer.
	// The registering peer is unrelated to the evacuation destination.
	gFSOperations = std::make_unique<TwoCopiesFilesystemOperations>(1);
	chunk_invalidate_goal_cache();
	chunk_server_has_chunk(holder, kChunkId, kVersion | 0x80000000U, ChunkPartType());
	auto *registering = peer(false);
	auto *spare = peer(true);
	chunk_test_plan_jobs(kChunkId, kServerCount);
	EXPECT_EQ(replications(registering), 0U);
	EXPECT_EQ(replications(spare), 1U);
}

TEST_F(RepairDiscoveryTest, BusyQueryResultStillAllowsRepairOntoACompletePeer) {
	auto *registering = peer(false);
	auto *spare = peer(true);
	const auto generation = planAndExpectQuery(registering);
	auto packet = cstoma::queryChunks::build(
	    generation, std::vector<uint64_t>{kChunkId}, std::vector<ChunkWithVersionAndType>{},
	    std::vector<ChunkWithType>{{kChunkId, ChunkPartType()}}, uint8_t{1});
	removeHeaderInPlace(packet);
	matocsserv_got_querychunks(registering, packet);
	EXPECT_EQ(chunk_test_plan_answered_repairs(kServerCount), 1U);
	EXPECT_EQ(replications(registering), 0U);
	EXPECT_EQ(replications(spare), 1U);
}

TEST_F(RepairDiscoveryTest, LegacyInventoryDoesNotBlockRepairOntoACompletePeer) {
	auto *legacy = connect(kFirstVersionWithChunkLocationQuery - 1, true);
	auto *spare = peer(true);
	chunk_test_plan_jobs(kChunkId, kServerCount);
	matocsserv_flush_chunk_queries();
	EXPECT_EQ(queried(legacy), 0U);
	EXPECT_EQ(replications(spare), 1U);
}

TEST_F(RepairDiscoveryTest, UnreadyOnlyDestinationDefersRepairUntilInventoryCompletes) {
	auto *registering = peer(false);
	const auto generation = planAndExpectQuery(registering);
	answer(registering, generation, false, false);
	EXPECT_EQ(chunk_test_plan_answered_repairs(kServerCount), 1U);
	EXPECT_EQ(replications(registering), 0U);

	// This exposes the conservative policy's availability cost: even a physically
	// empty destination remains excluded until its inventory or another query confirms it.
	end(registering);
	chunk_test_plan_jobs(kChunkId, kServerCount);
	EXPECT_EQ(replications(registering), 1U);
}

TEST_F(RepairDiscoveryTest, EndangeredRepairCanUseACompletePeerWhenQueryShareIsFull) {
	auto *registering = peer(false);
	auto *spare = peer(true);
	const auto queryLimit = matocsserv_get_on_demand_chunk_query_limit();
	ASSERT_GT(queryLimit, 0U);
	const auto repairShare = std::max<uint32_t>(1, queryLimit / 4);

	// Other chunks occupy repair's whole share without using any replication
	// capacity. Chunk 17 still has only one copy and a completed empty destination.
	for (uint64_t id = 100; id < 100 + repairShare; ++id) {
		chunk_create_with_goal_counters(id, kVersion, {{1, 1}}, 0, 0);
		chunk_server_has_chunk(holder, id, kVersion, ChunkPartType());
		chunk_test_plan_jobs(id, kServerCount);
	}
	chunk_test_plan_jobs(kChunkId, kServerCount);
	EXPECT_EQ(replications(registering), 0U);
	EXPECT_EQ(replications(spare), 1U);
}
