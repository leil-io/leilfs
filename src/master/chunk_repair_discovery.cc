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

#include "common/platform.h"

#include "master/chunk_repair_discovery.h"

ChunkRepairDiscovery::Admission ChunkRepairDiscovery::admit(
    uint64_t chunkId, uint64_t connectionGeneration,
    const std::function<bool(uint64_t)> &startQuery) {
	if (auto it = entries_.find(chunkId); it != entries_.end()) {
		if (it->second.pending) { return Admission::kWait; }

		const Entry answer = it->second;
		entries_.erase(it);
		if (answer.connectionGeneration == connectionGeneration) {
			return answer.complete ? Admission::kConfirmed : Admission::kUnconfirmed;
		}
		// A peer registered or left after the question; the answer may miss its parts.
	}

	if (limit_ == 0) { return Admission::kUnconfirmed; }
	// Answers free their places quickly; waiting avoids copying parts that only look missing.
	if (entries_.size() >= limit_) { return Admission::kBusy; }
	if (!startQuery(chunkId)) { return Admission::kUnconfirmed; }
	entries_.emplace(chunkId, Entry{connectionGeneration});
	return Admission::kWait;
}

bool ChunkRepairDiscovery::resolved(uint64_t chunkId, bool complete) {
	auto it = entries_.find(chunkId);
	if (it == entries_.end() || !it->second.pending) { return false; }

	it->second.pending = false;
	it->second.complete = complete;
	ready_.push_back(chunkId);
	return true;
}

std::optional<uint64_t> ChunkRepairDiscovery::takeReady() {
	while (!ready_.empty()) {
		const uint64_t chunkId = ready_.front();
		ready_.pop_front();
		// Skip answers already used, or dropped, since they arrived.
		auto it = entries_.find(chunkId);
		if (it != entries_.end() && !it->second.pending) { return chunkId; }
	}
	return std::nullopt;
}
