#include "common/platform.h"

#include <gtest/gtest.h>

#include <fstream>
#include <stdexcept>
#include <string>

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
	std::ofstream(truncated) << "1: change";
	std::ofstream(malformed) << "not-a-version: change\n";
	std::ofstream(overflow) << "18446744073709551616: change\n";
	std::ofstream(noColon) << "2\n";
	std::ofstream(wrongDelimiter) << "2 change\n";

	EXPECT_THROW(changelogGetLastLogVersion(truncated), ParseException);
	EXPECT_THROW(changelogGetLastLogVersion(malformed), ParseException);
	EXPECT_THROW(changelogGetLastLogVersion(overflow), ParseException);
	EXPECT_THROW(changelogGetLastLogVersion(noColon), ParseException);
	EXPECT_THROW(changelogGetLastLogVersion(wrongDelimiter), ParseException);

#ifdef __linux__
	EXPECT_EQ(0U, mappingCount(truncated));
	EXPECT_EQ(0U, mappingCount(malformed));
	EXPECT_EQ(0U, mappingCount(overflow));
	EXPECT_EQ(0U, mappingCount(noColon));
	EXPECT_EQ(0U, mappingCount(wrongDelimiter));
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
