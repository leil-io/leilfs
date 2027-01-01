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

#pragma once

#include "common/platform.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "common/chunk_part_type.h"
#include "common/media_label.h"
#include "common/time_utils.h"
#include "master/get_servers_for_new_chunk.h"
#include "protocol/chunkserver_list_entry.h"

/// Expires a short interval after the last chunk-registration message; while it
/// is unexpired, chunkserver chunk registration is treated as still in progress.
extern Timeout gTimeoutSinceLastChunkRegistration;

/// A struct representing a chunkserver.
struct matocsserventry;

struct csdbentry;
struct ChunkMutationPlan;

/// One bounded window per master activation. Peer arrivals never extend it.
class PromotionMutationGuard {
public:
	/// @param duration Fixed refusal interval for this activation.
	/// @param firstNewChunkId Next ID at activation.
	///        Use 0 if allocation is not monotonic.
	/// @param now Time the master becomes active.
	void start(std::chrono::seconds duration, uint64_t firstNewChunkId,
	           SteadyTimePoint now = SteadyClock::now()) {
		deadline_ = now + duration;
		firstNewChunkId_ = firstNewChunkId;
	}

	/// Blocks version moves and initial EC truncates for chunks predating activation.
	/// @param plan Proposed mutation, including failed plans.
	/// @param now Monotonic time at admission.
	bool blocks(const ChunkMutationPlan &plan, SteadyTimePoint now = SteadyClock::now()) const;

private:
	SteadyTimePoint deadline_{};
	uint64_t firstNewChunkId_ = 0;  ///< Newer IDs cannot have pre-activation replicas.
};

/// Starts the fixed window once on startup or promotion, before serving clients.
void matocsserv_start_promotion_mutation_guard();

/// Discovery state belongs to one deferred mutation, not every stored chunk.
struct ChunkMutationDiscovery {
	uint64_t chunkId = 0;               ///< Chunk requiring discovery; 0 for an ordinary lookup.
	uint32_t version = 0;               ///< Version whose replica set was queried.
	uint64_t connectionGeneration = 0;  ///< Invalidated by connection joins and departures.
	bool complete = false;              ///< All queried peers answered after scanning, without busy parts.
	bool scanWaitExpired = false;       ///< Wait expired with all replies and only unfinished scans.

	/// Resets missing or stale discovery, including admission to client-assisted truncation.
	/// @param plan The proposed write or truncate, including failed plans.
	/// @param inventoryIncomplete Whether a connected peer's inventory is incomplete.
	/// @param currentConnectionGeneration Current peer-set generation to validate against.
	/// @return True if the request needs discovery before this plan can proceed.
	bool requiresQuery(const ChunkMutationPlan &plan, bool inventoryIncomplete,
	                   uint64_t currentConnectionGeneration);
};

/// Checks discovery during inventory recovery; steady state uses maintained counters.
/// Identity backends are exempt, and client-assisted truncates are checked before zeroing.
/// A full goal bypasses discovery. Valid version-changing writes may also use
/// known parts after a bounded wait when only unfinished scans prevented confirmation.
/// @param plan The proposed write or truncate, including failed plans.
/// @param[in,out] discovery Request confirmation, reset if a new query is required.
/// @return SAUNAFS_STATUS_OK if the mutation's discovery checks permit it.
///         SAUNAFS_ERROR_NOCHUNKSERVERS if it is still required.
///         SAUNAFS_ERROR_NOTDONE during the promotion mutation window.
uint8_t matocsserv_check_mutation_discovery(const ChunkMutationPlan &plan,
                                            ChunkMutationDiscovery &discovery);

/// A list of chunkservers.
using Chunkservers = std::vector<matocsserventry*>;

/// A struct used in matocsserv_getservers_sorted
struct ServerWithUsage {
	ServerWithUsage() : server(nullptr), disk_usage(), label() {
	}

	ServerWithUsage(matocsserventry* server, double disk_usage, const MediaLabel& label)
			: server(server),
			  disk_usage(disk_usage),
			  label(label) {
	}

	matocsserventry* server;
	double disk_usage;
	MediaLabel label;
};

using IpCounter = flat_map<uint32_t, int, small_vector<std::pair<uint32_t, int>, 16>>;

enum class RegisteringReplicationDestinations : uint8_t {
	kAllowed,        // No inventory can hide a part, or the caller accepts the risk.
	kQueryableOnly,  // A completed query showed which parts registering peers hold.
	kExcluded        // Unfinished inventories may hide another part of the chunk.
};

/*! \brief Get list of chunkservers for replication with the given label.
 *
 * This function returns a list of chunkservers that currently don't exceed the given limit of
 * chunks replicated into them. Servers with 99% disk usage are treated as non-existing, thus not
 * returned. The returned servers are randomly shuffled, but if the \p label is not a
 * \p MediaLabel::kWildcard, then servers with this label would be placed in front of the returned
 * list and \p returnedMatching would be set to the number of them.
 *
 * \param label - the requested label.
 * \param min_chunkserver_version - return only chunkservers with higher (or equal) version.
 * \param replicationWriteLimit - return only chunkservers with fewer ongoing replicatons.
 * \param servers[out] - list of chunkservers for replication.
 * \param totalMatching[out] - number of existing chunkservers that matched the requested label.
 * \param returnedMatching[out] - number of returned chunkservers that matched the requested label.
 * \param registering - which chunkservers with unfinished inventories may receive the copy.
 *        Excluded ones count as temporarily unavailable, like servers at their write limit.
 * \return Number of valid entries in \p servers.
 */
void matocsserv_getservers_lessrepl(const MediaLabel &label, uint32_t min_chunkserver_version,
		uint16_t replication_write_limit, const IpCounter &ip_counter,
		std::vector<matocsserventry*> &servers,
		int &total_matching, int &returned_matching, int &temporarily_unavailable,
		RegisteringReplicationDestinations registering =
		    RegisteringReplicationDestinations::kAllowed);

/*! \brief Get chunkserver's label. */
const MediaLabel& matocsserv_get_label(matocsserventry* eptr);

/*! \brief Get chunkserver's disk usage. */
double matocsserv_get_usage(matocsserventry* eptr);

/*! \brief Get chunkservers ordered by disk usage. */
std::vector<ServerWithUsage> matocsserv_getservers_sorted();

/*! \brief Check if chunkserver is killed. */
bool matocsserv_is_killed(matocsserventry* eptr);

/*! \brief Mark a chunkserver connection for disconnection by the event loop. */
void matocsserv_request_disconnect(matocsserventry *eptr);

uint32_t matocsserv_get_version(matocsserventry* eptr);
void matocsserv_usagedifference(double *minusage, double *maxusage, uint16_t *usablescount,
                                uint16_t *totalscount);

/*! \brief Check if sorted servers need refresh. */
bool matocsserv_sorted_servers_need_refresh();

/*! \brief Acknowledge that sorted servers have been refreshed. */
void matocsserv_sorted_servers_refresh_done();

/*! \brief Get chunkservers for a new chunk.
 *
 * This function returns a list of chunkservers that can be used for a new chunk creation. The
 * returned servers are randomly shuffled and sorted by disk usage, so the least used and least
 * loaded servers are returned first.
 *
 * \param goalId - the id of the goal for which the chunk is being created.
 * \param min_server_count[out] - the minimum number of servers that should be returned for each
 *                                slice in the goal. This is needed to determine if there are
 *                                enough servers to create a chunk with the given goal.
 * \param min_server_version - return only chunkservers with higher (or equal) version.
 * \return List of chunkservers for new chunk creation with their types.
 */
std::vector<std::pair<matocsserventry *, ChunkPartType>> matocsserv_getservers_for_new_chunk(
    uint8_t goalId, uint16_t &min_server_count, uint32_t min_server_version = 0);
void matocsserv_getspace(uint64_t* totalspace, uint64_t* availspace);
/// Returns the port this instance is actually listening on for chunkserver connections,
/// resolved the same way the listener resolved it at bind time (a number or a service
/// name); 0 means no concrete port (the ephemeral "*", or a string naming no port).
/// Can differ from MATOCS_LISTEN_PORT's raw config value right after a reload that failed
/// to rebind: the listener then keeps its previous, working port, but config already shows
/// the new one.
uint16_t matocsserv_get_listen_port();
const char* matocsserv_getstrip(matocsserventry* eptr);
uint32_t matocsserv_get_servip(matocsserventry *eptr);
/// The advertised port, also while the connection is closing.
uint16_t matocsserv_get_servport(matocsserventry *eptr);
int matocsserv_getlocation(matocsserventry* eptr, uint32_t* servip, uint16_t* servport,
		MediaLabel* label);
uint16_t matocsserv_replication_read_counter(matocsserventry* eptr);
uint16_t matocsserv_replication_write_counter(matocsserventry* eptr);
uint16_t matocsserv_deletion_counter(matocsserventry* eptr);
int matocsserv_send_sau_replicatechunk(matocsserventry* eptr,
		uint64_t chunkid, uint32_t version, ChunkPartType type,
		const std::vector<matocsserventry*> &sourcePointers,
		const std::vector<ChunkPartType> &sourceTypes);

int matocsserv_send_deletechunk(matocsserventry* eptr,
		uint64_t chunkId, uint32_t chunkVersion, ChunkPartType chunkType);
/// Asks which version of a chunk part the chunkserver holds; ENOTSUP for peers that predate the
/// probe packet, so a backend can fall back instead of waiting for a reply that never comes.
int matocsserv_send_probechunk(matocsserventry *eptr, uint64_t chunkId, ChunkPartType chunkType);
/// Asks which parts of @p chunkIds the chunkserver holds, in one packet; the answer echoes
/// @p generation. EINVAL for more ids than one packet carries.
int matocsserv_send_querychunks(matocsserventry *eptr, uint64_t generation,
                                const std::vector<uint64_t> &chunkIds);
/// Fences the chunkserver's replicate and delete commands to this connection at @p epoch; the
/// answer arrives as IChunkOperations::maintenanceFenceAnswered. ENOTSUP for peers that predate
/// the packet. Master never calls it.
int matocsserv_send_maintenance_fence(matocsserventry *eptr, uint64_t epoch);
int matocsserv_send_createchunk(matocsserventry *eptr, uint64_t chunkid, ChunkPartType chunkType,
                                uint32_t version, bool needsLock, bool &sentChunkLock);
int matocsserv_send_chunklock(matocsserventry *eptr, uint64_t chunkId, uint32_t chunkVersion,
                              ChunkPartType chunkType, bool needsLock, bool &sentChunkLock);
int matocsserv_send_chunkunlock(matocsserventry *eptr, uint64_t chunkId, ChunkPartType chunkType);

/// Tells whether a release request for an unused chunk lock can reach the chunkserver: its
/// connection is not closing and it knows the command.
bool matocsserv_can_release_unused_chunk_lock(const matocsserventry *eptr);

/// Asks the chunkserver to release the part's lock if no write session uses it; nothing is sent
/// to a chunkserver too old to know the command.
void matocsserv_send_release_unused_chunk_lock(matocsserventry *eptr, uint64_t chunkId,
                                               uint32_t chunkVersion, ChunkPartType chunkType,
                                               uint32_t lockId);
int matocsserv_send_setchunkversion(matocsserventry *eptr, uint64_t chunkId, uint32_t newVersion,
                                    uint32_t chunkVersion, ChunkPartType chunkType, bool needsLock,
                                    bool &sentChunkLock);
int matocsserv_send_duplicatechunk(matocsserventry *eptr, uint64_t newChunkId,
                                   uint32_t newChunkVersion, ChunkPartType chunkType,
                                   uint64_t chunkId, uint32_t chunkVersion, bool needsLock,
                                   bool &sentChunkLock);
void matocsserv_send_truncatechunk(matocsserventry* eptr,
		uint64_t chunkid, ChunkPartType chunkType, uint32_t length,
		uint32_t version, uint32_t oldversion);
int matocsserv_send_duptruncchunk(matocsserventry* eptr,
		uint64_t newChunkId, uint32_t newChunkVersion,
		ChunkPartType chunkType, uint64_t chunkId, uint32_t chunkVersion, uint32_t length);
int matocsserv_init();
void matocsserv_getserverdata(const matocsserventry* eptr, ChunkserverListEntry &result);
csdbentry *matocsserv_get_csdb(matocsserventry* eptr);

/// A connected chunkserver entry for unit tests, linked with @p entry both ways when one is
/// given, so the chunk registry addresses it and sends to it as it does to a registered one.
/// Listed connections also participate in client query fan-out and target cleanup.
/// @param entry Database entry to link, or nullptr for tests that register through the handler.
/// @param ip Chunkserver service address.
/// @param port Chunkserver service port.
/// @param version Advertised chunkserver version.
/// @param listed Whether the master connection list owns the connection.
/// @param timeoutMs Communication timeout used by query and refresh deadlines.
/// @param registrationStarted Begin host registration without requiring an identity exchange.
matocsserventry *matocsserv_test_connection(csdbentry *entry, uint32_t ip, uint16_t port,
                                            uint32_t version, bool listed = false,
                                            uint32_t timeoutMs = 0,
                                            bool registrationStarted = false);
/// Removes a listed or standalone fixture connection, clearing its database link if still current.
void matocsserv_test_connection_free(matocsserventry *eptr);

/// The number of packets of @p type queued for the chunkserver of a test connection, so a test
/// can tell whether a command was sent.
size_t matocsserv_test_queued_packets(matocsserventry *eptr, uint32_t type);

/// Handles query replies for discovery and disk-state refreshes.
/// @param eptr Connection that returned the query reply.
/// @param data Serialized reply payload, excluding the packet header.
/// @param now Clock snapshot used to schedule retries of unresolved refresh parts.
void matocsserv_got_querychunks(matocsserventry *eptr, const std::vector<uint8_t> &data,
                                SteadyTimePoint now = SteadyClock::now());

/// True if a connected inventory-sending peer has not completed registration.
bool matocsserv_has_incomplete_chunk_registration();
uint64_t matocsserv_get_chunk_query_connection_generation();
uint32_t matocsserv_get_on_demand_chunk_query_timeout_ms();
/// Maximum chunk ids resolved by on-demand queries at once. Use 0 to disable queries.
uint32_t matocsserv_get_on_demand_chunk_query_limit();
/// Whether this chunkserver has reported its whole inventory on the current connection.
bool matocsserv_inventory_complete(const matocsserventry *eptr);

/// Coalesces client discovery while a connected inventory remains incomplete.
/// Reads include completed peers; mutation discovery can restrict targets.
/// @param chunkId Chunk whose locations should be discovered.
/// @param registeringOnly Restrict new attempts to peers with incomplete inventories.
///        During registration, existing attempts are joined without changing targets.
/// @param waitForScan Keep scan-only replies pending until the original deadline
///        for a version-changing write. Joining an attempt never extends its deadline.
/// @return True to defer the client reply until matoclserv_chunk_locations_resolved()
/// runs after all answers or timeout. False if no additional wait is needed
/// or no query can start.
bool matocsserv_query_chunk_location(uint64_t chunkId, bool registeringOnly = false,
                                     bool waitForScan = false);

/// Reconciles a stale report's conflicting disk flag without changing the known version.
/// Queries only this connection; parts temporarily locked by workers are retried.
/// @return True if a refresh was queued or reconciliation belongs to the identity backend;
///         false if the caller must apply the conservative disk-flag fallback.
bool matocsserv_refresh_chunk_disk_state(matocsserventry *server, uint64_t chunkId,
                                         ChunkPartType partType);

/// Maximum peer visits, pending-key visits and part checks combined per invocation.
constexpr std::size_t kDiskStateRefreshWorkLimit = 256;

/// Maximum chunk IDs awaiting disk-state refresh replies per connection.
constexpr std::size_t kDiskStateRefreshOutstandingLimit = 128;

/// Pause new refresh queries when a connection has this many queued output packets.
constexpr std::size_t kDiskStateRefreshOutputLimit = 8;

/// Processes a bounded refresh slice and returns the number of work units consumed.
std::size_t matocsserv_process_disk_state_refreshes(std::chrono::microseconds timeBudget,
                                                    SteadyTimePoint now);

// Socket-free fixture support; connection internals remain private to matocsserv.cc.
namespace matocsserv_test {
std::vector<std::vector<uint8_t>> take_output_packets(matocsserventry *server);
void rehash_disk_state_refreshes(matocsserventry *server);
void fill_output_packets(matocsserventry *server);
void expire_disk_state_refresh(matocsserventry *server, uint64_t chunkId, SteadyTimePoint now);
std::size_t pending_disk_state_refreshes(const matocsserventry *server);
// Inject a missing reply count while retaining the connection targets.
void clear_chunk_query_reply_count(uint64_t chunkId);
}  // namespace matocsserv_test

/// Maximum number of deferred client waits.
uint32_t matocsserv_get_on_demand_chunk_query_waiter_limit();

/// Maximum chunk records in flight per registering chunkserver, regardless of
/// the configured bulk size and bulk count.
constexpr uint32_t kMaxChunkRegistrationInFlightChunks = 100000;

/// Caps the requested bulks in flight per chunkserver so they admit at most
/// kMaxChunkRegistrationInFlightChunks records for the given bulk size.
/// Exposed to pin the configuration safety limit in unit tests.
uint32_t matocsserv_limit_chunk_registration_bulks_in_flight(uint32_t bulkSize,
                                                             uint32_t requestedBulksInFlight);

/// Groups chunk ids for SAU_MATOCS_QUERY_CHUNKS packets.
///
/// A chunkserver drops the connection on any packet above
/// kMaxMasterToChunkserverPacketSize, and the number of chunks waiting on a
/// location is bounded only by ON_DEMAND_CHUNK_QUERY_LIMIT, so the ids cannot
/// all go out together. Each returned group is small enough that the packet
/// built from it fits; every id appears exactly once, in the order given.
///
/// Exposed for testing: the volume needed to overflow a packet is a cluster's
/// worth of clients blocking at the same instant, which a system test cannot
/// reproduce.
std::vector<std::vector<uint64_t>> matocsserv_split_chunk_query_ids(
    const std::vector<uint64_t> &chunkIds);
