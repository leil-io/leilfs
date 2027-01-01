/*
   Copyright 2005-2010 Jakub Kruszona-Zawadzki, Gemius SA
   Copyright 2013-2014 EditShare
   Copyright 2013-2017 Skytechnology sp. z o.o.
   Copyright 2023      Leil Storage OÜ


   LeilFS is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, version 3.

   LeilFS is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with LeilFS  If not, see <http://www.gnu.org/licenses/>.
 */

#include "common/platform.h"

#include "master/chunks.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <syslog.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/chunk_copies_calculator.h"
#include "common/chunk_version_with_todel_flag.h"
#include "common/chunks_availability_state.h"
#include "common/compact_vector.h"
#include "common/coroutine.h"
#include "common/counting_sort.h"
#include "common/datapack.h"
#include "common/event_loop.h"
#include "common/exceptions.h"
#include "common/flat_set.h"
#include "common/goal.h"
#include "common/hashfn.h"
#include "common/linear_assignment_cache.h"
#include "common/loop_watchdog.h"
#include "common/massert.h"
#include "common/saunafs_version.h"
#include "common/slice_traits.h"
#include "common/small_vector.h"
#include "master/checksum.h"
#include "master/chunk_goal_counters.h"
#include "master/chunk_metadata.h"
#include "master/chunk_operations_interface.h"
#include "master/chunkserver_db.h"
#include "master/filesystem.h"
#include "master/filesystem_operations_interface.h"
#include "master/get_servers_for_new_chunk.h"
#include "master/goal_cache.h"
#include "master/id_generator_incremental.h"
#include "metrics/metrics.h"
#include "protocol/SFSCommunication.h"
#include "slogger/slogger.h"

#ifdef METARESTORE
#  include <ctime>
#else
#  include "config/cfg.h"
#  include "common/main.h"
#  include "common/random.h"
#  include "master/chunk_repair_discovery.h"
#  include "master/matoclserv.h"
#  include "master/matocsserv.h"
#  include "master/topology.h"
#endif

#define MINLOOPTIME 1
#define MAXLOOPTIME 7200
#define MAXCPS 10000000
#if !defined(NDEBUG)
    #define MINCPS 1
#else
    #define MINCPS 500
#endif
#define MINCHUNKSLOOPPERIOD 40
#define MAXCHUNKSLOOPPERIOD 10000
#define MINCHUNKSLOOPCPU    10
#define MAXCHUNKSLOOPCPU    90

constexpr uint8_t kChunkHashBits = 22;
constexpr int32_t kChunkHashSize = (1 << kChunkHashBits);
constexpr uint32_t kChunkHashMask = kChunkHashSize - 1;
constexpr uint32_t chunkHashPos(uint64_t chunkid) {
	return static_cast<uint32_t>(chunkid) & kChunkHashMask;
}

#define CHECKSUMSEED 78765491511151883ULL

#ifndef METARESTORE

static uint32_t gRedundancyLevel;
static uint64_t gEndangeredChunksServingLimit;
static uint64_t gEndangeredChunksMaxCapacity;
static uint64_t gDisconnectedCounter = 0;
inline LinearAssignmentCache gLinearAssignmentCache;
inline bool gUseLinearAssignmentOptimizer;
static bool gUseChunkserverSideChunkLock;

struct ChunkPart {
	enum {
		INVALID =
		    0,  /*!< Wrong version / or got info from chunkserver (IO error etc.)  ->  to delete. */
		DEL,    /*!< Deletion in progress. */
		BUSY,   /*!< Operation in progress. */
		VALID,  /*!< Ok. */
		TDBUSY, /*!< To delete + BUSY. */
		TDVALID /*!< Want to be deleted. */
	};

	uint32_t version;   /*!< Part version. */
	ChunkPartType type; /*!< Part type. */
	uint16_t csid : 13; /*!< Chunkserver id. */
	uint16_t state : 3; /*!< Chunk part state. */
	uint32_t beingWritten : 1 = false;  ///< Part is being written, i.e. locked.
	// Connection on which this part was learned; packed to keep the record at 12 bytes.
	uint32_t connectionGeneration : csdbentry::kConnectionGenerationBits = 0;

	ChunkPart() : version(0), type(), csid(0), state(INVALID) {}

	ChunkPart(uint16_t part_csid, int part_state, uint32_t part_version,
	          const ChunkPartType &part_type)
	    : version(part_version), type(part_type), csid(part_csid), state(part_state) {
		const auto *server = csdb_find(part_csid);
		if (server != nullptr) { connectionGeneration = server->connectionGeneration; }
	}

	bool is_busy() const {
		return state == BUSY || state == TDBUSY;
	}

	bool is_valid() const {
		return state != INVALID && state != DEL;
	}

	bool is_todel() const {
		return state == TDVALID || state == TDBUSY;
	}

	bool is_being_written() const { return beingWritten; }

	void mark_being_written() { beingWritten = true; }

	void unmark_being_written() { beingWritten = false; }

	void mark_busy() {
		switch (state) {
		case VALID:
			state = BUSY;
			break;
		case TDVALID:
			state = TDBUSY;
			break;
		default:
			sassert(!"ChunkPartInfo::mark_busy(): wrong state");
		}
	}

	void unmark_busy() {
		switch (state) {
		case BUSY:
			state = VALID;
			break;
		case TDBUSY:
			state = TDVALID;
			break;
		default:
			sassert(!"ChunkPartInfo::unmark_busy(): wrong state");
		}
	}

	void mark_todel() {
		switch (state) {
		case VALID:
			state = TDVALID;
			break;
		case BUSY:
			state = TDBUSY;
			break;
		default:
			sassert(!"ChunkPartInfo::mark_todel(): wrong state");
		}
	}

	void unmark_todel() {
		switch (state) {
		case TDVALID:
			state = VALID;
			break;
		case TDBUSY:
			state = BUSY;
			break;
		default:
			sassert(!"ChunkPartInfo::unmark_todel(): wrong state");
		}
	}

	matocsserventry *server() const {
		assert(csdb_find(csid));
		assert(csdb_find(csid)->eptr);
		return csdb_find(csid)->eptr;
	}
};

// Connection tracking must not increase memory per stored part.
static_assert(sizeof(ChunkPart) == 12);

static void*                         gChunkLoopEventHandle = NULL;

static uint32_t gOperationsDelayDisconnect = 3600;
static uint32_t gOperationsDelayInit = 300;

static uint32_t MaxWriteRepl;
static uint32_t MaxReadRepl;
static uint32_t MaxDelSoftLimit;
static uint32_t MaxDelHardLimit;
static double   TmpMaxDelFrac;
static uint32_t TmpMaxDel;
static uint32_t HashSteps;
static uint32_t HashCPS;
static uint32_t ChunksLoopPeriod;
static uint32_t ChunksLoopTimeout;
static uint32_t gChunksLoopPassTime;
static double   gAcceptableDifference;
static bool     RebalancingBetweenLabels = false;

// Whether this server issues background chunk maintenance commands (repair, replication,
// physical deletion, rebalancing). Default true; an embedding server may turn it off before
// promotion. The chunk worker still runs either way: its per-chunk statistics refresh is
// required by client write and truncate paths and must not depend on this flag.
static bool gChunkMaintenanceEnabled = true;

static uint32_t jobsnorepbefore;

// Queries background repair waits for while chunkserver inventories are incomplete.
static ChunkRepairDiscovery gRepairDiscovery;
// Repair may use this fraction of the on-demand query limit. Clients keep the rest.
constexpr uint32_t kRepairDiscoveryQueryShare = 4;
// Answered chunks repair plans again per worker tick, ahead of the regular pass.
constexpr std::size_t kRepairDiscoveryServingLimit = 1000;

constexpr uint32_t kStartupGracePeriodSeconds = 60;
static uint32_t starttime;
#endif // METARESTORE

class Chunk {
	static constexpr int kMaxStatCount = 15;
	static_assert(CHUNK_MATRIX_SIZE <= kMaxStatCount, "stats matrix size too big for internal stats storage");
	static_assert(ChunksAvailabilityState::kStateCount <= 3, "not enough space for chunk state");

public:
	/// @brief Current operation being performed on the chunk by chunkservers
	enum ChunkOperation : uint8_t {
		NONE,
		CREATE,
		SET_VERSION,
		DUPLICATE,
		TRUNCATE,
		DUPTRUNC,
		LOCK
	};

	uint64_t chunkid;
	uint64_t checksum;
#ifndef METARESTORE
	compact_vector<ChunkPart> parts;
#endif
private: // public/private sections are mixed here to make the struct as small as possible
	ChunkGoalCounters goalCounters_;
public:
	uint32_t version;
	uint32_t lockid;
	uint32_t lockedto;
#ifndef METARESTORE
	uint8_t inEndangeredQueue:1;
	/// @brief Indicates whether the chunk version needs to be increased. This may be needed due to
	///        a variety of reasons, e.g., disconnected parts, repair and replicate operations, etc.
	///        The use of this flag happens at the beginning of the next write operation, forcing
	///        the chunk version to be increased.
	uint8_t needVersionIncrease : 1;
	/// @brief Indicates whether the chunk operation or write was interrupted. This may happen when
	///        chunkserver disconnects during the operation or sends an error status. The use
	///        of this flag happens at the end of the current operation, forcing the chunk version
	///        to be increased to avoid inconsistencies.
	uint8_t interrupted : 1;
	/// @brief Current operation being performed on the chunk by chunkservers
	uint8_t operation : 3;

private:
	uint8_t allAvailabilityState_:2;
	uint8_t copiesInStats_:4;
	uint8_t allMissingParts_:4;
	uint8_t allRedundantParts_:4;
	uint8_t allFullCopies_:4;
#endif

public:
#ifndef METARESTORE
	static ChunksAvailabilityState allChunksAvailability;
	static ChunksReplicationState allChunksReplicationState;
	static uint64_t count;
	static uint64_t allFullChunkCopies[CHUNK_MATRIX_SIZE][CHUNK_MATRIX_SIZE];
	static std::deque<Chunk *> endangeredChunks;
	static GoalCache goalCache;
#endif

	void clear() {
		goalCounters_.clear();
		chunkid = 0;
		version = 0;
		lockid = 0;
		lockedto = 0;
		checksum = 0;
#ifndef METARESTORE
		inEndangeredQueue = 0;
		needVersionIncrease = 1;
		interrupted = 0;
		operation = Chunk::NONE;
		parts.clear();
		allMissingParts_ = 0;
		allRedundantParts_= 0;
		allFullCopies_ = 0;
		allAvailabilityState_ = ChunksAvailabilityState::kSafe;
		copiesInStats_ = 0;
		count++;
		updateStats(false);
#endif
	}

	// Highest id of the chunk's goal
	// This function is preserved only for backward compatibility of metadata checksums
	// and shouldn't be used anywhere else.
	uint8_t highestIdGoal() const {
		return goalCounters_.highestIdGoal();
	}

	// Number of files this chunk belongs to
	uint32_t fileCount() const {
		return goalCounters_.fileCount();
	}

	// Per-goal reference counts, for persisting the chunk record to a KV backend
	const ChunkGoalCounters &goalCounters() const { return goalCounters_; }

#ifndef METARESTORE
	/// Swaps in counters rebuilt from a durable record; the stats leave and re-enter so the
	/// per-goal availability matrix stays consistent with the new reference counts.
	void replaceGoalCounters(ChunkGoalCounters counters) {
		removeFromStats();
		goalCounters_ = std::move(counters);
		updateStats(false);
	}
#endif

	// Called when this chunk becomes a part of a file with the given goal
	void addFileWithGoal(uint8_t goal) {
#ifndef METARESTORE
		removeFromStats();
#endif
		goalCounters_.addFile(goal);
#ifndef METARESTORE
		updateStats(false);
#endif
	}

	// Called when a file that this chunk belongs to is removed
	void removeFileWithGoal(uint8_t goal) {
#ifndef METARESTORE
		removeFromStats();
#endif
		goalCounters_.removeFile(goal);
#ifndef METARESTORE
		updateStats(false);
#endif
	}

	// Called when a file that this chunk belongs to changes goal
	void changeFileGoal(uint8_t prevGoal, uint8_t newGoal) {
#ifndef METARESTORE
		removeFromStats();
#endif
		goalCounters_.changeFileGoal(prevGoal, newGoal);
#ifndef METARESTORE
		updateStats(false);
#endif
	}

#ifndef METARESTORE
	Goal getGoal() {
		// Do not search for empty goalCounters in cache
		if (goalCounters_.size() == 0) {
			return Goal();
		}

		auto it = goalCache.find(goalCounters_);
		if (it != goalCache.end()) {
			return it->second;
		}

		Goal result;
		int prev_goal = -1;
		for (auto counter : goalCounters_) {
			const Goal &goal = gFSOperations->getGoalDefinition(counter.goal);
			if (prev_goal != (int)counter.goal) {
				result.mergeIn(goal);
				prev_goal = counter.goal;
			}
		}

		goalCache.insert(goalCounters_, result);
		return result;
	}

	// This method should be called when a chunk is removed
	void freeStats() {
		count--;
		removeFromStats();
	}

	/// Gives back the heap of the part and goal lists of a chunk that leaves the table with
	/// them; the counters read the goal list, so this comes after freeStats.
	void releaseLists() {
		parts.clear();
		goalCounters_.clear();
	}

	// Updates statistics of all chunks
	void updateStats(bool remove_from_stats = true) {
		int oldAllMissingParts = allMissingParts_;

		if (remove_from_stats) {
			removeFromStats();
		}

		Goal g = getGoal();

		ChunkCopiesCalculator all(g);

		for (const auto &part : parts) {
			if (!part.is_valid()) {
				continue;
			}
			all.addPart(part.type, csdb_find(part.csid)->label);
		}

		chunk_optimize_copies(all);

		allFullCopies_ = std::min(kMaxStatCount, all.getFullCopiesCount());
		allAvailabilityState_ = all.getState();
		allMissingParts_ = std::min(kMaxStatCount, all.countPartsToRecover());
		allRedundantParts_ = std::min(kMaxStatCount, all.countPartsToRemove());
		copiesInStats_ = std::min(kMaxStatCount, ChunkCopiesCalculator::getFullCopiesCount(g));

		/* Enqueue a chunk as endangered only if:
		 * 1. Endangered chunks prioritization is on (limit > 0)
		 * 2. Limit of endangered chunks in queue is not reached
		 * 3. Chunk has more missing parts than it used to
		 * 4. Chunk is endangered
		 * 5. It is not already in queue
		 * By checking conditions below we assert no repetitions in endangered queue. */
		if (gEndangeredChunksServingLimit > 0
				&& endangeredChunks.size() < gEndangeredChunksMaxCapacity
				&& allMissingParts_ > oldAllMissingParts
				&& allAvailabilityState_ == ChunksAvailabilityState::kEndangered
				&& !inEndangeredQueue) {
			inEndangeredQueue = 1;
			endangeredChunks.push_back(this);
		}

		addToStats();
	}

	bool isSafe() const {
		return allAvailabilityState_ == ChunksAvailabilityState::kSafe;
	}

	bool isEndangered() const {
		return allAvailabilityState_ == ChunksAvailabilityState::kEndangered;
	}

	bool isLost() const {
		return allAvailabilityState_ == ChunksAvailabilityState::kLost;
	}

	bool isWritable() {
		return !isLost();
	}

	int countMissingParts() const {
		return allMissingParts_;
	}

	bool countRedundantParts() const {
		return allRedundantParts_;
	}

	uint8_t getFullCopiesCount() const {
		return allFullCopies_;
	}

	bool isLocked() const {
		/// Chunk is considered locked if the current time is less than lockedto (not unlocked by
		/// client) or if it is being written and lockedto is 0: which means client has unlocked the
		/// chunk but the chunk parts are still being written.
		if (lockedto >= eventloop_time()) { return true; }

		bool isChunkBeingWritten = std::any_of(
		    parts.begin(), parts.end(),
		    [](const ChunkPart &part) { return part.is_being_written() && part.is_valid(); });
		return isChunkBeingWritten && lockedto == 0;
	}

	void markCopyAsHavingWrongVersion(ChunkPart &part) {
		part.state = ChunkPart::INVALID;
		updateStats();
	}

	void invalidateCopy(ChunkPart &part) {
		part.state = ChunkPart::INVALID;
		part.beingWritten = false;
		part.version = 0;
		updateStats();
	}

	void deleteCopy(ChunkPart &part) {
		part.state = ChunkPart::DEL;
		updateStats();
	}

private:
	ChunksAvailabilityState::State allCopiesState() const {
		return static_cast<ChunksAvailabilityState::State>(allAvailabilityState_);
	}

	void removeFromStats() {
		int prev_goal = -1;
		for (const auto& counter : goalCounters_) {
			if (prev_goal == (int)counter.goal) {
				continue;
			}
			prev_goal = counter.goal;
			allChunksAvailability.removeChunk(counter.goal, allCopiesState());
			allChunksReplicationState.removeChunk(counter.goal, allMissingParts_, allRedundantParts_);
		}

		uint8_t limitedGoal = std::min<uint8_t>(CHUNK_MATRIX_SIZE - 1, copiesInStats_);
		uint8_t limitedAll = std::min<uint8_t>(CHUNK_MATRIX_SIZE - 1, allFullCopies_);
		allFullChunkCopies[limitedGoal][limitedAll]--;
	}

	void addToStats() {
		int prev_goal = -1;
		for (const auto& counter : goalCounters_) {
			if (prev_goal == (int)counter.goal) {
				continue;
			}
			prev_goal = counter.goal;
			allChunksAvailability.addChunk(counter.goal, allCopiesState());
			allChunksReplicationState.addChunk(counter.goal, allMissingParts_, allRedundantParts_);
		}

		uint8_t limitedGoal = std::min<uint8_t>(CHUNK_MATRIX_SIZE - 1, copiesInStats_);
		uint8_t limitedAll = std::min<uint8_t>(CHUNK_MATRIX_SIZE - 1, allFullCopies_);
		allFullChunkCopies[limitedGoal][limitedAll]++;
	}
#endif
};

constexpr int Chunk::kMaxStatCount;

#ifndef METARESTORE

std::deque<Chunk *> Chunk::endangeredChunks;
GoalCache Chunk::goalCache(10000);
ChunksAvailabilityState Chunk::allChunksAvailability;
ChunksReplicationState Chunk::allChunksReplicationState;
uint64_t Chunk::count;
uint64_t Chunk::allFullChunkCopies[CHUNK_MATRIX_SIZE][CHUNK_MATRIX_SIZE];
#endif

#define CHUNK_BUCKET_SIZE 20000
struct ChunkBucket {
	std::array<Chunk, CHUNK_BUCKET_SIZE> bucket;
	uint32_t firstAvailableChunk{};
};

namespace {
struct ChunksMetadata {
	// chunks
	std::vector<std::unique_ptr<ChunkBucket>> chunkBuckets;
	std::vector<Chunk *> availableChunks;
	compact_vector<Chunk *> chunkhash[kChunkHashSize]{};
	uint64_t lastchunkid{};
	Chunk *lastchunkptr{};

	// other chunks metadata information
	uint64_t chunksChecksum{};
	uint64_t chunksChecksumRecalculated{};
	uint32_t checksumRecalculationPosition{};

	ChunksMetadata() = default;

	~ChunksMetadata() = default;

	/// Gets the id that will be assigned to the next created chunk without incrementing it.
	static uint64_t getNextChunkId() {
		return gChunkIdGenerator->getCurrentId();
	}

	/// Gets the id that will be assigned to the next created chunk and increments it.
	static uint64_t getAndIncrementNextChunkId() {
		return gChunkIdGenerator->getNextId();
	}

	/// Sets the id that will be assigned to the next created chunk.
	/// Useful when loading metadata from disk and on special occasions.
	static bool setNextChunkId(uint64_t nextId) {
		return gChunkIdGenerator->setCurrentId(nextId);
	}
};
} // anonymous namespace

static ChunksMetadata *gChunksMetadata;

#define LOCKTIMEOUT 120
#define UNUSED_DELETE_TIMEOUT (86400*7)

#ifndef METARESTORE

// Outer iteration index over chunkhash
static uint32_t gCurrentBucketInZombieLoop = 0;
// Index within the current bucket's vector
static size_t gCurrentChunkInZombieLoopIndex = 0;

class ReplicationDelayInfo {
public:
	ReplicationDelayInfo()
		: disconnectedServers_(0),
		  timestamp_() {}

	void serverDisconnected() {
		refresh();
		++disconnectedServers_;
		timestamp_ = eventloop_time() + gOperationsDelayDisconnect;
	}

	void serverConnected() {
		refresh();
		if (disconnectedServers_ > 0) {
			--disconnectedServers_;
		}
	}

	bool replicationAllowed(int missingCopies) {
		refresh();
		return missingCopies > disconnectedServers_;
	}

private:
	uint16_t disconnectedServers_;
	uint32_t timestamp_;

	void refresh() {
		if (eventloop_time() > timestamp_) {
			disconnectedServers_ = 0;
		}
	}

};

/*
 * Information about recently disconnected and connected servers
 * necessary for replication to unlabeled servers.
 */
static ReplicationDelayInfo replicationDelayInfoForAll;

/*
 * Information about recently disconnected and connected servers
 * necessary for replication to servers with specified label.
 */
static std::unordered_map<MediaLabel, ReplicationDelayInfo, MediaLabel::hash> replicationDelayInfoForLabel;

struct job_info {
	uint32_t del_invalid;
	uint32_t del_unused;
	uint32_t del_diskclean;
	uint32_t del_overgoal;
	uint32_t copy_undergoal;
};

struct loop_info {
	job_info done,notdone;
	uint32_t copy_rebalance;
};

static loop_info chunksinfo = {{0,0,0,0,0},{0,0,0,0,0},0};
static uint32_t chunksinfo_loopstart=0,chunksinfo_loopend=0;

// DEPRECATED: Use prometheus metrics instead
static uint32_t stats_deletions=0;
static uint32_t stats_replications=0;

void chunk_stats(uint32_t *del,uint32_t *repl) {
	*del = stats_deletions;
	*repl = stats_replications;
	stats_deletions = 0;
	stats_replications = 0;
}

#endif // ! METARESTORE

static uint64_t chunk_checksum(const Chunk *c) {
	if (c == nullptr || c->fileCount() == 0) {
		// We treat chunks with fileCount=0 as non-existent, so that we don't have to notify shadow
		// masters when we remove them from our structures.
		return 0;
	}
	uint64_t checksum = 64517419147637ULL;
	// Only highest id goal is taken into checksum for compatibility reasons
	hashCombine(checksum, c->chunkid, c->version, c->lockedto, c->highestIdGoal(), c->fileCount());

	return checksum;
}

static void chunk_checksum_add_to_background(Chunk *ch) {
	if (!ch) {
		return;
	}
	removeFromChecksum(gChunksMetadata->chunksChecksum, ch->checksum);
	ch->checksum = chunk_checksum(ch);
	addToChecksum(gChunksMetadata->chunksChecksumRecalculated, ch->checksum);
	addToChecksum(gChunksMetadata->chunksChecksum, ch->checksum);
}

static void chunk_update_checksum(Chunk *ch, bool isMetadataLoading = false) {
	if (!ch) {
		return;
	}
	if (chunkHashPos(ch->chunkid) <
	    gChunksMetadata->checksumRecalculationPosition) {
		removeFromChecksum(gChunksMetadata->chunksChecksumRecalculated, ch->checksum);
	}
	removeFromChecksum(gChunksMetadata->chunksChecksum, ch->checksum);
	ch->checksum = chunk_checksum(ch);
	if (chunkHashPos(ch->chunkid) < gChunksMetadata->checksumRecalculationPosition) {
		if (!isMetadataLoading) {
			safs::log_trace("master.fs.checksum.changing_recalculated_chunk");
		}
		addToChecksum(gChunksMetadata->chunksChecksumRecalculated, ch->checksum);
	} else if (!isMetadataLoading) {
		safs::log_trace("master.fs.checksum.changing_not_recalculated_chunk");
	}
	addToChecksum(gChunksMetadata->chunksChecksum, ch->checksum);
}

/*!
 * \brief update chunks checksum in the background
 * \param limit for processed chunks per function call
 * \return info whether all chunks were updated or not.
 */

ChecksumRecalculationStatus chunks_update_checksum_a_bit(uint32_t speedLimit) {
	if (gChunksMetadata->checksumRecalculationPosition == 0) {
		gChunksMetadata->chunksChecksumRecalculated = CHECKSUMSEED;
	}
	uint32_t recalculated = 0;
	while (gChunksMetadata->checksumRecalculationPosition < kChunkHashSize) {
		for (Chunk *chunk :
		     gChunksMetadata->chunkhash[gChunksMetadata->checksumRecalculationPosition]) {
			chunk_checksum_add_to_background(chunk);
			++recalculated;
		}
		++gChunksMetadata->checksumRecalculationPosition;
		if (recalculated >= speedLimit) {
			return ChecksumRecalculationStatus::kInProgress;
		}
	}
	// Recalculating chunks checksum finished
	gChunksMetadata->checksumRecalculationPosition = 0;
	if (gChunksMetadata->chunksChecksum != gChunksMetadata->chunksChecksumRecalculated) {
		safs_pretty_syslog(LOG_WARNING,"Chunks metadata checksum mismatch found, replacing with a new value.");
		safs_silent_syslog(LOG_DEBUG, "master.fs.checksum.mismatch");
		gChunksMetadata->chunksChecksum = gChunksMetadata->chunksChecksumRecalculated;
	}
	return ChecksumRecalculationStatus::kDone;
}

static void chunk_recalculate_checksum() {
	gChunksMetadata->chunksChecksum = CHECKSUMSEED;
	for (int i = 0; i < kChunkHashSize; ++i) {
		for (Chunk *chunk : gChunksMetadata->chunkhash[i]) {
			chunk->checksum = chunk_checksum(chunk);
			addToChecksum(gChunksMetadata->chunksChecksum, chunk->checksum);
		}
	}
}

static inline void emit_chunk_changed(const Chunk *c) {
	if (!gChunkChangedSignal.empty()) {
		gChunkChangedSignal.emit(c->chunkid, c->version, c->lockedto, c->lockid);
	}
}

uint64_t chunk_checksum(ChecksumMode mode) {
	uint64_t checksum = 46586918175221;
	addToChecksum(checksum, ChunksMetadata::getNextChunkId());
	if (mode == ChecksumMode::kForceRecalculate) {
		chunk_recalculate_checksum();
	}
	addToChecksum(checksum, gChunksMetadata->chunksChecksum);
	return checksum;
}

static inline Chunk *chunk_malloc() {
	Chunk *ret;
	if (!gChunksMetadata->availableChunks.empty()) {
		ret = gChunksMetadata->availableChunks.back();
		gChunksMetadata->availableChunks.pop_back();
		ret->clear();
		return ret;
	}

	if (gChunksMetadata->chunkBuckets.empty() ||
	    gChunksMetadata->chunkBuckets.back()->firstAvailableChunk == CHUNK_BUCKET_SIZE) {
		auto chunkBucket = std::make_unique<ChunkBucket>();
		chunkBucket->firstAvailableChunk = 0;
		gChunksMetadata->chunkBuckets.push_back(std::move(chunkBucket));
	}

	auto &currentBucket = gChunksMetadata->chunkBuckets.back();
	ret = &(currentBucket->bucket[currentBucket->firstAvailableChunk]);
	currentBucket->firstAvailableChunk++;
	ret->clear();
	return ret;
}

#ifndef METARESTORE
static inline void chunk_free(Chunk *p) {
	gChunksMetadata->availableChunks.push_back(p);
	p->inEndangeredQueue = 0;
}
#endif /* METARESTORE */

Chunk *chunk_new(uint64_t chunkid, uint32_t chunkversion) {
	uint32_t chunkpos = chunkHashPos(chunkid);
	Chunk *newchunk;
	newchunk = chunk_malloc();
	gChunksMetadata->chunkhash[chunkpos].push_back(newchunk);
	newchunk->chunkid = chunkid;
	newchunk->version = chunkversion;
	gChunksMetadata->lastchunkid = chunkid;
	gChunksMetadata->lastchunkptr = newchunk;
	chunk_update_checksum(newchunk);
	return newchunk;
}

#ifndef METARESTORE
void chunk_increase_version_operation(Chunk *chunk, bool needsLocking,
                                      const std::vector<ChunkMutationPlan::Part> &parts);
std::vector<ChunkMutationPlan::Part> chunk_valid_parts(Chunk *chunk);

void chunk_emergency_increase_version(Chunk *c) {
	// A backend shared by several metadata servers records the new version before any part is
	// told. It refuses when another server took the chunk over: nothing is sent, since that
	// server moves the parts itself, and a waiting client retries.
	const uint8_t operation = c->operation;
	if (gChunkOperations && !gChunkOperations->recordVersionIncrease(c->chunkid, c->version + 1)) {
		if (operation != Chunk::NONE) { chunk_report_failed_operation(c->chunkid, operation); }
		return;
	}
	chunk_increase_version_operation(c, false, chunk_valid_parts(c));
	chunk_update_checksum(c);

	// Under KV backends this commit races the client's own batch on the same chunk record. The
	// in-memory version has already moved and the chunkservers are being told, so the record must
	// follow: repeat the persist on a fresh transaction until it lands. The changelog line and
	// the chunk-changed notice describe the one in-memory bump, so only the first attempt emits
	// them; a retry persists the record alone.
	constexpr int kCommitAttempts = 5;
	for (int attempt = 1;; ++attempt) {
		auto fsOpContext = gFSOperations->createFilesystemOperationContext(
		    FilesystemOperationContext::TransactionType::kReadWrite);
		if (attempt == 1) {
			gFSOperations->increaseChunkVersion(fsOpContext, c->chunkid);
			emit_chunk_changed(c);
		} else {
			gChunkOperations->persistRecord(fsOpContext, c->chunkid);
		}
		if (!fsOpContext.hasReadWriteTransaction() || fsOpContext.commitTransaction()) { break; }
		if (attempt == kCommitAttempts) {
			safs::log_critical(
			    "{}: Failed to commit transaction for increasing version of chunk {}.", __func__,
			    c->chunkid);
			break;
		}
	}
}

/// @brief This function should be called when an operation on a chunk fails (chunk not writable)
/// and the client should be notified about it after all the operation replies are received.
/// @param c The chunk on which the operation was performed.
void chunk_report_failed_operation(uint64_t chunkid, uint8_t operation) {
	if (operation == Chunk::CREATE) {
		matoclserv_chunk_status(chunkid, SAUNAFS_ERROR_CHUNKLOST, true);
	} else if (operation == Chunk::LOCK) {
		// The client tried to lock the chunk, but it is not writable anymore. We need to notify the
		// client about it, so that it can retry the operation and get a chance to lock the chunk
		// when it becomes writable again.
		matoclserv_chunk_status(chunkid, SAUNAFS_ERROR_CHUNKLOST);
	} else {
		matoclserv_chunk_status(chunkid, SAUNAFS_ERROR_NOTDONE);
	}
}

void chunk_finalize_failed_operation(Chunk *c) {
	chunk_report_failed_operation(c->chunkid, c->operation);
	c->operation = Chunk::NONE;

	for (auto &part : c->parts) {
		if (!part.is_valid() || part.is_busy() || part.is_todel() || !part.is_being_written()) {
			continue;
		}
		// No valid parts should be busy, but some of them may be marked as being written if the
		// failure happened when expecting writes to start right away. We need to unlock the parts
		// in the chunkserver side and mark them as not being written to avoid inconsistencies.
		part.unmark_being_written();
		matocsserv_send_chunkunlock(part.server(), c->chunkid, part.type);
	}

	// Every part answered and the chunk is idle again, so the backend publishes what survived.
	if (gChunkOperations) { gChunkOperations->operationSettled(c->chunkid); }
}

void chunk_handle_disconnected_copies(Chunk *c) {
	bool any_lost_copy_being_written = false;
	auto it = std::remove_if(c->parts.begin(), c->parts.end(), [&](const ChunkPart &part) {
		const auto *server = csdb_find(part.csid);
		if (server == nullptr || server->eptr == nullptr ||
		    part.connectionGeneration != server->connectionGeneration) {
			if (part.is_being_written()) { any_lost_copy_being_written = true; }
			if (gChunkOperations) { gChunkOperations->copyDropped(c->chunkid, part.csid); }
			return true;
		}
		return false;
	});
	bool lost_copy_found = it != c->parts.end();

	if (lost_copy_found) {
		c->parts.erase(it, c->parts.end());
		c->needVersionIncrease = 1;
		c->updateStats();
	}

	if (any_lost_copy_being_written) {
		// The lost copy while being written may lead to inconsistencies, so we
		// mark the operation as interrupted to increase the chunk version later.
		c->interrupted = 1;
	}

	if (lost_copy_found && c->operation != Chunk::NONE) {
		bool any_copy_busy = std::any_of(c->parts.begin(), c->parts.end(),
		                                 [](const ChunkPart &part) { return part.is_busy(); });

		if (any_copy_busy) {
			// Wait for the remaining operation replies to arrive, but mark the operation as
			// interrupted to increase the chunk version later (when the other replies arrive).
			c->interrupted = 1;
		} else {
			if (c->isWritable()) {
				chunk_emergency_increase_version(c);
			} else {
				chunk_finalize_failed_operation(c);
			}
		}
	} else if (any_lost_copy_being_written) {
		// implies operation == NONE
		bool any_copy_being_written =
		    std::any_of(c->parts.begin(), c->parts.end(),
		                [](const ChunkPart &part) { return part.is_being_written(); });

		if (any_copy_being_written) {
			// Wait for remaining write replies to arrive, but mark the operation as interrupted
			// to increase the chunk version later (when the other replies arrive).
			c->interrupted = 1;
		} else if (c->interrupted) {
			if (c->isWritable()) {
				// If there was an interrupted write, we need to increase the version
				chunk_emergency_increase_version(c);
			} else {
				// If the chunk is not writable anymore, log the error
				safs::log_warn(
				    "{}: Chunk {} became not writable after losing copies during an operation.",
				    __func__, c->chunkid);
			}
		}
	}
}
#endif

Chunk *chunk_find(uint64_t chunkid) {
	uint32_t chunkpos = chunkHashPos(chunkid);
	if (gChunksMetadata->lastchunkid==chunkid) {
		return gChunksMetadata->lastchunkptr;
	}
	for (Chunk *chunk : gChunksMetadata->chunkhash[chunkpos]) {
		if (chunk->chunkid == chunkid) {
			gChunksMetadata->lastchunkid = chunkid;
			gChunksMetadata->lastchunkptr = chunk;
#ifndef METARESTORE
			chunk_handle_disconnected_copies(chunk);
#endif // METARESTORE
			return chunk;
		}
	}
	return nullptr;
}

#ifndef METARESTORE
void chunk_invalidate_last_lookup() {
	if (gChunksMetadata == nullptr) { return; }
	gChunksMetadata->lastchunkid = 0;
	gChunksMetadata->lastchunkptr = nullptr;
}

/// Forgets the cached result of the last lookup when it is this chunk.
static void chunk_drop_last_lookup(const Chunk *chunk) {
	if (gChunksMetadata->lastchunkptr == chunk) {
		gChunksMetadata->lastchunkid = 0;
		gChunksMetadata->lastchunkptr = nullptr;
	}
}

void chunk_delete(Chunk *c) {
	chunk_drop_last_lookup(c);
	// Report the removal before the chunk is freed: KV backends persist chunks individually and
	// must drop the row, otherwise deleted chunks come back as zombies on the next load.
	if (!gChunkRemovedSignal.empty()) { gChunkRemovedSignal.emit(c->chunkid); }
	c->freeStats();
	chunk_free(c);
}

/// Whether nothing is being done with the chunk and the table knows nothing about it that a
/// backend's records lack: such a chunk can leave the table and be loaded again.
static bool chunk_is_idle(const Chunk *chunk) {
	// A chunk without files stays for chunk_reclaim_unreferenced, which deletes its parts.
	if (chunk->fileCount() == 0) { return false; }

	// An operation, a write (its lock, also once expired, is the writer's to come back to), an
	// owed version increase and a queued repair exist in the table only.
	if (chunk->operation != Chunk::NONE || chunk->interrupted != 0 ||
	    chunk->needVersionIncrease != 0 || chunk->lockedto != 0 || chunk->inEndangeredQueue != 0) {
		return false;
	}

	// So does a part that is not a plain valid copy: the records list those only.
	return std::all_of(chunk->parts.begin(), chunk->parts.end(), [](const ChunkPart &part) {
		return part.is_valid() && !part.is_busy() && !part.is_being_written();
	});
}

/// Drops a chunk that still exists from the table: unlike chunk_delete nothing is reported,
/// and what the chunk added to the checksums and the counters is taken back.
static void chunk_forget(Chunk *chunk) {
	chunk_drop_last_lookup(chunk);
	if (chunkHashPos(chunk->chunkid) < gChunksMetadata->checksumRecalculationPosition) {
		removeFromChecksum(gChunksMetadata->chunksChecksumRecalculated, chunk->checksum);
	}
	removeFromChecksum(gChunksMetadata->chunksChecksum, chunk->checksum);
	chunk->freeStats();
	chunk->releaseLists();
	chunk_free(chunk);
}

uint32_t chunk_count(void) {
	return Chunk::count;
}

void chunk_info(uint32_t *allchunks,uint32_t *allcopies,uint32_t *regularvalidcopies) {
	*allchunks = Chunk::count;
	*allcopies = 0;
	*regularvalidcopies = 0;
	for (int actualCopies = 1; actualCopies < CHUNK_MATRIX_SIZE; actualCopies++) {
		uint32_t ag = 0;
		for (int expectedCopies = 0; expectedCopies < CHUNK_MATRIX_SIZE; expectedCopies++) {
			ag += Chunk::allFullChunkCopies[expectedCopies][actualCopies];
		}
		*allcopies += ag * actualCopies;
	}
}

uint32_t chunk_get_missing_count(void) {
	uint32_t res = 0;
	for (uint8_t goal = GoalId::kMin; goal <= GoalId::kMax; ++goal) {
		res += Chunk::allChunksAvailability.lostChunks(goal);
	}
	return res;
}

void chunk_store_chunkcounters(uint8_t *buff,uint8_t matrixid) {
	if (matrixid == MATRIX_ALL_COPIES) {
		for (int i = 0; i < CHUNK_MATRIX_SIZE; i++) {
			for (int j = 0; j < CHUNK_MATRIX_SIZE; j++) {
				// TODO(Guillex): possible truncation if the chunks number is greater than 2^32
				put32bit(&buff, static_cast<uint32_t>(Chunk::allFullChunkCopies[i][j]));
			}
		}
	} else {
		memset(buff, 0, CHUNK_MATRIX_SIZE * CHUNK_MATRIX_SIZE * sizeof(uint32_t));
	}
}
#endif

/// updates chunk's goal after a file goal has been changed
int chunk_change_file(uint64_t chunkid,uint8_t prevgoal,uint8_t newgoal) {
	Chunk *c;
	if (prevgoal==newgoal) {
		return SAUNAFS_STATUS_OK;
	}
	c = chunk_find(chunkid);
	if (c==NULL) {
		safs::log_err("chunk_change_file: could not find chunkid {}", chunkid);
		return SAUNAFS_ERROR_NOCHUNK;
	}
	try {
		c->changeFileGoal(prevgoal, newgoal);
	} catch (Exception& ex) {
		safs_pretty_syslog(LOG_WARNING, "chunk_change_file: %s", ex.what());
		return SAUNAFS_ERROR_CHUNKLOST;
	}
	chunk_update_checksum(c);
	emit_chunk_changed(c);
	return SAUNAFS_STATUS_OK;
}

/// updates chunk's goal after a file with goal `goal' has been removed
static inline int chunk_delete_file_int(Chunk *c, uint8_t goal) {
	try {
		c->removeFileWithGoal(goal);
	} catch (Exception& ex) {
		safs_pretty_syslog(LOG_WARNING, "chunk_delete_file_int: %s", ex.what());
		return SAUNAFS_ERROR_CHUNKLOST;
	}
	chunk_update_checksum(c);
	emit_chunk_changed(c);
	return SAUNAFS_STATUS_OK;
}

/// updates chunk's goal after a file with goal `goal' has been added
static inline int chunk_add_file_int(Chunk *c, uint8_t goal, bool isMetadataLoading = false) {
	try {
		c->addFileWithGoal(goal);
	} catch (Exception& ex) {
		safs_pretty_syslog(LOG_WARNING, "chunk_add_file_int: %s", ex.what());
		return SAUNAFS_ERROR_CHUNKLOST;
	}
	chunk_update_checksum(c, isMetadataLoading);
	if (!isMetadataLoading) { emit_chunk_changed(c); }
	return SAUNAFS_STATUS_OK;
}

int chunk_delete_file(uint64_t chunkid,uint8_t goal) {
	Chunk *c;
	c = chunk_find(chunkid);
	if (c==NULL) {
		safs::log_err("chunk_delete_file: could not find chunkid {}", chunkid);
		return SAUNAFS_ERROR_NOCHUNK;
	}
	return chunk_delete_file_int(c,goal);
}

int chunk_add_file(uint64_t chunkid, uint8_t goal, bool isMetadataLoading) {
	Chunk *c;
	c = chunk_find(chunkid);
	if (c==NULL) {
		safs::log_err("chunk_add_file: could not find chunkid {}", chunkid);
		return SAUNAFS_ERROR_NOCHUNK;
	}
	return chunk_add_file_int(c, goal, isMetadataLoading);
}

bool chunk_get_version_and_goal_counters(uint64_t chunkid, uint32_t &version,
                                         ChunkGoalCounters &counters) {
	Chunk *c = chunk_find(chunkid);
	if (c == nullptr) { return false; }
	version = c->version;
	counters = c->goalCounters();
	return true;
}

#ifndef METARESTORE
bool chunk_has_parts(uint64_t chunkid) {
	Chunk *c = chunk_find(chunkid);
	return c != nullptr && !c->parts.empty();
}

bool chunk_operation_running(uint64_t chunkid) {
	Chunk *c = chunk_find(chunkid);
	return c != nullptr && c->operation != Chunk::NONE;
}

bool chunk_operation_owes_replies(uint64_t chunkid) {
	Chunk *c = chunk_find(chunkid);
	return c != nullptr && c->operation != Chunk::NONE &&
	       std::any_of(c->parts.begin(), c->parts.end(),
	                   [](const ChunkPart &part) { return part.is_busy(); });
}

void chunk_forget_parts_at_other_versions(uint64_t chunkid) {
	Chunk *chunk = chunk_find(chunkid);
	if (chunk == nullptr) { return; }
	const auto stale =
	    std::remove_if(chunk->parts.begin(), chunk->parts.end(), [chunk](const ChunkPart &part) {
		    return part.version != chunk->version && !part.is_busy() && !part.is_being_written();
	    });
	if (stale == chunk->parts.end()) { return; }
	chunk->parts.erase(stale, chunk->parts.end());
	chunk->updateStats();
	chunk_update_checksum(chunk);
}

void chunk_reset_to_record(uint64_t chunkid, uint32_t version, uint32_t lockid, uint32_t lockedto) {
	Chunk *chunk = chunk_find(chunkid);
	if (chunk == nullptr) { return; }
	chunk->parts.clear();
	chunk->version = version;
	chunk->lockid = lockid;
	chunk->lockedto = lockedto;
	chunk->operation = Chunk::NONE;
	chunk->interrupted = 0;
	chunk->needVersionIncrease = 0;
	chunk->updateStats();
	chunk_update_checksum(chunk);
}

bool chunk_needs_version_increase(uint64_t chunkid) {
	Chunk *c = chunk_find(chunkid);
	return c != nullptr && c->needVersionIncrease != 0;
}

void chunk_require_version_increase(uint64_t chunkid) {
	Chunk *chunk = chunk_find(chunkid);
	if (chunk != nullptr) { chunk->needVersionIncrease = 1; }
}
#endif

bool chunk_get_lock_state(uint64_t chunkid, uint32_t &lockid, uint32_t &lockedto) {
	Chunk *c = chunk_find(chunkid);
	if (c == nullptr) { return false; }
	lockid = c->lockid;
	lockedto = c->lockedto;
	return true;
}

bool chunk_exists(uint64_t chunkid) { return chunk_find(chunkid) != nullptr; }

void chunk_create_with_goal_counters(uint64_t chunkid, uint32_t version,
                                     const std::vector<ChunkGoalCounters::GoalCounter> &goals,
                                     uint32_t lockid, uint32_t lockedto) {
	if (chunk_find(chunkid) != nullptr) { return; }
	Chunk *c = chunk_new(chunkid, version);
	for (const auto &counter : goals) {
		for (uint32_t i = 0; i < counter.count; ++i) { c->addFileWithGoal(counter.goal); }
	}
	c->lockid = lockid;
	c->lockedto = lockedto;
#ifndef METARESTORE
	// A chunk hydrated from a durable record owes no version bump by itself; the record says.
	c->needVersionIncrease = 0;
#endif
	chunk_update_checksum(c);
}

int chunk_can_unlock(uint64_t chunkid, uint32_t lockid) {
	Chunk *c;
	c = chunk_find(chunkid);
	if (c==NULL) {
		safs::log_err("chunk_can_unlock: could not find chunkid {}", chunkid);
		return SAUNAFS_ERROR_NOCHUNK;
	}
	if (lockid == 0) {
		// lockid == 0 -> force unlock
		return SAUNAFS_STATUS_OK;
	}
	// We will let client unlock the chunk even if c->lockedto < eventloop_time()
	// if he provides lockId that was used to lock the chunk -- this means that nobody
	// else used this chunk since it was locked (operations like truncate or replicate
	// would remove such a stale lock before modifying the chunk)
	if (c->lockid == lockid) {
		return SAUNAFS_STATUS_OK;
	} else if (c->lockedto == 0) {
		return SAUNAFS_ERROR_NOTLOCKED;
	}
	// Case lockid != c->lockid
	return SAUNAFS_ERROR_WRONGLOCKID;
}

int chunk_unlock(uint64_t chunkid) {
	Chunk *c;
	c = chunk_find(chunkid);
	if (c==NULL) {
		safs::log_err("chunk_unlock: could not find chunkid {}", chunkid);
		return SAUNAFS_ERROR_NOCHUNK;
	}
	// Don't remove lockid to safely accept retransmission of FUSE_CHUNK_UNLOCK message
	c->lockedto = 0;
	chunk_update_checksum(c);
	emit_chunk_changed(c);

#ifndef METARESTORE
	if (!c->isLocked()) {
		// If the chunk is not locked anymore, we can try to send notices about the operation
		// status to clients waiting for the lock release.
		matoclserv_notify_unlock_list(chunkid);
	}
#endif
	return SAUNAFS_STATUS_OK;
}

bool should_increase_chunk_version_on_modification(uint8_t operation) {
	return operation == Chunk::CREATE || operation == Chunk::SET_VERSION ||
	       operation == Chunk::TRUNCATE;
}

bool chunk_operation_waits_for_replies(uint8_t operation) { return operation != Chunk::NONE; }

#ifndef METARESTORE

int chunk_invalidate_goal_cache(){
	Chunk::goalCache.clear();
	return SAUNAFS_STATUS_OK;
}

bool chunk_has_only_invalid_copies(uint64_t chunkid) {
	if (chunkid == 0) {
		return false;
	}
	Chunk *c = chunk_find(chunkid);
	if (c == NULL || !c->isLost()) {
		return false;
	}
	// Chunk is lost, so it can only have INVALID or DEL copies.
	// Return true it there is at least one INVALID.
	return std::any_of(c->parts.begin(), c->parts.end(), [](const ChunkPart& part) {
		return part.state == ChunkPart::INVALID;
	});
}

int chunk_get_fullcopies(uint64_t chunkid,uint8_t *vcopies) {
	Chunk *c;
	*vcopies = 0;
	c = chunk_find(chunkid);
	if (c==NULL) {
		safs::log_err("chunk_get_fullcopies: could not find chunkid {}", chunkid);
		return SAUNAFS_ERROR_NOCHUNK;
	}

	*vcopies = c->getFullCopiesCount();

	return SAUNAFS_STATUS_OK;
}

int chunk_get_partstomodify(uint64_t chunkid, int &recover, int &remove) {
	Chunk *c;
	recover = 0;
	remove = 0;
	c = chunk_find(chunkid);
	if (c==NULL) {
		safs::log_err("chunk_get_partstomodify: could not find chunkid {}", chunkid);
		return SAUNAFS_ERROR_NOCHUNK;
	}
	recover = c->countMissingParts();
	remove = c->countRedundantParts();
	return SAUNAFS_STATUS_OK;
}

// Chunk operations

/// @brief The new chunk @p chunkId. A KV backend may already hold it, loaded from the record its
/// operation committed: that entry has no part yet and already counts the file reference.
Chunk *chunk_loaded_or_new(uint64_t chunkId) {
	Chunk *loaded = chunk_find(chunkId);
	return loaded != nullptr ? loaded : chunk_new(chunkId, 1);
}

/// @brief A plan's part on the registered chunkserver @p csid.
ChunkMutationPlan::Part chunk_planned_part(uint16_t csid, ChunkPartType type) {
	const auto *server = csdb_find(csid);
	matocsserventry *connection = server->eptr;
	ChunkMutationPlan::Part part;
	part.csid = csid;
	part.ip = matocsserv_get_servip(connection);
	part.port = matocsserv_get_servport(connection);
	part.type = type;
	part.connectionGeneration = server->connectionGeneration;
	return part;
}

/// @brief The connection of a planned part's chunkserver, nullptr once it disconnected or was
/// removed from the registry (its id slot may already belong to another server).
matocsserventry *chunk_planned_part_server(const ChunkMutationPlan::Part &part) {
	const csdbentry *server = csdb_find(part.csid);
	if (server == nullptr || server->eptr == nullptr ||
	    server->connectionGeneration != part.connectionGeneration) {
		return nullptr;
	}
	const uint32_t ip = matocsserv_get_servip(server->eptr);
	const uint16_t port = matocsserv_get_servport(server->eptr);
	return ip == part.ip && port == part.port ? server->eptr : nullptr;
}

/// @brief Performs the chunk creation operation, which consists of creating a new chunk with
/// version 1, associating it with the given goal and sending create chunk messages to the provided
/// chunkservers. The parts in the chunk are marked as being written (it is expected that the client
/// starts writing) if the corresponding chunkserver supports locking and the create chunk message
/// was sent with locking.
/// @param createdChunk A reference to a pointer where the created chunk will be stored.
/// @param chunkId The id the plan gave the new chunk.
/// @param goal The goal that will be associated with the created chunk.
/// @param parts The chunkservers to create the chunk on; one that left meanwhile is skipped.
void chunk_create_operation(Chunk *&createdChunk, uint64_t chunkId, uint8_t goal,
                            const std::vector<ChunkMutationPlan::Part> &parts) {
	createdChunk = chunk_loaded_or_new(chunkId);
	createdChunk->interrupted = 0;
	createdChunk->operation = Chunk::CREATE;
	if (createdChunk->fileCount() == 0) { chunk_add_file_int(createdChunk, goal); }

	for (const auto &part : parts) {
		matocsserventry *server = chunk_planned_part_server(part);
		if (server == nullptr) {
			safs::log_warn("chunk {}: planned chunkserver {} left before the create, skipped",
			               createdChunk->chunkid, part.csid);
			continue;
		}
		createdChunk->parts.push_back(
		    ChunkPart(part.csid, ChunkPart::BUSY, createdChunk->version, part.type));
		bool sentChunkLock = false;
		matocsserv_send_createchunk(server, createdChunk->chunkid, part.type, createdChunk->version,
		                            gUseChunkserverSideChunkLock, sentChunkLock);

		if (sentChunkLock) { createdChunk->parts.back().mark_being_written(); }
		// If the chunk lock was not sent, it means that the chunkserver does not support locking,
		// so the part is not marked as being written.
	}

	createdChunk->updateStats();
}

/// @brief The live part a planned operation addresses: the planned part, still valid and still
/// on the chunkserver the plan named. A part that arrived since the plan is not addressed and
/// falls behind by version; a part whose server left is skipped, as a lost copy is.
/// @param chunk The chunk the part belongs to.
/// @param planned The part as the plan recorded it.
/// @return The part, or nullptr when it is gone.
static ChunkPart *chunk_planned_live_part(Chunk *chunk, const ChunkMutationPlan::Part &planned) {
	if (chunk_planned_part_server(planned) == nullptr) { return nullptr; }
	auto part = std::find_if(chunk->parts.begin(), chunk->parts.end(), [&](const ChunkPart &p) {
		return p.csid == planned.csid && p.type == planned.type && p.is_valid() &&
		       p.connectionGeneration == planned.connectionGeneration;
	});
	return part == chunk->parts.end() ? nullptr : &*part;
}

bool ChunkMutationPlan::isVersionChangingWrite() const {
	return status == SAUNAFS_STATUS_OK && operation == Chunk::SET_VERSION && chunkId != 0 &&
	       targetChunkId == chunkId && targetVersion > chunkVersion;
}

bool chunk_mutation_has_full_goal(const ChunkMutationPlan &plan) {
	const bool clientAssistedTruncate = plan.status == SAUNAFS_ERROR_NOTPOSSIBLE;
	const bool versionMove = plan.status == SAUNAFS_STATUS_OK &&
	                         plan.targetChunkId == plan.chunkId &&
	                         plan.targetVersion > plan.chunkVersion;
	if ((!versionMove && !clientAssistedTruncate) || plan.chunkId == 0 ||
	    gChunksMetadata == nullptr) {
		return false;
	}
	Chunk *chunk = chunk_find(plan.chunkId);
	if (chunk == nullptr || chunk->version != plan.chunkVersion) { return false; }

	const Goal goal = chunk->getGoal();
	if (goal.size() == 0) { return false; }

	ChunkCopiesCalculator calculator(goal);
	flat_set<uint16_t, small_vector<uint16_t, 64>> servers;
	flat_set<uint32_t, small_vector<uint32_t, 64>> addresses;

	// An initial parity truncate returns before selecting destinations. Its write
	// start will address the current valid parts; committed plans use only their own.
	const auto parts = clientAssistedTruncate ? chunk_valid_parts(chunk) : plan.parts;
	for (const auto &planned : parts) {
		const auto *part = chunk_planned_live_part(chunk, planned);
		if (part == nullptr || part->version != plan.chunkVersion || part->is_busy()) { continue; }
		auto *server = chunk_planned_part_server(planned);
		if (matocsserv_is_killed(server)) { continue; }
		// Conservatively defer co-located layouts, even if extra parts could supply
		// another placement. A part count alone cannot establish independent redundancy.
		if (!servers.insert(planned.csid).second ||
		    (gAvoidSameIpChunkservers && !addresses.insert(planned.ip).second)) {
			return false;
		}
		calculator.addPart(part->type, csdb_find(part->csid)->label);
	}

	chunk_optimize_copies(calculator);
	return calculator.countPartsToRecover() == 0;
}

/// Copies omitted from a deferred version move keep their old version, so they must no longer
/// count as valid write destinations or enter a later emergency bump.
static void chunk_invalidate_stale_parts(Chunk *chunk) {
	for (auto &part : chunk->parts) {
		if (part.is_valid() && part.version != chunk->version) {
			chunk->markCopyAsHavingWrongVersion(part);
		}
	}
}

/// @brief Performs the chunk version increase operation, which consists of increasing the chunk
/// version and sending setchunkversion messages to the planned parts of the chunk.
/// @param chunk A pointer to the chunk whose version will be increased.
/// @param needsLocking A boolean indicating whether locking is needed, i.e it is expected that
/// client will start writing right after the version increase.
/// @param parts The parts the operation was planned for.
void chunk_increase_version_operation(Chunk *chunk, bool needsLocking,
                                      const std::vector<ChunkMutationPlan::Part> &parts) {
	assert(chunk->isWritable());
	for (const auto &planned : parts) {
		ChunkPart *part = chunk_planned_live_part(chunk, planned);
		if (part == nullptr) { continue; }
		if (!part->is_busy()) { part->mark_busy(); }

		part->version = chunk->version + 1;
		// If part is already being written then we don't need to ask the chunkserver to lock
		// it again, and we can just increase the version.
		bool partNeedsLocking =
		    !part->is_being_written() && needsLocking && gUseChunkserverSideChunkLock;
		bool sentChunkLock = false;
		matocsserv_send_setchunkversion(part->server(), chunk->chunkid, chunk->version + 1,
		                                chunk->version, part->type, partNeedsLocking,
		                                sentChunkLock);

		if (partNeedsLocking && sentChunkLock) { part->mark_being_written(); }
	}

	chunk->interrupted = 0;
	chunk->operation = Chunk::SET_VERSION;
	chunk->version++;
	chunk_invalidate_stale_parts(chunk);
}

bool chunk_get_part_state(matocsserventry *server, uint64_t chunkId, ChunkPartType type,
                          ChunkPartState &state) {
	auto *chunk = chunk_find(chunkId);
	if (chunk == nullptr) { return false; }
	for (const auto &part : chunk->parts) {
		if (part.server() == server && part.type == type) {
			state = {chunk->version, part.version, part.is_valid(), part.is_busy(),
			         part.is_todel()};
			return true;
		}
	}
	return false;
}

/// Share the rule for locking a part on its chunkserver so reply prediction and the lock
/// operation cannot drift.
static bool chunk_part_needs_side_lock(const ChunkPart &part) {
	return part.is_valid() && !part.is_busy() && !part.is_being_written() &&
	       matocsserv_get_version(part.server()) >= kFirstVersionWithChunkserverSideChunkLock;
}

/// @brief Performs the chunk lock operation, which consists of sending chunk lock messages to the
/// planned parts of the chunk and marking the parts as being written if the chunk lock message
/// was sent with locking.
/// @param chunk A pointer to the chunk to lock.
/// @param lockParts Whether chunkserver side locks are sent, as the write start's plan decided:
/// the plan also decided whether the client's answer waits for the chunkservers, so a reload in
/// between must change neither.
/// @param parts The parts the operation was planned for.
void chunk_lock_operation(Chunk *chunk, bool lockParts,
                          const std::vector<ChunkMutationPlan::Part> &parts) {
	bool mustWaitForReply = false;
	assert(chunk->isWritable());
	if (lockParts) {
		for (const auto &planned : parts) {
			ChunkPart *part = chunk_planned_live_part(chunk, planned);
			if (part == nullptr || part->is_busy()) { continue; }

			bool sentChunkLock = false;
			matocsserv_send_chunklock(part->server(), chunk->chunkid, chunk->version, part->type,
			                          chunk_part_needs_side_lock(*part), sentChunkLock);
			if (sentChunkLock) {
				part->mark_being_written();
				mustWaitForReply = true;
				part->mark_busy();
			}
		}
	}

	chunk->interrupted = 0;
	if (mustWaitForReply) {
		// We'll need to wait for some replies
		chunk->operation = Chunk::LOCK;
	} else {
		// No need to wait, parts have been set to be written
		chunk->operation = Chunk::NONE;
	}
}

/// @brief Performs the chunk duplication operation, which consists of creating a new chunk with
/// version 1, associating it with the given goal, sending duplicate chunk messages to the
/// corresponding chunkservers and marking the parts in the new chunk as being written if the
/// corresponding duplicate chunk message was sent with locking. It is expected that client will
/// start writing to the new chunk right after the duplication.
/// @param originalChunk A pointer to the original chunk to duplicate.
/// @param goal The goal associated with the new chunk.
/// @param newChunkId The id of the new chunk.
/// @param newChunk A reference to a pointer where the new chunk will be stored.
/// @param parts The parts of the original chunk the operation was planned for.
void chunk_duplicate_operation(Chunk *originalChunk, uint8_t goal, uint64_t newChunkId,
                               Chunk *&newChunk,
                               const std::vector<ChunkMutationPlan::Part> &parts) {
	assert(originalChunk->isWritable());
	newChunk = chunk_loaded_or_new(newChunkId);
	newChunk->interrupted = 0;
	newChunk->operation = Chunk::DUPLICATE;
	chunk_delete_file_int(originalChunk, goal);
	if (newChunk->fileCount() == 0) { chunk_add_file_int(newChunk, goal); }

	for (const auto &planned : parts) {
		const ChunkPart *oldPart = chunk_planned_live_part(originalChunk, planned);
		if (oldPart == nullptr) { continue; }
		newChunk->parts.push_back(
		    ChunkPart(oldPart->csid, ChunkPart::BUSY, newChunk->version, oldPart->type));

		bool sentChunkLock = false;
		matocsserv_send_duplicatechunk(oldPart->server(), newChunk->chunkid, newChunk->version,
		                               oldPart->type, originalChunk->chunkid,
		                               originalChunk->version, gUseChunkserverSideChunkLock,
		                               sentChunkLock);

		if (sentChunkLock) { newChunk->parts.back().mark_being_written(); }
	}

	newChunk->updateStats();
}

/// @brief Performs the chunk truncate operation, which consists of increasing the chunk version and
/// sending truncate chunk messages to the planned parts of the chunk. It is not expected that
/// client will start writing right after the truncation.
/// @param chunk A pointer to the chunk to truncate.
/// @param length The new length of the chunk.
/// @param parts The parts the operation was planned for.
void chunk_truncate_operation(Chunk *chunk, uint32_t length,
                              const std::vector<ChunkMutationPlan::Part> &parts) {
	assert(chunk->isWritable());
	for (const auto &planned : parts) {
		ChunkPart *part = chunk_planned_live_part(chunk, planned);
		if (part == nullptr) { continue; }
		if (!part->is_busy()) { part->mark_busy(); }
		part->version = chunk->version + 1;
		uint32_t chunkTypeLength = slice_traits::chunkLengthToChunkPartLength(part->type, length);
		matocsserv_send_truncatechunk(part->server(), chunk->chunkid, part->type, chunkTypeLength,
		                              chunk->version + 1, chunk->version);
	}

	chunk->interrupted = 0;
	chunk->operation = Chunk::TRUNCATE;
	chunk->version++;
	chunk_invalidate_stale_parts(chunk);
}

/// @brief Performs the chunk duplicate and truncate operation, which consists of creating a new
/// chunk with version 1, associating it with the given goal, sending duplicate and truncate chunk
/// messages to the corresponding chunkservers. It is not expected that client will start writing to
/// the new chunk right after the duplication and truncation.
/// @param originalChunk A pointer to the original chunk to duplicate and truncate.
/// @param goal The goal associated with the new chunk.
/// @param newChunkId The id of the new chunk.
/// @param newChunk A reference to a pointer where the new chunk will be stored.
/// @param length The new length of the chunk.
/// @param parts The parts of the original chunk the operation was planned for.
void chunk_duplicate_and_truncate_operation(Chunk *originalChunk, uint8_t goal, uint64_t newChunkId,
                                            Chunk *&newChunk, uint32_t length,
                                            const std::vector<ChunkMutationPlan::Part> &parts) {
	assert(originalChunk->isWritable());
	newChunk = chunk_loaded_or_new(newChunkId);
	newChunk->interrupted = 0;
	newChunk->operation = Chunk::DUPTRUNC;
	chunk_delete_file_int(originalChunk, goal);
	if (newChunk->fileCount() == 0) { chunk_add_file_int(newChunk, goal); }

	for (const auto &planned : parts) {
		const ChunkPart *oldPart = chunk_planned_live_part(originalChunk, planned);
		if (oldPart == nullptr) { continue; }
		newChunk->parts.push_back(
		    ChunkPart(oldPart->csid, ChunkPart::BUSY, newChunk->version, oldPart->type));
		uint32_t chunkTypeLength =
		    slice_traits::chunkLengthToChunkPartLength(oldPart->type, length);
		matocsserv_send_duptruncchunk(oldPart->server(), newChunk->chunkid, newChunk->version,
		                              oldPart->type, originalChunk->chunkid, originalChunk->version,
		                              chunkTypeLength);
	}

	newChunk->updateStats();
}

/// @brief Decides the chunk creation case of a write start: checks that a chunk with the given
/// goal can be created and picks its servers and id, without creating it.
/// @param quotaExceeded Whether the quota has been exceeded.
/// @param goal The goal for the chunk creation.
/// @param minServerVersion The minimum server version required.
/// @param plan The plan to fill.
/// @return The status code of the operation.
uint8_t chunk_plan_create(bool quotaExceeded, uint8_t goal, uint32_t minServerVersion,
                          ChunkMutationPlan &plan) {
	// First check if quota is exceeded
	if (quotaExceeded) { return SAUNAFS_ERROR_QUOTA; }

	// Next check availability of chunkservers for the given goal
	uint16_t minServerCount = 0;
	auto serversWithChunkTypes =
	    matocsserv_getservers_for_new_chunk(goal, minServerCount, minServerVersion);
	if (serversWithChunkTypes.empty()) {
		uint16_t usableChunkservers, totalChunkservers;
		double minUsage, maxUsage;
		matocsserv_usagedifference(&minUsage, &maxUsage, &usableChunkservers, &totalChunkservers);

		if (usableChunkservers >= minServerCount &&
		    eventloop_time() > starttime + kStartupGracePeriodSeconds) {
			// if there are enough chunkservers and it's at least one minute after start then it
			// means that there is no space left
			return SAUNAFS_ERROR_NOSPACE;
		}

		return SAUNAFS_ERROR_NOCHUNKSERVERS;
	}

	// Check if the chunk would be safe to write with the current redundancy level
	ChunkCopiesCalculator calculator(gFSOperations->getGoalDefinition(goal));
	for (const auto &serverWithType : serversWithChunkTypes) {
		calculator.addPart(serverWithType.second, MediaLabel::kWildcard);
	}
	calculator.evalRedundancyLevel();
	if (!calculator.isSafeEnoughToWrite(gRedundancyLevel)) { return SAUNAFS_ERROR_NOCHUNKSERVERS; }

	// All checks passed, the chunk can be created
	plan.operation = Chunk::CREATE;
	plan.targetChunkId = ChunksMetadata::getAndIncrementNextChunkId();
	plan.targetVersion = 1;
	for (const auto &serverWithType : serversWithChunkTypes) {
		plan.parts.push_back(chunk_planned_part(matocsserv_get_csdb(serverWithType.first)->csid,
		                                        serverWithType.second));
	}
	return SAUNAFS_STATUS_OK;
}

/// @brief The chunk's valid parts, which an operation on the chunk or on its copy addresses.
std::vector<ChunkMutationPlan::Part> chunk_valid_parts(Chunk *chunk) {
	std::vector<ChunkMutationPlan::Part> parts;
	for (const auto &part : chunk->parts) {
		if (part.is_valid()) { parts.push_back(chunk_planned_part(part.csid, part.type)); }
	}
	return parts;
}

/// @brief Tells whether a lock operation on the chunk waits for chunkserver replies: some
/// valid idle part is not being written yet, its chunkserver supports side locks and they are
/// in use (matocsserv_send_chunklock sends nothing otherwise).
/// @param sideLocksEnabled Whether side locks were in use when the write start was planned.
bool chunk_lock_waits_for_replies(const Chunk *chunk, bool sideLocksEnabled) {
	return sideLocksEnabled &&
	       std::any_of(chunk->parts.begin(), chunk->parts.end(), chunk_part_needs_side_lock);
}

/// Selects in-place mutation or copy on write after the caller's operation-specific checks.
/// NONE grants a write lock without a version move; other in-place operations increase it.
static uint8_t chunk_plan_file_change(Chunk *chunk, bool quotaExceeded,
                                      Chunk::ChunkOperation inPlaceOperation,
                                      Chunk::ChunkOperation copyOperation,
                                      ChunkMutationPlan &plan) {
	plan.sideLocksEnabled = gUseChunkserverSideChunkLock;

	if (chunk->fileCount() == 1) {
		// An unshared chunk can keep its id, but its previous operation must finish first.
		plan.targetChunkId = chunk->chunkid;
		if (chunk->operation != Chunk::NONE) { return SAUNAFS_ERROR_CHUNKBUSY; }

		plan.operation = inPlaceOperation;

		// A change that keeps the version waits only when some part needs a chunkserver lock.
		if (inPlaceOperation == Chunk::NONE &&
		    chunk_lock_waits_for_replies(chunk, plan.sideLocksEnabled)) {
			plan.operation = Chunk::LOCK;
		}

		plan.targetVersion = chunk->version + (inPlaceOperation != Chunk::NONE);
	} else {
		// A shared chunk keeps its other readers' data, so this reference needs a new id.
		if (chunk->fileCount() == 0) {
			safs::log_warn("serious structure inconsistency: (chunkid:{:016X})", chunk->chunkid);
			return SAUNAFS_ERROR_CHUNKLOST;
		}
		if (quotaExceeded) { return SAUNAFS_ERROR_QUOTA; }

		plan.operation = copyOperation;
		plan.targetChunkId = ChunksMetadata::getAndIncrementNextChunkId();
		plan.targetVersion = 1;
	}

	plan.parts = chunk_valid_parts(chunk);
	return SAUNAFS_STATUS_OK;
}

/// The connection a release request for the part's lock goes to, or nullptr when none can be asked:
/// the part is not marked, or its chunkserver is gone or does not know the request.
static matocsserventry *chunk_part_release_target(const ChunkPart &part) {
	if (!part.is_being_written()) { return nullptr; }
	const auto *server = csdb_find(part.csid);
	if (server == nullptr || server->eptr == nullptr) { return nullptr; }
	return matocsserv_can_release_unused_chunk_lock(server->eptr) ? server->eptr : nullptr;
}

/// Asks the chunkserver of each part still marked as being written to release the part's lock if
/// no write session uses it. A grant (the lock the metadata server gives one writer, `lockid`)
/// can end before its client opened a part: the client left while its write start waited, or it
/// gave up on a chunkserver and ended its write. No chunkserver notice then clears that mark.
/// Asked only after the client's lock ended and every lock command was answered: the marks alone
/// then keep the chunk locked, so no newer grant can exist when the answer arrives.
static void chunk_request_release_of_unused_side_locks(const Chunk *chunk) {
	if (chunk->lockedto != 0 || chunk->operation != Chunk::NONE) { return; }
	for (const auto &part : chunk->parts) {
		auto *target = chunk_part_release_target(part);
		if (target == nullptr) { continue; }
		matocsserv_send_release_unused_chunk_lock(target, chunk->chunkid, chunk->version, part.type,
		                                          chunk->lockid);
	}
}

/// Tells whether the chunk holds back a write start that presents @p lockId (0 for none). The
/// holder of a grant that ended waits too while a part whose chunkserver can be asked (connected,
/// 5.14.0 or later) is still marked: a release asked meanwhile can drop that part's chunkserver
/// lock, and a renewal sends a marked part no new lock. A part on a chunkserver that is never
/// asked keeps its lock, which the renewal's session joins.
static bool chunk_holds_back_write_start(const Chunk *chunk, uint32_t lockId) {
	if (!chunk->isLocked()) { return false; }
	if (lockId == 0 || lockId != chunk->lockid) { return true; }

	return chunk->lockedto == 0 &&
	       std::any_of(chunk->parts.begin(), chunk->parts.end(), [](const ChunkPart &part) {
		       return chunk_part_release_target(part) != nullptr;
	       });
}

/// @brief Decides the existing chunk case of a write start: checks that the chunk can be
/// modified with the given parameters and picks the operation, without starting it.
/// @param currentChunkId The ID of the chunk to modify.
/// @param lockId The lock ID the client presents, 0 for none.
/// @param quotaExceeded Whether the quota has been exceeded.
/// @param plan The plan to fill; its target chunk ID is set for a LOCKED or CHUNKBUSY answer
/// too, so the client can wait for that chunk.
/// @return The status code of the operation.
uint8_t chunk_plan_change(uint64_t currentChunkId, uint32_t lockId, bool quotaExceeded,
                          ChunkMutationPlan &plan) {
	// First find the chunk
	Chunk *currentChunk = chunk_find(currentChunkId);
	if (currentChunk == nullptr) { return SAUNAFS_ERROR_NOCHUNK; }
	plan.chunkVersion = currentChunk->version;

	// Next check if the chunk is locked and if the lockid matches.
	if (lockId != 0 && lockId != currentChunk->lockid) {
		// Adopt a client-presented lock id only for chunks restored without any live lock.
		// `lockedto == 0` alone is not enough: writeEnd clears it while chunkserver-side
		// writes may still be tracked by beingWritten, which is covered by isLocked().
		const bool restartRestoredNoLock = currentChunk->lockid == 0 &&
		                                   currentChunk->lockedto == 0 &&
		                                   !currentChunk->isLocked();
		if (!restartRestoredNoLock) {
			if (currentChunk->lockid == 0 || currentChunk->lockedto == 0) {
				// Lock was removed by some chunk operation or by a different client
				return SAUNAFS_ERROR_NOTLOCKED;
			}
			// Case lockId != currentChunk->lockid
			return SAUNAFS_ERROR_WRONGLOCKID;
		}
	}
	if (chunk_holds_back_write_start(currentChunk, lockId)) {
		// A writer now waits: marks of an ended write may be all that holds the chunk
		chunk_request_release_of_unused_side_locks(currentChunk);
		plan.targetChunkId = currentChunkId;
		return SAUNAFS_ERROR_LOCKED;
	}

	// Check if the chunk is writable. Report the chunk id along with the failure:
	// the caller defers the request on the on-demand chunk-location query, which
	// needs to know which chunk to ask the registering chunkservers about.
	if (!currentChunk->isWritable()) {
		plan.targetChunkId = currentChunkId;
		return SAUNAFS_ERROR_CHUNKLOST;
	}

	// Check if the chunk would be safe to write with the desired redundancy level
	ChunkCopiesCalculator calculator(currentChunk->getGoal());
	for (auto &part : currentChunk->parts) { calculator.addPart(part.type, MediaLabel::kWildcard); }
	calculator.evalRedundancyLevel();
	if (!calculator.isSafeEnoughToWrite(gRedundancyLevel)) {
		plan.targetChunkId = currentChunkId;
		return SAUNAFS_ERROR_NOCHUNKSERVERS;
	}

	return chunk_plan_file_change(
	    currentChunk, quotaExceeded,
	    currentChunk->needVersionIncrease ? Chunk::SET_VERSION : Chunk::NONE, Chunk::DUPLICATE,
	    plan);
}

ChunkMutationPlan chunk_plan_modify(uint64_t currentChunkId, uint32_t lockid, uint8_t goal,
                                    bool quotaExceeded, uint32_t minServerVersion) {
	ChunkMutationPlan plan;
	plan.chunkId = currentChunkId;
	plan.goal = goal;
	if (currentChunkId == 0) {
		// New chunk case
		plan.status = chunk_plan_create(quotaExceeded, goal, minServerVersion, plan);
	} else {
		// Existing chunk case
		plan.status = chunk_plan_change(currentChunkId, lockid, quotaExceeded, plan);
	}
	if (plan.status != SAUNAFS_STATUS_OK) { return plan; }

	// A chunk not locked yet gets a new lock ID
	plan.lockId = lockid != 0 ? lockid : 1 + rnd_ranged<uint32_t>(0xFFFFFFF0);
	plan.lockedTo = eventloop_time() + LOCKTIMEOUT;
	return plan;
}

ChunkMutationPlan chunk_plan_truncate(uint64_t currentChunkId, uint32_t lockid, uint32_t length,
                                      uint8_t goal, bool denyTruncatingParityParts,
                                      bool quotaExceeded) {
	ChunkMutationPlan plan;
	plan.chunkId = currentChunkId;
	plan.goal = goal;
	plan.length = length;
	plan.lockId = lockid;
	plan.lockedTo = eventloop_time() + LOCKTIMEOUT;

	// First find the chunk
	Chunk *currentChunk = chunk_find(currentChunkId);
	if (currentChunk == nullptr) {
		safs::log_err("chunk_plan_truncate: could not find chunkid {}", currentChunkId);
		plan.status = SAUNAFS_ERROR_NOCHUNK;
		return plan;
	}
	plan.chunkVersion = currentChunk->version;

	// Chunk must be writable to be truncated
	if (!currentChunk->isWritable()) {
		plan.status = SAUNAFS_ERROR_CHUNKLOST;
		return plan;
	}

	// Check if the chunk is locked and if the lockid matches
	if (currentChunk->isLocked() && (lockid == 0 || lockid != currentChunk->lockid)) {
		// A truncate now waits: marks of an ended write may be all that holds the chunk
		chunk_request_release_of_unused_side_locks(currentChunk);
		plan.status = SAUNAFS_ERROR_LOCKED;
		return plan;
	}

	// Deny truncating parity parts if initiating a truncate operation while reducing the file size
	if (denyTruncatingParityParts) {
		for (const auto &part : currentChunk->parts) {
			if (slice_traits::isParityPart(part.type)) {
				plan.status = SAUNAFS_ERROR_NOTPOSSIBLE;
				return plan;
			}
		}
	}

	plan.status =
	    chunk_plan_file_change(currentChunk, quotaExceeded, Chunk::TRUNCATE, Chunk::DUPTRUNC, plan);
	return plan;
}

/// Applies to @p plan the lock rule of its planner: a truncate opens no write session, so only
/// another holder's lock refuses it; every other plan follows chunk_holds_back_write_start.
static bool chunk_lock_refuses_plan(const Chunk *chunk, const ChunkMutationPlan &plan) {
	if (plan.operation == Chunk::TRUNCATE || plan.operation == Chunk::DUPTRUNC) {
		return chunk->isLocked() && chunk->lockid != plan.lockId;
	}
	return chunk_holds_back_write_start(chunk, plan.lockId);
}

/// @brief Tells whether the registry still holds the state @p plan was made on.
bool chunk_mutation_plan_current(const ChunkMutationPlan &plan) {
	// A lock deadline already past would install a chunk the registry counts as unlocked while
	// its parts are being written: the plan is stale, the client asks again
	if (plan.lockedTo < eventloop_time()) { return false; }
	// A new chunk is absent, or only loaded from the record its operation committed
	const bool createsTarget = plan.targetChunkId != plan.chunkId;
	if (createsTarget) {
		const Chunk *target = chunk_find(plan.targetChunkId);
		if (target != nullptr && (!target->parts.empty() || target->operation != Chunk::NONE)) {
			return false;
		}
	}
	if (plan.operation == Chunk::CREATE) {
		// Some planned chunkserver must still be there to create the chunk on
		return std::any_of(plan.parts.begin(), plan.parts.end(),
		                   [](const ChunkMutationPlan::Part &part) {
			                   return chunk_planned_part_server(part) != nullptr;
		                   });
	}

	// A snapshot after the plan committed shares its mutation, as on Master. It does not
	// invalidate the plan; version, lock and operation state still must match.
	Chunk *chunk = chunk_find(plan.chunkId);
	if (chunk == nullptr || chunk->version != plan.chunkVersion || !chunk->isWritable() ||
	    chunk_lock_refuses_plan(chunk, plan) ||
	    (!createsTarget && chunk->operation != Chunk::NONE)) {
		return false;
	}
	// A lock grant keeps the version, so its reply must name exactly the planned destinations.
	// A lost copy requires a bump; an added one must first get its planned chunkserver lock.
	// Version moves and copies address the planned survivors, as Master's do after a loss.
	const auto live = [chunk](const ChunkMutationPlan::Part &part) {
		return chunk_planned_live_part(chunk, part) != nullptr;
	};
	if (plan.operation == Chunk::LOCK || plan.operation == Chunk::NONE) {
		// The grant sends chunkserver locks only as the plan decided, so a part that stopped being
		// written since must be decided on again. The option's value is the plan's: a reload counts
		// from the next write start.
		const uint8_t lockDecision =
		    chunk_lock_waits_for_replies(chunk, plan.sideLocksEnabled) ? Chunk::LOCK : Chunk::NONE;
		const auto validCount =
		    std::count_if(chunk->parts.begin(), chunk->parts.end(),
		                  [](const ChunkPart &part) { return part.is_valid(); });
		return !chunk->needVersionIncrease && lockDecision == plan.operation &&
		       std::cmp_equal(validCount, plan.parts.size()) &&
		       std::all_of(plan.parts.begin(), plan.parts.end(), live);
	}
	if ((plan.operation == Chunk::SET_VERSION || plan.operation == Chunk::TRUNCATE) &&
	    !std::all_of(plan.parts.begin(), plan.parts.end(), live)) {
		// Moving an unreadable subset would split a recoverable stripe across two versions.
		ChunkCopiesCalculator calculator(chunk->getGoal());
		for (const auto &planned : plan.parts) {
			if (const auto *part = chunk_planned_live_part(chunk, planned); part != nullptr) {
				calculator.addPart(part->type, MediaLabel::kWildcard);
			}
		}
		calculator.evalRedundancyLevel();
		return calculator.getRedundancyLevel() >= 0;
	}
	return plan.parts.empty() || std::any_of(plan.parts.begin(), plan.parts.end(), live);
}

/// Runs a plan on the registry state its caller just validated.
static void chunk_run_mutation_plan(const ChunkMutationPlan &plan, uint8_t &operation) {
	Chunk *targetChunk = nullptr;
	switch (plan.operation) {
	case Chunk::CREATE:
		chunk_create_operation(targetChunk, plan.targetChunkId, plan.goal, plan.parts);
		break;
	case Chunk::SET_VERSION:
		targetChunk = chunk_find(plan.chunkId);
		chunk_increase_version_operation(targetChunk, true, plan.parts);
		break;
	case Chunk::DUPLICATE:
		chunk_duplicate_operation(chunk_find(plan.chunkId), plan.goal, plan.targetChunkId,
		                          targetChunk, plan.parts);
		break;
	case Chunk::TRUNCATE:
		targetChunk = chunk_find(plan.chunkId);
		chunk_truncate_operation(targetChunk, plan.length, plan.parts);
		break;
	case Chunk::DUPTRUNC:
		chunk_duplicate_and_truncate_operation(chunk_find(plan.chunkId), plan.goal,
		                                       plan.targetChunkId, targetChunk, plan.length,
		                                       plan.parts);
		break;
	case Chunk::LOCK:
	case Chunk::NONE:
		// The chunkservers decide whether replies are awaited.
		targetChunk = chunk_find(plan.chunkId);
		chunk_lock_operation(targetChunk, plan.operation == Chunk::LOCK, plan.parts);
		break;
	default:
		sassert(!"chunk_run_mutation_plan: unknown operation");
	}

	// The target is locked for the client
	targetChunk->lockedto = plan.lockedTo;
	targetChunk->lockid = plan.lockId;

	chunk_update_checksum(targetChunk);
	emit_chunk_changed(targetChunk);
	operation = targetChunk->operation;
}

bool chunk_apply_mutation_plan(const ChunkMutationPlan &plan, uint8_t &operation) {
	if (!chunk_mutation_plan_current(plan)) { return false; }
	chunk_run_mutation_plan(plan, operation);
	return true;
}

/// @brief Handles the chunk_multi_modify operation, which consists of performing either chunk
/// creation or modification. Called when writing on the chunk is needed.
///
/// Since the chunk is going to be modified, the chunk is locked and a lock ID is
/// assigned if the chunk is not already locked. After any of the operations, the chunk is expected
/// to be written to by the client, so if enabled, the chunkserver side locking is used to lock the
/// chunk, so the parts in the chunk are marked as being written and the corresponding chunk lock
/// messages are sent to the chunkservers.
///
/// @param currentChunkId The current chunk ID in the file layout, 0 means no chunk in current
/// index.
/// @param lockid Pointer to the lock ID, used to transmit the assigned lock ID to the caller and to
/// check the lock ID in case of modification. The lock ID is assigned in case of creation or
/// modification if the chunk is not already locked. If the chunk is already locked, then the lock
/// ID is used to verify the lock ownership.
/// @param goal The goal for the chunk creation or modification.
/// @param quotaExceeded Whether the quota has been exceeded, used to check if the operation can be
/// performed.
/// @param operation Pointer to the operation code, used to transmit the performed operation code to
/// the caller.
/// @param targetChunkId Pointer to the target chunk ID after modification, used to transmit the
/// target chunk ID to the caller in case of modification.
/// @param minServerVersion The minimum server version required for the chunk creation, used to
/// check if the operation can be performed in case of creation.
/// @param beforeMutation Optional plan check, also called for failed plans. A non-OK
///        result refuses a valid plan before registry changes or chunkserver commands.
/// @return The status of the operation.
uint8_t chunk_multi_modify(uint64_t currentChunkId, uint32_t *lockid, uint8_t goal,
                           bool quotaExceeded, uint8_t *operation, uint64_t *targetChunkId,
                           uint32_t minServerVersion, const ChunkMutationCheck &beforeMutation) {
	const auto plan =
	    chunk_plan_modify(currentChunkId, *lockid, goal, quotaExceeded, minServerVersion);
	if (plan.targetChunkId != 0) { *targetChunkId = plan.targetChunkId; }
	const auto checked = beforeMutation ? beforeMutation(plan) : uint8_t{SAUNAFS_STATUS_OK};
	if (plan.status != SAUNAFS_STATUS_OK) { return plan.status; }
	if (checked != SAUNAFS_STATUS_OK) { return checked; }

	assert(chunk_mutation_plan_current(plan));
	chunk_run_mutation_plan(plan, *operation);
	*lockid = plan.lockId;
	return SAUNAFS_STATUS_OK;
}

/// @brief Handles the chunk_multi_truncate operation, which consists of performing either chunk
/// truncation or duplication and truncation.
///
/// Since the chunk is going to be modified, the chunk is locked and a lock ID is
/// assigned if the chunk is not already locked.
///
/// @param currentChunkId The current chunk ID in the file layout. Should be non-zero since
/// truncation of a non-existing chunk doesn't make sense.
/// @param lockid The lock ID, used to check if the chunk is locked and to assign a new lock ID if
/// needed.
/// @param length The length to truncate the chunk to.
/// @param goal The goal for the chunk truncation.
/// @param denyTruncatingParityParts Whether truncating parity parts is denied.
/// @param quotaExceeded Whether the quota has been exceeded, used to check if the operation can be
/// performed.
/// @param targetChunkId Pointer to the target chunk ID after truncation, used to transmit the
/// target chunk ID to the caller in case of truncation.
/// @param beforeMutation Optional plan check, also called for failed plans. A non-OK
///        result refuses a valid plan before registry changes or chunkserver commands.
/// @return The status of the operation.
uint8_t chunk_multi_truncate(uint64_t currentChunkId, uint32_t lockid, uint32_t length,
                             uint8_t goal, bool denyTruncatingParityParts, bool quotaExceeded,
                             uint64_t *targetChunkId, const ChunkMutationCheck &beforeMutation) {
	const auto plan = chunk_plan_truncate(currentChunkId, lockid, length, goal,
	                                      denyTruncatingParityParts, quotaExceeded);
	if (plan.targetChunkId != 0) { *targetChunkId = plan.targetChunkId; }
	const auto checked = beforeMutation ? beforeMutation(plan) : uint8_t{SAUNAFS_STATUS_OK};
	if (plan.status != SAUNAFS_STATUS_OK) { return plan.status; }
	if (checked != SAUNAFS_STATUS_OK) { return checked; }

	uint8_t operation = Chunk::NONE;
	assert(chunk_mutation_plan_current(plan));
	chunk_run_mutation_plan(plan, operation);
	return SAUNAFS_STATUS_OK;
}
#endif // ! METARESTORE

uint8_t chunk_apply_modification(uint32_t ts, uint64_t oldChunkId, uint32_t lockid, uint8_t goal,
		bool doIncreaseVersion, uint64_t *newChunkId) {
	Chunk *c;
	if (oldChunkId == 0) { // new chunk
		c = chunk_new(ChunksMetadata::getAndIncrementNextChunkId(), 1);
		chunk_add_file_int(c, goal);
	} else {
		Chunk *oc = chunk_find(oldChunkId);
		if (oc == NULL) {
		    safs::log_err("chunk_apply_modification: could not find old chunkid {}", oldChunkId);
			return SAUNAFS_ERROR_NOCHUNK;
		}
		if (oc->fileCount() == 0) { // refcount == 0
			safs_pretty_syslog(LOG_WARNING,
					"serious structure inconsistency: (chunkid:%016" PRIX64 ")", oldChunkId);
			return SAUNAFS_ERROR_CHUNKLOST; // ERROR_STRUCTURE
		} else if (oc->fileCount() == 1) { // refcount == 1
			c = oc;
			if (doIncreaseVersion) {
				c->version++;
			}
		} else {
			c = chunk_new(ChunksMetadata::getAndIncrementNextChunkId(), 1);
			chunk_delete_file_int(oc, goal);
			chunk_add_file_int(c, goal);
		}
	}
	c->lockedto = ts + LOCKTIMEOUT;
	c->lockid = lockid;
	chunk_update_checksum(c);
	emit_chunk_changed(c);
	*newChunkId = c->chunkid;
	return SAUNAFS_STATUS_OK;
}

#ifndef METARESTORE
ChunkRepairPlan chunk_plan_repair(uint64_t ochunkid, uint8_t correct_only) {
	Chunk *c;

	if (ochunkid == 0) { return {}; }

	c = chunk_find(ochunkid);
	if (c == NULL) {
		if (correct_only == 1) { return {}; }
		return {.action = ChunkRepairAction::kEraseReference};
	}
	if (c->isLocked()) { return {}; }

	// calculators will be sorted by decreasing keys, so highest version will be first.
	ChunkCopiesByVersion calculators;
	for (const auto &part : c->parts) {
		// ignore chunks which are being deleted
		if (part.state != ChunkPart::DEL) {
			ChunkCopiesCalculator &calculator = calculators[part.version];
			calculator.addPart(part.type, matocsserv_get_label(part.server()));
		}
	}
	return chunk_plan_repair_from_copies(calculators, c->version, correct_only);
}

ChunkRepairPlan chunk_plan_repair_from_copies(const ChunkCopiesByVersion &calculators,
                                              uint32_t currentVersion, uint8_t correctOnly) {
	uint32_t bestVersion = 0;
	// find best version which can be recovered
	// calculators are sorted by decreasing keys, so highest version will be first.
	for (const auto &[version, calculator] : calculators) {
		// calculator.isRecoveryPossible() won't work below, because target goal is empty.
		if (calculator.getFullCopiesCount() > 0) {
			bestVersion = version;
			break;
		}
	}
	// current version is readable
	if (bestVersion == currentVersion) { return {}; }
	// didn't find sensible chunk
	if (bestVersion == 0) {
		if (correctOnly == 1) { return {}; }
		return {.action = ChunkRepairAction::kEraseReference};
	}

	return {.action = ChunkRepairAction::kSetVersion, .version = bestVersion};
}

bool chunk_apply_repair_plan(uint8_t goal, uint64_t ochunkid, const ChunkRepairPlan &plan) {
	if (plan.action == ChunkRepairAction::kUnchanged) { return true; }

	Chunk *c = chunk_find(ochunkid);
	if (plan.action == ChunkRepairAction::kEraseReference) {
		return c == nullptr || chunk_delete_file_int(c, goal) == SAUNAFS_STATUS_OK;
	}
	if (c == nullptr || plan.version == 0) { return false; }

	c->version = plan.version;
	for (auto &part : c->parts) {
		if (part.state == ChunkPart::INVALID && part.version == plan.version) {
			part.state = ChunkPart::VALID;
		}
	}
	c->needVersionIncrease = 1;
	c->updateStats();
	chunk_update_checksum(c);
	emit_chunk_changed(c);
	return true;
}

int chunk_repair(uint8_t goal, uint64_t ochunkid, uint32_t *nversion, uint8_t correct_only) {
	*nversion = 0;
	const ChunkRepairPlan plan = chunk_plan_repair(ochunkid, correct_only);
	if (plan.action == ChunkRepairAction::kUnchanged) { return 0; }
	if (!chunk_apply_repair_plan(goal, ochunkid, plan)) { return 0; }
	*nversion = plan.version;
	return 1;
}
#endif

int chunk_set_version(uint64_t chunkid,uint32_t version) {
	Chunk *c;
	c = chunk_find(chunkid);
	if (c==NULL) {
		safs::log_err("chunk_set_version: could not find chunkid {}", chunkid);
		return SAUNAFS_ERROR_NOCHUNK;
	}
	c->version = version;
	chunk_update_checksum(c);
	emit_chunk_changed(c);
	return SAUNAFS_STATUS_OK;
}

int chunk_increase_version(uint64_t chunkid) {
	Chunk *c;
	c = chunk_find(chunkid);
	if (c==NULL) {
		safs::log_err("chunk_increase_version: could not find chunkid {}", chunkid);
		return SAUNAFS_ERROR_NOCHUNK;
	}
	c->version++;
	chunk_update_checksum(c);
	emit_chunk_changed(c);
	return SAUNAFS_STATUS_OK;
}

uint8_t chunk_set_next_chunkid(uint64_t nextChunkIdToBeSet) {
	if (nextChunkIdToBeSet >= ChunksMetadata::getNextChunkId()) {
		ChunksMetadata::setNextChunkId(nextChunkIdToBeSet);
		return SAUNAFS_STATUS_OK;
	}

	safs::log_warn(
	    "chunk_set_next_chunkid: failed to set next chunk id from {} to value {}. Ignoring.",
	    ChunksMetadata::getNextChunkId(), nextChunkIdToBeSet);

	return SAUNAFS_ERROR_MISMATCH;
}

uint64_t chunk_get_next_id() {
	return ChunksMetadata::getNextChunkId();
}

#ifndef METARESTORE

const ChunksReplicationState& chunk_get_replication_state() {
	return Chunk::allChunksReplicationState;
}

const ChunksAvailabilityState& chunk_get_availability_state() {
	return Chunk::allChunksAvailability;
}

struct ChunkLocation {
	ChunkLocation() : chunkType(slice_traits::standard::ChunkPartType()),
			chunkserver_version(0), distance(0), random(0) {
	}
	NetworkAddress address;
	ChunkPartType chunkType;
	uint32_t chunkserver_version;
	uint32_t distance;
	uint32_t random;
	MediaLabel label;
	bool operator<(const ChunkLocation& other) const {
		if (distance < other.distance) {
			return true;
		} else if (distance > other.distance) {
			return false;
		} else {
			return random < other.random;
		}
	}
};

/// Builds parts at @p version from the snapshot as TDVALID when marked and VALID otherwise.
/// Handles must name registered, connected chunkservers. Server and part type pairs are unique.
static int chunk_parts_from_snapshot(uint32_t version, const std::vector<ChunkPartLocation> &parts,
                                     const std::vector<ChunkGoalCounters::GoalCounter> &goals,
                                     ChunkGoalCounters &counters,
                                     compact_vector<ChunkPart> &replacement) {
	try {
		counters = ChunkGoalCounters(goals);
	} catch (const ChunkGoalCounters::InvalidOperation &) { return SAUNAFS_ERROR_EINVAL; }

	replacement.clear();
	for (const auto &part : parts) {
		if (part.server == nullptr || part.server->csid == 0 ||
		    part.server->csid >= csdbentry::kMaxIdCount || part.server->eptr == nullptr ||
		    csdb_find(part.server->csid) != part.server || !part.partType.isValid()) {
			return SAUNAFS_ERROR_EINVAL;
		}
		const auto duplicate =
		    std::any_of(replacement.begin(), replacement.end(), [&](const ChunkPart &existing) {
			    return existing.csid == part.server->csid && existing.type == part.partType;
		    });
		if (duplicate) { return SAUNAFS_ERROR_EINVAL; }
		const auto state = part.marked ? ChunkPart::TDVALID : ChunkPart::VALID;
		replacement.emplace_back(part.server->csid, state, version, part.partType);
	}
	return SAUNAFS_STATUS_OK;
}

int chunk_replace_part_locations(uint64_t chunkid, uint32_t version, uint32_t lockid,
                                 uint32_t lockedto, const std::vector<ChunkPartLocation> &parts,
                                 size_t maxParts,
                                 const std::vector<ChunkGoalCounters::GoalCounter> &goals,
                                 bool needVersionIncrease) {
	auto *chunk = chunk_find(chunkid);
	if (chunk == nullptr) { return SAUNAFS_ERROR_NOCHUNK; }

	// A KV backend's write start loads the stored parts here before chunk_plan_change sees the
	// chunk, so this refusal is the one its writer waiting on an ended grant's marks gets: ask too
	if (chunk->isLocked()) {
		chunk_request_release_of_unused_side_locks(chunk);
		return SAUNAFS_ERROR_LOCKED;
	}
	if (chunk->operation != Chunk::NONE) { return SAUNAFS_ERROR_CHUNKBUSY; }
	if (version == 0 || parts.size() > maxParts) { return SAUNAFS_ERROR_EINVAL; }

	ChunkGoalCounters counters;
	compact_vector<ChunkPart> replacement;
	const int status = chunk_parts_from_snapshot(version, parts, goals, counters, replacement);
	if (status != SAUNAFS_STATUS_OK) { return status; }

	chunk->parts = std::move(replacement);
	chunk->version = version;
	chunk->lockid = lockid;
	chunk->lockedto = lockedto;
	// Reloading cached parts is not a copy change; the caller knows from durable state.
	chunk->needVersionIncrease = needVersionIncrease ? 1 : 0;
	chunk->interrupted = 0;
	chunk->replaceGoalCounters(std::move(counters));
	chunk_update_checksum(chunk);
	return SAUNAFS_STATUS_OK;
}

/// Parts of an idle chunk stored at @p version on connected chunkservers, busy parts excluded.
/// @p includeInvalid admits copies Master marked stale, for a caller that adopts that version.
static int chunk_collect_parts_at_version(const Chunk &chunk, uint32_t version, bool includeInvalid,
                                          std::vector<ChunkPartLocation> &parts, size_t maxParts) {
	parts.clear();
	// A lock past its expiry no longer holds the chunk (Chunk::isLocked), so a repair can adopt
	// the parts a dead writer left
	if (chunk.lockedto >= eventloop_time() || chunk.operation != Chunk::NONE) {
		return SAUNAFS_ERROR_CHUNKBUSY;
	}
	for (const auto &part : chunk.parts) {
		const bool stored = includeInvalid ? part.state != ChunkPart::DEL : part.is_valid();
		if (!stored || part.is_busy() || part.version != version) { continue; }
		auto *server = csdb_find(part.csid);
		if (server == nullptr || server->eptr == nullptr) { continue; }
		if (parts.size() == maxParts) {
			parts.clear();
			return SAUNAFS_ERROR_EINVAL;
		}
		parts.push_back({server, part.type});
	}
	return SAUNAFS_STATUS_OK;
}

int chunk_get_publishable_parts(uint64_t chunkid, uint32_t &version,
                                std::vector<ChunkPartLocation> &parts, size_t maxParts) {
	parts.clear();
	version = 0;
	auto *chunk = chunk_find(chunkid);
	if (chunk == nullptr) { return SAUNAFS_ERROR_NOCHUNK; }
	const int status =
	    chunk_collect_parts_at_version(*chunk, chunk->version, false, parts, maxParts);
	if (status == SAUNAFS_STATUS_OK) { version = chunk->version; }
	return status;
}

int chunk_get_parts_at_version(uint64_t chunkid, uint32_t version,
                               std::vector<ChunkPartLocation> &parts, size_t maxParts) {
	parts.clear();
	auto *chunk = chunk_find(chunkid);
	if (chunk == nullptr) { return SAUNAFS_ERROR_NOCHUNK; }
	return chunk_collect_parts_at_version(*chunk, version, true, parts, maxParts);
}

int chunk_get_mutation_parts(uint64_t chunkid, uint32_t version,
                             std::vector<ChunkPartLocation> &parts, size_t maxParts) {
	parts.clear();
	auto *chunk = chunk_find(chunkid);
	if (chunk == nullptr) { return SAUNAFS_ERROR_NOCHUNK; }
	if (chunk->version != version) { return SAUNAFS_ERROR_CHUNKLOST; }

	// A busy valid part was sent this version; stale and disconnected destinations are no evidence.
	for (const auto &part : chunk->parts) {
		if (!part.is_valid() || part.version != version) { continue; }
		auto *server = csdb_find(part.csid);
		if (server == nullptr || server->eptr == nullptr) { continue; }
		if (parts.size() == maxParts) {
			parts.clear();
			return SAUNAFS_ERROR_EINVAL;
		}
		parts.push_back({server, part.type});
	}
	return SAUNAFS_STATUS_OK;
}

// TODO deduplicate
int chunk_getversionandlocations(uint64_t chunkid, uint32_t currentIp, uint32_t& version,
		uint32_t maxNumberOfChunkCopies, std::vector<ChunkTypeWithAddress>& serversList) {
	Chunk *c;
	uint8_t cnt;

	sassert(serversList.empty());
	c = chunk_find(chunkid);

	if (c == NULL) {
		safs::log_err("chunk_getversionandlocations: could not find chunkid {}", chunkid);
		return SAUNAFS_ERROR_NOCHUNK;
	}
	version = c->version;
	cnt = 0;
	std::vector<ChunkLocation> chunkLocation;
	ChunkLocation chunkserverLocation;
	for (const auto &part : c->parts) {
		if (part.is_valid()) {
			if (cnt < maxNumberOfChunkCopies && matocsserv_getlocation(part.server(),
					&(chunkserverLocation.address.ip),
					&(chunkserverLocation.address.port),
					&(chunkserverLocation.label)) == 0) {
				chunkserverLocation.chunkType = part.type;
				chunkserverLocation.chunkserver_version = matocsserv_get_version(part.server());
				chunkserverLocation.distance =
						topology_distance(chunkserverLocation.address.ip, currentIp);
						// in the future prepare more sophisticated distance function
				chunkserverLocation.random = rnd<uint32_t>();
				chunkLocation.push_back(chunkserverLocation);
				cnt++;
			}
		}
	}
	std::sort(chunkLocation.begin(), chunkLocation.end());
	for (uint32_t i = 0; i < chunkLocation.size(); ++i) {
		const ChunkLocation& loc = chunkLocation[i];
		serversList.emplace_back(loc.address, loc.chunkType, loc.chunkserver_version);
	}
	return SAUNAFS_STATUS_OK;
}

int chunk_getversionandlocations(uint64_t chunkid, uint32_t currentIp, uint32_t& version,
		uint32_t maxNumberOfChunkCopies, std::vector<ChunkPartWithAddressAndLabel>& serversList) {
	Chunk *c;
	uint8_t cnt;

	sassert(serversList.empty());
	c = chunk_find(chunkid);

	if (c == NULL) {
		safs::log_err("chunk_getversionandlocations (2?): could not find chunkid {}", chunkid);
		return SAUNAFS_ERROR_NOCHUNK;
	}
	version = c->version;
	cnt = 0;
	std::vector<ChunkLocation> chunkLocation;
	ChunkLocation chunkserverLocation;
	for (const auto &part : c->parts) {
		if (part.is_valid()) {
			if (cnt < maxNumberOfChunkCopies && matocsserv_getlocation(part.server(),
					&(chunkserverLocation.address.ip),
					&(chunkserverLocation.address.port),
					&(chunkserverLocation.label)) == 0) {
				chunkserverLocation.chunkType = part.type;
				chunkserverLocation.distance =
						topology_distance(chunkserverLocation.address.ip, currentIp);
						// in the future prepare more sophisticated distance function
				chunkserverLocation.random = rnd<uint32_t>();
				chunkLocation.push_back(chunkserverLocation);
				cnt++;
			}
		}
	}
	std::sort(chunkLocation.begin(), chunkLocation.end());
	for (uint32_t i = 0; i < chunkLocation.size(); ++i) {
		const ChunkLocation& loc = chunkLocation[i];
		serversList.emplace_back(loc.address, static_cast<std::string>(loc.label), loc.chunkType);
	}
	return SAUNAFS_STATUS_OK;
}

void chunk_server_has_chunk(matocsserventry *ptr, uint64_t chunkid, uint32_t versionWithTodelFlag, ChunkPartType chunkType) {
	Chunk *c;
	const uint32_t new_version = common::getChunkVersion(versionWithTodelFlag);
	const bool todel = common::getTodelFlag(versionWithTodelFlag);
	c = chunk_find(chunkid);
	if (c==NULL) {
		// chunkserver has nonexistent chunk, so create it for future deletion
		if (chunkid >= ChunksMetadata::getNextChunkId() &&
		    gChunkIdGenerator->isStrictlyMonotonic()) {
			gFSOperations->setNextChunkId(FsContext::getForMaster(eventloop_time()), chunkid + 1);
		}
		c = chunk_new(chunkid, new_version);
		c->lockedto = (uint32_t)eventloop_time()+UNUSED_DELETE_TIMEOUT;
		c->lockid = 0;
		chunk_update_checksum(c);
		emit_chunk_changed(c);
	}
	auto server_csid = matocsserv_get_csdb(ptr)->csid;
	for (auto &part : c->parts) {
		if (part.csid == server_csid && part.type == chunkType) {
			// This server already notified us about its copy.
			// We normally don't get repeated notifications about the same copy, but
			// they can arrive after chunkserver configuration reload (particularly,
			// when folders change their 'to delete' status) or due to bugs.
			// Let's try to handle them as well as we can.
			switch (part.state) {
			case ChunkPart::DEL:
				// We requested deletion, but the chunkserver 'has' this copy again.
				// Repeat deletion request.
				c->invalidateCopy(part);
				// fallthrough
			case ChunkPart::INVALID:
				// leave this copy alone
				return;
			default:
				break;
			}

			// Queued announcements and registration bulks may predate a version change,
			// including one triggered by an on-demand query. Preserve the known current
			// version and leave BUSY state for the operation's completion to clear.
			if (new_version < c->version && part.version == c->version && part.is_valid()) {
				// Refresh conflicting disk flags when possible. Without query support,
				// allow stale reports to set to-delete, but never clear it.
				if (part.is_todel() != todel &&
				    !matocsserv_refresh_chunk_disk_state(ptr, chunkid, chunkType) && todel) {
					part.mark_todel();
					c->updateStats();
				}
				return;
			}

			if (part.version != new_version) {
				safs_pretty_syslog(LOG_WARNING, "chunk %016" PRIX64 ": master data indicated "
						"version %08" PRIX32 ", chunkserver reports %08"
						PRIX32 "!!! Updating master data.", c->chunkid,
						part.version, new_version);
				part.version = new_version;
			}
			if (part.version != c->version) {
				c->markCopyAsHavingWrongVersion(part);
				return;
			}
			if (!part.is_todel() && todel) {
				part.mark_todel();
				c->updateStats();
			}
			if (part.is_todel() && !todel) {
				part.unmark_todel();
				c->updateStats();
			}
			return;
		}
	}
	const uint8_t state = (new_version == c->version) ? (todel ? ChunkPart::TDVALID : ChunkPart::VALID) : ChunkPart::INVALID;
	c->parts.push_back(ChunkPart(server_csid, state, new_version, chunkType));
	c->updateStats();
}

void chunk_damaged(matocsserventry *ptr, uint64_t chunkid, ChunkPartType chunk_type) {
	Chunk *c;
	c = chunk_find(chunkid);
	if (c == NULL) {
		safs::log_warn(
		    "Chunkserver has nonexistent chunk ({:016X}), creating it for future deletion",
		    chunkid);

		if (chunkid >= ChunksMetadata::getNextChunkId() &&
		    gChunkIdGenerator->isStrictlyMonotonic()) {
			// Ensure nextChunkId is always greater than any known id
			ChunksMetadata::setNextChunkId(chunkid + 1);
		}

		c = chunk_new(chunkid, 0);
	}
	auto server_csid = matocsserv_get_csdb(ptr)->csid;
	for (auto &part : c->parts) {
		if (part.csid == server_csid && part.type == chunk_type) {
			c->invalidateCopy(part);
			c->needVersionIncrease = 1;
			return;
		}
	}
	c->parts.push_back(ChunkPart(server_csid, ChunkPart::INVALID, 0, chunk_type));
	c->updateStats();
	c->needVersionIncrease = 1;
}

void chunk_lost(matocsserventry *ptr,uint64_t chunkid, ChunkPartType chunk_type) {
	Chunk *c = chunk_find(chunkid);
	if (c == nullptr) {
		return;
	}
	auto server_csid = matocsserv_get_csdb(ptr)->csid;
	auto it = std::remove_if(c->parts.begin(), c->parts.end(), [server_csid, chunk_type](const ChunkPart &part) {
		return part.csid == server_csid && part.type == chunk_type;
	});
	if (it != c->parts.end()) {
		c->parts.erase(it, c->parts.end());
		c->updateStats();
		c->needVersionIncrease = 1;
	}
}

void chunk_server_disconnected(matocsserventry */*ptr*/, const MediaLabel &label) {
	replicationDelayInfoForAll.serverDisconnected();
	if (label != MediaLabel::kWildcard) {
		replicationDelayInfoForLabel[label].serverDisconnected();
	}
	// If chunkserver disconnects, we can assure it was processed by zombie server loop
	// only if the loop was executed at least twice. Reset the scan position so the
	// next call starts from the beginning, ensuring both passes cover all chunks.
	gDisconnectedCounter = 2;
	gCurrentBucketInZombieLoop = 0;
	gCurrentChunkInZombieLoopIndex = 0;
	eventloop_make_next_poll_nonblocking();
	fs_cs_disconnected();
	chunk_invalidate_last_lookup();
}

void chunk_server_unlabelled_connected() {
	replicationDelayInfoForAll.serverConnected();
}

void chunk_server_label_changed(const MediaLabel &previousLabel, const MediaLabel &newLabel) {
	/*
	 * Only server with no label can be considered as newly connected
	 * and it was added to replicationDelayInfoForAll earlier
	 * in chunk_server_unlabelled_connected call.
	 */
	if (previousLabel == MediaLabel::kWildcard) {
		replicationDelayInfoForLabel[newLabel].serverConnected();
	}
}

static Chunk *getCurrentChunkInBucket(uint32_t currentBucket, size_t currentBucketIndex) {
	if (currentBucket >= kChunkHashSize) { return nullptr; }

	const auto &bucket = gChunksMetadata->chunkhash[currentBucket];
	if (currentBucketIndex >= bucket.size()) { return nullptr; }

	return bucket[currentBucketIndex];
}

/*
 * A function that is called in every main loop iteration, that cleans chunk structs
 */
void chunk_clean_zombie_servers_a_bit() {
	SignalLoopWatchdog watchdog;

	if (gDisconnectedCounter == 0) { return; }

	watchdog.start();

	while (gCurrentBucketInZombieLoop < kChunkHashSize) {
		const auto &bucket = gChunksMetadata->chunkhash[gCurrentBucketInZombieLoop];

		while (gCurrentChunkInZombieLoopIndex < bucket.size()) {
			chunk_handle_disconnected_copies(bucket[gCurrentChunkInZombieLoopIndex++]);

			if (watchdog.expired()) {
				eventloop_make_next_poll_nonblocking();
				return;
			}
		}

		++gCurrentBucketInZombieLoop;

		if (gCurrentBucketInZombieLoop < kChunkHashSize) { gCurrentChunkInZombieLoopIndex = 0; }
	}

	--gDisconnectedCounter;
	gCurrentBucketInZombieLoop = 0;
	gCurrentChunkInZombieLoopIndex = 0;

	eventloop_make_next_poll_nonblocking();
}

void chunk_got_delete_status(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType, uint8_t /*status*/) {
	Chunk *c = chunk_find(chunkId);
	if (c==NULL) {
		return ;
	}
	auto server_csid = matocsserv_get_csdb(ptr)->csid;
	auto it = std::remove_if(c->parts.begin(), c->parts.end(), [server_csid, chunkType](const ChunkPart& part) {
		if (part.csid == server_csid && part.type == chunkType) {
			if (part.state != ChunkPart::DEL) {
				safs_pretty_syslog(LOG_WARNING, "got unexpected delete status");
			}
			return true;
		}
		return false;
	});
	if (it != c->parts.end()) {
		c->parts.erase(it, c->parts.end());
		c->updateStats();
	}
}

void chunk_got_replicate_status(matocsserventry *ptr, uint64_t chunkId, uint32_t chunkVersion,
		ChunkPartType chunkType, uint8_t status) {
	Chunk *c = chunk_find(chunkId);
	if (c == NULL || status != 0) {
		return;
	}

	auto server_csid = matocsserv_get_csdb(ptr)->csid;
	for (auto &part : c->parts) {
		if (part.type == chunkType && part.csid == server_csid) {
			safs_pretty_syslog(LOG_WARNING,
					"got replication status from server which had had that chunk before (chunk:%016"
					PRIX64 "_%08" PRIX32 ")", chunkId, chunkVersion);
			if (part.state == ChunkPart::VALID && chunkVersion != c->version) {
				part.version = chunkVersion;
				c->markCopyAsHavingWrongVersion(part);
			}
			return;
		}
	}
	const uint8_t state = (c->isLocked() || chunkVersion != c->version) ? ChunkPart::INVALID : ChunkPart::VALID;
	c->parts.push_back(ChunkPart(server_csid, state, chunkVersion, chunkType));
	c->updateStats();
}

void chunk_operation_status(Chunk *c, ChunkPartType chunkType, uint8_t status,
                            matocsserventry *ptr) {
	bool any_copy_busy = false;
	auto server_csid = matocsserv_get_csdb(ptr)->csid;
	for (auto &part : c->parts) {
		if (part.csid == server_csid && part.type == chunkType) {
			if (status != SAUNAFS_STATUS_OK) {
				c->interrupted = 1;  // increase version after finish, just in case
				c->invalidateCopy(part);
			} else {
				if (part.is_busy()) { part.unmark_busy(); }
			}
		}

		any_copy_busy |= part.is_busy();
	}

	if (!any_copy_busy) {
		if (c->isWritable()) {
			if (c->interrupted) {
				chunk_emergency_increase_version(c);
			} else {
				matoclserv_chunk_status(c->chunkid, SAUNAFS_STATUS_OK);
				c->operation = Chunk::NONE;
				c->needVersionIncrease = 0;
				if (gChunkOperations) { gChunkOperations->operationSettled(c->chunkid); }
			}
		} else {
			chunk_finalize_failed_operation(c);
		}
	}
}

/// @brief Handles the end of a chunk write operation.
/// This function is called when a chunkserver reports the status of a write operation on a chunk
/// part. It checks the status and updates the chunk's state accordingly. If the write operation was
/// not successful, it marks the corresponding copy as invalid and sets the interrupted flag on the
/// chunk. The status sent by the chunkserver is expected to be the one not told to the clients.
/// @param chunk The chunk that was written.
/// @param chunkType The type of the chunk part.
/// @param status The status of the write operation.
/// @param ptr The server entry associated with the operation.
void chunk_write_end_status(Chunk *chunk, ChunkPartType chunkType, uint8_t status,
                            matocsserventry *ptr) {
	bool anyCopyBeingWritten = false;
	auto server_csid = matocsserv_get_csdb(ptr)->csid;
	for (auto &part : chunk->parts) {
		if (part.csid == server_csid && part.type == chunkType) {
			if (status != SAUNAFS_STATUS_OK) {
				chunk->interrupted = 1;  // increase version after finish, just in case
				chunk->invalidateCopy(part);
			} else {
				if (part.is_being_written()) { part.unmark_being_written(); }
			}
		}

		anyCopyBeingWritten |= part.is_being_written();
	}

	if (!anyCopyBeingWritten && chunk->interrupted) {
		if (chunk->isWritable()) {
			chunk_emergency_increase_version(chunk);
		} else {
			// If chunk is not writable, we probably have a lost chunk here
			safs::log_warn("{}: chunk {} is not writable. Lost chunk?", __func__, chunk->chunkid);
		}
	}

	if (!anyCopyBeingWritten && !chunk->isLocked()) {
		// If the chunk is not locked anymore, we can try to send notices about the operation
		// status to clients waiting for the lock release.
		matoclserv_notify_unlock_list(chunk->chunkid);
	}
}

void chunk_got_create_status(matocsserventry *ptr,uint64_t chunkId, ChunkPartType chunkType, uint8_t status) {
	Chunk *c;
	c = chunk_find(chunkId);
	if (c==NULL) {
		return ;
	}
	chunk_operation_status(c, chunkType, status, ptr);
}

void chunk_got_duplicate_status(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType, uint8_t status) {
	Chunk *c;
	c = chunk_find(chunkId);
	if (c==NULL) {
		return ;
	}
	chunk_operation_status(c, chunkType, status, ptr);
}

/// @brief Handles the status of a chunk lock operation.
/// @param ptr The server entry associated with the operation.
/// @param chunkId The ID of the chunk.
/// @param chunkType The type of the chunk part.
/// @param status The status of the chunk lock operation.
void chunk_got_chunklock_status(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType,
                                uint8_t status) {
	Chunk *chunk;
	chunk = chunk_find(chunkId);
	if (chunk == nullptr) { return; }

	chunk_operation_status(chunk, chunkType, status, ptr);
}

/// @brief Handles the status of a chunk write end operation.
/// @param ptr The server entry associated with the operation.
/// @param chunkId The ID of the chunk.
/// @param chunkType The type of the chunk part.
/// @param status The status of the chunk write end operation.
void chunk_got_writeend_status(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType,
                               uint8_t status) {
	Chunk *chunk;
	chunk = chunk_find(chunkId);
	if (chunk == nullptr) { return; }

	chunk_write_end_status(chunk, chunkType, status, ptr);
}

void chunk_got_unused_lock_release(matocsserventry *ptr, uint64_t chunkId, uint32_t chunkVersion,
                                   ChunkPartType chunkType, uint32_t lockId, uint8_t result) {
	// Only an answer about the current grant, in the state its request was sent in (the client's
	// lock ended, no lock command waits), counts: anything else is about a grant or a version that
	// is gone, or about a part whose mark already cleared or was set again since
	Chunk *chunk = chunk_find(chunkId);
	if (chunk == nullptr || chunk->lockid != lockId || chunk->version != chunkVersion ||
	    chunk->lockedto != 0 || chunk->operation != Chunk::NONE) {
		return;
	}
	const auto serverId = matocsserv_get_csdb(ptr)->csid;
	auto part = std::find_if(chunk->parts.begin(), chunk->parts.end(), [&](const ChunkPart &held) {
		return held.csid == serverId && held.type == chunkType && held.is_being_written();
	});
	if (part == chunk->parts.end()) { return; }

	switch (static_cast<UnusedChunkLockRelease>(result)) {
	case UnusedChunkLockRelease::kReleased:
	case UnusedChunkLockRelease::kAbsent:
		// No session holds the lock: the write ended for this part, as an OK write end notice
		// says, and through the same backend call
		gChunkOperations->gotWriteEndStatus(ptr, chunkId, chunkType, SAUNAFS_STATUS_OK);
		break;
	case UnusedChunkLockRelease::kOtherOwner:
		// Another metadata server's write holds the part: only this server's mark goes, and the
		// shared chunk records decide the next write; a version increase this server owes still
		// starts once no part is marked
		chunk_write_end_status(chunk, chunkType, SAUNAFS_STATUS_OK, ptr);
		break;
	case UnusedChunkLockRelease::kBusy:
	default:
		// A session holds the lock: its own write end clears the mark
		break;
	}
}

void chunk_got_setversion_status(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType, uint8_t status) {
	Chunk *c;
	c = chunk_find(chunkId);
	if (c==NULL) {
		return ;
	}
	chunk_operation_status(c, chunkType, status, ptr);
}

void chunk_got_truncate_status(matocsserventry *ptr, uint64_t chunkid, ChunkPartType chunkType, uint8_t status) {
	Chunk *c;
	c = chunk_find(chunkid);
	if (c==NULL) {
		return ;
	}
	chunk_operation_status(c, chunkType, status, ptr);
}

void chunk_got_duptrunc_status(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType, uint8_t status) {
	Chunk *c;
	c = chunk_find(chunkId);
	if (c==NULL) {
		return ;
	}
	chunk_operation_status(c, chunkType, status, ptr);
}

/* ----------------------- */
/* JOBS (DELETE/REPLICATE) */
/* ----------------------- */

uint32_t get_chunk_info_serialized_size() {
	// Some fields are multiplied by 2 because they are stored in both 'done' and 'not done' states.
	// See `chunk_store_info` function for details.
	constexpr uint32_t kInfoSize =
	    sizeof(chunksinfo_loopstart) + sizeof(chunksinfo_loopend) +
	    (2 * sizeof(job_info::del_invalid)) + (2 * sizeof(job_info::del_unused)) +
	    (2 * sizeof(job_info::del_diskclean)) + (2 * sizeof(job_info::del_overgoal)) +
	    (2 * sizeof(job_info::copy_undergoal)) + sizeof(loop_info::copy_rebalance);

	return kInfoSize;
}

void chunk_store_info(uint8_t *buff) {
	put32bit(&buff,chunksinfo_loopstart);
	put32bit(&buff,chunksinfo_loopend);
	put32bit(&buff,chunksinfo.done.del_invalid);
	put32bit(&buff,chunksinfo.notdone.del_invalid);
	put32bit(&buff,chunksinfo.done.del_unused);
	put32bit(&buff,chunksinfo.notdone.del_unused);
	put32bit(&buff,chunksinfo.done.del_diskclean);
	put32bit(&buff,chunksinfo.notdone.del_diskclean);
	put32bit(&buff,chunksinfo.done.del_overgoal);
	put32bit(&buff,chunksinfo.notdone.del_overgoal);
	put32bit(&buff,chunksinfo.done.copy_undergoal);
	put32bit(&buff,chunksinfo.notdone.copy_undergoal);
	put32bit(&buff,chunksinfo.copy_rebalance);
}

//jobs state: jobshpos

class ChunkWorker : public coroutine {
public:
	ChunkWorker();
	/// A worker whose commands go to @p sink instead of the chunkservers, for planning on a
	/// snapshot chunk a backend supplied.
	explicit ChunkWorker(const ChunkMaintenanceSink *sink) : ChunkWorker() { commandSink_ = sink; }
	void doEveryLoopTasks();
	void doEverySecondTasks();
	void doChunkJobs(Chunk *c, uint16_t serverCount);
	/// Plans repair for one chunk whose location query was answered. Returns false if none was.
	bool planAnsweredRepair(uint16_t serverCount);
	void mainLoop();
	/// The sweep of one bucket to its end, outside the loop's pacing; see chunk_test_sweep_bucket.
	void sweepBucket(uint32_t bucket);

private:
	using ServersWithUsage = std::vector<ServerWithUsage>;

	struct MainLoopStack {
		uint32_t current_bucket;
		size_t current_bucket_index;
		uint16_t usable_server_count;
		uint32_t chunks_done_count;
		uint32_t buckets_done_count;
		std::size_t endangered_to_serve;
		std::size_t repair_answers_to_serve;
		Chunk *node;
		ActiveLoopWatchdog work_limit;
		ActiveLoopWatchdog watchdog;
	};

	bool deleteUnusedChunks();

	uint32_t getMinChunkserverVersion(Chunk *c, ChunkPartType type);
	bool tryReplication(Chunk *c, ChunkPartType type, matocsserventry *destinationServer);
	/// Offers a delete to the sink before it is sent; without a sink every delete is approved,
	/// which is Master's behaviour.
	bool approveDelete(Chunk *chunk, const ChunkPart &part, uint32_t version);

	void deleteInvalidChunkParts(Chunk *c);
	void deleteAllChunkParts(Chunk *c);
	bool replicateChunkPart(Chunk *c, Goal::Slice::Type slice_type, int slice_part,
	                        ChunkCopiesCalculator &calc, const IpCounter &ip_counter,
	                        RegisteringReplicationDestinations registering);

	/// Decides whether repair may plan now while chunkserver inventories are incomplete,
	/// and which registering chunkservers may receive copies. A nullopt result means wait.
	std::optional<RegisteringReplicationDestinations> admitRepair(
	    Chunk *chunk, const ChunkCopiesCalculator &calculator);

	bool removeUnneededChunkPart(Chunk *c, Goal::Slice::Type slice_type, int slice_part,
	                             ChunkCopiesCalculator& calc, const IpCounter &ip_counter);
	bool rebalanceChunkParts(Chunk *c, ChunkCopiesCalculator &calc, bool only_todel,
	                         const IpCounter &ip_counter, bool completeInventoriesOnly = false);
	bool rebalanceChunkPartsWithSameIp(Chunk *c, ChunkCopiesCalculator &calc, const IpCounter &ip_counter);
	void updateSortedServers();

	loop_info inforec_;
	uint32_t deleteNotDone_;
	uint32_t deleteDone_;
	uint32_t prevToDeleteCount_;
	uint32_t deleteLoopCount_;

	/// All chunkservers sorted by disk usage.
	ServersWithUsage sortedServers_;

	/// For each label, all servers with this label sorted by disk usage.
	std::map<MediaLabel, ServersWithUsage> labeledSortedServers_;

	MainLoopStack stack_;
	/// Idle chunks dropped from the table since the pass began, for a backend that forgets them.
	uint32_t forgottenInPass_ = 0;
	/// Null for the master's own worker; set only by chunk_run_maintenance.
	const ChunkMaintenanceSink *commandSink_ = nullptr;
};

ChunkWorker::ChunkWorker()
		: deleteNotDone_(0),
		  deleteDone_(0),
		  prevToDeleteCount_(0),
		  deleteLoopCount_(0) {
	memset(&inforec_,0,sizeof(loop_info));
	stack_.current_bucket = 0;
	stack_.current_bucket_index = 0;
}

void ChunkWorker::doEveryLoopTasks() {
	deleteLoopCount_++;
	if (deleteLoopCount_ >= 16) {
		uint32_t toDeleteCount = deleteDone_ + deleteNotDone_;
		deleteLoopCount_ = 0;
		if ((deleteNotDone_ > deleteDone_) && (toDeleteCount > prevToDeleteCount_)) {
			TmpMaxDelFrac *= 1.5;
			if (TmpMaxDelFrac>MaxDelHardLimit) {
				safs_pretty_syslog(LOG_NOTICE,"DEL_LIMIT hard limit (%" PRIu32 " per server) reached",MaxDelHardLimit);
				TmpMaxDelFrac=MaxDelHardLimit;
			}
			TmpMaxDel = TmpMaxDelFrac;
			safs_pretty_syslog(LOG_NOTICE,"DEL_LIMIT temporary increased to: %" PRIu32 " per server",TmpMaxDel);
		}
		if ((toDeleteCount < prevToDeleteCount_) && (TmpMaxDelFrac > MaxDelSoftLimit)) {
			TmpMaxDelFrac /= 1.5;
			if (TmpMaxDelFrac<MaxDelSoftLimit) {
				safs_pretty_syslog(LOG_NOTICE,"DEL_LIMIT back to soft limit (%" PRIu32 " per server)",MaxDelSoftLimit);
				TmpMaxDelFrac = MaxDelSoftLimit;
			}
			TmpMaxDel = TmpMaxDelFrac;
			safs_pretty_syslog(LOG_NOTICE,"DEL_LIMIT decreased back to: %" PRIu32 " per server",TmpMaxDel);
		}
		prevToDeleteCount_ = toDeleteCount;
		deleteNotDone_ = 0;
		deleteDone_ = 0;
	}
	chunksinfo = inforec_;
	memset(&inforec_,0,sizeof(inforec_));
	chunksinfo_loopstart = chunksinfo_loopend;
	chunksinfo_loopend = eventloop_time();
}

void ChunkWorker::updateSortedServers() {
	sortedServers_ = matocsserv_getservers_sorted();
	labeledSortedServers_.clear();
	for (const ServerWithUsage& sw : sortedServers_) {
		labeledSortedServers_[sw.label].push_back(sw);
	}
}

void ChunkWorker::doEverySecondTasks() {
	updateSortedServers();
}

static bool chunkPresentOnServer(Chunk *c, matocsserventry *server) {
	auto server_csid = matocsserv_get_csdb(server)->csid;
	return std::any_of(c->parts.begin(), c->parts.end(), [server_csid](const ChunkPart &part) {
		return part.csid == server_csid;
	});
}

static bool chunkPresentOnServer(Chunk *c, Goal::Slice::Type slice_type, matocsserventry *server) {
	auto server_csid = matocsserv_get_csdb(server)->csid;
	return std::any_of(c->parts.begin(), c->parts.end(), [server_csid, slice_type](const ChunkPart &part) {
		return part.csid == server_csid && part.type.getSliceType() == slice_type;
	});
}

uint32_t ChunkWorker::getMinChunkserverVersion(Chunk */*c*/, ChunkPartType /*type*/) {
	return kFirstECVersion;
}

bool ChunkWorker::tryReplication(Chunk *c, ChunkPartType part_to_recover,
				matocsserventry *destination_server) {
	// A cached rebalance candidate may now be marked for disconnection.
	if (matocsserv_is_killed(destination_server)) { return false; }

	// TODO(msulikowski) Prefer VALID over TDVALID copies.
	std::vector<matocsserventry *> standard_servers;
	std::vector<matocsserventry *> all_servers;
	std::vector<ChunkPartType> all_parts;
	ChunkCopiesCalculator calc(c->getGoal());

	// Implies matocsserv_get_version(destination_server) >= kFirstECVersion
	assert(matocsserv_get_version(destination_server) >=
	       getMinChunkserverVersion(c, part_to_recover));

	for (const auto &part : c->parts) {
		if (!part.is_valid() || part.is_busy() || matocsserv_replication_read_counter(part.server()) >= MaxReadRepl) {
			continue;
		}

		if (slice_traits::isStandard(part.type)) {
			standard_servers.push_back(part.server());
		}

		all_servers.push_back(part.server());
		all_parts.push_back(part.type);
		calc.addPart(part.type, matocsserv_get_label(part.server()));
	}

	calc.evalRedundancyLevel();
	if (!calc.isRecoveryPossible()) {
		return false;
	}

	if (commandSink_ != nullptr) {
		ChunkMaintenanceCommand command{ChunkMaintenanceKind::kReplicate,
		                                c->chunkid,
		                                c->version,
		                                {matocsserv_get_csdb(destination_server), part_to_recover},
		                                {}};
		for (size_t index = 0; index < all_servers.size(); ++index) {
			command.sources.push_back({matocsserv_get_csdb(all_servers[index]), all_parts[index]});
		}
		if (!(*commandSink_)(command)) { return false; }
	} else {
		matocsserv_send_sau_replicatechunk(destination_server, c->chunkid, c->version,
		                                   part_to_recover, all_servers, all_parts);
	}
	stats_replications++;
	metrics::Counter::increment(metrics::Counter::Master::CHUNK_REPLICATE);
	c->needVersionIncrease = 1;
	return true;
}

bool ChunkWorker::approveDelete(Chunk *chunk, const ChunkPart &part, uint32_t version) {
	return commandSink_ == nullptr || (*commandSink_)({ChunkMaintenanceKind::kDelete,
	                                                   chunk->chunkid,
	                                                   version,
	                                                   {csdb_find(part.csid), part.type},
	                                                   {}});
}

void ChunkWorker::deleteInvalidChunkParts(Chunk *c) {
	for (auto &part : c->parts) {
		if (matocsserv_deletion_counter(part.server()) < TmpMaxDel) {
			if (!part.is_valid()) {
				if (!approveDelete(c, part, 0)) { continue; }
				if (part.state == ChunkPart::DEL) {
					safs_pretty_syslog(LOG_WARNING,
					       "chunk hasn't been deleted since previous loop - "
					       "retry");
				}
				part.state = ChunkPart::DEL;
				stats_deletions++;
				metrics::Counter::increment(metrics::Counter::Master::CHUNK_DELETE);
				if (commandSink_ == nullptr) {
					matocsserv_send_deletechunk(part.server(), c->chunkid, 0, part.type);
				}
				inforec_.done.del_invalid++;
				deleteDone_++;
			}
		} else {
			if (part.state == ChunkPart::INVALID) {
				inforec_.notdone.del_invalid++;
				deleteNotDone_++;
			}
		}
	}
}

void ChunkWorker::deleteAllChunkParts(Chunk *c) {
	for (auto &part : c->parts) {
		if (matocsserv_deletion_counter(part.server()) < TmpMaxDel) {
			if (part.is_valid() && !part.is_busy()) {
				if (!approveDelete(c, part, c->version)) { continue; }
				c->deleteCopy(part);
				c->needVersionIncrease = 1;
				stats_deletions++;
				metrics::Counter::increment(metrics::Counter::Master::CHUNK_DELETE);
				if (commandSink_ == nullptr) {
					matocsserv_send_deletechunk(part.server(), c->chunkid, c->version, part.type);
				}
				inforec_.done.del_unused++;
				deleteDone_++;
			}
		} else {
			if (part.state == ChunkPart::VALID || part.state == ChunkPart::TDVALID) {
				inforec_.notdone.del_unused++;
				deleteNotDone_++;
			}
		}
	}
}

bool ChunkWorker::replicateChunkPart(Chunk *c, Goal::Slice::Type slice_type, int slice_part,
                                     ChunkCopiesCalculator &calc, const IpCounter &ip_counter,
                                     RegisteringReplicationDestinations registering) {
	std::vector<matocsserventry *> servers;
	int skipped_replications = 0, valid_parts_count = 0, expected_copies = 0;
	bool tried_to_replicate = false;
	Goal::Slice::Labels replicate_labels;

	replicate_labels = calc.getLabelsToRecover(slice_type, slice_part);

	if (calc.getAvailable().find(slice_type) != calc.getAvailable().end()) {
		valid_parts_count =
		        Goal::Slice::countLabels(calc.getAvailable()[slice_type][slice_part]);
	}

	expected_copies = Goal::Slice::countLabels(calc.getTarget()[slice_type][slice_part]);

	uint32_t min_chunkserver_version = getMinChunkserverVersion(c, ChunkPartType(slice_type, slice_part));

	for (const auto &label_and_count : replicate_labels) {
		tried_to_replicate = true;

		if (jobsnorepbefore >= eventloop_time()) {
			break;
		}

		if (label_and_count.first == MediaLabel::kWildcard) {
			if (!replicationDelayInfoForAll.replicationAllowed(
			            label_and_count.second)) {
				continue;
			}
		} else if (!replicationDelayInfoForLabel[label_and_count.first].replicationAllowed(
		                   label_and_count.second)) {
			skipped_replications += label_and_count.second;
			continue;
		}

		// Get a list of possible destination servers
		int total_matching, returned_matching, temporarily_unavailable;
		matocsserv_getservers_lessrepl(label_and_count.first, min_chunkserver_version, MaxWriteRepl,
		                               ip_counter, servers, total_matching, returned_matching,
		                               temporarily_unavailable, registering);

		// Find a destination server for replication -- the first one without a copy of 'c'
		matocsserventry *destination = nullptr;
		matocsserventry *backup_destination = nullptr;
		for (const auto &server : servers) {
			if (!chunkPresentOnServer(c, server)) {
				destination = server;
				break;
			}
			if (backup_destination == nullptr && !chunkPresentOnServer(c, slice_type, server)) {
				backup_destination = server;
			}
		}

		// If destination was not found, use a backup one, i.e. server where
		// there is a copy of this chunk, but from different slice.
		// Do it only if there are no available chunkservers in the system,
		// not if they merely reached their replication limit.
		if (destination == nullptr && temporarily_unavailable == 0) {
			// there are no servers which are expected to be available soon,
			// so backup server must be used
			destination = backup_destination;
		}

		if (destination == nullptr) {
			// there is no server suitable for replication to be written to
			break;
		}

		if (!(label_and_count.first == MediaLabel::kWildcard ||
		      matocsserv_get_label(destination) == label_and_count.first)) {
			// found server doesn't match requested label
			if (total_matching > returned_matching) {
				// There is a server which matches the current label, but it has
				// exceeded the
				// replication limit. In this case we won't try to use servers with
				// non-matching
				// labels as our destination -- we will wait for that server to be
				// ready.
				skipped_replications += label_and_count.second;
				continue;
			}
			if (!RebalancingBetweenLabels && !c->isEndangered()
			    && calc.isSafeEnoughToWrite(gRedundancyLevel)) {
				// Chunk is not endangered, so we should prevent label spilling.
				// Only endangered chunks will be replicated across labels.
				skipped_replications += label_and_count.second;
				continue;
			}
			if (valid_parts_count + skipped_replications >= expected_copies) {
				// Don't create copies on non-matching servers if there already are
				// enough replicas.
				continue;
			}
		}

		if (tryReplication(c, ChunkPartType(slice_type, slice_part), destination)) {
			inforec_.done.copy_undergoal++;
			return true;
		} else {
			// There is no server suitable for replication to be read from
			skipped_replications += label_and_count.second;
			break;  // there's no need to analyze other labels if there's no free source
			        // server
		}
	}
	if (tried_to_replicate) {
		inforec_.notdone.copy_undergoal++;
		// Enqueue chunk again only if it was taken directly from endangered chunks queue
		// to avoid repetitions. If it was taken from chunk hashmap, inEndangeredQueue bit
		// would be still up.
		if (gEndangeredChunksServingLimit > 0 && Chunk::endangeredChunks.size() < gEndangeredChunksMaxCapacity
			&& !c->inEndangeredQueue && calc.getState() == ChunksAvailabilityState::kEndangered) {
			c->inEndangeredQueue = 1;
			Chunk::endangeredChunks.push_back(c);
		}
	}

	return false;
}

bool ChunkWorker::removeUnneededChunkPart(Chunk *c, Goal::Slice::Type slice_type, int slice_part,
					ChunkCopiesCalculator &calc, const IpCounter &ip_counter) {
	Goal::Slice::Labels remove_pool = calc.getRemovePool(slice_type, slice_part);
	if (remove_pool.empty()) {
		return false;
	}

	ChunkPart *candidate = nullptr;
	bool candidate_todel = false;
	int candidate_occurrence = 0;
	double candidate_usage = std::numeric_limits<double>::lowest();

	for (auto &part : c->parts) {
		if (!part.is_valid() || part.type != ChunkPartType(slice_type, slice_part)) {
			continue;
		}
		if (matocsserv_deletion_counter(part.server()) >= TmpMaxDel) {
			continue;
		}

		MediaLabel server_label = matocsserv_get_label(part.server());
		if (remove_pool.find(server_label) == remove_pool.end()) {
			continue;
		}

		bool is_todel = part.is_todel();
		double usage = matocsserv_get_usage(part.server());
		int occurrence = ip_counter.empty() ? 1 : ip_counter.at(matocsserv_get_servip(part.server()));

		if (std::make_tuple(is_todel, occurrence, usage) >
		      std::make_tuple(candidate_todel, candidate_occurrence, candidate_usage)) {
			candidate = &part;
			candidate_usage = usage;
			candidate_todel = is_todel;
			candidate_occurrence = occurrence;
		}
	}

	if (candidate &&
	    calc.canRemovePart(slice_type, slice_part, matocsserv_get_label(candidate->server()))) {
		if (!approveDelete(c, *candidate, 0)) { return false; }
		c->deleteCopy(*candidate);
		c->needVersionIncrease = 1;
		stats_deletions++;
		metrics::Counter::increment(metrics::Counter::Master::CHUNK_DELETE);
		if (commandSink_ == nullptr) {
			matocsserv_send_deletechunk(candidate->server(), c->chunkid, 0, candidate->type);
		}

		int overgoal_copies = calc.countPartsToMove(slice_type, slice_part).second;

		inforec_.done.del_overgoal++;
		deleteDone_++;
		inforec_.notdone.del_overgoal += overgoal_copies - 1;
		deleteNotDone_ += overgoal_copies - 1;

		return true;
	}

	return false;
}

bool ChunkWorker::rebalanceChunkParts(Chunk *c, ChunkCopiesCalculator &calc, bool only_todel,
                                      const IpCounter &ip_counter, bool completeInventoriesOnly) {
	if(!only_todel) {
		double min_usage = sortedServers_.front().disk_usage;
		double max_usage = sortedServers_.back().disk_usage;
		if ((max_usage - min_usage) <= gAcceptableDifference) {
			return false;
		}
	}

	// Avoid same part types landing in the same chunkservers by randomizing...
	size_t partsSize = c->parts.size();
	std::vector<int> part_indices(partsSize);
	std::iota(part_indices.begin(), part_indices.end(), 0);
	std::shuffle(part_indices.begin(), part_indices.end(), kRandomEngine);

	// Consider each copy to be moved to a server with disk usage much less than actual.
	// There are at least two servers with a disk usage difference grater than
	// gAcceptableDifference, so it's worth checking.
	for (size_t i = 0; i < partsSize; ++i) {
		const auto &part = c->parts[part_indices[i]];
		if (!part.is_valid()) {
			continue;
		}

		if(only_todel && !part.is_todel()) {
			continue;
		}

		auto current_ip = matocsserv_get_servip(part.server());
		auto it = ip_counter.find(current_ip);
		auto current_ip_count = it != ip_counter.end() ? it->second : 0;

		MediaLabel current_copy_label = matocsserv_get_label(part.server());
		double current_copy_disk_usage = matocsserv_get_usage(part.server());
		// Look for a server that has disk usage much less than currentCopyDiskUsage.
		// If such a server exists consider creating a new copy of this chunk there.
		// First, choose all possible candidates for the destination server: we consider
		// only
		// servers with the same label is rebalancing between labels if turned off or the
		// goal
		// requires our copy to exist on a server labeled 'currentCopyLabel'.
		bool multi_label_rebalance =
		        RebalancingBetweenLabels &&
		        (current_copy_label == MediaLabel::kWildcard ||
		         calc.canMovePartToDifferentLabel(part.type.getSliceType(),
		                                          part.type.getSlicePart(),
		                                          current_copy_label));

		uint32_t min_chunkserver_version = getMinChunkserverVersion(c, part.type);

		const ServersWithUsage &sorted_servers =
		        multi_label_rebalance ? sortedServers_
		                              : labeledSortedServers_[current_copy_label];

		for (const auto &empty_server : sorted_servers) {
			if (matocsserv_is_killed(empty_server.server)) { continue; }
			// An unfinished inventory may hide another part of this chunk on the destination.
			if (completeInventoriesOnly && !matocsserv_inventory_complete(empty_server.server)) {
				continue;
			}

			if (!only_todel && gAvoidSameIpChunkservers) {
				auto empty_server_ip = matocsserv_get_servip(empty_server.server);
				auto it = ip_counter.find(empty_server_ip);
				auto empty_server_ip_count = it != ip_counter.end() ? it->second : 0;
				if (empty_server_ip != current_ip && empty_server_ip_count >= current_ip_count) {
					continue;
				}
			}

			if (!only_todel && empty_server.disk_usage >
			    current_copy_disk_usage - gAcceptableDifference) {
				break;  // No more suitable destination servers (next servers have
				        // higher usage)
			}
			if (matocsserv_get_version(empty_server.server) < min_chunkserver_version) {
				continue;
			}
			if (chunkPresentOnServer(c, part.type.getSliceType(), empty_server.server)) {
				continue;  // A copy is already here
			}
			if (matocsserv_replication_write_counter(empty_server.server) >= MaxWriteRepl) {
				continue;  // We can't create a new copy here
			}
			if (tryReplication(c, part.type, empty_server.server)) {
				inforec_.copy_rebalance++;
				return true;
			}
		}
	}

	return false;
}

bool ChunkWorker::rebalanceChunkPartsWithSameIp(Chunk *c, ChunkCopiesCalculator &calc, const IpCounter &ip_counter) {
	if (!gAvoidSameIpChunkservers) {
		return false;
	}

	for (const auto &part : c->parts) {
		if (!part.is_valid()) {
			continue;
		}

		auto current_ip = matocsserv_get_servip(part.server());
		auto it = ip_counter.find(current_ip);
		auto current_ip_count = it != ip_counter.end() ? it->second : 0;

		MediaLabel current_copy_label = matocsserv_get_label(part.server());

		bool multi_label_rebalance =
		        RebalancingBetweenLabels &&
		        (current_copy_label == MediaLabel::kWildcard ||
		         calc.canMovePartToDifferentLabel(part.type.getSliceType(),
		                                          part.type.getSlicePart(),
		                                          current_copy_label));

		uint32_t min_chunkserver_version = getMinChunkserverVersion(c, part.type);

		const ServersWithUsage &sorted_servers =
		        multi_label_rebalance ? sortedServers_
		                              : labeledSortedServers_[current_copy_label];

		ServersWithUsage sorted_by_ip_count;
		sorted_by_ip_count.resize(sorted_servers.size());
		counting_sort_copy(sorted_servers.begin(), sorted_servers.end(), sorted_by_ip_count.begin(),
			           [&ip_counter](const ServerWithUsage& elem) {
			                  auto ip = matocsserv_get_servip(elem.server);
			                  auto it = ip_counter.find(ip);
			                  return it != ip_counter.end() ? it->second : 0;
			           });

		for (const auto &empty_server : sorted_by_ip_count) {
			if (matocsserv_is_killed(empty_server.server)) { continue; }

			auto empty_server_ip = matocsserv_get_servip(empty_server.server);
			auto it = ip_counter.find(empty_server_ip);
			auto empty_server_ip_count = it != ip_counter.end() ? it->second : 0;
			if (empty_server_ip_count >= (current_ip_count - 1)) {
				break;
			}

			if (matocsserv_get_version(empty_server.server) < min_chunkserver_version) {
				continue;
			}
			if (chunkPresentOnServer(c, part.type.getSliceType(), empty_server.server)) {
				continue;  // A copy is already here
			}
			if (matocsserv_replication_write_counter(empty_server.server) >= MaxWriteRepl) {
				continue;  // We can't create a new copy here
			}
			if (tryReplication(c, part.type, empty_server.server)) {
				inforec_.copy_rebalance++;
				return true;
			}
		}
	}

	return false;
}

std::optional<RegisteringReplicationDestinations> ChunkWorker::admitRepair(
    Chunk *chunk, const ChunkCopiesCalculator &calculator) {
	// Clients keep most of the query limit. Repair uses a quarter of it, and at least one query.
	const uint32_t queryLimit = matocsserv_get_on_demand_chunk_query_limit();
	auto normalizedQueryLimit = std::max<uint32_t>(1, queryLimit / kRepairDiscoveryQueryShare);
	auto limit = queryLimit == 0 ? 0 : normalizedQueryLimit;
	gRepairDiscovery.setLimit(limit);

	const auto admission = gRepairDiscovery.admit(
	    chunk->chunkid, matocsserv_get_chunk_query_connection_generation(),
	    [](uint64_t chunkId) { return matocsserv_query_chunk_location(chunkId, true); });

	switch (admission) {
	case ChunkRepairDiscovery::Admission::kWait:
		return std::nullopt;
	case ChunkRepairDiscovery::Admission::kBusy:
		// A chunk one failure from loss does not wait for a query slot: this visit may repair
		// it onto completed chunkservers only, as when no query can start. Other chunks wait
		// for a later visit.
		if (calculator.getState() == ChunksAvailabilityState::kEndangered) {
			return RegisteringReplicationDestinations::kExcluded;
		}
		return std::nullopt;
	case ChunkRepairDiscovery::Admission::kConfirmed:
		// The answer added any unreported parts, so a peer without one is a safe destination.
		return RegisteringReplicationDestinations::kQueryableOnly;
	case ChunkRepairDiscovery::Admission::kUnconfirmed:
		return RegisteringReplicationDestinations::kExcluded;
	}

	return RegisteringReplicationDestinations::kExcluded;
}

bool ChunkWorker::planAnsweredRepair(uint16_t serverCount) {
	const auto chunkId = gRepairDiscovery.takeReady();
	if (!chunkId) { return false; }
	if (Chunk *chunk = chunk_find(*chunkId)) { doChunkJobs(chunk, serverCount); }
	// Planning may stop before using the answer. A later repair asks again.
	gRepairDiscovery.discardAnswer(*chunkId);
	return true;
}

void ChunkWorker::doChunkJobs(Chunk *c, uint16_t serverCount) {
	// step 0. Update chunk's statistics
	// Useful e.g. if definitions of goals did change.
	chunk_handle_disconnected_copies(c);
	c->updateStats();

	// Repair and reclaim skip a locked chunk, and no writer may come to ask: the pass asks
	chunk_request_release_of_unused_side_locks(c);

	// Skip maintenance planning and commands after completing required bookkeeping.
	if (!gChunkMaintenanceEnabled || (commandSink_ == nullptr && gChunkOperations &&
	                                  gChunkOperations->usesExternalMaintenance())) {
		return;
	}

	if (serverCount == 0) {
		return;
	}

	int invalid_parts = 0;
	ChunkCopiesCalculator calc(c->getGoal());

	// Chunk is in degenerate state if it has more than 1 part
	// on the same chunkserver (i.e. 1 std and 1 xor)
	// TODO(sarna): this flat_set should be removed after
	// 'slists' are rewritten to use sensible data structures
	bool degenerate = false;
	flat_set<matocsserventry *, small_vector<matocsserventry *, 64>> servers;

	// step 1. calculate number of valid and invalid copies
	for (const auto &part : c->parts) {
		if (part.is_valid()) {
			calc.addPart(part.type, matocsserv_get_label(part.server()));
			if (!degenerate) {
				degenerate = servers.count(part.server()) > 0;
				servers.insert(part.server());
			}
		} else {
			++invalid_parts;
		}
	}
	chunk_optimize_copies(calc);

	// step 1a. count number of chunk parts on servers with the same ip
	IpCounter ip_occurrence;
	if (gAvoidSameIpChunkservers) {
		for (auto &part : c->parts) {
			if (part.is_valid()) {
				++ip_occurrence[matocsserv_get_servip(part.server())];
			}
		}
	}

	// step 2. check number of copies
	if (c->isLost() && invalid_parts > 0 && c->fileCount() > 0) {
		safs_pretty_syslog(LOG_WARNING, "chunk %016" PRIx64 " has not enough valid parts (%d)"
		                   " consider repairing it manually", c->chunkid, invalid_parts);
		for (const auto &part : c->parts) {
			if (!part.is_valid()) {
				safs_pretty_syslog(LOG_NOTICE, "chunk %016" PRIx64 "_%08x - invalid part on (%s - ver:%08x)",
				c->chunkid, c->version, matocsserv_getstrip(part.server()), part.version);
			}
		}
		return;
	}

	// step 3. delete invalid parts
	deleteInvalidChunkParts(c);

	// step 4. return if chunk is during some operation
	if (c->operation != Chunk::NONE || (c->isLocked())) {
		return;
	}

	// step 5. check busy count
	for (const auto &part : c->parts) {
		if (part.is_busy()) {
			safs_pretty_syslog(LOG_WARNING, "chunk %016" PRIX64 " has unexpected BUSY copies",
			       c->chunkid);
			return;
		}
	}

	// step 6. delete unused chunk
	if (c->fileCount() == 0) {
		deleteAllChunkParts(c);
		return;
	}

	if (c->isLost()) {
		return;
	}

	// step 7. check if chunk needs any replication
	auto registering = RegisteringReplicationDestinations::kAllowed;
	const bool inventoriesIncomplete =
	    commandSink_ == nullptr && matocsserv_has_incomplete_chunk_registration();

	if (inventoriesIncomplete) {
		registering = RegisteringReplicationDestinations::kExcluded;
		if (calc.countPartsToRecover() > 0 && jobsnorepbefore < eventloop_time()) {
			auto admitted = admitRepair(c, calc);
			if (!admitted) { return; }
			registering = *admitted;
		}
	}

	for (const auto &slice : calc.getTarget()) {
		for (int i = 0; i < slice.size(); ++i) {
			if (replicateChunkPart(c, slice.getType(), i, calc, ip_occurrence, registering)) {
				return;
			}
		}
	}

	// Do not remove any parts if more than 1 part resides on 1 chunkserver
	if (degenerate && calc.countPartsToRecover() > 0) {
		return;
	}

	// step 8. if chunk has too many copies then delete some of them
	for (const auto &slice : calc.getAvailable()) {
		for (int i = 0; i < slice.size(); ++i) {
			std::pair<int, int> operations = calc.countPartsToMove(slice.getType(), i);
			if (operations.first > 0 || operations.second == 0) {
				// do not remove elements if some are missing
				continue;
			}

			if (removeUnneededChunkPart(c, slice.getType(), i, calc, ip_occurrence)) {
				return;
			}
		}
	}

	// step 9. If chunk has parts marked as "to delete" then move them to other servers
	// A disk marked for removal may be failing, so its parts keep moving during registration.
	if (rebalanceChunkParts(c, calc, true, ip_occurrence, inventoriesIncomplete)) { return; }

	// Balancing can wait for complete inventories.
	if (inventoriesIncomplete) { return; }

	if (chunksinfo.notdone.copy_undergoal > 0 && chunksinfo.done.copy_undergoal > 0) {
		return;
	}

	// step 10. Move chunk parts residing on chunkservers with the same ip.
	if (rebalanceChunkPartsWithSameIp(c, calc, ip_occurrence)) {
		return;
	}

	// step 11. if there is too big difference between chunkservers then make copy of chunk from
	// a server with a high disk usage on a server with low disk usage
	if (rebalanceChunkParts(c, calc, false, ip_occurrence)) {
		return;
	}
}

bool ChunkWorker::deleteUnusedChunks() {
	// A backend whose records hold the chunks also lets the idle ones leave the table.
	const bool forgetsIdle = gChunkOperations && gChunkOperations->forgetsIdleChunks();
	while (stack_.node != nullptr) {
		chunk_handle_disconnected_copies(stack_.node);
		auto &bucket = gChunksMetadata->chunkhash[stack_.current_bucket];
		const bool unused = stack_.node->fileCount() == 0 && stack_.node->parts.empty();
		const bool forgotten = !unused && forgetsIdle && chunk_is_idle(stack_.node) &&
		                       !gChunkOperations->holdsChunk(stack_.node->chunkid);
		if (unused || forgotten) {
			assert(stack_.current_bucket_index < bucket.size());
			assert(bucket[stack_.current_bucket_index] == stack_.node);

			if (stack_.current_bucket == gCurrentBucketInZombieLoop &&
			    stack_.current_bucket_index < gCurrentChunkInZombieLoopIndex) {
				--gCurrentChunkInZombieLoopIndex;
			}

			Chunk *toDelete = bucket[stack_.current_bucket_index];
			bucket.erase(bucket.begin() + static_cast<std::ptrdiff_t>(stack_.current_bucket_index));
			if (unused) {
				chunk_delete(toDelete);
			} else {
				chunk_forget(toDelete);
				++forgottenInPass_;
			}

			stack_.node =
			    getCurrentChunkInBucket(stack_.current_bucket, stack_.current_bucket_index);
		} else {
			++stack_.current_bucket_index;
			stack_.node =
			    getCurrentChunkInBucket(stack_.current_bucket, stack_.current_bucket_index);
		}

		if (stack_.watchdog.expired()) {
			return false;
		}
	}

	return true;
}

void ChunkWorker::sweepBucket(uint32_t bucket) {
	stack_.current_bucket = bucket;
	stack_.current_bucket_index = 0;
	stack_.node = getCurrentChunkInBucket(bucket, 0);
	stack_.watchdog.start();
	while (!deleteUnusedChunks()) { stack_.watchdog.start(); }
}

void ChunkWorker::mainLoop() {
	Chunk *c;

	auto updateSortedServersIfNeeded = [&]() {
		if (matocsserv_sorted_servers_need_refresh()) {
			updateSortedServers();
			matocsserv_sorted_servers_refresh_done();
		}
	};

	reenter(this) {
		stack_.work_limit.setMaxDuration(std::chrono::milliseconds(ChunksLoopTimeout));
		stack_.work_limit.start();
		stack_.watchdog.start();
		stack_.chunks_done_count = 0;
		stack_.buckets_done_count = 0;

		if (starttime + gOperationsDelayInit > eventloop_time()) {
			return;
		}

		double min_usage, max_usage;
		matocsserv_usagedifference(&min_usage, &max_usage, &stack_.usable_server_count,
		                           nullptr);

		if (min_usage > max_usage) {
			return;
		}

		doEverySecondTasks();

		if (jobsnorepbefore < eventloop_time()) {
			stack_.endangered_to_serve = gEndangeredChunksServingLimit;
			while (stack_.endangered_to_serve > 0 && !Chunk::endangeredChunks.empty()) {
				c = Chunk::endangeredChunks.front();
				Chunk::endangeredChunks.pop_front();
				// If queued chunk is obsolete (e.g. was freed while in queue),
				// do not proceed with chunk jobs.
				if (c->inEndangeredQueue == 1) {
					c->inEndangeredQueue = 0;
					doChunkJobs(c, stack_.usable_server_count);
				}
				--stack_.endangered_to_serve;

				if (stack_.watchdog.expired()) {
					yield;
					stack_.watchdog.start();
					updateSortedServersIfNeeded();
				}
			}

			// Plan repair promptly for chunks whose location query has just been answered.
			stack_.repair_answers_to_serve = kRepairDiscoveryServingLimit;
			while (stack_.repair_answers_to_serve > 0 &&
			       planAnsweredRepair(stack_.usable_server_count)) {
				--stack_.repair_answers_to_serve;

				if (stack_.watchdog.expired()) {
					yield;
					stack_.watchdog.start();
					updateSortedServersIfNeeded();
				}
			}
		}

		while (stack_.buckets_done_count < HashSteps &&
		       stack_.chunks_done_count < HashCPS) {
			if (stack_.current_bucket == 0) {
				if (gChunkOperations && gChunkOperations->forgetsIdleChunks()) {
					// One line per pass, at info level only when the pass dropped chunks.
					static constexpr const char *kForgotLine =
					    "chunk table: forgot {} idle chunks in the last pass, {} in memory";
					if (forgottenInPass_ != 0) {
						safs::log_info(kForgotLine, forgottenInPass_, Chunk::count);
					} else {
						safs::log_debug(kForgotLine, forgottenInPass_, Chunk::count);
					}
					forgottenInPass_ = 0;
				}
				doEveryLoopTasks();
			}

			if (stack_.watchdog.expired()) {
				yield;
				stack_.watchdog.start();
			}

			// delete unused chunks
			stack_.current_bucket_index = 0;
			stack_.node =
			    getCurrentChunkInBucket(stack_.current_bucket, stack_.current_bucket_index);
			while (!deleteUnusedChunks()) {
				yield;
				stack_.watchdog.start();
			}

			// regenerate usable_server_count
			matocsserv_usagedifference(nullptr, nullptr, &stack_.usable_server_count,
			                           nullptr);
			updateSortedServersIfNeeded();

			stack_.current_bucket_index = 0;
			stack_.node =
			    getCurrentChunkInBucket(stack_.current_bucket, stack_.current_bucket_index);
			while (stack_.node) {
				doChunkJobs(stack_.node, stack_.usable_server_count);
				++stack_.chunks_done_count;
				++stack_.current_bucket_index;
				stack_.node =
				    getCurrentChunkInBucket(stack_.current_bucket, stack_.current_bucket_index);

				if (stack_.watchdog.expired()) {
					yield;
					stack_.watchdog.start();
					matocsserv_usagedifference(nullptr, nullptr,
					                           &stack_.usable_server_count,
					                           nullptr);
					updateSortedServersIfNeeded();
				}
			}

			stack_.current_bucket +=
			        123;  // if HASHSIZE is any power of 2 then any odd number is
			              // good here
			stack_.current_bucket %= kChunkHashSize;
			++stack_.buckets_done_count;

			if (stack_.work_limit.expired()) {
				break;
			}
		}
	}
}

static std::unique_ptr<ChunkWorker> gChunkWorker;

int chunk_run_maintenance(uint64_t chunkid, uint32_t version,
                          const std::vector<ChunkPartLocation> &parts,
                          const std::vector<ChunkGoalCounters::GoalCounter> &goals,
                          const ChunkMaintenanceSink &sink) {
	if (chunkid == 0 || version == 0 || parts.size() > UINT8_MAX || !sink) {
		return SAUNAFS_ERROR_EINVAL;
	}
	if (auto *cached = chunk_find(chunkid)) {
		if (cached->isLocked()) { return SAUNAFS_ERROR_LOCKED; }
		if (cached->operation != Chunk::NONE) { return SAUNAFS_ERROR_CHUNKBUSY; }
	}

	// Validate the snapshot before anything is built from it.
	ChunkGoalCounters counters;
	compact_vector<ChunkPart> replacement;
	const int status = chunk_parts_from_snapshot(version, parts, goals, counters, replacement);
	if (status != SAUNAFS_STATUS_OK) { return status; }

	// Detached state must never enter a pointer queue or outlive this synchronous planner call;
	// a set inEndangeredQueue flag keeps the planner from enqueuing the snapshot.
	struct Snapshot {
		Chunk chunk;
		Snapshot() {
			chunk.clear();
			chunk.inEndangeredQueue = 1;
		}
		~Snapshot() { chunk.freeStats(); }
	} snapshot;
	snapshot.chunk.chunkid = chunkid;
	snapshot.chunk.version = version;
	snapshot.chunk.parts = std::move(replacement);
	snapshot.chunk.replaceGoalCounters(std::move(counters));

	// Plan with a throwaway worker so the master's own worker keeps its loop state.
	ChunkWorker worker(&sink);
	worker.doEverySecondTasks();
	uint16_t serverCount = 0;
	matocsserv_usagedifference(nullptr, nullptr, &serverCount, nullptr);
	worker.doChunkJobs(&snapshot.chunk, serverCount);
	return SAUNAFS_STATUS_OK;
}

bool chunk_server_holds_valid_part(uint64_t chunkid, matocsserventry *server) {
	Chunk *c = chunk_find(chunkid);
	if (c == nullptr || server == nullptr) { return false; }
	return std::any_of(c->parts.begin(), c->parts.end(), [&](const ChunkPart &part) {
		return part.server() == server && part.is_valid() && part.version == c->version;
	});
}

bool chunk_server_holds_valid_part(uint64_t chunkid, matocsserventry *server,
                                   ChunkPartType partType) {
	Chunk *c = chunk_find(chunkid);
	if (c == nullptr || server == nullptr) { return false; }
	return std::any_of(c->parts.begin(), c->parts.end(), [&](const ChunkPart &part) {
		return part.server() == server && part.type == partType && part.is_valid() &&
		       part.version == c->version;
	});
}

size_t chunk_reclaim_unreferenced(size_t budget, const std::function<bool(uint64_t)> &hasRecord,
                                  const std::function<bool(matocsserventry *)> &mayDelete) {
	// Resumes where the previous call stopped, inside a bucket too, so a small budget still
	// covers the whole table and one long bucket cannot exceed it.
	static uint32_t bucket = 0;
	static size_t indexInBucket = 0;
	size_t visited = 0;
	for (uint32_t step = 0; step < static_cast<uint32_t>(kChunkHashSize) && visited < budget;
	     ++step) {
		const auto &chunks = gChunksMetadata->chunkhash[bucket];
		while (indexInBucket < chunks.size()) {
			if (visited == budget) { return visited; }
			Chunk *c = chunks[indexInBucket++];
			++visited;
			if (c->fileCount() != 0 || c->isLocked() || c->operation != Chunk::NONE) { continue; }
			if (hasRecord(c->chunkid)) { continue; }

			for (auto &part : c->parts) {
				if (!part.is_valid() || part.is_busy() || part.server() == nullptr) { continue; }
				if (mayDelete && !mayDelete(part.server())) { continue; }
				matocsserv_send_deletechunk(part.server(), c->chunkid, c->version, part.type);
				c->deleteCopy(part);
			}
		}
		bucket = (bucket + 1) & kChunkHashMask;
		indexInBucket = 0;
	}
	return visited;
}

uint32_t chunk_maintenance_ticks_per_pass() {
	return HashSteps == 0 ? 1 : (static_cast<uint32_t>(kChunkHashSize) + HashSteps - 1) / HashSteps;
}

uint32_t chunk_maintenance_tick_budget_ms() { return ChunksLoopTimeout; }

bool chunk_operations_delay_passed() {
	return starttime + gOperationsDelayInit <= eventloop_time();
}

uint32_t chunk_loop_pass_time() { return gChunksLoopPassTime; }

uint32_t chunk_loop_period_ms() { return ChunksLoopPeriod; }

bool chunk_maintenance_enabled() { return gChunkMaintenanceEnabled; }

void chunk_optimize_copies(ChunkCopiesCalculator &calculator) {
	calculator.optimize(gUseLinearAssignmentOptimizer, &gLinearAssignmentCache);
}

void chunk_set_maintenance_enabled(bool enabled) { gChunkMaintenanceEnabled = enabled; }

void chunk_test_sweep_bucket(uint64_t chunkid) {
	ChunkWorker worker;
	worker.sweepBucket(chunkHashPos(chunkid));
}

void chunk_test_plan_jobs(uint64_t chunkid, uint16_t serverCount) {
	ChunkWorker worker;
	worker.doEverySecondTasks();
	if (Chunk *c = chunk_find(chunkid)) { worker.doChunkJobs(c, serverCount); }
}

std::size_t chunk_test_plan_answered_repairs(uint16_t serverCount) {
	ChunkWorker worker;
	worker.doEverySecondTasks();
	std::size_t planned = 0;
	while (worker.planAnsweredRepair(serverCount)) { ++planned; }
	return planned;
}

void chunk_jobs_main(void) {
	if (gChunkMaintenanceEnabled && starttime + gOperationsDelayInit <= eventloop_time() &&
	    gChunkOperations && gChunkOperations->usesExternalMaintenance()) {
		gChunkOperations->maintenanceTick();
	}
	if (gChunkWorker->is_complete()) {
		gChunkWorker->reset();
	}
}

void chunk_jobs_process_bit(void) {
	if (gChunkMaintenanceEnabled && gChunkOperations &&
	    gChunkOperations->usesExternalMaintenance() && gChunkOperations->maintenanceStep()) {
		// A record-paged maintainer works in slices between polls, as the worker below yields.
		eventloop_make_next_poll_nonblocking();
	}
	if (!gChunkWorker->is_complete()) {
		gChunkWorker->mainLoop();
		if (!gChunkWorker->is_complete()) {
			eventloop_make_next_poll_nonblocking();
		}
	}
}

#endif

[[maybe_unused]] constexpr uint32_t kSerializedChunkSizeNoLockId = 16;
constexpr uint32_t kSerializedChunkSizeWithLockId = 20;
#define CHUNKCNT 1000

#ifdef METARESTORE

void chunk_dump(void) {
	uint32_t i;

	for (i = 0; i < kChunkHashSize; i++) {
		for (Chunk *chunk : gChunksMetadata->chunkhash[i]) {
			printf("*|i:%016" PRIX64 "|v:%08" PRIX32 "|g:%" PRIu8 "|t:%10" PRIu32 "\n",
			       chunk->chunkid, chunk->version, chunk->highestIdGoal(), chunk->lockedto);
		}
	}
}

#endif

void chunk_add_from_initial_metadata_load(uint64_t chunkId, uint32_t chunkVersion,
                                          uint32_t lockedTo, uint32_t lockId) {
	Chunk *chunk = chunk_new(chunkId, chunkVersion);
	chunk->lockedto = lockedTo;
	chunk->lockid = lockId;
}

bool chunksLoadFromFile(MetadataLoader::Options options) {
	const uint8_t *ptr = options.metadataFile->seek(options.offset);
	uint64_t nextChunkId = get64bit(&ptr);
	if (!ChunksMetadata::setNextChunkId(nextChunkId)) {
		safs::log_warn(
		    "Failed to set next chunk ID from metadata file, stored value: {} is less than current: {}",
		    nextChunkId, ChunksMetadata::getNextChunkId());
	}
	options.offset = options.metadataFile->offset(ptr);

	while (true) {
		uint64_t chunkId = get64bit(&ptr);
		uint32_t version;
		get32bit(&ptr, version);
		uint32_t lockedTo;
		get32bit(&ptr, lockedTo);
		uint32_t lockId = 0;
		if (options.loadLockIds) {
			get32bit(&ptr, lockId);
		}
		if (chunkId > 0) {
			Chunk * chunk = chunk_new(chunkId, version);
			chunk->lockedto = lockedTo;
			chunk->lockid = lockId;
			continue;
		}
		options.offset = options.metadataFile->offset(ptr);
		return (version == 0 && lockedTo == 0);
	}
}

void chunk_store(FILE *fd) {
	passert(gChunksMetadata);
	uint8_t hdr[8];
	uint8_t storebuff[kSerializedChunkSizeWithLockId * CHUNKCNT];
	uint8_t *ptr;
	uint32_t i, j;
	// chunkdata
	uint64_t chunkid;
	uint32_t version;
	uint32_t lockedto, lockid;
	ptr = hdr;
	put64bit(&ptr, ChunksMetadata::getNextChunkId());
	if (fwrite(hdr,1,8,fd)!=(size_t)8) {
		return;
	}
	j=0;
	ptr = storebuff;
	for (i=0 ; i<kChunkHashSize ; i++) {
		for (Chunk *c : gChunksMetadata->chunkhash[i]) {
#ifndef METARESTORE
			chunk_handle_disconnected_copies(c);
#endif
			chunkid = c->chunkid;
			put64bit(&ptr,chunkid);
			version = c->version;
			put32bit(&ptr,version);
			lockedto = c->lockedto;
			lockid = c->lockid;
			put32bit(&ptr,lockedto);
			put32bit(&ptr,lockid);
			j++;
			if (j==CHUNKCNT) {
				size_t writtenBlockSize = kSerializedChunkSizeWithLockId * CHUNKCNT;
				if (fwrite(storebuff, 1, writtenBlockSize, fd) != writtenBlockSize) {
					return;
				}
				j=0;
				ptr = storebuff;
			}
		}
	}
	memset(ptr, 0, kSerializedChunkSizeWithLockId);
	j++;
	size_t writtenBlockSize = kSerializedChunkSizeWithLockId * j;
	if (fwrite(storebuff, 1, writtenBlockSize, fd) != writtenBlockSize) {
		return;
	}
}

void chunk_unload(void) {
	delete gChunksMetadata;
	gChunksMetadata = nullptr;
#ifndef METARESTORE
	gRepairDiscovery.clear();
#endif
}

void chunk_newfs(void) {
#ifndef METARESTORE
	Chunk::count = 0;
#endif
	ChunksMetadata::setNextChunkId(1);
}

#ifndef METARESTORE
void chunk_repair_discovery_resolved(uint64_t chunkId, bool complete) {
	gRepairDiscovery.resolved(chunkId, complete);
}

void chunk_become_master() {
	gRepairDiscovery.clear();
	starttime = eventloop_time();
	jobsnorepbefore = starttime + gOperationsDelayInit;
	if (!gChunkMaintenanceEnabled) {
		safs::log_info("background chunk maintenance commands disabled by config");
	}
	gChunkWorker = std::unique_ptr<ChunkWorker>(new ChunkWorker());
	gChunkLoopEventHandle = eventloop_timeregister_ms(ChunksLoopPeriod, chunk_jobs_main);
	eventloop_eachloopregister(chunk_jobs_process_bit);
	return;
}

void chunk_reload(void) {
	uint32_t repl;
	uint32_t looptime;

	// Set deprecated values first and override them if newer definition is found
	gOperationsDelayInit = cfg_getuint32("REPLICATIONS_DELAY_INIT", 300);
	gOperationsDelayDisconnect = cfg_getuint32("REPLICATIONS_DELAY_DISCONNECT", 3600);
	gOperationsDelayInit = cfg_getuint32("OPERATIONS_DELAY_INIT", gOperationsDelayInit);
	gOperationsDelayDisconnect = cfg_getuint32("OPERATIONS_DELAY_DISCONNECT", gOperationsDelayDisconnect);
	gAvoidSameIpChunkservers = cfg_getuint32("AVOID_SAME_IP_CHUNKSERVERS", 0);
	gRedundancyLevel = cfg_getuint32("REDUNDANCY_LEVEL", 0);
	gUseLinearAssignmentOptimizer = cfg_getuint32("USE_LINEAR_ASSIGNMENT_OPTIMIZER", 1);
	gUseChunkserverSideChunkLock = cfg_getuint32("USE_CHUNKSERVER_SIDE_CHUNK_LOCK", 0);

	uint32_t disableChunksDel = cfg_getuint32("DISABLE_CHUNKS_DEL", 0);
	if (disableChunksDel) {
		MaxDelSoftLimit = MaxDelHardLimit = 0;
	} else {
		uint32_t oldMaxDelSoftLimit = MaxDelSoftLimit;
		uint32_t oldMaxDelHardLimit = MaxDelHardLimit;

		MaxDelSoftLimit = cfg_getuint32("CHUNKS_SOFT_DEL_LIMIT",10);
		if (cfg_isdefined("CHUNKS_HARD_DEL_LIMIT")) {
			MaxDelHardLimit = cfg_getuint32("CHUNKS_HARD_DEL_LIMIT",25);
			if (MaxDelHardLimit<MaxDelSoftLimit) {
				MaxDelSoftLimit = MaxDelHardLimit;
				safs_pretty_syslog(LOG_WARNING,"CHUNKS_SOFT_DEL_LIMIT is greater than CHUNKS_HARD_DEL_LIMIT - using CHUNKS_HARD_DEL_LIMIT for both");
			}
		} else {
			MaxDelHardLimit = 3 * MaxDelSoftLimit;
		}
		if (MaxDelSoftLimit==0) {
			MaxDelSoftLimit = oldMaxDelSoftLimit;
			MaxDelHardLimit = oldMaxDelHardLimit;
		}
	}
	if (TmpMaxDelFrac<MaxDelSoftLimit) {
		TmpMaxDelFrac = MaxDelSoftLimit;
	}
	if (TmpMaxDelFrac>MaxDelHardLimit) {
		TmpMaxDelFrac = MaxDelHardLimit;
	}
	if (TmpMaxDel<MaxDelSoftLimit) {
		TmpMaxDel = MaxDelSoftLimit;
	}
	if (TmpMaxDel>MaxDelHardLimit) {
		TmpMaxDel = MaxDelHardLimit;
	}

	repl = cfg_getuint32("CHUNKS_WRITE_REP_LIMIT", 2);
	if (repl > 0) {
		MaxWriteRepl = repl;
	}

	repl = cfg_getuint32("CHUNKS_READ_REP_LIMIT", 10);
	if (repl > 0) {
		MaxReadRepl = repl;
	}

	ChunksLoopPeriod = cfg_get_minmaxvalue<uint32_t>("CHUNKS_LOOP_PERIOD", 1000, MINCHUNKSLOOPPERIOD, MAXCHUNKSLOOPPERIOD);
	if (gChunkLoopEventHandle) {
		eventloop_timechange_ms(gChunkLoopEventHandle, ChunksLoopPeriod);
	}

	repl = cfg_get_minmaxvalue<uint32_t>("CHUNKS_LOOP_MAX_CPU", 60, MINCHUNKSLOOPCPU, MAXCHUNKSLOOPCPU);
	ChunksLoopTimeout = repl * ChunksLoopPeriod / 100;

	if (cfg_isdefined("CHUNKS_LOOP_TIME")) {
		looptime = cfg_get_minmaxvalue<uint32_t>("CHUNKS_LOOP_TIME", 300, MINLOOPTIME, MAXLOOPTIME);
		uint64_t scaled_looptime = std::max((uint64_t)1000 * looptime / ChunksLoopPeriod, (uint64_t)1);
		HashSteps = 1 + ((kChunkHashSize) / scaled_looptime);
		HashCPS   = 0xFFFFFFFF;
	} else {
		looptime = cfg_get_minmaxvalue<uint32_t>("CHUNKS_LOOP_MIN_TIME", 300, MINLOOPTIME, MAXLOOPTIME);
		HashCPS = cfg_get_minmaxvalue<uint32_t>("CHUNKS_LOOP_MAX_CPS", 100000, MINCPS, MAXCPS);
		uint64_t scaled_looptime = std::max((uint64_t)1000 * looptime / ChunksLoopPeriod, (uint64_t)1);
		HashSteps = 1 + ((kChunkHashSize) / scaled_looptime);
		HashCPS   = (uint64_t)ChunksLoopPeriod * HashCPS / 1000;
	}
	gChunksLoopPassTime = looptime;
	double endangeredChunksPriority = cfg_ranged_get("ENDANGERED_CHUNKS_PRIORITY", 0.0, 0.0, 1.0);
	gEndangeredChunksServingLimit = HashSteps * endangeredChunksPriority;
	gEndangeredChunksMaxCapacity = cfg_get("ENDANGERED_CHUNKS_MAX_CAPACITY", static_cast<uint64_t>(1024*1024UL));
	gAcceptableDifference = cfg_ranged_get("ACCEPTABLE_DIFFERENCE",0.1, 0.001, 10.0);
	RebalancingBetweenLabels = cfg_getuint32("CHUNKS_REBALANCING_BETWEEN_LABELS", 0) == 1;
}
#endif

int chunk_strinit(void) {
	gChunksMetadata = new ChunksMetadata;

#ifndef METARESTORE
	Chunk::count = 0;
	for (int i = 0; i < CHUNK_MATRIX_SIZE; ++i) {
		for (int j = 0; j < CHUNK_MATRIX_SIZE; ++j) {
			Chunk::allFullChunkCopies[i][j] = 0;
		}
	}
	Chunk::allChunksAvailability = ChunksAvailabilityState();
	Chunk::allChunksReplicationState = ChunksReplicationState();

	uint32_t disableChunksDel = cfg_getuint32("DISABLE_CHUNKS_DEL", 0);
	gOperationsDelayInit = cfg_getuint32("REPLICATIONS_DELAY_INIT", 300);
	gOperationsDelayDisconnect = cfg_getuint32("REPLICATIONS_DELAY_DISCONNECT", 3600);
	gOperationsDelayInit = cfg_getuint32("OPERATIONS_DELAY_INIT", gOperationsDelayInit);
	gOperationsDelayDisconnect = cfg_getuint32("OPERATIONS_DELAY_DISCONNECT", gOperationsDelayDisconnect);
	gAvoidSameIpChunkservers = cfg_getuint32("AVOID_SAME_IP_CHUNKSERVERS", 0);
	gRedundancyLevel = cfg_getuint32("REDUNDANCY_LEVEL", 0);
	gUseLinearAssignmentOptimizer = cfg_getuint32("USE_LINEAR_ASSIGNMENT_OPTIMIZER", 1);
	gUseChunkserverSideChunkLock = cfg_getuint32("USE_CHUNKSERVER_SIDE_CHUNK_LOCK", 0);

	if (disableChunksDel) {
		MaxDelHardLimit = MaxDelSoftLimit = 0;
	} else {
		MaxDelSoftLimit = cfg_getuint32("CHUNKS_SOFT_DEL_LIMIT",10);
		if (cfg_isdefined("CHUNKS_HARD_DEL_LIMIT")) {
			MaxDelHardLimit = cfg_getuint32("CHUNKS_HARD_DEL_LIMIT",25);
			if (MaxDelHardLimit<MaxDelSoftLimit) {
				MaxDelSoftLimit = MaxDelHardLimit;
				safs_pretty_syslog(LOG_WARNING, "%s: CHUNKS_SOFT_DEL_LIMIT is greater than "
					"CHUNKS_HARD_DEL_LIMIT - using CHUNKS_HARD_DEL_LIMIT for both",
					cfg_filename().c_str());
			}
		} else {
			MaxDelHardLimit = 3 * MaxDelSoftLimit;
		}
		if (MaxDelSoftLimit == 0) {
			throw InitializeException(cfg_filename() + ": CHUNKS_SOFT_DEL_LIMIT is zero");
		}
	}
	TmpMaxDelFrac = MaxDelSoftLimit;
	TmpMaxDel = MaxDelSoftLimit;
	MaxWriteRepl = cfg_getuint32("CHUNKS_WRITE_REP_LIMIT",2);
	MaxReadRepl = cfg_getuint32("CHUNKS_READ_REP_LIMIT",10);
	if (MaxReadRepl==0) {
		throw InitializeException(cfg_filename() + ": CHUNKS_READ_REP_LIMIT is zero");
	}
	if (MaxWriteRepl==0) {
		throw InitializeException(cfg_filename() + ": CHUNKS_WRITE_REP_LIMIT is zero");
	}

	ChunksLoopPeriod  = cfg_get_minmaxvalue<uint32_t>("CHUNKS_LOOP_PERIOD", 1000, MINCHUNKSLOOPPERIOD, MAXCHUNKSLOOPPERIOD);
	uint32_t repl = cfg_get_minmaxvalue<uint32_t>("CHUNKS_LOOP_MAX_CPU", 60, MINCHUNKSLOOPCPU, MAXCHUNKSLOOPCPU);
	ChunksLoopTimeout = repl * ChunksLoopPeriod / 100;

	uint32_t looptime;
	if (cfg_isdefined("CHUNKS_LOOP_TIME")) {
		safs_pretty_syslog(LOG_WARNING,
				"%s: defining loop time by CHUNKS_LOOP_TIME option is "
				"deprecated - use CHUNKS_LOOP_MAX_CPS and CHUNKS_LOOP_MIN_TIME",
				cfg_filename().c_str());
		looptime = cfg_get_minmaxvalue<uint32_t>("CHUNKS_LOOP_TIME", 300, MINLOOPTIME, MAXLOOPTIME);
		uint64_t scaled_looptime = std::max((uint64_t)1000 * looptime / ChunksLoopPeriod, (uint64_t)1);
		HashSteps = 1 + ((kChunkHashSize) / scaled_looptime);
		HashCPS   = 0xFFFFFFFF;
	} else {
		looptime = cfg_get_minmaxvalue<uint32_t>("CHUNKS_LOOP_MIN_TIME", 300, MINLOOPTIME, MAXLOOPTIME);
		HashCPS = cfg_get_minmaxvalue<uint32_t>("CHUNKS_LOOP_MAX_CPS", 100000, MINCPS, MAXCPS);
		uint64_t scaled_looptime = std::max((uint64_t)1000 * looptime / ChunksLoopPeriod, (uint64_t)1);
		HashSteps = 1 + ((kChunkHashSize) / scaled_looptime);
		HashCPS   = (uint64_t)ChunksLoopPeriod * HashCPS / 1000;
	}
	gChunksLoopPassTime = looptime;
	double endangeredChunksPriority = cfg_ranged_get("ENDANGERED_CHUNKS_PRIORITY", 0.0, 0.0, 1.0);
	gEndangeredChunksServingLimit = HashSteps * endangeredChunksPriority;
	gEndangeredChunksMaxCapacity = cfg_get("ENDANGERED_CHUNKS_MAX_CAPACITY", static_cast<uint64_t>(1024*1024UL));
	gAcceptableDifference = cfg_ranged_get("ACCEPTABLE_DIFFERENCE", 0.1, 0.001, 10.0);
	RebalancingBetweenLabels = cfg_getuint32("CHUNKS_REBALANCING_BETWEEN_LABELS", 0) == 1;
	eventloop_reloadregister(chunk_reload);
	metadataserver::registerFunctionCalledOnPromotion(chunk_become_master);
	eventloop_eachloopregister(chunk_clean_zombie_servers_a_bit);
	if (metadataserver::isMaster()) {
		chunk_become_master();
	}
#endif
	return 1;
}
