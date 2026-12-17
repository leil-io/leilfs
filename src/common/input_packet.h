/*
   Copyright 2013-2014 EditShare
   Copyright 2013-2015 Skytechnology sp. z o.o.
   Copyright 2023      Leil Storage OÜ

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

#include <optional>

#include "common/exception.h"
#include "protocol/packet.h"
#include "common/massert.h"

SAUNAFS_CREATE_EXCEPTION_CLASS(InputPacketTooLongException, Exception);

/// A struct used in servers for reading data from clients.
struct InputPacket {
	InputPacket(uint32_t maxPacketSize) : maxPacketSize_(maxPacketSize), bytesRead_(0U) {}

	/// Lets packets of the given type be up to \p maxPacketSize long instead of the general
	/// limit. Applies to every packet read from now on.
	void setMaxPacketSizeForType(PacketHeader::Type type, uint32_t maxPacketSize) {
		largePacketType_ = type;
		largePacketMaxSize_ = maxPacketSize;
	}

	/// Prepares object to start reading a new packet.
	void reset() {
		bytesRead_ = 0;
		data_.clear();
	}

	/// How many bytes should be passed to \p ::read.
	uint32_t bytesToBeRead() const {
		if (hasHeader()) {
			uint32_t dataBytesRead = bytesRead_ - PacketHeader::kSize;
			return data_.size() - dataBytesRead;
		} else {
			return PacketHeader::kSize - bytesRead_;
		}
	}

	/// Pointer which should be passed to \p ::read.
	uint8_t* pointerToBeReadInto() {
		if (hasHeader()) {
			size_t offset = bytesRead_ - PacketHeader::kSize;
			sassert(offset <= data_.size());
			return data_.data() + offset;
		} else {
			return &(header_[bytesRead_]);
		}
	}

	/// Should be called after each successful \p ::read.
	/// \throws InputPacketTooLongException
	void increaseBytesRead(uint32_t additionalBytesRead) {
		bytesRead_ += additionalBytesRead;
		if (bytesRead_ == PacketHeader::kSize) {
			const auto header = getHeader();
			const auto messageDataLength = header.length;
			const uint32_t maxPacketSize =
			    largePacketType_ == header.type ? largePacketMaxSize_ : maxPacketSize_;
			if (messageDataLength > maxPacketSize) {
				throw InputPacketTooLongException(
				    "packet " + std::to_string(header.type) + " too long (" +
				    std::to_string(messageDataLength) + "/" + std::to_string(maxPacketSize) + ")");
			}
			data_.resize(messageDataLength);
		}
	}

	/// Is header already received?
	bool hasHeader() const {
		return (bytesRead_ >= PacketHeader::kSize);
	}

	/// Returns header of a message inside this \p InputPacket.
	/// Valid iff hasHeader() == true.
	PacketHeader getHeader() const {
		try {
			PacketHeader packetHeader;
			deserializePacketHeader(header_, sizeof(header_), packetHeader);
			return packetHeader;
		} catch (IncorrectDeserializationException&) {
			// Should NEVER happen!
			mabort("InputPacket::getHeader() did throw IncorrectDeserializationException");
		}
	}

	/// Is the whole message already received?
	bool hasData() const {
		return (bytesToBeRead() == 0);
	}

	/// Returns data of a message inside this \p InputPacket.
	/// Valid iff hasData() == true.
	const MessageBuffer& getData() const {
		return data_;
	}

private:
	/// Maximum accepted length of a message.
	uint32_t maxPacketSize_;

	/// Packet type allowed to exceed maxPacketSize_, if any, and its own limit.
	std::optional<PacketHeader::Type> largePacketType_;
	uint32_t largePacketMaxSize_ = 0;

	/// PacketHeader read from network in its serialized form
	uint8_t header_[PacketHeader::kSize];

	/// Message data read from network in its serialized form
	MessageBuffer data_;

	/// Amount of bytes stored in \p header and \p data
	uint32_t bytesRead_;
};
