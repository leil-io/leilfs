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

#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

#include <gtest/gtest.h>

#include "common/event_loop.h"
#include "common/special_inode_defs.h"
#include "errors/leil_error_codes.h"
#include "master/filesystem_checksum_updater.h"
#include "master/filesystem_metadata.h"
#include "master/filesystem_node.h"
#include "master/filesystem_node_operations_interface.h"
#include "master/filesystem_node_types.h"
#include "master/filesystem_operation_context.h"
#include "master/filesystem_operations.h"
#include "master/fs_context.h"
#include "protocol/directory_entry.h"

namespace {

class FilesystemReaddirTest : public ::testing::Test {
protected:
	void SetUp() override {
		eventloop_updatetime();
		ChecksumUpdater::setPeriod(std::numeric_limits<uint32_t>::max());
		gMetadata = new FilesystemMetadata;

		auto *root = static_cast<FSNodeDirectory *>(FSNode::create(FSNodeType::kDirectory));
		root->id = SPECIAL_INODE_ROOT;
		root->mode = 0755;
		// An atime equal to the request time keeps readdir from journaling an access update.
		root->atime = eventloop_time();
		gMetadata->root = root;
		gMetadata->nodeHash[NODEHASHPOS(root->id)].push_back(root);
	}

	void TearDown() override {
		delete gMetadata;
		gMetadata = nullptr;
		ChecksumUpdater::setPeriod(0);
	}

	uint8_t readdir(uint64_t firstEntry, std::vector<DirectoryEntry> &entries) {
		return operations_.readdir(context_, fsOpContext_, SPECIAL_INODE_ROOT, firstEntry,
		                           kNumberOfEntries, entries);
	}

	static constexpr uint64_t kNumberOfEntries = 16;

	FilesystemOperationsBase operations_{std::make_unique<FilesystemNodeOperationsBase>()};
	FsContext context_ = FsContext::getForMasterWithSession(0, SPECIAL_INODE_ROOT, 0, 0, 0, 0, 0);
	FilesystemOperationContext fsOpContext_;
};

TEST_F(FilesystemReaddirTest, RejectsFirstEntryWithSignBitSet) {
	// The first entry index comes unchecked from a client GETDIR request, so a value outside
	// the index space must be refused with an error rather than abort the master.
	for (const uint64_t firstEntry :
	     {kSignBit64, kSignBit64 | kDotDotEntryIndex, std::numeric_limits<uint64_t>::max()}) {
		SCOPED_TRACE(firstEntry);
		std::vector<DirectoryEntry> entries;
		uint8_t status = SAUNAFS_STATUS_OK;
		EXPECT_NO_THROW(status = readdir(firstEntry, entries));
		EXPECT_EQ(SAUNAFS_ERROR_EINVAL, status);
		EXPECT_TRUE(entries.empty());
	}

	std::vector<DirectoryEntry> entries;
	ASSERT_EQ(SAUNAFS_STATUS_OK, readdir(kDotEntryIndex, entries));
	ASSERT_EQ(2U, entries.size());
	EXPECT_EQ(".", entries[0].name);
	EXPECT_EQ("..", entries[1].name);
}

}  // namespace
