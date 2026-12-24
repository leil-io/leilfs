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

#include <fcntl.h>
#include <string>

#include <gtest/gtest.h>

#include "mount/special_inode.h"

namespace {

const SaunaClient::Context kContext(0, 0, 1234, 0);

// Does what a lookup of a file in .saunafs_path_by_inode and its open do
SaunaClient::FileInfo openPath(const std::string &path) {
	gInodePathInfo.lastPath[InodePathInfo::requester(kContext.pid)] = path;
	SaunaClient::FileInfo fi;
	fi.flags = O_RDONLY;
	special_open(SPECIAL_INODE_PATH_BY_INODE, kContext, &fi);
	return fi;
}

std::string read(SaunaClient::FileInfo &fi, size_t size, off_t offset) {
	auto data = special_read(SPECIAL_INODE_PATH_BY_INODE, kContext, size, offset, &fi, 0);
	return {data.begin(), data.end()};
}

}  // namespace

TEST(SpecialPathByInodeTests, ReadReturnsOnlyThePartAskedFor) {
	auto fi = openPath("folder/file");
	EXPECT_EQ("folder/file", read(fi, 4096, 0));
	EXPECT_EQ("fold", read(fi, 4, 0));
	EXPECT_EQ("er/f", read(fi, 4, 4));
	EXPECT_EQ("ile", read(fi, 4, 8));
	EXPECT_EQ("", read(fi, 4, 11));
	EXPECT_EQ("", read(fi, 4, 100));
	special_release(SPECIAL_INODE_PATH_BY_INODE, &fi);
}

TEST(SpecialPathByInodeTests, EachOpenKeepsItsOwnPath) {
	auto first = openPath("first");
	auto second = openPath("second");
	EXPECT_EQ("first", read(first, 4096, 0));
	EXPECT_EQ("second", read(second, 4096, 0));
	special_release(SPECIAL_INODE_PATH_BY_INODE, &first);
	EXPECT_EQ("second", read(second, 4096, 0));
	special_release(SPECIAL_INODE_PATH_BY_INODE, &second);
}
