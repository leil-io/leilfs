/*
   Copyright 2005-2010 Jakub Kruszona-Zawadzki, Gemius SA
   Copyright 2013-2014 EditShare
   Copyright 2013-2015 Skytechnology sp. z o.o.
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

#pragma once

#include "common/platform.h"

#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <vector>

#include "common/chunk_part_type.h"
#include "common/chunk_type_with_address.h"
#include "common/chunk_with_address_and_label.h"
#include "common/chunks_availability_state.h"
#include "common/observable_property.h"
#include "master/checksum.h"
#include "master/chunk_goal_counters.h"
#include "master/id_generator_interface.h"
#include "master/metadata_loader.h"

struct matocsserventry;
struct csdbentry;
class ChunkCopiesCalculator;

inline Signal<uint64_t, uint32_t, uint32_t, uint32_t> gChunkChangedSignal;

/// Emitted with the chunk id when a chunk is dropped from the in-memory metadata, so KV backends
/// can delete its persisted row instead of resurrecting it on the next load.
inline Signal<uint64_t> gChunkRemovedSignal;

inline std::unique_ptr<IIdGeneratorWithState<uint64_t>> gChunkIdGenerator = nullptr;

void chunk_add_from_initial_metadata_load(uint64_t chunkId, uint32_t chunkVersion,
                                          uint32_t lockedTo, uint32_t lockId);
int chunk_increase_version(uint64_t chunkid);
int chunk_set_version(uint64_t chunkid,uint32_t version);
int chunk_change_file(uint64_t chunkid,uint8_t prevgoal,uint8_t newgoal);
int chunk_delete_file(uint64_t chunkid,uint8_t goal);
int chunk_add_file(uint64_t chunkid, uint8_t goal, bool isMetadataLoading = false);
int chunk_unlock(uint64_t chunkid);

/// Reads a chunk's version and a snapshot of its per-goal reference counts.
/// Returns false if the chunk is unknown.
bool chunk_get_version_and_goal_counters(uint64_t chunkid, uint32_t &version,
                                         ChunkGoalCounters &counters);

/// Reads a chunk's write-lock state (lockid and lock expiry timestamp).
/// Returns false if the chunk is unknown.
bool chunk_get_lock_state(uint64_t chunkid, uint32_t &lockid, uint32_t &lockedto);

/// Returns true if the chunk is present in the in-memory hash.
bool chunk_exists(uint64_t chunkid);

#ifndef METARESTORE
/// Discards the last lookup when registry connections change, so the next lookup checks parts.
void chunk_invalidate_last_lookup();

/// True when the chunk's copies changed since the last version operation completed, so the
/// next write must bump the version first. False for an unknown chunk.
bool chunk_needs_version_increase(uint64_t chunkid);
/// For tests only: the chunk loop's sweep of the bucket of @p chunkid, run at once by a worker of
/// its own. It erases from a bucket the loop's own worker may stand in, so nothing else calls it.
void chunk_test_sweep_bucket(uint64_t chunkid);
/// For tests only: background maintenance planning of one chunk by a worker of its own.
void chunk_test_plan_jobs(uint64_t chunkid, uint16_t serverCount);
/// For tests only: plans repair for every chunk whose location query has been answered.
std::size_t chunk_test_plan_answered_repairs(uint16_t serverCount);

/// Marks a cached chunk as owing a version increase without changing its parts or lock.
/// For a backend restoring the requirement on re-entry; an unknown chunk is ignored.
void chunk_require_version_increase(uint64_t chunkid);

/// True when the in-memory chunk knows at least one part, whatever its state. A chunk rebuilt
/// from durable metadata alone knows none.
bool chunk_has_parts(uint64_t chunkid);

/// True while the in-memory chunk's operation is not finished. False for an unknown chunk.
bool chunk_operation_running(uint64_t chunkid);

/// True while some chunkserver still owes the in-memory chunk's operation its answer: false on
/// the last answer, when the operation finishes and its clients are told. False for an unknown
/// chunk.
bool chunk_operation_owes_replies(uint64_t chunkid);

/// Forgets the parts a cached chunk records at another version than its own, unless an operation
/// or a write still uses them. For a KV backend that moved the cached version to its shared
/// record: those parts describe what this process saw before, not what the servers hold now.
void chunk_forget_parts_at_other_versions(uint64_t chunkid);

/// Brings a cached chunk to a shared record that another metadata server moved on: the record's
/// version and lock, no parts, no operation, nothing owed. For a KV backend whose emergency
/// version increase the record refused; the parts and the operation are the other server's now.
void chunk_reset_to_record(uint64_t chunkid, uint32_t version, uint32_t lockid, uint32_t lockedto);
#endif

/// Restores an in-memory chunk from persisted version, refs and lock state.
/// Used by on-demand restore paths when a chunk is not present in memory yet.
void chunk_create_with_goal_counters(uint64_t chunkid, uint32_t version,
                                     const std::vector<ChunkGoalCounters::GoalCounter> &goals,
                                     uint32_t lockid, uint32_t lockedto);

uint8_t chunk_apply_modification(uint32_t ts, uint64_t oldChunkId, uint32_t lockid, uint8_t goal,
		bool doIncreaseVersion, uint64_t *newChunkId);

bool should_increase_chunk_version_on_modification(uint8_t operation);
/// True when an operation started by a write start or a truncate waits for chunkserver replies.
bool chunk_operation_waits_for_replies(uint8_t operation);

// Tries to set next chunk id to a passed value, returns status
uint8_t chunk_set_next_chunkid(uint64_t nextChunkIdToBeSet);

#ifdef METARESTORE
void chunk_dump(void);
#else
struct ChunkPartState {
	uint32_t chunkVersion{};  ///< Current chunk version in master metadata.
	uint32_t partVersion{};   ///< Version recorded for this chunkserver's part.
	bool valid{};             ///< Part is marked valid, including while busy.
	bool busy{};              ///< Part has an outstanding chunk operation.
	bool todel{};             ///< Part is on a disk marked for removal.
};

/// Reads a known part's version and flags; false if the chunk or part is absent.
bool chunk_get_part_state(matocsserventry *server, uint64_t chunkId, ChunkPartType type,
                          ChunkPartState &state);

/// One stored part named by its chunkserver, the currency between a backend that keeps
/// locations outside memory and the in-memory chunk table. The csdbentry outlives connections,
/// so a location stays valid across a reconnect; its eptr says whether the server is live.
struct ChunkPartLocation {
	csdbentry *server;       ///< Its chunkserver, kept across reconnects.
	ChunkPartType partType;  ///< A standard copy, or which erasure-coded part.
	bool marked = false;     ///< On a disk marked for removal: the planner moves the part off it.
};

/// The two commands the maintenance planner issues to chunkservers.
enum class ChunkMaintenanceKind {
	kReplicate,
	kDelete
};

/// A planner decision handed to a backend's sink instead of being sent directly, so the backend
/// can record it before the chunkserver acts on it.
struct ChunkMaintenanceCommand {
	ChunkMaintenanceKind kind;
	uint64_t chunkid;
	/// For kReplicate the version the new copy is created at; for kDelete the exact version to
	/// delete, or 0 to delete whatever the server holds.
	uint32_t version;
	/// Server that receives the command.
	ChunkPartLocation destination;
	/// Copies to replicate from; empty for kDelete.
	std::vector<ChunkPartLocation> sources;
};

/// Receives each planner command synchronously. Returns true when the command was sent, false
/// to refuse it; a refused command is simply not issued and the planner revisits the chunk later.
using ChunkMaintenanceSink = std::function<bool(const ChunkMaintenanceCommand &)>;

/// Runs the existing planner on a disposable snapshot of one chunk, without caching it, so a
/// backend that pages its own records can reuse Master's placement rules. The sink sends the
/// accepted commands; the snapshot retains nothing. Returns EINVAL for an inconsistent snapshot,
/// LOCKED or CHUNKBUSY when a cached copy of the chunk is in use.
int chunk_run_maintenance(uint64_t chunkid, uint32_t version,
                          const std::vector<ChunkPartLocation> &parts,
                          const std::vector<ChunkGoalCounters::GoalCounter> &goals,
                          const ChunkMaintenanceSink &sink);

/// Refills an idle cached chunk from the caller's authoritative snapshot, older versions
/// included, without sending commands or mutation notifications; the caller's records, not this
/// process, decide what the chunk holds. Validates parts and goal counts before mutating.
int chunk_replace_part_locations(uint64_t chunkid, uint32_t version, uint32_t lockid,
                                 uint32_t lockedto, const std::vector<ChunkPartLocation> &parts,
                                 size_t maxParts,
                                 const std::vector<ChunkGoalCounters::GoalCounter> &goals,
                                 bool needVersionIncrease);

/// Readable current-version parts of a chunk a client just unlocked, the set a backend publishes
/// at write end. Excludes parts with an unfinished command; retiring copies and buffered writes
/// stay readable as they always were. An error leaves the output empty.
int chunk_get_publishable_parts(uint64_t chunkid, uint32_t &version,
                                std::vector<ChunkPartLocation> &parts, size_t maxParts);

/// Live parts stored at @p version whatever their validity state, for a repair or a settled
/// operation that adopts that version. Parts with an unfinished command are excluded; retiring
/// copies are included, as in chunk_get_publishable_parts.
int chunk_get_parts_at_version(uint64_t chunkid, uint32_t version,
                               std::vector<ChunkPartLocation> &parts, size_t maxParts);

/// Current valid destinations at @p version, including commands still awaiting replies.
/// This snapshot is for a backend's open mutation row, never for final membership publication.
/// An error leaves the output empty; locks and running operations are allowed.
int chunk_get_mutation_parts(uint64_t chunkid, uint32_t version,
                             std::vector<ChunkPartLocation> &parts, size_t maxParts);

/// What a write start or a truncate decided, computed without changing the in-memory chunk
/// registry, so a KV backend can make the decision durable before anything changes.
struct ChunkMutationPlan {
	/// SAUNAFS_STATUS_OK, or the answer to the client; a plan that is not OK is never applied.
	uint8_t status = SAUNAFS_STATUS_OK;
	/// The operation the target starts, as the opflag a client is answered with.
	uint8_t operation = 0;
	/// The chunk the request named, 0 when the file has no chunk at that index yet.
	uint64_t chunkId = 0;
	/// That chunk's version when the plan was made.
	uint32_t chunkVersion = 0;
	/// The chunk the client gets: chunkId, or a new id for a create or a copy on write.
	uint64_t targetChunkId = 0;
	/// The target's version once the plan is applied.
	uint32_t targetVersion = 0;
	/// The target's lock once the plan is applied.
	uint32_t lockId = 0;
	/// When that lock expires.
	uint32_t lockedTo = 0;
	/// The goal of the file reference a create or a copy on write gives the target.
	uint8_t goal = 0;
	/// The new chunk length of a truncate.
	uint32_t length = 0;

	/// For a grant that keeps the version: whether chunkserver-side locks were on at the plan.
	bool sideLocksEnabled = false;

	/// Whether this successful plan is an in-place write increasing the chunk version.
	bool isVersionChangingWrite() const;

	/// A part the operation addresses, by the chunkserver's registry id and address: a plan
	/// applied after a KV commit outlives the connections it was made on, and a registry id can
	/// be freed and reused meanwhile, so the address names the server and the id confirms it.
	/// The connection generation distinguishes reconnects with the same id and address.
	struct Part {
		/// The chunkserver's id in the chunkserver registry.
		uint16_t csid = 0;
		/// The chunkserver's address, the registry's key.
		uint32_t ip = 0;
		uint16_t port = 0;
		/// The part type on that chunkserver.
		ChunkPartType type;
		/// Connection on which this destination was selected.
		uint32_t connectionGeneration = 0;
	};
	/// The parts the operation addresses: a created chunk's, or the valid parts of the chunk the
	/// request named.
	std::vector<Part> parts;
};

/// Whether current mutation destinations satisfy the chunk's full effective goal,
/// including labels and independent placement. Also checks initial EC truncate admission.
/// @param plan Proposed version change or client-assisted truncate, before any mutation.
/// @return True only if usable destinations fulfill the goal; co-located layouts are refused.
bool chunk_mutation_has_full_goal(const ChunkMutationPlan &plan);

/// Decides a write start on @p ochunkid (0 creates a chunk) as chunk_multi_modify would.
ChunkMutationPlan chunk_plan_modify(uint64_t ochunkid, uint32_t lockid, uint8_t goal,
                                    bool quota_exceeded, uint32_t min_server_version);

/// Decides a truncate of @p ochunkid as chunk_multi_truncate would.
ChunkMutationPlan chunk_plan_truncate(uint64_t ochunkid, uint32_t lockid, uint32_t length,
                                      uint8_t goal, bool denyTruncatingParityParts,
                                      bool quota_exceeded);

/// Tells the client waiting for @p operation on @p chunkid that it failed, as Master does when the
/// chunk is no longer writable once its chunkservers answered.
void chunk_report_failed_operation(uint64_t chunkid, uint8_t operation);

/// Applies an OK plan to the in-memory registry and sends its chunkserver commands, exactly as
/// chunk_multi_modify and chunk_multi_truncate do, and stores the operation the target started
/// in @p operation. Changes nothing and returns false when the registry moved since the plan was
/// made, which only an apply deferred past a KV commit can see.
bool chunk_apply_mutation_plan(const ChunkMutationPlan &plan, uint8_t &operation);

/// Observes each plan without changing the registry. Returns OK to continue or an error
/// to veto a valid plan before mutation; a failed plan retains its original error.
using ChunkMutationCheck = std::function<uint8_t(const ChunkMutationPlan &)>;

uint8_t chunk_multi_modify(uint64_t ochunkid, uint32_t *lockid, uint8_t goal, bool quota_exceeded,
                           uint8_t *opflag, uint64_t *nchunkid, uint32_t min_server_version,
                           const ChunkMutationCheck &beforeMutation = {});
uint8_t chunk_multi_truncate(uint64_t ochunkid, uint32_t lockid, uint32_t length, uint8_t goal,
                             bool denyTruncatingParityParts, bool quota_exceeded,
                             uint64_t *nchunkid, const ChunkMutationCheck &beforeMutation = {});
void chunk_stats(uint32_t *del,uint32_t *repl);
uint32_t get_chunk_info_serialized_size();
void chunk_store_info(uint8_t *buff);
uint32_t chunk_get_missing_count(void);
void chunk_store_chunkcounters(uint8_t *buff,uint8_t matrixid);
uint32_t chunk_count(void);
const ChunksReplicationState& chunk_get_replication_state();
const ChunksAvailabilityState& chunk_get_availability_state();
void chunk_info(uint32_t *allchunks,uint32_t *allcopies,uint32_t *regcopies);

/// Checks if the given chunk has only invalid copies (ie. needs to be repaired).
bool chunk_has_only_invalid_copies(uint64_t chunkid);

int chunk_get_fullcopies(uint64_t chunkid,uint8_t *vcopies);
int chunk_get_partstomodify(uint64_t chunkid, int &recover, int &remove);

enum class ChunkRepairAction : uint8_t {
	kUnchanged = 0,
	kEraseReference = 1,
	kSetVersion = 2,
};

struct ChunkRepairPlan {
	ChunkRepairAction action = ChunkRepairAction::kUnchanged;
	uint32_t version = 0;
};

/// Computes repair work without changing the in-memory chunk registry.
ChunkRepairPlan chunk_plan_repair(uint64_t ochunkid, uint8_t correct_only);

/// The parts of a chunk counted per version, the highest version first.
using ChunkCopiesByVersion = std::map<uint32_t, ChunkCopiesCalculator, std::greater<uint32_t>>;

/// The repair choice of chunk_plan_repair() once a chunk's parts are counted per version in
/// @p calculators: the highest version with a full copy wins, nothing changes when that is
/// @p currentVersion, and with none the reference is erased unless @p correctOnly is 1. KV
/// backends call it with parts they count themselves.
ChunkRepairPlan chunk_plan_repair_from_copies(const ChunkCopiesByVersion &calculators,
                                              uint32_t currentVersion, uint8_t correctOnly);

/// Applies an exact plan produced by chunk_plan_repair().
bool chunk_apply_repair_plan(uint8_t goal, uint64_t ochunkid, const ChunkRepairPlan &plan);

int chunk_repair(uint8_t goal,uint64_t ochunkid,uint32_t *nversion, uint8_t correct_only);

int chunk_getversionandlocations(uint64_t chunkid, uint32_t currentIp, uint32_t& version,
		uint32_t maxNumberOfChunkCopies, std::vector<ChunkTypeWithAddress>& serversList);
int chunk_getversionandlocations(uint64_t chunkid, uint32_t currentIp, uint32_t& version,
		uint32_t maxNumberOfChunkCopies, std::vector<ChunkPartWithAddressAndLabel>& serversList);
void chunk_server_has_chunk(matocsserventry *ptr, uint64_t chunkid, uint32_t versionWithTodelFlag, ChunkPartType chunkType);
void chunk_damaged(matocsserventry *ptr, uint64_t chunkid, ChunkPartType chunk_type);
void chunk_lost(matocsserventry *ptr, uint64_t chunkid, ChunkPartType chunk_type);
void chunk_server_disconnected(matocsserventry *ptr, const MediaLabel &label);
void chunk_server_unlabelled_connected();
void chunk_server_label_changed(const MediaLabel &previousLabel, const MediaLabel &newLabel);

void chunk_got_delete_status(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType, uint8_t status);
void chunk_got_replicate_status(matocsserventry *ptr, uint64_t chunkId, uint32_t chunkVersion,
		ChunkPartType chunkType, uint8_t status);

void chunk_got_create_status(matocsserventry *ptr, uint64_t chunkid, ChunkPartType chunkType, uint8_t status);
void chunk_got_duplicate_status(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType, uint8_t status);
void chunk_got_chunklock_status(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType,
                                uint8_t status);
void chunk_got_writeend_status(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType,
                               uint8_t status);

/// Handles a chunkserver's answer to the request to release a part's unused lock
/// (UnusedChunkLockRelease in @p result).
void chunk_got_unused_lock_release(matocsserventry *ptr, uint64_t chunkId, uint32_t chunkVersion,
                                   ChunkPartType chunkType, uint32_t lockId, uint8_t result);
void chunk_got_setversion_status(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType, uint8_t status);
void chunk_got_truncate_status(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType, uint8_t status);
void chunk_got_duptrunc_status(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType, uint8_t status);

int chunk_can_unlock(uint64_t chunkid, uint32_t lockid);

int chunk_invalidate_goal_cache();

/// Enables or disables background chunk maintenance commands (repair, replication, physical
/// deletion, rebalancing) sent to chunkservers. Must be called before promotion; the default is
/// enabled. The chunk worker keeps running either way: it still refreshes each chunk's cached
/// statistics, which client write and truncate paths rely on, and still drops already-empty
/// in-memory chunk records. Foreground client operations and their recovery stay enabled; only
/// the listed background maintenance commands are suppressed.
void chunk_set_maintenance_enabled(bool enabled);
/// Deletes the copies of in-memory chunks that no file references and that have no durable
/// record (a create or copy-on-write attempt that never committed). Master's own loop does this
/// in place; a backend that pages records instead calls it with a per-tick budget. Locked or busy
/// chunks wait, and so does a copy on a server @p mayDelete refuses (default: every server).
/// Returns how many chunks were visited.
size_t chunk_reclaim_unreferenced(size_t budget, const std::function<bool(uint64_t)> &hasRecord,
                                  const std::function<bool(matocsserventry *)> &mayDelete = {});
/// True when memory holds a valid part of @p chunkid on @p server at the chunk's version, so a
/// backend can skip re-verifying a copy this process itself created after the server returned.
bool chunk_server_holds_valid_part(uint64_t chunkid, matocsserventry *server);
/// The same check for one specific part, including operation-owned BUSY copies.
bool chunk_server_holds_valid_part(uint64_t chunkid, matocsserventry *server,
                                   ChunkPartType partType);

/// Ticks of chunk_jobs_main that one pass over the in-memory chunk table takes, derived from the
/// hash size and the configured steps per tick; a backend paging its own records paces itself
/// the same way so per-server command limits behave as under Master.
uint32_t chunk_maintenance_ticks_per_pass();
/// Time budget of one maintenance tick in milliseconds, the configured loop timeout.
uint32_t chunk_maintenance_tick_budget_ms();
/// Applied target duration of a full chunk pass, in seconds, including legacy setting precedence.
uint32_t chunk_loop_pass_time();
/// Applied chunk-loop tick period, in milliseconds; allowances above are per tick.
uint32_t chunk_loop_period_ms();
/// Applied background maintenance switch, independent of configuration edits after startup.
bool chunk_maintenance_enabled();
/// Whether the startup delay of chunk operations (OPERATIONS_DELAY_INIT) has passed; chunk
/// backends use this readiness gate for maintenance admission.
bool chunk_operations_delay_passed();
/// Lets background repair act on a finished chunk-location query it was waiting for.
/// @param complete All queried peers answered after scanning, with no busy part.
void chunk_repair_discovery_resolved(uint64_t chunkId, bool complete);
/// Optimize a copies calculation using the engine's applied policy and assignment cache.
void chunk_optimize_copies(ChunkCopiesCalculator &calculator);

#endif

bool chunksLoadFromFile(MetadataLoader::Options);
void chunk_store(FILE *fd);
void chunk_unload(void);
void chunk_newfs(void);
int chunk_strinit(void);
/// Returns the next chunk ID to be used.
uint64_t chunk_get_next_id(void);
uint64_t chunk_checksum(ChecksumMode mode);
ChecksumRecalculationStatus chunks_update_checksum_a_bit(uint32_t speedLimit);
