/*
   Copyright 2023 Leil Storage OÜ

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

#pragma once

#include "common/platform.h"

#include <boost/shared_ptr.hpp>
#include <atomic>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>

#include "chunkserver-common/chunk_interface.h"
#include "chunkserver-common/disk_interface.h"
#include "common/chunk_version_with_todel_flag.h"
#include "common/chunk_with_version_and_type.h"
#include "protocol/chunks_with_type.h"

#define ChunkNotFound nullptr

// master reports
inline std::deque<ChunkWithType> gDamagedChunks;
inline std::deque<ChunkWithType> gLostChunks;
inline std::deque<ChunkWithVersionAndType> gNewChunks;

/// Why a part report entered gNewChunks. Master takes every report and must tell the disk scan
/// ones apart; a metadata server that gets no inventory takes only marked and disk state ones.
enum class ChunkReportOrigin : uint8_t {
	kOther,      ///< Any other report: a part listed by a disk that keeps its own index.
	kDiskScan,   ///< Found by a disk scan: Master gets a batch holding one as registration.
	kDiskState,  ///< Sent again after its disk's removal mark or read-only state changed.
};

struct ChunkReportOriginRun {
	std::size_t count;         ///< How many consecutive entries of gNewChunks share the origin.
	ChunkReportOrigin origin;  ///< Why those entries were queued.
};

/// Consecutive origins of entries in gNewChunks, stored as run lengths. The
/// counts always add up to gNewChunks.size(). Guarded by gMasterReportsLock.
inline std::deque<ChunkReportOriginRun> gNewChunkReportOriginRuns;
inline std::atomic<uint32_t> gErrorCounter = 0;
inline std::atomic_bool gHddSpaceChanged = false;

inline std::thread gDisksThread, gDelayedThread, gTesterThread;
inline std::thread gChunkTesterThread;

inline std::atomic_bool gTerminate = false;
inline uint8_t gDiskActions = 0;  // no need for atomic; guarded by gDisksMutex
inline std::atomic_bool gResetTester = false;

// master reports = damaged chunks, lost chunks, new chunks
inline std::mutex gMasterReportsLock;

/// Shared sweep state, also read by producers that already hold gChunksMapMutex.
inline std::atomic_bool gRegistrationSweepActive{false};

/// Appends a chunk report and records its origin in the same critical section.
inline void hddEnqueueChunkReport(const ChunkWithVersionAndType &chunk, ChunkReportOrigin origin) {
	if (gRegistrationSweepActive.load(std::memory_order_acquire)) { return; }
	std::lock_guard lockGuard(gMasterReportsLock);
	// Registration start clears the queue under this lock after enabling suppression.
	if (gRegistrationSweepActive.load(std::memory_order_acquire)) { return; }
	gNewChunks.push_back(chunk);
	if (gNewChunkReportOriginRuns.empty() || gNewChunkReportOriginRuns.back().origin != origin) {
		gNewChunkReportOriginRuns.push_back({1, origin});
	} else {
		++gNewChunkReportOriginRuns.back().count;
	}
}

/// Snapshot a part while its metadata is protected by the registry or chunk lock.
inline ChunkWithVersionAndType hddChunkRegistrationEntry(const IChunk &chunk) {
	const auto *disk = chunk.owner();
	return {chunk.id(),
	        common::combineVersionWithTodelFlag(chunk.version(),
	                                            disk != nullptr && disk->isMarkedForDeletion()),
	        chunk.type()};
}

/// Avoid and point out possible deadlocks, by waiting for the specified time to
/// release the condition variable waiting on a Chunk. The number is small
/// enough not to stop the operation (mount retries) and big enough to detect
/// unusual/unexpected behavior.
static constexpr uint8_t kSecondsToWaitForLockedChunk_ = 30;

/// Adds the error to the Disk owner of chunk in a thread sage way and preserves
/// the errno to be used in later checks.
void hddAddErrorAndPreserveErrno(IChunk *chunk);

/// Adds the chunk to the damaged chunks container.
/// The damaged chunks are reported periodically to master in the event loop.
void hddReportDamagedChunk(uint64_t chunkId, ChunkPartType chunkType);

bool hddChunkTryLock(IChunk *chunk);

/// Removes the Chunk from the registry and from the disk's testlist.
void hddRemoveChunkFromContainers(IChunk *chunk);

/// Sets the chunk's state to Available or Deleted and notifies other waiting
/// threads. If the chunk was deleted, and there are no threads waiting, it also
/// removes it from the registry and from the disk's testlist.
void hddChunkRelease(IChunk *chunk);

/// Advises the kernel that the chunk should not be cached (meta and data files)
void hddAdviseNoCache(IChunk *chunk);

int hddIOEnd(IChunk *chunk);

/// Opens the chunk's files on first use. Its header must hold chunkVersion,
/// or the chunk's own version when none is given.
int hddIOBegin(IChunk *chunk, int newFlag,
               std::optional<uint32_t> chunkVersion = std::nullopt);

bool hddScansInProgress();

/// Finds an existing chunk and locks it, or returns ChunkNotFound.
///
/// If `status` is given, it is set to the error, such as SAUNAFS_ERROR_IO, when
/// the chunk exists but its attributes could not be read: unlike a chunk not
/// found, it may be healthy. It is set to SAUNAFS_STATUS_OK otherwise.
IChunk *hddChunkFindAndLock(uint64_t chunkId, ChunkPartType chunkType,
                            int *status = nullptr);

int chunkWriteCrc(IChunk *chunk);

/// Calls disk->updateChunkAttributes(), retrying a few times (with backoff)
/// while it keeps returning SAUNAFS_ERROR_IO, since that's a transient read
/// failure rather than a confirmed-absent chunk.
int hddUpdateChunkAttributesWithRetry(IDisk *disk, IChunk *chunk, bool isFromScan);

/// Finds an existing chunk or creates a new one, and locks it anyway.
///
/// The function locks the returned chunk (may block if the chunk is already
/// locked). To unlock it, use \ref hddChunkRelease.
///
/// If `status` is given, it is set to the error when an existing chunk's
/// attributes could not be read, and to SAUNAFS_STATUS_OK otherwise. Such a
/// chunk is released and ChunkNotFound returned with kFindOnly; any other mode
/// returns it locked, attributes still unread, for the caller to decide by its
/// version.
IChunk *hddChunkFindOrCreatePlusLock(IDisk *disk, uint64_t chunkid,
                                     ChunkPartType chunkType,
                                     disk::ChunkGetMode creationMode,
                                     int *status = nullptr);

/// Remove old chunk and create new one in its place.
///
/// \param disk pointer to disk object which will be the owner if new chunk
/// \param chunk pointer to old object
/// \param chunkId chunk id that will be reused
/// \param type type of new chunk object
/// \return address of the new object or ChunkNotFound
///
/// \note ChunkId and threads waiting for this object are preserved.
IChunk *hddRecreateChunk(IDisk *disk, IChunk *chunk, uint64_t chunkId,
                         ChunkPartType type);

void hddDeleteChunkFromRegistry(IChunk *chunk);
