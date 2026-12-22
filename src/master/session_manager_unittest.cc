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

#include "master/session_manager.h"

#include <gtest/gtest.h>

#include <limits.h>
#include <unistd.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "master/metadata_backend_common.h"
#include "master/session.h"
#include "unittests/TemporaryDirectory.h"

namespace {

/// Fixed timeout window applied to legacy pre-1.5.13 clients (newSession==0).
/// Must stay in sync with the literal in SessionManagerBase::isTimedOut().
constexpr uint32_t kLegacyClientTimeoutSeconds = 7200;

class ScopedCurrentDirectory {
public:
	explicit ScopedCurrentDirectory(const std::string &path) {
		std::array<char, PATH_MAX> buffer{};
		if (getcwd(buffer.data(), buffer.size()) == nullptr) {
			throw std::runtime_error("failed to read current working directory");
		}

		previousPath_ = buffer.data();
		if (chdir(path.c_str()) != 0) {
			throw std::runtime_error("failed to change current working directory");
		}
	}

	~ScopedCurrentDirectory() {
		if (!previousPath_.empty() && chdir(previousPath_.c_str()) != 0) {
			ADD_FAILURE() << "failed to restore current working directory";
		}
	}

	ScopedCurrentDirectory(const ScopedCurrentDirectory &) = delete;
	ScopedCurrentDirectory &operator=(const ScopedCurrentDirectory &) = delete;

private:
	std::string previousPath_;
};

/// Concrete SessionManagerBase used by these tests.
///
/// Stubs the pure-virtual persistence hooks so the class is instantiable, and
/// records onSessionRemoved() invocations so tests can assert on reaping hook
/// behavior without touching any backend.
class TestSessionManager : public SessionManagerBase {
public:
	int initialize() override { return 0; }
	int loadSessions() override { return 0; }
	void storeSessions() override { ++storeSessionsCallCount; }

	using SessionManagerBase::findSessionEntry;

	int storeSessionsCallCount = 0;
	bool removeHookResult = true;
	std::vector<uint32_t> removedSessionIds;
	std::vector<std::string> hookEvents;

protected:
	bool onSessionRemoved(const Session &session) override {
		removedSessionIds.push_back(session.sessionId);
		hookEvents.push_back("removed:" + std::to_string(session.sessionId));
		return removeHookResult;
	}
};

std::unique_ptr<Session> makeSession(uint32_t sessionId) {
	auto session = std::make_unique<Session>();
	session->sessionId = sessionId;
	session->newSession = 1;
	session->connections = 1;
	session->disconnectedTimestamp = 0;
	return session;
}

void writeRawSessionsFile(const std::vector<uint8_t> &contents) {
	std::ofstream file(kSessionsFilename, std::ios::binary);
	ASSERT_TRUE(file) << "Cannot open " << kSessionsFilename << " for writing";
	file.write(reinterpret_cast<const char *>(contents.data()), contents.size());
	ASSERT_TRUE(file.good()) << "Cannot write " << kSessionsFilename;
}

}  // namespace

// ---------------------------------------------------------------------------
// SessionManagerFile loader
// ---------------------------------------------------------------------------

TEST(SessionManagerFileTests, LoadSessionsReturnsZeroWhenSessionsFileIsMissing) {
	TemporaryDirectory temp("/tmp", "session-file-missing");
	ScopedCurrentDirectory cwd(temp.name());

	SessionManagerFile manager;

	EXPECT_EQ(manager.loadSessions(), 0);
}

TEST(SessionManagerFileTests, CurrentFormatRoundTripsThroughStoreAndLoad) {
	TemporaryDirectory temp("/tmp", "session-file-current");
	ScopedCurrentDirectory cwd(temp.name());

	auto session = makeSession(42);
	session->info = "mount-info";
	session->peerIpAddress = 0x7F000001;
	session->rootInode = 7;
	session->flags = 3;
	session->minGoal = 2;
	session->maxGoal = 5;
	session->minTrashTime = 60;
	session->maxTrashTime = 3600;
	session->rootUid = 1000;
	session->rootGid = 1001;
	session->mapAllUid = 2000;
	session->mapAllGid = 2001;
	session->currHourOperationsStats[0] = 11;
	session->prevHourOperationsStats[0] = 22;

	SessionManagerFile writer;
	writer.addSession(std::move(session));
	writer.storeSessions();

	SessionManagerFile reader;
	ASSERT_EQ(reader.loadSessions(), 1);

	int visited = 0;
	reader.forEachSession([&](const Session &loaded) {
		++visited;
		EXPECT_EQ(loaded.sessionId, 42U);
		EXPECT_EQ(loaded.info, "mount-info");
		EXPECT_EQ(loaded.peerIpAddress, 0x7F000001U);
		EXPECT_EQ(loaded.rootInode, 7U);
		EXPECT_EQ(loaded.flags, 3U);
		EXPECT_EQ(loaded.minGoal, 2U);
		EXPECT_EQ(loaded.maxGoal, 5U);
		EXPECT_EQ(loaded.minTrashTime, 60U);
		EXPECT_EQ(loaded.maxTrashTime, 3600U);
		EXPECT_EQ(loaded.rootUid, 1000U);
		EXPECT_EQ(loaded.rootGid, 1001U);
		EXPECT_EQ(loaded.mapAllUid, 2000U);
		EXPECT_EQ(loaded.mapAllGid, 2001U);
		EXPECT_EQ(loaded.currHourOperationsStats[0], 11U);
		EXPECT_EQ(loaded.prevHourOperationsStats[0], 22U);
		EXPECT_EQ(loaded.newSession, 1U);
	});
	EXPECT_EQ(visited, 1);
}

TEST(SessionManagerFileTests, RetirementPersistsWithoutChangingTheSessionsFormat) {
	TemporaryDirectory temp("/tmp", "session-file-retired");
	ScopedCurrentDirectory cwd(temp.name());
	SessionManagerFile writer;
	auto session = makeSession(42);
	session->peerIpAddress = 0x7F000001;
	session->newSession = 3;  // Explicitly deleted sessions must retain their retirement too.
	auto *stored = writer.addSession(std::move(session));
	ASSERT_TRUE(writer.beginSessionRelease(*stored));

	SessionManagerFile reader;
	ASSERT_EQ(reader.loadSessions(), 1);
	EXPECT_EQ(reader.findSession(42), nullptr);
	size_t records = 0;
	reader.forEachSession([&records](const Session &loaded) {
		++records;
		EXPECT_TRUE(loaded.closing);
		EXPECT_EQ(loaded.peerIpAddress, 0U);
	});
	EXPECT_EQ(records, 1U);
}

TEST(SessionManagerFileTests, ExpirySweepPersistsAllRetirementsWithOneReplacement) {
	TemporaryDirectory temp("/tmp", "session-file-retirement-batch");
	ScopedCurrentDirectory cwd(temp.name());
	SessionManagerFile manager;
	constexpr uint32_t kExpiredSessions = 8;
	for (uint32_t id = 1; id <= kExpiredSessions; ++id) {
		auto session = makeSession(id);
		session->peerIpAddress = 0x7F000001;
		session->connections = 0;
		session->disconnectedTimestamp = 1;
		manager.addSession(std::move(session));
	}
	auto live = makeSession(kExpiredSessions + 1);
	live->peerIpAddress = 0x7F000001;
	manager.addSession(std::move(live));

	size_t queued = 0;
	manager.removeTimedOutSessions(100, 60, [&](Session *session) {
		// Mirror the dispatcher's initial retirement for backends that leave it to the callback.
		if (!session->releaseCursor) {
			if (!manager.beginSessionRelease(*session)) {
				ADD_FAILURE() << "Could not persist retirement";
				return false;
			}
			session->releaseCursor = 0;
		}

		// Hold the first published inode open by name so later renames cannot reuse it.
		if (queued++ == 0) {
			std::filesystem::create_hard_link(kSessionsFilename, "first-retirement.sfs");
		}
		return false;
	});

	EXPECT_EQ(queued, kExpiredSessions);
	EXPECT_TRUE(std::filesystem::equivalent(kSessionsFilename, "first-retirement.sfs"));
	SessionManagerFile reader;
	ASSERT_EQ(reader.loadSessions(), 1);
	size_t retired = 0;
	reader.forEachSession([&retired](const Session &session) { retired += session.closing; });
	EXPECT_EQ(retired, kExpiredSessions);
	EXPECT_NE(reader.findSession(kExpiredSessions + 1), nullptr);
}

TEST(SessionManagerFileTests, ReplayedRetirementsPersistInOneBatchAndRetryFailedWrites) {
	TemporaryDirectory temp("/tmp", "session-replay-checkpoint");
	ScopedCurrentDirectory cwd(temp.name());
	SessionManagerFile writer;
	for (uint32_t id : {42U, 43U, 44U}) {
		auto session = makeSession(id);
		session->peerIpAddress = 0x7F000001;
		writer.addSession(std::move(session));
	}
	writer.storeSessions();
	std::filesystem::create_hard_link(kSessionsFilename, "before-replay.sfs");
	writer.applySessionRetirement(42);
	writer.applySessionRetirement(43);
	EXPECT_TRUE(std::filesystem::equivalent(kSessionsFilename, "before-replay.sfs"));

	// A failed batch save must remain pending until it can be retried.
	std::filesystem::create_directory(kSessionsTmpFilename);
	EXPECT_FALSE(writer.flushSessionRetirements());
	EXPECT_TRUE(std::filesystem::equivalent(kSessionsFilename, "before-replay.sfs"));
	std::filesystem::remove(kSessionsTmpFilename);
	ASSERT_TRUE(writer.flushSessionRetirements());

	SessionManagerFile reader;
	ASSERT_EQ(reader.loadSessions(), 1);
	EXPECT_EQ(reader.findSession(42), nullptr);
	EXPECT_EQ(reader.findSession(43), nullptr);
	EXPECT_NE(reader.findSession(44), nullptr);

	// Another metadata dump without pending retirements must leave the saved file in place.
	std::filesystem::create_hard_link(kSessionsFilename, "after-replay.sfs");
	ASSERT_TRUE(writer.flushSessionRetirements());
	EXPECT_TRUE(std::filesystem::equivalent(kSessionsFilename, "after-replay.sfs"));
}

TEST(SessionManagerFileTests, ReplayedRetirementsPreserveDownloadedClientsAndClearPendingWork) {
	TemporaryDirectory temp("/tmp", "session-replay-refresh");
	ScopedCurrentDirectory cwd(temp.name());
	SessionManagerFile shadow;
	shadow.addSession(makeSession(42));
	shadow.applySessionRetirement(42);
	shadow.applySessionRetirement(43);  // This client was created after the shadow started.

	SessionManagerFile downloaded;
	for (uint32_t id : {42U, 43U, 44U}) {
		auto session = makeSession(id);
		session->peerIpAddress = 0x7F000001;
		session->info = "downloaded-client";
		downloaded.addSession(std::move(session));
	}
	downloaded.storeSessions();
	ASSERT_TRUE(shadow.flushSessionRetirements());

	SessionManagerFile reader;
	ASSERT_EQ(reader.loadSessions(), 1);
	EXPECT_EQ(reader.findSession(42), nullptr);
	EXPECT_EQ(reader.findSession(43), nullptr);
	auto *active = reader.findSession(44);
	ASSERT_NE(active, nullptr);
	EXPECT_EQ(active->info, "downloaded-client");
	EXPECT_EQ(active->peerIpAddress, 0x7F000001U);

	// Installing a download that already contains every retirement clears pending work.
	shadow.applySessionRetirement(44);
	for (uint32_t id : {42U, 43U, 44U}) {
		auto *session = downloaded.findSession(id);
		ASSERT_NE(session, nullptr);
		session->closing = true;
	}
	downloaded.storeSessions();
	std::filesystem::rename(kSessionsFilename, "downloaded.sfs");
	std::filesystem::create_hard_link("downloaded.sfs", "downloaded-inode.sfs");
	ASSERT_TRUE(shadow.installSessionSnapshot("downloaded.sfs"));
	EXPECT_TRUE(std::filesystem::equivalent(kSessionsFilename, "downloaded-inode.sfs"));
	ASSERT_TRUE(shadow.flushSessionRetirements());
	EXPECT_TRUE(std::filesystem::equivalent(kSessionsFilename, "downloaded-inode.sfs"));
}

TEST(SessionManagerFileTests, RetirementSurvivesDownloadCompletedBeforeCheckpoint) {
	TemporaryDirectory temp("/tmp", "session-download-before-checkpoint");
	ScopedCurrentDirectory cwd(temp.name());
	SessionManagerFile shadow;
	for (uint32_t id : {42U, 43U}) {
		auto session = makeSession(id);
		session->peerIpAddress = 0x7F000001;
		shadow.addSession(std::move(session));
	}
	shadow.storeSessions();

	// The download captures the master's session file before retirement is replayed.
	const char *download = "sessions.leil.download.tmp";
	ASSERT_TRUE(std::filesystem::copy_file(kSessionsFilename, download));
	shadow.applySessionRetirement(42);

	// Complete the older download through the same installation path as the shadow.
	ASSERT_TRUE(shadow.installSessionSnapshot(download));
	EXPECT_EQ(shadow.findSession(42), nullptr);  // The running shadow still rejects reconnects.

	// The next metadata checkpoint covers the retirement, so recovery cannot replay it again.
	ASSERT_TRUE(shadow.flushSessionRetirements());
	SessionManagerFile recovered;
	ASSERT_EQ(recovered.loadSessions(), 1);
	EXPECT_EQ(recovered.findSession(42), nullptr);
	EXPECT_NE(recovered.findSession(43), nullptr);
}

TEST(SessionManagerFileTests, RetirementSurvivesDownloadCompletedAfterCheckpoint) {
	TemporaryDirectory temp("/tmp", "session-download-after-checkpoint");
	ScopedCurrentDirectory cwd(temp.name());
	SessionManagerFile shadow;
	for (uint32_t id : {42U, 43U}) {
		auto session = makeSession(id);
		session->peerIpAddress = 0x7F000001;
		shadow.addSession(std::move(session));
	}
	shadow.storeSessions();

	// The download captures the old file, but remains in flight through the checkpoint.
	const char *download = "sessions.leil.download.tmp";
	ASSERT_TRUE(std::filesystem::copy_file(kSessionsFilename, download));
	shadow.applySessionRetirement(42);
	ASSERT_TRUE(shadow.flushSessionRetirements());

	// The checkpoint's session file already preserves retirement successfully.
	SessionManagerFile checkpoint;
	ASSERT_EQ(checkpoint.loadSessions(), 1);
	ASSERT_EQ(checkpoint.findSession(42), nullptr);

	// Completing the older download must not undo that persisted retirement.
	ASSERT_TRUE(shadow.installSessionSnapshot(download));
	EXPECT_EQ(shadow.findSession(42), nullptr);

	// Restart before another dump or download has a chance to repair the session file.
	SessionManagerFile recovered;
	ASSERT_EQ(recovered.loadSessions(), 1);
	EXPECT_EQ(recovered.findSession(42), nullptr);
	EXPECT_NE(recovered.findSession(43), nullptr);
}

TEST(SessionManagerFileTests, RepeatedDownloadsPreserveRetirementsAndDownloadedClients) {
	TemporaryDirectory temp("/tmp", "session-download-repeat");
	ScopedCurrentDirectory cwd(temp.name());
	SessionManagerFile shadow;
	auto cached = makeSession(43);
	cached->info = "outdated-client-details";
	shadow.addSession(std::move(cached));

	SessionManagerFile downloaded;
	for (uint32_t id : {42U, 43U, 44U}) {
		auto session = makeSession(id);
		session->peerIpAddress = 0x7F000001;
		session->info = "downloaded-client";
		downloaded.addSession(std::move(session));
	}
	downloaded.storeSessions();
	ASSERT_TRUE(std::filesystem::copy_file(kSessionsFilename, "master-snapshot.sfs"));
	shadow.applySessionRetirement(42);
	shadow.applySessionRetirement(45);  // This retired session is absent from the download.

	// The second download arrives after installation cleared the pending-persistence flag.
	for (int attempt = 0; attempt < 2; ++attempt) {
		SCOPED_TRACE(attempt);
		ASSERT_TRUE(std::filesystem::copy_file("master-snapshot.sfs", "downloaded.sfs"));
		ASSERT_TRUE(shadow.installSessionSnapshot("downloaded.sfs"));
		SessionManagerFile recovered;
		ASSERT_EQ(recovered.loadSessions(), 1);
		recovered.addOpenFile(45, 123);
		EXPECT_EQ(recovered.findSession(42), nullptr);
		EXPECT_EQ(recovered.findSession(45), nullptr);
		auto *active = recovered.findSession(43);
		ASSERT_NE(active, nullptr);
		EXPECT_EQ(active->info, "downloaded-client");
		EXPECT_EQ(active->peerIpAddress, 0x7F000001U);
		EXPECT_NE(recovered.findSession(44), nullptr);
	}
}

TEST(SessionManagerFileTests, FailedDownloadReconciliationPreservesInstalledFileAndPendingWork) {
	TemporaryDirectory temp("/tmp", "session-download-write-failure");
	ScopedCurrentDirectory cwd(temp.name());
	SessionManagerFile shadow;
	auto session = makeSession(42);
	session->peerIpAddress = 0x7F000001;
	shadow.addSession(std::move(session));
	shadow.storeSessions();
	ASSERT_TRUE(std::filesystem::copy_file(kSessionsFilename, "downloaded.sfs"));
	std::filesystem::create_hard_link(kSessionsFilename, "installed.sfs");
	shadow.applySessionRetirement(42);

	// Block the reconciled write: the older download must never replace the installed file.
	std::filesystem::create_directory(kSessionsTmpFilename);
	EXPECT_FALSE(shadow.installSessionSnapshot("downloaded.sfs"));
	EXPECT_TRUE(std::filesystem::equivalent(kSessionsFilename, "installed.sfs"));
	EXPECT_TRUE(std::filesystem::exists("downloaded.sfs"));

	// A later checkpoint still attempts the pending save, and the download can then be retried.
	std::filesystem::remove(kSessionsTmpFilename);
	ASSERT_TRUE(shadow.flushSessionRetirements());
	SessionManagerFile checkpoint;
	ASSERT_EQ(checkpoint.loadSessions(), 1);
	ASSERT_EQ(checkpoint.findSession(42), nullptr);
	ASSERT_TRUE(shadow.installSessionSnapshot("downloaded.sfs"));
	SessionManagerFile recovered;
	ASSERT_EQ(recovered.loadSessions(), 1);
	EXPECT_EQ(recovered.findSession(42), nullptr);
}

TEST(SessionManagerFileTests, InvalidDownloadPreservesInstalledFile) {
	TemporaryDirectory temp("/tmp", "session-download-invalid");
	ScopedCurrentDirectory cwd(temp.name());
	SessionManagerFile shadow;
	shadow.storeSessions();
	std::filesystem::create_hard_link(kSessionsFilename, "installed.sfs");
	{
		std::ofstream invalid("downloaded.sfs");
		invalid << "invalid session header";
	}
	EXPECT_FALSE(shadow.installSessionSnapshot("downloaded.sfs"));
	EXPECT_TRUE(std::filesystem::equivalent(kSessionsFilename, "installed.sfs"));
}

TEST(SessionManagerFileTests, ReplayedRetirementMissingFromSnapshotSurvivesRecovery) {
	TemporaryDirectory temp("/tmp", "session-replay-missing-record");
	ScopedCurrentDirectory cwd(temp.name());

	// The downloaded table predates the retired session, but contains an active client.
	SessionManagerFile downloaded;
	auto active = makeSession(42);
	active->peerIpAddress = 0x7F000001;
	active->info = "downloaded-client";
	downloaded.addSession(std::move(active));
	downloaded.storeSessions();

	SessionManagerFile shadow;
	shadow.applySessionRetirement(43);
	shadow.addOpenFile(43, 123);  // Partial replay leaves this file for a later cleanup batch.
	ASSERT_TRUE(shadow.flushSessionRetirements());

	// Recovery reloads the saved table, then reconstructs open files from metadata.
	SessionManagerFile recovered;
	ASSERT_EQ(recovered.loadSessions(), 1);
	recovered.addOpenFile(43, 123);
	size_t records = 0;
	recovered.forEachSession([&](const Session &session) {
		++records;
		if (session.sessionId == 43) {
			EXPECT_TRUE(session.closing);
			EXPECT_TRUE(session.openFilesSet.contains(123));
		}
	});
	EXPECT_EQ(records, 2U);

	// Cleanup must resume immediately rather than waiting for the legacy session timeout.
	std::vector<uint32_t> queued;
	recovered.removeTimedOutSessions(0, 60, [&](Session *session) {
		queued.push_back(session->sessionId);
		return false;
	});
	EXPECT_EQ(queued, std::vector<uint32_t>({43}));
	EXPECT_EQ(recovered.findSession(43), nullptr);
	auto *preserved = recovered.findSession(42);
	ASSERT_NE(preserved, nullptr);
	EXPECT_EQ(preserved->info, "downloaded-client");
	EXPECT_EQ(preserved->peerIpAddress, 0x7F000001U);
}

TEST(SessionManagerFileTests, OldSfsSessionHeaderIsRejected) {
	TemporaryDirectory temp("/tmp", "session-file-old-sfs");
	ScopedCurrentDirectory cwd(temp.name());
	writeRawSessionsFile({'S', 'F', 'S', 'S', ' ', 1, 6, 3});

	SessionManagerFile manager;

	EXPECT_EQ(manager.loadSessions(), -1);
}

TEST(SessionManagerFileTests, MfsSessionHeaderIsRejected) {
	TemporaryDirectory temp("/tmp", "session-file-mfs");
	ScopedCurrentDirectory cwd(temp.name());
	writeRawSessionsFile({'M', 'F', 'S', 'S', ' ', 1, 6, 4});

	SessionManagerFile manager;

	EXPECT_EQ(manager.loadSessions(), -1);
}

// ---------------------------------------------------------------------------
// findSession()
// ---------------------------------------------------------------------------

TEST(SessionManagerBaseTests, FindSessionReturnsNullForUnknownId) {
	TestSessionManager manager;
	manager.addSession(makeSession(100));
	EXPECT_EQ(manager.findSession(999), nullptr);
}

TEST(SessionManagerBaseTests, FindSessionRejectsIdZero) {
	TestSessionManager manager;
	manager.addSession(makeSession(0));
	EXPECT_EQ(manager.findSession(0), nullptr);
}

TEST(SessionManagerBaseTests, FindSessionRevivesDisconnectedSession) {
	TestSessionManager manager;
	auto session = makeSession(42);
	session->connections = 0;
	session->disconnectedTimestamp = 12345;
	const Session *stored = manager.addSession(std::move(session));

	Session *found = manager.findSession(42);

	ASSERT_EQ(found, stored);
	EXPECT_EQ(found->connections, 1U);
	EXPECT_EQ(found->disconnectedTimestamp, 0U);
}

TEST(SessionManagerBaseTests, FindSessionClearsPendingCloseMarker) {
	TestSessionManager manager;
	auto session = makeSession(42);
	// newSession == 3 means "regular session (1)" with the pending-close marker
	// (bit 1) set by a prior closeSession() call.
	session->newSession = 3;
	session->connections = 0;
	manager.addSession(std::move(session));

	Session *found = manager.findSession(42);

	ASSERT_NE(found, nullptr);
	EXPECT_EQ(found->newSession, 1U);
	EXPECT_EQ(found->connections, 1U);
}

TEST(SessionManagerBaseTests, FindSessionLeavesRegularNewSessionUntouched) {
	TestSessionManager manager;
	auto session = makeSession(42);
	session->newSession = 1;
	session->connections = 1;
	manager.addSession(std::move(session));

	Session *found = manager.findSession(42);

	ASSERT_NE(found, nullptr);
	EXPECT_EQ(found->newSession, 1U);
	EXPECT_EQ(found->connections, 2U);
}

TEST(SessionManagerBaseTests, FindSessionRefusesClosingSession) {
	TestSessionManager manager;
	auto session = makeSession(42);
	session->newSession = 3;
	session->connections = 0;
	session->disconnectedTimestamp = 12345;
	session->closing = true;
	const Session *stored = manager.addSession(std::move(session));

	EXPECT_EQ(manager.findSession(42), nullptr);
	EXPECT_EQ(stored->connections, 0U);
	EXPECT_EQ(stored->newSession, 3U);
	EXPECT_EQ(stored->disconnectedTimestamp, 12345U);
}

// ---------------------------------------------------------------------------
// closeSession()
// ---------------------------------------------------------------------------

TEST(SessionManagerBaseTests, CloseSessionSetsMarkerOnLastConnection) {
	TestSessionManager manager;
	auto session = makeSession(42);
	session->newSession = 1;
	session->connections = 1;
	manager.addSession(std::move(session));

	manager.closeSession(42);

	ASSERT_NE(manager.findSessionEntry(42), nullptr);
	EXPECT_EQ(manager.findSessionEntry(42)->newSession, 3U);
}

TEST(SessionManagerBaseTests, CloseSessionIsNoOpWithMultipleConnections) {
	TestSessionManager manager;
	auto session = makeSession(42);
	session->newSession = 1;
	session->connections = 2;
	manager.addSession(std::move(session));

	manager.closeSession(42);

	EXPECT_EQ(manager.findSessionEntry(42)->newSession, 1U);
}

TEST(SessionManagerBaseTests, CloseSessionDoesNotReapplyMarker) {
	TestSessionManager manager;
	auto session = makeSession(42);
	session->newSession = 3;  // already marked
	session->connections = 1;
	manager.addSession(std::move(session));

	manager.closeSession(42);

	EXPECT_EQ(manager.findSessionEntry(42)->newSession, 3U);
}

TEST(SessionManagerBaseTests, CloseSessionOnUnknownIdIsNoOp) {
	TestSessionManager manager;
	manager.addSession(makeSession(42));

	manager.closeSession(999);

	ASSERT_NE(manager.findSessionEntry(42), nullptr);
	EXPECT_EQ(manager.findSessionEntry(42)->newSession, 1U);
}

// ---------------------------------------------------------------------------
// removeTimedOutSessions() — tri-level threshold + hook ordering.
//
// isTimedOut():
//   connections != 0                                    => not timed out
//   closing                                             => timed out (teardown running)
//   newSession > 1 && dts < now                         => timed out (pending close)
//   newSession == 1 && dts + sustain < now              => timed out (regular)
//   newSession == 0 && dts + 7200 < now                 => timed out (legacy)
// ---------------------------------------------------------------------------

TEST(SessionManagerBaseTests, RemoveTimedOutSkipsActiveSessions) {
	TestSessionManager manager;
	auto session = makeSession(1);
	session->connections = 1;
	session->disconnectedTimestamp = 0;
	manager.addSession(std::move(session));

	std::vector<uint32_t> timedOut;
	manager.removeTimedOutSessions(1'000'000, 60, [&](Session *timedOutSession) {
		timedOut.push_back(timedOutSession->sessionId);
		return true;
	});

	EXPECT_TRUE(timedOut.empty());
	EXPECT_TRUE(manager.removedSessionIds.empty());
	EXPECT_NE(manager.findSessionEntry(1), nullptr);
}

TEST(SessionManagerBaseTests, RemoveTimedOutReapsPendingCloseSession) {
	TestSessionManager manager;
	auto session = makeSession(1);
	session->newSession = 3;  // pending close
	session->connections = 0;
	session->disconnectedTimestamp = 100;
	manager.addSession(std::move(session));

	std::vector<uint32_t> timedOut;
	manager.removeTimedOutSessions(101, 100'000, [&](Session *timedOutSession) {
		timedOut.push_back(timedOutSession->sessionId);
		return true;
	});

	EXPECT_EQ(timedOut, std::vector<uint32_t>{1});
	EXPECT_EQ(manager.removedSessionIds, std::vector<uint32_t>{1});
	EXPECT_EQ(manager.findSessionEntry(1), nullptr);
}

TEST(SessionManagerBaseTests, RemoveTimedOutContinuesDisconnectedClosingSession) {
	TestSessionManager manager;
	auto connected = makeSession(1);
	connected->closing = true;
	manager.addSession(std::move(connected));

	// Disconnected in this second, long before the sustain time would run out.
	auto disconnected = makeSession(2);
	disconnected->connections = 0;
	disconnected->disconnectedTimestamp = 200;
	disconnected->closing = true;
	manager.addSession(std::move(disconnected));

	std::vector<uint32_t> timedOut;
	manager.removeTimedOutSessions(200, 100'000, [&](Session *timedOutSession) {
		timedOut.push_back(timedOutSession->sessionId);
		return false;
	});

	EXPECT_EQ(timedOut, std::vector<uint32_t>{2});
	EXPECT_TRUE(manager.removedSessionIds.empty());
}

TEST(SessionManagerBaseTests, RemoveTimedOutHonorsStrictLessThanSustainBoundary) {
	TestSessionManager manager;
	auto session = makeSession(1);
	session->newSession = 1;
	session->connections = 0;
	session->disconnectedTimestamp = 100;
	manager.addSession(std::move(session));

	std::vector<uint32_t> timedOut;

	// isTimedOut for newSession==1 uses dts + sustain < now (strict <).
	// now == dts + sustain => NOT timed out.
	manager.removeTimedOutSessions(150, 50, [&](Session *timedOutSession) {
		timedOut.push_back(timedOutSession->sessionId);
		return true;
	});
	EXPECT_TRUE(timedOut.empty());
	EXPECT_NE(manager.findSessionEntry(1), nullptr);

	// now == dts + sustain + 1 => timed out.
	manager.removeTimedOutSessions(151, 50, [&](Session *timedOutSession) {
		timedOut.push_back(timedOutSession->sessionId);
		return true;
	});
	EXPECT_EQ(timedOut, std::vector<uint32_t>{1});
	EXPECT_EQ(manager.findSessionEntry(1), nullptr);
}

TEST(SessionManagerBaseTests, RemoveTimedOutUsesLegacyThresholdForOldClients) {
	constexpr uint32_t kDisconnectedAt = 100;
	constexpr uint32_t kIgnoredSustain = 50;

	TestSessionManager manager;
	auto session = makeSession(1);
	session->newSession = 0;  // legacy pre-1.5.13 client
	session->connections = 0;
	session->disconnectedTimestamp = kDisconnectedAt;
	manager.addSession(std::move(session));

	std::vector<uint32_t> timedOut;
	auto record = [&](Session *timedOutSession) {
		timedOut.push_back(timedOutSession->sessionId);
		return true;
	};

	// Legacy path uses kLegacyClientTimeoutSeconds and ignores sessionSustainTime.
	// dts + kLegacyClientTimeoutSeconds == now => NOT timed out.
	manager.removeTimedOutSessions(kDisconnectedAt + kLegacyClientTimeoutSeconds, kIgnoredSustain,
	                               record);
	EXPECT_TRUE(timedOut.empty());
	EXPECT_NE(manager.findSessionEntry(1), nullptr);

	// dts + kLegacyClientTimeoutSeconds < now => timed out.
	manager.removeTimedOutSessions(kDisconnectedAt + kLegacyClientTimeoutSeconds + 1,
	                               kIgnoredSustain, record);
	EXPECT_EQ(timedOut, std::vector<uint32_t>{1});
	EXPECT_EQ(manager.findSessionEntry(1), nullptr);
}

TEST(SessionManagerBaseTests, RemoveTimedOutInvokesOnTimedOutBeforeOnSessionRemoved) {
	TestSessionManager manager;
	auto session = makeSession(1);
	session->newSession = 1;
	session->connections = 0;
	session->disconnectedTimestamp = 100;
	manager.addSession(std::move(session));

	manager.removeTimedOutSessions(200, 50, [&](Session *timedOutSession) {
		manager.hookEvents.push_back("timedOut:" + std::to_string(timedOutSession->sessionId));
		return true;
	});

	ASSERT_EQ(manager.hookEvents.size(), 2U);
	EXPECT_EQ(manager.hookEvents[0], "timedOut:1");
	EXPECT_EQ(manager.hookEvents[1], "removed:1");
	EXPECT_EQ(manager.findSessionEntry(1), nullptr);
}

TEST(SessionManagerBaseTests, RemoveTimedOutProcessesMixedSetCorrectly) {
	TestSessionManager manager;

	auto active = makeSession(1);  // active — skip
	active->connections = 1;
	manager.addSession(std::move(active));

	auto fresh = makeSession(2);  // disconnected within sustain — skip
	fresh->connections = 0;
	fresh->disconnectedTimestamp = 150;
	manager.addSession(std::move(fresh));

	auto stale = makeSession(3);  // disconnected past sustain — reap
	stale->connections = 0;
	stale->disconnectedTimestamp = 10;
	manager.addSession(std::move(stale));

	std::vector<uint32_t> timedOut;
	manager.removeTimedOutSessions(200, 100, [&](Session *timedOutSession) {
		timedOut.push_back(timedOutSession->sessionId);
		return true;
	});

	EXPECT_EQ(timedOut, std::vector<uint32_t>{3});
	EXPECT_EQ(manager.removedSessionIds, std::vector<uint32_t>{3});
	EXPECT_NE(manager.findSessionEntry(1), nullptr);
	EXPECT_NE(manager.findSessionEntry(2), nullptr);
	EXPECT_EQ(manager.findSessionEntry(3), nullptr);
}

TEST(SessionManagerBaseTests, RemoveTimedOutKeepsSessionWhenTeardownFails) {
	TestSessionManager manager;
	auto session = makeSession(1);
	session->newSession = 1;
	session->connections = 0;
	session->disconnectedTimestamp = 100;
	manager.addSession(std::move(session));

	std::vector<uint32_t> timedOut;
	manager.removeTimedOutSessions(200, 50, [&](Session *timedOutSession) {
		timedOut.push_back(timedOutSession->sessionId);
		return false;
	});

	EXPECT_EQ(timedOut, std::vector<uint32_t>{1});
	EXPECT_TRUE(manager.removedSessionIds.empty());
	EXPECT_NE(manager.findSessionEntry(1), nullptr);
}

TEST(SessionManagerBaseTests, RemoveTimedOutKeepsSessionWhenRemovalHookFails) {
	TestSessionManager manager;
	manager.removeHookResult = false;
	auto session = makeSession(1);
	session->newSession = 1;
	session->connections = 0;
	session->disconnectedTimestamp = 100;
	manager.addSession(std::move(session));

	std::vector<uint32_t> timedOut;
	manager.removeTimedOutSessions(200, 50, [&](Session *timedOutSession) {
		timedOut.push_back(timedOutSession->sessionId);
		return true;
	});

	EXPECT_EQ(timedOut, std::vector<uint32_t>{1});
	EXPECT_EQ(manager.removedSessionIds, std::vector<uint32_t>{1});
	EXPECT_NE(manager.findSessionEntry(1), nullptr);
}

TEST(SessionManagerBaseTests, RemoveTimedOutKeepsOnlyFailedTeardownSessions) {
	TestSessionManager manager;
	auto failed = makeSession(1);
	failed->newSession = 1;
	failed->connections = 0;
	failed->disconnectedTimestamp = 100;
	manager.addSession(std::move(failed));

	auto completed = makeSession(2);
	completed->newSession = 1;
	completed->connections = 0;
	completed->disconnectedTimestamp = 100;
	manager.addSession(std::move(completed));

	std::vector<uint32_t> timedOut;
	manager.removeTimedOutSessions(200, 50, [&](Session *timedOutSession) {
		timedOut.push_back(timedOutSession->sessionId);
		return timedOutSession->sessionId != 1;
	});

	EXPECT_EQ(timedOut, (std::vector<uint32_t>{1, 2}));
	EXPECT_EQ(manager.removedSessionIds, std::vector<uint32_t>{2});
	EXPECT_NE(manager.findSessionEntry(1), nullptr);
	EXPECT_EQ(manager.findSessionEntry(2), nullptr);
}

// ---------------------------------------------------------------------------
// rotateStats()
// ---------------------------------------------------------------------------

TEST(SessionManagerBaseTests, RotateStatsMovesCurrentToPrevAndZeroesCurrent) {
	TestSessionManager manager;
	auto session = makeSession(1);
	session->currHourOperationsStats.fill(0);
	session->currHourOperationsStats[0] = 7;
	session->currHourOperationsStats[5] = 42;
	session->prevHourOperationsStats.fill(99);
	manager.addSession(std::move(session));

	manager.rotateStats();

	const Session *stored = manager.findSessionEntry(1);
	ASSERT_NE(stored, nullptr);
	EXPECT_EQ(stored->prevHourOperationsStats[0], 7U);
	EXPECT_EQ(stored->prevHourOperationsStats[5], 42U);
	EXPECT_EQ(stored->currHourOperationsStats[0], 0U);
	EXPECT_EQ(stored->currHourOperationsStats[5], 0U);
	EXPECT_EQ(manager.storeSessionsCallCount, 1);
}

TEST(SessionManagerBaseTests, PersistSessionDefaultsToStoreSessions) {
	TestSessionManager manager;
	const Session *stored = manager.addSession(makeSession(1));

	manager.persistSession(*stored);

	EXPECT_EQ(manager.storeSessionsCallCount, 1);
}

// ---------------------------------------------------------------------------
// removeOpenFile()
// ---------------------------------------------------------------------------

TEST(SessionManagerBaseTests, RemoveOpenFileErasesInodeFromSet) {
	TestSessionManager manager;
	auto session = makeSession(1);
	session->openFilesSet.insert(100);
	session->openFilesSet.insert(200);
	manager.addSession(std::move(session));

	manager.removeOpenFile(1, 100);

	const Session *stored = manager.findSessionEntry(1);
	ASSERT_NE(stored, nullptr);
	EXPECT_FALSE(stored->openFilesSet.contains(100));
	EXPECT_TRUE(stored->openFilesSet.contains(200));
}

TEST(SessionManagerBaseTests, RemoveOpenFileIsNoOpForUnknownInode) {
	TestSessionManager manager;
	auto session = makeSession(1);
	session->openFilesSet.insert(100);
	manager.addSession(std::move(session));

	manager.removeOpenFile(1, 999);

	EXPECT_TRUE(manager.findSessionEntry(1)->openFilesSet.contains(100));
}

TEST(SessionManagerBaseTests, RemoveOpenFileOnUnknownSessionIsNoOp) {
	TestSessionManager manager;
	auto session = makeSession(1);
	session->openFilesSet.insert(100);
	manager.addSession(std::move(session));

	manager.removeOpenFile(999, 100);

	const Session *stored = manager.findSessionEntry(1);
	ASSERT_NE(stored, nullptr);
	EXPECT_TRUE(stored->openFilesSet.contains(100));
}

// ---------------------------------------------------------------------------
// unload() / forEachSession()
// ---------------------------------------------------------------------------

TEST(SessionManagerBaseTests, UnloadClearsAllSessions) {
	TestSessionManager manager;
	auto session = makeSession(1);
	session->openFilesSet.insert(100);
	manager.addSession(std::move(session));
	manager.addSession(makeSession(2));

	manager.unload();

	EXPECT_EQ(manager.findSessionEntry(1), nullptr);
	EXPECT_EQ(manager.findSessionEntry(2), nullptr);
}

TEST(SessionManagerBaseTests, ForEachSessionVisitsInInsertionOrder) {
	TestSessionManager manager;
	manager.addSession(makeSession(10));
	manager.addSession(makeSession(20));
	manager.addSession(makeSession(30));

	std::vector<uint32_t> visited;
	manager.forEachSession([&](const Session &session) { visited.push_back(session.sessionId); });

	EXPECT_EQ(visited, (std::vector<uint32_t>{10, 20, 30}));
}

TEST(SessionManagerBaseTests, ListSessionsReturnsActiveSessionSummaries) {
	TestSessionManager manager;
	auto disconnected = makeSession(10);
	disconnected->connections = 0;
	disconnected->openFilesSet.insert(100);
	manager.addSession(std::move(disconnected));

	auto active = makeSession(20);
	active->peerIpAddress = 0x7F000001;
	active->openFilesSet.insert(200);
	active->openFilesSet.insert(300);
	manager.addSession(std::move(active));

	auto summaries = manager.listSessions();

	ASSERT_EQ(summaries.size(), 1U);
	EXPECT_EQ(summaries[0].sessionId, 20U);
	EXPECT_EQ(summaries[0].peerIp, 0x7F000001U);
	EXPECT_EQ(summaries[0].filesNumber, 2U);
}
