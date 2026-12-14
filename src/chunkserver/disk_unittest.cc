#include <csignal>
#include <filesystem>
#include <fstream>
#include <future>

#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "chunkserver-common/cmr_chunk.h"
#include "chunkserver-common/cmr_disk.h"
#include "chunkserver-common/default_disk_manager.h"
#include "chunkserver-common/global_shared_resources.h"
#include "chunkserver-common/hdd_utils.h"
#include "common/exceptions.h"
#include "common/slice_traits.h"
#include "config/cfg.h"
#include "errors/leil_error_codes.h"
#include "unittests/TemporaryDirectory.h"

namespace {

// Fails with SAUNAFS_ERROR_IO and EIO on every call before succeedOnAttempt,
// then succeeds; the chunk pointer is never dereferenced.
class FlakyAttributesDisk : public CmrDisk {
public:
	using CmrDisk::CmrDisk;

	int updateChunkAttributes(IChunk * /*chunk*/, bool /*isFromScan*/) override {
		++callCount;
		if (callCount < succeedOnAttempt) {
			errno = EIO;
			return SAUNAFS_ERROR_IO;
		}
		return SAUNAFS_STATUS_OK;
	}

	int unlinkChunk(IChunk * /*chunk*/) override {
		++unlinkCount;
		return SAUNAFS_STATUS_OK;
	}

	int callCount = 0;
	int succeedOnAttempt = 1;
	int unlinkCount = 0;
};

// True if another process could lock the file at path.
bool isLockFree(const std::string &path) {
	const pid_t child = fork();
	if (child == 0) {
		const int fd = ::open(path.c_str(), O_RDWR);
		_exit(fd >= 0 && ::lockf(fd, F_TEST, 0) == 0 ? 0 : 1);
	}
	int status = 0;
	waitpid(child, &status, 0);
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

}  // namespace

TEST(DiskTests, ParseSingleHddLine) {
	const std::string hddCfgLine {"/mnt/hdd_22/"};
	const disk::Configuration diskConfig(hddCfgLine);

	ASSERT_TRUE(diskConfig.isValid);
	ASSERT_FALSE(diskConfig.isComment);
	ASSERT_FALSE(diskConfig.isEmpty);
	ASSERT_FALSE(diskConfig.isZoned);

	const CmrDisk disk(diskConfig);

	ASSERT_EQ(disk.metaPath(), hddCfgLine);
	ASSERT_EQ(disk.metaPath(), disk.dataPath());
}

TEST(DiskTests, ParseCompoundHddLine) {
	const std::string hddCfgLine {"/mnt/hdd_35/meta | /mnt/hdd_35/data"};
	const disk::Configuration diskConfig(hddCfgLine);

	ASSERT_TRUE(diskConfig.isValid);
	ASSERT_FALSE(diskConfig.isComment);
	ASSERT_FALSE(diskConfig.isEmpty);
	ASSERT_FALSE(diskConfig.isZoned);

	const CmrDisk disk(diskConfig);

	ASSERT_EQ(disk.metaPath(), "/mnt/hdd_35/meta/");
	ASSERT_EQ(disk.dataPath(), "/mnt/hdd_35/data/");
}

TEST(DiskTests, ParseCommentedHddLine) {
	const disk::Configuration diskConfig("#/mnt/hdd_35/meta");

	ASSERT_FALSE(diskConfig.isValid);
	ASSERT_TRUE(diskConfig.isComment);
}

TEST(DiskTests, ParseEmptyHddLine) {
	const disk::Configuration diskConfig("   ");

	ASSERT_FALSE(diskConfig.isValid);
	ASSERT_TRUE(diskConfig.isEmpty);
}

TEST(DiskTests, ParseStartingAndTrailingSpacesHddLine) {
	const disk::Configuration diskConfig("   /mnt/hdd_35/meta   ");

	ASSERT_TRUE(diskConfig.isValid);
	ASSERT_FALSE(diskConfig.isEmpty);
}

TEST(DiskTests, ParseZonedHddLine) {
	std::string hddCfgLine {"zonefs:/mnt/hdd_35/meta | /mnt/hdd_35/data"};
	const disk::Configuration diskConfig(hddCfgLine);

	ASSERT_TRUE(diskConfig.isValid);
	ASSERT_TRUE(diskConfig.isZoned);

	const CmrDisk disk(diskConfig);

	ASSERT_TRUE(disk.isZonedDevice());

	hddCfgLine = "zonefs:/mnt/hdd_35/meta";
	const disk::Configuration diskConfig2(hddCfgLine);

	ASSERT_TRUE(diskConfig2.isZoned);
	ASSERT_FALSE(diskConfig2.isValid);
}

TEST(DiskTests, ParsePluginPrefixHddLine) {
	// A non-zonefs prefix selects a plugin serving a conventional device, so a
	// single path is enough.
	const disk::Configuration diskConfig("leil_cmr:/mnt/hdd_35");

	ASSERT_TRUE(diskConfig.isValid);
	ASSERT_FALSE(diskConfig.isZoned);
	ASSERT_EQ(diskConfig.prefix, "leil_cmr");
	ASSERT_EQ(diskConfig.metaPath, "/mnt/hdd_35/");
	ASSERT_EQ(diskConfig.dataPath, "/mnt/hdd_35/");

	// The removal marker is stripped before the prefix is read.
	const disk::Configuration removedDisk("*leil_cmr:/mnt/hdd_35");

	ASSERT_TRUE(removedDisk.isValid);
	ASSERT_TRUE(removedDisk.isMarkedForRemoval);
	ASSERT_EQ(removedDisk.prefix, "leil_cmr");
}

TEST(DiskTests, ParseHddLineWithoutPluginPrefix) {
	// A bare path has no prefix and is served by the built-in CmrDisk.
	const disk::Configuration plainPath("/mnt/hdd_35");

	ASSERT_TRUE(plainPath.isValid);
	ASSERT_TRUE(plainPath.prefix.empty());
	ASSERT_FALSE(plainPath.isZoned);

	// A colon inside a path is not a prefix separator: the path starts with a
	// character that cannot appear in a prefix.
	const disk::Configuration colonInPath("/mnt/hdd:35/meta");

	ASSERT_TRUE(colonInPath.isValid);
	ASSERT_TRUE(colonInPath.prefix.empty());
	ASSERT_EQ(colonInPath.metaPath, "/mnt/hdd:35/meta/");

	// A relative path with no colon at all is not a prefix either.
	const disk::Configuration relativePath("hdd_35");

	ASSERT_TRUE(relativePath.isValid);
	ASSERT_TRUE(relativePath.prefix.empty());

	// A relative path whose first component holds a colon needs the "./"
	// escape, since '.' cannot start a prefix.
	const disk::Configuration escapedPath("./archive:01");

	ASSERT_TRUE(escapedPath.isValid);
	ASSERT_TRUE(escapedPath.prefix.empty());
	ASSERT_EQ(escapedPath.metaPath, "./archive:01/");

	// Without the escape its first component is read as a plugin name.
	const disk::Configuration ambiguousPath("archive:01");

	ASSERT_TRUE(ambiguousPath.isValid);
	ASSERT_EQ(ambiguousPath.prefix, "archive");
}

TEST(DiskTests, ParseHddLineWithoutPaths) {
	// A selector with nothing after it is invalid, not an empty path.
	const disk::Configuration onlyPrefix("leil_cmr:");

	ASSERT_FALSE(onlyPrefix.isValid);
	ASSERT_FALSE(onlyPrefix.isComment);
	ASSERT_FALSE(onlyPrefix.isEmpty);

	// Same for a line holding nothing but the removal marker.
	const disk::Configuration onlyRemovalMarker("*");

	ASSERT_FALSE(onlyRemovalMarker.isValid);

	// A delimiter with nothing before it leaves no metadata path.
	const disk::Configuration emptyMetaPath("leil_cmr: | /mnt/data");

	ASSERT_FALSE(emptyMetaPath.isValid);
}

TEST(DiskTests, UpdateChunkAttributesRetrySucceedsAfterTransientErrors) {
	const disk::Configuration diskConfig("/mnt/hdd_22/");
	FlakyAttributesDisk disk(diskConfig);
	disk.succeedOnAttempt = kOpenRetryCount;

	ASSERT_EQ(hddUpdateChunkAttributesWithRetry(&disk, nullptr, false),
	          SAUNAFS_STATUS_OK);
	ASSERT_EQ(disk.callCount, kOpenRetryCount);
}

TEST(DiskTests, UpdateChunkAttributesRetryGivesUpAfterMaxAttempts) {
	const disk::Configuration diskConfig("/mnt/hdd_22/");
	FlakyAttributesDisk disk(diskConfig);
	disk.succeedOnAttempt = kOpenRetryCount + 1;  // never succeeds in time

	ASSERT_EQ(hddUpdateChunkAttributesWithRetry(&disk, nullptr, false),
	          SAUNAFS_ERROR_IO);
	ASSERT_EQ(disk.callCount, kOpenRetryCount);
}

TEST(DiskTests, ReloadKeepsDiskLock) {
	TemporaryDirectory dir("/tmp", "disk-reload-lock");
	const std::string line = dir.name() + "/";
	std::vector<std::unique_ptr<IDisk>> disks;
	disks.emplace_back(new CmrDisk(disk::Configuration(line)));
	disks.front()->createLockFiles(true, disks);
	ASSERT_FALSE(isLockFree(line + ".lock"));

	// A reload checks the line with a throwaway Disk.
	{
		CmrDisk reloaded{disk::Configuration(line)};
		reloaded.createLockFiles(false, disks);
	}

	EXPECT_FALSE(isLockFree(line + ".lock"));
}

TEST(DiskTests, ExecutedProgramHoldsNoDiskLock) {
	TemporaryDirectory dir("/tmp", "disk-exec-lock");
	const std::string line = dir.name() + "/";
	std::vector<std::unique_ptr<IDisk>> disks;
	disks.emplace_back(new CmrDisk(disk::Configuration(line)));
	disks.front()->createLockFiles(true, disks);

	// Runs a program as popen would; the pipe reads EOF once it is executed.
	int executed[2];
	ASSERT_EQ(pipe2(executed, O_CLOEXEC), 0);
	const pid_t child = fork();
	if (child == 0) {
		execl("/bin/sleep", "sleep", "60", nullptr);
		_exit(127);
	}
	close(executed[1]);
	char byte = 0;
	EXPECT_EQ(read(executed[0], &byte, 1), 0);
	close(executed[0]);
	ASSERT_EQ(waitpid(child, nullptr, WNOHANG), 0);

	// The disk is released while the program still runs.
	disks.clear();
	EXPECT_TRUE(isLockFree(line + ".lock"));

	kill(child, SIGKILL);
	waitpid(child, nullptr, 0);
}

TEST(DiskTests, RejectedSharedLockFileKeepsDiskLock) {
	TemporaryDirectory dir("/tmp", "disk-shared-lock");
	std::filesystem::create_directory(dir.name() + "/disk");
	std::filesystem::create_directory_symlink("disk", dir.name() + "/alias");
	std::vector<std::unique_ptr<IDisk>> disks;
	disks.emplace_back(new CmrDisk(disk::Configuration(dir.name() + "/disk/")));
	disks.front()->createLockFiles(true, disks);

	CmrDisk alias{disk::Configuration(dir.name() + "/alias/")};
	EXPECT_THROW(alias.createLockFiles(true, disks), InitializeException);

	EXPECT_FALSE(isLockFree(dir.name() + "/disk/.lock"));
}

// What locking the disk throws, or empty.
std::string lockFailure(CmrDisk &disk, std::vector<std::unique_ptr<IDisk>> &disks) {
	try {
		disk.createLockFiles(true, disks);
	} catch (const InitializeException &exception) { return exception.what(); }
	return "";
}

TEST(DiskTests, LockFileSharedWithinTheProcessIsNamed) {
	TemporaryDirectory dir("/tmp", "disk-own-lock");
	for (const char *name : {"/a", "/b", "/c"}) {
		std::filesystem::create_directory(dir.name() + name);
	}
	std::filesystem::create_directory_symlink("a", dir.name() + "/alias");
	std::vector<std::unique_ptr<IDisk>> disks;

	// One disk whose metadata and data paths are the same directory.
	{
		CmrDisk itself{disk::Configuration(dir.name() + "/a/ | " + dir.name() + "/alias/")};
		EXPECT_NE(lockFailure(itself, disks).find("same lockfile"), std::string::npos);
	}

	// One disk's metadata lock file is another's data lock file.
	disks.emplace_back(
	    new CmrDisk(disk::Configuration(dir.name() + "/a/ | " + dir.name() + "/b/")));
	disks.front()->createLockFiles(true, disks);
	CmrDisk crossed{disk::Configuration(dir.name() + "/b/ | " + dir.name() + "/c/")};
	EXPECT_NE(lockFailure(crossed, disks).find("same lockfile"), std::string::npos);
}

TEST(DiskTests, DiskLockedByAnotherProcessIsRefused) {
	TemporaryDirectory dir("/tmp", "disk-foreign-lock");
	const std::string line = dir.name() + "/";
	int ready[2];
	int release[2];
	ASSERT_EQ(pipe(ready), 0);
	ASSERT_EQ(pipe(release), 0);

	const pid_t child = fork();
	if (child == 0) {
		const int fd = ::open((line + ".lock").c_str(), O_RDWR | O_CREAT, 0640);
		char locked = fd >= 0 && ::lockf(fd, F_TLOCK, 0) == 0 ? 1 : 0;
		(void)!write(ready[1], &locked, 1);
		(void)!read(release[0], &locked, 1);
		_exit(0);
	}

	char locked = 0;
	ASSERT_EQ(read(ready[0], &locked, 1), 1);
	ASSERT_EQ(locked, 1);

	std::vector<std::unique_ptr<IDisk>> disks;
	CmrDisk disk{disk::Configuration(line)};
	EXPECT_THROW(disk.createLockFiles(true, disks), InitializeException);

	(void)!write(release[1], &locked, 1);
	waitpid(child, nullptr, 0);
	for (const int fd : {ready[0], ready[1], release[0], release[1]}) { close(fd); }
}

TEST(DiskTests, AttributesReadErrorKeepsChunk) {
	const disk::Configuration diskConfig("/mnt/hdd_22/");
	FlakyAttributesDisk disk(diskConfig);
	disk.succeedOnAttempt = kOpenRetryCount + 1;  // never succeeds in time
	const ChunkPartType type = slice_traits::standard::ChunkPartType();

	IChunk *chunk = hddChunkFindOrCreatePlusLock(&disk, 1, type, disk::ChunkGetMode::kCreateOnly);
	ASSERT_NE(chunk, nullptr);
	IChunk *next = hddChunkFindOrCreatePlusLock(&disk, 2, type, disk::ChunkGetMode::kCreateOnly);
	ASSERT_NE(next, nullptr);
	{
		const std::lock_guard lock(gTestsMutex);
		disk.chunks().insert(chunk);
		disk.chunks().insert(next);
		ASSERT_EQ(disk.chunks().chunkToTest(), chunk);
	}
	hddChunkRelease(chunk);
	hddChunkRelease(next);

	int status = SAUNAFS_STATUS_OK;
	EXPECT_EQ(hddChunkFindAndLock(1, type, &status), nullptr);
	EXPECT_EQ(status, SAUNAFS_ERROR_IO);  // not a part not found
	EXPECT_EQ(disk.unlinkCount, 0);
	// The error is recorded against the disk once, after the retries.
	EXPECT_EQ(disk.lastErrorIndex(), 1U);
	EXPECT_EQ(disk.lastErrorTab()[0].chunkid, 1U);
	EXPECT_EQ(disk.lastErrorTab()[0].errornumber, EIO);
	{
		// The tester moves on rather than retrying the same part.
		const std::lock_guard lock(gTestsMutex);
		EXPECT_EQ(disk.chunks().chunkToTest(), next);
	}

	// Still registered, and released.
	disk.succeedOnAttempt = 1;
	disk.callCount = 0;
	EXPECT_EQ(hddChunkFindAndLock(1, type), chunk);
	EXPECT_EQ(disk.unlinkCount, 0);

	const std::lock_guard lock(gChunksMapMutex);
	hddRemoveChunkFromContainers(chunk);
	hddRemoveChunkFromContainers(next);
}

TEST(DiskTests, AttributesReadErrorLeavesTheScanThePart) {
	const disk::Configuration diskConfig("/mnt/hdd_23/");
	FlakyAttributesDisk disk(diskConfig);
	disk.succeedOnAttempt = kOpenRetryCount + 1;  // never succeeds in time
	const ChunkPartType type = slice_traits::standard::ChunkPartType();

	IChunk *chunk = hddChunkFindOrCreatePlusLock(&disk, 3, type, disk::ChunkGetMode::kCreateOnly);
	ASSERT_NE(chunk, nullptr);
	chunk->setVersion(5);
	{
		const std::lock_guard lock(gTestsMutex);
		disk.chunks().insert(chunk);
	}
	hddChunkRelease(chunk);

	// A disk scan gets the part locked, to compare it with the copy it found.
	int status = SAUNAFS_STATUS_OK;
	EXPECT_EQ(hddChunkFindOrCreatePlusLock(&disk, 3, type, disk::ChunkGetMode::kFindOrCreate,
	                                       &status),
	          chunk);
	EXPECT_EQ(status, SAUNAFS_ERROR_IO);
	EXPECT_EQ(chunk->version(), 5U);
	EXPECT_EQ(disk.unlinkCount, 0);
	// Not recorded: a caller creating a part may hold gDisksMutex.
	EXPECT_EQ(disk.lastErrorIndex(), 0U);
	hddChunkRelease(chunk);

	const std::lock_guard lock(gChunksMapMutex);
	hddRemoveChunkFromContainers(chunk);
}

TEST(DiskTests, OtherErrorsDoNotPushOutDamagingOnes) {
	CmrDisk disk("/mnt/", "/mnt", false, false);
	CmrChunk chunk(1, slice_traits::standard::ChunkPartType(), ChunkState::Locked);
	chunk.setOwner(&disk);

	errno = EIO;
	hddAddErrorAndPreserveErrno(&chunk);
	errno = EMFILE;
	for (int i = 0; i < 2 * disk::kLastErrorSize; ++i) { hddAddErrorAndPreserveErrno(&chunk); }
	EXPECT_FALSE(disk.damagingErrors().reachedLimit(disk::DamagingErrors::Clock::now()));
	errno = EIO;
	hddAddErrorAndPreserveErrno(&chunk);

	EXPECT_TRUE(disk.damagingErrors().reachedLimit(disk::DamagingErrors::Clock::now()));
}

TEST(DiskTests, DamagingErrorsCountWithinTheirWindow) {
	using std::chrono::seconds;
	const auto start = disk::DamagingErrors::Clock::now();
	disk::DamagingErrors errors;

	errors.add(start);
	errors.add(start + seconds(disk::kLastErrorTime + 1));
	EXPECT_FALSE(errors.reachedLimit(start + seconds(disk::kLastErrorTime + 1)));

	errors.add(start + seconds(disk::kLastErrorTime + 2));
	EXPECT_TRUE(errors.reachedLimit(start + seconds(disk::kLastErrorTime + 2)));
	EXPECT_FALSE(errors.reachedLimit(start + seconds(3 * disk::kLastErrorTime)));

	errors.clear();
	EXPECT_FALSE(errors.reachedLimit(start + seconds(disk::kLastErrorTime + 2)));
}

TEST(DiskTests, DiskListThatIsNotAFileIsRefused) {
	TemporaryDirectory dir("/tmp", "disk-list-fifo");
	const std::string list = dir.name() + "/hdd.cfg";
	ASSERT_EQ(mkfifo(list.c_str(), 0600), 0);
	struct CfgTermGuard {
		~CfgTermGuard() { cfg_term(); }
	} const guard;
	std::ofstream(dir.name() + "/test.cfg") << "HDD_CONF_FILENAME = " << list << "\n";
	ASSERT_EQ(cfg_load((dir.name() + "/test.cfg").c_str(), 0), 0);

	DefaultDiskManager manager;
	auto refused = std::async(std::launch::async, [&manager] {
		try {
			manager.reloadDisksFromCfg();
		} catch (const InitializeException &) { return true; }
		return false;
	});
	if (refused.wait_for(std::chrono::seconds(10)) == std::future_status::timeout) {
		// Unblock the open with a writer.
		::close(::open(list.c_str(), O_WRONLY));
		ADD_FAILURE() << "reading the disk list blocked on a pipe";
	}
	EXPECT_TRUE(refused.get());
}

// Clears what a reload test configured.
struct ReloadCleanup {
	~ReloadCleanup() {
		cfg_term();
		const std::lock_guard lock(gDisksMutex);
		for (const auto &disk : gDisks) { hddScanSettled(disk.get()); }
		gDisks.clear();
	}
};

// Points HDD_CONF_FILENAME at a disk list holding only line.
void configureDiskList(const std::string &dir, const std::string &line) {
	std::ofstream(dir + "/hdd.cfg") << line << "\n";
	std::ofstream(dir + "/test.cfg") << "HDD_CONF_FILENAME = " << dir << "/hdd.cfg\n";
	ASSERT_EQ(cfg_load((dir + "/test.cfg").c_str(), 0), 0);
}

// Starts a disk as the chunkserver does, with its lock files.
IDisk &startDisk(const std::string &line, bool isReadOnly = false) {
	const std::lock_guard lock(gDisksMutex);
	auto &disk = gDisks.emplace_back(new CmrDisk(disk::Configuration(line)));
	disk->setIsReadOnly(isReadOnly);
	disk->createLockFiles(true, gDisks);
	return *disk;
}

TEST(DiskTests, ReloadLocksADiskOnlyOnceItCan) {
	if (geteuid() == 0) { GTEST_SKIP() << "root ignores file modes"; }
	TemporaryDirectory dir("/tmp", "disk-reload-unlocked");
	const std::string line = dir.name() + "/";
	const ReloadCleanup cleanup;
	configureDiskList(dir.name(), line);

	// Read-only and marked for removal at start, so without a lock.
	IDisk &disk = startDisk("*" + line, true);
	ASSERT_TRUE(isLockFree(line + ".lock"));

	DefaultDiskManager manager;
	ASSERT_EQ(chmod((line + ".lock").c_str(), 0400), 0);
	manager.reloadDisksFromCfg();
	EXPECT_TRUE(disk.isReadOnly());
	EXPECT_TRUE(disk.isMarkedForRemoval());

	ASSERT_EQ(chmod((line + ".lock").c_str(), 0600), 0);
	manager.reloadDisksFromCfg();
	EXPECT_FALSE(disk.isReadOnly());
	EXPECT_FALSE(isLockFree(line + ".lock"));
}

TEST(DiskTests, ReloadTakesOnlyTheMissingLock) {
	if (geteuid() == 0) { GTEST_SKIP() << "root ignores file modes"; }
	TemporaryDirectory dir("/tmp", "disk-reload-missing-lock");
	const std::string meta = dir.name() + "/meta/";
	const std::string data = dir.name() + "/data/";
	const ReloadCleanup cleanup;
	configureDiskList(dir.name(), meta + " | " + data);
	std::filesystem::create_directory(meta);
	std::filesystem::create_directory(data);
	std::ofstream(meta + ".lock").close();
	ASSERT_EQ(chmod((meta + ".lock").c_str(), 0400), 0);

	// Damaged at start by its metadata lock, but holding its data lock.
	IDisk &disk = startDisk(meta + " | " + data);
	ASSERT_TRUE(disk.isDamaged());
	ASSERT_FALSE(isLockFree(data + ".lock"));

	ASSERT_EQ(chmod((meta + ".lock").c_str(), 0600), 0);
	DefaultDiskManager manager;
	manager.reloadDisksFromCfg();
	EXPECT_FALSE(disk.isDamaged());
	EXPECT_FALSE(isLockFree(meta + ".lock"));
	EXPECT_FALSE(isLockFree(data + ".lock"));
}

TEST(DiskTests, ReloadAppliesTheReserveToDisksAlreadyInUse) {
	TemporaryDirectory dir("/tmp", "disk-reload-reserve");
	const std::string line = dir.name() + "/";
	const ReloadCleanup cleanup;
	configureDiskList(dir.name(), line);
	struct LeaveFreeGuard {
		uint64_t saved = disk::gLeaveFree;
		~LeaveFreeGuard() { disk::gLeaveFree = saved; }
	} const leaveFreeGuard;

	disk::gLeaveFree = 1ULL << 30;
	IDisk &disk = startDisk(line);
	ASSERT_EQ(disk.leaveFreeSpace(), 1ULL << 30);
	disk.setNeedRefresh(false);

	// What a reload does on reading another HDD_LEAVE_SPACE_DEFAULT.
	disk::gLeaveFree = 4ULL << 30;
	DefaultDiskManager manager;
	manager.reloadDisksFromCfg();
	EXPECT_EQ(disk.leaveFreeSpace(), 4ULL << 30);
	EXPECT_TRUE(disk.needRefresh());
}

TEST(DiskTests, ReadChunkCrcChecksTheVersionAskedForEvenTheLargest) {
	TemporaryDirectory dir("/tmp", "disk-read-crc-version");
	CmrDisk disk(disk::Configuration(dir.name() + "/"));
	CmrChunk chunk(1, slice_traits::standard::ChunkPartType(), ChunkState::Locked);
	chunk.setOwner(&disk);
	// A version change away from 0xFFFFFFFF sets the new version before it
	// opens the part, whose header still holds the old one.
	chunk.setVersion(2);

	std::vector<uint8_t> header(chunk.getHeaderSize(), 0);
	uint8_t *signature = header.data() + chunk.getSignatureOffset();
	disk.serializeEmptyChunkSignature(&signature, chunk.id(), 0xFFFFFFFF, chunk.type(), &chunk);
	const std::string path = dir.name() + "/meta";
	std::ofstream(path, std::ios::binary)
	    .write(reinterpret_cast<const char *>(header.data()), header.size());
	const int fd = ::open(path.c_str(), O_RDONLY);
	ASSERT_GE(fd, 0);
	chunk.setMetaFD(fd);

	std::vector<uint8_t> crc(chunk.getCrcBlockSize());
	EXPECT_EQ(disk.readChunkCrc(&chunk, 0xFFFFFFFF, crc.data()), SAUNAFS_STATUS_OK);
	EXPECT_EQ(disk.readChunkCrc(&chunk, 2, crc.data()), SAUNAFS_ERROR_IO);

	chunk.setMetaFD(-1);
	::close(fd);
}

TEST(DiskTests, ReloadRefusesADiskListThatFailsToRead) {
	TemporaryDirectory dir("/tmp", "disk-reload-read-error");
	const std::string line = dir.name() + "/";
	const ReloadCleanup cleanup;
	configureDiskList(dir.name(), line);
	IDisk &disk = startDisk(line);

	// A regular file whose reads fail with EIO from its first byte.
	std::ofstream(dir.name() + "/test.cfg") << "HDD_CONF_FILENAME = /proc/self/mem\n";
	ASSERT_EQ(cfg_reload(), 0);

	DefaultDiskManager manager;
	EXPECT_THROW(manager.reloadDisksFromCfg(), InitializeException);
	EXPECT_FALSE(disk.wasRemovedFromConfig());
	EXPECT_EQ(gDiskActions, 1);
}
