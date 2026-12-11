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

#pragma once

#include "common/platform.h"

#include "master/chunk_operations_interface.h"

/// Base for every chunk-operations backend.
///
/// Today Base forwards to the in-memory engine in chunks.{h,cc}; that engine
/// holds the real logic and owns gChunksMetadata. ChunkOperationsInMemory is an
/// empty leaf over Base, and ChunkOperationsKV overrides only the operations that
/// persist to a KV store.
///
/// Intended end-state: Base holds only the logic common to all backends, while
/// the in-memory-specific behavior moves down into ChunkOperationsInMemory (a
/// sibling of ChunkOperationsKV), so each subclass implements only its divergent
/// part.
class ChunkOperationsBase : public IChunkOperations {
public:
	int addFile(const FilesystemOperationContext &fsOpContext, uint64_t chunkid, uint8_t goal,
	            bool isMetadataLoading) override;
	int deleteFile(const FilesystemOperationContext &fsOpContext, uint64_t chunkid,
	               uint8_t goal) override;
	int changeFile(const FilesystemOperationContext &fsOpContext, uint64_t chunkid,
	               uint8_t prevGoal, uint8_t newGoal) override;
	bool defersFileReferenceMutations(
	    const FilesystemOperationContext & /*fsOpContext*/) const override {
		return false;
	}

	int increaseVersion(const FilesystemOperationContext &fsOpContext, uint64_t chunkid) override;
	int setVersion(const FilesystemOperationContext &fsOpContext, uint64_t chunkid,
	               uint32_t version) override;
	void persistRecord(const FilesystemOperationContext &fsOpContext, uint64_t chunkid) override;

	int unlock(uint64_t chunkid) override;

	uint8_t setNextChunkId(uint64_t nextChunkIdToBeSet) override;

	uint8_t applyModification(uint32_t ts, uint64_t oldChunkId, uint32_t lockid, uint8_t goal,
	                          bool doIncreaseVersion, uint64_t *newChunkId) override;

#ifndef METARESTORE
	uint8_t multiModify(const FilesystemOperationContext &fsOpContext, uint64_t ochunkid,
	                    uint32_t *lockid, uint8_t goal, bool quotaExceeded, uint8_t *opflag,
	                    uint64_t *nchunkid, uint32_t minServerVersion) override;
	uint8_t multiTruncate(const FilesystemOperationContext &fsOpContext, uint64_t ochunkid,
	                      uint32_t lockid, uint32_t length, uint8_t goal,
	                      bool denyTruncatingParityParts, bool quotaExceeded,
	                      uint64_t *nchunkid) override;
	int canUnlock(uint64_t chunkid, uint32_t lockid) override;
	/// The in-memory registry never hides locations, so the writer reads the ordinary ones.
	/// @see IChunkOperations::getWriteVersionAndLocations
	int getWriteVersionAndLocations(uint64_t chunkid, uint32_t currentIp, uint32_t &version,
	                                uint32_t maxNumberOfChunkCopies,
	                                std::vector<ChunkTypeWithAddress> &serversList) override;

	int getVersionAndLocations(uint64_t chunkid, uint32_t currentIp, uint32_t &version,
	                           uint32_t maxNumberOfChunkCopies,
	                           std::vector<ChunkTypeWithAddress> &serversList) override;
	int getVersionAndLocations(uint64_t chunkid, uint32_t currentIp, uint32_t &version,
	                           uint32_t maxNumberOfChunkCopies,
	                           std::vector<ChunkPartWithAddressAndLabel> &serversList) override;

	int repair(const FilesystemOperationContext &fsOpContext, uint8_t goal, uint64_t ochunkid,
	           uint32_t *nversion, uint8_t correctOnly) override;
	int getFullCopies(uint64_t chunkid, uint8_t *vcopies) override;
	int getPartsToModify(uint64_t chunkid, int &recover, int &remove) override;
	bool hasOnlyInvalidCopies(uint64_t chunkid) override;

	void serverHasChunk(matocsserventry *ptr, uint64_t chunkid, uint32_t versionWithTodelFlag,
	                    ChunkPartType chunkType) override;
	void serverHasChunks(matocsserventry *ptr,
	                     const std::vector<ChunkWithVersionAndType> &chunks) override;

	/// Calls serverHasChunks with the same entries.
	/// @see IChunkOperations::newChunks
	void newChunks(matocsserventry *ptr,
	               const std::vector<ChunkWithVersionAndType> &chunks) override;
	void damaged(matocsserventry *ptr, uint64_t chunkid, ChunkPartType chunkType) override;
	void lost(matocsserventry *ptr, uint64_t chunkid, ChunkPartType chunkType) override;
	/// Applies damaged() to each entry in order.
	/// @see IChunkOperations::damagedChunks
	void damagedChunks(matocsserventry *ptr, const std::vector<ChunkWithType> &chunks) override;
	/// Applies lost() to each entry in order.
	/// @see IChunkOperations::lostChunks
	void lostChunks(matocsserventry *ptr, const std::vector<ChunkWithType> &chunks) override;
	/// The in-memory registry keys copies by connection, so registration needs no identity.
	/// @see IChunkOperations::requestsChunkserverIdentity
	bool requestsChunkserverIdentity() const override { return false; }
	/// Master is the only server of its chunks, so today's lock is enough.
	/// @see IChunkOperations::sendsVersionedChunkLocks
	bool sendsVersionedChunkLocks() const override { return false; }
	/// The in-memory registry walks its own chunk table, so it needs no external maintenance.
	/// @see IChunkOperations::usesExternalMaintenance
	bool usesExternalMaintenance() const override { return false; }
	/// The table is the only copy of the chunks: none leaves it while a file or a part uses it.
	/// @see IChunkOperations::forgetsIdleChunks
	bool forgetsIdleChunks() const override { return false; }
	/// Never called while forgetsIdleChunks is false.
	/// @see IChunkOperations::holdsChunk
	bool holdsChunk([[maybe_unused]] uint64_t chunkid) const override { return false; }
	/// Never called while usesExternalMaintenance is false.
	/// @see IChunkOperations::maintenanceTick
	void maintenanceTick() override {}
	/// Never called while usesExternalMaintenance is false.
	/// @see IChunkOperations::maintenanceStep
	bool maintenanceStep() override { return false; }
	/// The registration inventory arrived before this call and already brought the copies.
	/// @see IChunkOperations::serverRegistered
	void serverRegistered(matocsserventry * /*ptr*/,
	                      const ChunkserverRegistration & /*registration*/) override {}
	void serverDisconnected(matocsserventry *ptr, const MediaLabel &label) override;
	void serverUnlabelledConnected() override;
	void serverLabelChanged(const MediaLabel &previousLabel, const MediaLabel &newLabel) override;

	void gotDeleteStatus(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType,
	                     uint8_t status) override;
	void gotReplicateStatus(matocsserventry *ptr, uint64_t chunkId, uint32_t chunkVersion,
	                        ChunkPartType chunkType, uint8_t status) override;
	void gotCreateStatus(matocsserventry *ptr, uint64_t chunkid, ChunkPartType chunkType,
	                     uint8_t status) override;
	void gotDuplicateStatus(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType,
	                        uint8_t status) override;
	void gotChunkLockStatus(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType,
	                        uint8_t status) override;
	void gotWriteEndStatus(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType,
	                       uint8_t status) override;
	void gotSetVersionStatus(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType,
	                         uint8_t status) override;
	void gotTruncateStatus(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType,
	                       uint8_t status) override;
	void gotDuptruncStatus(matocsserventry *ptr, uint64_t chunkId, ChunkPartType chunkType,
	                       uint8_t status) override;
	/// Master never probes; the in-memory backend learns copies from registration.
	void gotProbeStatus(matocsserventry * /*ptr*/, uint64_t /*chunkId*/,
	                    ChunkPartType /*chunkType*/, uint32_t /*chunkVersion*/,
	                    uint8_t /*status*/) override {}
	/// The in-memory part set is already current when an operation settles.
	void operationSettled(uint64_t /*chunkId*/) override {}
	/// The in-memory registry is the only record; the increase goes ahead.
	bool recordVersionIncrease(uint64_t /*chunkId*/, uint32_t /*newVersion*/) override {
		return true;
	}
	/// Master learns returning copies from the chunkserver's registration inventory.
	void copyDropped(uint64_t /*chunkId*/, uint16_t /*csid*/) override {}

	void stats(uint32_t *del, uint32_t *repl) override;
	uint32_t getChunkInfoSerializedSize() override;
	void storeChunkInfo(uint8_t *buff) override;
	uint32_t getMissingCount() override;
	void prepareChunkHealthReport() override {}
	void storeChunkCounters(uint8_t *buff, uint8_t matrixid) override;
	uint32_t count() override;
	const ChunksReplicationState &getReplicationState() override;
	const ChunksAvailabilityState &getAvailabilityState() override;
	/// The in-memory counters move with every chunk change, so they have no measurement date.
	std::optional<ChunkHealthFreshness> getHealthFreshness() override { return std::nullopt; }
	void info(uint32_t *allChunks, uint32_t *allCopies, uint32_t *regCopies) override;
	int invalidateGoalCache() override;
#endif  // METARESTORE

	void newfs() override;
	void unload() override;
	int strinit() override;

	uint64_t checksum(ChecksumMode mode) override;
	ChecksumRecalculationStatus updateChecksumABit(uint32_t speedLimit) override;
};
