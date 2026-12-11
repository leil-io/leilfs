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

#include <vector>

#include <gtest/gtest.h>

#include "master/chunk_repair_discovery.h"

namespace {

using Admission = ChunkRepairDiscovery::Admission;

class ChunkRepairDiscoveryTest : public ::testing::Test {
protected:
	Admission admit(uint64_t chunkId, uint64_t generation = 7) {
		return discovery.admit(chunkId, generation, [this](uint64_t id) {
			started.push_back(id);
			return queryStarts;
		});
	}

	ChunkRepairDiscovery discovery{4};
	std::vector<uint64_t> started;
	bool queryStarts = true;
};

}  // namespace

TEST_F(ChunkRepairDiscoveryTest, RepairWaitsForOneQueryPerChunk) {
	EXPECT_EQ(admit(17), Admission::kWait);
	// Visiting the chunk again while the answer is outstanding must not ask again.
	EXPECT_EQ(admit(17), Admission::kWait);
	EXPECT_EQ(started, std::vector<uint64_t>{17});
	EXPECT_FALSE(discovery.takeReady());
}

TEST_F(ChunkRepairDiscoveryTest, CompleteAnswerConfirmsOneRepairPlan) {
	ASSERT_EQ(admit(17), Admission::kWait);
	EXPECT_TRUE(discovery.resolved(17, true));
	EXPECT_EQ(discovery.takeReady(), 17U);
	EXPECT_EQ(admit(17), Admission::kConfirmed);

	// The answer is used once; a later repair of the same chunk asks again.
	EXPECT_EQ(admit(17), Admission::kWait);
	EXPECT_EQ(started, (std::vector<uint64_t>{17, 17}));
}

TEST_F(ChunkRepairDiscoveryTest, InconclusiveAnswerLeavesRepairUnconfirmed) {
	ASSERT_EQ(admit(17), Admission::kWait);
	ASSERT_TRUE(discovery.resolved(17, false));
	EXPECT_EQ(admit(17), Admission::kUnconfirmed);
	EXPECT_EQ(discovery.size(), 0U);
}

TEST_F(ChunkRepairDiscoveryTest, ChangedPeersRequireANewQuery) {
	ASSERT_EQ(admit(17, 7), Admission::kWait);
	ASSERT_TRUE(discovery.resolved(17, true));
	// A chunkserver registered or left after the question was asked.
	EXPECT_EQ(admit(17, 8), Admission::kWait);
	EXPECT_EQ(started, (std::vector<uint64_t>{17, 17}));
	ASSERT_TRUE(discovery.resolved(17, true));
	EXPECT_EQ(admit(17, 8), Admission::kConfirmed);
}

TEST_F(ChunkRepairDiscoveryTest, RepairContinuesUnconfirmedWhenNoQueryCanStart) {
	queryStarts = false;
	EXPECT_EQ(admit(17), Admission::kUnconfirmed);
	EXPECT_EQ(discovery.size(), 0U);
}

TEST_F(ChunkRepairDiscoveryTest, LimitKeepsMostQueriesForClients) {
	for (uint64_t chunkId = 1; chunkId <= 4; ++chunkId) { ASSERT_EQ(admit(chunkId), Admission::kWait); }
	// Repair plans this chunk later instead of copying without an answer.
	EXPECT_EQ(admit(5), Admission::kBusy);
	EXPECT_EQ(started.size(), 4U);

	// An answer that has arrived still holds its place until repair uses it.
	ASSERT_TRUE(discovery.resolved(1, true));
	EXPECT_EQ(admit(5), Admission::kBusy);
	ASSERT_EQ(admit(1), Admission::kConfirmed);
	EXPECT_EQ(admit(5), Admission::kWait);
}

TEST_F(ChunkRepairDiscoveryTest, DisabledQueriesLeaveRepairUnconfirmed) {
	discovery.setLimit(0);
	EXPECT_EQ(admit(17), Admission::kUnconfirmed);
	EXPECT_TRUE(started.empty());
}

TEST_F(ChunkRepairDiscoveryTest, ClientQueriesDoNotWakeRepair) {
	EXPECT_FALSE(discovery.resolved(17, true));
	EXPECT_FALSE(discovery.takeReady());

	// A second resolution of an answered chunk is ignored as well.
	ASSERT_EQ(admit(18), Admission::kWait);
	ASSERT_TRUE(discovery.resolved(18, false));
	EXPECT_FALSE(discovery.resolved(18, true));
	EXPECT_EQ(admit(18), Admission::kUnconfirmed);
}

TEST_F(ChunkRepairDiscoveryTest, ReadyListSkipsAnswersAlreadyUsedOrDropped) {
	for (uint64_t chunkId : {17, 18, 19}) {
		ASSERT_EQ(admit(chunkId), Admission::kWait);
		ASSERT_TRUE(discovery.resolved(chunkId, true));
	}
	// The regular pass used one answer, and another chunk was dropped.
	ASSERT_EQ(admit(17), Admission::kConfirmed);
	discovery.discardAnswer(18);

	EXPECT_EQ(discovery.takeReady(), 19U);
	EXPECT_FALSE(discovery.takeReady());
	discovery.discardAnswer(19);
	EXPECT_EQ(discovery.size(), 0U);
}

TEST_F(ChunkRepairDiscoveryTest, DiscardingAnUnusedAnswerKeepsAFreshQuery) {
	ASSERT_EQ(admit(17, 7), Admission::kWait);
	ASSERT_TRUE(discovery.resolved(17, true));
	ASSERT_EQ(discovery.takeReady(), 17U);

	// Planning found the peers changed and asked again before the answer was dropped.
	ASSERT_EQ(admit(17, 8), Admission::kWait);
	discovery.discardAnswer(17);
	EXPECT_TRUE(discovery.resolved(17, true));
	EXPECT_EQ(discovery.takeReady(), 17U);
	EXPECT_EQ(admit(17, 8), Admission::kConfirmed);
}
