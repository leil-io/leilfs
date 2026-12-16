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

#include <array>
#include <atomic>
#include <compare>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <thread>
#include <unordered_map>
#include <vector>

#include "chunkserver-common/chunk_map.h"
#include "chunkserver/io_buffers.h"
#include "common/metadata_cluster_member.h"
#include "common/pcqueue.h"
#include "protocol/SFSCommunication.h"

constexpr auto kEmptyCallback = nullptr;
constexpr auto kEmptyExtra = nullptr;

/// @brief Mode for consumer threads to pick IO jobs from the JobPool.
enum class IOPriorityMode : uint8_t {
	Fifo,   ///< Process IO jobs in the order they were added, regardless of type.
	Switch  ///< Switch between read and write jobs to prevent starvation of either type.
};

inline IOPriorityMode gIOPriorityMode;

/// The maintenance fence of a chunkserver, shared by its master job pools: one metadata server
/// connection at a time replicates and deletes here, the others are answered NOTDONE when their
/// job is dequeued. Identity registration turns it on before that server's commands arrive;
/// Master and Shadow never register by identity, so their jobs bypass it.
/// The pair outlives its connection, so a server must fence before it maintains here: until the
/// next fence, held-back jobs matching that pair can still run; other maintenance gets NOTDONE.
class MaintenanceFence {
public:
	/// What a job is stamped with when it is received: its listener, that listener's connection
	/// at the time and the fenced epoch at the time, so a reconnected server's older jobs, and a
	/// server's jobs from before its later claim on the same socket, are told from its new ones.
	struct Stamp {
		uint32_t listenerId;
		uint32_t connectionEpoch;
		uint64_t fenceEpoch;  ///< The pair's epoch at receipt, 0 without a pair.
		auto operator<=>(const Stamp &) const = default;
	};

	/// The stamp of work this chunkserver queues itself, never a metadata server's command:
	/// the delete of a part its failed write left behind. The fence never judges it.
	static constexpr Stamp kOwnWork{kMaxMetadataConnections, 0, 0};

	/// Identity registration enables tracking for both pools before maintenance arrives.
	/// Tracking survives reconnects; changing metadata protocols requires a process restart.
	void enableTracking() { trackingEnabled_.store(true, std::memory_order_release); }

	/// Whether identity registration enabled receipt stamping and worker accounting.
	bool trackingEnabled() const { return trackingEnabled_.load(std::memory_order_acquire); }

	/// The stamp a job of @p listenerId receives now.
	Stamp stamp(uint32_t listenerId) const;

	/// A closed or retired connection of @p listenerId; the jobs it left keep its stamp.
	void connectionClosed(uint32_t listenerId);

	/// Sets the pair for a higher epoch from any connection, or for the current epoch from the
	/// pair's own connection (a repeat) or from any connection once the pair's closed (a reconnect,
	/// on the same listener or another); refused for epoch 0 (no fence), a lower epoch, and
	/// another connection at the same one while the pair's is live.
	/// @return false when refused
	bool fence(uint64_t epoch, Stamp stamp);

	/// The current pair as the stamp its jobs carry, none without a fence.
	std::optional<Stamp> pair() const;

	/// Whether a replicate or delete job with @p stamp may run: no pair, or the pair's own stamp.
	bool admits(Stamp stamp) const;

	/// Admits and counts a replicate or delete job with @p stamp as running, in one step, so an
	/// ack decided meanwhile cannot miss it.
	/// @return false when the job may not run, and nothing is counted
	bool start(Stamp stamp);

	/// A job counted by start() ended.
	void end(Stamp stamp);

	/// Whether a replicate or delete job of a stamp other than @p stamp is still running.
	bool othersRunning(Stamp stamp) const;

private:
	/// Set once at identity registration, before its commands can be queued.
	std::atomic<bool> trackingEnabled_{false};
	mutable std::mutex mutex_;
	/// Each listener's connection count; guarded by mutex_.
	std::array<uint32_t, kMaxMetadataConnections> connectionEpochs_{};
	/// The fenced epoch and the connection it belongs to, as a stamp; guarded by mutex_.
	std::optional<Stamp> pair_;
	/// Running replicate and delete jobs by stamp; guarded by mutex_.
	std::map<Stamp, uint32_t> running_;
};

/**
 * @class JobPool
 * @brief Manages and processes background jobs in a thread pool.
 *
 * The JobPool class is responsible for managing and processing background jobs
 * using a pool of worker threads. It provides functions to manage jobs and
 * callbacks to process them. The class uses a producer-consumer pattern to handle
 * job requests and status updates.
 */
class JobPool {
public:
	/// @enum State
	/// @brief Represents the state of a job.
	enum class State : uint8_t {
		Disabled,   /// Job is disabled and will not be processed.
		Enabled,    /// Job is enabled and ready to be processed.
		InProgress  /// Job is currently being processed.
	};

	/// @enum ChunkOperation
	/// @brief Represents the type of operation to be performed on a chunk.
	enum ChunkOperation : uint8_t {
		Exit,     ///< Special operation to signal worker threads to exit. Master and client.
		Invalid,  ///< Invalid operation, used for testing and error handling. Master and client.
		ChangeVersion,      ///< Change the version of a chunk. Master only.
		Duplicate,          ///< Duplicate a chunk. Master only.
		Truncate,           ///< Truncate a chunk. Master only.
		DuplicateTruncate,  ///< Duplicate and truncate a chunk. Master only.
		Delete,             ///< Delete a chunk. Master only.
		Create,             ///< Create a chunk. Master only.
		Replicate,          ///< Replicate a chunk. Master only.
		ProbeVersion,       ///< Read the stored version of a chunk. Master only.
		Lock,               ///< Lock a chunk part held at a given version. Master only.
		Open,               ///< Open a chunk for reading or writing. Client only.
		Close,              ///< Close a chunk. Client only.
		GetBlocks,          ///< Get the blocks of a chunk. Client (actually other CS) only.
		Read,               ///< Read data from a chunk. Client only.
		Prefetch,           ///< Prefetch data from a chunk. Client only.
		Write               ///< Write data to a chunk. Client only.
	};

	/// @brief Callback function type for job completion.
	///
	/// @param status The status of the job.
	/// @param extra Additional data passed to the callback, like ChunkserverEntry entries.
	using JobCallback = std::function<void(uint8_t status, void *extra)>;

	/// @brief Callback function type for processing a job.
	///
	/// @return The status of the job processing.
	using ProcessJobCallback = std::function<uint8_t()>;

	/// @brief Add job functions type. It is a lambda that contains the expected parameters for add
	/// job call.
	/// @return The ID of the added job.
	using AddJobFunc = std::function<uint32_t()>;

	/// @brief Constructor for JobPool.
	///
	/// @param name Human readable name for this pool, useful for debugging.
	/// @param workers The number of worker threads in the pool.
	/// @param maxJobs The maximum number of jobs that can be queued.
	/// @param numPriorities The number of priority levels for the job queue.
	/// @throws std::runtime_error If the notifier creation fails.
	/// @note Listener 0 exists from construction; allocateListener() creates the others and
	///       returns the wakeup descriptor of any listener, including listener 0.
	/// @note After construction, call start() to spawn worker threads. This two-phase
	///       init avoids a vtable-pointer race when constructing derived classes.
	JobPool(const std::string &name, uint8_t workers, uint32_t maxJobs, uint8_t numPriorities = 1);

	/// @brief Spawns the worker threads.
	///
	/// Must be called once, after the fully-derived object has been constructed, so
	/// that virtual dispatch in the worker threads resolves correctly. Calling it
	/// more than once or before the object is fully constructed is undefined behaviour.
	void startWorkers();

	/// @brief Destructor for JobPool.
	/// @note stop() must have been called before destruction (e.g. from a derived class destructor)
	/// to ensure worker threads are shut down correctly. ~JobPool() only releases resources.
	virtual ~JobPool();

	/// @brief Shuts down all worker threads and drains pending status.
	///
	/// Enqueues one Exit job per worker (via the virtual putExitJobToQueue() so
	/// derived classes use the correct priority), joins all threads, and drains
	/// any remaining status queues. Safe to call more than once.
	void stop();

	/// @brief Adds a job to the JobPool.
	///
	/// @param operation The type of operation to be performed on the chunk.
	/// @param callback The callback function to be called upon job completion.
	/// @param extra Additional data to be passed to the callback.
	/// @param processJob The callback function to process the job.
	/// @param listenerId The ID of the listener associated with the job.
	/// @param stamp The stamp of the job's origin, for a job held back until now
	/// (addJobIfNotLocked) or queued for a closed connection; active maintenance takes the
	/// listener's current one when absent.
	/// @return The ID of the added job.
	uint32_t addJob(ChunkOperation operation, JobCallback callback, void *extra,
	                ProcessJobCallback processJob, uint32_t listenerId = 0,
	                std::optional<MaintenanceFence::Stamp> stamp = std::nullopt);

	/// Attaches the shared fence before jobs arrive. Identity registration enables its tracking.
	void setMaintenanceFence(std::shared_ptr<MaintenanceFence> fence) {
		maintenanceFence_ = std::move(fence);
	}

	const std::shared_ptr<MaintenanceFence> &maintenanceFence() const { return maintenanceFence_; }

	/// The operations the maintenance fence governs. A version change, duplicate or truncate
	/// belongs to its sender's client operation, not to maintenance, so a fence answer does not
	/// wait for one.
	static bool fencedOperation(uint32_t operation) {
		return operation == ChunkOperation::Replicate || operation == ChunkOperation::Delete;
	}

	/// @brief Returns whether all jobs in the JobPool have been processed by the worker threads.
	/// This is a very accurate way to check if there are pending jobs in the JobPool, as it counts
	/// the number of jobs that have been added but not yet passed by processCompletedJobs. Must
	/// not be used for the masterConn's jobPool due to the special behavior of the lock jobs.
	bool allJobsProcessed() const;

	/// @brief Checks if the JobPool has no jobs and no status to be sent.
	/// This function is a lighter version of allJobsProcessed that can be used for the masterConn's
	/// jobPool to check if it is idle.
	bool isEmpty();

	/// @brief Checks whether a listener has no job left, running or waiting behind a chunk lock,
	/// so its connection slot can be reused.
	/// @param listenerId The listener to check.
	/// @return True when the listener owns no job.
	bool isListenerIdle(uint32_t listenerId);

	/// @brief Allocates a listener slot lazily if not already present.
	/// Monotonically allocated; never freed during pool lifetime to prevent worker UAF.
	/// @param listenerId The ID of the listener slot to allocate.
	/// @return The notification eventfd associated with this listener.
	int allocateListener(uint32_t listenerId);

	/// @brief Returns the number of currently allocated listeners.
	uint32_t allocatedListenerCount() const;

	/// @brief Gets the number of jobs in the JobPool.
	uint32_t getJobCount() const;

	/// @brief Checks if the JobPool is full.
	bool isFull() const;

	/// @brief Disables all jobs and changes their callback function.
	///
	/// @param callback The new callback function to be set for all jobs.
	/// @param listenerId The ID of the listener associated with the jobs.
	void disableAndChangeCallbackAll(const JobCallback &callback, uint32_t listenerId = 0);

	/// @brief Disables a specific job.
	///
	/// @param jobId The ID of the job to be disabled.
	/// @param listenerId The ID of the listener associated with the job.
	void disableJob(uint32_t jobId, uint32_t listenerId = 0);

	/// @brief Disables a list of jobs.
	///
	/// @param jobIds The list of jobs by IDs to be disabled.
	/// @param listenerId The ID of the listener associated with the jobs.
	/// @return A list of job IDs that were successfully disabled.
	std::list<uint32_t> disableJobs(const std::list<uint32_t> &jobIds, uint32_t listenerId = 0);

	/// @brief Checks the status of jobs in the JobPool and calls their callbacks.
	///
	/// @param listenerId The ID of the listener associated with the jobs.
	void processCompletedJobs(uint32_t listenerId = 0);

	/// @brief Changes the callback function for a specific job.
	///
	/// @param jobId The ID of the job.
	/// @param callback The new callback function.
	/// @param extra Additional data to be passed to the new callback.
	/// @param listenerId The ID of the listener associated with the jobs.
	void changeCallback(uint32_t jobId, JobCallback callback, void *extra, uint32_t listenerId = 0);

	/// @brief Changes the callback function for a list of jobs.
	///
	/// @param jobIds The list of jobs by IDs.
	/// @param callback The new callback function.
	/// @param listenerId The ID of the listener associated with the jobs.
	void changeCallback(std::list<uint32_t> &jobIds, const JobCallback &callback,
	                    uint32_t listenerId = 0);

protected:
	/// @brief Represents a job in the JobPool.
	struct Job {
		uint32_t jobId;                 // The ID of the job.
		JobCallback callback;           // The callback function to be called upon job completion.
		ProcessJobCallback processJob;  // The callback function to process the job.
		void *extra;                    // Additional data for the callback.
		JobPool::State state;           // The state of the job.
		uint32_t listenerId;            // The ID of the listener associated with the job.
		MaintenanceFence::Stamp stamp;  // The origin the maintenance fence judges the job by.
	};

	/// @brief Structure to hold information about a listener.
	struct ListenerInfo {
		int notifierFD{-1};        /// File descriptor for notifications.
		std::mutex notifierMutex;  /// Mutex for event notifications.
		std::mutex jobsMutex;      /// Mutex for job operations.
		std::queue<std::pair<uint32_t, uint8_t>> statusQueue;        /// Queue for job statuses.
		std::unordered_map<uint32_t, std::unique_ptr<Job>> jobHash;  /// Hash map of job.
		uint32_t nextJobId{1};                                       /// Next job ID to be assigned.
		std::atomic<uint32_t> deferredJobs{0};  /// Jobs waiting behind a chunk lock.
	};

	/// @brief Resolves the listener a job must land on, falling back to listener zero when the
	/// caller names one that does not exist. Never allocates: a job path has no way to recover
	/// from a failed allocation.
	/// @param listenerId Corrected in place when it does not name an allocated listener.
	/// @param caller Name of the calling function, for the warning.
	/// @return The listener that will own the job, never null.
	ListenerInfo *listenerForJob(uint32_t &listenerId, const char *caller);

	/// @brief Worker thread function.
	/// @param poolName Parent pool name, used to name the specific thread.
	/// @param workerId Worker index in this pool, used to name the thread.
	void workerThread(const std::string &poolName, uint8_t workerId);

	/// @brief Sends the status of a job.
	///
	/// @param jobId The ID of the job.
	/// @param status The status of the job.
	/// @param listenerId The ID of the listener associated with the job.
	void sendStatus(uint32_t jobId, uint8_t status, uint32_t listenerId = 0);

	/// @brief Receives the status of a job.
	///
	/// @param jobId The ID of the job.
	/// @param status The status of the job.
	/// @param listenerId The ID of the listener associated with the job.
	/// @return true if a status was received, false if the queue was empty.
	bool receiveStatus(uint32_t &jobId, uint8_t &status, uint32_t listenerId = 0);

	/// @brief Puts an exit job into the job queue.
	virtual void putExitJobToQueue();

	/// @brief Puts a job into the job queue.
	/// @param jobId The ID of the job to be added.
	/// @param operation The type of operation to be performed on the chunk.
	/// @param jobPtrArg A pointer to the data of the job to be added.
	virtual void putToJobQueue(uint32_t jobId, uint32_t operation, uint8_t *jobPtrArg);

	/// @brief Gets a job from the job queue.
	/// @param jobId The ID of the job to be retrieved.
	/// @param operation The type of operation to be performed on the chunk.
	/// @param jobPtrArg A pointer to the data of the job to be retrieved.
	virtual void getFromJobQueue(uint32_t *jobId, uint32_t *operation, uint8_t **jobPtrArg);

	/// @brief Monotonically allocated table of listeners. Lazily allocated on first use,
	/// never freed during pool lifetime to eliminate worker thread use-after-free hazards.
	std::array<std::atomic<ListenerInfo *>, kMaxMetadataConnections> listenerInfos_{};
	/// The chunkserver's maintenance fence, null for pools that are never fenced (clients).
	std::shared_ptr<MaintenanceFence> maintenanceFence_;
	std::string name_;                       /// Human readable id of the JobPool.
	uint8_t workers;                         /// Number of worker threads in the pool.
	std::vector<std::thread> workerThreads;  /// Vector of worker threads.
	std::unique_ptr<ProducerConsumerQueueWithPriority> jobsQueue;  /// Queue for jobs.
	/// Counter for unprocessed jobs, i.e jobs that have been added to the JobPool but have not yet
	/// been passed by processCompletedJobs and had their callbacks called. This is used to make
	/// sure the JobPool is truly empty when stopping the chunkserver.
	std::atomic<uint32_t> unprocessedJobs_{0};
	/// Guards against double-shutdown (stop() called more than once or from destructor).
	std::atomic<bool> stopped_{false};
};

/**
 * @class MasterJobPool
 * @brief Specialized JobPool for managing master server related jobs with chunk lock handling.
 *
 * The MasterJobPool class extends the JobPool class to provide additional functionality for
 * managing jobs related to master server operations, including handling chunk locks.
 */
class MasterJobPool : public JobPool {
public:
	/// @brief Function type for creating lock job callbacks based on chunk information and listener
	/// ID.
	using LockJobCallbackMaker =
	    std::function<JobCallback(ChunkWithType chunkWithType, uint32_t listenerId)>;

	/// @brief Constructor for MasterJobPool.
	/// @param name Human readable name for this pool, useful for debugging.
	/// @param workers The number of worker threads in the pool.
	/// @param maxJobs The maximum number of jobs that can be queued.
	MasterJobPool(const std::string &name, uint8_t workers, uint32_t maxJobs)
	    : JobPool(name, workers, maxJobs) {
		startWorkers();
	}

	/// What startChunkLock did with a lock request.
	enum class LockStart : uint8_t {
		kInstalled,  ///< A new lock, in place of an older lock of another metadata server if any,
		             ///< or the requester's own lock left behind by a closed connection, adopted.
		kExisting,   ///< The requester's lock was there already: a retransmission.
		kRefused,    ///< Another metadata server holds the lock at the same or a newer version.
	};

	/// Enables identity lock rules and shared maintenance tracking, permanently.
	void enableIdentityMode();

	/// @see enableIdentityMode
	bool identityMode() const { return identityMode_.load(std::memory_order_relaxed); }

	/// @brief Adds a job to the JobPool if the chunk is not locked.
	/// If the chunk is locked, the job will be stored and added once the lock is released.
	/// @param chunkWithType The chunk and its type associated with the job.
	/// @param operation The type of operation to be performed on the chunk.
	/// @param callback The callback function to be called upon job completion.
	/// @param extra Additional data to be passed to the callback.
	/// @param processJob The callback function to process the job.
	/// @param listenerId The ID of the listener associated with the job.
	/// @param stamp The job's origin under the maintenance fence; active maintenance takes the
	/// listener's current one when absent.
	/// @return The ID of the added job, or the lock job ID if the chunk is locked.
	uint32_t addJobIfNotLocked(ChunkWithType chunkWithType, ChunkOperation operation,
	                           JobCallback callback, void *extra, ProcessJobCallback processJob,
	                           uint32_t listenerId = 0,
	                           std::optional<MaintenanceFence::Stamp> stamp = std::nullopt);

	/// @brief Changes the callback function for all lock jobs associated with a specific listener.
	/// This function is used to update the callback for all lock jobs when the master server
	/// disconnects to ensure that no chunks with broken data remain registered.
	/// The locks themselves stay, marked orphaned: their owner's next request adopts them
	/// (startChunkLock).
	/// @param lockJobCallbackMaker The function to create new callback functions for all lock jobs.
	/// @param listenerId The ID of the listener associated with the lock jobs.
	void changeLockJobsCallback(const LockJobCallbackMaker &lockJobCallbackMaker,
	                            uint32_t listenerId = 0);

	/// @brief Moves the lock jobs of a listener whose connection slot will be reused to a stable
	/// listener. The chunk locks and their deferred jobs remain active, but their completions no
	/// longer keep the retiring listener busy or reach a future connection in the same slot; they
	/// are delivered through the stable listener like any other completion.
	/// A lock requested on the listener before is refused (lockConnectionEpoch), so a lock job
	/// that was still waiting for its part cannot leave a lock behind on it.
	/// @param lockJobCallbackMaker Creates the connection-independent completion callback.
	/// @param listenerId The listener whose lock jobs are moved.
	/// @param callbackListenerId The stable listener that receives the lock jobs.
	void detachLockJobs(const LockJobCallbackMaker &lockJobCallbackMaker, uint32_t listenerId,
	                    uint32_t callbackListenerId = 0);

	/// @brief The epoch of a listener's connection, which changes whenever the connection closes
	/// or retires (changeLockJobsCallback, detachLockJobs).
	/// @param listenerId The listener whose epoch is read.
	/// @return The epoch to pass to startChunkLock for a lock requested now.
	uint32_t lockConnectionEpoch(uint32_t listenerId);

	/// @brief Starts a chunk lock job for a specific chunk and type.
	/// This function is triggered when the master server sends a chunk lock request for a chunk
	/// that is not currently locked. It adds a lock job to the JobPool and associates it with the
	/// locked chunk. If the chunk is already locked, it adds no job, as the existing lock job will
	/// be responsible for handling the lock.
	/// In identity mode a lock keeps the metadata server that installed it and the version it was
	/// taken at, and only a request of that server is a retransmission: a lock of another server
	/// at a newer version replaces the existing one, which sends no notice and releases its
	/// deferred jobs, and one at the same or an older version is refused.
	/// A lock whose connection closed or retired reports to no metadata server any more: its
	/// owner's next request adopts it instead of passing for a retransmission, so that the
	/// notice of the write under it reaches the connection that asked. The write session that
	/// joined the lock and the jobs deferred behind it stay as they are, and the lock keeps its
	/// version unless the request names a newer one.
	/// @param callback The callback function to be called when the lock is released.
	/// @param packet The packet to be sent to the master server with the write end status.
	/// @param chunkId The ID of the chunk to be locked.
	/// @param chunkType The type of the chunk to be locked.
	/// @param ownerId The metadata server that asks for the lock.
	/// @param chunkVersion The chunk version the lock is taken at.
	/// @param listenerId The ID of the listener associated with the job.
	/// @param connectionEpoch The listener's epoch when the lock was requested; a lock whose
	/// connection closed since is refused, as one whose request was lost with the connection.
	/// @return kInstalled when the lock job was added (the packet now belongs to it).
	LockStart startChunkLock(const JobPool::JobCallback &callback, void *packet, uint64_t chunkId,
	                         ChunkPartType chunkType, uint32_t ownerId, uint32_t chunkVersion,
	                         uint32_t listenerId = 0,
	                         std::optional<uint32_t> connectionEpoch = std::nullopt);

	/// @brief Enforces a chunk lock for a specific chunk and type.
	/// This function is called when the client sends a write initialization for a chunk that is
	/// already locked, to ensure that the lock is properly enforced. From now on, the master
	/// requests on the locked chunk will wait for the lock to be released before being processed.
	/// In identity mode the session joins only a lock taken at its own chunk version.
	/// @param chunkId The ID of the chunk to enforce the lock on.
	/// @param chunkType The type of the chunk to enforce the lock on.
	/// @param chunkVersion The chunk version of the write session.
	/// @return The identity of the lock the session joined, 0 if it joined none.
	uint64_t enforceChunkLock(uint64_t chunkId, ChunkPartType chunkType, uint32_t chunkVersion);

	/// @brief Reserves the lock taken at a write session's chunk version, at its write init.
	/// In identity mode the session joins a lock only once its open found the part at the
	/// session's version; until then the reservation makes requests wait behind the lock.
	/// @param chunkId The ID of the locked chunk.
	/// @param chunkType The type of the locked chunk.
	/// @param chunkVersion The chunk version of the write session.
	/// @return The identity of the reserved lock, 0 if no lock was taken at that version.
	uint64_t reserveChunkLock(uint64_t chunkId, ChunkPartType chunkType, uint32_t chunkVersion);

	/// @brief Releases a reservation once the session's open checked the part's version.
	/// Requests the reservation alone held back go ahead; a lock ended or replaced meanwhile
	/// keeps nothing of it.
	/// @param chunkId The ID of the locked chunk.
	/// @param chunkType The type of the locked chunk.
	/// @param lockIdentity The reserved lock (reserveChunkLock).
	void releaseChunkLockReservation(uint64_t chunkId, ChunkPartType chunkType,
	                                 uint64_t lockIdentity);

	/// @brief Ends a chunk lock for a specific chunk and type.
	/// This function is called when cleaning up the write operation on the locked chunk, to end the
	/// lock and allow any pending jobs to be added and processed. It sends the write end status to
	/// the master server and removes the lock job from the JobPool.
	/// In identity mode only the lock the session joined is ended.
	/// @param chunkId The ID of the chunk to end the lock on.
	/// @param chunkType The type of the chunk to end the lock on.
	/// @param status The status to be sent to the master server for the write end.
	/// @param lockIdentity The lock the session joined (enforceChunkLock).
	void endChunkLock(uint64_t chunkId, ChunkPartType chunkType, uint8_t status,
	                  uint64_t lockIdentity);

	/// @brief Erases a chunk lock for a specific chunk and type.
	/// This function is called when the master server sends a chunk unlock request for a chunk that
	/// is currently locked. It removes the lock job from the JobPool and allows any pending jobs
	/// that were waiting for the lock to be released to be added and processed.
	/// In identity mode only a request of the metadata server that installed the lock erases it.
	/// @param chunkId The ID of the chunk to erase the lock on.
	/// @param chunkType The type of the chunk to erase the lock on.
	/// @param ownerId The metadata server that asks for the unlock.
	void eraseChunkLock(uint64_t chunkId, ChunkPartType chunkType, uint32_t ownerId);

	/// @brief Releases a chunk lock no write session uses, at the request of its metadata server:
	/// a client whose grant ended before it opened the part never opens it, so no session would
	/// end the lock. The lock's version is not compared: outside identity mode it does not follow
	/// version changes (followChunkLockVersion) and a session joins it whatever its version.
	/// @param chunkId The ID of the locked chunk.
	/// @param chunkType The type of the locked chunk.
	/// @param ownerId The metadata server that asks for the release, 0 while not identified.
	/// @param listenerId The asking connection's listener: before an Absent or OtherOwner answer
	/// every completion queued on it is processed, the notice of a lock the asker marked and that
	/// just ended with its session included, so the answer never overtakes that notice.
	/// @return What became of the lock.
	UnusedChunkLockRelease releaseUnusedChunkLock(uint64_t chunkId, ChunkPartType chunkType,
	                                              uint32_t ownerId, uint32_t listenerId);

	/// In identity mode, moves the lock's version to @p newVersion when the metadata server that
	/// installed it changed the part's version, so its next write session finds its lock.
	void followChunkLockVersion(uint64_t chunkId, ChunkPartType chunkType, uint32_t ownerId,
	                            uint32_t newVersion);

private:
	/// @brief Structure to hold information about a locked chunk.
	struct LockedChunkData {
		uint32_t lockJobId;   /// The ID of the lock job associated with the locked chunk.
		uint32_t listenerId;  /// The ID of the listener associated with the locked chunk.
		/// A vector of functions to add pending jobs to be executed once the lock is released.
		std::vector<AddJobFunc> pendingAddJobs;
		/// Flag to indicate if the write initialization has been received for the locked chunk.
		bool writeInitReceived = false;
		/// Write sessions whose open has not checked the part's version yet; requests wait
		/// behind them as behind a received write init.
		uint32_t reservedOpens = 0;
		/// The lock's own identity: lock job ids are per listener and change when the job is
		/// detached, so they cannot tell two locks of a chunk apart.
		uint64_t identity = 0;
		/// The metadata server that installed the lock; kept when the lock job is detached.
		uint32_t ownerId = 0;
		/// The chunk version the lock was taken at.
		uint32_t version = 0;
		/// The lock's connection closed or retired (changeLockJobsCallback, detachLockJobs), so
		/// its notice reaches no metadata server: the owner's next request adopts the lock.
		bool orphaned = false;

		LockedChunkData(uint32_t lockJobId, uint32_t listenerId)
		    : lockJobId(lockJobId), listenerId(listenerId) {}

		LockedChunkData() = default;
	};

	/// @brief Adds a lock job to the JobPool for a specific chunk and type.
	/// This function is used to create a lock job that will be associated with a locked chunk.
	/// @param callback The callback function to be called when the lock is released.
	/// @param extra Additional data to be passed to the callback.
	/// @param listenerId The ID of the listener associated with the job.
	/// @return The ID of the added lock job.
	uint32_t addLockJob(JobCallback callback, void *extra, uint32_t listenerId = 0);

	/// @brief Releases a chunk lock entry for a specific chunk and type.
	/// This is a helper function that returns the lock job ID, listener ID, and pending jobs
	/// associated with a locked chunk if found, and removes the lock entry from the internal map.
	/// @param chunkId The ID of the chunk to release the lock on.
	/// @param chunkType The type of the chunk to release the lock on.
	/// @param callerName The name of the function calling this helper, used for logging.
	/// @param lockJobId The ID of the lock job associated with the chunk.
	/// @param listenerId The ID of the listener associated with the lock job.
	/// @param pendingAddJobs The list of pending jobs associated with the locked chunk.
	/// @return true if the lock entry was found and released, false otherwise.
	/// In identity mode, a lock another metadata server than @p ownerId installed, or another
	/// lock than @p identity, is left in place. With @p endStatus the lock's write end notice is
	/// queued before the entry goes, so whoever finds no lock finds its notice already queued.
	bool releaseChunkLockEntry(uint64_t chunkId, ChunkPartType chunkType, const char *callerName,
	                           std::optional<uint32_t> ownerId, std::optional<uint64_t> identity,
	                           uint32_t &lockJobId, uint32_t &listenerId,
	                           std::vector<AddJobFunc> &pendingAddJobs,
	                           std::optional<uint8_t> endStatus = std::nullopt);

	/// Removes a lock job and its unsent notice packet, without calling its callback.
	void dropLockJob(uint32_t lockJobId, uint32_t listenerId);

	/// Mutex to protect access to the chunkToJobReplyMap_.
	std::mutex chunkToJobReplyMapMutex_;
	/// Map to associate locked chunks with their corresponding lock job and pending jobs.
	std::unordered_map<ChunkWithType, LockedChunkData, KeyOperations, KeyOperations>
	    chunkToJobReplyMap_;
	/// @see enableIdentityMode
	std::atomic<bool> identityMode_{false};
	/// The connection epoch of each listener; guarded by chunkToJobReplyMapMutex_.
	std::array<uint32_t, kMaxMetadataConnections> lockConnectionEpochs_{};
	/// The identity of the next installed lock; guarded by chunkToJobReplyMapMutex_.
	uint64_t nextLockIdentity_{1};
};

/**
 * @class ClientJobPool
 * @brief Specialized JobPool for managing client server related jobs.
 *
 * The ClientJobPool class extends the JobPool class to provide additional functionality for
 * managing jobs related to client server operations. It includes a mechanism to prioritize read and
 * write jobs based on the IOPriorityMode.
 */
class ClientJobPool : public JobPool {
public:
	/// @brief Constructor for ClientJobPool.
	/// @param name Human readable name for this pool, useful for debugging.
	/// @param workers The number of worker threads in the pool.
	/// @param maxJobs The maximum number of jobs that can be queued.
	ClientJobPool(const std::string &name, uint8_t workers, uint32_t maxJobs,
	              IOPriorityMode ioPriorityMode)
	    : JobPool(name, workers, maxJobs, ioPriorityMode == IOPriorityMode::Fifo ? 2 : 3),
	      ioPriorityMode_(ioPriorityMode) {
		if (ioPriorityMode_ == IOPriorityMode::Switch) {
			preferredIOType_.store(kPreferRead);
		} else {
			preferredIOType_.store(kPreferAny);
		}

		startWorkers();
	}

	/// @brief Destructor for ClientJobPool.
	/// Calls stop() while the derived object is still alive so that
	/// putExitJobToQueue() virtual dispatch resolves to the correct override,
	/// enqueuing Exit at the right (lowest) priority.
	~ClientJobPool() override;

private:
	constexpr static uint8_t kPreferAny = 0;
	constexpr static uint8_t kReadLevel = 1;
	constexpr static uint8_t kWriteLevelFifoMode = kReadLevel;
	constexpr static uint8_t kWriteLevelSwitchMode = 2;

	constexpr static uint8_t kPreferRead = kReadLevel;
	constexpr static uint8_t kPreferWrite = kWriteLevelSwitchMode;
	constexpr static uint8_t kSwitchValue = kPreferRead ^ kPreferWrite;

	/// @brief Gets the job priority based on the operation type.
	/// @param operation The type of operation to be performed on the chunk.
	/// @return The priority of the job, where lower values indicate higher priority.
	uint8_t getJobPriority(ChunkOperation operation);

	/// @brief Puts an exit job into the client job queue.
	void putExitJobToQueue() override;

	/// @brief Puts a job into the client job queue.
	/// @note The ClientJobPool uses the priority parameter of the put function to give higher
	/// priority to Open, Close and GetBlocks operations.
	/// @param jobId The ID of the job to be added.
	/// @param operation The type of operation to be performed on the chunk.
	/// @param jobPtrArg A pointer to the data of the job to be added.
	void putToJobQueue(uint32_t jobId, uint32_t operation, uint8_t *jobPtrArg) override;

	/// @brief Gets a job from the client job queue.
	/// @note The ClientJobPool uses the preferredIOType_ member to switch between preferring read
	/// and write jobs when the IOPriorityMode is set to Switch. The preferredIOType_ is updated
	/// every time a job is retrieved from the queue if in switch mode, to give more balanced access
	/// to read and write operations.
	/// @param jobId The ID of the job to be retrieved.
	/// @param operation The type of operation to be performed on the chunk.
	/// @param jobPtrArg A pointer to the data of the job to be retrieved.
	void getFromJobQueue(uint32_t *jobId, uint32_t *operation, uint8_t **jobPtrArg) override;

	/// The preferred IO type for the Switch mode, used to switch between read and write jobs.
	std::atomic<uint8_t> preferredIOType_;
	IOPriorityMode ioPriorityMode_;
};

/// @brief Adds an open job to the ClientJobPool.
///
/// @param jobPool The ClientJobPool instance.
/// @param callback The callback function to be called upon job completion.
/// @param chunkId The ID of the chunk.
/// @param chunkType The type of the chunk.
/// @param chunkVersion When set, the part opens only at this version (WRONGVERSION otherwise).
/// @param atVersion Runs once the version matched, while the part is still held.
/// @param listenerId The ID of the listener associated with the job.
/// @return The ID of the added job.
uint32_t job_open(ClientJobPool &jobPool, JobPool::JobCallback callback, uint64_t chunkId,
                  ChunkPartType chunkType, std::optional<uint32_t> chunkVersion,
                  std::function<void()> atVersion, uint32_t listenerId = 0);

/// @brief Adds a close job to the JobPool.
///
/// @param jobPool The JobPool instance.
/// @param callback The callback function to be called upon job completion.
/// @param chunkId The ID of the chunk.
/// @param chunkType The type of the chunk.
/// @param listenerId The ID of the listener associated with the job.
/// @return The ID of the added job.
uint32_t job_close(ClientJobPool &jobPool, JobPool::JobCallback callback, uint64_t chunkId,
                   ChunkPartType chunkType, uint32_t listenerId = 0);

/// @brief Adds a read job to the ClientJobPool.
///
/// @param jobPool The ClientJobPool instance.
/// @param callback The callback function to be called upon job completion.
/// @param chunkId The ID of the chunk.
/// @param version The version of the chunk.
/// @param chunkType The type of the chunk.
/// @param offset The offset to read from.
/// @param size The size to read.
/// @param maxBlocksToBeReadBehind The maximum blocks to be read behind.
/// @param blocksToBeReadAhead The blocks to be read ahead.
/// @param outputBuffer The output buffer for the read data.
/// @param performHddOpen Whether to perform HDD open.
/// @param listenerId The ID of the listener associated with the job.
/// @return The ID of the added job.
uint32_t job_read(ClientJobPool &jobPool, JobPool::JobCallback callback, uint64_t chunkId,
                  uint32_t version, ChunkPartType chunkType, uint32_t offset, uint32_t size,
                  uint32_t maxBlocksToBeReadBehind, uint32_t blocksToBeReadAhead,
                  OutputBuffer *outputBuffer, bool performHddOpen, uint32_t listenerId = 0);

/// @brief Adds a prefetch job to the ClientJobPool.
///
/// @param jobPool The ClientJobPool instance.
/// @param chunkId The ID of the chunk.
/// @param chunkType The type of the chunk.
/// @param firstBlockToBePrefetched The first block to be prefetched.
/// @param blocksToBePrefetched The number of blocks to be prefetched.
/// @param listenerId The ID of the listener associated with the job.
/// @return The ID of the added job.
uint32_t job_prefetch(ClientJobPool &jobPool, uint64_t chunkId, ChunkPartType chunkType,
                      uint32_t firstBlockToBePrefetched, uint32_t blocksToBePrefetched,
                      uint32_t listenerId = 0);

/// @brief Adds a write job to the ClientJobPool.
///
/// @param jobPool The ClientJobPool instance.
/// @param callback The callback function to be called upon job completion.
/// @param chunkId The ID of the chunk.
/// @param chunkVersion The version of the chunk.
/// @param chunkType The type of the chunk.
/// @param inputBuffers The input buffers containing the data, offsets, block indexes and CRCs to be
/// written.
/// @param listenerId The ID of the listener associated with the job.
/// @return The ID of the added job.
uint32_t job_write(ClientJobPool &jobPool, JobPool::JobCallback callback, uint64_t chunkId,
                   uint32_t chunkVersion, ChunkPartType chunkType,
                   std::vector<InputBuffer *> inputBuffers, uint32_t listenerId = 0);

/// @brief Adds a get blocks job to the ClientJobPool.
///
/// @param jobPool The ClientJobPool instance.
/// @param callback The callback function to be called upon job completion.
/// @param chunkId The ID of the chunk.
/// @param version The version of the chunk.
/// @param chunkType The type of the chunk.
/// @param blocks The blocks to get.
/// @param listenerId The ID of the listener associated with the job.
/// @return The ID of the added job.
uint32_t job_get_blocks(ClientJobPool &jobPool, JobPool::JobCallback callback, uint64_t chunkId,
                        uint32_t version, ChunkPartType chunkType, uint16_t *blocks,
                        uint32_t listenerId = 0);

/// @brief Adds a replicate job to the JobPool.
///
/// @param jobPool The MasterJobPool instance.
/// @param callback The callback function to be called upon job completion.
/// @param extra Additional data to be passed to the callback.
/// @param chunkId The ID of the chunk.
/// @param chunkVersion The version of the chunk.
/// @param chunkType The type of the chunk.
/// @param sourcesBufferSize The size of the sources buffer.
/// @param sourcesBuffer The sources buffer.
/// @param listenerId The ID of the listener associated with the job.
/// @return The ID of the added job.
uint32_t job_replicate(MasterJobPool &jobPool, JobPool::JobCallback callback, void *extra,
                       uint64_t chunkId, uint32_t chunkVersion, ChunkPartType chunkType,
                       uint32_t sourcesBufferSize, const uint8_t *sourcesBuffer,
                       uint32_t listenerId = 0);

/// @brief Adds an invalid job to the JobPool.
///
/// @param jobPool The MasterJobPool instance.
/// @param callback The callback function to be called upon job completion.
/// @param extra Additional data to be passed to the callback.
/// @param listenerId The ID of the listener associated with the job.
/// @return The ID of the added job.
uint32_t job_invalid(MasterJobPool &jobPool, JobPool::JobCallback callback, void *extra,
                     uint32_t listenerId = 0);

/// @brief Adds a delete job to the JobPool.
///
/// @param jobPool The MasterJobPool instance.
/// @param callback The callback function to be called upon job completion.
/// @param extra Additional data to be passed to the callback.
/// @param chunkId The ID of the chunk.
/// @param chunkVersion The version of the chunk.
/// @param chunkType The type of the chunk.
/// @param listenerId The ID of the listener associated with the job.
/// @param stamp Origin override, or MaintenanceFence::kOwnWork for this server's own cleanup.
/// Tracked maintenance takes its receipt stamp when absent.
/// @return The ID of the added job.
uint32_t job_delete(MasterJobPool &jobPool, JobPool::JobCallback callback, void *extra,
                    uint64_t chunkId, uint32_t chunkVersion, ChunkPartType chunkType,
                    uint32_t listenerId = 0,
                    std::optional<MaintenanceFence::Stamp> stamp = std::nullopt);

/// @brief Adds a create job to the JobPool.
///
/// @param jobPool The MasterJobPool instance.
/// @param callback The callback function to be called upon job completion.
/// @param extra Additional data to be passed to the callback.
/// @param chunkId The ID of the chunk.
/// @param chunkVersion The version of the chunk.
/// @param chunkType The type of the chunk.
/// @param listenerId The ID of the listener associated with the job.
/// @return The ID of the added job.
uint32_t job_create(MasterJobPool &jobPool, JobPool::JobCallback callback, void *extra,
                    uint64_t chunkId, uint32_t chunkVersion, ChunkPartType chunkType,
                    uint32_t listenerId = 0);

/// @brief Adds a change version job to the JobPool.
///
/// @param jobPool The MasterJobPool instance.
/// @param callback The callback function to be called upon job completion.
/// @param extra Additional data to be passed to the callback.
/// @param chunkId The ID of the chunk.
/// @param chunkVersion The version of the chunk.
/// @param chunkType The type of the chunk.
/// @param newChunkVersion The new version of the chunk.
/// @param listenerId The ID of the listener associated with the job.
/// @return The ID of the added job.
uint32_t job_version(MasterJobPool &jobPool, const JobPool::JobCallback &callback, void *extra,
                     uint64_t chunkId, uint32_t chunkVersion, ChunkPartType chunkType,
                     uint32_t newChunkVersion, uint32_t listenerId = 0);

/// @brief Adds a job that reads the stored version of a chunk part into @p version.
/// @param jobPool The MasterJobPool instance.
/// @param callback The callback function to be called when the job is finished.
/// @param extra Extra data passed to the callback.
/// @param chunkId The ID of the chunk.
/// @param chunkType The type of the chunk part.
/// @param version Receives the stored version; shared with the callback so it survives a
/// connection close that replaces the callback while the worker still writes it.
/// @param listenerId The listener that receives the completion.
/// @return The ID of the added job.
uint32_t job_probe(MasterJobPool &jobPool, JobPool::JobCallback callback, void *extra,
                   uint64_t chunkId, ChunkPartType chunkType, std::shared_ptr<uint32_t> version,
                   uint32_t listenerId = 0);

/// @brief Adds a job that runs @p install while the chunk part is held at @p chunkVersion, so a
/// lock is installed only on a part at the version it names. A part that is missing or at
/// another version fails the job (NOCHUNK, WRONGVERSION) without running @p install.
/// @param install Installs the lock and returns the status the lock request is answered with.
/// @return The ID of the added job.
uint32_t job_lock(MasterJobPool &jobPool, JobPool::JobCallback callback, void *extra,
                  uint64_t chunkId, ChunkPartType chunkType, uint32_t chunkVersion,
                  std::function<uint8_t()> install, uint32_t listenerId = 0);

/// @brief Adds a truncate job to the JobPool.
///
/// @param jobPool The MasterJobPool instance.
/// @param callback The callback function to be called upon job completion.
/// @param extra Additional data to be passed to the callback.
/// @param chunkId The ID of the chunk.
/// @param chunkType The type of the chunk.
/// @param chunkVersion The version of the chunk.
/// @param newChunkVersion The new version of the chunk.
/// @param length The length to truncate to.
/// @param listenerId The ID of the listener associated with the job.
/// @return The ID of the added job.
uint32_t job_truncate(MasterJobPool &jobPool, const JobPool::JobCallback &callback, void *extra,
                      uint64_t chunkId, ChunkPartType chunkType, uint32_t chunkVersion,
                      uint32_t newChunkVersion, uint32_t length, uint32_t listenerId = 0);

/// @brief Adds a duplicate job to the JobPool.
///
/// @param jobPool The MasterJobPool instance.
/// @param callback The callback function to be called upon job completion.
/// @param extra Additional data to be passed to the callback.
/// @param chunkId The ID of the chunk.
/// @param chunkVersion The version of the chunk.
/// @param newChunkVersion The new version of the chunk.
/// @param chunkType The type of the chunk.
/// @param chunkIdCopy The ID of the chunk to copy.
/// @param chunkVersionCopy The version of the chunk to copy.
/// @param listenerId The ID of the listener associated with the job.
/// @return The ID of the added job.
uint32_t job_duplicate(MasterJobPool &jobPool, const JobPool::JobCallback &callback, void *extra,
                       uint64_t chunkId, uint32_t chunkVersion, uint32_t newChunkVersion,
                       ChunkPartType chunkType, uint64_t chunkIdCopy, uint32_t chunkVersionCopy,
                       uint32_t listenerId = 0);

/// @brief Adds a duplicate and truncate job to the JobPool.
///
/// @param jobPool The MasterJobPool instance.
/// @param callback The callback function to be called upon job completion.
/// @param extra Additional data to be passed to the callback.
/// @param chunkId The ID of the chunk.
/// @param chunkVersion The version of the chunk.
/// @param newChunkVersion The new version of the chunk.
/// @param chunkType The type of the chunk.
/// @param chunkIdCopy The ID of the chunk to copy.
/// @param chunkVersionCopy The version of the chunk to copy.
/// @param length The length to truncate to.
/// @param listenerId The ID of the listener associated with the job.
/// @return The ID of the added job.
uint32_t job_duptrunc(MasterJobPool &jobPool, const JobPool::JobCallback &callback, void *extra,
                      uint64_t chunkId, uint32_t chunkVersion, uint32_t newChunkVersion,
                      ChunkPartType chunkType, uint64_t chunkIdCopy, uint32_t chunkVersionCopy,
                      uint32_t length, uint32_t listenerId = 0);
