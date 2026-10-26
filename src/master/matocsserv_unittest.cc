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
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "common/saunafs_version.h"
#include "common/slice_traits.h"
#include "master/chunk_operations_in_memory.h"
#include "master/chunkserver_db.h"
#include "master/matocsserv.h"
#include "protocol/cstoma.h"
#include "protocol/matocs.h"
#include "unittests/packet.h"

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

}  // namespace
