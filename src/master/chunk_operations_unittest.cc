/*
   Copyright 2026      Leil Storage OÜ

   This file is part of LeilFS.

   LeilFS is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, version 3.

   LeilFS is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with LeilFS. If not, see <http://www.gnu.org/licenses/>.
*/

#include "common/platform.h"

#include <array>
#include <cstdio>
#include <fstream>
#include <limits>
#include <set>
#include <utility>

#include <gtest/gtest.h>

#include "common/chunk_copies_calculator.h"
#include "common/event_loop.h"
#include "common/media_label.h"
#include "common/saunafs_version.h"
#include "common/slice_traits.h"
#include "config/cfg.h"
#include "errors/leil_error_codes.h"
#include "master/chunk_metadata.h"
#include "master/chunk_operations_in_memory.h"
#include "master/chunks.h"
#include "master/chunkserver_db.h"
#include "master/filesystem_node.h"
#include "master/filesystem_operation_context.h"
#include "master/filesystem_operations.h"
#include "master/goal_config_loader.h"
#include "master/id_generator_incremental.h"
#include "master/matocsserv.h"

// Check the apply precondition without sending chunkserver commands.
bool chunk_mutation_plan_current(const ChunkMutationPlan &plan);

// The reload handler of the chunk settings, which the event loop calls in the daemon.
void chunk_reload();

namespace {

class CacheTestFilesystemOperations : public FilesystemOperationsBase {
public:
	explicit CacheTestFilesystemOperations(Goal goal = {})
	    : FilesystemOperationsBase(std::make_unique<FilesystemNodeOperationsBase>()),
	      goal_(std::move(goal)) {}

	const Goal &getGoalDefinition(uint8_t) const override { return goal_; }

private:
	Goal goal_;
};

class HiddenReadLocations : public ChunkOperationsInMemory {
public:
	int getVersionAndLocations(uint64_t, uint32_t, uint32_t &version, uint32_t,
	                           std::vector<ChunkTypeWithAddress> &) override {
		++readCalls;
		version = 9000;
		return SAUNAFS_ERROR_CHUNKLOST;
	}

	unsigned readCalls = 0;
};

class ChunkWriteLocationsTest : public ::testing::Test {
protected:
	void SetUp() override {
		ASSERT_EQ(chunk_strinit(), 1);
		eventloop_updatetime();
	}
	void TearDown() override { chunk_unload(); }
};

class ChunkPartLocationsTest : public ChunkWriteLocationsTest {
protected:
	void SetUp() override {
		ChunkWriteLocationsTest::SetUp();
		previousFilesystem = std::move(gFSOperations);
		gFSOperations = std::make_unique<CacheTestFilesystemOperations>();
		chunk_invalidate_goal_cache();
		previousSignal = std::move(gChunkChangedSignal);
		gChunkChangedSignal = {};
		gChunkChangedSignal.connect(
		    [this](uint64_t, uint32_t, uint32_t, uint32_t) { ++notifications; });
		for (size_t index = 0; index < servers.size(); ++index) {
			servers[index].csid = static_cast<uint16_t>(index + 1);
			connect(index);
			previous[index] = gIdToCSEntry[index + 1];
			gIdToCSEntry[index + 1] = &servers[index];
		}
		chunk_create_with_goal_counters(17, 1, {}, 0, 0);
	}

	void TearDown() override {
		ChunkWriteLocationsTest::TearDown();
		chunk_invalidate_goal_cache();
		gFSOperations = std::move(previousFilesystem);
		gChunkChangedSignal = std::move(previousSignal);
		for (size_t index = 0; index < servers.size(); ++index) {
			gIdToCSEntry[index + 1] = previous[index];
		}
		for (auto *connection : connections) { matocsserv_test_connection_free(connection); }
	}

	// A fresh connection at the server's address, as a chunkserver reconnecting gets one.
	void connect(size_t index, uint32_t version = kFirstVersionWithChunkserverSideChunkLock) {
		matocsserv_test_connection_free(connections[index]);
		connections[index] = matocsserv_test_connection(
		    &servers[index], 0x7f000001 + static_cast<uint32_t>(index), 9422, version);
	}

	std::array<csdbentry, 3> servers;
	std::array<csdbentry *, 3> previous{};
	std::array<matocsserventry *, 3> connections{};
	Signal<uint64_t, uint32_t, uint32_t, uint32_t> previousSignal;
	unsigned notifications = 0;
	std::unique_ptr<IFilesystemOperations> previousFilesystem;
};

class ChunkMutationPlanTest : public ChunkPartLocationsTest {
protected:
	void install(const std::vector<ChunkPartLocation> &parts, bool needsBump = false) {
		ASSERT_EQ(chunk_replace_part_locations(17, 3, 0, 0, parts, 255, {{1, 1}}, needsBump),
		          SAUNAFS_STATUS_OK);
	}
};

/// Master's backend, counting the write ends that reach it.
class WriteEndCountingBackend : public ChunkOperationsInMemory {
public:
	void gotWriteEndStatus(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType,
	                       uint8_t status) override {
		++writeEnds;
		ChunkOperationsInMemory::gotWriteEndStatus(ptr, chunkId, chunkType, status);
	}

	unsigned writeEnds = 0;  ///< Write ends delivered through the backend.
};

class ChunkMutationFullGoalTest : public ChunkMutationPlanTest {
protected:
	void SetUp() override {
		ChunkMutationPlanTest::SetUp();
		previousAvoidSameIp = gAvoidSameIpChunkservers;
		setGoal("1 replicated: _ _");
	}
	void TearDown() override {
		gAvoidSameIpChunkservers = previousAvoidSameIp;
		ChunkMutationPlanTest::TearDown();
	}
	void setGoal(const std::string &definition) {
		gFSOperations = std::make_unique<CacheTestFilesystemOperations>(
		    goal_config::parseLine(definition).second);
		chunk_invalidate_goal_cache();
	}
	static ChunkPartType ec(unsigned index) {
		return ChunkPartType(slice_traits::ec::getSliceType(2, 1), index);
	}
	ChunkMutationPlan plan() { return chunk_plan_modify(17, 0, 1, false, 0); }
	bool previousAvoidSameIp = false;
};

class ChunkserverSideLockPlanTest : public ChunkMutationPlanTest {
protected:
	void SetUp() override {
		// chunk_strinit, run by the base fixture, reads the switch from the configuration
		writeConfig(true);
		ASSERT_EQ(cfg_load(configPath.c_str(), 0), 0);
		ASSERT_TRUE(cfg_isdefined("USE_CHUNKSERVER_SIDE_CHUNK_LOCK"));
		ChunkMutationPlanTest::SetUp();

		previousOperations = std::move(gChunkOperations);
		auto owned = std::make_unique<WriteEndCountingBackend>();
		backend = owned.get();
		gChunkOperations = std::move(owned);
	}
	void TearDown() override {
		ChunkMutationPlanTest::TearDown();
		gChunkOperations = std::move(previousOperations);
		cfg_term();
		std::remove(configPath.c_str());
	}

	/// Turns chunkserver-side locks on or off in the configuration file and reloads it.
	void reloadWithSideLocks(bool enabled) {
		writeConfig(enabled);
		ASSERT_EQ(cfg_reload(), 0);
		chunk_reload();
	}

	void writeConfig(bool sideLocks) {
		std::ofstream(configPath) << "USE_CHUNKSERVER_SIDE_CHUNK_LOCK = " << sideLocks << "\n";
	}

	/// Packets of @p type queued for chunkserver @p index.
	size_t queued(size_t index, uint32_t type) {
		return matocsserv_test_queued_packets(servers[index].eptr, type);
	}

	const std::string configPath = ::testing::TempDir() + "chunkserver_side_lock.cfg";
	std::unique_ptr<IChunkOperations> previousOperations;
	WriteEndCountingBackend *backend = nullptr;
};

}  // namespace

TEST_F(ChunkWriteLocationsTest, UsesMutationStateInsteadOfReadOverride) {
	chunk_create_with_goal_counters(17, 7, {}, 0, 0);
	HiddenReadLocations operations;
	IChunkOperations &interface = operations;
	std::vector<ChunkTypeWithAddress> locations;
	uint32_t version = 0;

	EXPECT_EQ(interface.getWriteVersionAndLocations(17, 0, version, 100, locations),
	          SAUNAFS_STATUS_OK);
	EXPECT_EQ(version, 7U);
	EXPECT_TRUE(locations.empty());
	EXPECT_EQ(operations.readCalls, 0U);
}

TEST_F(ChunkWriteLocationsTest, MissingChunkRemainsAnError) {
	ChunkOperationsInMemory operations;
	std::vector<ChunkTypeWithAddress> locations;
	uint32_t version = 0;

	EXPECT_EQ(operations.getWriteVersionAndLocations(17, 0, version, 100, locations),
	          SAUNAFS_ERROR_NOCHUNK);
	EXPECT_EQ(version, 0U);
	EXPECT_TRUE(locations.empty());
}

TEST_F(ChunkPartLocationsTest, MaintenanceSnapshotsDoNotPopulateRegistryOrNotify) {
	const auto before = chunk_count();
	unsigned commands = 0;
	const ChunkMaintenanceSink sink = [&](const ChunkMaintenanceCommand &) {
		++commands;
		return true;
	};
	for (uint64_t chunkid = 100; chunkid < 200; ++chunkid) {
		ASSERT_EQ(chunk_run_maintenance(chunkid, 7, {}, {{2, 1}}, sink), SAUNAFS_STATUS_OK);
		EXPECT_FALSE(chunk_exists(chunkid));
		EXPECT_EQ(chunk_count(), before);
	}
	EXPECT_EQ(commands, 0U);
	EXPECT_EQ(notifications, 0U);
}

TEST_F(ChunkPartLocationsTest, MaintenanceRejectsInvalidSnapshotAndBusyLocalState) {
	const ChunkMaintenanceSink sink = [](const ChunkMaintenanceCommand &) { return true; };
	EXPECT_EQ(chunk_run_maintenance(18, 0, {}, {}, sink), SAUNAFS_ERROR_EINVAL);
	EXPECT_EQ(chunk_run_maintenance(18, 1, {{nullptr, {}}}, {}, sink), SAUNAFS_ERROR_EINVAL);
	EXPECT_EQ(chunk_run_maintenance(18, 1, {}, {{2, 0}}, sink), SAUNAFS_ERROR_EINVAL);
	EXPECT_EQ(chunk_run_maintenance(18, 1, {}, {}, {}), SAUNAFS_ERROR_EINVAL);
	ASSERT_EQ(chunk_replace_part_locations(17, 1, 19, eventloop_time() + 100, {}, 255, {}, false),
	          SAUNAFS_STATUS_OK);
	EXPECT_EQ(chunk_run_maintenance(17, 2, {}, {}, sink), SAUNAFS_ERROR_LOCKED);
	EXPECT_FALSE(chunk_exists(18));
}

TEST_F(ChunkPartLocationsTest, ReplacesStalePartsAndVersion) {
	ASSERT_EQ(chunk_replace_part_locations(17, 2, 0, 0, {{&servers[0], {}}}, 255, {}, false),
	          SAUNAFS_STATUS_OK);
	ASSERT_EQ(chunk_replace_part_locations(17, 3, 11, 0, {{&servers[1], {}}}, 255, {}, false),
	          SAUNAFS_STATUS_OK);
	std::vector<ChunkPartLocation> parts;
	uint32_t version = 0;
	ASSERT_EQ(chunk_get_publishable_parts(17, version, parts, 255), SAUNAFS_STATUS_OK);
	EXPECT_EQ(version, 3U);
	ASSERT_EQ(parts.size(), 1U);
	EXPECT_EQ(parts[0].server, &servers[1]);
	EXPECT_EQ(parts[0].partType, ChunkPartType{});
	EXPECT_EQ(chunk_can_unlock(17, 11), SAUNAFS_STATUS_OK);
}

TEST_F(ChunkPartLocationsTest, RejectsBadInputWithoutChangingCurrentState) {
	ASSERT_EQ(chunk_replace_part_locations(17, 2, 0, 0, {{&servers[0], {}}}, 255, {}, false),
	          SAUNAFS_STATUS_OK);
	EXPECT_EQ(chunk_replace_part_locations(17, 3, 0, 0, {{nullptr, {}}}, 255, {}, false),
	          SAUNAFS_ERROR_EINVAL);
	EXPECT_EQ(chunk_replace_part_locations(17, 3, 0, 0, {{&servers[1], {}}, {&servers[1], {}}}, 255,
	                                       {}, false),
	          SAUNAFS_ERROR_EINVAL);
	EXPECT_EQ(chunk_replace_part_locations(17, 3, 0, 0, {{&servers[1], ChunkPartType(1)}}, 255, {},
	                                       false),
	          SAUNAFS_ERROR_EINVAL);
	EXPECT_EQ(chunk_replace_part_locations(17, 3, 0, 0, {{&servers[1], {}}}, 0, {}, false),
	          SAUNAFS_ERROR_EINVAL);
	servers[1].eptr = nullptr;
	EXPECT_EQ(chunk_replace_part_locations(17, 3, 0, 0, {{&servers[1], {}}}, 255, {}, false),
	          SAUNAFS_ERROR_EINVAL);
	std::vector<ChunkPartLocation> parts;
	uint32_t version = 0;
	ASSERT_EQ(chunk_get_publishable_parts(17, version, parts, 255), SAUNAFS_STATUS_OK);
	EXPECT_EQ(version, 2U);
	ASSERT_EQ(parts.size(), 1U);
	EXPECT_EQ(parts[0].server, &servers[0]);
}

TEST_F(ChunkPartLocationsTest, SnapshotRejectsOverflowAndOmitsUnavailableParts) {
	ASSERT_EQ(chunk_replace_part_locations(17, 2, 0, 0, {{&servers[0], {}}, {&servers[1], {}}}, 255,
	                                       {}, false),
	          SAUNAFS_STATUS_OK);
	std::vector<ChunkPartLocation> parts;
	uint32_t version = 0;
	EXPECT_EQ(chunk_get_publishable_parts(17, version, parts, 1), SAUNAFS_ERROR_EINVAL);
	EXPECT_TRUE(parts.empty());
	servers[1].eptr = nullptr;
	ASSERT_EQ(chunk_get_publishable_parts(17, version, parts, 1), SAUNAFS_STATUS_OK);
	ASSERT_EQ(parts.size(), 1U);
	EXPECT_EQ(parts[0].server, &servers[0]);
	ASSERT_EQ(chunk_set_version(17, 3), SAUNAFS_STATUS_OK);
	ASSERT_EQ(chunk_get_publishable_parts(17, version, parts, 255), SAUNAFS_STATUS_OK);
	EXPECT_TRUE(parts.empty());
	EXPECT_EQ(version, 3U);
}

TEST_F(ChunkPartLocationsTest, DoesNotReplaceOrPublishLockedState) {
	ASSERT_EQ(chunk_replace_part_locations(17, 2, 11, std::numeric_limits<uint32_t>::max(),
	                                       {{&servers[0], {}}}, 255, {}, false),
	          SAUNAFS_STATUS_OK);
	EXPECT_EQ(chunk_replace_part_locations(17, 3, 0, 0, {{&servers[1], {}}}, 255, {}, false),
	          SAUNAFS_ERROR_LOCKED);
	std::vector<ChunkPartLocation> parts;
	uint32_t version = 0;
	EXPECT_EQ(chunk_get_publishable_parts(17, version, parts, 255), SAUNAFS_ERROR_CHUNKBUSY);
	EXPECT_TRUE(parts.empty());
	EXPECT_EQ(chunk_can_unlock(17, 11), SAUNAFS_STATUS_OK);
}

TEST_F(ChunkPartLocationsTest, RefreshIsSilentAndCanRestoreOlderOrEmptyState) {
	ASSERT_EQ(chunk_replace_part_locations(17, 7, 0, 0, {{&servers[0], {}}}, 255, {}, false),
	          SAUNAFS_STATUS_OK);
	ASSERT_EQ(chunk_replace_part_locations(17, 6, 0, 0, {}, 255, {}, false), SAUNAFS_STATUS_OK);
	std::vector<ChunkPartLocation> parts;
	uint32_t version = 0;
	ASSERT_EQ(chunk_get_publishable_parts(17, version, parts, 255), SAUNAFS_STATUS_OK);
	EXPECT_EQ(version, 6U);
	EXPECT_TRUE(parts.empty());
	EXPECT_EQ(notifications, 0U);
}

TEST_F(ChunkPartLocationsTest, RejectsUnregisteredAndAliasedHandles) {
	servers[0].csid = 0;
	EXPECT_EQ(chunk_replace_part_locations(17, 2, 0, 0, {{&servers[0], {}}}, 255, {}, false),
	          SAUNAFS_ERROR_EINVAL);
	servers[0].csid = csdbentry::kMaxIdCount;
	EXPECT_EQ(chunk_replace_part_locations(17, 2, 0, 0, {{&servers[0], {}}}, 255, {}, false),
	          SAUNAFS_ERROR_EINVAL);
	servers[0].csid = 1;
	csdbentry alias = servers[0];
	EXPECT_EQ(chunk_replace_part_locations(17, 2, 0, 0, {{&alias, {}}}, 255, {}, false),
	          SAUNAFS_ERROR_EINVAL);
	EXPECT_EQ(chunk_replace_part_locations(17, 0, 0, 0, {}, 255, {}, false), SAUNAFS_ERROR_EINVAL);
	EXPECT_EQ(notifications, 0U);
}

TEST_F(ChunkPartLocationsTest, RefreshesReferenceCountsAndGoalStatisticsSilently) {
	ASSERT_EQ(chunk_replace_part_locations(17, 2, 0, 0, {}, 255, {{1, 1}}, false),
	          SAUNAFS_STATUS_OK);
	const auto &stats = chunk_get_availability_state();
	const auto total = [&stats](uint8_t goal) {
		return stats.safeChunks(goal) + stats.endangeredChunks(goal) + stats.lostChunks(goal);
	};
	EXPECT_EQ(total(1), 1U);
	ASSERT_EQ(chunk_replace_part_locations(17, 3, 0, 0, {}, 255, {{2, 2}}, false),
	          SAUNAFS_STATUS_OK);
	uint32_t version = 0;
	ChunkGoalCounters counters;
	ASSERT_TRUE(chunk_get_version_and_goal_counters(17, version, counters));
	EXPECT_EQ(version, 3U);
	EXPECT_EQ(counters.fileCount(), 2U);
	EXPECT_EQ(counters.highestIdGoal(), 2U);
	EXPECT_EQ(total(1), 0U);
	EXPECT_EQ(total(2), 1U);
	EXPECT_EQ(notifications, 0U);
}

TEST_F(ChunkPartLocationsTest, InvalidGoalsLeaveAllCachedStateUnchanged) {
	ASSERT_EQ(chunk_replace_part_locations(17, 2, 0, 0, {{&servers[0], {}}}, 255, {{1, 2}}, false),
	          SAUNAFS_STATUS_OK);
	for (const auto &goals : std::vector<std::vector<ChunkGoalCounters::GoalCounter>>{
	         {{1, 0}}, {{0, 1}}, {{2, 1}, {1, 1}}}) {
		EXPECT_EQ(
		    chunk_replace_part_locations(17, 3, 11, 0, {{&servers[1], {}}}, 255, goals, false),
		    SAUNAFS_ERROR_EINVAL);
	}
	uint32_t version = 0;
	ChunkGoalCounters counters;
	ASSERT_TRUE(chunk_get_version_and_goal_counters(17, version, counters));
	EXPECT_EQ(version, 2U);
	EXPECT_EQ(counters.fileCount(), 2U);
	EXPECT_EQ(counters.highestIdGoal(), 1U);
	std::vector<ChunkPartLocation> parts;
	ASSERT_EQ(chunk_get_publishable_parts(17, version, parts, 255), SAUNAFS_STATUS_OK);
	ASSERT_EQ(parts.size(), 1U);
	EXPECT_EQ(parts[0].server, &servers[0]);
	uint32_t lockid = 99;
	uint32_t lockedto = 99;
	ASSERT_TRUE(chunk_get_lock_state(17, lockid, lockedto));
	EXPECT_EQ(lockid, 0U);
	EXPECT_EQ(lockedto, 0U);
	EXPECT_EQ(notifications, 0U);
}

TEST_F(ChunkWriteLocationsTest, ReclaimStopsAtBudgetInsideOneBucket) {
	// The chunk table hashes on the low 22 bits, so these three share a bucket.
	constexpr uint64_t kBucketStride = uint64_t{1} << 22;
	for (uint64_t chunkid : {uint64_t{17}, 17 + kBucketStride, 17 + 2 * kBucketStride}) {
		chunk_create_with_goal_counters(chunkid, 1, {}, 0, 0);
	}
	unsigned asked = 0;
	const auto hasRecord = [&](uint64_t) {
		++asked;
		return true;
	};

	EXPECT_EQ(chunk_reclaim_unreferenced(2, hasRecord), 2U);
	EXPECT_EQ(asked, 2U);
	EXPECT_EQ(chunk_reclaim_unreferenced(2, hasRecord), 1U);
	EXPECT_EQ(asked, 3U);
	// The pass wrapped around the table, so the next call starts the bucket over.
	EXPECT_EQ(chunk_reclaim_unreferenced(2, hasRecord), 2U);
	EXPECT_EQ(asked, 5U);
}

TEST(ChunkGoalCounters, RestoresOverflowEntriesWithoutExpandingReferences) {
	const std::vector<ChunkGoalCounters::GoalCounter> entries{{1, 3}, {1, 255}, {2, 2}};
	ChunkGoalCounters counters(entries);
	EXPECT_EQ(counters.fileCount(), 260U);
	EXPECT_EQ(counters.size(), 3U);
	EXPECT_TRUE(std::equal(counters.begin(), counters.end(), entries.begin(), entries.end()));
	counters.removeFile(1);
	EXPECT_EQ(counters.fileCount(), 259U);
	counters.addFile(2);
	EXPECT_EQ(counters.fileCount(), 260U);
	EXPECT_EQ(counters.highestIdGoal(), 2U);
	EXPECT_EQ(ChunkGoalCounters(std::span<const ChunkGoalCounters::GoalCounter>{}).size(), 0U);
}

TEST(ChunkGoalCounters, RejectsInvalidRestoredEntriesAndOverflow) {
	for (const auto &entries : std::vector<std::vector<ChunkGoalCounters::GoalCounter>>{
	         {{0, 1}}, {{1, 0}}, {{2, 1}, {1, 1}}}) {
		EXPECT_THROW(ChunkGoalCounters{entries}, ChunkGoalCounters::InvalidOperation);
	}
	const size_t limit = ChunkGoalCounters::Counters{}.max_size();
	const std::vector<ChunkGoalCounters::GoalCounter> entries(limit + 1, {1, 255});
	EXPECT_THROW(ChunkGoalCounters{entries}, ChunkGoalCounters::InvalidOperation);
}

TEST_F(ChunkWriteLocationsTest, SynchronousWritesNeedNoDeferredCompletion) {
	ChunkOperationsInMemory operations;
	FilesystemOperationContext context;
	EXPECT_EQ(operations.writeStartStatus(context, 17), nullptr);
}

TEST_F(ChunkPartLocationsTest, MutationSnapshotAllowsLocksAndRejectsOverflowAndOldVersions) {
	const auto expiry = static_cast<uint32_t>(eventloop_time()) + 120;
	ASSERT_EQ(chunk_replace_part_locations(17, 4, 77, expiry,
	                                       {{&servers[0], {}}, {&servers[1], {}}}, 255, {}, false),
	          SAUNAFS_STATUS_OK);
	std::vector<ChunkPartLocation> parts;
	ASSERT_EQ(chunk_get_mutation_parts(17, 4, parts, 255), SAUNAFS_STATUS_OK);
	ASSERT_EQ(parts.size(), 2U);
	EXPECT_EQ(chunk_get_mutation_parts(17, 4, parts, 1), SAUNAFS_ERROR_EINVAL);
	EXPECT_TRUE(parts.empty());
	EXPECT_EQ(chunk_get_mutation_parts(17, 3, parts, 255), SAUNAFS_ERROR_CHUNKLOST);
	EXPECT_TRUE(parts.empty());
	servers[1].eptr = nullptr;
	ASSERT_EQ(chunk_get_mutation_parts(17, 4, parts, 255), SAUNAFS_STATUS_OK);
	ASSERT_EQ(parts.size(), 1U);
	EXPECT_EQ(parts.front().server, &servers[0]);
}

TEST_F(ChunkMutationPlanTest, AddedParityPartIsNotTruncatedByACommittedPlan) {
	install({{&servers[0], {}}});
	const auto plan = chunk_plan_truncate(17, 77, 1000, 1, true, false);
	ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
	ASSERT_TRUE(chunk_mutation_plan_current(plan));
	const ChunkPartType parity(slice_traits::ec::getSliceType(3, 1), 3);
	install({{&servers[0], {}}, {&servers[1], parity}});
	uint8_t operation = 255;
	ASSERT_TRUE(chunk_apply_mutation_plan(plan, operation));
	EXPECT_TRUE(chunk_operation_waits_for_replies(operation));
	std::vector<ChunkPartLocation> parts;
	ASSERT_EQ(chunk_get_mutation_parts(17, plan.targetVersion, parts, 255), SAUNAFS_STATUS_OK);
	ASSERT_EQ(parts.size(), 1U);
	EXPECT_EQ(parts.front().server, &servers[0]);
}

TEST_F(ChunkMutationPlanTest, LostPartKeepsAVersionIncreasePlanForTheSurvivors) {
	install({{&servers[0], {}}, {&servers[1], {}}}, true);
	const auto plan = chunk_plan_modify(17, 77, 1, false, 0);
	ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
	ASSERT_GT(plan.targetVersion, plan.chunkVersion);
	ASSERT_TRUE(chunk_mutation_plan_current(plan));
	install({{&servers[0], {}}}, true);
	uint8_t operation = 255;
	ASSERT_TRUE(chunk_apply_mutation_plan(plan, operation));
	EXPECT_TRUE(chunk_operation_waits_for_replies(operation));
	std::vector<ChunkPartLocation> parts;
	ASSERT_EQ(chunk_get_mutation_parts(17, plan.targetVersion, parts, 255), SAUNAFS_STATUS_OK);
	ASSERT_EQ(parts.size(), 1U);
	EXPECT_EQ(parts.front().server, &servers[0]);
}

TEST_F(ChunkMutationPlanTest, VersionMoveRefusesUnreadableSurvivorsDespiteAnArrivedPart) {
	gFSOperations = std::make_unique<CacheTestFilesystemOperations>(
	    goal_config::parseLine("1 xor2: $xor2").second);
	chunk_invalidate_goal_cache();
	const auto firstPart = slice_traits::xors::ChunkPartType(2, 1);
	const auto secondPart = slice_traits::xors::ChunkPartType(2, 2);

	for (bool truncate : {false, true}) {
		SCOPED_TRACE(truncate);
		install({{&servers[0], firstPart}, {&servers[1], secondPart}}, true);
		const auto plan = truncate ? chunk_plan_truncate(17, 77, 1000, 1, false, false)
		                           : chunk_plan_modify(17, 77, 1, false, 0);
		ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
		ASSERT_TRUE(chunk_mutation_plan_current(plan));

		// The replacement restores readability but would stay at the old version.
		install({{&servers[0], firstPart}, {&servers[2], secondPart}}, true);
		ASSERT_EQ(chunk_plan_modify(17, 77, 1, false, 0).status, SAUNAFS_STATUS_OK);
		uint8_t operation = 255;
		ASSERT_FALSE(chunk_apply_mutation_plan(plan, operation));
		std::vector<ChunkPartLocation> parts;
		ASSERT_EQ(chunk_get_mutation_parts(17, plan.chunkVersion, parts, 255), SAUNAFS_STATUS_OK);
		EXPECT_EQ(parts.size(), 2U);
	}
}

TEST_F(ChunkMutationPlanTest, AddedPartIsNotAddressedByACommittedPlan) {
	install({{&servers[0], {}}}, true);
	const auto plan = chunk_plan_modify(17, 77, 1, false, 0);
	ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
	ASSERT_GT(plan.targetVersion, plan.chunkVersion);
	install({{&servers[0], {}}, {&servers[1], {}}}, true);
	uint8_t operation = 255;
	ASSERT_TRUE(chunk_apply_mutation_plan(plan, operation));
	EXPECT_TRUE(chunk_operation_waits_for_replies(operation));
	std::vector<ChunkPartLocation> parts;
	ASSERT_EQ(chunk_get_mutation_parts(17, plan.targetVersion, parts, 255), SAUNAFS_STATUS_OK);
	ASSERT_EQ(parts.size(), 1U);
	EXPECT_EQ(parts.front().server, &servers[0]);
}

TEST_F(ChunkMutationPlanTest, EveryPlannedPartGoneInvalidatesAVersionIncreasePlan) {
	install({{&servers[0], {}}}, true);
	const auto plan = chunk_plan_modify(17, 77, 1, false, 0);
	ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
	ASSERT_GT(plan.targetVersion, plan.chunkVersion);
	install({{&servers[1], {}}}, true);
	EXPECT_FALSE(chunk_mutation_plan_current(plan));
}

TEST_F(ChunkMutationPlanTest, ReusedRegistryIdAtAnotherAddressInvalidatesAPlan) {
	install({{&servers[0], {}}});
	const auto plan = chunk_plan_modify(17, 77, 1, false, 0);
	ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
	ASSERT_TRUE(chunk_mutation_plan_current(plan));
	servers[1].csid = servers[0].csid;
	servers[0].eptr = servers[1].eptr;
	EXPECT_FALSE(chunk_mutation_plan_current(plan));
}

TEST_F(ChunkMutationPlanTest, NonePlanRefusesANewVersionIncreaseRequirement) {
	install({{&servers[0], {}}});
	const auto plan = chunk_plan_modify(17, 77, 1, false, 0);
	ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
	ASSERT_EQ(plan.operation, 0U);
	ASSERT_TRUE(chunk_mutation_plan_current(plan));
	install({{&servers[0], {}}}, true);
	EXPECT_FALSE(chunk_mutation_plan_current(plan));
}

TEST_F(ChunkMutationPlanTest, PartOrderAndImmediateInMemoryApplyRemainValid) {
	install({{&servers[0], {}}, {&servers[1], {}}});
	const auto plan = chunk_plan_modify(17, 77, 1, false, 0);
	ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
	install({{&servers[1], {}}, {&servers[0], {}}});
	EXPECT_TRUE(chunk_mutation_plan_current(plan));
	uint8_t operation = 255;
	EXPECT_TRUE(chunk_apply_mutation_plan(plan, operation));
	EXPECT_EQ(operation, 0U);
	EXPECT_EQ(chunk_can_unlock(17, 77), SAUNAFS_STATUS_OK);
}

TEST_F(ChunkMutationPlanTest, SnapshotReferenceKeepsACommittedInPlacePlan) {
	install({{&servers[0], {}}});
	const auto writePlan = chunk_plan_modify(17, 77, 1, false, 0);
	const auto truncatePlan = chunk_plan_truncate(17, 77, 1000, 1, false, false);
	ASSERT_EQ(writePlan.status, SAUNAFS_STATUS_OK);
	ASSERT_EQ(truncatePlan.status, SAUNAFS_STATUS_OK);
	ASSERT_EQ(truncatePlan.targetChunkId, 17U);

	ASSERT_EQ(chunk_add_file(17, 1), SAUNAFS_STATUS_OK);
	EXPECT_TRUE(chunk_mutation_plan_current(truncatePlan));
	uint8_t operation = 255;
	ASSERT_TRUE(chunk_apply_mutation_plan(writePlan, operation));
	EXPECT_EQ(operation, 0U);
	EXPECT_EQ(chunk_can_unlock(17, 77), SAUNAFS_STATUS_OK);
}

TEST_F(ChunkMutationPlanTest, VersionMovesInvalidateUnplannedOldCopies) {
	for (bool truncate : {false, true}) {
		ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);
		install({{&servers[0], {}}}, true);
		const auto plan = truncate ? chunk_plan_truncate(17, 77, 1000, 1, false, false)
		                           : chunk_plan_modify(17, 77, 1, false, 0);
		ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
		install({{&servers[0], {}}, {&servers[1], {}}}, true);
		uint8_t operation = 255;
		ASSERT_TRUE(chunk_apply_mutation_plan(plan, operation));
		chunk_got_setversion_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);

		// Only the planned copy moved; the arrived copy must disappear from write retries too.
		uint32_t version = 0;
		std::vector<ChunkTypeWithAddress> locations;
		ChunkOperationsInMemory operations;
		ASSERT_EQ(operations.getWriteVersionAndLocations(17, 0, version, 255, locations),
		          SAUNAFS_STATUS_OK);
		EXPECT_EQ(version, 4U);
		EXPECT_EQ(locations.size(), 1U);
		const auto reentry = chunk_plan_modify(17, 77, 1, false, 0);
		ASSERT_EQ(reentry.status, SAUNAFS_STATUS_OK);
		EXPECT_EQ(reentry.parts.size(), 1U);
	}
}

TEST(ChunkserverRegistryTest, RemovedIdDoesNotExposeTheFreeList) {
	constexpr uint32_t address = 0x7f001234;
	constexpr uint16_t port = 12345;
	auto *connection = matocsserv_test_connection(nullptr, address, port, 0);
	ASSERT_EQ(csdb_new_connection(address, port, connection), 1);
	const auto id = csdb_find(address, port)->csid;
	csdb_lost_connection(address, port);
	ASSERT_EQ(csdb_remove_server(address, port), 1);
	EXPECT_EQ(csdb_find(address, port), nullptr);
	EXPECT_EQ(csdb_find(id), nullptr);
	matocsserv_test_connection_free(connection);
}

TEST_F(ChunkMutationPlanTest, AddedPartInvalidatesADeferredLockGrant) {
	install({{&servers[0], {}}});
	const auto plan = chunk_plan_modify(17, 77, 1, false, 0);
	ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
	ASSERT_EQ(plan.operation, 0U);
	install({{&servers[0], {}}, {&servers[1], {}}});
	EXPECT_FALSE(chunk_mutation_plan_current(plan));
}

TEST_F(ChunkserverSideLockPlanTest, WriteEndBetweenPlanAndApplyInvalidatesANonePlan) {
	install({{&servers[0], {}}});
	// The first grant locks the part on its chunkserver, which confirms.
	const auto grant = chunk_plan_modify(17, 77, 1, false, 0);
	ASSERT_EQ(grant.status, SAUNAFS_STATUS_OK);
	ASSERT_EQ(grant.operation, 6U);
	uint8_t operation = 255;
	ASSERT_TRUE(chunk_apply_mutation_plan(grant, operation));
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);

	// A renewal under the same lock finds every part being written and plans no lock.
	const auto renewal = chunk_plan_modify(17, 77, 1, false, 0);
	ASSERT_EQ(renewal.status, SAUNAFS_STATUS_OK);
	ASSERT_EQ(renewal.operation, 0U);

	// The client's write end reaches the chunkserver before the renewal applies: the part is
	// idle again and the grant would leave it without a lock.
	chunk_got_writeend_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	EXPECT_FALSE(chunk_mutation_plan_current(renewal));
}

// A KV backend commits a write start between its plan and its run, so a reload can turn the
// chunkserver-side locks off in between. The write was planned with them on: it sends its lock.
TEST_F(ChunkserverSideLockPlanTest, AWritePlannedWithSideLocksKeepsThemWhenAReloadTurnsThemOff) {
	install({{&servers[0], {}}});
	const auto plan = chunk_plan_modify(17, 77, 1, false, 0);
	ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);

	reloadWithSideLocks(false);
	uint8_t operation = 255;
	ASSERT_TRUE(chunk_apply_mutation_plan(plan, operation));
	EXPECT_TRUE(chunk_operation_waits_for_replies(operation));
	EXPECT_EQ(queued(0, SAU_MATOCS_LOCK_CHUNK), 1U);
}

// The reverse: a write planned without chunkserver-side locks runs without them, although a reload
// turned them on before it ran.
TEST_F(ChunkserverSideLockPlanTest, AWritePlannedWithoutSideLocksRunsWhenAReloadTurnsThemOn) {
	install({{&servers[0], {}}});
	reloadWithSideLocks(false);
	const auto plan = chunk_plan_modify(17, 77, 1, false, 0);
	ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);

	reloadWithSideLocks(true);
	uint8_t operation = 255;
	ASSERT_TRUE(chunk_apply_mutation_plan(plan, operation));
	EXPECT_FALSE(chunk_operation_waits_for_replies(operation));
	EXPECT_EQ(queued(0, SAU_MATOCS_LOCK_CHUNK), 0U);
}

// A renewal (a second write start under the same lock id) sends no lock command while its part is
// still locked on its chunkserver. When a write end releases that chunkserver lock before the
// renewal runs, the renewal is refused, also when a reload turned the locks off meanwhile: it was
// planned to be protected by a lock that is gone.
TEST_F(ChunkserverSideLockPlanTest, ARenewalWhosePartLostItsLockIsRefusedAfterAReloadToo) {
	install({{&servers[0], {}}});
	const auto grant = chunk_plan_modify(17, 77, 1, false, 0);
	uint8_t operation = 255;
	ASSERT_TRUE(chunk_apply_mutation_plan(grant, operation));
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	const auto renewal = chunk_plan_modify(17, 77, 1, false, 0);
	ASSERT_EQ(renewal.status, SAUNAFS_STATUS_OK);
	ASSERT_FALSE(chunk_operation_waits_for_replies(renewal.operation));

	chunk_got_writeend_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	reloadWithSideLocks(false);
	EXPECT_FALSE(chunk_mutation_plan_current(renewal));
}

TEST_F(ChunkMutationPlanTest, RemovedRegistryEntryIsDroppedFromTheChunk) {
	constexpr uint32_t address = 0x7f001235;
	constexpr uint16_t port = 12346;
	// The fixture's manual entry must not replace a link used by the real id allocator.
	gIdToCSEntry[servers[0].csid] = previous[0];
	ASSERT_EQ(csdb_new_connection(address, port, servers[0].eptr), 1);
	auto *registered = csdb_find(address, port);
	ASSERT_NE(registered, nullptr);
	ASSERT_EQ(registered->csid, servers[0].csid);
	ASSERT_EQ(chunk_replace_part_locations(17, 3, 0, 0, {{registered, {}}}, 255, {{1, 1}}, false),
	          SAUNAFS_STATUS_OK);
	const auto plan = chunk_plan_modify(17, 77, 1, false, 0);
	ASSERT_EQ(plan.status, SAUNAFS_STATUS_OK);
	ASSERT_EQ(plan.operation, 0U);
	ASSERT_EQ(plan.parts.size(), 1U);
	csdb_lost_connection(address, port);
	ASSERT_EQ(csdb_remove_server(address, port), 1);

	// A different lookup bypasses the last-chunk shortcut and runs disconnected-copy cleanup.
	chunk_create_with_goal_counters(18, 1, {}, 0, 0);
	ASSERT_TRUE(chunk_exists(18));
	EXPECT_FALSE(chunk_mutation_plan_current(plan));
}

TEST_F(ChunkMutationPlanTest, DiscoveryBlocksVersionMoveBeforeAnyMutation) {
	install({{&servers[0], {}}}, true);
	ChunkMutationDiscovery discovery;
	FilesystemOperationContext context;
	context.setChunkMutationCheck([&](const ChunkMutationPlan &plan) {
		return discovery.requiresQuery(plan, true, 9) ? SAUNAFS_ERROR_NOCHUNKSERVERS
		                                              : SAUNAFS_STATUS_OK;
	});
	ChunkOperationsInMemory operations;
	uint32_t lockId = 0;
	uint64_t target = 0;
	uint8_t operation = 0;

	EXPECT_EQ(operations.multiModify(context, 17, &lockId, 1, false, &operation, &target, 0),
	          SAUNAFS_ERROR_NOCHUNKSERVERS);
	EXPECT_EQ(target, 17U);
	EXPECT_EQ(lockId, 0U);
	EXPECT_EQ(notifications, 0U);
	EXPECT_TRUE(chunk_needs_version_increase(17));
	std::vector<ChunkPartLocation> parts;
	ASSERT_EQ(chunk_get_mutation_parts(17, 3, parts, 255), SAUNAFS_STATUS_OK);
	ASSERT_EQ(parts.size(), 1U);

	// A timed-out wait is not permission to execute the previously refused plan.
	discovery.complete = false;
	EXPECT_EQ(operations.multiModify(context, 17, &lockId, 1, false, &operation, &target, 0),
	          SAUNAFS_ERROR_NOCHUNKSERVERS);
	EXPECT_EQ(notifications, 0U);
}

TEST_F(ChunkMutationPlanTest, CompletedDiscoveryReplansWithTheNewlyFoundCopy) {
	install({{&servers[0], {}}}, true);
	ChunkMutationDiscovery discovery;
	const auto initial = chunk_plan_modify(17, 0, 1, false, 0);
	ASSERT_TRUE(discovery.requiresQuery(initial, true, 9));

	// The query finds a second copy before either copy changes version.
	chunk_server_has_chunk(connections[1], 17, 3, {});
	discovery.complete = true;
	FilesystemOperationContext context;
	context.setChunkMutationCheck([&](const ChunkMutationPlan &plan) {
		return discovery.requiresQuery(plan, true, 9) ? SAUNAFS_ERROR_NOCHUNKSERVERS
		                                              : SAUNAFS_STATUS_OK;
	});
	ChunkOperationsInMemory operations;
	uint32_t lockId = 0;
	uint64_t target = 0;
	uint8_t operation = 0;
	ASSERT_EQ(operations.multiModify(context, 17, &lockId, 1, false, &operation, &target, 0),
	          SAUNAFS_STATUS_OK);
	for (unsigned index : {0U, 1U}) {
		ChunkPartState part;
		ASSERT_TRUE(chunk_get_part_state(connections[index], 17, {}, part));
		EXPECT_EQ(part.chunkVersion, 4U);
		EXPECT_EQ(part.partVersion, 4U);
		EXPECT_TRUE(part.busy);
	}
	EXPECT_TRUE(chunk_operation_waits_for_replies(operation));
}

TEST_F(ChunkMutationPlanTest, DiscoveryRejectsChangedChunkVersionOrConnections) {
	install({{&servers[0], {}}}, true);
	const auto original = chunk_plan_modify(17, 0, 1, false, 0);
	for (unsigned change = 0; change != 3; ++change) {
		ChunkMutationDiscovery discovery;
		ASSERT_TRUE(discovery.requiresQuery(original, true, 9));
		discovery.complete = true;
		auto changed = original;
		if (change == 0) { changed.chunkId = changed.targetChunkId = 18; }
		if (change == 1) {
			++changed.chunkVersion;
			++changed.targetVersion;
		}
		EXPECT_TRUE(discovery.requiresQuery(changed, true, change == 2 ? 10 : 9));
		EXPECT_FALSE(discovery.complete);
	}
}

TEST_F(ChunkMutationPlanTest, DiscoveryDoesNotGateSteadyStateOrUnchangedVersions) {
	install({{&servers[0], {}}}, true);
	const auto bump = chunk_plan_modify(17, 0, 1, false, 0);
	ChunkMutationDiscovery discovery;
	EXPECT_FALSE(discovery.requiresQuery(bump, false, 9));

	install({{&servers[0], {}}});
	const auto unchanged = chunk_plan_modify(17, 0, 1, false, 0);
	EXPECT_EQ(unchanged.targetVersion, unchanged.chunkVersion);
	EXPECT_FALSE(discovery.requiresQuery(unchanged, true, 9));

	// A new allocation has no older version to strand on unreported replicas.
	auto create = bump;
	create.chunkId = 0;
	create.targetChunkId = 18;
	EXPECT_FALSE(discovery.requiresQuery(create, true, 9));
}

TEST_F(ChunkMutationPlanTest, ScanWaitAllowsOnlyAMatchingVersionChangingWrite) {
	install({{&servers[0], {}}}, true);
	const auto plan = chunk_plan_modify(17, 0, 1, false, 0);
	ASSERT_TRUE(plan.isVersionChangingWrite());
	ChunkMutationDiscovery discovery;
	ASSERT_TRUE(discovery.requiresQuery(plan, true, 9));
	discovery.scanWaitExpired = true;
	EXPECT_FALSE(discovery.requiresQuery(plan, true, 9));
	EXPECT_FALSE(discovery.complete);  // An unfinished scan never becomes confirmed absence.

	// An expired wait cannot be reused for another version or peer set.
	auto changed = plan;
	++changed.chunkVersion;
	++changed.targetVersion;
	EXPECT_TRUE(discovery.requiresQuery(changed, true, 9));
	EXPECT_FALSE(discovery.scanWaitExpired);
	discovery.scanWaitExpired = true;
	EXPECT_TRUE(discovery.requiresQuery(changed, true, 10));
	EXPECT_FALSE(discovery.scanWaitExpired);
}

TEST_F(ChunkMutationPlanTest, ScanWaitDoesNotAuthorizeFailedPlansOrTruncation) {
	install({{&servers[0], {}}}, true);
	const auto write = chunk_plan_modify(17, 0, 1, false, 0);
	const auto truncate = chunk_plan_truncate(17, 0, 1000, 1, false, false);
	for (uint8_t status : {static_cast<uint8_t>(SAUNAFS_ERROR_CHUNKLOST),
	                       static_cast<uint8_t>(SAUNAFS_ERROR_NOCHUNKSERVERS),
	                       static_cast<uint8_t>(SAUNAFS_ERROR_NOTPOSSIBLE)}) {
		auto failed = write;
		failed.status = status;
		ChunkMutationDiscovery discovery{17, 3, 9, false, true};
		EXPECT_TRUE(discovery.requiresQuery(failed, true, 9));
		EXPECT_FALSE(discovery.scanWaitExpired);
	}
	ChunkMutationDiscovery discovery{17, 3, 9, false, true};
	ASSERT_FALSE(truncate.isVersionChangingWrite());
	EXPECT_TRUE(discovery.requiresQuery(truncate, true, 9));
}

TEST_F(ChunkMutationPlanTest, ScanWaitReplansWithoutDowngradingALateCopy) {
	install({{&servers[0], {}}}, true);
	ChunkMutationDiscovery discovery{17, 3, 9, false, true};
	FilesystemOperationContext context;
	context.setChunkMutationCheck([&](const ChunkMutationPlan &plan) {
		return discovery.requiresQuery(plan, true, 9) ? SAUNAFS_ERROR_NOCHUNKSERVERS
		                                              : SAUNAFS_STATUS_OK;
	});
	ChunkOperationsInMemory operations;
	uint32_t lockId = 0;
	uint64_t target = 0;
	uint8_t operation = 0;
	ASSERT_EQ(operations.multiModify(context, 17, &lockId, 1, false, &operation, &target, 0),
	          SAUNAFS_STATUS_OK);
	chunk_got_setversion_status(connections[0], 17, {}, SAUNAFS_STATUS_OK);
	chunk_server_has_chunk(connections[1], 17, 3, {});
	ChunkPartState current, late;
	ASSERT_TRUE(chunk_get_part_state(connections[0], 17, {}, current));
	ASSERT_TRUE(chunk_get_part_state(connections[1], 17, {}, late));
	EXPECT_EQ(current.chunkVersion, 4U);
	EXPECT_EQ(current.partVersion, 4U);
	EXPECT_TRUE(current.valid);
	EXPECT_EQ(late.chunkVersion, 4U);
	EXPECT_EQ(late.partVersion, 3U);
	EXPECT_FALSE(late.valid);
}

TEST_F(ChunkMutationPlanTest, DiscoveryAlsoBlocksInPlaceTruncation) {
	install({{&servers[0], {}}});
	ChunkMutationDiscovery discovery;
	FilesystemOperationContext context;
	context.setChunkMutationCheck([&](const ChunkMutationPlan &plan) {
		return discovery.requiresQuery(plan, true, 9) ? SAUNAFS_ERROR_NOCHUNKSERVERS
		                                              : SAUNAFS_STATUS_OK;
	});
	ChunkOperationsInMemory operations;
	uint64_t target = 0;
	EXPECT_EQ(operations.multiTruncate(context, 17, 0, 1000, 1, false, false, &target),
	          SAUNAFS_ERROR_NOCHUNKSERVERS);
	EXPECT_EQ(notifications, 0U);
	std::vector<ChunkPartLocation> parts;
	EXPECT_EQ(chunk_get_mutation_parts(17, 3, parts, 255), SAUNAFS_STATUS_OK);
}

TEST_F(ChunkMutationPlanTest, ClientAssistedTruncateDiscoversBeforeAnUnchangedWriteStart) {
	const ChunkPartType parity(slice_traits::ec::getSliceType(3, 1), 3);
	install({{&servers[0], {}}, {&servers[1], parity}});
	const auto truncate = chunk_plan_truncate(17, 0, 1000, 1, true, false);
	ASSERT_EQ(truncate.status, SAUNAFS_ERROR_NOTPOSSIBLE);
	const auto write = chunk_plan_modify(17, 0, 1, false, 0);
	ASSERT_EQ(write.status, SAUNAFS_STATUS_OK);
	ASSERT_EQ(write.targetVersion, write.chunkVersion);

	// Ordinary writes reuse their version, but an EC truncate must discover
	// before granting the same lock: its client is about to zero existing data.
	ChunkMutationDiscovery discovery;
	EXPECT_FALSE(discovery.requiresQuery(write, true, 9));
	EXPECT_FALSE(discovery.requiresQuery(truncate, false, 9));
	ASSERT_TRUE(discovery.requiresQuery(truncate, true, 9));
	EXPECT_EQ(discovery.chunkId, 17U);
	EXPECT_EQ(discovery.version, 3U);

	discovery.complete = true;
	EXPECT_FALSE(discovery.requiresQuery(truncate, true, 9));
	EXPECT_FALSE(discovery.requiresQuery(write, true, 9));
	EXPECT_TRUE(discovery.requiresQuery(truncate, true, 10));
}

TEST_F(ChunkMutationPlanTest, IdentityBackendDoesNotRequireInventoryDiscovery) {
	class IdentityOperations : public ChunkOperationsInMemory {
		bool requestsChunkserverIdentity() const override { return true; }
	};
	install({{&servers[0], {}}}, true);
	auto previousOperations = std::move(gChunkOperations);
	gChunkOperations = std::make_unique<IdentityOperations>();
	ChunkMutationDiscovery discovery;
	const auto status =
	    matocsserv_check_mutation_discovery(chunk_plan_modify(17, 0, 1, false, 0), discovery);
	gChunkOperations = std::move(previousOperations);
	EXPECT_EQ(status, SAUNAFS_STATUS_OK);
	EXPECT_EQ(discovery.chunkId, 0U);
}

TEST_F(ChunkMutationPlanTest, DiscoveryFromAnUnreadablePlanAuthorizesTheReplannedWrite) {
	gFSOperations = std::make_unique<CacheTestFilesystemOperations>(goal_config::defaultGoal(1));
	chunk_invalidate_goal_cache();
	install({}, true);
	ChunkMutationDiscovery discovery;
	FilesystemOperationContext context;
	context.setChunkMutationCheck([&](const ChunkMutationPlan &plan) {
		return discovery.requiresQuery(plan, true, 9) ? SAUNAFS_ERROR_NOCHUNKSERVERS
		                                              : SAUNAFS_STATUS_OK;
	});
	ChunkOperationsInMemory operations;
	uint32_t lockId = 0;
	uint64_t target = 0;
	uint8_t operation = 0;
	ASSERT_EQ(operations.multiModify(context, 17, &lockId, 1, false, &operation, &target, 0),
	          SAUNAFS_ERROR_CHUNKLOST);
	EXPECT_EQ(discovery.chunkId, 17U);
	EXPECT_EQ(discovery.version, 3U);

	// The existing CHUNKLOST discovery must not cause an extra failed client retry.
	chunk_server_has_chunk(connections[0], 17, 3, {});
	discovery.complete = true;
	EXPECT_EQ(operations.multiModify(context, 17, &lockId, 1, false, &operation, &target, 0),
	          SAUNAFS_STATUS_OK);
}

TEST_F(ChunkMutationFullGoalTest, CountsOnlyTheDestinationsOfTheVersionMove) {
	install({{&servers[0], {}}, {&servers[1], {}}}, true);
	const auto complete = plan();
	ASSERT_EQ(complete.status, SAUNAFS_STATUS_OK);
	EXPECT_TRUE(chunk_mutation_has_full_goal(complete));

	auto subset = complete;
	subset.parts.pop_back();
	EXPECT_FALSE(chunk_mutation_has_full_goal(subset));
	// Repeating a destination must not turn a single replica into goal 2.
	subset.parts.push_back(subset.parts.front());
	EXPECT_FALSE(chunk_mutation_has_full_goal(subset));
}

TEST_F(ChunkMutationFullGoalTest, RequiresAllECFragmentsRatherThanJustThreeParts) {
	setGoal("1 ec21: $ec(2,1)");
	install({{&servers[0], ec(0)}, {&servers[1], ec(1)}, {&servers[2], ec(2)}}, true);
	EXPECT_TRUE(chunk_mutation_has_full_goal(plan()));

	install({{&servers[0], ec(0)}, {&servers[1], ec(0)}, {&servers[2], ec(1)}}, true);
	EXPECT_FALSE(chunk_mutation_has_full_goal(plan()));
	// A replicated copy cannot fill a missing fragment of the requested EC goal.
	install({{&servers[0], ec(0)}, {&servers[1], ec(1)}, {&servers[2], {}}}, true);
	EXPECT_FALSE(chunk_mutation_has_full_goal(plan()));
}

TEST_F(ChunkMutationFullGoalTest, RejectsFragmentsSharingAChunkserver) {
	setGoal("1 ec21: $ec(2,1)");
	install({{&servers[0], ec(0)}, {&servers[0], ec(1)}, {&servers[1], ec(2)}}, true);
	EXPECT_FALSE(chunk_mutation_has_full_goal(plan()));
}

TEST_F(ChunkMutationFullGoalTest, RespectsConfiguredIPSeparation) {
	matocsserv_test_connection_free(connections[1]);
	connections[1] = matocsserv_test_connection(&servers[1], 0x7f000001, 9423,
	                                            kFirstVersionWithChunkserverSideChunkLock);
	install({{&servers[0], {}}, {&servers[1], {}}}, true);
	const auto mutation = plan();
	gAvoidSameIpChunkservers = false;
	EXPECT_TRUE(chunk_mutation_has_full_goal(mutation));
	gAvoidSameIpChunkservers = true;
	EXPECT_FALSE(chunk_mutation_has_full_goal(mutation));
}

TEST_F(ChunkMutationFullGoalTest, RequiresTheRequestedLabels) {
	setGoal("1 labelled: A B");
	servers[0].label = MediaLabel("A");
	servers[1].label = MediaLabel("A");
	install({{&servers[0], {}}, {&servers[1], {}}}, true);
	const auto mutation = plan();
	EXPECT_FALSE(chunk_mutation_has_full_goal(mutation));
	servers[1].label = MediaLabel("B");
	EXPECT_TRUE(chunk_mutation_has_full_goal(mutation));
}

TEST_F(ChunkMutationFullGoalTest, RejectsStaleDisconnectedAndReplacedDestinations) {
	install({{&servers[0], {}}, {&servers[1], {}}}, true);
	const auto mutation = plan();
	ASSERT_TRUE(chunk_mutation_has_full_goal(mutation));
	ASSERT_EQ(chunk_set_version(17, 4), SAUNAFS_STATUS_OK);
	EXPECT_FALSE(chunk_mutation_has_full_goal(mutation));
	install({{&servers[0], {}}, {&servers[1], {}}}, true);

	auto *connection = std::exchange(servers[1].eptr, nullptr);
	EXPECT_FALSE(chunk_mutation_has_full_goal(mutation));
	servers[1].eptr = connection;
	++servers[1].connectionGeneration;
	connect(1);
	EXPECT_FALSE(chunk_mutation_has_full_goal(mutation));
}

TEST_F(ChunkMutationFullGoalTest, ChecksECZeroingBeforeSelectingItsWriteDestinations) {
	setGoal("1 ec21: $ec(2,1)");
	install({{&servers[0], ec(0)}, {&servers[1], ec(1)}, {&servers[2], ec(2)}});
	const auto truncate = chunk_plan_truncate(17, 0, 1000, 1, true, false);
	ASSERT_EQ(truncate.status, SAUNAFS_ERROR_NOTPOSSIBLE);
	ASSERT_TRUE(truncate.parts.empty());
	EXPECT_TRUE(chunk_mutation_has_full_goal(truncate));
	chunk_lost(connections[0], 17, ec(0));
	EXPECT_FALSE(chunk_mutation_has_full_goal(truncate));
}

TEST_F(ChunkMutationFullGoalTest, BusyPartsDoNotAuthorizeECZeroing) {
	setGoal("1 ec21: $ec(2,1)");
	install({{&servers[0], ec(0)}, {&servers[1], ec(1)}, {&servers[2], ec(2)}}, true);
	uint8_t operation = 0;
	ASSERT_TRUE(chunk_apply_mutation_plan(plan(), operation));
	ChunkMutationPlan truncate;
	truncate.chunkId = 17;
	truncate.chunkVersion = 4;
	truncate.status = SAUNAFS_ERROR_NOTPOSSIBLE;
	EXPECT_FALSE(chunk_mutation_has_full_goal(truncate));
}

namespace {

// What the sweep sees of a backend that has the chunks in records of its own: it lets the sweep
// forget idle chunks, and holds the ones a test names.
class ForgettingBackend : public ChunkOperationsInMemory {
public:
	bool forgetsIdleChunks() const override { return true; }
	bool holdsChunk(uint64_t chunkid) const override { return held.contains(chunkid); }
	std::set<uint64_t> held;  ///< Chunks the backend says it still works on.
};

/// The chunk loop's sweep of the bucket of @p chunkid, for a backend that forgets idle chunks
/// and holds none: whether the chunk is still in the table afterwards.
bool sweepKeeps(uint64_t chunkid) {
	auto previous = std::move(gChunkOperations);
	gChunkOperations = std::make_unique<ForgettingBackend>();
	chunk_test_sweep_bucket(chunkid);
	gChunkOperations = std::move(previous);
	return chunk_exists(chunkid);
}

// For a backend that forgets idle chunks, the chunk loop's sweep also drops a chunk that is idle
// and that the backend does not hold. That chunk still exists, so nothing is reported, and the
// table's counters and checksum no longer count it; the sweep's delete of a chunk with no file
// and no part still reports. Chunk 17 starts idle, with one file, one valid part and no lock:
// the first case shows that the sweep drops it, and each "Keeps" case changes one thing in it.
class IdleChunkSweepTest : public ChunkMutationPlanTest {
protected:
	void SetUp() override {
		ChunkMutationPlanTest::SetUp();
		install({{&servers[0], {}}});
		previousOperations = std::move(gChunkOperations);
		auto owned = std::make_unique<ForgettingBackend>();
		backend = owned.get();
		gChunkOperations = std::move(owned);
		previousRemovedSignal = std::move(gChunkRemovedSignal);
		gChunkRemovedSignal = {};
		gChunkRemovedSignal.connect([this]([[maybe_unused]] uint64_t chunkid) { ++removals; });
		// The table's checksum includes the next chunk id, which it asks the generator for.
		previousIdGenerator = std::move(gChunkIdGenerator);
		gChunkIdGenerator = std::make_unique<IdGeneratorIncremental<uint64_t>>();
	}
	void TearDown() override {
		gChunkIdGenerator = std::move(previousIdGenerator);
		gChunkRemovedSignal = std::move(previousRemovedSignal);
		gChunkOperations = std::move(previousOperations);
		ChunkMutationPlanTest::TearDown();
	}
	/// Chunk 17 as installed, under a lock that lasts until @p lockedto.
	void lockUntil(uint32_t lockedto) {
		ASSERT_EQ(chunk_replace_part_locations(17, 3, 77, lockedto, {{&servers[0], {}}}, 255,
		                                       {{1, 1}}, false),
		          SAUNAFS_STATUS_OK);
	}
	bool sweepKeepsTheChunk() {
		chunk_test_sweep_bucket(17);
		return chunk_exists(17);
	}
	ForgettingBackend *backend = nullptr;
	std::unique_ptr<IChunkOperations> previousOperations;
	Signal<uint64_t> previousRemovedSignal;
	std::unique_ptr<IIdGeneratorWithState<uint64_t>> previousIdGenerator;
	unsigned removals = 0;
};

}  // namespace

TEST_F(IdleChunkSweepTest, DropsTheIdleChunkOfTheFixture) { EXPECT_FALSE(sweepKeepsTheChunk()); }

TEST_F(IdleChunkSweepTest, KeepsAChunkWithoutAFile) {
	// Its parts wait for chunk_reclaim_unreferenced, which finds them through the table.
	ASSERT_EQ(chunk_replace_part_locations(17, 3, 0, 0, {{&servers[0], {}}}, 255, {}, false),
	          SAUNAFS_STATUS_OK);
	EXPECT_TRUE(sweepKeepsTheChunk());
}

TEST_F(IdleChunkSweepTest, KeepsALockedChunk) {
	lockUntil(static_cast<uint32_t>(eventloop_time()) + 100);
	EXPECT_TRUE(sweepKeepsTheChunk());
}

TEST_F(IdleChunkSweepTest, KeepsAChunkWhoseExpiredLockWasNotReleased) {
	// The writer may still come back to its lock and end its write on this chunk.
	lockUntil(1);
	ASSERT_GT(eventloop_time(), 1U) << "the lock has not expired";
	EXPECT_TRUE(sweepKeepsTheChunk());
}

TEST_F(IdleChunkSweepTest, KeepsAChunkThatOwesAVersionIncrease) {
	// The table's flag makes the next write move the version; a chunk loaded again has it only
	// when its record says so.
	install({{&servers[0], {}}}, true);
	EXPECT_TRUE(sweepKeepsTheChunk());
}

TEST_F(IdleChunkSweepTest, KeepsAChunkWithAPartAtAnOlderVersion) {
	// A chunkserver reported an older copy: the table keeps it as invalid, for a repair.
	chunk_server_has_chunk(connections[1], 17, 2, {});
	EXPECT_TRUE(sweepKeepsTheChunk());

	// Without that part the chunk is idle again.
	chunk_forget_parts_at_other_versions(17);
	EXPECT_FALSE(sweepKeepsTheChunk());
}

// The grant of a write sends a lock command to the chunkserver, and the client's lock is
// released in the table (chunk_unlock) before the chunkserver answered. The part, busy and being
// written, then leaves the chunk on a delete status nobody asked for: only the operation that
// still runs keeps the chunk.
TEST_F(ChunkserverSideLockPlanTest, AnOperationStillRunningKeepsTheChunkAfterItsUnlock) {
	install({{&servers[0], {}}});
	const auto grant = chunk_plan_modify(17, 77, 1, false, 0);
	ASSERT_EQ(grant.status, SAUNAFS_STATUS_OK);
	uint8_t operation = 255;
	ASSERT_TRUE(chunk_apply_mutation_plan(grant, operation));
	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);
	chunk_got_delete_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	ASSERT_TRUE(chunk_operation_running(17));
	ASSERT_FALSE(chunk_server_holds_valid_part(17, servers[0].eptr));
	ASSERT_FALSE(chunk_needs_version_increase(17));
	EXPECT_TRUE(sweepKeeps(17));
}

// The chunkserver answered the lock command, so no operation runs. The client's write end then
// releases the lock in the table (chunk_unlock), and the chunkserver has not confirmed the end
// of the write: the part is still being written, and the sweep keeps the chunk until it has.
TEST_F(ChunkserverSideLockPlanTest, APartStillBeingWrittenKeepsTheChunkAfterItsUnlock) {
	install({{&servers[0], {}}});
	const auto grant = chunk_plan_modify(17, 77, 1, false, 0);
	ASSERT_EQ(grant.status, SAUNAFS_STATUS_OK);
	uint8_t operation = 255;
	ASSERT_TRUE(chunk_apply_mutation_plan(grant, operation));
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	ASSERT_FALSE(chunk_operation_running(17));

	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);
	EXPECT_TRUE(sweepKeeps(17));

	chunk_got_writeend_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	EXPECT_FALSE(sweepKeeps(17));
}

// The grant of these tests: install() leaves the chunk at version 3, and the write start presents
// lock id 77.
constexpr uint32_t kGrantVersion = 3;
constexpr uint32_t kGrantLock = 77;
constexpr uint32_t kRelease = SAU_MATOCS_RELEASE_UNUSED_CHUNK_LOCK;

/// Chunk 17 granted to a writer: its lock commands are sent and its parts marked.
void grantTheWriter() {
	const auto grant = chunk_plan_modify(17, kGrantLock, 1, false, 0);
	ASSERT_EQ(grant.status, SAUNAFS_STATUS_OK);
	uint8_t operation = 255;
	ASSERT_TRUE(chunk_apply_mutation_plan(grant, operation));
}

// A client whose grant ended before it opened its part (it left while its write start waited, or
// it gave up on the chunkserver) sends that chunkserver nothing, so no write end comes and the
// part's mark would lock the chunk until a restart. A writer that waits asks the chunkserver; its
// answer that nobody used the lock ends the write for that part.
TEST_F(ChunkserverSideLockPlanTest, AWaitingWriterAsksForTheUnusedLockOfAnEndedGrant) {
	connect(0, kFirstVersionWithUnusedChunkLockRelease);
	install({{&servers[0], {}}});
	grantTheWriter();
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);

	// While the grant lasts a new writer waits, and nothing is asked.
	EXPECT_EQ(chunk_plan_modify(17, 0, 1, false, 0).status, SAUNAFS_ERROR_LOCKED);
	EXPECT_EQ(queued(0, kRelease), 0U);

	// The grant ended without the chunkserver's write end: the waiting writer asks.
	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);
	EXPECT_EQ(chunk_plan_modify(17, 0, 1, false, 0).status, SAUNAFS_ERROR_LOCKED);
	EXPECT_EQ(queued(0, kRelease), 1U);

	chunk_got_unused_lock_release(servers[0].eptr, 17, kGrantVersion, {}, kGrantLock,
	                              static_cast<uint8_t>(UnusedChunkLockRelease::kReleased));
	EXPECT_EQ(chunk_plan_modify(17, 0, 1, false, 0).status, SAUNAFS_STATUS_OK);
}

// A truncate that waits on the marks of an ended grant asks, as a waiting writer does.
TEST_F(ChunkserverSideLockPlanTest, AWaitingTruncateAsksForTheUnusedLockOfAnEndedGrant) {
	connect(0, kFirstVersionWithUnusedChunkLockRelease);
	install({{&servers[0], {}}});
	grantTheWriter();
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);

	EXPECT_EQ(chunk_plan_truncate(17, 0, 1000, 1, false, false).status, SAUNAFS_ERROR_LOCKED);
	EXPECT_EQ(queued(0, kRelease), 1U);
}

// A key-value backend loads the stored parts into the cached chunk before it plans a write start,
// and the marks refuse that load first: the refused load asks, as a waiting writer does.
TEST_F(ChunkserverSideLockPlanTest, ARefusedLoadOfTheStoredPartsAsksForTheUnusedLock) {
	connect(0, kFirstVersionWithUnusedChunkLockRelease);
	install({{&servers[0], {}}});
	grantTheWriter();
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);

	EXPECT_EQ(chunk_replace_part_locations(17, kGrantVersion, kGrantLock, 0, {{&servers[0], {}}},
	                                       255, {}, false),
	          SAUNAFS_ERROR_LOCKED);
	EXPECT_EQ(queued(0, kRelease), 1U);
}

// Until its lock command is answered the chunkserver may not hold the lock yet, so an answer
// could not tell an unused lock from one still to come: nothing is asked before.
TEST_F(ChunkserverSideLockPlanTest, NothingIsAskedWhileALockCommandAwaitsItsAnswer) {
	connect(0, kFirstVersionWithUnusedChunkLockRelease);
	install({{&servers[0], {}}});
	grantTheWriter();
	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);

	EXPECT_EQ(chunk_replace_part_locations(17, kGrantVersion, kGrantLock, 0, {{&servers[0], {}}},
	                                       255, {}, false),
	          SAUNAFS_ERROR_LOCKED);
	EXPECT_EQ(queued(0, kRelease), 0U);

	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	EXPECT_EQ(chunk_replace_part_locations(17, kGrantVersion, kGrantLock, 0, {{&servers[0], {}}},
	                                       255, {}, false),
	          SAUNAFS_ERROR_LOCKED);
	EXPECT_EQ(queued(0, kRelease), 1U);
}

// The mark protects acknowledged data still flushing under a session's lock: only the answer about
// the ended grant, at its version, that no session holds the lock clears it.
TEST_F(ChunkserverSideLockPlanTest, OnlyAnAnswerThatNoSessionHoldsTheEndedGrantsLockClearsItsMark) {
	install({{&servers[0], {}}});
	grantTheWriter();
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	const auto released = static_cast<uint8_t>(UnusedChunkLockRelease::kReleased);

	// Before the grant ended, the answer is about a write that may still open the part.
	chunk_got_unused_lock_release(servers[0].eptr, 17, kGrantVersion, {}, kGrantLock, released);
	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);
	EXPECT_EQ(chunk_plan_modify(17, 0, 1, false, 0).status, SAUNAFS_ERROR_LOCKED);

	// Answers about another grant or another version.
	chunk_got_unused_lock_release(servers[0].eptr, 17, kGrantVersion, {}, kGrantLock - 1, released);
	chunk_got_unused_lock_release(servers[0].eptr, 17, kGrantVersion - 1, {}, kGrantLock, released);
	EXPECT_EQ(chunk_plan_modify(17, 0, 1, false, 0).status, SAUNAFS_ERROR_LOCKED);

	// A session holds the lock: the mark stays until the session's own write end.
	chunk_got_unused_lock_release(servers[0].eptr, 17, kGrantVersion, {}, kGrantLock,
	                              static_cast<uint8_t>(UnusedChunkLockRelease::kBusy));
	EXPECT_EQ(chunk_plan_modify(17, 0, 1, false, 0).status, SAUNAFS_ERROR_LOCKED);
	chunk_got_writeend_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	EXPECT_EQ(chunk_plan_modify(17, 0, 1, false, 0).status, SAUNAFS_STATUS_OK);
}

// A lock that ended with its session leaves nothing to release: the answer ends the write for that
// part as the session's own notice would, through the same backend call.
TEST_F(ChunkserverSideLockPlanTest, AnAbsentLockEndsTheWriteForItsPart) {
	install({{&servers[0], {}}});
	grantTheWriter();
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);

	chunk_got_unused_lock_release(servers[0].eptr, 17, kGrantVersion, {}, kGrantLock,
	                              static_cast<uint8_t>(UnusedChunkLockRelease::kAbsent));
	EXPECT_EQ(backend->writeEnds, 1U);
	EXPECT_EQ(chunk_plan_modify(17, 0, 1, false, 0).status, SAUNAFS_STATUS_OK);
}

// Another metadata server's write holds the part of chunkserver 0: this metadata server drops only
// its own mark there, and chunkserver 1's part keeps its mark until its notice.
TEST_F(ChunkserverSideLockPlanTest, AnotherServersLockDropsOnlyThisServersMark) {
	install({{&servers[0], {}}, {&servers[1], {}}});
	grantTheWriter();
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	chunk_got_chunklock_status(servers[1].eptr, 17, {}, SAUNAFS_STATUS_OK);
	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);

	chunk_got_unused_lock_release(servers[0].eptr, 17, kGrantVersion, {}, kGrantLock,
	                              static_cast<uint8_t>(UnusedChunkLockRelease::kOtherOwner));
	EXPECT_EQ(chunk_plan_modify(17, 0, 1, false, 0).status, SAUNAFS_ERROR_LOCKED);
	chunk_got_writeend_status(servers[1].eptr, 17, {}, SAUNAFS_STATUS_OK);
	EXPECT_EQ(chunk_plan_modify(17, 0, 1, false, 0).status, SAUNAFS_STATUS_OK);
}

/// The test filesystem, without the metadata a version increase logs to.
class VersionIncreaseFilesystem : public CacheTestFilesystemOperations {
public:
	void increaseChunkVersion(const FilesystemOperationContext &, uint64_t) override {}
};

// A failed write on one part owes the chunk a version increase, which starts once no part is
// marked; dropping the last mark for another metadata server's lock starts it too.
TEST_F(ChunkserverSideLockPlanTest, AnotherServersLockStillStartsAnOwedVersionIncrease) {
	gFSOperations = std::make_unique<VersionIncreaseFilesystem>();
	install({{&servers[0], {}}, {&servers[1], {}}});
	grantTheWriter();
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	chunk_got_chunklock_status(servers[1].eptr, 17, {}, SAUNAFS_STATUS_OK);
	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);
	chunk_got_writeend_status(servers[1].eptr, 17, {}, SAUNAFS_ERROR_IO);
	const auto versionChanges = [this] {
		return queued(0, SAU_MATOCS_SET_VERSION) + queued(0, SAU_MATOCS_SET_VERSION_AND_LOCK);
	};
	const size_t before = versionChanges();

	chunk_got_unused_lock_release(servers[0].eptr, 17, kGrantVersion, {}, kGrantLock,
	                              static_cast<uint8_t>(UnusedChunkLockRelease::kOtherOwner));
	EXPECT_EQ(versionChanges(), before + 1);
}

// An older chunkserver drops its connection on a command it does not know: it is never asked.
TEST_F(ChunkserverSideLockPlanTest, AChunkserverTooOldForTheRequestIsNotAsked) {
	connect(0, saunafsVersion(5, 13, 0));
	install({{&servers[0], {}}});
	grantTheWriter();
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);

	EXPECT_EQ(chunk_plan_modify(17, 0, 1, false, 0).status, SAUNAFS_ERROR_LOCKED);
	EXPECT_EQ(queued(0, kRelease), 0U);
}

// A client keeps its lock id when a request to the metadata server fails on I/O, and retries with
// it. Once its grant ended, a release asked meanwhile can drop a marked part's chunkserver lock,
// and a renewal sends a marked part no new lock: the retry waits as any writer does, and renews
// with a new chunkserver lock once the mark is cleared.
TEST_F(ChunkserverSideLockPlanTest, AnEndedGrantRenewsOnlyAfterItsMarksAreCleared) {
	connect(0, kFirstVersionWithUnusedChunkLockRelease);
	install({{&servers[0], {}}});
	grantTheWriter();
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);

	// The retry under the ended grant waits for this chunk and asks.
	const auto refused = chunk_plan_modify(17, kGrantLock, 1, false, 0);
	EXPECT_EQ(refused.status, SAUNAFS_ERROR_LOCKED);
	EXPECT_EQ(refused.targetChunkId, 17U);
	EXPECT_EQ(queued(0, kRelease), 1U);

	// Once the lock is released, the same lock id renews and locks the part again.
	chunk_got_unused_lock_release(servers[0].eptr, 17, kGrantVersion, {}, kGrantLock,
	                              static_cast<uint8_t>(UnusedChunkLockRelease::kReleased));
	const auto renewal = chunk_plan_modify(17, kGrantLock, 1, false, 0);
	ASSERT_EQ(renewal.status, SAUNAFS_STATUS_OK);
	uint8_t operation = 255;
	ASSERT_TRUE(chunk_apply_mutation_plan(renewal, operation));
	EXPECT_EQ(queued(0, SAU_MATOCS_LOCK_CHUNK), 2U);
}

// No release reaches an older chunkserver, so its lock stays: the retry under the ended grant
// renews at once, and its session joins that lock, as before.
TEST_F(ChunkserverSideLockPlanTest, AnEndedGrantOnAChunkserverNeverAskedRenewsAtOnce) {
	connect(0, saunafsVersion(5, 13, 0));
	install({{&servers[0], {}}});
	grantTheWriter();
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);

	EXPECT_EQ(chunk_plan_modify(17, kGrantLock, 1, false, 0).status, SAUNAFS_STATUS_OK);
	EXPECT_EQ(queued(0, kRelease), 0U);
}

// A truncate under the chunk's lock id keeps its own rule: planned under an ended grant with the
// part still marked, it applies, as before.
TEST_F(ChunkserverSideLockPlanTest, ATruncateUnderAnEndedGrantKeepsItsOwnLockRule) {
	connect(0, kFirstVersionWithUnusedChunkLockRelease);
	install({{&servers[0], {}}});
	grantTheWriter();
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);

	const auto truncatePlan = chunk_plan_truncate(17, kGrantLock, 1000, 1, false, false);
	ASSERT_EQ(truncatePlan.status, SAUNAFS_STATUS_OK);
	EXPECT_TRUE(chunk_mutation_plan_current(truncatePlan));
}

// A key-value backend applies a plan later than it made it: a renewal planned while the grant
// lasted does not apply once the grant ended with the part still marked.
TEST_F(ChunkserverSideLockPlanTest, ARenewalPlannedBeforeItsGrantEndedDoesNotApplyAfter) {
	connect(0, kFirstVersionWithUnusedChunkLockRelease);
	install({{&servers[0], {}}});
	grantTheWriter();
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	const auto renewal = chunk_plan_modify(17, kGrantLock, 1, false, 0);
	ASSERT_EQ(renewal.status, SAUNAFS_STATUS_OK);

	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);
	EXPECT_FALSE(chunk_mutation_plan_current(renewal));
}

// A grant can end while its lock command still waits (its client left). An answer decided before
// that lock was installed arrives first: it leaves the new mark, which the lock's end or a later
// answer clears.
TEST_F(ChunkserverSideLockPlanTest, AnAnswerArrivingWhileALockCommandWaitsLeavesItsMark) {
	connect(0, kFirstVersionWithUnusedChunkLockRelease);
	install({{&servers[0], {}}});
	grantTheWriter();
	ASSERT_EQ(chunk_unlock(17), SAUNAFS_STATUS_OK);

	chunk_got_unused_lock_release(servers[0].eptr, 17, kGrantVersion, {}, kGrantLock,
	                              static_cast<uint8_t>(UnusedChunkLockRelease::kAbsent));
	chunk_got_chunklock_status(servers[0].eptr, 17, {}, SAUNAFS_STATUS_OK);
	EXPECT_EQ(chunk_plan_modify(17, 0, 1, false, 0).status, SAUNAFS_ERROR_LOCKED);
}

TEST_F(IdleChunkSweepTest, DropsAnIdleChunkAndTakesBackWhatItAddedToTheTable) {
	// Chunk 18 is made like chunk 17: one file of goal 1, one valid part.
	const auto count = chunk_count();
	const auto checksum = chunk_checksum(ChecksumMode::kGetCurrent);
	const auto safe = chunk_get_availability_state().safeChunks(1);
	chunk_create_with_goal_counters(18, 3, {{1, 1}}, 0, 0);
	ASSERT_EQ(chunk_replace_part_locations(18, 3, 0, 0, {{&servers[0], {}}}, 255, {{1, 1}}, false),
	          SAUNAFS_STATUS_OK);
	ASSERT_EQ(chunk_count(), count + 1);
	ASSERT_NE(chunk_checksum(ChecksumMode::kGetCurrent), checksum);
	ASSERT_EQ(chunk_get_availability_state().safeChunks(1), safe + 1);

	chunk_test_sweep_bucket(18);

	EXPECT_FALSE(chunk_exists(18));
	EXPECT_EQ(removals, 0U) << "a chunk the sweep only forgot was reported as removed";
	EXPECT_EQ(chunk_count(), count);
	EXPECT_EQ(chunk_checksum(ChecksumMode::kGetCurrent), checksum);
	EXPECT_EQ(chunk_get_availability_state().safeChunks(1), safe);

	// The chunk is loaded again like one the table never held.
	chunk_create_with_goal_counters(18, 3, {{1, 1}}, 0, 0);
	EXPECT_TRUE(chunk_exists(18));
	EXPECT_EQ(chunk_count(), count + 1);
}

TEST_F(IdleChunkSweepTest, ADroppedChunkIsAlsoTakenOutOfARecalculationThatPassedIt) {
	// A whole recalculation first: from here the table's checksum is the recalculated one.
	while (chunks_update_checksum_a_bit(1000) == ChecksumRecalculationStatus::kInProgress) {}

	// A step of the next recalculation stops after the first bucket that has a chunk. Chunk 17
	// is the only chunk, so the recalculation has passed its bucket when the chunk is dropped.
	ASSERT_EQ(chunk_count(), 1U);
	ASSERT_EQ(chunks_update_checksum_a_bit(1), ChecksumRecalculationStatus::kInProgress);
	chunk_test_sweep_bucket(17);
	ASSERT_FALSE(chunk_exists(17));

	// The recalculation ends without a mismatch: a mismatch replaces the table's checksum.
	const auto checksum = chunk_checksum(ChecksumMode::kGetCurrent);
	while (chunks_update_checksum_a_bit(1000) == ChecksumRecalculationStatus::kInProgress) {}
	EXPECT_EQ(chunk_checksum(ChecksumMode::kGetCurrent), checksum);
}

TEST_F(IdleChunkSweepTest, KeepsAnIdleChunkTheBackendHolds) {
	backend->held.insert(17);
	chunk_test_sweep_bucket(17);
	EXPECT_TRUE(chunk_exists(17));
}

TEST_F(IdleChunkSweepTest, StillFreesAChunkWithoutFileAndPartAndReportsIt) {
	chunk_create_with_goal_counters(18, 1, {}, 0, 0);
	chunk_test_sweep_bucket(18);
	EXPECT_FALSE(chunk_exists(18));
	EXPECT_EQ(removals, 1U);
}

TEST_F(IdleChunkSweepTest, TheInMemoryBackendKeepsAnIdleChunk) {
	gChunkOperations = std::make_unique<ChunkOperationsInMemory>();
	chunk_test_sweep_bucket(17);
	EXPECT_TRUE(chunk_exists(17));
	EXPECT_EQ(removals, 0U);
}

// The repair choice from the parts of a chunk counted per version. The chunk of these tests is
// at version 3 and its parts are of ec(2,1), where two parts are a full copy and one is not.

namespace {

/// A calculator that holds the given parts of an ec(2,1) chunk.
ChunkCopiesCalculator ec21Parts(std::initializer_list<int> parts) {
	ChunkCopiesCalculator calculator;
	for (const int part : parts) {
		calculator.addPart(slice_traits::ec::ChunkPartType(2, 1, part), MediaLabel("A"));
	}
	return calculator;
}

}  // namespace

TEST(ChunkRepairPlanFromCopiesTest, TheHighestVersionWithAFullCopyIsAdopted) {
	// Version 3 has one part. Versions 2 and 1 are both complete: the higher one is taken.
	const ChunkCopiesByVersion calculators{
	    {3, ec21Parts({0})}, {2, ec21Parts({0, 1})}, {1, ec21Parts({0, 1})}};

	const auto plan = chunk_plan_repair_from_copies(calculators, 3, 0);
	EXPECT_EQ(plan.action, ChunkRepairAction::kSetVersion);
	EXPECT_EQ(plan.version, 2U);

	// A repair that only corrects versions adopts it too.
	const auto correctOnlyPlan = chunk_plan_repair_from_copies(calculators, 3, 1);
	EXPECT_EQ(correctOnlyPlan.action, ChunkRepairAction::kSetVersion);
	EXPECT_EQ(correctOnlyPlan.version, 2U);
}

TEST(ChunkRepairPlanFromCopiesTest, NothingChangesWhenTheCurrentVersionIsTheHighestWithAFullCopy) {
	// Version 2 is complete too, but the chunk's own version already is.
	const ChunkCopiesByVersion calculators{{3, ec21Parts({0, 1})}, {2, ec21Parts({0, 1})}};

	EXPECT_EQ(chunk_plan_repair_from_copies(calculators, 3, 0).action,
	          ChunkRepairAction::kUnchanged);
}

TEST(ChunkRepairPlanFromCopiesTest, ANewerVersionWithAFullCopyWinsOverTheCurrentOne) {
	// The chunk's own version 3 is complete, and so is version 4: the newer one is taken.
	const ChunkCopiesByVersion calculators{{4, ec21Parts({0, 1})}, {3, ec21Parts({0, 1})}};

	const auto plan = chunk_plan_repair_from_copies(calculators, 3, 0);
	EXPECT_EQ(plan.action, ChunkRepairAction::kSetVersion);
	EXPECT_EQ(plan.version, 4U);
}

TEST(ChunkRepairPlanFromCopiesTest, WithoutAFullCopyTheReferenceIsErasedUnlessCorrectOnly) {
	// One part at each version: parts of different versions do not make a copy together.
	const ChunkCopiesByVersion calculators{{3, ec21Parts({0})}, {2, ec21Parts({1})}};

	EXPECT_EQ(chunk_plan_repair_from_copies(calculators, 3, 0).action,
	          ChunkRepairAction::kEraseReference);

	// A repair that only corrects versions leaves a chunk it cannot recover as it is.
	EXPECT_EQ(chunk_plan_repair_from_copies(calculators, 3, 1).action,
	          ChunkRepairAction::kUnchanged);
}

TEST(ChunkRepairPlanFromCopiesTest, AChunkWithNoPartIsErasedUnlessCorrectOnly) {
	const ChunkCopiesByVersion noParts;

	EXPECT_EQ(chunk_plan_repair_from_copies(noParts, 3, 0).action,
	          ChunkRepairAction::kEraseReference);
	EXPECT_EQ(chunk_plan_repair_from_copies(noParts, 3, 1).action, ChunkRepairAction::kUnchanged);
}
