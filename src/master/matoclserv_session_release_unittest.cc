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

#include "common/platform.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "common/datapack.h"
#include "common/event_loop.h"
#include "kv/ifuture.h"
#include "master/datacachemgr.h"
#include "master/filesystem_node.h"
#include "master/filesystem_operations.h"
#include "master/matoclserv.h"
#include "master/matoclserv_sessions.h"
#include "master/metadata_backend_common.h"
#include "master/session_manager.h"
#include "protocol/SFSCommunication.h"
#include "protocol/cltoma.h"
#include "protocol/packet.h"
#include "unittests/TemporaryDirectory.h"

void matocl_session_check();
void matocl_session_release_a_bit();
void matoclserv_session_delete(matoclserventry *eptr, const uint8_t *data, uint32_t length);
void matoclserv_fuse_reserved_inodes(matoclserventry *eptr, const uint8_t *data, uint32_t length);
void matoclserv_fuse_create(matoclserventry *eptr, PacketHeader header, const uint8_t *data);
void matoclserv_fuse_open(matoclserventry *eptr, const uint8_t *data, uint32_t length);
void matoclserv_apply_reports_a_bit();
void matoclserv_open_files_work_a_bit();
uint8_t matoclserv_admit_open_file(Session *session, inode_t inode);
uint32_t matoclserv_reserved_inodes_packet_limit();

namespace {

class TestSessionManager : public SessionManagerBase {
public:
	int initialize() override { return 0; }
	int loadSessions() override { return 0; }
	void storeSessions() override {}
};

/// Every inode exists and has no locks, so session teardown only releases files.
class OpenFileNodeOperations : public FilesystemNodeOperationsBase {
public:
	OpenFileNodeOperations() : node_(FSNode::create(FSNodeType::kFile)) {}
	~OpenFileNodeOperations() override { FSNode::destroy(node_); }

	FSNode *idToNodeInternal(const FilesystemOperationContext &, inode_t) const override {
		return node_;
	}

private:
	FSNode *node_;
};

class ReleaseRecordingOperations : public FilesystemOperationsBase {
public:
	ReleaseRecordingOperations()
	    : FilesystemOperationsBase(std::make_unique<OpenFileNodeOperations>()) {}

	void changeLog(const FilesystemOperationContext &, uint32_t, const char *format, ...) override {
		EXPECT_STREQ(format, "CLRLCK(%" PRIu8 ",0,%" PRIu32 ")");
		retirementOffsets.push_back(releases.size());
	}

	/// Number of file releases already observed at each retirement record.
	std::vector<size_t> retirementOffsets;

	int locksListInode(const FsContext &, const FilesystemOperationContext &, uint8_t, bool,
	                   inode_t inode, uint64_t, uint64_t,
	                   std::vector<safs_locks::Info> &locks) override {
		locks.clear();
		return unreadableLocks.contains(inode) ? SAUNAFS_ERROR_IO : SAUNAFS_STATUS_OK;
	}

	uint8_t release(const FsContext &, const FilesystemOperationContext &, inode_t inode,
	                uint32_t sessionId) override {
		if (releaseDelay.count() != 0) { std::this_thread::sleep_for(releaseDelay); }
		if (failingReleases) { throw kv::RetryableTransactionError(1007, "transaction too old"); }
		if (lockedFiles.contains(inode)) { return SAUNAFS_ERROR_LOCKED; }
		releases.emplace_back(inode, sessionId);
		acquiredLast = false;
		return SAUNAFS_STATUS_OK;
	}

	uint8_t acquire(const FsContext &, const FilesystemOperationContext &, inode_t inode,
	                uint32_t sessionId) override {
		if (slowAcquireSessions.contains(sessionId)) { std::this_thread::sleep_for(kSlowAcquire); }
		if (failingAcquireSessions.contains(sessionId)) {
			throw kv::RetryableTransactionError(1007, "transaction too old");
		}
		acquires.emplace_back(inode, sessionId);
		if (!releases.empty() && !acquiredLast) { acquiredAfterRelease = true; }
		acquiredLast = true;
		return SAUNAFS_STATUS_OK;
	}

	/// Creates a file with a new inode, as the store does also when it runs a create again.
	uint8_t mknod(const FsContext &, const FilesystemOperationContext &, inode_t, const HString &,
	              FSNodeType, uint16_t, uint16_t, uint32_t, inode_t *inode, Attributes &) override {
		*inode = ++lastCreated;
		return SAUNAFS_STATUS_OK;
	}

	uint8_t openCheck(const FsContext &, const FilesystemOperationContext &, inode_t, uint8_t,
	                  Attributes &) override {
		return SAUNAFS_STATUS_OK;
	}

	std::vector<std::pair<inode_t, uint32_t>> releases;
	std::vector<std::pair<inode_t, uint32_t>> acquires;
	inode_t lastCreated = 2000000;
	/// Set when an acquire followed a release, in the order the master made them.
	bool acquiredAfterRelease = false;
	bool acquiredLast = false;
	std::set<inode_t> unreadableLocks;
	/// Files whose release the backend refuses, as for a reserved file whose chunks are locked.
	std::set<inode_t> lockedFiles;
	std::chrono::milliseconds releaseDelay{};
	/// One acquire for these sessions takes longer than the time a step has.
	std::set<uint32_t> slowAcquireSessions;
	static constexpr auto kSlowAcquire = std::chrono::milliseconds(60);
	/// Acquires for these sessions throw, as when a transactional store fails.
	std::set<uint32_t> failingAcquireSessions;
	/// Every release throws, in the same way.
	bool failingReleases = false;
};

class ReleaseTransaction : public kv::IReadWriteTransaction {
public:
	explicit ReleaseTransaction(bool &failCommit) : failCommit_(failCommit) {}
	std::optional<kv::Value> get(const kv::Key &) override { return std::nullopt; }
	std::optional<kv::Value> getSnapshot(const kv::Key &) override { return std::nullopt; }
	std::unique_ptr<kv::IFuture> getAsync(const kv::Key &) override { return nullptr; }
	std::unique_ptr<kv::IFuture> getSnapshotAsync(const kv::Key &) override { return nullptr; }
	kv::GetRangeResult getRange(const kv::KeySelector &, const kv::KeySelector &, int) override {
		return {{}, false};
	}
	std::unique_ptr<kv::IRangeFuture> getRangeAsync(const kv::KeySelector &,
	                                                const kv::KeySelector &, int) override {
		return nullptr;
	}
	void set(const kv::Key &, const kv::Value &) override {}
	void setVersionstampedValue(const kv::Key &, const kv::Value &, uint32_t) override {}
	void atomicAdd(const kv::Key &, const kv::Value &) override {}
	void atomicMax(const kv::Key &, const kv::Value &) override {}
	void remove(const kv::Key &) override {}
	void removeRange(const kv::Key &, const kv::Key &) override {}
	void addReadConflictKey(const kv::Key &) override {}
	bool commit() override { return !std::exchange(failCommit_, false); }
	/// A commit made to fail reports a conflict, which makes the master run its operations again.
	std::unique_ptr<kv::ICommitFuture> commitAsync() override {
		const bool failed = std::exchange(failCommit_, false);
		return std::make_unique<kv::ImmediateCommitFuture>(!failed, failed);
	}
	std::optional<int64_t> getCommittedVersion() const override { return std::nullopt; }
	uint64_t mutationCount() const override { return 0; }
	std::unique_ptr<kv::IVoidFuture> recoverAsync(int) override {
		return std::make_unique<kv::ImmediateVoidFuture>();
	}

private:
	bool &failCommit_;
};

class TransactionalReleaseOperations : public ReleaseRecordingOperations {
public:
	FilesystemOperationContext createFilesystemOperationContext(
	    FilesystemOperationContext::TransactionType) override {
		return FilesystemOperationContext(
		    std::unique_ptr<kv::IReadWriteTransaction>(new ReleaseTransaction(failNextCommit)));
	}
	bool failNextCommit = false;
};

class MatoclSessionReleaseTest : public ::testing::Test {
protected:
	void SetUp() override {
		eventloop_updatetime();
		ASSERT_EQ(dcm_init(), 0);
		previousSustainTime_ = gSessionSustainTime;
		gSessionSustainTime = 60;
		previousFilesystem_ = std::move(gFSOperations);
		auto filesystem = std::make_unique<ReleaseRecordingOperations>();
		filesystem_ = filesystem.get();
		gFSOperations = std::move(filesystem);
		auto manager = std::make_unique<TestSessionManager>();
		manager_ = manager.get();
		matoclserv_set_session_manager(std::move(manager));
		// Drop any release still pending from another test; this manager has no sessions.
		matocl_session_release_a_bit();
		matoclserv_apply_reports_a_bit();
	}

	void TearDown() override {
		for (auto *connection : connections_) { matoclserv_test_disconnect(connection); }
		matoclserv_set_session_manager(std::make_unique<TestSessionManager>());
		gFSOperations = std::move(previousFilesystem_);
		gSessionSustainTime = previousSustainTime_;
		matoclserv_test_set_open_files_limit(kDefaultOpenFilesLimit);
	}

	static constexpr uint32_t kDefaultOpenFilesLimit = 1000000;

	/// A session holding files 2..fileCount+1 open, with its client connected.
	Session *addConnectedSession(uint32_t sessionId, size_t fileCount) {
		auto session = std::make_unique<Session>();
		session->sessionId = sessionId;
		session->peerIpAddress = 0x7F000001;
		session->newSession = 1;
		session->connections = 1;
		for (size_t index = 0; index < fileCount; ++index) {
			session->openFilesSet.insert(static_cast<inode_t>(index + 2));
		}
		return manager_->addSession(std::move(session));
	}

	/// A session whose client disconnected long ago, holding files 2..fileCount+1 open.
	Session *addExpiredSession(uint32_t sessionId, size_t fileCount) {
		auto *session = addConnectedSession(sessionId, fileCount);
		session->connections = 0;
		session->disconnectedTimestamp = 1;
		return session;
	}

	matoclserventry *connect(Session *session) {
		connections_.push_back(matoclserv_test_connection(session));
		return connections_.back();
	}

	void disconnect(matoclserventry *connection) {
		std::erase(connections_, connection);
		matoclserv_test_disconnect(connection);
	}

	void disconnectKilled() {
		const auto connections = connections_;
		for (auto *connection : connections) {
			if (matoclserv_test_connection_is_killed(connection)) { disconnect(connection); }
		}
	}

	void useManagerWithoutSessions() {
		auto manager = std::make_unique<TestSessionManager>();
		manager_ = manager.get();
		matoclserv_set_session_manager(std::move(manager));
	}

	SessionManagerFile *useFileManager() {
		auto manager = std::make_unique<SessionManagerFile>();
		auto *fileManager = manager.get();
		matoclserv_set_session_manager(std::move(manager));
		manager_ = fileManager;
		return fileManager;
	}

	TransactionalReleaseOperations *useTransactions() {
		auto filesystem = std::make_unique<TransactionalReleaseOperations>();
		auto *transactional = filesystem.get();
		filesystem_ = transactional;
		gFSOperations = std::move(filesystem);
		return transactional;
	}

	void deleteSession(uint32_t sessionId) {
		const auto request = cltoma::deleteSession::build(sessionId);
		matoclserv_session_delete(connect(nullptr), request.data() + PacketHeader::kSize,
		                          request.size() - PacketHeader::kSize);
	}

	/// Invokes continuations until one records no releases.
	/// Checks each recorded release count against the file budget.
	size_t runReleaseSteps() {
		size_t steps = 0;
		for (size_t before = filesystem_->releases.size();; ++steps) {
			matocl_session_release_a_bit();
			const size_t released = filesystem_->releases.size() - before;
			EXPECT_LE(released, kSessionReleaseBatchSize);
			if (released == 0) { return steps; }
			before += released;
		}
	}

	size_t managedSessions() const {
		size_t count = 0;
		matoclserv_for_each_session([&count](const Session &) { ++count; });
		return count;
	}

	/// The session a client reconnecting to @p sessionId gets, or nullptr when it is gone.
	static Session *reconnect(uint32_t sessionId) {
		const auto found = matoclserv_find_session(sessionId);
		if (found) { return *found; }
		EXPECT_EQ(found.error(), SAUNAFS_ERROR_BADSESSIONID);
		return nullptr;
	}

	/// Releases of files 2..fileCount+1 by one session, in the order a pass makes them.
	static std::vector<std::pair<inode_t, uint32_t>> releasesOf(uint32_t sessionId,
	                                                            size_t fileCount) {
		std::vector<std::pair<inode_t, uint32_t>> releases;
		for (size_t index = 0; index < fileCount; ++index) {
			releases.emplace_back(static_cast<inode_t>(index + 2), sessionId);
		}
		return releases;
	}

	/// Sends @p connection's session an open files report listing @p inodes.
	static void report(matoclserventry *connection, const std::vector<inode_t> &inodes) {
		std::vector<uint8_t> data(inodes.size() * kinode_t_size);
		uint8_t *ptr = data.data();
		for (inode_t inode : inodes) { putINode(&ptr, inode); }
		matoclserv_fuse_reserved_inodes(connection, data.data(), data.size());
	}

	/// Sends @p connection's session a request to create and open a file.
	static void create(matoclserventry *connection) {
		const auto packet = cltoma::fuseCreate::build(1, SPECIAL_INODE_ROOT, "file", 0644, 0, 0, 0,
		                                              WANT_READ | WANT_WRITE);
		PacketHeader header;
		deserializePacketHeader(packet, header);
		matoclserv_fuse_create(connection, header, packet.data() + PacketHeader::kSize);
	}

	/// Sends @p connection's session a request to open @p inode.
	static void open(matoclserventry *connection, inode_t inode) {
		std::vector<uint8_t> data(4 * sizeof(uint32_t) + kinode_t_size - sizeof(uint32_t) + 1);
		uint8_t *ptr = data.data();
		put32bit(&ptr, 1);  // message id
		putINode(&ptr, inode);
		put32bit(&ptr, 0);  // uid
		put32bit(&ptr, 0);  // gid
		put8bit(&ptr, WANT_READ);
		matoclserv_fuse_open(connection, data.data(), data.size());
	}

	/// Files acquired or released so far.
	size_t handledFiles() const {
		return filesystem_->releases.size() + filesystem_->acquires.size();
	}

	/// Runs open files report steps until no work is left; checks each against the budget.
	/// @return the steps that acquired or released files.
	size_t runReportSteps() {
		constexpr size_t kMaxSteps = 1000000;
		size_t steps = 0;
		for (size_t step = 0; matoclserv_test_report_work_pending(); ++step) {
			if (step == kMaxSteps) {
				ADD_FAILURE() << "open files report work never ends";
				break;
			}
			const size_t before = handledFiles();
			matoclserv_apply_reports_a_bit();
			const size_t handled = handledFiles() - before;
			EXPECT_LE(handled, kSessionReleaseBatchSize);
			if (handled != 0) { ++steps; }
		}
		return steps;
	}

	/// Files from..from+count-1.
	static std::vector<inode_t> files(inode_t from, size_t count) {
		std::vector<inode_t> result(count);
		for (size_t index = 0; index < count; ++index) {
			result[index] = from + static_cast<inode_t>(index);
		}
		return result;
	}

	ReleaseRecordingOperations *filesystem_ = nullptr;
	SessionManagerBase *manager_ = nullptr;
	std::vector<matoclserventry *> connections_;
	std::unique_ptr<IFilesystemOperations> previousFilesystem_;
	uint32_t previousSustainTime_ = 0;
};

}  // namespace

TEST_F(MatoclSessionReleaseTest, ExpiredSessionReleasesOneBatchPerLoopStep) {
	constexpr size_t kOpenFiles = 3 * kSessionReleaseBatchSize + 1;
	addExpiredSession(7, kOpenFiles);

	matocl_session_check();

	// Expiry starts the pass; its files are released by bounded continuations.
	EXPECT_LE(filesystem_->releases.size(), kSessionReleaseBatchSize);
	EXPECT_EQ(managedSessions(), 1U);
	// A session whose files are being released is gone for its client.
	EXPECT_EQ(reconnect(7), nullptr);

	matocl_session_release_a_bit();
	EXPECT_LE(filesystem_->releases.size(), kSessionReleaseBatchSize);
}

TEST_F(MatoclSessionReleaseTest, ExpiredSessionReleasesEveryFileOnceOverLoopSteps) {
	constexpr size_t kOpenFiles = 3 * kSessionReleaseBatchSize + 1;
	addExpiredSession(7, kOpenFiles);

	matocl_session_check();
	EXPECT_EQ(runReleaseSteps(), 4U);

	EXPECT_EQ(filesystem_->retirementOffsets, std::vector<size_t>{0});
	// Batching preserves the inode/session release sequence recorded by this fake backend.
	EXPECT_EQ(filesystem_->releases, releasesOf(7, kOpenFiles));
	EXPECT_EQ(managedSessions(), 0U);
}

TEST_F(MatoclSessionReleaseTest, ExpiringSessionsShareTheBatchOfALoopStep) {
	constexpr size_t kOpenFiles = kSessionReleaseBatchSize / 2 + 100;
	addExpiredSession(7, kOpenFiles);
	addExpiredSession(8, kOpenFiles);

	matocl_session_check();
	matocl_session_release_a_bit();
	EXPECT_EQ(filesystem_->releases.size(), kSessionReleaseBatchSize);
	EXPECT_EQ(reconnect(8), nullptr);

	EXPECT_EQ(runReleaseSteps(), 1U);
	EXPECT_EQ(filesystem_->releases.size(), 2 * kOpenFiles);
	EXPECT_EQ(managedSessions(), 0U);
}

TEST_F(MatoclSessionReleaseTest, DeletedSessionWithOneBatchRefusesReconnects) {
	auto *session = addConnectedSession(7, kSessionReleaseBatchSize);
	auto *connection = connect(session);

	deleteSession(7);

	// This fast fixture completes its batch before replying; deletion always blocks reconnects.
	EXPECT_EQ(filesystem_->releases, releasesOf(7, kSessionReleaseBatchSize));
	EXPECT_TRUE(session->closing);
	EXPECT_TRUE(session->openFilesSet.empty());
	disconnect(connection);
	EXPECT_EQ(reconnect(7), nullptr);
}

TEST_F(MatoclSessionReleaseTest, DeletedSessionReleasesTheRestAfterItsConnectionCloses) {
	constexpr size_t kOpenFiles = 2 * kSessionReleaseBatchSize + 5;
	auto *session = addConnectedSession(7, kOpenFiles);
	auto *connection = connect(session);

	deleteSession(7);
	EXPECT_EQ(filesystem_->releases.size(), kSessionReleaseBatchSize);
	EXPECT_TRUE(session->closing);
	EXPECT_EQ(runReleaseSteps(), 0U);

	disconnect(connection);
	EXPECT_EQ(reconnect(7), nullptr);
	EXPECT_EQ(runReleaseSteps(), 2U);
	EXPECT_EQ(filesystem_->releases, releasesOf(7, kOpenFiles));
	EXPECT_EQ(managedSessions(), 0U);
}

TEST_F(MatoclSessionReleaseTest, DeletedSessionClosesEveryConnectionAndFinishesCleanup) {
	constexpr size_t kOpenFiles = 2 * kSessionReleaseBatchSize + 5;
	auto *session = addConnectedSession(7, kOpenFiles);
	auto *first = connect(session);
	++session->connections;
	auto *second = connect(session);

	deleteSession(7);
	EXPECT_TRUE(matoclserv_test_connection_is_killed(first));
	EXPECT_TRUE(matoclserv_test_connection_is_killed(second));
	EXPECT_EQ(filesystem_->releases.size(), kSessionReleaseBatchSize);
	disconnectKilled();
	EXPECT_EQ(runReleaseSteps(), 2U);
	EXPECT_EQ(filesystem_->releases, releasesOf(7, kOpenFiles));
	EXPECT_EQ(managedSessions(), 0U);
}

TEST_F(MatoclSessionReleaseTest, RestartRefusesPartiallyReleasedSessionAndResumesCleanup) {
	TemporaryDirectory temporary("/tmp", "session-release-restart");
	const auto previous = std::filesystem::current_path();
	struct RestoreDirectory {
		std::filesystem::path path;
		~RestoreDirectory() { std::filesystem::current_path(path); }
	} restore{previous};
	std::filesystem::current_path(temporary.name());
	useFileManager();
	constexpr size_t kOpenFiles = 2 * kSessionReleaseBatchSize + 5;
	auto *session = addExpiredSession(7, kOpenFiles);
	matocl_session_check();
	matocl_session_release_a_bit();
	const auto remaining = session->openFilesSet;
	ASSERT_EQ(remaining.size(), kOpenFiles - kSessionReleaseBatchSize);

	// Retirement was written before the first batch, without another storeSessions() call.
	auto *restarted = useFileManager();
	ASSERT_EQ(restarted->loadSessions(), 1);
	for (inode_t inode : remaining) { restarted->addOpenFile(7, inode); }
	EXPECT_EQ(reconnect(7), nullptr);
	matocl_session_check();
	EXPECT_EQ(runReleaseSteps(), 2U);
	EXPECT_EQ(filesystem_->releases, releasesOf(7, kOpenFiles));
	EXPECT_EQ(managedSessions(), 0U);
}

TEST_F(MatoclSessionReleaseTest, RetirementWriteFailureDefersEveryFileRelease) {
	TemporaryDirectory temporary("/tmp", "session-release-store-failure");
	const auto previous = std::filesystem::current_path();
	struct RestoreDirectory {
		std::filesystem::path path;
		~RestoreDirectory() { std::filesystem::current_path(path); }
	} restore{previous};
	std::filesystem::current_path(temporary.name());
	useFileManager();
	addExpiredSession(7, 10);
	std::filesystem::create_directory(kSessionsTmpFilename);
	matocl_session_check();
	EXPECT_EQ(runReleaseSteps(), 0U);
	EXPECT_TRUE(filesystem_->releases.empty());
	std::filesystem::remove(kSessionsTmpFilename);
	matocl_session_check();
	EXPECT_EQ(runReleaseSteps(), 1U);
	EXPECT_EQ(filesystem_->releases, releasesOf(7, 10));
}

TEST_F(MatoclSessionReleaseTest, TransactionalSessionsShareTheBudgetAndReleaseEveryFile) {
	useTransactions();
	constexpr size_t kOpenFiles = 2 * kSessionReleaseBatchSize + 5;
	addExpiredSession(7, kOpenFiles);
	addExpiredSession(8, kOpenFiles);
	matocl_session_check();
	EXPECT_TRUE(filesystem_->releases.empty());
	EXPECT_EQ(runReleaseSteps(), 5U);
	EXPECT_TRUE(filesystem_->retirementOffsets.empty());
	EXPECT_EQ(filesystem_->releases.size(), 2 * kOpenFiles);
	EXPECT_EQ(managedSessions(), 0U);
}

TEST_F(MatoclSessionReleaseTest, ExpensiveReleasesShareTheDeadlineAndResumeAtTheNextInode) {
	auto *transactional = useTransactions();
	transactional->releaseDelay = std::chrono::milliseconds(60);
	addExpiredSession(7, 2);
	addExpiredSession(8, 1);
	matocl_session_check();
	matocl_session_release_a_bit();
	EXPECT_EQ(filesystem_->releases.size(), 1U);
	EXPECT_EQ(managedSessions(), 2U);
	EXPECT_EQ(runReleaseSteps(), 2U);
	EXPECT_EQ(filesystem_->releases,
	          (std::vector<std::pair<inode_t, uint32_t>>{{2, 7}, {3, 7}, {2, 8}}));
	EXPECT_EQ(managedSessions(), 0U);
}

TEST_F(MatoclSessionReleaseTest, FailedTransactionalBatchKeepsFilesForTheNextPass) {
	auto *transactional = useTransactions();
	auto *session = addExpiredSession(7, 2 * kSessionReleaseBatchSize + 5);
	const auto openFiles = session->openFilesSet;
	matocl_session_check();
	transactional->failNextCommit = true;
	matocl_session_release_a_bit();
	EXPECT_EQ(session->openFilesSet, openFiles);
	EXPECT_EQ(runReleaseSteps(), 0U);
	matocl_session_check();
	EXPECT_EQ(runReleaseSteps(), 3U);
	EXPECT_EQ(managedSessions(), 0U);
}

TEST_F(MatoclSessionReleaseTest, FileWithUnreadableLocksWaitsForTheNextSessionCheck) {
	constexpr size_t kOpenFiles = 2 * kSessionReleaseBatchSize;
	auto *session = addExpiredSession(7, kOpenFiles);
	filesystem_->unreadableLocks.insert(2);

	// The pass goes on past the file, which stays open without a retry in every loop step.
	matocl_session_check();
	EXPECT_EQ(runReleaseSteps(), 2U);
	EXPECT_EQ(filesystem_->releases.size(), kOpenFiles - 1);
	EXPECT_EQ(session->openFilesSet, Session::OpenFilesSet{2});
	EXPECT_EQ(reconnect(7), nullptr);

	filesystem_->unreadableLocks.clear();
	matocl_session_check();
	EXPECT_EQ(runReleaseSteps(), 1U);
	EXPECT_EQ(filesystem_->releases.back(), std::make_pair(inode_t{2}, uint32_t{7}));
	EXPECT_EQ(managedSessions(), 0U);
}

TEST_F(MatoclSessionReleaseTest, FileWhoseReleaseIsRefusedWaitsForTheNextSessionCheck) {
	constexpr size_t kOpenFiles = 2 * kSessionReleaseBatchSize;
	auto *session = addExpiredSession(7, kOpenFiles);
	filesystem_->lockedFiles.insert(kOpenFiles + 1);

	matocl_session_check();
	EXPECT_EQ(runReleaseSteps(), 2U);
	EXPECT_EQ(filesystem_->releases.size(), kOpenFiles - 1);
	EXPECT_EQ(session->openFilesSet, Session::OpenFilesSet{kOpenFiles + 1});
	EXPECT_EQ(reconnect(7), nullptr);

	filesystem_->lockedFiles.clear();
	matocl_session_check();
	EXPECT_EQ(runReleaseSteps(), 1U);
	EXPECT_EQ(filesystem_->releases.back(), std::make_pair(inode_t{kOpenFiles + 1}, uint32_t{7}));
	EXPECT_EQ(managedSessions(), 0U);
}

TEST_F(MatoclSessionReleaseTest, ReportReleasesClosedFilesInBoundedSteps) {
	constexpr size_t kOpenFiles = 2 * kSessionReleaseBatchSize + 500;
	auto *session = addConnectedSession(7, kOpenFiles);
	auto *connection = connect(session);

	// The report handler only hands the closed files over; nothing is released in it.
	report(connection, {});
	EXPECT_TRUE(filesystem_->releases.empty());
	EXPECT_EQ(session->openFilesSet.size(), kOpenFiles);

	EXPECT_EQ(runReportSteps(), 3U);
	EXPECT_EQ(filesystem_->releases, releasesOf(7, kOpenFiles));
	EXPECT_TRUE(session->openFilesSet.empty());
	EXPECT_TRUE(session->reportReleases.empty());
}

TEST_F(MatoclSessionReleaseTest, ReportReleasesShareTheBudgetBetweenSessions) {
	constexpr size_t kOpenFiles = kSessionReleaseBatchSize;
	auto *first = addConnectedSession(7, kOpenFiles);
	auto *second = addConnectedSession(8, kOpenFiles);
	report(connect(first), {});
	report(connect(second), {});

	// One step serves both sessions, neither taking the whole budget.
	matoclserv_apply_reports_a_bit();
	EXPECT_EQ(first->openFilesSet.size(), kOpenFiles / 2);
	EXPECT_EQ(second->openFilesSet.size(), kOpenFiles / 2);

	EXPECT_EQ(runReportSteps(), 1U);
	EXPECT_TRUE(first->openFilesSet.empty());
	EXPECT_TRUE(second->openFilesSet.empty());
}

TEST_F(MatoclSessionReleaseTest, NewReportReplacesTheFilesStillToRelease) {
	constexpr size_t kOpenFiles = 2 * kSessionReleaseBatchSize;
	auto *session = addConnectedSession(7, kOpenFiles);
	auto *connection = connect(session);

	report(connection, {});
	matoclserv_apply_reports_a_bit();
	EXPECT_EQ(filesystem_->releases, releasesOf(7, kSessionReleaseBatchSize));

	// The next report lists the last file again: it stays open, the others are released.
	const inode_t lastFile = kOpenFiles + 1;
	report(connection, {lastFile});
	EXPECT_EQ(runReportSteps(), 1U);
	EXPECT_EQ(filesystem_->releases.size(), kOpenFiles - 1);
	EXPECT_EQ(session->openFilesSet, Session::OpenFilesSet{lastFile});
}

TEST_F(MatoclSessionReleaseTest, RefusedReportReleaseKeepsTheFileOpen) {
	constexpr size_t kOpenFiles = 10;
	auto *session = addConnectedSession(7, kOpenFiles);
	filesystem_->lockedFiles.insert(2);

	report(connect(session), {});
	EXPECT_EQ(runReportSteps(), 1U);
	EXPECT_EQ(filesystem_->releases.size(), kOpenFiles - 1);
	EXPECT_EQ(session->openFilesSet, Session::OpenFilesSet{2});
}

TEST_F(MatoclSessionReleaseTest, FailedReportReleaseBatchKeepsItsFilesOpen) {
	auto *transactional = useTransactions();
	constexpr size_t kOpenFiles = 10;
	auto *session = addConnectedSession(7, kOpenFiles);
	transactional->failNextCommit = true;

	report(connect(session), {});
	matoclserv_apply_reports_a_bit();
	EXPECT_EQ(session->openFilesSet.size(), kOpenFiles);
	EXPECT_TRUE(session->reportReleases.empty());
}

TEST_F(MatoclSessionReleaseTest, LastDisconnectDropsTheFilesStillToRelease) {
	constexpr size_t kOpenFiles = 2 * kSessionReleaseBatchSize;
	auto *session = addConnectedSession(7, kOpenFiles);
	auto *connection = connect(session);

	report(connection, {});
	matoclserv_apply_reports_a_bit();
	disconnect(connection);

	// The rest stays open in the session, for its next report or its teardown.
	EXPECT_EQ(runReportSteps(), 0U);
	EXPECT_EQ(session->openFilesSet.size(), kOpenFiles - kSessionReleaseBatchSize);
	EXPECT_TRUE(session->reportReleases.empty());
}

TEST_F(MatoclSessionReleaseTest, ReportAcquiresNewFilesInBoundedSteps) {
	// A fresh session for a mount holding many files, as after its old session expired.
	constexpr size_t kReported = 2 * kSessionReleaseBatchSize + 500;
	auto *session = addConnectedSession(7, 0);
	const auto reported = files(2, kReported);

	// The report handler only hands the files over; nothing is acquired in it.
	report(connect(session), reported);
	EXPECT_TRUE(filesystem_->acquires.empty());

	EXPECT_EQ(runReportSteps(), 3U);
	EXPECT_EQ(filesystem_->acquires, releasesOf(7, kReported));
	EXPECT_EQ(session->openFilesSet, Session::OpenFilesSet(reported.begin(), reported.end()));
	EXPECT_TRUE(filesystem_->releases.empty());
}

TEST_F(MatoclSessionReleaseTest, ReportAcquiresBeforeReleasing) {
	constexpr size_t kOpenFiles = 10;
	auto *session = addConnectedSession(7, kOpenFiles);

	// Files 2..11 are closed, files 100..109 are new.
	report(connect(session), files(100, kOpenFiles));
	EXPECT_EQ(runReportSteps(), 1U);
	EXPECT_EQ(filesystem_->acquires.size(), kOpenFiles);
	EXPECT_EQ(filesystem_->releases, releasesOf(7, kOpenFiles));
	EXPECT_FALSE(filesystem_->acquiredAfterRelease);
}

TEST_F(MatoclSessionReleaseTest, NewReportReplacesTheFilesStillToAcquire) {
	constexpr size_t kReported = 2 * kSessionReleaseBatchSize;
	auto *session = addConnectedSession(7, 0);
	auto *connection = connect(session);

	report(connection, files(2, kReported));
	matoclserv_apply_reports_a_bit();
	EXPECT_EQ(filesystem_->acquires.size(), kSessionReleaseBatchSize);

	// The mount closed all but the first ten: the rest is never acquired, and the files acquired
	// meanwhile are released again.
	report(connection, files(2, 10));
	runReportSteps();
	EXPECT_EQ(filesystem_->acquires.size(), kSessionReleaseBatchSize);
	EXPECT_EQ(filesystem_->releases.size(), kSessionReleaseBatchSize - 10);
	const auto kept = files(2, 10);
	EXPECT_EQ(session->openFilesSet, Session::OpenFilesSet(kept.begin(), kept.end()));
}

TEST_F(MatoclSessionReleaseTest, LargeReportNeverExceedsTheStepBudget) {
	// The size of the largest session seen in the field (LS-1315), reported by a fresh session.
	constexpr size_t kReported = 2600000;
	auto *session = addConnectedSession(7, 0);
	report(connect(session), files(2, kReported));
	EXPECT_TRUE(filesystem_->acquires.empty());

	// More steps only if a slow machine reaches the step deadline first.
	EXPECT_GE(runReportSteps(), kReported / kSessionReleaseBatchSize);
	EXPECT_EQ(filesystem_->acquires.size(), kReported);
	EXPECT_EQ(session->openFilesSet.size(), kReported);
}

TEST_F(MatoclSessionReleaseTest, LargeReportIsComparedOverSteps) {
	// Files 2..60001 are open; the report closed the first 100 and lists 50 new ones.
	constexpr size_t kOpenFiles = 3 * kReportCompareBatchSize;
	auto *session = addConnectedSession(7, kOpenFiles);
	const auto reported = files(102, kOpenFiles - 100 + 50);
	report(connect(session), reported);

	// Each step compares one batch at most, and nothing is acquired or released before the end.
	size_t steps = 0;
	for (; session->reportComparison.active(); ++steps) {
		ASSERT_LT(steps, kOpenFiles);
		EXPECT_EQ(handledFiles(), 0U);
		matoclserv_apply_reports_a_bit();
	}
	EXPECT_GE(steps, kOpenFiles / kReportCompareBatchSize);

	runReportSteps();
	EXPECT_EQ(filesystem_->acquires.size(), 50U);
	EXPECT_EQ(filesystem_->releases, releasesOf(7, 100));
	EXPECT_EQ(session->openFilesSet, Session::OpenFilesSet(reported.begin(), reported.end()));
}

TEST_F(MatoclSessionReleaseTest, FilesOpenedDuringTheComparisonStayOpen) {
	constexpr size_t kOpenFiles = 3 * kReportCompareBatchSize;
	constexpr inode_t kReopened = 50000;
	constexpr inode_t kNew = 1000000;
	matoclserv_test_set_open_files_limit(2);
	auto *session = addConnectedSession(7, kOpenFiles);
	report(connect(session), {});
	matoclserv_apply_reports_a_bit();
	ASSERT_TRUE(session->reportComparison.active());

	// The mount closed every file, so two may be opened: one it had before and a new one.
	for (inode_t inode : {kReopened, kNew}) {
		ASSERT_EQ(matoclserv_admit_open_file(session, inode), SAUNAFS_STATUS_OK);
		session->openFilesSet.insert(inode);
		session->reportComparison.noteOpened(inode);
	}
	EXPECT_EQ(matoclserv_admit_open_file(session, kReopened), SAUNAFS_STATUS_OK);
	EXPECT_EQ(matoclserv_admit_open_file(session, 3), SAUNAFS_ERROR_OUTOFMEMORY);

	// The report does not list them, yet they are not released.
	runReportSteps();
	EXPECT_EQ(filesystem_->releases.size(), kOpenFiles - 1);
	EXPECT_EQ(session->openFilesSet, (Session::OpenFilesSet{kReopened, kNew}));
	EXPECT_EQ(matoclserv_admit_open_file(session, 3), SAUNAFS_ERROR_OUTOFMEMORY);
}

TEST_F(MatoclSessionReleaseTest, CreateTakingTheLastPlaceCanBeRunAgain) {
	constexpr size_t kOpenFiles = 3 * kReportCompareBatchSize;
	auto *transactional = useTransactions();
	matoclserv_test_set_open_files_limit(1);
	auto *session = addConnectedSession(7, kOpenFiles);
	auto *connection = connect(session);
	report(connection, {});
	matoclserv_apply_reports_a_bit();
	ASSERT_TRUE(session->reportComparison.active());

	// The mount closed every file, so one may be created. Its first commit meets a conflict, so the
	// create runs again, and must not count the file of the failed attempt.
	transactional->failNextCommit = true;
	create(connection);
	for (size_t step = 0; step < 4; ++step) { matoclserv_test_poll_batch(); }
	ASSERT_TRUE(session->reportComparison.active());
	EXPECT_EQ(transactional->lastCreated, 2000002U);
	EXPECT_TRUE(session->openFilesSet.contains(2000002));
	EXPECT_EQ(session->reportComparison.openFiles(), 1U);

	// Now the place is taken, and the report releases the other files only.
	EXPECT_EQ(matoclserv_admit_open_file(session, 0), SAUNAFS_ERROR_OUTOFMEMORY);
	runReportSteps();
	EXPECT_EQ(session->openFilesSet, Session::OpenFilesSet{2000002});
}

TEST_F(MatoclSessionReleaseTest, ReportKeepsFilesWhoseOpenIsNotCommittedYet) {
	useTransactions();
	// Once with the closed files already listed for release, once while the report is compared.
	for (size_t openFiles : {size_t{10}, 3 * kReportCompareBatchSize}) {
		SCOPED_TRACE(openFiles);
		auto *session = addConnectedSession(openFiles, openFiles);
		auto *connection = connect(session);
		report(connection, {});
		ASSERT_EQ(session->reportComparison.active(), openFiles > kReportCompareBatchSize);

		// The mount opens a file again that the report closed. The report's work is done before the
		// open commits: releasing the file then would leave the mount with a file it does not hold.
		open(connection, 5);
		runReportSteps();
		EXPECT_EQ(session->openFilesSet, Session::OpenFilesSet{5});
		for (size_t step = 0; step < 3; ++step) { matoclserv_test_poll_batch(); }
		EXPECT_EQ(session->openFilesSet, Session::OpenFilesSet{5});
	}
}

TEST_F(MatoclSessionReleaseTest, UnsortedReportsAreOnlyAcceptedWhenShort) {
	// As many files as the general packet limit lets through: sorting them takes little time.
	constexpr size_t kLongest = 1000000 / kinode_t_size;
	auto *session = addConnectedSession(7, 0);
	auto *connection = connect(session);
	auto reported = files(2, kLongest - 1);
	reported.push_back(2);
	std::mt19937 random(1);
	std::ranges::shuffle(reported, random);
	report(connection, reported);
	runReportSteps();
	EXPECT_FALSE(matoclserv_test_connection_is_killed(connection));
	EXPECT_EQ(session->openFilesSet.size(), kLongest - 1);

	// One more is refused, and changes nothing.
	reported.push_back(1000000);
	report(connection, reported);
	EXPECT_TRUE(matoclserv_test_connection_is_killed(connection));
	EXPECT_FALSE(session->hasReportWork());
	EXPECT_EQ(session->openFilesSet.size(), kLongest - 1);

	// In order, it is accepted.
	auto *reconnected = connect(session);
	report(reconnected, files(2, kLongest + 1));
	runReportSteps();
	EXPECT_FALSE(matoclserv_test_connection_is_killed(reconnected));
	EXPECT_EQ(session->openFilesSet.size(), kLongest + 1);
}

TEST_F(MatoclSessionReleaseTest, ComparisonsDoNotTakeTheBudgetOfOtherSessions) {
	auto *comparing = addConnectedSession(7, 3 * kReportCompareBatchSize);
	auto *applying = addConnectedSession(8, kSessionReleaseBatchSize);
	report(connect(comparing), {});
	report(connect(applying), {});
	ASSERT_TRUE(comparing->reportComparison.active());

	// One step releases a whole batch of the one session while comparing the other's report.
	matoclserv_apply_reports_a_bit();
	EXPECT_EQ(filesystem_->releases, releasesOf(8, kSessionReleaseBatchSize));
	runReportSteps();
	EXPECT_TRUE(comparing->openFilesSet.empty());
}

TEST_F(MatoclSessionReleaseTest, ReportsDuringTheComparisonDoNotRestartIt) {
	constexpr size_t kOpenFiles = 3 * kReportCompareBatchSize;
	auto *session = addConnectedSession(7, kOpenFiles);
	auto *connection = connect(session);

	// A report before every step: the first one is still compared to the end.
	const auto kept = files(2, 10);
	report(connection, kept);
	for (size_t step = 0; session->reportComparison.active(); ++step) {
		ASSERT_LT(step, kOpenFiles);
		report(connection, files(2, 5));
		matoclserv_apply_reports_a_bit();
	}
	runReportSteps();
	EXPECT_EQ(session->openFilesSet, Session::OpenFilesSet(kept.begin(), kept.end()));

	// The next report applies as usual.
	report(connection, files(2, 5));
	runReportSteps();
	EXPECT_EQ(session->openFilesSet.size(), 5U);
}

TEST_F(MatoclSessionReleaseTest, LastDisconnectDropsTheComparison) {
	constexpr size_t kOpenFiles = 3 * kReportCompareBatchSize;
	auto *session = addConnectedSession(7, kOpenFiles);
	auto *connection = connect(session);
	report(connection, {});
	matoclserv_apply_reports_a_bit();
	ASSERT_TRUE(session->reportComparison.active());
	disconnect(connection);

	EXPECT_FALSE(session->hasReportWork());
	EXPECT_EQ(runReportSteps(), 0U);
	EXPECT_EQ(session->openFilesSet.size(), kOpenFiles);
}

TEST_F(MatoclSessionReleaseTest, SlowReportDoesNotHoldUpOtherSessions) {
	constexpr size_t kReported = 5;
	// Whichever of the two the master lists first, the other one gets its turn.
	for (uint32_t slow : {7U, 8U}) {
		SCOPED_TRACE(slow);
		const uint32_t quick = slow == 7 ? 8 : 7;
		std::map<uint32_t, Session *> sessions;
		for (uint32_t sessionId : {7U, 8U}) {
			sessions[sessionId] = addConnectedSession(sessionId, 0);
			report(connect(sessions[sessionId]), files(2, kReported));
		}
		filesystem_->slowAcquireSessions = {slow};

		// Each acquire of the slow session uses up a whole step.
		matoclserv_apply_reports_a_bit();
		matoclserv_apply_reports_a_bit();
		EXPECT_EQ(sessions[quick]->openFilesSet.size(), kReported);
		EXPECT_GT(sessions[slow]->openFilesSet.size(), 0U);
		EXPECT_LT(sessions[slow]->openFilesSet.size(), kReported);

		runReportSteps();
		EXPECT_EQ(sessions[slow]->openFilesSet.size(), kReported);
		for (auto *connection : std::vector(connections_)) { disconnect(connection); }
		useManagerWithoutSessions();
	}
}

TEST_F(MatoclSessionReleaseTest, SlowReportsTakeTurnsAcrossSteps) {
	std::vector<Session *> sessions;
	for (uint32_t sessionId : {7U, 8U, 9U}) {
		sessions.push_back(addConnectedSession(sessionId, 0));
		report(connect(sessions.back()), files(2, 5));
		filesystem_->slowAcquireSessions.insert(sessionId);
	}

	for (size_t turn = 1; turn <= 2; ++turn) {
		for (size_t step = 0; step < sessions.size(); ++step) { matoclserv_apply_reports_a_bit(); }
		for (const auto *session : sessions) { EXPECT_EQ(session->openFilesSet.size(), turn); }
	}

	// The session served last goes away: the others still take turns.
	matoclserv_apply_reports_a_bit();
	const uint32_t last = filesystem_->acquires.back().second;
	disconnect(connections_[last - 7]);
	matoclserv_apply_reports_a_bit();
	matoclserv_apply_reports_a_bit();
	for (const auto *session : sessions) { EXPECT_EQ(session->openFilesSet.size(), 3U); }
}

TEST_F(MatoclSessionReleaseTest, FailedReportStepIsContinuedWithoutANewReport) {
	constexpr size_t kReported = 5;
	auto *failing = addConnectedSession(7, 0);
	auto *other = addConnectedSession(8, 0);
	report(connect(other), files(2, kReported));
	report(connect(failing), files(2, kReported));
	filesystem_->failingAcquireSessions = {7};

	// The event loop catches the error. The work stays pending, also that of the other session,
	// which gets its turn although the store keeps failing for the first one.
	for (size_t step = 0; step < 2; ++step) {
		try {
			matoclserv_apply_reports_a_bit();
		} catch (const kv::RetryableTransactionError &) {}
		EXPECT_TRUE(matoclserv_test_report_work_pending());
	}
	EXPECT_EQ(other->openFilesSet.size(), kReported);
	EXPECT_TRUE(failing->openFilesSet.empty());

	// Once the store works again the rest follows. Only the files being acquired when it failed
	// wait for the next report, like those of a failed commit.
	filesystem_->failingAcquireSessions.clear();
	runReportSteps();
	EXPECT_GE(failing->openFilesSet.size(), kReported - 2);
	EXPECT_FALSE(matoclserv_test_report_work_pending());
}

TEST_F(MatoclSessionReleaseTest, SessionCleanupAndReportsShareOneStepBudget) {
	addExpiredSession(7, kSessionReleaseBatchSize);
	auto *reporting = addConnectedSession(8, 0);
	matocl_session_check();
	report(connect(reporting), files(2, kSessionReleaseBatchSize));

	// One step serves both, within one budget.
	matoclserv_open_files_work_a_bit();
	EXPECT_GT(filesystem_->releases.size(), 0U);
	EXPECT_GT(filesystem_->acquires.size(), 0U);
	EXPECT_LE(handledFiles(), kSessionReleaseBatchSize);
}

TEST_F(MatoclSessionReleaseTest, SlowCleanupDoesNotHoldUpReports) {
	// Each release of the expired session uses up a whole step.
	filesystem_->releaseDelay = std::chrono::milliseconds(60);
	auto *expired = addExpiredSession(7, 5);
	auto *reporting = addConnectedSession(8, 0);
	matocl_session_check();
	report(connect(reporting), files(2, 10));

	matoclserv_open_files_work_a_bit();
	matoclserv_open_files_work_a_bit();
	EXPECT_EQ(reporting->openFilesSet.size(), 10U);
	EXPECT_LT(expired->openFilesSet.size(), 5U);
}

TEST_F(MatoclSessionReleaseTest, SlowReportsDoNotHoldUpCleanup) {
	addExpiredSession(7, 10);
	auto *reporting = addConnectedSession(8, 0);
	filesystem_->slowAcquireSessions = {8};
	matocl_session_check();
	report(connect(reporting), files(2, 5));

	matoclserv_open_files_work_a_bit();
	matoclserv_open_files_work_a_bit();
	EXPECT_EQ(filesystem_->releases, releasesOf(7, 10));
	EXPECT_GT(reporting->openFilesSet.size(), 0U);
	EXPECT_LT(reporting->openFilesSet.size(), 5U);
}

TEST_F(MatoclSessionReleaseTest, FailingCleanupDoesNotHoldUpReports) {
	addExpiredSession(7, 5);
	auto *reporting = addConnectedSession(8, 0);
	filesystem_->failingReleases = true;
	matocl_session_check();
	report(connect(reporting), files(2, 10));

	for (size_t step = 0; step < 2; ++step) {
		EXPECT_THROW(matoclserv_open_files_work_a_bit(), kv::RetryableTransactionError);
	}
	EXPECT_EQ(reporting->openFilesSet.size(), 10U);
	EXPECT_TRUE(filesystem_->releases.empty());

	filesystem_->failingReleases = false;
	runReleaseSteps();
	EXPECT_EQ(filesystem_->releases, releasesOf(7, 5));
}

TEST_F(MatoclSessionReleaseTest, LimitRefusesNewFilesWithOutOfMemory) {
	matoclserv_test_set_open_files_limit(3);
	auto *session = addConnectedSession(7, 3);
	EXPECT_EQ(matoclserv_admit_open_file(session, 0), SAUNAFS_ERROR_OUTOFMEMORY);
	EXPECT_EQ(matoclserv_admit_open_file(session, 100), SAUNAFS_ERROR_OUTOFMEMORY);
	// A file it holds already adds nothing.
	EXPECT_EQ(matoclserv_admit_open_file(session, 2), SAUNAFS_STATUS_OK);

	matoclserv_test_set_open_files_limit(0);
	EXPECT_EQ(matoclserv_admit_open_file(session, 0), SAUNAFS_STATUS_OK);
}

TEST_F(MatoclSessionReleaseTest, LoweringTheLimitKeepsOpenFiles) {
	auto *session = addConnectedSession(7, 5);
	auto *connection = connect(session);
	matoclserv_test_set_open_files_limit(3);

	// The session keeps its five files and may open them again, but no other.
	report(connection, files(2, 5));
	runReportSteps();
	EXPECT_EQ(session->openFilesSet.size(), 5U);
	EXPECT_EQ(matoclserv_admit_open_file(session, 2), SAUNAFS_STATUS_OK);
	EXPECT_EQ(matoclserv_admit_open_file(session, 100), SAUNAFS_ERROR_OUTOFMEMORY);

	// Only below the new limit may it open others.
	report(connection, files(2, 3));
	runReportSteps();
	EXPECT_EQ(matoclserv_admit_open_file(session, 100), SAUNAFS_ERROR_OUTOFMEMORY);
	report(connection, files(2, 2));
	runReportSteps();
	EXPECT_EQ(matoclserv_admit_open_file(session, 100), SAUNAFS_STATUS_OK);
}

TEST_F(MatoclSessionReleaseTest, LimitCountsFilesStillToAcquire) {
	matoclserv_test_set_open_files_limit(5);
	auto *session = addConnectedSession(7, 0);
	report(connect(session), files(100, 5));

	// The mount holds five files, though none is acquired yet.
	EXPECT_EQ(matoclserv_admit_open_file(session, 0), SAUNAFS_ERROR_OUTOFMEMORY);
	EXPECT_EQ(matoclserv_admit_open_file(session, 100), SAUNAFS_STATUS_OK);
}

TEST_F(MatoclSessionReleaseTest, ReopeningAFileTheReportClosedCountsAsNew) {
	matoclserv_test_set_open_files_limit(1);
	auto *session = addConnectedSession(7, 1);
	report(connect(session), {});

	// File 2 is closed but not released yet; another file takes the only place.
	ASSERT_EQ(matoclserv_admit_open_file(session, 50), SAUNAFS_STATUS_OK);
	session->openFilesSet.insert(50);
	EXPECT_EQ(matoclserv_admit_open_file(session, 2), SAUNAFS_ERROR_OUTOFMEMORY);
}

TEST_F(MatoclSessionReleaseTest, ReportPacketLimitIgnoresTheSessionLimit) {
	const uint32_t expected = 16U * 1024U * 1024U * static_cast<uint32_t>(kinode_t_size);
	matoclserv_test_set_open_files_limit(1);
	EXPECT_EQ(matoclserv_reserved_inodes_packet_limit(), expected);
	matoclserv_test_set_open_files_limit(8U * 1024U * 1024U);
	EXPECT_EQ(matoclserv_reserved_inodes_packet_limit(), expected);
}

TEST(ReportedInodesTest, DroppedInodesAreSkipped) {
	constexpr size_t kCount = 200000;
	std::vector<inode_t> inodes(kCount);
	for (size_t index = 0; index < kCount; ++index) { inodes[index] = 2 * index + 2; }
	ReportedInodes pending;
	for (inode_t inode : inodes) { pending.append(inode); }

	// Dropping is a lookup, not an erase, so dropping half of a long list stays cheap.
	for (size_t index = 0; index < kCount; index += 2) { EXPECT_TRUE(pending.drop(inodes[index])); }
	EXPECT_FALSE(pending.drop(inodes[0]));
	EXPECT_FALSE(pending.contains(3));
	EXPECT_EQ(pending.remaining(), kCount / 2);

	for (size_t index = 1; index < kCount; index += 2) { ASSERT_EQ(pending.take(), inodes[index]); }
	EXPECT_TRUE(pending.empty());
}

TEST(ReportComparisonTest, FindsTheDifferencesWithinTheBudget) {
	// Multiples of 2 are held, multiples of 3 reported.
	constexpr inode_t kEnd = 30000;
	constexpr size_t kBudget = 700;
	constexpr auto kNoDeadline = std::chrono::steady_clock::time_point::max();
	std::set<inode_t> held;
	std::vector<inode_t> reported;
	std::vector<inode_t> toAcquire;
	std::vector<inode_t> toRelease;
	for (inode_t inode = 1; inode < kEnd; ++inode) {
		if (inode % 2 == 0) { held.insert(inode); }
		if (inode % 3 == 0) { reported.push_back(inode); }
		if (inode % 2 != 0 && inode % 3 == 0) { toAcquire.push_back(inode); }
		if (inode % 2 == 0 && inode % 3 != 0) { toRelease.push_back(inode); }
	}

	ReportComparison comparison;
	comparison.start(reported);
	EXPECT_EQ(comparison.openFiles(), reported.size());
	size_t compared = 0;
	for (bool done = false; !done;) {
		size_t budget = kBudget;
		done = comparison.advance(held, budget, kNoDeadline);
		ASSERT_TRUE(done || budget == 0);
		compared += kBudget - budget;
	}
	EXPECT_EQ(compared, held.size() + toAcquire.size());

	ReportedInodes acquires;
	ReportedInodes releases;
	comparison.finish(acquires, releases);
	EXPECT_FALSE(comparison.active());
	ASSERT_EQ(acquires.remaining(), toAcquire.size());
	for (inode_t inode : toAcquire) { ASSERT_EQ(acquires.take(), inode); }
	ASSERT_EQ(releases.remaining(), toRelease.size());
	for (inode_t inode : toRelease) { ASSERT_EQ(releases.take(), inode); }
}

TEST(ReportComparisonTest, AdvancesPastTheDeadline) {
	std::set<inode_t> held;
	for (inode_t inode = 1; inode <= 5000; ++inode) { held.insert(inode); }
	ReportComparison comparison;
	comparison.start({});
	size_t budget = held.size();
	EXPECT_FALSE(comparison.advance(held, budget, std::chrono::steady_clock::time_point::min()));
	EXPECT_GT(budget, 0U);
	EXPECT_LT(budget, held.size());
}

TEST(ReportComparisonTest, FileWhoseOpenFailedIsStillAcquired) {
	const std::set<inode_t> held{1, 3};
	ReportComparison comparison;
	comparison.start({2, 3, 4});
	// The mount held file 2 already; opening it once more failed. File 1 it does not hold.
	comparison.noteOpened(2);
	comparison.noteOpened(1);
	size_t budget = 10;
	ASSERT_TRUE(comparison.advance(held, budget, std::chrono::steady_clock::time_point::max()));

	ReportedInodes acquires;
	ReportedInodes releases;
	comparison.finish(acquires, releases);
	EXPECT_EQ(acquires.remaining(), 2U);
	EXPECT_TRUE(acquires.contains(2));
	EXPECT_TRUE(acquires.contains(4));
	EXPECT_TRUE(releases.empty());
}

TEST(ReportComparisonTest, FilesOpenedDuringTheComparisonNeedNoFinalPass) {
	// Files 1..1000 are held; the mount closed all but the even ones and reports 2001..2010, too.
	constexpr auto kNoDeadline = std::chrono::steady_clock::time_point::max();
	std::set<inode_t> held;
	std::vector<inode_t> reported;
	for (inode_t inode = 1; inode <= 1000; ++inode) {
		held.insert(inode);
		if (inode % 2 == 0) { reported.push_back(inode); }
	}
	for (inode_t inode = 2001; inode <= 2010; ++inode) { reported.push_back(inode); }
	ReportComparison comparison;
	comparison.start(reported);
	size_t budget = 500;
	ASSERT_FALSE(comparison.advance(held, budget, kNoDeadline));

	// Reopened: one file already listed for release, one still to be compared. Opened: a new one.
	for (inode_t inode : {101U, 901U, 5000U}) {
		comparison.noteOpened(inode);
		comparison.noteOpened(inode);
		held.insert(inode);
		comparison.noteHeld(inode);
		EXPECT_TRUE(comparison.contains(inode));
	}
	EXPECT_EQ(comparison.openFiles(), reported.size() + 3);
	// Two reported files are opened, but only the first of them successfully.
	comparison.noteOpened(2001);
	held.insert(2001);
	comparison.noteHeld(2001);
	comparison.noteOpened(2002);
	EXPECT_EQ(comparison.openFiles(), reported.size() + 3);

	budget = 1000;
	ASSERT_TRUE(comparison.advance(held, budget, kNoDeadline));
	// Opened once all is compared, before the result is taken: also left out of it.
	comparison.noteOpened(103);
	comparison.noteOpened(2003);
	comparison.noteHeld(2003);

	ReportedInodes acquires;
	ReportedInodes releases;
	comparison.finish(acquires, releases);
	EXPECT_FALSE(comparison.active());
	EXPECT_EQ(comparison.openFiles(), 0U);
	EXPECT_EQ(acquires.remaining(), 8U);
	for (inode_t inode : {2001U, 2003U}) { EXPECT_FALSE(acquires.contains(inode)); }
	EXPECT_TRUE(acquires.contains(2002));
	EXPECT_EQ(releases.remaining(), 500U - 3);
	for (inode_t inode : {101U, 103U, 901U, 5000U}) { EXPECT_FALSE(releases.contains(inode)); }
	EXPECT_TRUE(releases.contains(105));
}

TEST(ReportComparisonTest, FilesOpenedOrReleasedBetweenStepsKeepTheResultRight) {
	// Random files are opened and released, before and after the position the comparison reached.
	constexpr inode_t kFiles = 3000;
	constexpr auto kNoDeadline = std::chrono::steady_clock::time_point::max();
	for (unsigned seed = 0; seed < 200; ++seed) {
		SCOPED_TRACE(seed);
		std::mt19937 random(seed);
		const auto randomFile = [&random] { return static_cast<inode_t>(1 + random() % kFiles); };
		std::set<inode_t> held;
		std::set<inode_t> reportedSet;
		for (inode_t count = 0; count < kFiles / 2; ++count) {
			held.insert(randomFile());
			reportedSet.insert(randomFile());
		}
		std::set<inode_t> opened;
		std::set<inode_t> released;
		ReportComparison comparison;
		comparison.start({reportedSet.begin(), reportedSet.end()});
		for (size_t budget = 100; !comparison.advance(held, budget, kNoDeadline); budget = 100) {
			for (int change = 0; change < 5; ++change) {
				const inode_t openedFile = randomFile();
				comparison.noteOpened(openedFile);
				held.insert(openedFile);
				comparison.noteHeld(openedFile);
				opened.insert(openedFile);
				// Release the file the comparison continues at now and then, too.
				const auto next = held.lower_bound(randomFile());
				if (next != held.end() && !opened.contains(*next)) {
					released.insert(*next);
					held.erase(next);
				}
			}
		}
		ReportedInodes acquires;
		ReportedInodes releases;
		comparison.finish(acquires, releases);
		for (inode_t inode = 1; inode <= kFiles; ++inode) {
			if (opened.contains(inode)) {
				// Held by an open since the report: nothing to do.
				ASSERT_FALSE(acquires.contains(inode)) << inode;
				ASSERT_FALSE(releases.contains(inode)) << inode;
			} else if (!released.contains(inode)) {
				ASSERT_EQ(acquires.contains(inode),
				          reportedSet.contains(inode) && !held.contains(inode)) << inode;
				ASSERT_EQ(releases.contains(inode),
				          held.contains(inode) && !reportedSet.contains(inode)) << inode;
			}
		}
	}
}
