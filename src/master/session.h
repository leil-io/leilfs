/*
   Copyright 2005-2010 Jakub Kruszona-Zawadzki, Gemius SA
   Copyright 2013-2014 EditShare
   Copyright 2013-2015 Skytechnology sp. z o.o.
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
   along with LeilFS. If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include "common/platform.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <memory_resource>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/generic_lru_cache.h"
#include "common/goal.h"
#include "common/type_defs.h"
#include "master/fs_context.h"

/// Number of per-hour operation counters tracked in each Session.
#define SESSION_STATS 16

/// File-entry budget per cleanup step, shared across sessions and detached-cache eviction.
inline constexpr size_t kSessionReleaseBatchSize = 1000;

/// Inodes from an open files report still to be acquired or released, sorted, worked through a
/// bounded number per event loop step. An inode the session opens meanwhile is dropped: marked,
/// not erased, so dropping costs one binary search however long the list is.
class ReportedInodes {
public:
	/// Adds @p inode, which must be greater than every inode added before.
	void append(inode_t inode) {
		inodes_.push_back(inode);
		dropped_.push_back(false);
		++remaining_;
	}

	/// Empties the list and frees its memory.
	void clear() {
		std::vector<inode_t>().swap(inodes_);
		std::vector<bool>().swap(dropped_);
		next_ = 0;
		remaining_ = 0;
	}

	/// Number of inodes still to be handled.
	size_t remaining() const { return remaining_; }
	bool empty() const { return remaining_ == 0; }

	/// Whether @p inode is still to be handled.
	bool contains(inode_t inode) const { return find(inode) != kNotFound; }

	/// Drops @p inode if it is still to be handled. @return whether it was.
	bool drop(inode_t inode) {
		const size_t index = find(inode);
		if (index == kNotFound) { return false; }
		dropped_[index] = true;
		--remaining_;
		return true;
	}

	/// Takes the next inode still to be handled. Call only when not empty().
	inode_t take() {
		while (dropped_[next_]) { ++next_; }
		--remaining_;
		return inodes_[next_++];
	}

private:
	static constexpr size_t kNotFound = std::numeric_limits<size_t>::max();

	size_t find(inode_t inode) const {
		const auto first = inodes_.begin() + static_cast<std::ptrdiff_t>(next_);
		const auto found = std::lower_bound(first, inodes_.end(), inode);
		if (found == inodes_.end() || *found != inode) { return kNotFound; }
		const auto index = static_cast<size_t>(found - inodes_.begin());
		return dropped_[index] ? kNotFound : index;
	}

	std::vector<inode_t> inodes_;
	std::vector<bool> dropped_;
	size_t next_{};
	size_t remaining_{};
};

/// Entries of an open files report compared with the session's open files per step, shared across
/// sessions. The open files are scattered in memory, so millions of them take a second to walk.
inline constexpr size_t kReportCompareBatchSize = 20000;

/// A set of inodes that only grows until it is cleared. Clearing frees a few large blocks instead
/// of walking all the inodes, so it stays cheap however many there are.
class GrowingInodeSet {
public:
	/// @return whether @p inode was not in the set yet.
	bool insert(inode_t inode) {
		if (!storage_) { storage_ = std::make_unique<Storage>(); }
		return storage_->inodes->insert(inode).second;
	}

	bool contains(inode_t inode) const { return storage_ && storage_->inodes->contains(inode); }
	size_t size() const { return storage_ ? storage_->inodes->size() : 0; }

private:
	struct Storage {
		std::pmr::monotonic_buffer_resource memory;
		/// Lives in @ref memory and goes away with it. Its destructor is left out on purpose: it
		/// would visit every inode only to hand the memory back piece by piece.
		std::pmr::set<inode_t> *inodes =
		    std::pmr::polymorphic_allocator<>(&memory).new_object<std::pmr::set<inode_t>>();
	};

	std::unique_ptr<Storage> storage_;
};

/// Compares an open files report with the files its session holds, a bounded number per event loop
/// step, to find the files to acquire and to release. The session keeps opening files meanwhile:
/// those are not in the report, yet must not be released for that, so they are remembered and left
/// out of the result. Each one is taken care of as it is opened or compared, so completing the
/// comparison takes no pass over them.
class ReportComparison {
public:
	/// Starts comparing @p reported, which must be sorted and without duplicates.
	void start(std::vector<inode_t> reported) {
		clear();
		reported_ = std::move(reported);
		active_ = true;
	}

	/// Drops the comparison and frees its memory.
	void clear() { *this = ReportComparison(); }

	/// Whether a comparison was started and its result not taken yet.
	bool active() const { return active_; }

	/// Files the mount holds open: those it reported and those it opened since.
	size_t openFiles() const { return reported_.size() + opened_.size(); }

	/// Whether the mount holds @p inode open, by its report or by an open since.
	bool contains(inode_t inode) const { return isReported(inode) || opened_.contains(inode); }

	/// Notes that the session opened @p inode, or is about to, after the report.
	/// The open may still fail, so a reported file stays to be acquired (see noteHeld).
	void noteOpened(inode_t inode) {
		// A reported file is never released, so only the others need remembering.
		if (!isReported(inode) && opened_.insert(inode)) { toRelease_.drop(inode); }
	}

	/// Notes that the session holds @p inode now, so that it needs no acquire.
	void noteHeld(inode_t inode) { toAcquire_.drop(inode); }

	/// Compares up to @p budget more entries with @p held, the files the session holds now, and
	/// stops soon after @p deadline. Some entries are compared even past it, so that other work
	/// using up every step's time can't hold the comparison up forever.
	/// @param budget Decreased by the entries compared.
	/// @return whether the comparison is complete.
	bool advance(const std::set<inode_t> &held, size_t &budget,
	             std::chrono::steady_clock::time_point deadline) {
		constexpr size_t kEntriesPerClockRead = 1000;
		auto heldIt = resume(held);
		for (size_t compared = 0; nextReported_ < reported_.size() || heldIt != held.end();
		     ++compared) {
			if (budget == 0 || (compared != 0 && compared % kEntriesPerClockRead == 0 &&
			                    std::chrono::steady_clock::now() >= deadline)) {
				heldDone_ = heldIt == held.end();
				if (!heldDone_) { nextHeld_ = *heldIt; }
				return false;
			}
			--budget;
			if (heldIt == held.end() ||
			    (nextReported_ < reported_.size() && reported_[nextReported_] < *heldIt)) {
				toAcquire_.append(reported_[nextReported_++]);
			} else if (nextReported_ == reported_.size() || *heldIt < reported_[nextReported_]) {
				if (!opened_.contains(*heldIt)) { toRelease_.append(*heldIt); }
				++heldIt;
			} else {
				++nextReported_;
				++heldIt;
			}
		}
		return true;
	}

	/// Moves the result of a complete comparison to @p acquires and @p releases and clears the
	/// comparison. Takes about the same time however many files were compared or opened meanwhile.
	void finish(ReportedInodes &acquires, ReportedInodes &releases) {
		acquires = std::move(toAcquire_);
		releases = std::move(toRelease_);
		clear();
	}

private:
	/// The place in @p held to continue at. Files may have entered or left it since the last step,
	/// so look it up again, no further than the next reported file: that one may be held by now.
	std::set<inode_t>::const_iterator resume(const std::set<inode_t> &held) const {
		if (nextReported_ == reported_.size()) {
			return heldDone_ ? held.end() : held.lower_bound(nextHeld_);
		}
		const inode_t reported = reported_[nextReported_];
		return held.lower_bound(heldDone_ ? reported : std::min(nextHeld_, reported));
	}

	bool isReported(inode_t inode) const {
		return std::binary_search(reported_.begin(), reported_.end(), inode);
	}

	std::vector<inode_t> reported_;
	ReportedInodes toAcquire_;
	ReportedInodes toRelease_;
	/// Files opened since the report that it does not list.
	GrowingInodeSet opened_;
	size_t nextReported_{};
	inode_t nextHeld_{};
	bool heldDone_{};
	bool active_{};
};

/// Shared in-memory representation of one client session.
///
/// This is a shared runtime type used by the session-manager layer, the
/// compatibility wrappers around the legacy session API, and any
/// backend-specific session-manager implementation.
///
/// The active session manager owns `Session` objects and returns raw pointers
/// that remain valid for the session lifetime. `matoclserv` keeps those raw
/// pointers in connection state and updates selected fields during register,
/// reconnect, disconnect, and teardown.
///
/// Persistence is split between backend-defined durable fields and runtime-only
/// fields. Values such as `connections`, `disconnectedTimestamp`,
/// `groupsCache`, and `openFilesSet` are rebuilt or repopulated at runtime.
///
/// `openFilesSet` is the per-session view of open files. It complements the
/// per-file `FSNodeFile::sessionIds` index used by filesystem metadata: the two
/// indexes answer opposite lookup directions and are maintained by open/release
/// paths. KV release views contain one fetched page; their stored index remains
/// authoritative for the files still requiring cleanup.
///
/// Teardown releases the open files in bounded release passes spread over
/// several event-loop steps. Retirement is persisted before file release; the
/// cursor records progress within the current open-file view only in memory.
struct Session {
	/// Cache mapping uid to supplementary groups used when building FsContext.
	using GroupCache = GenericLruCache<uint32_t, FsContext::GroupsContainer, 1024>;

	/// Cached inode set, also used for bounded KV release views.
	using OpenFilesSet = std::set<inode_t>;

	uint32_t sessionId{};  ///< Session ID.
	std::string info;      ///< Mount point path.
	/// Mount information shown in the CGI, such as arguments and mount options.
	std::string mountInfo;
	std::string config;        ///< Session configuration.
	uint32_t peerIpAddress{};  ///< Peer IP address.
	uint16_t peerPort{};       ///< Peer port.
	/// Registration and teardown lifecycle flag used by reconnect and timeout logic.
	uint8_t newSession{};
	/// Session flags. See the `SESFLAG_*` protocol definitions for details.
	uint8_t flags{};
	uint8_t minGoal{GoalId::kMin};  ///< Minimum goal allowed for this session.
	uint8_t maxGoal{GoalId::kMax};  ///< Maximum goal allowed for this session.
	/// Minimum time, in seconds, to keep files in trash.
	uint32_t minTrashTime{};
	/// Maximum time in seconds to keep files in trash.
	uint32_t maxTrashTime{std::numeric_limits<uint32_t>::max()};
	uint32_t rootUid{};  ///< Remapped UID of the user who created the session.
	uint32_t rootGid{};  ///< Remapped GID of the user who created the session.
	/// UID to map all non-root users to when `SESFLAG_MAPALL` is set.
	uint32_t mapAllUid{};
	/// GID to map all non-root users to when `SESFLAG_MAPALL` is set.
	uint32_t mapAllGid{};
	/// Session root inode. Defaults to the global root.
	inode_t rootInode{SPECIAL_INODE_ROOT};
	/// Last disconnection timestamp. Zero means a client is currently connected.
	uint32_t disconnectedTimestamp{};
	/// Active connection count. Zero means the session is currently disconnected.
	uint32_t connections{};
	/// Generation of this server's attachment to the session, raised on every move, reconnect
	/// and release. Zero on backends where a session is not attached to one server (Master).
	uint64_t attachmentGeneration{};
	/// Current hour operation counters.
	std::array<uint32_t, SESSION_STATS> currHourOperationsStats{};
	/// Previous hour operation counters.
	std::array<uint32_t, SESSION_STATS> prevHourOperationsStats{};
	GroupCache groupsCache;     ///< Cache of supplementary groups for this session.
	OpenFilesSet openFilesSet;  ///< Cached open inodes or the current KV release page.
	/// Set when retirement starts, before file release. Reconnects are refused even if
	/// retirement persistence must be retried; cleanup state stays managed until completion.
	bool closing{};
	/// Ensures a release spanning several batches publishes one retirement record.
	bool retirementPublished{};
	/// Next inode in the active view; empty when inactive. KV managers also use zero to queue
	/// a not-yet-loaded page for continuation.
	std::optional<inode_t> releaseCursor;
	/// The latest open files report while it is still being compared with openFilesSet. Its result
	/// goes to the two lists below, which are empty until then.
	ReportComparison reportComparison;
	/// Files the latest open files report lists but the session does not hold yet, still to be
	/// acquired. They are acquired before reportReleases, a bounded number per event loop step.
	/// The next report replaces both lists; the last disconnect empties them.
	ReportedInodes reportAcquires;
	/// Files the session holds but its latest open files report left out, still to be released.
	ReportedInodes reportReleases;
	/// Whether the latest open files report still has files to compare, acquire or release.
	bool hasReportWork() const {
		return reportComparison.active() || !reportAcquires.empty() || !reportReleases.empty();
	}
	/// Forgets what the latest open files report still has to do.
	void dropReportWork() {
		reportComparison.clear();
		reportAcquires.clear();
		reportReleases.clear();
	}
	/// The log already says this session is close to its open files limit. Cleared once it
	/// falls below that level again, so a later rise is logged again.
	bool openFilesWarned{};
	/// The log already says this session reached its open files limit (cleared as above).
	bool openFilesLimitLogged{};
};
