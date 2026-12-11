/*
   Copyright 2026      Gary Coulbourne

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

#include <fstream>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>
#include <unistd.h>

#include "common/exceptions.h"
#include "master/changelog.h"
#include "unittests/TemporaryDirectory.h"

namespace {
#ifdef __linux__

size_t mappingCount(const std::string &path) {
	std::ifstream maps("/proc/self/maps");
	if (!maps) { throw std::runtime_error("cannot read /proc/self/maps"); }

	size_t count = 0;
	for (std::string line; std::getline(maps, line);) {
		if (line.contains(path)) { ++count; }
	}
	return count;
}
#endif

TEST(Changelog, MalformedLastEntry) {
	const TemporaryDirectory temp("/tmp", "changelog-mapping");
	const std::string truncated = temp.name() + "/truncated";
	const std::string malformed = temp.name() + "/malformed";
	const std::string overflow = temp.name() + "/overflow";
	const std::string noColon = temp.name() + "/no-colon";
	const std::string wrongDelimiter = temp.name() + "/wrong-delimiter";
	const std::string blankLine = temp.name() + "/blank-line";
	const std::string pageSized = temp.name() + "/page-sized";
	std::ofstream(truncated) << "1: change";
	std::ofstream(malformed) << "not-a-version: change\n";
	std::ofstream(overflow) << "18446744073709551616: change\n";
	std::ofstream(noColon) << "2\n";
	std::ofstream(wrongDelimiter) << "2 change\n";
	std::ofstream(blankLine) << "1: change\n\n";
	std::ofstream(pageSized) << "1: change\n" << std::string(sysconf(_SC_PAGESIZE) - 10, '\n');

	EXPECT_THROW(changelogGetLastLogVersion(truncated), ParseException);
	EXPECT_THROW(changelogGetLastLogVersion(malformed), ParseException);
	EXPECT_THROW(changelogGetLastLogVersion(overflow), ParseException);
	EXPECT_THROW(changelogGetLastLogVersion(noColon), ParseException);
	EXPECT_THROW(changelogGetLastLogVersion(wrongDelimiter), ParseException);
	EXPECT_THROW(changelogGetLastLogVersion(blankLine), ParseException);
	EXPECT_THROW(changelogGetLastLogVersion(pageSized), ParseException);

#ifdef __linux__
	EXPECT_EQ(0U, mappingCount(truncated));
	EXPECT_EQ(0U, mappingCount(malformed));
	EXPECT_EQ(0U, mappingCount(overflow));
	EXPECT_EQ(0U, mappingCount(noColon));
	EXPECT_EQ(0U, mappingCount(wrongDelimiter));
	EXPECT_EQ(0U, mappingCount(blankLine));
	EXPECT_EQ(0U, mappingCount(pageSized));
#endif
}

TEST(Changelog, ReturnsLastEntryVersion) {
	const TemporaryDirectory temp("/tmp", "changelog-version");
	const std::string path = temp.name() + "/changelog";
	const std::string singleLine = temp.name() + "/single-line";
	const std::string empty = temp.name() + "/empty";
	std::ofstream(path) << "1: first\n2: second\n";
	std::ofstream(singleLine) << "3: only\n";
	std::ofstream(empty).close();

	EXPECT_EQ(2U, changelogGetLastLogVersion(path));
	EXPECT_EQ(3U, changelogGetLastLogVersion(singleLine));
	EXPECT_EQ(0U, changelogGetLastLogVersion(empty));
}

}  // namespace
