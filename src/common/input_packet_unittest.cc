/*
   Copyright 2026 Leil Storage OÜ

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

#include <cstring>

#include <gtest/gtest.h>

#include "common/input_packet.h"

namespace {

constexpr uint32_t kGeneralLimit = 1000;
constexpr PacketHeader::Type kLargeType = 499;
constexpr PacketHeader::Type kOtherType = 500;
// PacketHeader::kSize has no out-of-class definition, so gtest must not take it by reference.
constexpr uint32_t kHeaderSize = PacketHeader::kSize;

/// Feeds a serialized header of the given type and length into the packet.
void receiveHeader(InputPacket &packet, PacketHeader::Type type, PacketHeader::Length length) {
	uint8_t header[kHeaderSize];
	uint8_t *destination = header;
	serialize(&destination, PacketHeader(type, length));
	ASSERT_EQ(packet.bytesToBeRead(), kHeaderSize);
	std::memcpy(packet.pointerToBeReadInto(), header, kHeaderSize);
	packet.increaseBytesRead(kHeaderSize);
}

}  // namespace

TEST(InputPacketTests, RejectsPacketOverGeneralLimit) {
	InputPacket packet(kGeneralLimit);
	EXPECT_NO_THROW(receiveHeader(packet, kOtherType, kGeneralLimit));
	EXPECT_EQ(packet.bytesToBeRead(), kGeneralLimit);

	packet.reset();
	EXPECT_THROW(receiveHeader(packet, kOtherType, kGeneralLimit + 1),
	             InputPacketTooLongException);
}

TEST(InputPacketTests, AllowsLongerPacketOnlyForGivenType) {
	InputPacket packet(kGeneralLimit);
	packet.setMaxPacketSizeForType(kLargeType, 10 * kGeneralLimit);

	EXPECT_NO_THROW(receiveHeader(packet, kLargeType, 10 * kGeneralLimit));
	EXPECT_EQ(packet.bytesToBeRead(), 10 * kGeneralLimit);

	// The allowance outlives reset(), as a connection reads one packet after another.
	packet.reset();
	EXPECT_THROW(receiveHeader(packet, kLargeType, 10 * kGeneralLimit + 1),
	             InputPacketTooLongException);

	packet.reset();
	EXPECT_THROW(receiveHeader(packet, kOtherType, kGeneralLimit + 1),
	             InputPacketTooLongException);
}
