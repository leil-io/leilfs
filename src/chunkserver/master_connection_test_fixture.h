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

#pragma once

#include "common/platform.h"

#include <gtest/gtest.h>
#include <utility>

#include "chunkserver/master_connection.h"

// Shared packet inspection and synthetic phases.
// Production exposes no setters for transient registration states
// that cannot be observed between handlers.
class MasterConnTestFixture : public testing::Test {
protected:
	void setPhase(MasterConn &connection, RegistrationStatus status) {
		connection.registrationStatus_ = status;
	}

	MessageBuffer pop(MasterConn &connection) {
		auto &queue = connection.nextOutputPacketQueue();
		EXPECT_FALSE(queue.empty());
		if (queue.empty()) { return {}; }
		auto packet = std::move(queue.front().packet);
		queue.pop();
		return packet;
	}
};
