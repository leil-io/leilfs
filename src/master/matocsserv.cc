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

#include "master/matocsserv.h"

#include <netinet/in.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <syslog.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>
#include <list>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/counting_sort.h"
#include "common/datapack.h"
#include "common/event_loop.h"
#include "common/goal.h"
#include "common/input_packet.h"
#include "common/loop_watchdog.h"
#include "common/massert.h"
#include "common/output_packet.h"
#include "common/random.h"
#include "common/saunafs_version.h"
#include "common/server_connection.h"
#include "common/slice_traits.h"
#include "common/sockets.h"
#include "common/time_utils.h"
#include "common/tls_session.h"
#include "config/cfg.h"
#include "errors/leil_error_codes.h"
#include "master/chunk_metadata.h"
#include "master/chunk_operations_interface.h"
#include "master/chunks.h"
#include "master/chunkserver_db.h"
#include "master/chunkserver_registration_state.h"
#include "master/filesystem.h"
#include "master/filesystem_operations_interface.h"
#include "master/get_servers_for_new_chunk.h"
#include "master/matoclserv.h"
#include "master/metadataserver_hooks.h"
#include "master/personality.h"
#include "metrics/metrics.h"
#include "protocol/SFSCommunication.h"
#include "protocol/cstoma.h"
#include "protocol/matocs.h"
#include "protocol/packet.h"
#include "slogger/slogger.h"

constexpr uint32_t kMaxPacketSize = 500'000'000;

// matocsserventry.mode
enum class ChunkserverConnectionMode : std::uint8_t {
	KILL,			/// Connection is terminated
	CONNECTED,		/// Connection is active
	HANDSHAKE		/// TLS handshake in progress
};

double gLoadFactorPenalty = 0.;
bool gPrioritizeDataParts = true;
bool gSortedServersNeedsRefresh = false;

// A safe threshold of 15 seconds to determine whether chunks registration is in progress and
// prevent dumping metadata.
constexpr auto kTimeoutForChunkRegistration = std::chrono::seconds(15);

// Default value of 1 second to initialize the Timeout instance.
// This value expires fast enough to not affect metadata dump when the cluster starts empty and
// there is no chunks registration.
Timeout gTimeoutSinceLastChunkRegistration(std::chrono::seconds(1));

// Max pending connections in accept queue
constexpr int kMaxListenBacklog = 100;

// Default CS timeout (ms)
constexpr uint32_t kDefaultChunkserverTimeoutMs = 60'000;

// Bytes per GiB
constexpr double kBytesPerGiB = 1024.0 * 1024.0 * 1024.0;

// Minimum allowed register timeout (ms)
constexpr uint32_t kMinRegisterTimeoutMs = 10;

// How often deferred chunk queries are examined for expiry. Matches the
// smallest accepted ON_DEMAND_CHUNK_QUERY_TIMEOUT_MS so that the configured
// value is honored as the maximum it is documented to be.
constexpr uint64_t kPendingChunkQueriesCheckPeriod_ms = 100;

// Keep-alive timeout divisor
constexpr uint32_t kDefaultKeepAliveTimeoutDivisor = 3;

// CSTOMA_SPACE packet sizes
constexpr uint32_t kSpacePktUsedTotal = 16;           // usedspace(8) + totalspace(8)
constexpr uint32_t kSpacePktWithToDelSpace = 32;      // + todelusedspace(8) + todeltotalspace(8)
constexpr uint32_t kSpacePktWithCountsAndToDel = 40;  // + chunkscount(4) + todelchunkscount(4)

// Record visits and part checks allowed per peer in one scheduler invocation.
constexpr std::size_t kDiskStateRefreshPeerQuantum = 64;
// Cooperative time budget shared by all peers in one refresh-processing invocation.
constexpr auto kDiskStateRefreshTimeBudget = std::chrono::milliseconds(2);
// Cooldown before retrying an unanswered query or parts omitted from a reply.
constexpr auto kDiskStateRefreshRetryDelay = std::chrono::seconds(1);

struct PendingDiskStateRefresh {
	// Part types still needing a fresh disk-state report.
	std::vector<ChunkPartType> parts;
	// In-flight query generation; zero when no query is outstanding.
	uint64_t generation{0};
	// Reply timeout for the current in-flight query.
	SteadyTimePoint deadline{};
	// Earliest next query time after a timeout or an incomplete reply.
	SteadyTimePoint notBefore{};
	// Next part to validate when resuming a work-limited scheduler slice.
	std::size_t nextPart{0};
	// Previous/next IDs in this connection's circular pending queue.
	// ID-based links remain valid when the owning map rehashes.
	uint64_t previousPendingId{0};
	uint64_t nextPendingId{0};
};

// Only the small active-peer list needs separately allocated stable positions.
static std::list<matocsserventry *> gDiskStateRefreshServers;

// Number of incomplete inventories. Updated on transitions so client requests
// and the idle registration-budget tick need no connection scan.
static std::size_t gIncompleteChunkInventories = 0;

// Subset of incomplete inventories that cannot answer chunk-location queries
// (for example, peers using a protocol version without query support).
static std::size_t gUnqueryableChunkInventories = 0;

class IncompleteChunkInventory {
public:
	~IncompleteChunkInventory() { finish(); }

	void begin(bool queryable) {
		finish();
		state_ = queryable ? State::kQueryable : State::kUnqueryable;
		++gIncompleteChunkInventories;
		if (!queryable) { ++gUnqueryableChunkInventories; }
	}

	void finish() {
		if (state_ == State::kComplete) { return; }
		--gIncompleteChunkInventories;
		if (state_ == State::kUnqueryable) { --gUnqueryableChunkInventories; }
		state_ = State::kComplete;
	}

private:
	enum class State : uint8_t {
		kComplete,     // Inventory registration ended; it does not gate discovery.
		kQueryable,    // Registration is active and the peer can answer queries.
		kUnqueryable   // Registration is active, but the peer cannot answer queries.
	};
	State state_{State::kComplete};
};

struct matocsserventry {
	matocsserventry() : inputPacket(kMaxPacketSize) {}
	~matocsserventry() {
		if (diskStateRefreshPosition) { gDiskStateRefreshServers.erase(*diskStateRefreshPosition); }
	}

	ChunkserverConnectionMode mode;
	int sock;
	int32_t pdescpos;
	Timer lastread,lastwrite;
	InputPacket inputPacket;
	std::list<OutputPacket> outputPackets;
	std::string serviceStrIp;       // human readable version of servip
	uint32_t version;
	uint32_t servip;                // ip to connect to
	uint16_t servport;              // port to connect to
	uint32_t timeout;               // communication timeout
	MediaLabel label;               // server label, empty if not set
	uint64_t usedspace;             // used hdd space in bytes
	uint64_t totalspace;            // total hdd space in bytes
	uint32_t chunkscount;
	uint64_t todelusedspace;
	uint64_t todeltotalspace;
	uint32_t todelchunkscount;
	uint32_t errorcounter;
	uint16_t rrepcounter;
	uint16_t wrepcounter;
	uint16_t delcounter;
	uint8_t load_factor;
	/// Where this connection stands in the registration sequence.
	ChunkserverRegistrationState registrationState;

	/// Context of the TLS channel used for communication with chunkserver.
	///
	/// If no TLS is used, this is `nullptr`.
	std::unique_ptr<TlsSession> tlsSession;
	int lastHandshakeError{0};

	csdbentry *csdb; /*!< Pointer to database entry for chunkserver. */

	/// Inventory completion: SPACE for push, END for pull. This bounds the client
	/// discovery window; disk scans may still announce chunks afterward.
	bool chunkRegistrationComplete{false};
	/// Tracks this connection's inventory until SPACE/END or destruction.
	/// Destruction also clears the count when a peer disconnects mid-registration.
	IncompleteChunkInventory incompleteInventory;

	/// True when this connection registers through the master-driven (pull)
	/// protocol (SAU_MATOCS_REGISTER_CHUNKS_START was sent to it).
	bool pullRegistration{false};
	/// True after REGISTER_SPACE arrived before any chunks, proving the stream
	/// follows pull ordering rather than a forced or fallback push stream.
	bool pullRegistrationConfirmed{false};

	// Bulk size negotiated for this connection at registration start.
	uint32_t pullBulkSize{0};
	/// Initial bulk credits held until REGISTER_SPACE confirms pull ordering.
	uint32_t pullInitialCreditsPending{0};

	/// Credit grants withheld because the global registration budget
	/// (CHUNK_REGISTRATION_CHUNKS_PER_SECOND) was exhausted; paid out by
	/// matocsserv_pull_registration_budget_tick.
	uint32_t pullCreditsOwed{0};

	/// True once a registration bulk has arrived in the current registration.
	/// Tells the two protocols apart when they disagree: a pull chunkserver
	/// sends its space report before any chunks, a push one after them all.
	/// Cleared when a registration begins, so it describes that registration
	/// rather than everything the connection has ever carried.
	bool registrationChunksSeen{false};

	// Client discovery queries still awaiting a reply from this connection.
	std::unordered_set<uint64_t> pendingLocationQueries;

	// Separate from client location queries and discarded with this connection.
	std::unordered_map<uint64_t, PendingDiskStateRefresh> diskStateRefreshes;

	// The map owns the circular queue; its emptiness determines whether head is valid.
	uint64_t diskStateRefreshHead{0};

	// Sent in deadline order, so timeouts never wait behind a large unsent backlog.
	// At most 128 entries: ordered linear removal avoids per-record iterator storage.
	std::vector<uint64_t> diskStateRefreshOutstanding;

	// Tracks active-peer membership and enables O(1) removal on deactivation
	// or disconnect. One handle per connection, not per pending chunk.
	std::optional<std::list<matocsserventry *>::iterator> diskStateRefreshPosition;

	// Discard queued credits and their pull-order confirmation.
	void resetRegistrationCredits() {
		pullRegistrationConfirmed = false;
		pullInitialCreditsPending = 0;
		pullCreditsOwed = 0;
	}

	static bool lessUsedAndLoaded(matocsserventry *first, matocsserventry *second) {
		double first_load_penalty = gLoadFactorPenalty * (double)first->load_factor / 100.;
		double second_load_penalty = gLoadFactorPenalty * (double)second->load_factor / 100.;

		double first_usage = double(first->usedspace) / double(first->totalspace) + first_load_penalty;
		double second_usage = double(second->usedspace) / double(second->totalspace) + second_load_penalty;

		return first_usage < second_usage;
	}
};

namespace matocsserv_test {

std::vector<std::vector<uint8_t>> take_output_packets(matocsserventry *server) {
	std::vector<std::vector<uint8_t>> packets;
	for (auto &packet : server->outputPackets) { packets.push_back(std::move(packet.packet)); }
	server->outputPackets.clear();
	return packets;
}

void rehash_disk_state_refreshes(matocsserventry *server) {
	server->diskStateRefreshes.rehash(server->diskStateRefreshes.bucket_count() * 2 + 1);
}

void fill_output_packets(matocsserventry *server) {
	for (std::size_t count = 0; count < kDiskStateRefreshOutputLimit; ++count) {
		server->outputPackets.emplace_back(PacketHeader{ANTOAN_NOP, 0});
	}
}

void expire_disk_state_refresh(matocsserventry *server, uint64_t chunkId, SteadyTimePoint now) {
	auto &refresh = server->diskStateRefreshes.at(chunkId);
	refresh.deadline = now;
	auto &outstanding = server->diskStateRefreshOutstanding;
	const auto position = std::find(outstanding.begin(), outstanding.end(), chunkId);
	sassert(position != outstanding.end());
	std::rotate(outstanding.begin(), position, std::next(position));
}

std::size_t pending_disk_state_refreshes(const matocsserventry *server) {
	return server->diskStateRefreshes.size();
}

}  // namespace matocsserv_test

static std::list<std::unique_ptr<matocsserventry>> matocsservList;
static int lsock;
static int32_t lsockpdescpos;

// from config
static std::string gListenHost;
static std::string gListenPort;

/// on-demand chunk-location queries

// Defaults for the ON_DEMAND_CHUNK_QUERY_* configuration entries
constexpr uint32_t kDefaultOnDemandChunkQueryTimeout_ms = 2000;
constexpr uint32_t kDefaultOnDemandChunkQueryLimit = 10000;
// Safety limit for client operations deferred by those queries
constexpr uint32_t kMaxOnDemandChunkQueryWaiters = 100000;

static uint32_t gOnDemandChunkQueryTimeout_ms = kDefaultOnDemandChunkQueryTimeout_ms;
static uint32_t gOnDemandChunkQueryLimit = kDefaultOnDemandChunkQueryLimit;

/// A chunk id being resolved by an on-demand chunk-location query.
struct PendingChunkQuery {
	Timeout deadline;
	// Nonce shared by all packets in one query attempt.
	uint64_t generation = 0;
	/// Number of queried chunkservers which have not answered yet.
	/// Write waiters may retain scan-only results until the original deadline.
	uint32_t outstandingReplies = 0;
	// Busy parts, unknown readiness and lost replies prevent degraded-write fallback.
	bool incomplete = false;
	/// At least one peer explicitly reported an unfinished scan.
	bool scanning = false;
	/// Keeps scan-only write replies until the query deadline.
	bool waitForScan = false;
	/// Restricts this attempt to peers whose inventories are incomplete.
	bool registeringOnly = false;
};

/// Chunk ids currently being resolved by on-demand queries.
static std::unordered_map<uint64_t, PendingChunkQuery> gPendingChunkQueries;
static uint64_t gChunkQueryConnectionGeneration = 1;

void matocsserv_test::clear_chunk_query_reply_count(uint64_t chunkId) {
	gPendingChunkQueries.at(chunkId).outstandingReplies = 0;
}

// Avoid a warning per request while the query cap remains saturated.
static bool gOnDemandChunkQueryLimitWarningEmitted = false;

static void matocsserv_update_pending_chunk_query_gauge() {
	metrics::Gauge::set(metrics::Gauge::Master::CHUNK_LOCATION_QUERY_PENDING,
	                    static_cast<double>(gPendingChunkQueries.size()));
}

/// Chunk ids queued this event-loop iteration; flushed in size-limited
/// SAU_MATOCS_QUERY_CHUNKS packets grouped by generation per eligible chunkserver.
static std::vector<uint64_t> gChunkQueryIdsToSend;

// Generation zero is reserved for queries that have not yet been sent.
static uint64_t gNextChunkQueryGeneration = 1;

static bool matocsserv_can_answer_chunk_queries(const matocsserventry *eptr);
static void matocsserv_resolve_chunk_query(uint64_t chunkId, bool complete,
                                           bool scanWaitExpired = false);
static void matocsserv_retire_chunk_query_target(uint64_t chunkId, PendingChunkQuery &query,
                                                 bool incomplete, bool scanning = false);
static void matocsserv_erase_disk_state_refresh(matocsserventry *server, uint64_t chunkId);
static void matocsserv_retry_disk_state_refresh(matocsserventry *server, uint64_t chunkId,
                                                SteadyTimePoint now);

static uint64_t matocsserv_new_chunk_query_generation() {
	const uint64_t generation = gNextChunkQueryGeneration++;
	if (gNextChunkQueryGeneration == 0) { gNextChunkQueryGeneration = 1; }
	return generation;
}

static void matocsserv_assign_unassigned_query_generations() {
	uint64_t generation = 0;
	for (auto &entry : gPendingChunkQueries) {
		auto &query = entry.second;
		if (query.generation != 0) { continue; }
		if (generation == 0) { generation = matocsserv_new_chunk_query_generation(); }
		query.generation = generation;
	}
}

/* master-driven (pull) chunk registration */

// Defaults for the CHUNK_REGISTRATION_* configuration entries
constexpr uint32_t kDefaultChunkRegistrationBulkSize = 1000;
constexpr uint32_t kDefaultChunkRegistrationMaxBulksInFlightPerCs = 4;
constexpr uint32_t kDefaultChunkRegistrationChunksPerSecond = 500000;

/// Chunks per registration bulk, dictated to pull-mode chunkservers.
static uint32_t gChunkRegistrationBulkSize = kDefaultChunkRegistrationBulkSize;
/// Bulks a pull-mode chunkserver may have in flight.
static uint32_t gChunkRegistrationMaxBulksInFlightPerCs =
    kDefaultChunkRegistrationMaxBulksInFlightPerCs;
/// Global registration ingest budget, chunks per second; 0 disables pacing.
/// This is the DOS guard for a mass reconnect (e.g. after a failover).
static uint32_t gChunkRegistrationChunksPerSecond = kDefaultChunkRegistrationChunksPerSecond;

uint32_t matocsserv_limit_chunk_registration_bulks_in_flight(uint32_t bulkSize,
                                                             uint32_t requestedBulksInFlight) {
	sassert(bulkSize > 0 && bulkSize <= kMaxChunkRegistrationInFlightChunks);
	sassert(requestedBulksInFlight > 0);
	return std::min(requestedBulksInFlight, kMaxChunkRegistrationInFlightChunks / bulkSize);
}

/// Budget accounting for the current second.
static uint64_t gRegistrationBudgetSecond = 0;
static uint64_t gRegistrationChunksThisSecond = 0;
static std::list<std::unique_ptr<matocsserventry>>::iterator gRegistrationBudgetCursor =
    matocsservList.end();

void matocsserv_getserverdata(const matocsserventry *eptr, ChunkserverListEntry &result) {
	if (eptr) { result = *eptr; }
}

csdbentry *matocsserv_get_csdb(matocsserventry *eptr) {
	assert(eptr);
	return eptr->csdb;
}

matocsserventry *matocsserv_test_connection(csdbentry *entry, uint32_t ip, uint16_t port,
                                            uint32_t version, bool listed, uint32_t timeoutMs,
                                            bool registrationStarted) {
	auto *eptr = new matocsserventry();
	eptr->mode = ChunkserverConnectionMode::CONNECTED;
	eptr->sock = -1;
	eptr->pdescpos = -1;
	eptr->version = version;
	eptr->servip = ip;
	eptr->servport = port;
	eptr->timeout = timeoutMs;
	eptr->usedspace = eptr->totalspace = eptr->todelusedspace = eptr->todeltotalspace = 0;
	eptr->chunkscount = eptr->todelchunkscount = eptr->errorcounter = 0;
	eptr->rrepcounter = eptr->wrepcounter = eptr->delcounter = 0;
	eptr->load_factor = 0;
	eptr->csdb = entry;
	if (registrationStarted) { eptr->registrationState.begin(false, version); }
	if (entry != nullptr) { entry->eptr = eptr; }
	if (listed) { matocsservList.emplace_back(eptr); }
	return eptr;
}

void matocsserv_test_connection_free(matocsserventry *eptr) {
	if (eptr == nullptr) { return; }
	if (eptr->csdb != nullptr && eptr->csdb->eptr == eptr) { eptr->csdb->eptr = nullptr; }
	const auto position = std::find_if(matocsservList.begin(), matocsservList.end(),
	                                   [eptr](const auto &entry) { return entry.get() == eptr; });
	if (position != matocsservList.end()) {
		if (gRegistrationBudgetCursor == position) { gRegistrationBudgetCursor = matocsservList.end(); }
		matocsservList.erase(position);
		return;
	}
	delete eptr;
}

size_t matocsserv_test_queued_packets(matocsserventry *eptr, uint32_t type) {
	return std::ranges::count_if(eptr->outputPackets, [type](const auto &queued) {
		const uint8_t *data = queued.packet.data();
		uint32_t queuedType = 0;
		get32bit(&data, queuedType);
		return queuedType == type;
	});
}

bool matocsserv_sorted_servers_need_refresh() {
	return gSortedServersNeedsRefresh;
}

void matocsserv_sorted_servers_refresh_done() {
	gSortedServersNeedsRefresh = false;
}

/* replications DB */

// Replication hash parameters
constexpr uint32_t kReplicationHashSize = 256;

// Simple, fast hash for (chunkId, version) pairing.
// Uses XOR mix and a right-shift to spread bits, then maps into the bucket range.
inline uint32_t replicationHash(uint64_t chunkId, uint32_t version) noexcept {
	const uint64_t mix = chunkId ^ static_cast<uint64_t>(version) ^ (chunkId >> 8);

	return static_cast<uint32_t>(mix % kReplicationHashSize);
}

struct ReplicaSourceEntry {
	matocsserventry *src;
};

struct repdst {
	uint64_t chunkId;
	uint32_t chunkVersion;
	ChunkPartType chunkType;
	matocsserventry *destinationCs;
	std::list<std::unique_ptr<ReplicaSourceEntry>> replicaSourceList;
};

static std::list<std::unique_ptr<repdst>> rephash[kReplicationHashSize];

void matocsserv_replication_init() {
	uint32_t hash;

	for (hash = 0; hash < kReplicationHashSize; hash++) { rephash[hash].clear(); }
}

int matocsserv_replication_find(uint64_t chunkId, uint32_t chunkVersion, ChunkPartType chunkType,
                                matocsserventry *dst) {
	uint32_t hash = replicationHash(chunkId, chunkVersion);
	for (const auto &replica : rephash[hash]) {
		if (replica->chunkId == chunkId
				&& replica->chunkVersion == chunkVersion
				&& replica->chunkType == chunkType
				&& replica->destinationCs == dst) {
			return 1;
		}
	}
	return 0;
}

void matocsserv_replication_begin(uint64_t chunkId, uint32_t chunkVersion, ChunkPartType chunkType,
                                  matocsserventry *destination, uint8_t srccnt,
                                  matocsserventry *const *src) {
	if (srccnt == 0) {
		return;
	}

	uint32_t hash = replicationHash(chunkId, chunkVersion);

	std::unique_ptr<ReplicaSourceEntry> replicaSource;

	auto replica = std::make_unique<repdst>();
	replica->chunkId = chunkId;
	replica->chunkVersion = chunkVersion;
	replica->chunkType = chunkType;
	replica->destinationCs = destination;

	for (uint8_t i = 0 ; i < srccnt ; i++) {
		replicaSource = std::make_unique<ReplicaSourceEntry>();
		replicaSource->src = src[i];
		replica->replicaSourceList.push_back(std::move(replicaSource));
		static_cast<matocsserventry *>(src[i])->rrepcounter++;
	}

	rephash[hash].push_back(std::move(replica));
	destination->wrepcounter++;
}

void matocsserv_replication_end(uint64_t chunkId, uint32_t chunkVersion, ChunkPartType chunkType,
                                matocsserventry *destination) {
	uint32_t hash = replicationHash(chunkId, chunkVersion);

	for (auto replicaIt = rephash[hash].begin(); replicaIt != rephash[hash].end();) {
		auto &replica = *replicaIt;
		if (replica->chunkId == chunkId && replica->chunkVersion == chunkVersion &&
		    replica->chunkType == chunkType && replica->destinationCs == destination) {

			for (auto &replicaSource : replica->replicaSourceList) {
				replicaSource->src->rrepcounter--;
			}

			replica->replicaSourceList.clear();
			destination->wrepcounter--;

			replicaIt = rephash[hash].erase(replicaIt);
		} else {
			++replicaIt;
		}
	}
}

void matocsserv_replication_disconnected(matocsserventry *server) {
	for (auto & hash : rephash) {
		// Iterate through the list of replicas in the hash bucket.
		for (auto replicaIterator = hash.begin(); replicaIterator != hash.end();) {
			auto &replica = *replicaIterator;
			if (replica->destinationCs == server) {
				// If the destination server is the one we are disconnecting,
				// remove all sources and the replica itself.
				for (auto &replicaSource : replica->replicaSourceList) {
					replicaSource->src->rrepcounter--;
				}

				replica->replicaSourceList.clear();
				server->wrepcounter--;

				replicaIterator = hash.erase(replicaIterator);
			} else {
				auto replicaSrcIterator = replica->replicaSourceList.begin();
				while (replicaSrcIterator != replica->replicaSourceList.end()) {
					auto &replicaSource = *replicaSrcIterator;
					if (replicaSource->src == server) {
						server->rrepcounter--;
						replicaSrcIterator = replica->replicaSourceList.erase(replicaSrcIterator);
					} else {
						++replicaSrcIterator;
					}
				}
				++replicaIterator;
			}
		}
	}
}

/* replication DB END */
void matocsserv_usagedifference(double *minusage, double *maxusage, uint16_t *usablescount,
                                uint16_t *totalscount) {
	double minspace = 1.0;
	double maxspace = 0.0;
	double space;
	uint32_t chunkserversWithAvailableSpace = 0;
	uint32_t chunkserversAvailable = 0;
	constexpr uint32_t kMaxChunkservers = 65'535;

	for (const auto &eptr : matocsservList) {
		if (eptr->mode != ChunkserverConnectionMode::KILL) {
			if (eptr->totalspace > 0 && eptr->usedspace <= eptr->totalspace) {
				space = (double)(eptr->usedspace) / (double)(eptr->totalspace);
				minspace = std::min(minspace, space);
				maxspace = std::max(maxspace, space);
				chunkserversWithAvailableSpace++;
			}
			chunkserversAvailable++;
		}

		if (chunkserversAvailable >= kMaxChunkservers) { break; }
	}

	if (usablescount) { *usablescount = chunkserversWithAvailableSpace; }

	if (totalscount) { *totalscount = chunkserversAvailable; }

	if (minusage) { *minusage = minspace; }

	if (maxusage) { *maxusage = maxspace; }
}

std::vector<ServerWithUsage> matocsserv_getservers_sorted() {
	std::vector<ServerWithUsage> result;
	for (const auto &eptr : matocsservList) {
		if (eptr->mode != ChunkserverConnectionMode::KILL
				&& eptr->totalspace > 0
				&& eptr->usedspace <= eptr->totalspace) {
			double usage = double(eptr->usedspace) / double(eptr->totalspace);
			result.emplace_back(eptr.get(), usage, eptr->label);
		}
	}

	std::sort(result.begin(), result.end(), [](const ServerWithUsage &u1, const ServerWithUsage &u2){
		return matocsserventry::lessUsedAndLoaded(u1.server, u2.server);
	});

	return result;
}

std::vector<std::pair<matocsserventry *, ChunkPartType>> matocsserv_getservers_for_new_chunk(
    uint8_t goal_id, uint16_t &min_server_count, uint32_t min_server_version) {
	static std::array<ChunkCreationHistory, GoalId::kMax + 1> history;
	GetServersForNewChunk getter;
	const Goal &goal(gFSOperations->getGoalDefinition(goal_id));

	min_server_count = std::numeric_limits<uint16_t>::max();

	for (const auto &eptr : matocsservList) {
		if (eptr->mode != ChunkserverConnectionMode::KILL && eptr->totalspace > 0 &&
		    eptr->usedspace <= eptr->totalspace &&
		    (eptr->totalspace - eptr->usedspace) >= SFSCHUNKSIZE) {

			// A good weight formula will do the following:
			//   * Agree with the chunk balancing algorithm, i.e. avoid creating a distribution which
			//     immediately needs to be re-balanced.
			//   * Be coarse enough that when the cluster is balanced, weights are generally equal.
			//   * Keep weights constant across the cluster for long enough periods
			//     that the 'history' can also do its job.
			//
			// weight = percent free spaces
			const int64_t weight = 1024 * 1024 * (1. - matocsserv_get_usage(eptr.get()));
			getter.addServer(eptr.get(), eptr->label, weight, eptr->version, eptr->load_factor);
		}
	}

	getter.prepareData(history[goal_id]);

	std::vector<matocsserventry *> used_servers, servers;
	std::vector<std::pair<matocsserventry *, ChunkPartType>> ret;

	// At some point in future there might be a need to create chunks with more than one slice.
	// It would be good to clear used servers for each new slice (so we don't exhaust
	// chunkserver pool to fast). But it should be done on the need only basis so
	// we don't use any chunkserver twice if not necessary.
	for (const auto &slice : goal) {
		std::vector<std::pair<matocsserventry *, ChunkPartType>> slice_ret;
		min_server_count =
		    std::min(min_server_count,
		             static_cast<uint16_t>(slice_traits::getNumberOfDataParts(slice.getType())));

		// add parts index permutation here
		std::array<int, Goal::Slice::kMaxPartsCount> shuffle;

		std::iota(shuffle.begin(), shuffle.begin() + slice.size(), 0);

		if (gPrioritizeDataParts) {
			// Move xor parity to the end of a list
			if (slice_traits::isXor(slice)) {
				std::swap(shuffle[0], shuffle[slice.size() - 1]);
			}

			// Shuffle data before parity to prioritize data parts before parity
			// in partial writes
			int data_count = slice_traits::getNumberOfDataParts(slice);
			assert(std::all_of(shuffle.begin(), shuffle.begin() + data_count,
			                   [&slice](int i) {
				                   return slice_traits::isDataPart(
				                       ChunkPartType(slice.getType(), i));
			                   }));
			std::shuffle(shuffle.begin(), shuffle.begin() + data_count,
			             kRandomEngine);
			std::shuffle(shuffle.begin() + data_count,
			             shuffle.begin() + slice.size(), kRandomEngine);
		} else {
			std::shuffle(shuffle.begin(), shuffle.begin() + slice.size(),
			             kRandomEngine);
		}

		uint32_t min_version = std::max({
			slice_traits::isXor(slice) ? kFirstXorVersion : 0,
			slice_traits::isEC(slice) ? kFirstECVersion : 0,
			slice_traits::isEC(slice) && slice_traits::ec::isEC2(slice) ? kEC2Version : 0,
			min_server_version
		});

		int count_full_parts = 0;
		for (int i = 0; i < slice.size(); ++i) {
			servers = getter.chooseServersForLabels(
			        history[goal_id], slice[shuffle[i]],
			        min_version, used_servers);

			if (servers.empty()) {
				continue;
			}

			++count_full_parts;
			for (const auto &server : servers) {
				slice_ret.push_back(std::make_pair(
				        server, ChunkPartType(slice.getType(), shuffle[i])));
			}
		}

		if (count_full_parts < slice_traits::getNumberOfDataParts(slice.getType())) {
			continue; // do not create any parts if servers are missing
		}

		ret.insert(ret.end(), slice_ret.begin(), slice_ret.end());
	}

	return ret;
}

/// Whether a chunkserver may receive a background copy under the given inventory policy.
static bool matocsserv_replication_destination_allowed(const matocsserventry *eptr,
                                                       RegisteringReplicationDestinations policy) {
	if (eptr->chunkRegistrationComplete) { return true; }
	switch (policy) {
	case RegisteringReplicationDestinations::kAllowed:
		return true;
	case RegisteringReplicationDestinations::kQueryableOnly:
		// A peer that cannot answer queries was not asked, so its absence is unproven.
		return matocsserv_can_answer_chunk_queries(eptr);
	case RegisteringReplicationDestinations::kExcluded:
		return false;
	}
	return false;
}

void matocsserv_getservers_lessrepl(const MediaLabel &label, uint32_t min_chunkserver_version,
                                    uint16_t replication_write_limit, const IpCounter &ip_counter,
                                    std::vector<matocsserventry *> &servers, int &total_matching,
                                    int &returned_matching, int &temporarily_unavailable,
                                    RegisteringReplicationDestinations registering) {
	total_matching = 0;
	returned_matching = 0;
	temporarily_unavailable = 0;
	servers.clear();
	for (const auto &eptr : matocsservList) {
		if (eptr->mode == ChunkserverConnectionMode::KILL
				|| eptr->totalspace == 0
				|| eptr->usedspace > eptr->totalspace
				|| (eptr->totalspace - eptr->usedspace) <= (eptr->totalspace / 100)) {
			// Skip full and disconnected chunkservers
			continue;
		}

		if (eptr->version < min_chunkserver_version) {
			continue;
		}

		bool matchesRequestedLabel = false;
		if (label != MediaLabel::kWildcard && eptr->label == label) {
			++total_matching;
			matchesRequestedLabel = true;
		}

		// An unfinished inventory counts like a busy peer: it may become usable soon,
		// so label and fallback decisions keep waiting for it.
		if (eptr->wrepcounter < replication_write_limit &&
		    matocsserv_replication_destination_allowed(eptr.get(), registering)) {
			servers.push_back(eptr.get());
			if (matchesRequestedLabel) {
				++returned_matching;
			}
		} else {
			temporarily_unavailable++;
		}
	}

	std::shuffle(servers.begin(), servers.end(), kRandomEngine);
	std::sort(servers.begin(), servers.end(), matocsserventry::lessUsedAndLoaded);
	if (gAvoidSameIpChunkservers) {
		counting_sort(servers, [&ip_counter](matocsserventry *server) {
			auto it = ip_counter.find(server->servip);
			return it != ip_counter.end() ? it->second : 0;
		});
	}

	if (returned_matching > 0) {
		// Move servers matching the requested label to the front of the servers array
		std::stable_partition(servers.begin(), servers.end(), [&label](matocsserventry* cs) {
			return cs->label == label;
		});
	}
}

const MediaLabel& matocsserv_get_label(matocsserventry* eptr) {
	assert(eptr);
	return eptr->label;
}

double matocsserv_get_usage(matocsserventry* eptr) {
	if (eptr->usedspace > eptr->totalspace) {
		return 1.0;
	}

	return double(eptr->usedspace) / double(eptr->totalspace);
}

void matocsserv_getspace(uint64_t *totalspace,uint64_t *availspace) {
	uint64_t tspace = 0;
	uint64_t uspace = 0;
	for (const auto &eptr : matocsservList) {
		if (eptr->mode != ChunkserverConnectionMode::KILL && eptr->totalspace > 0) {
			tspace += eptr->totalspace;
			uspace += eptr->usedspace;
		}
	}
	*totalspace = tspace;
	*availspace = tspace-uspace;
}

uint16_t matocsserv_get_listen_port() {
	// Resolved through the same getaddrinfo path the listener bound with, so a service name
	// (e.g. from /etc/services) reports the port it actually resolved to at bind time.
	uint16_t port = 0;
	if (tcpresolve(nullptr, gListenPort.c_str(), nullptr, &port, 1) < 0) { return 0; }
	return port;
}

const char* matocsserv_getstrip(matocsserventry *eptr) {
	static const char *empty = "???";
	if (eptr->mode != ChunkserverConnectionMode::KILL && !eptr->serviceStrIp.empty()) {
		return eptr->serviceStrIp.c_str();
	}
	return empty;
}

uint32_t matocsserv_get_servip(matocsserventry *eptr) {
	assert(eptr);
	return eptr->servip;
}

uint16_t matocsserv_get_servport(matocsserventry *eptr) {
	assert(eptr);
	return eptr->servport;
}

int matocsserv_getlocation(matocsserventry *eptr,uint32_t *servip,uint16_t *servport,
		MediaLabel* label) {
	if (eptr->mode != ChunkserverConnectionMode::KILL) {
		*servip = eptr->servip;
		*servport = eptr->servport;
		*label = eptr->label;
		return 0;
	}
	return -1;
}


uint16_t matocsserv_replication_write_counter(matocsserventry *eptr) {
	return eptr->wrepcounter;
}

uint16_t matocsserv_replication_read_counter(matocsserventry *eptr) {
	return eptr->rrepcounter;
}

uint16_t matocsserv_deletion_counter(matocsserventry *eptr) {
	return eptr->delcounter;
}

uint8_t* matocsserv_createpacket(matocsserventry *eptr,uint32_t type,uint32_t size) {
	eptr->outputPackets.emplace_back(PacketHeader(type, size));
	return eptr->outputPackets.back().packet.data() + PacketHeader::kSize;
}

/* for future use */
void matocsserv_got_chunk_checksum(matocsserventry *eptr, const uint8_t *data, uint32_t length) {
	uint64_t chunkid;
	uint32_t version, checksum;
	uint8_t status;
	constexpr uint32_t kChecksumPacketSizeStatusOnly =
	    sizeof(chunkid) + sizeof(version) + sizeof(status);
	constexpr uint32_t kChecksumPacketSizeWithChecksum =
	    sizeof(chunkid) + sizeof(version) + sizeof(checksum);

	if (length != kChecksumPacketSizeStatusOnly && length != kChecksumPacketSizeWithChecksum) {
		safs::log_info("CSTOAN_CHUNK_CHECKSUM - wrong size ({}/13|16)", length);
		eptr->mode = ChunkserverConnectionMode::KILL;
		return;
	}

	passert(data);
	chunkid = get64bit(&data);
	get32bit(&data, version);

	if (length == kChecksumPacketSizeStatusOnly) {
		status = get8bit(&data);
		safs::log_info("({}:{}) chunk: {:016X} calculate checksum status: {}", eptr->serviceStrIp,
		               eptr->servport, chunkid, saunafs_error_string(status));
	} else {
		get32bit(&data, checksum);
		safs::log_info("({}:{}) chunk: {:016X} calculate checksum: {:08X}", eptr->serviceStrIp,
		               eptr->servport, chunkid, checksum);
	}

	(void)version;
}

int matocsserv_send_createchunk(matocsserventry *eptr, uint64_t chunkId, ChunkPartType chunkType,
                                uint32_t chunkVersion, bool needsLock, bool &sentChunkLock) {
	sentChunkLock = false;
	if (eptr->mode != ChunkserverConnectionMode::KILL) {
		eptr->outputPackets.push_back(OutputPacket());
		sassert(eptr->version >= kFirstECVersion);
		if (eptr->version >= kFirstVersionWithChunkserverSideChunkLock && needsLock) {
			// For newer chunkservers, create and lock part
			matocs::createAndLockChunk::serialize(eptr->outputPackets.back().packet, chunkId,
			                                      chunkType, chunkVersion);
			sentChunkLock = true;
		} else {
			// For older chunkservers, create chunk without chunk lock, as they don't support it.
			matocs::createChunk::serialize(eptr->outputPackets.back().packet, chunkId, chunkType,
			                               chunkVersion);
		}
	}

	return 0;
}

void matocsserv_got_createchunk_status(matocsserventry *eptr, const std::vector<uint8_t> &data) {
	uint64_t chunkId;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint8_t status;

	sassert(eptr->version >= kFirstECVersion);
	PacketVersion v;
	deserializePacketVersionNoHeader(data, v);
	sassert(v == cstoma::createChunk::kECChunks);
	cstoma::createChunk::deserialize(data, chunkId, chunkType, status);

	gChunkOperations->gotCreateStatus(eptr, chunkId, chunkType, status);

	if (status != 0) {
		safs::log_info("({}:{}) chunk: {:016X} creation status: {}", eptr->serviceStrIp,
		               eptr->servport, chunkId, saunafs_error_string(status));
	}
}

int matocsserv_send_deletechunk(matocsserventry *eptr, uint64_t chunkId, uint32_t chunkVersion,
		ChunkPartType chunkType) {
	if (eptr->mode != ChunkserverConnectionMode::KILL) {
		eptr->outputPackets.push_back(OutputPacket());
		sassert(eptr->version >= kFirstECVersion);
		matocs::deleteChunk::serialize(eptr->outputPackets.back().packet,
				chunkId, chunkType, chunkVersion);
		eptr->delcounter++;
	}
	return 0;
}

int matocsserv_send_probechunk(matocsserventry *eptr, uint64_t chunkId, ChunkPartType chunkType) {
	if (eptr->mode == ChunkserverConnectionMode::KILL ||
	    eptr->version < kFirstVersionWithChunkserverIdentity) {
		return SAUNAFS_ERROR_ENOTSUP;
	}
	eptr->outputPackets.emplace_back();
	matocs::probeChunk::serialize(eptr->outputPackets.back().packet, chunkId, chunkType);
	return SAUNAFS_STATUS_OK;
}

int matocsserv_send_querychunks(matocsserventry *eptr, uint64_t generation,
                                const std::vector<uint64_t> &chunkIds) {
	if (eptr->mode == ChunkserverConnectionMode::KILL ||
	    eptr->version < kFirstVersionWithChunkserverIdentity) {
		return SAUNAFS_ERROR_ENOTSUP;
	}
	if (chunkIds.size() > kMaxChunksPerQuery) { return SAUNAFS_ERROR_EINVAL; }
	eptr->outputPackets.emplace_back();
	matocs::queryChunks::serialize(eptr->outputPackets.back().packet, generation, chunkIds);
	return SAUNAFS_STATUS_OK;
}

/// The reply to a query. A chunkserver that tells whether its startup scan has ended sends
/// that with the reply; the reply of one that does not names the parts it holds and says nothing
/// about a part it does not name.
void matocsserv_got_querychunks(matocsserventry *eptr, const std::vector<uint8_t> &data,
                                SteadyTimePoint now) {
	if (eptr->csdb == nullptr) {
		safs::log_warn("chunk query reply from an unregistered chunkserver");
		eptr->mode = ChunkserverConnectionMode::KILL;
		return;
	}
	PacketVersion v;
	deserializePacketVersionNoHeader(data, v);

	uint64_t generation = 0;
	std::vector<uint64_t> queriedChunkIds;
	std::vector<ChunkWithVersionAndType> found;
	std::vector<ChunkWithType> busy;
	uint8_t discoveryReady = 0;
	if (v == cstoma::queryChunks::kWithDiscoveryStatus) {
		cstoma::queryChunks::deserialize(data, generation, queriedChunkIds, found, busy,
		                                 discoveryReady);
	} else {
		cstoma::queryChunks::deserialize(data, generation, queriedChunkIds, found, busy);
	}
	gChunkOperations->gotChunkQueryAnswer(eptr, generation, queriedChunkIds, found, busy,
	                                      discoveryReady != 0);
	// Identity backends validate and publish their own query evidence.
	if (gChunkOperations->requestsChunkserverIdentity()) { return; }

	std::unordered_set<uint64_t> busyIds;
	for (const auto &chunk : busy) { busyIds.insert(chunk.id); }

	// Acknowledge only found parts; outstanding-ID removal scans at most 128 entries.
	for (const auto &chunk : found) {
		auto refreshIter = eptr->diskStateRefreshes.find(chunk.id);
		if (refreshIter == eptr->diskStateRefreshes.end() || generation == 0 ||
		    refreshIter->second.generation != generation) {
			continue;
		}
		std::erase(refreshIter->second.parts, chunk.type);
		refreshIter->second.nextPart = 0;
		if (refreshIter->second.parts.empty()) {
			matocsserv_erase_disk_state_refresh(eptr, chunk.id);
		}
	}

	for (const auto chunkId : queriedChunkIds) {
		auto refreshIter = eptr->diskStateRefreshes.find(chunkId);
		if (refreshIter != eptr->diskStateRefreshes.end() && generation != 0 &&
		    refreshIter->second.generation == generation) {
			// Missing types may be locked, even if other parts of this chunk were found.
			matocsserv_retry_disk_state_refresh(eptr, chunkId, now);
		}
	}

	// Clear matching refreshes before applying reports: stale replies can queue another.
	// Late positive locations remain useful after their query attempt expires.
	if (!found.empty()) { gChunkOperations->serverHasChunks(eptr, found); }
	for (const auto chunkId : queriedChunkIds) {
		auto queryIter = gPendingChunkQueries.find(chunkId);
		if (queryIter == gPendingChunkQueries.end() || queryIter->second.generation != generation) {
			continue;
		}
		// A duplicate or unsolicited reply cannot retire another peer's target.
		if (eptr->pendingLocationQueries.erase(chunkId) == 0) { continue; }
		const bool partBusy = busyIds.contains(chunkId);
		const bool scanning =
		    v == cstoma::queryChunks::kWithDiscoveryStatus && discoveryReady == 0 && !partBusy;
		matocsserv_retire_chunk_query_target(chunkId, queryIter->second,
		                                     discoveryReady == 0 || partBusy, scanning);
	}
}

int matocsserv_send_maintenance_fence(matocsserventry *eptr, uint64_t epoch) {
	if (eptr->mode == ChunkserverConnectionMode::KILL ||
	    eptr->version < kFirstVersionWithMaintenanceFence) {
		return SAUNAFS_ERROR_ENOTSUP;
	}
	eptr->outputPackets.emplace_back();
	matocs::maintenanceFence::serialize(eptr->outputPackets.back().packet, epoch);
	return SAUNAFS_STATUS_OK;
}

void matocsserv_got_maintenance_fence(matocsserventry *eptr, const std::vector<uint8_t> &data) {
	uint64_t epoch;
	uint8_t status;

	PacketVersion v;
	deserializePacketVersionNoHeader(data, v);
	if (v != cstoma::maintenanceFence::kDefault) {
		throw IncorrectDeserializationException("unsupported maintenance fence packet version");
	}
	cstoma::maintenanceFence::deserialize(data, epoch, status);
	gChunkOperations->maintenanceFenceAnswered(eptr, epoch, status);
}

void matocsserv_got_probechunk_status(matocsserventry *eptr, const std::vector<uint8_t> &data) {
	uint64_t chunkId;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint32_t chunkVersion;
	uint8_t status;

	PacketVersion v;
	deserializePacketVersionNoHeader(data, v);
	if (v != cstoma::probeChunk::kDefault) {
		throw IncorrectDeserializationException("unsupported probe chunk packet version");
	}
	cstoma::probeChunk::deserialize(data, chunkId, chunkType, chunkVersion, status);
	gChunkOperations->gotProbeStatus(eptr, chunkId, chunkType, chunkVersion, status);
}

void matocsserv_got_deletechunk_status(matocsserventry *eptr, const std::vector<uint8_t>& data) {
	uint64_t chunkId;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint8_t status;

	sassert(eptr->version >= kFirstECVersion);
	PacketVersion v;
	deserializePacketVersionNoHeader(data, v);
	sassert(v == cstoma::deleteChunk::kECChunks);
	cstoma::deleteChunk::deserialize(data, chunkId, chunkType, status);

	gChunkOperations->gotDeleteStatus(eptr, chunkId, chunkType, status);
	eptr->delcounter--;
	if (status != 0) {
		safs::log_info("({}:{}) chunk: {:016X} deletion status: {}", eptr->serviceStrIp,
		               eptr->servport, chunkId, saunafs_error_string(status));
	}
}

int matocsserv_send_sau_replicatechunk(matocsserventry *eptr, uint64_t chunkid, uint32_t version, ChunkPartType type,
		const std::vector<matocsserventry*> &sourcePointers, const std::vector<ChunkPartType> &sourceTypes) {
	if (matocsserv_replication_find(chunkid, version, type, eptr)) {
		return -1;
	}
	if (sourcePointers.size() != sourceTypes.size()) {
		safs::log_err("Inconsistent arguments for sau_replicatechunk ({} != {})",
		              sourcePointers.size(), sourceTypes.size());
		return -1;
	}
	if (eptr->mode == ChunkserverConnectionMode::KILL) {
		return 0;
	}
	for (auto source : sourcePointers) {
		if (source->mode == ChunkserverConnectionMode::KILL) {
			return 0;
		}
	}

	sassert(eptr->version >= kFirstECVersion);
	std::vector<ChunkTypeWithAddress> sources;
	for (size_t i = 0; i < sourcePointers.size(); ++i) {
		matocsserventry *src = sourcePointers[i];
		sources.emplace_back(NetworkAddress(src->servip, src->servport), sourceTypes[i],
		                     src->version);
	}
	eptr->outputPackets.emplace_back();
	matocs::replicateChunk::serialize(eptr->outputPackets.back().packet, chunkid, version, type,
	                                  sources);

	matocsserv_replication_begin(chunkid, version, type,
			eptr, sourcePointers.size(), sourcePointers.data());
	return 0;
}

void matocsserv_got_replicatechunk_status(matocsserventry *eptr, const std::vector<uint8_t> &data,
		 uint32_t /*packetType*/) {
	uint64_t chunkId;
	uint32_t chunkVersion;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint8_t status;

	PacketVersion v;
	deserializePacketVersionNoHeader(data, v);
	sassert(v == cstoma::replicateChunk::kECChunks);
	cstoma::replicateChunk::deserialize(data, chunkId, chunkType, status, chunkVersion);

	matocsserv_replication_end(chunkId, chunkVersion, chunkType, eptr);
	gChunkOperations->gotReplicateStatus(eptr, chunkId, chunkVersion, chunkType, status);
	if (status != 0 && status != SAUNAFS_ERROR_WAITING) {
		safs::log_info("({}:{}) chunk: {:016X} replication status: {}", eptr->serviceStrIp,
		               eptr->servport, chunkId, saunafs_error_string(status));
	}
}

int matocsserv_send_chunklock(matocsserventry *eptr, uint64_t chunkId, uint32_t chunkVersion,
                              ChunkPartType chunkType, bool needsLock, bool &sentChunkLock) {
	sentChunkLock = false;
	if (eptr->mode != ChunkserverConnectionMode::KILL) {
		sassert(eptr->version >= kFirstECVersion);
		if (eptr->version >= kFirstVersionWithChunkserverSideChunkLock && needsLock) {
			eptr->outputPackets.emplace_back();
			if (gChunkOperations && gChunkOperations->sendsVersionedChunkLocks() &&
			    eptr->version >= kFirstVersionWithVersionedChunkLock) {
				matocs::chunkLock::serialize(eptr->outputPackets.back().packet, chunkId, chunkType,
				                             chunkVersion);
			} else {
				matocs::chunkLock::serialize(eptr->outputPackets.back().packet, chunkId, chunkType);
			}
			sentChunkLock = true;
		}
		// For older chunkservers or if lock is not needed, we don't send chunk lock packet, as they
		// don't support it or it's not needed.
	}
	return 0;
}

void matocsserv_got_chunklock_status(matocsserventry *eptr, const std::vector<uint8_t> &data) {
	uint64_t chunkId;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint8_t status;

	sassert(eptr->version >= kFirstECVersion);
	PacketVersion v;
	deserializePacketVersionNoHeader(data, v);
	sassert(v == cstoma::chunkLock::kECChunks);
	cstoma::chunkLock::deserialize(data, chunkId, chunkType, status);

	gChunkOperations->gotChunkLockStatus(eptr, chunkId, chunkType, status);
	if (status != SAUNAFS_STATUS_OK) {
		safs::log_info("({}:{}) chunk: {:016X} chunk lock status: {}", eptr->serviceStrIp,
		               eptr->servport, chunkId, saunafs_error_string(status));
	}
}

void matocsserv_got_unused_lock_release(matocsserventry *eptr, const std::vector<uint8_t> &data) {
	uint64_t chunkId = 0;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint32_t chunkVersion = 0;
	uint32_t lockId = 0;
	uint8_t result = 0;
	cstoma::releaseUnusedChunkLock::deserialize(data, chunkId, chunkType, chunkVersion, lockId,
	                                            result);
	chunk_got_unused_lock_release(eptr, chunkId, chunkVersion, chunkType, lockId, result);
}

void matocsserv_got_writeend_status(matocsserventry *eptr, const std::vector<uint8_t> &data) {
	uint64_t chunkId;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint8_t status;

	sassert(eptr->version >= kFirstECVersion);
	PacketVersion v;
	deserializePacketVersionNoHeader(data, v);
	sassert(v == cstoma::writeEndStatus::kECChunks);
	cstoma::writeEndStatus::deserialize(data, chunkId, chunkType, status);

	gChunkOperations->gotWriteEndStatus(eptr, chunkId, chunkType, status);
	if (status != SAUNAFS_STATUS_OK) {
		safs::log_info("({}:{}) chunk: {:016X} chunk write end status: {}", eptr->serviceStrIp,
		               eptr->servport, chunkId, saunafs_error_string(status));
	}
}

int matocsserv_send_chunkunlock(matocsserventry *eptr, uint64_t chunkId, ChunkPartType chunkType) {
	if (eptr->mode != ChunkserverConnectionMode::KILL) {
		sassert(eptr->version >= kFirstECVersion);
		if (eptr->version >= kFirstVersionWithChunkserverSideChunkLock) {
			eptr->outputPackets.emplace_back();
			matocs::chunkUnlock::serialize(eptr->outputPackets.back().packet, chunkId, chunkType);
		}
		// For older chunkservers, we don't send chunk unlock packet, as they don't support it.
	}
	return 0;
}

bool matocsserv_can_release_unused_chunk_lock(const matocsserventry *eptr) {
	return eptr->mode != ChunkserverConnectionMode::KILL &&
	       eptr->version >= kFirstVersionWithUnusedChunkLockRelease;
}

void matocsserv_send_release_unused_chunk_lock(matocsserventry *eptr, uint64_t chunkId,
                                               uint32_t chunkVersion, ChunkPartType chunkType,
                                               uint32_t lockId) {
	if (!matocsserv_can_release_unused_chunk_lock(eptr)) { return; }
	eptr->outputPackets.emplace_back();
	matocs::releaseUnusedChunkLock::serialize(eptr->outputPackets.back().packet, chunkId, chunkType,
	                                          chunkVersion, lockId);
}

int matocsserv_send_setchunkversion(matocsserventry *eptr, uint64_t chunkId, uint32_t newVersion,
		uint32_t chunkVersion, ChunkPartType chunkType, bool needsLock, bool &sentChunkLock) {
	sentChunkLock = false;
	if (eptr->mode != ChunkserverConnectionMode::KILL) {
		eptr->outputPackets.emplace_back();
		sassert(eptr->version >= kFirstECVersion);
		if (eptr->version >= kFirstVersionWithChunkserverSideChunkLock && needsLock) {
			// For newer chunkservers, set version with chunk lock
			matocs::setVersionAndLock::serialize(eptr->outputPackets.back().packet, chunkId,
			                                     chunkType, chunkVersion, newVersion);
			sentChunkLock = true;
		} else {
			// For older chunkservers or if lock is not needed, set version without chunk lock, as
			// they don't support it or it's not needed.
			matocs::setVersion::serialize(eptr->outputPackets.back().packet, chunkId, chunkType,
			                              chunkVersion, newVersion);
		}
	}
	return 0;
}

void matocsserv_got_setchunkversion_status(matocsserventry *eptr,
		const std::vector<uint8_t>& data) {
	uint64_t chunkId;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint8_t status;

	sassert(eptr->version >= kFirstECVersion);
	PacketVersion v;
	deserializePacketVersionNoHeader(data, v);
	sassert(v == cstoma::setVersion::kECChunks);
	cstoma::setVersion::deserialize(data, chunkId, chunkType, status);

	gChunkOperations->gotSetVersionStatus(eptr, chunkId, chunkType, status);
	if (status != 0) {
		safs::log_info("({}:{}) chunk: {:016X} set version status: {}",
				eptr->serviceStrIp, eptr->servport, chunkId, saunafs_error_string(status));
	}
}

int matocsserv_send_duplicatechunk(matocsserventry *eptr, uint64_t newChunkId,
                                   uint32_t newChunkVersion, ChunkPartType chunkType,
                                   uint64_t chunkId, uint32_t chunkVersion, bool needsLock,
                                   bool &sentChunkLock) {
	sentChunkLock = false;
	if (eptr->mode == ChunkserverConnectionMode::KILL) { return 0; }

	OutputPacket outPacket;
	sassert(eptr->version >= kFirstECVersion);
	if (eptr->version >= kFirstVersionWithChunkserverSideChunkLock && needsLock) {
		// For newer chunkservers, duplicate with chunk lock
		matocs::duplicateAndLockChunk::serialize(outPacket.packet, newChunkId, newChunkVersion,
		                                         chunkType, chunkId, chunkVersion);
		sentChunkLock = true;
	} else {
		// For older chunkservers, duplicate without chunk lock, as they don't support it.
		matocs::duplicateChunk::serialize(outPacket.packet, newChunkId, newChunkVersion, chunkType,
		                                  chunkId, chunkVersion);
	}
	eptr->outputPackets.push_back(std::move(outPacket));
	return 0;
}

void matocsserv_got_duplicatechunk_status(matocsserventry* eptr, const std::vector<uint8_t>& data) {
	uint64_t chunkId;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint8_t status;

	sassert(eptr->version >= kFirstECVersion);
	PacketVersion v;
	deserializePacketVersionNoHeader(data, v);
	sassert(v == cstoma::duplicateChunk::kECChunks);
	cstoma::duplicateChunk::deserialize(data, chunkId, chunkType, status);

	gChunkOperations->gotDuplicateStatus(eptr, chunkId, chunkType, status);
	if (status != 0) {
		safs::log_info("({}:{}) chunk: {:016X}, type: {} duplication status: {}",
		               eptr->serviceStrIp, eptr->servport, chunkId, chunkType.getId(),
		               saunafs_error_string(status));
	}
}

void matocsserv_send_truncatechunk(matocsserventry* eptr, uint64_t chunkid, ChunkPartType chunkType, uint32_t length,
		uint32_t newVersion,uint32_t oldVersion) {
	if (eptr->mode == ChunkserverConnectionMode::KILL) {
		return;
	}

	sassert(eptr->version >= kFirstECVersion);
	eptr->outputPackets.emplace_back();
	matocs::truncateChunk::serialize(eptr->outputPackets.back().packet, chunkid, chunkType, length,
	                                 newVersion, oldVersion);
}

void matocsserv_got_sau_truncatechunk_status(matocsserventry *eptr,
		const std::vector<uint8_t>& data) {
	uint64_t chunkId;
	ChunkPartType chunkType;
	uint8_t status;
	PacketVersion v;

	deserializePacketVersionNoHeader(data, v);
	if (v == cstoma::truncate::kECChunks) {
		cstoma::truncate::deserialize(data, chunkId, chunkType, status);
	} else {
		legacy::ChunkPartType legacy_type;
		cstoma::truncate::deserialize(data, chunkId, legacy_type, status);
		chunkType = legacy_type;
	}

	gChunkOperations->gotTruncateStatus(eptr, chunkId, chunkType, status);
	if (status!=0) {
		safs::log_info("({}:{}) chunk: {:016X}, type: {:08X} truncate status: {}",
		               eptr->serviceStrIp, eptr->servport, chunkId, chunkType.getId(),
		               saunafs_error_string(status));
	}
}

int matocsserv_send_duptruncchunk(matocsserventry* eptr, uint64_t newChunkId, uint32_t newChunkVersion,
		ChunkPartType chunkType, uint64_t chunkId, uint32_t chunkVersion, uint32_t newChunkLength) {
	if (eptr->mode == ChunkserverConnectionMode::KILL) {
		return 0;
	}

	OutputPacket outPacket;
	sassert(eptr->version >= kFirstECVersion);
	matocs::duptruncChunk::serialize(outPacket.packet, newChunkId, newChunkVersion, chunkType,
	                                 chunkId, chunkVersion, newChunkLength);

	eptr->outputPackets.push_back(std::move(outPacket));
	return 0;
}

void matocsserv_got_duptruncchunk_status(matocsserventry* eptr, const std::vector<uint8_t>& data) {
	uint64_t chunkId;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint8_t status;

	sassert(eptr->version >= kFirstECVersion);
	PacketVersion v;
	deserializePacketVersionNoHeader(data, v);
	sassert(v == cstoma::duptruncChunk::kECChunks);
	cstoma::duptruncChunk::deserialize(data, chunkId, chunkType, status);

	gChunkOperations->gotDuptruncStatus(eptr, chunkId, chunkType, status);
	if (status != 0) {
		safs::log_info("({}:{}) chunk: {:016X}, type: {} duplication with truncate status: {}",
		               eptr->serviceStrIp, eptr->servport, chunkId, chunkType.getId(),
		               saunafs_error_string(status));
	}
}

/// Answers the host registration; deferred until the identity reply arrives when one was
/// requested, so the chunkserver sends nothing else before its identity is known.
void matocsserv_send_register_host_response(matocsserventry *eptr) {
	if (eptr->version < kFirstVersionWithClusterId) { return; }

	OutputPacket outPacket;
	matocs::registerHost::serialize(outPacket.packet, SAUNAFS_STATUS_OK, SAUNAFS_VERSHEX,
	                                gClusterId);
	eptr->outputPackets.push_back(std::move(outPacket));

	// Identity-registered connections deliberately send no inventory. For a regular
	// pull-capable connection, start the inventory stream only after the host response.
	if (!gChunkOperations->requestsChunkserverIdentity() &&
	    eptr->version >= kFirstVersionWithPullChunkRegistration) {
		eptr->pullRegistration = true;

		// With a budget configured, clamp each bulk to one budget window.
		// Keep the negotiated size for the session, including across reloads.
		eptr->pullBulkSize =
		    gChunkRegistrationChunksPerSecond == 0
		        ? gChunkRegistrationBulkSize
		        : std::min(gChunkRegistrationBulkSize, gChunkRegistrationChunksPerSecond);

		// Defer budgeted initial credits until REGISTER_SPACE confirms pull
		// ordering, so forced-push streams cannot consume them.
		// Without a budget, grant the initial bulk allowance immediately.
		const uint32_t initialCredits =
		    gChunkRegistrationChunksPerSecond == 0 ? gChunkRegistrationMaxBulksInFlightPerCs : 0;
		if (initialCredits == 0) {
			eptr->pullInitialCreditsPending = gChunkRegistrationMaxBulksInFlightPerCs;
		}

		OutputPacket startPacket;
		matocs::registerChunksStart::serialize(startPacket.packet, eptr->pullBulkSize,
		                                       initialCredits);
		eptr->outputPackets.push_back(std::move(startPacket));

		// Registration is now in progress; hold background metadata dumps.
		gTimeoutSinceLastChunkRegistration = Timeout(kTimeoutForChunkRegistration);
	}

	// Ask the newly registered chunkserver about all pending location queries.
	if (!gChunkOperations->requestsChunkserverIdentity() &&
	    matocsserv_can_answer_chunk_queries(eptr) && !gPendingChunkQueries.empty()) {
		std::unordered_map<uint64_t, std::vector<uint64_t>> idsByGeneration;
		for (auto &[chunkId, query] : gPendingChunkQueries) {
			// The regular flush includes this peer for queries not sent yet.
			if (query.generation == 0) { continue; }
			if (!eptr->pendingLocationQueries.insert(chunkId).second) { continue; }
			idsByGeneration[query.generation].push_back(chunkId);
			++query.outstandingReplies;
		}

		// Keep query generations separate and split each group to fit the packet limit.
		for (const auto &[generation, chunkIds] : idsByGeneration) {
			for (const auto &idGroup : matocsserv_split_chunk_query_ids(chunkIds)) {
				OutputPacket outPacket;
				matocs::queryChunks::serialize(outPacket.packet, generation, idGroup);
				eptr->outputPackets.push_back(std::move(outPacket));
			}
		}
	}
}

void matocsserv_register_host(matocsserventry *eptr, uint32_t version, uint32_t servip,
                              uint16_t servport, uint32_t timeout, const std::string &clusterId) {
	eptr->version  = version;
	eptr->servip   = servip;
	eptr->servport = servport;
	eptr->timeout  = timeout;

	if (eptr->version < kFirstECVersion) {
		safs::log_err(
		    "SAU_CSTOMA_REGISTER_HOST received too old version: {} (minimum supported version is {})",
		    saunafsVersionToString(eptr->version), saunafsVersionToString(kFirstECVersion));
		eptr->mode = ChunkserverConnectionMode::KILL;
		return;
	}

	// A backend that records copies by chunkserver identity cannot serve a peer that predates the
	// identity exchange: it would register without one and still send an inventory, which
	// materializes chunks the shared records know nothing about.
	if (gChunkOperations->requestsChunkserverIdentity() &&
	    eptr->version < kFirstVersionWithChunkserverIdentity) {
		safs::log_err(
		    "SAU_CSTOMA_REGISTER_HOST received version {}, but this metadata backend needs "
		    "chunkserver version {} or newer",
		    saunafsVersionToString(eptr->version),
		    saunafsVersionToString(kFirstVersionWithChunkserverIdentity));
		eptr->mode = ChunkserverConnectionMode::KILL;
		return;
	}

	if (eptr->version >= kFirstVersionWithClusterId) {
		if (clusterId.empty()) {
			safs::log_err("SAU_CSTOMA_REGISTER_HOST received empty cluster ID");
			eptr->mode = ChunkserverConnectionMode::KILL;
			return;
		}

		if (clusterId != gClusterId) {
			safs::log_err(
			    "SAU_CSTOMA_REGISTER_HOST received mismatched cluster ID: expected {}, got {}",
			    gClusterId, clusterId);
			eptr->mode = ChunkserverConnectionMode::KILL;
			return;
		}
	}

	if (eptr->timeout < kMinRegisterTimeoutMs) {
		safs::log_info(
		    "SAU_CSTOMA_REGISTER communication timeout too small ({} milliseconds - should be at least 10 milliseconds)",
		    eptr->timeout);
		eptr->mode = ChunkserverConnectionMode::KILL;
		return;
	}

	if (eptr->servip == 0) { tcpgetpeer(eptr->sock, &(eptr->servip), nullptr); }

	eptr->serviceStrIp = ipToString(eptr->servip);

	if (isLoopbackAddress(eptr->servip)) {
		safs::log_warn("Chunkserver loopback IP addresses are experimental; consider assigning a non-loopback IP address to chunkserver (via /etc/hosts or some other way)");
	}

	if (csdb_new_connection(eptr->servip, eptr->servport, eptr) < 0) {
		safs::log_warn("chunk-server already connected !!!");
		eptr->mode = ChunkserverConnectionMode::KILL;
		return;
	}

	eptr->csdb = csdb_find(eptr->servip, eptr->servport);

	safs::log_info("chunkserver register begin (packet version: 5) - ip: {}, port: {}",
	               eptr->serviceStrIp, eptr->servport);

	if (!eptr->registrationState.begin(gChunkOperations->requestsChunkserverIdentity(),
	                                   eptr->version)) {
		safs::log_warn("chunkserver sent duplicate host registration");
		eptr->mode = ChunkserverConnectionMode::KILL;
		return;
	}

	// Initialize chunk-registration tracking after accepting the host.
	++gChunkQueryConnectionGeneration;
	eptr->registrationChunksSeen = false;
	eptr->chunkRegistrationComplete = false;
	eptr->pullRegistration = false;
	eptr->pullBulkSize = 0;
	eptr->resetRegistrationCredits();
	if (!gChunkOperations->requestsChunkserverIdentity()) {
		eptr->incompleteInventory.begin(eptr->version >= kFirstVersionWithChunkLocationQuery);
	}

	if (eptr->registrationState.identityPending()) {
		safs::log_info("requesting chunkserver identity from {}:{}", eptr->serviceStrIp,
		               eptr->servport);
		OutputPacket outPacket;
		matocs::requestChunkserverId::serialize(outPacket.packet);
		eptr->outputPackets.push_back(std::move(outPacket));
		return;
	}

	matocsserv_send_register_host_response(eptr);
}

static void matocsserv_log_registration_space(const matocsserventry *eptr) {
	double us = (double)(eptr->usedspace) / kBytesPerGiB;
	double ts = (double)(eptr->totalspace) / kBytesPerGiB;
	safs::log_info(
	    "chunkserver registration space report received - ip: {}, port: {}, usedspace: {} ({:.2f} GiB), totalspace: {} ({:.2f} GiB)",
	    eptr->serviceStrIp, eptr->servport, eptr->usedspace, us, eptr->totalspace, ts);
}

void matocsserv_space(matocsserventry *eptr, const uint8_t *data, uint32_t length) {
	if (length != kSpacePktUsedTotal && length != kSpacePktWithToDelSpace &&
	    length != kSpacePktWithCountsAndToDel) {
		safs::log_info("CSTOMA_SPACE - wrong size ({}/{}|{}|{})", length, kSpacePktUsedTotal,
		               kSpacePktWithToDelSpace, kSpacePktWithCountsAndToDel);
		eptr->mode = ChunkserverConnectionMode::KILL;
		return;
	}

	passert(data);
	eptr->usedspace = get64bit(&data);
	eptr->totalspace = get64bit(&data);

	// Optional counts present only in the 40-byte variant
	if (length == kSpacePktWithCountsAndToDel) { get32bit(&data, eptr->chunkscount); }

	// To-delete space fields present in 32- and 40-byte variants
	if (length >= kSpacePktWithToDelSpace) {
		eptr->todelusedspace = get64bit(&data);
		eptr->todeltotalspace = get64bit(&data);
		if (length == kSpacePktWithCountsAndToDel) { get32bit(&data, eptr->todelchunkscount); }
	}
}

/// Protocol eligibility for client discovery and targeted disk-state refreshes.
/// Registration completion does not remove query support.
static bool matocsserv_can_answer_chunk_queries(const matocsserventry *eptr) {
	return eptr->mode == ChunkserverConnectionMode::CONNECTED && eptr->csdb != nullptr &&
	       !eptr->registrationState.identityPending() &&
	       eptr->version >= kFirstVersionWithChunkLocationQuery;
}

bool matocsserv_has_incomplete_chunk_registration() {
	return gIncompleteChunkInventories != 0 && !gChunkOperations->requestsChunkserverIdentity();
}

uint64_t matocsserv_get_chunk_query_connection_generation() {
	return gChunkQueryConnectionGeneration;
}

bool ChunkMutationDiscovery::requiresQuery(const ChunkMutationPlan &plan, bool inventoryIncomplete,
                                           uint64_t currentConnectionGeneration) {
	const bool missingLocations =
	    plan.status == SAUNAFS_ERROR_CHUNKLOST || plan.status == SAUNAFS_ERROR_NOCHUNKSERVERS;
	const bool versionMove =
	    plan.targetChunkId == plan.chunkId && plan.targetVersion > plan.chunkVersion;

	// Parity truncation needs client-side zeroing, even if its write start would
	// reuse the current version. Confirm locations before authorizing that work.
	const bool clientAssistedTruncate = plan.status == SAUNAFS_ERROR_NOTPOSSIBLE;
	if (!inventoryIncomplete || plan.chunkId == 0 ||
	    (!missingLocations && !versionMove && !clientAssistedTruncate)) {
		return false;
	}
	// Scan-only fallback is for a freshly planned ordinary write. Failed plans
	// and truncates still need confirmation, including client-assisted EC zeroing.
	const bool scanFallback = scanWaitExpired && plan.isVersionChangingWrite();
	if ((complete || scanFallback) && chunkId == plan.chunkId && version == plan.chunkVersion &&
	    connectionGeneration == currentConnectionGeneration) {
		return false;
	}
	*this = {plan.chunkId, plan.chunkVersion, currentConnectionGeneration, false};
	return true;
}

// Allow three default retry periods for promptly detected failovers. This is
// not a bound on failure detection, connection attempts, or configured overrides.
static constexpr auto kPromotionVersionChangeDelay =
    std::chrono::seconds(3 * kDefaultChunkserverMasterReconnectionDelaySeconds);
static PromotionMutationGuard gPromotionMutationGuard;

bool PromotionMutationGuard::blocks(const ChunkMutationPlan &plan, SteadyTimePoint now) const {
	if (now >= deadline_ || plan.chunkId == 0) { return false; }
	if (firstNewChunkId_ != 0 && plan.chunkId >= firstNewChunkId_) { return false; }
	if (plan.status == SAUNAFS_ERROR_NOTPOSSIBLE) { return true; }
	return plan.status == SAUNAFS_STATUS_OK && plan.targetChunkId == plan.chunkId &&
	       plan.targetVersion > plan.chunkVersion;
}

void matocsserv_start_promotion_mutation_guard() {
	if (gChunkOperations->requestsChunkserverIdentity()) { return; }
	// IDs allocated after activation have no old replicas waiting to reconnect.
	const uint64_t firstNewChunkId =
	    gChunkIdGenerator->isStrictlyMonotonic() ? chunk_get_next_id() : 0;
	gPromotionMutationGuard.start(kPromotionVersionChangeDelay, firstNewChunkId);
	safs::log_info("existing-chunk version changes held for {} s after master activation",
	               kPromotionVersionChangeDelay.count());
}

uint8_t matocsserv_check_mutation_discovery(const ChunkMutationPlan &plan,
                                            ChunkMutationDiscovery &discovery) {
	// Refuse before starting mutation discovery so this bounded wait cannot
	// consume the mount's last ordinary retry before a LOCKED response arrives.
	if (!gChunkOperations->requestsChunkserverIdentity() && gPromotionMutationGuard.blocks(plan)) {
		return SAUNAFS_ERROR_NOTDONE;
	}

	// Ending the last inventory cannot confirm an unanswered attempt. Refuse
	// that request conservatively; a fresh request uses the current inventory.
	const bool unanswered = discovery.chunkId != 0 && !discovery.complete;
	const bool inventoryIncomplete = matocsserv_has_incomplete_chunk_registration();
	if (!inventoryIncomplete && !unanswered) {
		return SAUNAFS_STATUS_OK;
	}

	// A full goal on current destinations makes any unreported copy extra,
	// including one a modern peer has not found during its scan yet.
	if (inventoryIncomplete && chunk_mutation_has_full_goal(plan)) { return SAUNAFS_STATUS_OK; }

	// A legacy peer cannot confirm the missing parts of an under-goal mutation.
	if (gUnqueryableChunkInventories != 0) {
		discovery.complete = false;
		discovery.scanWaitExpired = false;
	}

	return discovery.requiresQuery(plan, inventoryIncomplete || unanswered,
	                               gChunkQueryConnectionGeneration)
	           ? SAUNAFS_ERROR_NOCHUNKSERVERS
			   : SAUNAFS_STATUS_OK;
}

bool matocsserv_refresh_chunk_disk_state(matocsserventry *server, uint64_t chunkId,
                                         ChunkPartType partType) {
	// Identity backends own query generations and validate their own disk evidence.
	if (gChunkOperations->requestsChunkserverIdentity()) { return true; }

	if (!matocsserv_can_answer_chunk_queries(server)) { return false; }

	auto [iter, inserted] = server->diskStateRefreshes.try_emplace(chunkId);
	auto &refresh = iter->second;

	if (inserted) {
		if (server->diskStateRefreshes.size() == 1) {
			server->diskStateRefreshHead = chunkId;
			refresh.previousPendingId = refresh.nextPendingId = chunkId;
		} else {
			auto &head = server->diskStateRefreshes.at(server->diskStateRefreshHead);
			auto &tail = server->diskStateRefreshes.at(head.previousPendingId);
			refresh.previousPendingId = head.previousPendingId;
			refresh.nextPendingId = server->diskStateRefreshHead;
			tail.nextPendingId = chunkId;
			head.previousPendingId = chunkId;
		}
		if (!server->diskStateRefreshPosition) {
			server->diskStateRefreshPosition =
			    gDiskStateRefreshServers.insert(gDiskStateRefreshServers.end(), server);
		}
	}

	if (std::find(refresh.parts.begin(), refresh.parts.end(), partType) == refresh.parts.end()) {
		refresh.parts.push_back(partType);
	}
	return true;
}

static void matocsserv_deactivate_disk_state_refreshes(matocsserventry *server) {
	if (server->diskStateRefreshPosition) {
		gDiskStateRefreshServers.erase(*server->diskStateRefreshPosition);
		server->diskStateRefreshPosition.reset();
	}
}

static void matocsserv_erase_disk_state_refresh(matocsserventry *server, uint64_t chunkId) {
	auto iter = server->diskStateRefreshes.find(chunkId);
	sassert(iter != server->diskStateRefreshes.end());
	auto &refresh = iter->second;

	// Unlink while the record and its neighbors are still in the map.
	if (server->diskStateRefreshes.size() == 1) {
		server->diskStateRefreshHead = 0;
	} else {
		auto &previous = server->diskStateRefreshes.at(refresh.previousPendingId);
		auto &next = server->diskStateRefreshes.at(refresh.nextPendingId);
		previous.nextPendingId = refresh.nextPendingId;
		next.previousPendingId = refresh.previousPendingId;

		if (server->diskStateRefreshHead == chunkId) {
			server->diskStateRefreshHead = refresh.nextPendingId;
		}
	}

	if (refresh.generation != 0) { std::erase(server->diskStateRefreshOutstanding, chunkId); }
	server->diskStateRefreshes.erase(iter);

	// An empty backlog no longer needs a turn in the active-peer scheduler.
	if (server->diskStateRefreshes.empty()) { matocsserv_deactivate_disk_state_refreshes(server); }
}

static void matocsserv_retry_disk_state_refresh(matocsserventry *server, uint64_t chunkId,
                                                SteadyTimePoint now) {
	auto &refresh = server->diskStateRefreshes.at(chunkId);
	std::erase(server->diskStateRefreshOutstanding, chunkId);
	refresh.generation = 0;
	refresh.nextPart = 0;
	refresh.notBefore = now + kDiskStateRefreshRetryDelay;
}

// The clock budget is cooperative: a single registry lookup cannot be preempted.
// The independent work budget makes the backlog bound deterministic and testable.
std::size_t matocsserv_process_disk_state_refreshes(std::chrono::microseconds timeBudget,
                                                    SteadyTimePoint now) {
	ActiveLoopWatchdog watchdog(timeBudget);
	watchdog.start();

	std::size_t work = 0;
	const auto exhausted = [&] {
		return timeBudget <= std::chrono::microseconds::zero() ||
		       work >= kDiskStateRefreshWorkLimit || watchdog.expired();
	};

	std::size_t serversLeft = gDiskStateRefreshServers.size();
	while (serversLeft-- > 0 && !gDiskStateRefreshServers.empty() && !exhausted()) {
		// Rotate first so a budget-limited invocation leaves the next peer at the front.
		auto *server = gDiskStateRefreshServers.front();
		gDiskStateRefreshServers.splice(gDiskStateRefreshServers.end(), gDiskStateRefreshServers,
		                                *server->diskStateRefreshPosition);
		++work;

		if (!matocsserv_can_answer_chunk_queries(server)) {
			matocsserv_deactivate_disk_state_refreshes(server);
			continue;
		}

		const auto peerStart = work;
		const auto peerExhausted = [&] {
			return exhausted() || work - peerStart >= kDiskStateRefreshPeerQuantum;
		};

		// Retry expired queries before the unsent backlog, within the same work budget.
		while (!server->diskStateRefreshOutstanding.empty() && !peerExhausted()) {
			const auto oldestId = server->diskStateRefreshOutstanding.front();
			const auto &oldest = server->diskStateRefreshes.at(oldestId);
			if (oldest.deadline > now) { break; }
			++work;
			matocsserv_retry_disk_state_refresh(server, oldestId, now);
		}

		std::vector<uint64_t> chunkIds;
		uint64_t generation = 0;

		std::size_t recordsLeft = server->diskStateRefreshes.size();

		while (recordsLeft-- > 0 && !server->diskStateRefreshes.empty() && !peerExhausted()) {
			// Advance before validation: the current record may be removed below.
			const auto chunkId = server->diskStateRefreshHead;
			auto &refresh = server->diskStateRefreshes.at(chunkId);
			server->diskStateRefreshHead = refresh.nextPendingId;
			++work;

			// Resume part validation too: one ID can contain multiple EC part types.
			while (refresh.nextPart < refresh.parts.size() && !peerExhausted()) {
				++work;
				if (chunk_server_holds_valid_part(chunkId, server,
				                                  refresh.parts[refresh.nextPart])) {
					++refresh.nextPart;
				} else {
					// Validate the replacement at the same index on the next iteration.
					refresh.parts[refresh.nextPart] = refresh.parts.back();
					refresh.parts.pop_back();
				}
			}

			if (refresh.parts.empty()) {
				matocsserv_erase_disk_state_refresh(server, chunkId);
				continue;
			}

			if (refresh.nextPart != refresh.parts.size()) { continue; }
			refresh.nextPart = 0;

			// Keep waiting/retry records queued, and send only when the peer has capacity.
			if (refresh.generation != 0 || refresh.notBefore > now) { continue; }
			if (server->diskStateRefreshOutstanding.size() >= kDiskStateRefreshOutstandingLimit ||
			    server->outputPackets.size() >= kDiskStateRefreshOutputLimit) {
				continue;
			}

			if (generation == 0) { generation = matocsserv_new_chunk_query_generation(); }
			refresh.generation = generation;
			refresh.deadline = now + std::chrono::milliseconds(server->timeout);
			server->diskStateRefreshOutstanding.push_back(chunkId);
			chunkIds.push_back(chunkId);
		}

		// Serialize the selected IDs as this peer's query batch.
		for (const auto &group : matocsserv_split_chunk_query_ids(chunkIds)) {
			OutputPacket packet;
			matocs::queryChunks::serialize(packet.packet, generation, group);
			server->outputPackets.push_back(std::move(packet));
		}
	}

	return work;
}

static void matocsserv_disk_state_refreshes_check() {
	matocsserv_process_disk_state_refreshes(kDiskStateRefreshTimeBudget, SteadyClock::now());
}

std::vector<std::vector<uint64_t>> matocsserv_split_chunk_query_ids(
    const std::vector<uint64_t> &chunkIds) {
	if (chunkIds.empty()) { return {}; }

	// Measured off the serializer rather than assumed, so a change to the
	// packet's framing cannot silently push it back over the receiver's limit.
	static const std::size_t maxIdsPerPacket = [] {
		MessageBuffer empty;
		matocs::queryChunks::serialize(empty, 1, std::vector<uint64_t>{});
		MessageBuffer single;
		matocs::queryChunks::serialize(single, 1, std::vector<uint64_t>{0});

		const std::size_t overhead = empty.size();
		const std::size_t perId = single.size() - overhead;
		massert(perId > 0 && overhead + perId <= kMaxMasterToChunkserverPacketSize,
		        "a single-id chunk query does not fit the chunkserver packet limit");
		return (kMaxMasterToChunkserverPacketSize - overhead) / perId;
	}();

	std::vector<std::vector<uint64_t>> groups;
	groups.reserve((chunkIds.size() + maxIdsPerPacket - 1) / maxIdsPerPacket);

	for (std::size_t offset = 0; offset < chunkIds.size(); offset += maxIdsPerPacket) {
		const std::size_t count = std::min(maxIdsPerPacket, chunkIds.size() - offset);
		const auto begin = chunkIds.begin() + static_cast<std::ptrdiff_t>(offset);
		groups.emplace_back(begin, begin + static_cast<std::ptrdiff_t>(count));
	}

	return groups;
}

/// Completes the on-demand query for \p chunkId and wakes its waiters.
/// @param chunkId Chunk whose pending query and waiters are resolved.
/// @param complete All queried peers answered after scanning, without busy parts;
///        false on timeout, a lost reply, or when no target remained.
/// @param scanWaitExpired Only explicit scan-unready replies prevented confirmation
///        and every target has replied when the original wait expires.
static void matocsserv_resolve_chunk_query(uint64_t chunkId, bool complete, bool scanWaitExpired) {
	// Retire timed-out targets before another attempt can reuse this chunk ID.
	if (gPendingChunkQueries.at(chunkId).outstandingReplies != 0) {
		for (auto &peer : matocsservList) { peer->pendingLocationQueries.erase(chunkId); }
	}
	gPendingChunkQueries.erase(chunkId);
	if (gOnDemandChunkQueryLimit == 0 ||
	    gPendingChunkQueries.size() < gOnDemandChunkQueryLimit) {
		gOnDemandChunkQueryLimitWarningEmitted = false;
	}
	matocsserv_update_pending_chunk_query_gauge();
	matoclserv_chunk_locations_resolved(chunkId, complete, scanWaitExpired);
	chunk_repair_discovery_resolved(chunkId, complete);
}

/// Retires a reply, retaining scan-only write waits until their deadline.
/// The caller has removed the peer's pending ID, but its reply is still counted.
/// A zero count contradicts target tracking; warn and fail the attempt safely.
/// @param chunkId Chunk whose query owns the target.
/// @param query Active attempt; may be erased before this function returns.
/// @param incomplete Whether the target disconnected or returned unready/busy evidence.
/// @param scanning Explicit unfinished-scan evidence without a busy part.
static void matocsserv_retire_chunk_query_target(uint64_t chunkId, PendingChunkQuery &query,
                                                 bool incomplete, bool scanning) {
	if (query.outstandingReplies == 0) {
		safs::log_warn(
		    "chunk-location query has an outstanding reply count of zero for chunk {:016X}, "
		    "generation {}; resolving discovery as incomplete",
		    chunkId, query.generation);
		// The count is inconsistent, so clear targets even though it says none remain.
		// Do this before waking clients, which may start another attempt for this ID.
		for (auto &peer : matocsservList) { peer->pendingLocationQueries.erase(chunkId); }
		matocsserv_resolve_chunk_query(chunkId, false);
		return;
	}

	query.incomplete |= incomplete && !scanning;
	query.scanning |= scanning;
	if (--query.outstandingReplies == 0) {
		// A scan-only write wait consumes no client retry and never extends the
		// original query deadline. Only write requests ask for this extra wait.
		if (query.waitForScan && query.scanning && !query.incomplete) { return; }
		matocsserv_resolve_chunk_query(chunkId, !query.incomplete && !query.scanning);
	}
}

uint32_t matocsserv_get_on_demand_chunk_query_waiter_limit() {
	return kMaxOnDemandChunkQueryWaiters;
}

uint32_t matocsserv_get_on_demand_chunk_query_timeout_ms() {
	return gOnDemandChunkQueryTimeout_ms;
}

uint32_t matocsserv_get_on_demand_chunk_query_limit() { return gOnDemandChunkQueryLimit; }

bool matocsserv_inventory_complete(const matocsserventry *eptr) {
	return eptr->chunkRegistrationComplete;
}

bool matocsserv_query_chunk_location(uint64_t chunkId, bool registeringOnly, bool waitForScan) {
	// Backend checks own their query generations and completion accounting.
	if (gChunkOperations->requestsChunkserverIdentity()) { return false; }

	if (!matocsserv_has_incomplete_chunk_registration()) { return false; }

	if (auto pending = gPendingChunkQueries.find(chunkId); pending != gPendingChunkQueries.end()) {
		const auto &query = pending->second;
		// All replies are already available. Only write waiters need the scan
		// deadline, so later reads and repair can use their normal fallback now.
		if (!waitForScan && query.waitForScan && query.scanning && query.outstandingReplies == 0) {
			return false;
		}
		// Already being queried; the caller can wait for the same resolution
		pending->second.waitForScan |= waitForScan;
		return true;
	}

	if (gPendingChunkQueries.size() >= gOnDemandChunkQueryLimit) {
		if (gOnDemandChunkQueryLimit != 0) {
			if (!gOnDemandChunkQueryLimitWarningEmitted) {
				safs::log_warn(
				    "on-demand chunk-location query limit reached ({}); returning new requests "
				    "without starting another query",
				    gOnDemandChunkQueryLimit);
				gOnDemandChunkQueryLimitWarningEmitted = true;
			}
			metrics::Counter::increment(
			    metrics::Counter::Master::CHUNK_LOCATION_QUERY_LIMIT_REJECTED);
		}
		return false;
	}

	bool anyTarget = false;
	for (const auto &entry : matocsservList) {
		if (matocsserv_can_answer_chunk_queries(entry.get()) &&
		    (!registeringOnly || !entry->chunkRegistrationComplete)) {
			anyTarget = true;
			break;
		}
	}
	if (!anyTarget) { return false; }

	gPendingChunkQueries.emplace(
	    chunkId, PendingChunkQuery{
	                 .deadline = Timeout(std::chrono::milliseconds(gOnDemandChunkQueryTimeout_ms)),
	                 .outstandingReplies = 0,
	                 .waitForScan = waitForScan,
	                 .registeringOnly = registeringOnly});
	gChunkQueryIdsToSend.push_back(chunkId);
	matocsserv_update_pending_chunk_query_gauge();

	return true;
}

/// Flushes the chunk-location queries accumulated during this event-loop
/// iteration in size-limited SAU_MATOCS_QUERY_CHUNKS packets per eligible chunkserver.
void matocsserv_flush_chunk_queries() {
	if (gChunkQueryIdsToSend.empty()) { return; }

	std::vector<uint64_t> chunkIds;
	chunkIds.swap(gChunkQueryIdsToSend);
	if (!matocsserv_has_incomplete_chunk_registration()) {
		// Registration may finish after enqueueing but before this event-loop flush.
		for (const auto chunkId : chunkIds) {
			if (gPendingChunkQueries.contains(chunkId)) {
				matocsserv_resolve_chunk_query(chunkId, false);
			}
		}
		return;
	}
	matocsserv_assign_unassigned_query_generations();

	std::unordered_map<uint64_t, std::vector<uint64_t>> idsByGeneration;
	for (const auto chunkId : chunkIds) {
		auto queryIter = gPendingChunkQueries.find(chunkId);
		if (queryIter != gPendingChunkQueries.end()) {
			idsByGeneration[queryIter->second.generation].push_back(chunkId);
		}
	}

	for (auto &entry : matocsservList) {
		auto *eptr = entry.get();
		if (!matocsserv_can_answer_chunk_queries(eptr)) { continue; }

		for (const auto &[generation, generationChunkIds] : idsByGeneration) {
			std::vector<uint64_t> idsForPeer;
			for (const auto chunkId : generationChunkIds) {
				auto &query = gPendingChunkQueries.at(chunkId);
				// Completed inventories already supplied their copies. Mutation discovery
				// needs only the peers whose replicas may still be unreported.
				if (query.registeringOnly && eptr->chunkRegistrationComplete) { continue; }
				if (!eptr->pendingLocationQueries.insert(chunkId).second) { continue; }
				idsForPeer.push_back(chunkId);
				++query.outstandingReplies;
			}
			for (const auto &idGroup : matocsserv_split_chunk_query_ids(idsForPeer)) {
				OutputPacket outPacket;
				matocs::queryChunks::serialize(outPacket.packet, generation, idGroup);
				eptr->outputPackets.push_back(std::move(outPacket));
			}
		}
	}

	for (const auto &generationEntry : idsByGeneration) {
		for (const auto chunkId : generationEntry.second) {
			auto queryIter = gPendingChunkQueries.find(chunkId);
			if (queryIter == gPendingChunkQueries.end()) { continue; }

			if (queryIter->second.outstandingReplies == 0) {
				// No peer was targeted: candidates became ineligible or finished registration.
				matocsserv_resolve_chunk_query(chunkId, false);
			}
		}
	}
}

/// Resolves expired queries and scan-only write waits. Runs every 100 ms.
void matocsserv_pending_chunk_queries_check() {
	if (gPendingChunkQueries.empty()) { return; }

	std::vector<uint64_t> expiredChunkIds;
	for (const auto &[chunkId, query] : gPendingChunkQueries) {
		if (query.deadline.expired()) { expiredChunkIds.push_back(chunkId); }
	}

	std::size_t unansweredQueries = 0;
	for (const auto chunkId : expiredChunkIds) {
		const auto &query = gPendingChunkQueries.at(chunkId);
		const bool scanWaitExpired = query.waitForScan && query.scanning && !query.incomplete &&
		                             query.outstandingReplies == 0;
		if (!scanWaitExpired) { ++unansweredQueries; }
		matocsserv_resolve_chunk_query(chunkId, false, scanWaitExpired);
	}
	if (unansweredQueries != 0) {
		metrics::Counter::increment(metrics::Counter::Master::CHUNK_LOCATION_QUERY_TIMEOUT,
		                            unansweredQueries);
	}
}

/// Sends a pull-registration credit grant releasing \p credits more bulks.
static void matocsserv_grant_pull_credits(matocsserventry *eptr, uint32_t credits) {
	OutputPacket outPacket;
	matocs::registerChunksCredit::serialize(outPacket.packet, credits);
	eptr->outputPackets.push_back(std::move(outPacket));
}

/// Rolls the per-second registration budget window forward.
static void matocsserv_refresh_registration_budget() {
	const uint64_t nowSecond = eventloop_time();
	if (nowSecond != gRegistrationBudgetSecond) {
		gRegistrationBudgetSecond = nowSecond;
		gRegistrationChunksThisSecond = 0;
	}
}

/// Attempts one whole-bulk credit reservation. A budgeted reservation is
/// charged exactly once, when its credit is sent; received chunk counts never
/// affect the accounting.
static bool matocsserv_try_grant_pull_credit(matocsserventry *eptr) {
	if (gChunkRegistrationChunksPerSecond == 0) {
		matocsserv_grant_pull_credits(eptr, 1);
		return true;
	}

	matocsserv_refresh_registration_budget();
	const uint64_t bulkSize = eptr->pullBulkSize;
	if (bulkSize == 0) { return false; }

	// Existing sessions retain their negotiated size across reloads. If a
	// reload lowers the configured budget below that size, allow one such
	// reservation at the start of a window rather than deadlocking it.
	if (bulkSize > gChunkRegistrationChunksPerSecond) {
		if (gRegistrationChunksThisSecond != 0) { return false; }
	} else if (gRegistrationChunksThisSecond > gChunkRegistrationChunksPerSecond - bulkSize) {
		return false;
	}

	gRegistrationChunksThisSecond += bulkSize;
	matocsserv_grant_pull_credits(eptr, 1);
	return true;
}

/// Regrants a credit for a processed pull-registration bulk. Budgeted grants
/// are queued so the round-robin tick, rather than the fastest chunkserver,
/// decides which connection consumes the next reservation.
static void matocsserv_regrant_pull_credit(matocsserventry *eptr) {
	if (gChunkRegistrationChunksPerSecond == 0) {
		matocsserv_grant_pull_credits(eptr, 1);
	} else {
		++eptr->pullCreditsOwed;
	}
}

static void matocsserv_update_registration_metrics(std::size_t activeRegistrations) {
	metrics::Gauge::set(metrics::Gauge::Master::CHUNK_REGISTRATION_ACTIVE,
	                    static_cast<double>(activeRegistrations));
	const double budgetUtilization = gChunkRegistrationChunksPerSecond == 0
	                                     ? 0.0
	                                     : static_cast<double>(gRegistrationChunksThisSecond) /
	                                           gChunkRegistrationChunksPerSecond;
	metrics::Gauge::set(metrics::Gauge::Master::CHUNK_REGISTRATION_BUDGET_UTILIZATION,
	                    budgetUtilization);
}

/// Pays withheld credits in round-robin order, at most one per peer per iteration.
/// With no incomplete inventories, only budget rollover and metrics need updating.
void matocsserv_pull_registration_budget_tick() {
	matocsserv_refresh_registration_budget();
	if (gIncompleteChunkInventories == 0 || matocsservList.empty()) {
		matocsserv_update_registration_metrics(0);
		return;
	}

	auto start = matocsservList.begin();
	if (gRegistrationBudgetCursor != matocsservList.end()) {
		start = std::next(gRegistrationBudgetCursor);
		if (start == matocsservList.end()) { start = matocsservList.begin(); }
	}

	auto current = start;
	auto lastGranted = matocsservList.end();
	const std::size_t serverCount = matocsservList.size();
	std::size_t activeRegistrations = 0;
	for (std::size_t scanned = 0; scanned < serverCount; ++scanned) {
		auto *eptr = current->get();
		if (eptr->pullRegistration && !eptr->chunkRegistrationComplete) { ++activeRegistrations; }
		if (eptr->pullCreditsOwed > 0 && eptr->mode != ChunkserverConnectionMode::KILL &&
		    matocsserv_try_grant_pull_credit(eptr)) {
			--eptr->pullCreditsOwed;
			lastGranted = current;
		}

		++current;
		if (current == matocsservList.end()) { current = matocsservList.begin(); }
	}

	if (lastGranted != matocsservList.end()) { gRegistrationBudgetCursor = lastGranted; }
	matocsserv_update_registration_metrics(activeRegistrations);
}

void matocsserv_sau_register_chunks_end(matocsserventry *eptr, const std::vector<uint8_t> &data) {
	uint64_t chunkCount{};
	cstoma::registerChunksEnd::deserialize(data, chunkCount);

	eptr->chunkRegistrationComplete = true;
	eptr->incompleteInventory.finish();
	eptr->resetRegistrationCredits();

	safs::log_info(
	    "chunkserver finished master-driven chunk registration - ip: {}, port: {}, chunks: {}",
	    eptr->serviceStrIp, eptr->servport, chunkCount);
}

void matocsserv_sau_register_host(matocsserventry *eptr, const std::vector<uint8_t> &data) {
	uint32_t version;
	uint32_t servip;
	uint16_t servport;
	uint32_t timeout;
	std::string clusterId;

	PacketVersion packetVersion;
	deserializePacketVersionNoHeader(data, packetVersion);

	if (packetVersion == cstoma::registerHost::kWithClusterId) {
		cstoma::registerHost::deserialize(data, servip, servport, timeout, version, clusterId);
	} else {
		cstoma::registerHost::deserialize(data, servip, servport, timeout, version);
	}

	matocsserv_register_host(eptr, version, servip, servport, timeout, clusterId);
}

void matocsserv_sau_register_chunks(matocsserventry *eptr, const std::vector<uint8_t>& data) {
	PacketVersion v;
	deserializePacketVersionNoHeader(data, v);

	sassert(v == cstoma::registerChunks::kECChunks);
	std::vector<ChunkWithVersionAndType> chunks;
	cstoma::registerChunks::deserialize(data, chunks);
	gChunkOperations->serverHasChunks(eptr, chunks);

	// Chunks registration is in progress, so we reset the timeout
	gTimeoutSinceLastChunkRegistration = Timeout(kTimeoutForChunkRegistration);

	eptr->registrationChunksSeen = true;

	// Pull-mode registration: release the next bulk only after REGISTER_SPACE
	// confirmed pull ordering. A forced-push stream sends chunks first and must
	// not consume the shared pull budget while the master waits for its tail.
	if (eptr->pullRegistrationConfirmed && !eptr->chunkRegistrationComplete) {
		matocsserv_regrant_pull_credit(eptr);
	}
}

void matocsserv_sau_register_space(matocsserventry *eptr, const std::vector<uint8_t>& data) {
	cstoma::registerSpace::deserialize(data, eptr->usedspace, eptr->totalspace, eptr->chunkscount,
			eptr->todelusedspace, eptr->todeltotalspace, eptr->todelchunkscount);

	// The first space report completes the registration; later ones only refresh the counters.
	if (eptr->registrationState.markRegistrationComplete()) {
		const ChunkserverRegistration registration{
		    NetworkAddress(eptr->servip, eptr->servport), eptr->version, eptr->timeout,
		    eptr->registrationState.identity(), eptr->registrationState.incarnation()};
		gChunkOperations->serverRegistered(eptr, registration);
		if (eptr->mode == ChunkserverConnectionMode::KILL) { return; }

		// Discovery goes only to peers that identified themselves; a bad snapshot ends the
		// connection rather than leaving the chunkserver with a partial view.
		if (registration.chunkserverId && gMetadataClusterSnapshotHook) {
			try {
				const auto snapshot = gMetadataClusterSnapshotHook();
				if (!isValidMetadataClusterSnapshot(snapshot.seedId, snapshot.members)) {
					throw std::runtime_error("invalid cluster discovery snapshot");
				}
				OutputPacket packet;
				matocs::clusterMembers::serialize(packet.packet, snapshot.seedId, snapshot.members);
				eptr->outputPackets.push_back(std::move(packet));
			} catch (const std::exception &exception) {
				safs::log_warn("chunkserver discovery failed: {}", exception.what());
				eptr->mode = ChunkserverConnectionMode::KILL;
				return;
			}
		}
	}

	// Pull sends REGISTER_SPACE before chunks and ends with REGISTER_CHUNKS_END.
	// Push sends space after chunks. Chunks preceding this report indicate
	// forced push or a START-timeout fallback, even if pull mode was expected.
	// Complete push registration and clear owed credits to avoid wasting
	// the shared registration budget on a stream that ignores them.
	if (!eptr->pullRegistration || eptr->registrationChunksSeen) {
		eptr->chunkRegistrationComplete = true;
		eptr->incompleteInventory.finish();
		eptr->pullRegistration = false;
		eptr->resetRegistrationCredits();
	} else {
		// A pull chunkserver sends REGISTER_SPACE before waiting for its first
		// credit. Only now can initial credits enter the shared budget queue.
		metrics::Counter::increment(eptr->pullInitialCreditsPending == 0
		                                ? metrics::Counter::Master::CHUNK_REGISTRATION_UNPACED_START
		                                : metrics::Counter::Master::CHUNK_REGISTRATION_PACED_START);
		eptr->pullRegistrationConfirmed = true;
		eptr->pullCreditsOwed += eptr->pullInitialCreditsPending;
		eptr->pullInitialCreditsPending = 0;
	}

	matocsserv_log_registration_space(eptr);
}

/// The identity reply the master requested at host registration; the host response follows.
void matocsserv_sau_chunkserver_id(matocsserventry *eptr, const std::vector<uint8_t> &data) {
	chunkserver::ChunkserverId chunkserverId;
	uint64_t incarnation = 0;
	cstoma::chunkserverId::deserialize(data, chunkserverId, incarnation);
	if (!eptr->registrationState.acceptIdentity(chunkserverId, incarnation)) {
		safs::log_warn("invalid or unexpected chunkserver identity reply from {}:{}",
		               eptr->serviceStrIp, eptr->servport);
		eptr->mode = ChunkserverConnectionMode::KILL;
		return;
	}

	safs::log_info("accepted chunkserver identity from {}:{}", eptr->serviceStrIp, eptr->servport);
	matocsserv_send_register_host_response(eptr);
}

void matocsserv_sau_register_label(matocsserventry *eptr, const std::vector<uint8_t>& data) {
	std::string label;
	cstoma::registerLabel::deserialize(data, label);
	if (!MediaLabelManager::isLabelValid(label)) {
		safs::log_info(
		    "SAU_CSTOMA_REGISTER_LABEL - wrong label '{}' of chunkserver "
		    "(ip: {}, port {})",
		    label.c_str(), eptr->serviceStrIp, eptr->servport);
		eptr->mode = ChunkserverConnectionMode::KILL;
		return;
	}

	if (eptr->csdb == nullptr) {
		safs::log_info(
		    "SAU_CSTOMA_REGISTER_LABEL - setting label is possible for registered connections only "
		    "(ip: {}, port {})",
		    eptr->serviceStrIp, eptr->servport);
		eptr->mode = ChunkserverConnectionMode::KILL;
		return;
	}

	if (label != static_cast<std::string>(eptr->label)) {
		safs::log_info("chunkserver (ip: {}, port {}) changed its label from '{}' to '{}'",
		    eptr->serviceStrIp, eptr->servport, static_cast<std::string>(eptr->label), label);
		gChunkOperations->serverLabelChanged(eptr->label, MediaLabel(label));
		eptr->label = MediaLabel(label);
		eptr->csdb->label = eptr->label;
	}
}

void matocsserv_sau_register_config(matocsserventry *eptr,
                                    const std::vector<uint8_t>& data) {
	std::string config;
	cstoma::registerConfig::deserialize(data, config);
	if (eptr->csdb == nullptr) {
		safs::log_info(
		    "SAU_CSTOMA_REGISTER_CONFIG - setting config is possible for registered connections only (ip: {}, port {})",
		    eptr->serviceStrIp, eptr->servport);
		eptr->mode = ChunkserverConnectionMode::KILL;
		return;
	}
	eptr->csdb->config = std::move(config);
}

void matocsserv_sau_status(matocsserventry *eptr, const std::vector<uint8_t> &data) {
	uint8_t load_factor;
	cstoma::status::deserialize(data, load_factor);
	eptr->load_factor = load_factor;
}

void matocsserv_sau_chunk_damaged(matocsserventry *eptr, const std::vector<uint8_t>& data) {
	PacketVersion v;
	deserializePacketVersionNoHeader(data, v);

	sassert(v == cstoma::chunkDamaged::kECChunks);
	std::vector<ChunkWithType> chunks;
	cstoma::chunkDamaged::deserialize(data, chunks);
	gChunkOperations->damagedChunks(eptr, chunks);
}

void matocsserv_sau_chunks_lost(matocsserventry *eptr, const std::vector<uint8_t>& data) {
	PacketVersion v;
	deserializePacketVersionNoHeader(data, v);

	sassert(v == cstoma::chunkLost::kECChunks);
	std::vector<ChunkWithType> chunks;
	cstoma::chunkLost::deserialize(data, chunks);
	gChunkOperations->lostChunks(eptr, chunks);
}

void matocsserv_sau_chunk_new(matocsserventry *eptr, const std::vector<uint8_t>& data) {
	PacketVersion v;
	deserializePacketVersionNoHeader(data, v);

	sassert(v == cstoma::chunkNew::kECChunks);
	std::vector<ChunkWithVersionAndType> chunks;
	cstoma::chunkNew::deserialize(data, chunks);
	gChunkOperations->newChunks(eptr, chunks);
}

void matocsserv_error_occurred(matocsserventry *eptr, const uint8_t *data, uint32_t length) {
	(void)data;
	if (length != 0) {
		safs::log_info("CSTOMA_ERROR_OCCURRED - wrong size ({}/0)", length);
		eptr->mode = ChunkserverConnectionMode::KILL;
		return;
	}
	eptr->errorcounter++;
}

/// Starts/continues a TLS handshake (non-blocking)
/// @param eptr Pointer to the chunkserver connection in the master
void matocsserv_tlshandshake(matocsserventry *eptr) {
	sassert(eptr->mode == ChunkserverConnectionMode::HANDSHAKE);

	int ret = SSL_accept(eptr->tlsSession->session());

	if (ret == 1) {
		safs::log_info("TLS handshake completed with chunkserver from {}:{}",
		               eptr->serviceStrIp, eptr->servport);
		eptr->mode = ChunkserverConnectionMode::CONNECTED;
		return;
	}

	int err = SSL_get_error(eptr->tlsSession->session(), ret);
	eptr->lastHandshakeError = err;

	if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
		safs::log_info("TLS handshake in progress with chunkserver from {}:{}: {}",
		               eptr->serviceStrIp, eptr->servport, opensslErrorString(err));
		return;  // retry later
	}

	eptr->mode = ChunkserverConnectionMode::KILL;
	safs::log_err("TLS handshake failed: {}", opensslErrorString(err));
}

/// Initiate a TLS connection with the chunkserver.
/// @param eptr Pointer to the chunkserver connection in the master
void matocsserv_starttls(matocsserventry *eptr) {
	// Initialize a TLS session for the peer.
	std::string keyFile = cfg_getstring("TLS_KEY_FILE", std::string(TlsSession::kNoFile));
	std::string certFile = cfg_getstring("TLS_CERT_FILE", std::string(TlsSession::kNoFile));
	std::string trustFile =
	    cfg_getstring("TLS_CA_CERT_FILE", std::string(TlsSession::kNoFile));

	try {
		eptr->tlsSession =
		    std::make_unique<TlsSession>(eptr->sock, true, keyFile, certFile, trustFile);
		safs::log_info("Starting TLS session with chunkserver from {}:{}", eptr->serviceStrIp,
		               eptr->servport);
		eptr->mode = ChunkserverConnectionMode::HANDSHAKE;
		matocsserv_tlshandshake(eptr);
	} catch (const std::exception &e) {
		eptr->mode = ChunkserverConnectionMode::KILL;
		safs::log_err("Failed to start TLS session with chunkserver from {}:{}: {}",
		              eptr->serviceStrIp, eptr->servport, e.what());
	}
}

void matocsserv_gotpacket(matocsserventry *eptr, PacketHeader header, const MessageBuffer& data) {
	uint32_t length = data.size();
	try {
		// A load factor report carries nothing about chunks and the chunkserver sends it on its
		// own timer, so it can legitimately arrive inside this window; everything else has to
		// wait until the identity is known.
		if (eptr->registrationState.identityPending() && header.type != ANTOAN_NOP &&
		    header.type != SAU_CSTOMA_STATUS && header.type != SAU_CSTOMA_CHUNKSERVER_ID) {
			safs::log_warn("unexpected packet while chunkserver identity is pending (type:{})",
			               header.type);
			eptr->mode = ChunkserverConnectionMode::KILL;
			return;
		}

		switch (header.type) {
		case ANTOAN_NOP:
			break;
		case ANTOAN_UNKNOWN_COMMAND:  // for future use
			break;
		case ANTOAN_BAD_COMMAND_SIZE:  // for future use
			break;
		case CSTOMA_SPACE:
			matocsserv_space(eptr, data.data(), length);
			break;
		case CSTOMA_ERROR_OCCURRED:
			matocsserv_error_occurred(eptr, data.data(), length);
			break;
		case CSTOAN_CHUNK_CHECKSUM:
			matocsserv_got_chunk_checksum(eptr, data.data(), length);
			break;
		case SAU_CSTOMA_CREATE_CHUNK:
			matocsserv_got_createchunk_status(eptr, data);
			break;
		case SAU_CSTOMA_DELETE_CHUNK:
			matocsserv_got_deletechunk_status(eptr, data);
			break;
		case SAU_CSTOMA_REPLICATE_CHUNK:
			matocsserv_got_replicatechunk_status(eptr, data, header.type);
			break;
		case SAU_CSTOMA_DUPLICATE_CHUNK:
			matocsserv_got_duplicatechunk_status(eptr, data);
			break;
		case SAU_CSTOMA_LOCK_CHUNK:
			matocsserv_got_chunklock_status(eptr, data);
			break;
		case SAU_CSTOMA_WRITE_END_STATUS:
			matocsserv_got_writeend_status(eptr, data);
			break;
		case SAU_CSTOMA_RELEASE_UNUSED_CHUNK_LOCK:
			matocsserv_got_unused_lock_release(eptr, data);
			break;
		case SAU_CSTOMA_SET_VERSION:
			matocsserv_got_setchunkversion_status(eptr, data);
			break;
		case SAU_CSTOMA_PROBE_CHUNK:
			matocsserv_got_probechunk_status(eptr, data);
			break;
		case SAU_CSTOMA_MAINTENANCE_FENCE:
			matocsserv_got_maintenance_fence(eptr, data);
			break;
		case SAU_CSTOMA_QUERY_CHUNKS:
			matocsserv_got_querychunks(eptr, data);
			break;
		case SAU_CSTOMA_TRUNCATE:
			matocsserv_got_sau_truncatechunk_status(eptr, data);
			break;
		case SAU_CSTOMA_DUPTRUNC_CHUNK:
			matocsserv_got_duptruncchunk_status(eptr, data);
			break;
		case SAU_CSTOMA_CHUNK_DAMAGED:
			matocsserv_sau_chunk_damaged(eptr, data);
			break;
		case SAU_CSTOMA_CHUNK_LOST:
			matocsserv_sau_chunks_lost(eptr, data);
			break;
		case SAU_CSTOMA_CHUNK_NEW:
			matocsserv_sau_chunk_new(eptr, data);
			break;
		case SAU_CSTOMA_REGISTER_HOST:
			matocsserv_sau_register_host(eptr, data);
			break;
		case SAU_CSTOMA_REGISTER_CHUNKS:
			matocsserv_sau_register_chunks(eptr, data);
			break;
		case SAU_CSTOMA_REGISTER_SPACE:
			matocsserv_sau_register_space(eptr, data);
			break;
		case SAU_CSTOMA_REGISTER_LABEL:
			matocsserv_sau_register_label(eptr, data);
			break;
		case SAU_CSTOMA_REGISTER_CONFIG:
			matocsserv_sau_register_config(eptr, data);
			break;
		case SAU_CSTOMA_CHUNKSERVER_ID:
			matocsserv_sau_chunkserver_id(eptr, data);
			break;
		case SAU_CSTOMA_REGISTER_CHUNKS_END:
			matocsserv_sau_register_chunks_end(eptr, data);
			break;
		case SAU_CSTOMA_STATUS:
			matocsserv_sau_status(eptr, data);
			break;
		case SAU_CSTOMA_STARTTLS:
			matocsserv_starttls(eptr);
			break;
		default:
			safs::log_info(
			    "master <-> chunkservers module: got unknown message "
			    "(type:{})",
			    header.type);
			eptr->mode = ChunkserverConnectionMode::KILL;
			break;
		}
	} catch (IncorrectDeserializationException& e) {
		safs::log_info("master <-> chunkservers module: got inconsistent message "
				"(type:{}, length:{}), {}", header.type, length, e.what());
		eptr->mode = ChunkserverConnectionMode::KILL;
	}
}

void matocsserv_term() {
	safs::log_info("master <-> chunkservers module: closing {}:{}", gListenHost, gListenPort);
	tcpclose(lsock);

	for (const auto &eptr : matocsservList) {
		if (eptr->tlsSession != nullptr) {
			int ret = SSL_shutdown(eptr->tlsSession->session());
			if (ret < 0) {
				safs::log_warn("TLS shutdown failed: {}",
				               opensslErrorString(SSL_get_error(eptr->tlsSession->session(), ret)));
			}
			eptr->tlsSession.reset();
		}
	}

	gRegistrationBudgetCursor = matocsservList.end();
	matocsservList.clear();
	gPendingChunkQueries.clear();
	gChunkQueryIdsToSend.clear();
	gOnDemandChunkQueryLimitWarningEmitted = false;
	matocsserv_update_pending_chunk_query_gauge();
	matocsserv_update_registration_metrics(0);
}

void matocsserv_read(matocsserventry *eptr) {
	SignalLoopWatchdog watchdog;

	watchdog.start();
	while (eptr->mode != ChunkserverConnectionMode::KILL) {
		uint32_t bytesToRead = eptr->inputPacket.bytesToBeRead();
		ssize_t ret;

		if (eptr->tlsSession != nullptr && eptr->mode != ChunkserverConnectionMode::HANDSHAKE) {
			ret =
			    SSL_read(eptr->tlsSession->session(), eptr->inputPacket.pointerToBeReadInto(),
			             eptr->inputPacket.bytesToBeRead());
		} else {
			ret = read(eptr->sock, eptr->inputPacket.pointerToBeReadInto(),
			                 eptr->inputPacket.bytesToBeRead());
		}

		if (ret == 0) {
			safs::log_info("connection with CS({}) has been closed by peer", eptr->serviceStrIp);
			eptr->mode = ChunkserverConnectionMode::KILL;
			return;
		}

		if (ret < 0) {
			if (eptr->tlsSession != nullptr && eptr->mode != ChunkserverConnectionMode::HANDSHAKE) {
				int err = SSL_get_error(eptr->tlsSession->session(), ret);
				if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
					safs::log_info("read from CS({}) error: {}", eptr->serviceStrIp,
					               opensslErrorString(err));
					eptr->mode = ChunkserverConnectionMode::KILL;
				}
				return;
			} else {
				int err = errno;
				if (err != EAGAIN) {
					safs::log_info("read from CS({}) error: {}", eptr->serviceStrIp, strerr(err));
					eptr->mode = ChunkserverConnectionMode::KILL;
				}
			}
			return;
		}

		try {
			eptr->inputPacket.increaseBytesRead(ret);
		} catch (InputPacketTooLongException& ex) {
			safs::log_warn("reading from CS({}): {}", eptr->serviceStrIp, ex.what());
			eptr->mode = ChunkserverConnectionMode::KILL;
			return;
		}

		if (ret == bytesToRead && !eptr->inputPacket.hasData()) {
			// there might be more data to read in socket's buffer
			continue;
		}

		if (!eptr->inputPacket.hasData()) { return; }

		matocsserv_gotpacket(eptr, eptr->inputPacket.getHeader(), eptr->inputPacket.getData());
		eptr->inputPacket.reset();

		if (watchdog.expired()) {
			break;
		}
	}
}

void matocsserv_write(matocsserventry *eptr) {
	SignalLoopWatchdog watchdog;

	watchdog.start();
	while (!eptr->outputPackets.empty()) {
		OutputPacket &pack = eptr->outputPackets.front();
		ssize_t bytesWritten;

		if (eptr->tlsSession != nullptr) {
			bytesWritten = SSL_write(eptr->tlsSession->session(),
			                         pack.packet.data() + pack.bytesSent,
			                         pack.packet.size() - pack.bytesSent);
			if (bytesWritten < 0) {
				int err = SSL_get_error(eptr->tlsSession->session(), bytesWritten);
				if (err != SSL_ERROR_WANT_WRITE && err != SSL_ERROR_WANT_READ) {
					safs::log_info("write to CS({}) error: {}", eptr->serviceStrIp,
					               opensslErrorString(err));
					eptr->mode = ChunkserverConnectionMode::KILL;
				}
				return;
			}
		} else {
			bytesWritten = write(eptr->sock, pack.packet.data() + pack.bytesSent,
			                     pack.packet.size() - pack.bytesSent);
			if (bytesWritten < 0) {
				int err = errno;
				if (err != EAGAIN) {
					safs::log_info("write to CS({}) error: {}", eptr->serviceStrIp.c_str(),
					               strerr(err));
					eptr->mode = ChunkserverConnectionMode::KILL;
				}
				return;
			}
		}

		pack.bytesSent += bytesWritten;
		if (pack.packet.size() != pack.bytesSent) {
			return;
		}

		eptr->outputPackets.pop_front();

		if (watchdog.expired()) {
			break;
		}
	}
}

void matocsserv_desc(std::vector<pollfd> &pdesc) {
	pdesc.push_back({lsock, POLLIN, 0});
	lsockpdescpos = pdesc.size() - 1;

	for (const auto &eptr : matocsservList) {
		pdesc.push_back({eptr->sock, POLLIN, 0});
		eptr->pdescpos = pdesc.size() - 1;

		if (eptr->mode == ChunkserverConnectionMode::HANDSHAKE) {
			short events = 0;
			switch (eptr->lastHandshakeError) {
			case SSL_ERROR_WANT_READ:
				events = POLLIN;
				break;
			case SSL_ERROR_WANT_WRITE:
				events = POLLOUT;
				break;
			default:
				events = POLLIN | POLLOUT;
				break;
			}
			pdesc.back().events = events;
		} else {
			if (!eptr->outputPackets.empty()) { pdesc.back().events |= POLLOUT; }
		}
	}
}

void matocsserv_serve(const std::vector<pollfd> &pdesc) {
	uint32_t peerip;
	std::unique_ptr<matocsserventry> eptr;
	int newSocket;

	if (lsockpdescpos >= 0 && (pdesc[lsockpdescpos].revents & POLLIN)) {
		newSocket = tcpaccept(lsock);

		if (newSocket < 0) {
			int err = errno;
			safs::log_info("master<->CS socket: accept error: {}", strerr(err));
		} else if (metadataserver::isMaster()) {
			tcpnonblock(newSocket);
			tcpnodelay(newSocket);
			eptr = std::make_unique<matocsserventry>();
			passert(eptr);
			eptr->sock = newSocket;
			eptr->pdescpos = -1;
			eptr->mode = ChunkserverConnectionMode::CONNECTED;
			eptr->lastread.reset();
			eptr->lastwrite.reset();

			tcpgetpeer(eptr->sock, &peerip, nullptr);
			eptr->serviceStrIp = ipToString(peerip);
			eptr->version = 0;
			eptr->servip = 0;
			eptr->servport = 0;
			eptr->timeout = kDefaultChunkserverTimeoutMs;
			eptr->label = MediaLabel::kWildcard;
			eptr->usedspace = 0;
			eptr->totalspace = 0;
			eptr->chunkscount = 0;
			eptr->todelusedspace = 0;
			eptr->todeltotalspace = 0;
			eptr->todelchunkscount = 0;
			eptr->errorcounter = 0;
			eptr->rrepcounter = 0;
			eptr->wrepcounter = 0;
			eptr->delcounter = 0;
			eptr->csdb = nullptr;
			eptr->load_factor = 0;
			eptr->tlsSession = nullptr;

			matocsservList.emplace_back(std::move(eptr));
			gChunkOperations->serverUnlabelledConnected();
		} else {
			tcpclose(newSocket);
		}
	}

	for (const auto &eptr : matocsservList) {
		if (eptr->pdescpos >= 0) {
			if (pdesc[eptr->pdescpos].revents & (POLLERR | POLLHUP)) {
				eptr->mode = ChunkserverConnectionMode::KILL;
			}

			if (eptr->mode == ChunkserverConnectionMode::HANDSHAKE) {
				eptr->lastread.reset();
				matocsserv_tlshandshake(eptr.get());
			} else {
				if ((pdesc[eptr->pdescpos].revents & POLLIN) &&
				    eptr->mode != ChunkserverConnectionMode::KILL) {
					eptr->lastread.reset();
					matocsserv_read(eptr.get());
				}

				if ((pdesc[eptr->pdescpos].revents & POLLOUT) &&
				    eptr->mode != ChunkserverConnectionMode::KILL) {
					eptr->lastwrite.reset();
					matocsserv_write(eptr.get());
				}
			}
		}

		if (eptr->lastread.elapsed_ms() > eptr->timeout) {
			eptr->mode = ChunkserverConnectionMode::KILL;
		}

		if (eptr->registrationState.identityExpired(eptr->timeout)) {
			safs::log_warn("chunkserver identity request timed out for {}:{}", eptr->serviceStrIp,
			               eptr->servport);
			eptr->mode = ChunkserverConnectionMode::KILL;
		}

		if (eptr->lastwrite.elapsed_ms() > (eptr->timeout / kDefaultKeepAliveTimeoutDivisor) &&
		    eptr->outputPackets.empty()) {
			matocsserv_createpacket(eptr.get(), ANTOAN_NOP, 0);
		}
	}

	for (auto entriesIterator = matocsservList.begin(); entriesIterator != matocsservList.end();) {
		auto *eptr = entriesIterator->get();
		if (eptr->mode == ChunkserverConnectionMode::KILL) {
			double usedSpace = (double)(eptr->usedspace) / kBytesPerGiB;
			double totalSpace = (double)(eptr->totalspace) / kBytesPerGiB;

			safs::log_info(
			    "chunkserver disconnected - ip: {}, port: {}, usedspace: {} ({:.2f} GiB), totalspace: {} ({:.2f} GiB)",
			    eptr->serviceStrIp, eptr->servport, eptr->usedspace, usedSpace, eptr->totalspace,
			    totalSpace);

			matocsserv_replication_disconnected(eptr);

			if (gRegistrationBudgetCursor == entriesIterator) {
				gRegistrationBudgetCursor = matocsservList.end();
			}

			++gChunkQueryConnectionGeneration;
			gChunkOperations->serverDisconnected(eptr, eptr->label);

			if (eptr->csdb) { csdb_lost_connection(eptr->servip, eptr->servport); }

			tcpclose(eptr->sock);

			auto unanswered = std::move(eptr->pendingLocationQueries);
			entriesIterator = matocsservList.erase(entriesIterator);
			// Remove the inventory before waking clients, so replay sees the new peer set.
			for (const auto chunkId : unanswered) {
				auto queryIter = gPendingChunkQueries.find(chunkId);
				if (queryIter == gPendingChunkQueries.end()) { continue; }
				matocsserv_retire_chunk_query_target(chunkId, queryIter->second, true);
			}

			gSortedServersNeedsRefresh = true;
		} else {
			++entriesIterator;
		}
	}
}

/// Reads the on-demand chunk-location query configuration (also on reload)
static void matocsserv_reload_chunk_query_cfg() {
	gOnDemandChunkQueryTimeout_ms = cfg_get_minvalue<uint32_t>(
	    "ON_DEMAND_CHUNK_QUERY_TIMEOUT_MS", kDefaultOnDemandChunkQueryTimeout_ms, 100);
	gOnDemandChunkQueryLimit =
	    cfg_getuint32("ON_DEMAND_CHUNK_QUERY_LIMIT", kDefaultOnDemandChunkQueryLimit);
	gChunkRegistrationBulkSize = cfg_get_minmaxvalue<uint32_t>(
	    "CHUNK_REGISTRATION_BULK_SIZE", kDefaultChunkRegistrationBulkSize, 1, 100000);
	const auto configuredBulksInFlight =
	    cfg_get_minvalue<uint32_t>("CHUNK_REGISTRATION_MAX_BULKS_IN_FLIGHT_PER_CS",
		                           kDefaultChunkRegistrationMaxBulksInFlightPerCs, 1);
	gChunkRegistrationMaxBulksInFlightPerCs = matocsserv_limit_chunk_registration_bulks_in_flight(
	    gChunkRegistrationBulkSize, configuredBulksInFlight);
	if (gChunkRegistrationMaxBulksInFlightPerCs != configuredBulksInFlight) {
		safs::log_warn(
		    "CHUNK_REGISTRATION_MAX_BULKS_IN_FLIGHT_PER_CS={} with "
		    "CHUNK_REGISTRATION_BULK_SIZE={} would admit "
		    "{} chunks per chunkserver; clamping to {} bulks to keep at most {} chunks in flight",
		    configuredBulksInFlight, gChunkRegistrationBulkSize,
		    static_cast<uint64_t>(configuredBulksInFlight) * gChunkRegistrationBulkSize,
		    gChunkRegistrationMaxBulksInFlightPerCs, kMaxChunkRegistrationInFlightChunks);
	}
	gChunkRegistrationChunksPerSecond = cfg_getuint32("CHUNK_REGISTRATION_CHUNKS_PER_SECOND",
	                                                  kDefaultChunkRegistrationChunksPerSecond);
	if (gChunkRegistrationChunksPerSecond == 0) {
		safs::log_warn(
		    "CHUNK_REGISTRATION_CHUNKS_PER_SECOND=0 disables global pull-registration pacing; "
		    "each new chunkserver may have up to {} chunks in flight ({} bulks x {} chunks). "
		    "Set a non-zero budget before a large simultaneous reconnect",
		    static_cast<uint64_t>(gChunkRegistrationMaxBulksInFlightPerCs) *
		        gChunkRegistrationBulkSize,
		    gChunkRegistrationMaxBulksInFlightPerCs, gChunkRegistrationBulkSize);
	}
}

void matocsserv_reload() {
	std::string oldListenHost = gListenHost;
	std::string oldListenPort = gListenPort;
	gListenHost = cfg_getstring("MATOCS_LISTEN_HOST","*");
	gListenPort = cfg_getstring("MATOCS_LISTEN_PORT","9420");
	gLoadFactorPenalty = cfg_get_minmaxvalue<double>("LOAD_FACTOR_PENALTY", 0., 0., 0.5);
	matocsserv_reload_chunk_query_cfg();

	auto previousValue = gPrioritizeDataParts;
	gPrioritizeDataParts =
	    static_cast<bool>(cfg_getuint32("PRIORITIZE_DATA_PARTS", 1));

	if (previousValue != gPrioritizeDataParts) {
		safs::log_info(
		    "master <-> chunkservers module: "
		    "PRIORITIZE_DATA_PARTS has changed to {}",
		    static_cast<int>(gPrioritizeDataParts));
	}

	if (oldListenHost == gListenHost && oldListenPort == gListenPort) {
		safs::log_info("master <-> chunkservers module: socket address hasn't changed ({}:{})",
		               gListenHost, gListenPort);
		return;
	}

	int newlsock = tcpsocket();
	if (newlsock < 0) {
		int err = errno;
		safs::log_warn(
		    "master <-> chunkservers module: socket address has changed, but can't create new socket: {}",
		    strerr(err));
		gListenHost = oldListenHost;
		gListenPort = oldListenPort;
		return;
	}

	tcpnonblock(newlsock);
	tcpnodelay(newlsock);
	tcpreuseaddr(newlsock);

	int err = errno;
	if (tcpsetacceptfilter(newlsock) < 0 && err != ENOTSUP) {
		safs::log_info("master <-> chunkservers module: can't set accept filter: {}", strerr(err));
	}

	if (tcpstrlisten(newlsock, gListenHost.c_str(), gListenPort.c_str(), kMaxListenBacklog) < 0) {
		int err = errno;
		safs::log_err(
		    "master <-> chunkservers module: socket address has changed, but can't listen on socket ({}:{}): {}",
		    gListenHost, gListenPort, strerr(err));
		gListenHost = oldListenHost;
		gListenPort = oldListenPort;
		tcpclose(newlsock);
		return;
	}

	safs::log_info(
	    "master <-> chunkservers module: socket address has changed, now listen on {}:{}",
	    gListenHost, gListenPort);

	tcpclose(lsock);
	lsock = newlsock;
}

bool matocsserv_is_killed(matocsserventry* eptr) {
	return eptr != nullptr && eptr->mode == ChunkserverConnectionMode::KILL;
}

void matocsserv_request_disconnect(matocsserventry *eptr) {
	if (eptr != nullptr) { eptr->mode = ChunkserverConnectionMode::KILL; }
}

uint32_t matocsserv_get_version(matocsserventry *eptr) {
	return eptr->version;
}

int matocsserv_init() {
	gListenHost = cfg_getstring("MATOCS_LISTEN_HOST","*");
	gListenPort = cfg_getstring("MATOCS_LISTEN_PORT","9420");
	gLoadFactorPenalty = cfg_get_minmaxvalue<double>("LOAD_FACTOR_PENALTY", 0., 0., 0.5);
	gPrioritizeDataParts = static_cast<bool>(cfg_getuint32("PRIORITIZE_DATA_PARTS", 1));
	matocsserv_reload_chunk_query_cfg();

	lsock = tcpsocket();
	if (lsock < 0) {
		safs::log_err("master <-> chunkservers module: can't create socket");
		return -1;
	}

	tcpnonblock(lsock);
	tcpnodelay(lsock);
	tcpreuseaddr(lsock);

	if (tcpsetacceptfilter(lsock) < 0 && errno != ENOTSUP) {
		safs::log_info("master <-> chunkservers module: can't set accept filter");
	}

	if (tcpstrlisten(lsock, gListenHost.c_str(), gListenPort.c_str(), kMaxListenBacklog) < 0) {
		safs::log_err("master <-> chunkservers module: can't listen on {}:{}", gListenHost,
		              gListenPort);
		return -1;
	}

	safs::log_info("master <-> chunkservers module: listen on {}:{}", gListenHost, gListenPort);

	matocsserv_replication_init();

	eventloop_reloadregister(matocsserv_reload);
	eventloop_destructregister(matocsserv_term);
	eventloop_pollregister(matocsserv_desc, matocsserv_serve);
	eventloop_eachloopregister(matocsserv_flush_chunk_queries);
	eventloop_eachloopregister(matocsserv_pull_registration_budget_tick);
	// Checked at the granularity of the smallest configurable query timeout:
	// a one-second timer would let a 100 ms deadline overrun by an order of
	// magnitude, while ON_DEMAND_CHUNK_QUERY_TIMEOUT_MS is documented as a
	// maximum. The check returns immediately when nothing is pending.
	eventloop_timeregister_ms(kPendingChunkQueriesCheckPeriod_ms,
	                          matocsserv_pending_chunk_queries_check);
	// Short continuations drain large backlogs without monopolizing an event-loop turn.
	eventloop_timeregister_ms(10, matocsserv_disk_state_refreshes_check);
	return 0;
}
