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

#include <gtest/gtest.h>
#include <utility>

#include "master/filesystem_operation_context.h"

// A replay assigns a new context over the one of the failed attempt. The record of keys that must
// not be read again must not survive into the new attempt, and a move must carry it.
TEST(FilesystemOperationContextTest, AssignmentKeepsOnlyTheNewAttemptsVersionstampedKeys) {
	const kv::Key written{'a'};
	const kv::Key other{'b'};
	FilesystemOperationContext attempt;
	attempt.markVersionstampWritten(written);
	ASSERT_TRUE(attempt.versionstampWritten(written));
	EXPECT_FALSE(attempt.versionstampWritten(other));

	attempt = FilesystemOperationContext();
	EXPECT_FALSE(attempt.versionstampWritten(written));

	FilesystemOperationContext source;
	source.markVersionstampWritten(written);
	attempt = std::move(source);
	EXPECT_TRUE(attempt.versionstampWritten(written));
}
