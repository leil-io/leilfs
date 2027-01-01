/*
   Copyright 2005-2010 Jakub Kruszona-Zawadzki, Gemius SA
   Copyright 2013-2014 EditShare
   Copyright 2013-2016 Skytechnology sp. z o.o.
   Copyright 2023      Leil Storage OÜ

   This file is part of LeilFS.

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

#include "common/media_label.h"
#include "protocol/chunkserver_list_entry.h"

struct matocsserventry;

/*! \brief Structure keeping extra information for chunkserver. */
struct csdbentry {
	static constexpr int kMaxIdCount = 8192; /*!< Max number of database entries (we have 13
	                                            bits available for storage of csid in class
	                                            Chunk, so we are limited to 2^13 entries). */
	matocsserventry *eptr;                   /*!< Handle to chunkserver. */

	uint16_t csid;
	// Fits beside the write flag in the cached part's existing 32-bit storage.
	static constexpr uint32_t kConnectionGenerationBits = 31;
	static constexpr uint32_t kMaxConnectionGeneration =
	    (uint32_t{1} << kConnectionGenerationBits) - 1;
	uint32_t connectionGeneration = 0;  ///< Incarnation of this registry ID's connection.

	MediaLabel label;

	std::string config;

	csdbentry() : eptr(), csid(), label(MediaLabel::kWildcard), config() {}
};

extern std::array<csdbentry *, csdbentry::kMaxIdCount> gIdToCSEntry;

/*! \brief Register new connection to chunkserver.
 *
 * \param ip Chunkserver ip.
 * \param port Chunkserver port.
 * \param eptr Pointer to chunkserver handle.
 *
 * \return -1 if chunkserver was already registered.
 *          0 if chunkserver reconnected (is registered in database but with null handle)
 *          1 if chunkserver was successfully registered.
 */
int csdb_new_connection(uint32_t ip, uint16_t port, matocsserventry *eptr);

/*! \brief Mark that connection to chunkserver is lost.
 *
 * \param ip Chunkserver ip.
 * \param port Chunkserver port.
 */
void csdb_lost_connection(uint32_t ip, uint16_t port);

/*! \brief Get information about all chunkservers.
 *
 * This list includes disconnected chunkservers.
 * Disconnected chunkservers have the following fields set to non-zero:
 * \p version (set to \p kDisconnectedChunkserverVersion), \p servip, \p servport.
 */
std::vector<ChunkserverListEntry> csdb_chunkserver_list();

/*! \brief Unregister chunkserver.
 *
 * \param ip Chunkserver ip.
 * \param port Chunkserver port.
 *
 * \return -1 unregistered chunkserver was connected.
 *          0 chunkserver with matching ip + port was not found.
 *          1 chunkserver was disconnected before removal.
 */
int csdb_remove_server(uint32_t ip, uint16_t port);

/*! \brief Find database entry for specific chunkserver.
 *
 * \param ip Chunkserver ip.
 * \param port Chunkserver port.
 *
 * \return Pointer to database entry structure.
 */
csdbentry *csdb_find(uint32_t ip, uint16_t port);

/*! \brief Find database entry for specific chunkserver.
 *
 * \param id Chunkserver id.
 *
 * \return Pointer to database entry, or nullptr for an unallocated id.
 */
inline csdbentry *csdb_find(int id) {
	assert(id >= 0 && id < csdbentry::kMaxIdCount);
	// Free slots encode the next index, not an entry pointer.
	auto *entry = gIdToCSEntry[id];
	return reinterpret_cast<std::uintptr_t>(entry) < csdbentry::kMaxIdCount ? nullptr : entry;
}

/*! \brief Return chunkserver configurations
 *
 * \return String representation of YAML for chunkserver configurations.
 */
std::string csdb_chunkserver_configs();
