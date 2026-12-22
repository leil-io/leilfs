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

#include <atomic>
#include <functional>
#include <optional>
#include <vector>

#include "chunkserver-common/chunk_interface.h"
#include "chunkserver/io_buffers.h"
#include "common/chunk_part_type.h"
#include "common/chunk_with_version_and_type.h"
#include "protocol/chunks_with_type.h"

uint32_t hddGetAndResetErrorCounter();

void hddGetDamagedChunks(std::vector<ChunkWithType>& chunks, std::size_t limit);
void hddGetLostChunks(std::vector<ChunkWithType>& chunks, std::size_t limit);
void hddReportLostChunk(uint64_t chunkid, ChunkPartType chunk_type);
/// @param fromScan Optional; set when the returned batch contains chunks queued
///                 by a disk scan, which the master must see as registration.
void hddGetNewChunks(std::vector<ChunkWithVersionAndType> &chunks, std::size_t limit,
                     bool *fromScan = nullptr);

/// Takes the reports a metadata server that gets no inventory needs: parts with the to-delete flag
/// (their disk is marked for removal or read-only), and every part of a disk whose mark or
/// read-only state changed, with the flag when the disk has it. Looks at no more than @p limit
/// queued reports, and drops the others it looks at.
void hddGetMarkReports(std::vector<ChunkWithVersionAndType> &chunks, std::size_t limit);

/// Restores mark reports ahead of all queued reports, in their original order.
void hddRequeueMarkReports(const std::vector<ChunkWithVersionAndType> &chunks);
void hddDiscardNewChunks();

/* Both must be called with the disks mutex locked */
uint32_t hddGetSerializedSizeOfAllDiskInfosV2();
void hddSerializeAllDiskInfosV2(uint8_t *buff);

std::string hddGetDiskGroups();

// Controls the number of chunks processed per bulk operation when reporting
// chunks to the master (e.g. registration, damaged, lost, new chunks).
inline constexpr uint32_t kDefaultChunkBulkSize = 1'000;
inline constexpr uint32_t kMinChunkBulkSize = 1;
inline constexpr uint32_t kMaxChunkBulkSize = 100'000;
inline std::atomic_uint32_t gChunkBulkSize{kDefaultChunkBulkSize};

using BulkFunction = std::function<void(std::vector<ChunkWithVersionAndType>&)>;
/// Executes the callback for each bulk of at most \p bulkSize chunks.
void hddForeachChunkInBulks(BulkFunction bulkCallback, std::size_t bulkSize);

/// Selects push registration or a pull sweep that resumes across registry changes.
enum class RegistrationSweepMode {
	kPush,
	kPull,
};

/// Starts a session, invalidates old marks, and discards queued reports.
/// \p mode enables change tracking and report suppression for pull sweeps.
void hddRegistrationSweepBegin(RegistrationSweepMode mode);

enum class RegistrationSweepResult {
	kBulkReady,  ///< A nonempty bulk is ready to send.
	kRetry,      ///< Locked entries or scans remain; retain the credit.
	kComplete,   ///< No reportable chunks or pending scans remain.
	kYield,      ///< Walk budget exhausted; retain the credit and resume next event-loop turn.
};

/// Collects at most \p bulkSize unreported chunks and marks them for this session.
/// Bounds registry visits, empty-bucket skips, and auxiliary pending keys. Keys
/// exceeding the pending budget are recovered by another walk after scans finish.
/// Returns kYield when more walk work remains, or kRetry for locked entries or scans.
RegistrationSweepResult hddRegistrationSweepNext(std::vector<ChunkWithVersionAndType> &bulk,
                                                 std::size_t bulkSize);

/// Returns the registry bucket count for registration progress diagnostics.
uint64_t hddGetChunkRegistryBucketCount();

int hddGetAndResetSpaceChanged();
void hddGetTotalSpace(uint64_t *usedSpace, uint64_t *totalSpace,
                      uint32_t *chunkCount, uint64_t *toDelUsedSpace,
                      uint64_t *toDelTotalSpace, uint32_t *toDelChunkCount);
int hddGetLoadFactor();

/* I/O operations */
int hddOpen(IChunk *chunk);
int hddOpen(uint64_t chunkId, ChunkPartType chunkType);
int hddClose(IChunk *chunk);
int hddClose(uint64_t chunkId, ChunkPartType chunkType);
int hddPrefetchBlocks(uint64_t chunkId, ChunkPartType chunkType,
                      uint32_t firstBlock, uint16_t numberOfBlocks);
int hddRead(uint64_t chunkId, uint32_t version, ChunkPartType chunkType,
            uint32_t offset, uint32_t size,
            [[maybe_unused]] uint32_t maxBlocksToBeReadBehind,
            [[maybe_unused]] uint32_t blocksToBeReadAhead,
            OutputBuffer *outputBuffer);
int hddChunkWriteBlock(uint64_t chunkId, uint32_t version,
                       ChunkPartType chunkType, uint16_t blocknum,
                       uint32_t offset, uint32_t size, uint32_t crc,
                       const uint8_t *buffer);
int hddChunkWriteFullBlocks(uint64_t chunkId, uint32_t version, ChunkPartType chunkType,
                            uint16_t startBlock, uint16_t numBlocks, std::vector<uint32_t> &crcList,
                            std::vector<uint16_t> &blocksPerBuffer,
                            std::vector<const uint8_t *> &buffers);

/* chunk info */
int hddChunkGetNumberOfBlocks(uint64_t chunkId, ChunkPartType chunkType,
                              uint32_t version, uint16_t *blocks);
/// Reports the stored version of a chunk part, NOCHUNK when the part is not on this server; the
/// answer to a metadata server's probe, which needs the version without a block count. This is
/// the raw version: unlike the inventory, it carries no to-delete flag in the high bit.
int hddChunkGetVersion(uint64_t chunkId, ChunkPartType chunkType, uint32_t *version);
/// Runs @p action on the part while it is held at @p version, so the version cannot change
/// before the action is done: NOCHUNK when the part is not on this server, WRONGVERSION at
/// another version, the action's status otherwise.
int hddChunkRunAtVersion(uint64_t chunkId, ChunkPartType chunkType, uint32_t version,
                         const std::function<int(IChunk *)> &action);

/* chunk operations */
int hddTruncate(uint64_t chunkId, uint32_t chunkVersion, ChunkPartType chunkType,
                uint32_t chunkNewVersion, uint32_t length);

int hddDuplicate(uint64_t chunkId, uint32_t chunkVersion, uint32_t chunkNewVersion,
                 ChunkPartType chunkType, uint64_t copyChunkId, uint32_t copyChunkVersion);

int hddDuplicateTruncate(uint64_t chunkId, uint32_t chunkVersion, uint32_t chunkNewVersion,
                         ChunkPartType chunkType, uint64_t copyChunkId, uint32_t copyChunkVersion,
                         uint32_t length);

/* chunk testing */
void hddAddChunkToTestQueue(ChunkWithVersionAndType chunk);

/* initialization */
int initDiskManager();
int loadPlugins();
int hddLateInit();
int hddInit();

/// Scans \p disk for chunk files and registers the parts it finds. Runs in
/// the disk's scan thread while the chunkserver serves requests.
void hddDiskScan(IDisk *disk, uint32_t beginTime);

// Chunk low-level operations
// The following functions shouldn't be used, unless for specific implementation
// i.e. \see ChunkFileCreator
// In most cases functions above are preferred.

/// Deletes the chunk from the registry and from the disk's testlist in a
/// thread-safe way.
void hddDeleteChunkFromRegistry(IChunk *chunk);

/** \brief Creates a new chunk on disk
 *
 * \param chunkid - id of created chunk
 * \param version - version of created chunk
 * \param chunkType - type of created chunk
 * \return On success returns pair of SAUNAFS_STATUS_OK and created chunk in
 *         locked state. On failure, returns pair of error code and nullptr.
 */
std::pair<int, IChunk *> hddInternalCreateChunk(uint64_t chunkId,
                                                uint32_t version,
                                                ChunkPartType chunkType);
int hddInternalCreate(uint64_t chunkId, uint32_t version,
                      ChunkPartType chunkType);
int hddInternalDelete(IChunk *chunk, uint32_t version);
int hddInternalDelete(uint64_t chunkId, uint32_t version,
                      ChunkPartType chunkType);
int hddInternalUpdateVersion(IChunk *chunk, uint32_t version,
                             uint32_t newversion);
int hddInternalUpdateVersion(uint64_t chunkId, uint32_t version,
                             uint32_t newversion, ChunkPartType chunkType);

/** \brief Inserts the input buffer of already replied write operation to a container, so that it is
 * used to patch some of the read requests coming after the write operation, but before the chunk
 * file is updated on disk. Thread safe.
 * \param sessionVersion When set, only reads of the part at this version use the buffer.
 */
void hddInsertAlreadyRepliedInputBuffer(uint64_t chunkId, ChunkPartType chunkType,
                                        std::optional<uint32_t> sessionVersion,
                                        std::shared_ptr<InputBuffer> inputBuffer,
                                        bool isFirstReply);

/// Patches @p outputBuffer, read from the part at @p partVersion, with the replied writes that a
/// read at that version serves. Thread safe.
void hddUpdateOutputBufferWithAlreadyRepliedInputBuffers(uint64_t chunkId, ChunkPartType chunkType,
                                                         uint32_t partVersion, uint32_t offset,
                                                         uint32_t size, OutputBuffer *outputBuffer);

/// One past the highest block a replied write that a read at @p partVersion serves has written,
/// flushed to disk or not; 0 when there is none. Thread safe.
uint16_t hddAlreadyRepliedBlocksEnd(uint64_t chunkId, ChunkPartType chunkType,
                                    uint32_t partVersion);

/** \brief Removes the input buffer of already replied write operation from the container, so that
 * it is not used to patch read requests anymore. Thread safe.
 */
void hddRemoveAlreadyRepliedInputBuffer(uint64_t chunkId, ChunkPartType chunkType,
                                        std::shared_ptr<InputBuffer> inputBuffer);
