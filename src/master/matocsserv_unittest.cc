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

#include <cstdint>
#include <memory>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "common/saunafs_version.h"
#include "common/slice_traits.h"
#include "errors/leil_error_codes.h"
#include "master/chunk_operations_in_memory.h"
#include "master/chunks.h"
#include "master/chunkserver_db.h"
#include "master/filesystem.h"
#include "master/matocsserv.h"
#include "protocol/cstoma.h"
#include "protocol/matocs.h"
#include "unittests/packet.h"

// Exercise the existing packet handlers while keeping the connection definition private.
void matocsserv_sau_register_host(matocsserventry *, const std::vector<uint8_t> &);
void matocsserv_sau_register_space(matocsserventry *, const std::vector<uint8_t> &);
void matocsserv_sau_register_chunks_end(matocsserventry *, const std::vector<uint8_t> &);
void matocsserv_flush_chunk_queries();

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
	EXPECT_EQ(4U, matocsserv_limit_chunk_registration_window(1000, 4));
	EXPECT_EQ(100U, matocsserv_limit_chunk_registration_window(1000, 1000));
	EXPECT_EQ(1U, matocsserv_limit_chunk_registration_window(100000, 2));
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
