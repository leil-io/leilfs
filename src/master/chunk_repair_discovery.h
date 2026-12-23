/*
   Copyright 2026      Leil Storage OÜ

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

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <unordered_map>

/// Location queries that background repair waits for while chunkserver inventories are
/// incomplete. Until a registering chunkserver reports a part, it is not known whether the
/// part is lost or only unreported, so repair asks before it copies anything.
///
/// The master cannot block for an answer. Repair records the query, skips the chunk, and
/// plans again once the answer arrives. Each answer is used once. A later repair asks again.
class ChunkRepairDiscovery {
public:
	enum class Admission : uint8_t {
		kWait,        ///< A query is running. Repair waits for its answer.
		kBusy,        ///< Repair's share of queries is in use. Plan the chunk later.
		kConfirmed,   ///< Every registering peer that can answer did. Their parts are known.
		kUnconfirmed  ///< No usable answer. Repair must not rely on registering peers.
	};

	/// @param limit Maximum chunks repair may query at once. Use 0 to disable its queries.
	explicit ChunkRepairDiscovery(std::size_t limit = 0) : limit_(limit) {}

	void setLimit(std::size_t limit) { limit_ = limit; }

	/// Decides whether repair of a chunk can be planned now.
	/// A finished answer is used, unless the connected peers changed since it was asked.
	/// Otherwise a query starts. When none can, repair continues without confirmation,
	/// unless only repair's own share of queries is exhausted.
	/// @param connectionGeneration Changes when a chunkserver registers or disconnects.
	/// @param startQuery Starts or joins a query for the chunk. Returns false if none can run.
	Admission admit(uint64_t chunkId, uint64_t connectionGeneration,
	                const std::function<bool(uint64_t)> &startQuery);

	/// Records a finished query.
	/// @param complete All queried peers answered after scanning, with no busy part.
	/// @return True if repair was waiting for this chunk.
	bool resolved(uint64_t chunkId, bool complete);

	/// Next chunk whose answer arrived and has not been used yet.
	std::optional<uint64_t> takeReady();

	/// Drops an answer that planning did not use. A query that planning started meanwhile
	/// stays pending, so its answer still wakes repair.
	void discardAnswer(uint64_t chunkId) {
		if (auto it = entries_.find(chunkId); it != entries_.end() && !it->second.pending) {
			entries_.erase(it);
		}
	}

	void clear() {
		entries_.clear();
		ready_.clear();
	}

	/// Chunks being queried or holding an unused answer.
	std::size_t size() const { return entries_.size(); }

private:
	struct Entry {
		uint64_t connectionGeneration = 0;
		bool pending = true;
		bool complete = false;
	};

	std::unordered_map<uint64_t, Entry> entries_;
	std::deque<uint64_t> ready_;
	std::size_t limit_;
};
