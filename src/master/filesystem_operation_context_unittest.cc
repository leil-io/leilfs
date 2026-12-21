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
#include <optional>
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

// A remembered read keeps what the store said, absence included, and answers only the attempt that
// made it: a retry builds a new context and a batch replay assigns one over the failed attempt's,
// so assignment must drop the old values, while a move must carry them.
TEST(FilesystemOperationContextTest, RememberedReadsBelongToOneAttempt) {
	const kv::Key present{'a'};
	const kv::Key absent{'b'};
	const kv::Key other{'c'};
	const kv::Value value{1, 2};
	const kv::Value newer{3};

	// What the store said is kept as it was, absence included; remembering again replaces it.
	FilesystemOperationContext attempt;
	attempt.rememberRead(present, value);
	attempt.rememberRead(absent, std::nullopt);
	ASSERT_NE(attempt.rememberedRead(present), nullptr);
	EXPECT_EQ(*attempt.rememberedRead(present), value);
	ASSERT_NE(attempt.rememberedRead(absent), nullptr);
	EXPECT_FALSE(attempt.rememberedRead(absent)->has_value());
	EXPECT_EQ(attempt.rememberedRead(other), nullptr);
	attempt.rememberRead(present, newer);
	EXPECT_EQ(*attempt.rememberedRead(present), newer);

	// A move carries the values and leaves none behind.
	FilesystemOperationContext moved(std::move(attempt));
	ASSERT_NE(moved.rememberedRead(present), nullptr);
	EXPECT_EQ(*moved.rememberedRead(present), newer);
	EXPECT_EQ(attempt.rememberedRead(present), nullptr);  // NOLINT(bugprone-use-after-move)

	// Assignment over a context that remembers a value keeps only the source's values.
	FilesystemOperationContext next;
	next.rememberRead(other, value);
	moved = std::move(next);
	EXPECT_EQ(moved.rememberedRead(present), nullptr);
	EXPECT_EQ(moved.rememberedRead(absent), nullptr);
	ASSERT_NE(moved.rememberedRead(other), nullptr);
	EXPECT_EQ(*moved.rememberedRead(other), value);

	// Assignment from an empty context leaves nothing remembered.
	moved = FilesystemOperationContext();
	EXPECT_EQ(moved.rememberedRead(other), nullptr);
}

// A versionstamped value is unknown until the commit, so once the attempt writes one to a key, the
// context stops answering for that key, also for a value remembered after the write, and keeps
// answering for the other keys.
TEST(FilesystemOperationContextTest, VersionstampedWriteEndsTheRememberedRead) {
	const kv::Key written{'a'};
	const kv::Key other{'b'};
	const kv::Value value{1, 2};

	FilesystemOperationContext attempt;
	attempt.rememberRead(written, value);
	attempt.rememberRead(other, value);
	ASSERT_NE(attempt.rememberedRead(written), nullptr);

	attempt.markVersionstampWritten(written);
	EXPECT_EQ(attempt.rememberedRead(written), nullptr);
	ASSERT_NE(attempt.rememberedRead(other), nullptr);
	EXPECT_EQ(*attempt.rememberedRead(other), value);

	attempt.rememberRead(written, value);
	EXPECT_EQ(attempt.rememberedRead(written), nullptr);
}
