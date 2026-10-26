/*
   Copyright 2005-2010 Jakub Kruszona-Zawadzki, Gemius SA
   Copyright 2013-2014 EditShare
   Copyright 2013-2015 Skytechnology sp. z o.o.
   Copyright 2023      Leil Storage OÜ


   LeilFS is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, version 3.

   LeilFS is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with LeilFS  If not, see <http://www.gnu.org/licenses/>.
 */

#include "common/platform.h"

#include "chunkserver/master_connection.h"

#include <netinet/in.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <syslog.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "chunkserver-common/global_shared_resources.h"
#include "chunkserver-common/hdd_utils.h"
#include "chunkserver/bgjobs.h"
#include "chunkserver/chunkserver_id.h"
#include "chunkserver/hddspacemgr.h"
#include "chunkserver/network_main_thread.h"
#include "common/chunk_version_with_todel_flag.h"
#include "common/input_packet.h"
#include "common/loop_watchdog.h"
#include "common/network_address.h"
#include "common/output_packet.h"
#include "common/saunafs_version.h"
#include "common/sockets.h"
#include "config/cfg.h"
#include "protocol/SFSCommunication.h"
#include "protocol/cstoma.h"
#include "protocol/matocs.h"
#include "protocol/packet.h"
#include "slogger/slogger.h"

static constexpr uint32_t kMaxBackgroundJobsThreshold = (kMaxBackgroundJobsCount * 9) / 10;
static constexpr auto kPullRegistrationSweepRetryDelay = std::chrono::seconds(1);

/// Locks a part for metadata server @p ownerId at @p chunkVersion, the notice of the write under
/// the lock going through @p notice, and returns the status the lock request is answered with.
static uint8_t installChunkLock(MasterJobPool &jobPool, const JobPool::JobCallback &notice,
                                uint64_t chunkId, ChunkPartType chunkType, uint32_t ownerId,
                                uint32_t chunkVersion, uint32_t listenerId,
                                std::optional<uint32_t> connectionEpoch) {
	auto *writeEndStatusOutputPacket = new OutputPacket;
	cstoma::writeEndStatus::serialize(writeEndStatusOutputPacket->packet, chunkId, chunkType, 0);
	const auto start =
	    jobPool.startChunkLock(notice, writeEndStatusOutputPacket, chunkId, chunkType, ownerId,
	                           chunkVersion, listenerId, connectionEpoch);
	if (start == MasterJobPool::LockStart::kInstalled) { return SAUNAFS_STATUS_OK; }
	// A lock job for this chunk and type is already in progress, or the request was refused, so
	// the packet recently allocated for the job callback won't be used.
	delete writeEndStatusOutputPacket;
	return start == MasterJobPool::LockStart::kRefused ? SAUNAFS_ERROR_LOCKED : SAUNAFS_STATUS_OK;
}

MasterConn::~MasterConn() {
	*callbackActive_ = false;
	if (socketFD_ >= 0) { tcpclose(socketFD_); }
}

// Packet handling

void MasterConn::deletePacket(void *packet) {
	auto *outputPacket = static_cast<OutputPacket *>(packet);
	delete outputPacket;
}

void MasterConn::attachPacket(void *packet) {
	auto *outputPacket = static_cast<OutputPacket *>(packet);
	outputPackets_.emplace(std::move(*outputPacket));
	delete outputPacket;
}

void MasterConn::createAttachedPacket(MessageBuffer serializedPacket) {
	outputPackets_.emplace(std::move(serializedPacket));
}

void MasterConn::createAttachedPriorityPacket(MessageBuffer serializedPacket) {
	priorityOutputPackets_.emplace(std::move(serializedPacket));
}

std::queue<OutputPacket> &MasterConn::nextOutputPacketQueue() {
	if (tlsWriteRetryQueue_ != nullptr) { return *tlsWriteRetryQueue_; }
	if (!outputPackets_.empty() && outputPackets_.front().bytesSent != 0) { return outputPackets_; }
	if (!priorityOutputPackets_.empty()) { return priorityOutputPackets_; }
	return outputPackets_;
}

// Configuration

void MasterConn::reloadConfig() {
	if (!isConfigured()) { return; }
	auto newMasterHostStr_ = cfg_getstring("MASTER_HOST", "sfsmaster");
	auto newMasterPortStr_ = cfg_getstring("MASTER_PORT", "9420");

	auto newClusterId = cfg_getstring("CLUSTER_ID", "default");

	if (newClusterId != clusterId_) {
		safs::log_warn(
		    "MasterConn: Non-reloadable CLUSTER_ID changed from {} to {} during reload. Using the original value until restart.",
		    clusterId_, newClusterId);
	}

	if (newMasterHostStr_ == masterHostStr_ && newMasterPortStr_ == masterPortStr_) {
		return;  // no change
	}

	masterHostStr_ = newMasterHostStr_;
	masterPortStr_ = newMasterPortStr_;

	uint32_t mip{};
	uint16_t mport{};

	if (tcpresolve(masterHostStr_.c_str(), masterPortStr_.c_str(), &mip, &mport, 0) >= 0) {
		if (isLoopbackAddress(mip)) {
			safs::log_warn(
			    "Chunkserver loopback IP addresses are experimental; consider a non-loopback IP address to chunkserver (via /etc/hosts or some other way)");
		}

		if (address().ip != mip || address().port != mport) {
			setMasterAddress(mip, mport);
			setMode(ConnectionMode::KILL);
		}
	} else {
		safs::log_warn("MasterConn: can't resolve master host/port ({}:{})",
		               masterHostStr_, masterPortStr_);
	}
}

// Connection management

void MasterConn::sendRegisterLabel() {
	if (mode_ == ConnectionMode::CONNECTED) {
		createAttachedPacket(cstoma::registerLabel::build(gLabel));
	}
}

void MasterConn::sendConfig() {
	if (mode_ == ConnectionMode::CONNECTED) {
		createAttachedPacket(cstoma::registerConfig::build(cfg_yaml_string()));
	}
}

void MasterConn::sendRegister() {
	assert(registrationStatus_ == RegistrationStatus::kUnregistered);

	uint32_t myip = mainNetworkThreadGetListenIp();
	uint16_t myport = mainNetworkThreadGetListenPort();

	if (isVersionLessThan5_) {  // Preserve compatibility with masters < 5.0
		createAttachedPacket(
		    cstoma::registerHost::build(myip, myport, gTimeout_ms, SAUNAFS_VERSHEX));

		safs::log_warn("MasterConn: using old master registration to {}", address_.toString());

		registrationStatus_ = RegistrationStatus::kHostRegistered;

		onRegistered({});
	} else {
		createAttachedPacket(
		    cstoma::registerHost::build(myip, myport, gTimeout_ms, SAUNAFS_VERSHEX, clusterId_));

		safs::log_info("MasterConn: registering to MDS: {}", address_.toString());

		registrationStatus_ = RegistrationStatus::kRegistrationRequested;
	}
}

void MasterConn::sendChunkserverId(const std::vector<uint8_t> &data) {
	matocs::requestChunkserverId::deserialize(data);
	if (registrationStatus_ != RegistrationStatus::kRegistrationRequested) {
		safs::log_warn("MasterConn: unexpected chunkserver identity request from {}",
		               address_.toString());
		setMode(ConnectionMode::KILL);
		return;
	}

	createAttachedPacket(cstoma::chunkserverId::build(chunkserver::chunkserverId(),
	                                                  chunkserver::chunkserverIncarnation()));
	setSendInventory(false);
	if (jobPool_) { jobPool_->enableIdentityMode(); }
}

void MasterConn::onRegistered(const std::vector<uint8_t> &data) {
	if (!isConfigured() && sendInventory_) {
		safs::log_warn("discovered server did not select identity registration: {}",
		               address_.toString());
		setMode(ConnectionMode::KILL);
		return;
	}
	if (isVersionLessThan5_) {
		(void)data;  // Not used
		version_ = saunafsVersion(0, 0, 0);  // The version is unknown at this point
	} else {
		uint8_t status{};
		uint32_t version{};
		std::string clusterId;
		matocs::registerHost::deserialize(data, status, version, clusterId);

		if (status != SAUNAFS_STATUS_OK) {
			safs::log_err(
			    "MasterConn: registration to {} failed with status: {}, version: {}, clusterId: {}",
			    address_.toString(), saunafs_error_string(status), saunafsVersionToString(version),
			    clusterId);
			setMode(ConnectionMode::KILL);
			return;
		}

		version_ = version;

		safs::log_info("MasterConn: registered to MDS: {}, version: {}, clusterId: {}",
		               address_.toString(), saunafsVersionToString(version), clusterId);

		registrationStatus_ = RegistrationStatus::kHostRegistered;
	}

	// Reset registration parameters for future reconnections to use the new protocol first
	isVersionLessThan5_ = false;
	registrationAttempts_ = 0;

	// The early space report may have confirmed pull mode on the old socket.
	// Retry on a fresh socket; consume the retry only after host registration succeeds.
	const bool forcePush = gForcePushRegistration || pushRegistrationOnReconnect_;
	pushRegistrationOnReconnect_ = false;

	if (!sendInventory_) {
		sendRegistrationTail();
		registrationStatus_ = RegistrationStatus::kChunksRegistered;
		return;
	}

	if (!forcePush && version_ >= kFirstVersionWithPullChunkRegistration) {
		// Master-driven (pull) registration: send the registration tail right
		// away (this chunkserver becomes placeable for new chunks) and wait
		// for the master to release the chunk stream with
		// SAU_MATOCS_REGISTER_CHUNKS_START.
		sendRegistrationTail();
		registrationStatus_ = RegistrationStatus::kAwaitingPullStart;
		pullStartTimeout_ = Timeout(std::chrono::seconds(gPullRegistrationStartTimeout_s));
		return;
	}

	pushRegisterChunks();
}

void MasterConn::pushRegisterChunks() {
	// Advance the registration epoch so old pull-session marks cannot suppress
	// new-chunk announcements after push registration.
	hddRegistrationSweepBegin(RegistrationSweepMode::kPush);

	registrationChunksSent_ = 0;
	hddForeachChunkInBulks(
	    [this](const std::vector<ChunkWithVersionAndType> &chunksBulk) {
		    createAttachedPacket(cstoma::registerChunks::build(chunksBulk));
		    registrationChunksSent_ += chunksBulk.size();
	    },
	    gChunkBulkSize.load(std::memory_order_relaxed));

	sendRegistrationTail();

	registrationStatus_ = RegistrationStatus::kChunksRegistered;
}

void MasterConn::sendRegistrationTail() {
	uint64_t usedSpace;
	uint64_t totalSpace;
	uint64_t toDelUsedSpace;
	uint64_t toDelTotalSpace;
	uint32_t chunkCount;
	uint32_t toDelChunkCount;

	hddGetTotalSpace(&usedSpace, &totalSpace, &chunkCount, &toDelUsedSpace, &toDelTotalSpace,
	                 &toDelChunkCount);
	auto registerSpace = cstoma::registerSpace::build(
	    usedSpace, totalSpace, chunkCount, toDelUsedSpace, toDelTotalSpace, toDelChunkCount);
	createAttachedPacket(std::move(registerSpace));

	sendRegisterLabel();

	sendConfig();
}

void MasterConn::receiveClusterSnapshot(const std::vector<uint8_t> &data) {
	// Only a registered inventory-free connection takes part in discovery.
	if (!isRegistered() || sendInventory_) {
		throw IncorrectDeserializationException("unexpected cluster discovery packet");
	}

	auto snapshot = matocs::clusterMembers::readSnapshot(data);

	// A discovered connection only confirms it reached the server it dialled; the configured
	// connection is the one that owns the member list.
	if (!isConfigured()) {
		if (snapshot.seedId != serverId_) {
			throw IncorrectDeserializationException("discovered server identity mismatch");
		}
		return;
	}

	// The configured endpoint is the seed, never one of the discovered members.
	for (const auto &member : snapshot.members) {
		if (NetworkAddress(member.ip, member.port) == address_) {
			throw IncorrectDeserializationException("discovery repeats the configured endpoint");
		}
	}

	seedId_ = snapshot.seedId;
	clusterSnapshot_ = std::move(snapshot);
}

void MasterConn::onRegisterChunksStart(const std::vector<uint8_t> &data) {
	uint32_t bulkSize{};
	uint32_t initialCredits{};
	matocs::registerChunksStart::deserialize(data, bulkSize, initialCredits);

	const bool completedPush = sendInventory_ &&
	                           registrationStatus_ == RegistrationStatus::kChunksRegistered &&
	                           !pullStartReceived_;
	if (registrationStatus_ != RegistrationStatus::kAwaitingPullStart && !completedPush) {
		safs::log_warn(
		    "MasterConn: unexpected REGISTER_CHUNKS_START in registration status {}, ignoring",
		    static_cast<int>(registrationStatus_));
		return;
	}

	pullStartReceived_ = true;
	if (completedPush) {
		// START proves this peer understands END, even if push already finished.
		// This also completes empty push inventories without starting another sweep.
		createAttachedPacket(cstoma::registerChunksEnd::build(registrationChunksSent_));
		return;
	}

	pullBulkSize_ = std::clamp(bulkSize, kMinChunkBulkSize, kMaxChunkBulkSize);
	pullCredits_ = initialCredits;
	registrationChunksSent_ = 0;
	pullSweepRetryTimeout_ = Timeout(std::chrono::seconds(0));
	registrationStatus_ = RegistrationStatus::kChunksRegistering;

	safs::log_info(
	    "MasterConn: master-driven chunk registration started (bulk size {}, initial credits {}, "
	    "registry buckets {})",
	    pullBulkSize_, pullCredits_, hddGetChunkRegistryBucketCount());

	hddRegistrationSweepBegin(RegistrationSweepMode::kPull);
	pumpPullRegistration();
}

void MasterConn::onRegisterChunksCredit(const std::vector<uint8_t> &data) {
	uint32_t credits{};
	matocs::registerChunksCredit::deserialize(data, credits);

	if (registrationStatus_ != RegistrationStatus::kChunksRegistering) {
		// Late credit, e.g. after the END packet was already sent
		return;
	}

	pullCredits_ += credits;
	pumpPullRegistration();
}

void MasterConn::pumpPullRegistration() {
	std::vector<ChunkWithVersionAndType> bulk;

	while (pullCredits_ > 0) {
		switch (hddRegistrationSweepNext(bulk, pullBulkSize_)) {
		case RegistrationSweepResult::kComplete:
			createAttachedPacket(cstoma::registerChunksEnd::build(registrationChunksSent_));
			registrationStatus_ = RegistrationStatus::kChunksRegistered;
			safs::log_info(
			    "MasterConn: master-driven chunk registration complete ({} chunks, "
			    "registry buckets {})",
			    registrationChunksSent_, hddGetChunkRegistryBucketCount());
			return;
		case RegistrationSweepResult::kYield:
			// Resume cursor work next turn without the locked-chunk retry delay.
			pullSweepRetryTimeout_ = Timeout(std::chrono::milliseconds(0));
			return;
		case RegistrationSweepResult::kRetry:
			pullSweepRetryTimeout_ = Timeout(kPullRegistrationSweepRetryDelay);
			return;
		case RegistrationSweepResult::kBulkReady:
			break;
		}

		registrationChunksSent_ += bulk.size();
		--pullCredits_;
		createAttachedPacket(cstoma::registerChunks::build(bulk));
	}
}

void MasterConn::checkPullRegistration(SteadyTimePoint now) {
	if (registrationStatus_ == RegistrationStatus::kChunksRegistering) {
		if (pullCredits_ > 0 && now >= pullSweepRetryTimeout_.deadline()) {
			pumpPullRegistration();
		}
		return;
	}

	if (registrationStatus_ != RegistrationStatus::kAwaitingPullStart ||
	    now < pullStartTimeout_.deadline()) {
		return;
	}

	safs::log_warn(
	    "MasterConn: master did not start chunk registration within {}s, "
	    "falling back to push registration on a fresh connection",
	    gPullRegistrationStartTimeout_s);
	// Closing cancels old credits without falsely completing the inventory.
	// On reconnect, push chunks precede REGISTER_SPACE and cannot confirm pull mode.
	pushRegistrationOnReconnect_ = true;
	setMode(ConnectionMode::KILL);
}

void MasterConn::handleRegistrationAttempt() {
	if (!isConfigured()) { return; }
	if (registrationAttempts_ < kMaxRegistrationAttemptsToBeConsideredOldMaster) {
		if (registrationStatus_ == RegistrationStatus::kRegistrationRequested) {
			safs::log_warn(
			    "MasterConn: Master server did not answer the registration request; make sure Master is at least version {} (attempt {}/{})",
			    saunafsVersionToString(kFirstVersionWithClusterId), registrationAttempts_ + 1,
			    kMaxRegistrationAttemptsToBeConsideredOldMaster);
			++registrationAttempts_;
		}

		// Reconnection will be retried as usual
	} else {
		safs::log_warn("MasterConn: reached max registration attempts, considering old master");
		// Assume the master is not answering because it is an old version
		// The old protocol will be tried on the next reconnection
		isVersionLessThan5_ = true;
	}
}

int MasterConn::initConnect() {
	if (!isMasterAddressValid_) {
		uint32_t mip{};
		uint32_t bip{};
		uint16_t mport{};

		if (tcpresolve(gBindHostStr.c_str(), nullptr, &bip, nullptr, 1) < 0) { bip = 0; }

		bindHostAddress_.ip = bip;

		if (tcpresolve(masterHostStr_.c_str(), masterPortStr_.c_str(), &mip, &mport, 0) >= 0) {
			if (isLoopbackAddress(mip)) {
				safs::log_warn(
				    "Chunkserver loopback IP addresses are experimental; consider assigning an IP address to chunkserver (via /etc/hosts or some other way)");
			}
			address_.ip = mip;
			address_.port = mport;
			isMasterAddressValid_ = true;
		} else {
			safs::log_warn("MasterConn: can't resolve master host/port ({}:{})",
			               masterHostStr_, masterPortStr_);
			return -1;
		}
	}

	socketFD_ = tcpsocket();

	if (socketFD_ < 0) {
		safs::log_error_code(errno, "MasterConn: create socket error");
		return -1;
	}

	if (tcpnonblock(socketFD_) < 0) {
		safs::log_error_code(errno, "MasterConn: set nonblock error");
		tcpclose(socketFD_);
		socketFD_ = -1;
		return -1;
	}

	if (bindHostAddress_.ip > 0) {
		if (tcpnumbind(socketFD_, bindHostAddress_.ip, 0) < 0) {
			safs::log_error_code(errno, "MasterConn: can't bind socket to given ip");
			tcpclose(socketFD_);
			socketFD_ = -1;
			return -1;
		}
	}

	int status = tcpnumconnect(socketFD_, address_.ip, address_.port);

	if (status < 0) {
		safs::log_error_code(errno, "MasterConn: connect failed");
		tcpclose(socketFD_);
		socketFD_ = -1;
		isMasterAddressValid_ = false;
		return -1;
	}

	if (status == 0) {
		safs::log_info("MasterConn: connected to Master immediately: {}", address_.toString());
		onConnected();
	} else {
		mode_ = ConnectionMode::CONNECTING;
		safs::log_info("MasterConn: connecting to Master: {}", address_.toString());
	}

	return 0;
}

void MasterConn::connectTest() {
	int status = tcpgetstatus(socketFD_);

	if (status) {
		safs::log_error_code(errno, "MasterConn: connection failed");
		tcpclose(socketFD_);
		socketFD_ = -1;
		mode_ = ConnectionMode::FREE;
		isMasterAddressValid_ = false;
	} else {
		safs::log_info("MasterConn: connected to Master: {}", address_.toString());
		onConnected();
	}
}

void MasterConn::tlsHandshake() {
	sassert(mode_ == ConnectionMode::HANDSHAKE);

	int ret = SSL_connect(tlsSession_->session());

	if (ret == 1) {
		safs::log_info("TLS handshake completed with master from {}:{}", ipToString(address_.ip),
		               address_.port);
		lastRead_.reset();
		setMode(ConnectionMode::CONNECTED);
		sendRegister();
		return;
	}

	int err = SSL_get_error(tlsSession_->session(), ret);
	lastHandshakeError_ = err;

	if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
		safs::log_info("TLS handshake in progress with master from {}:{}: {}",
		               ipToString(address_.ip), address_.port, opensslErrorString(err));
		return;  // retry later
	}

	setMode(ConnectionMode::KILL);
	safs::log_err("TLS handshake failed: {}", opensslErrorString(err));
}

void MasterConn::onConnected() {
	assert(mode_ == ConnectionMode::CONNECTING);
	tcpnodelay(socketFD_);
	inputPacket_.reset();
	lastRead_.reset();
	lastWrite_.reset();

	tlsKeyFile_ = cfg_getstring("TLS_KEY_FILE", std::string(TlsSession::kNoFile));
	tlsCertFile_ = cfg_getstring("TLS_CERT_FILE", std::string(TlsSession::kNoFile));
	tlsCaCertFile_ = cfg_getstring("TLS_CA_CERT_FILE", std::string(TlsSession::kNoFile));

	if (isTlsEnabled()) {
		try {
			// Initialize a TLS session for the peer.
			tlsSession_ = std::make_unique<TlsSession>(socketFD_, false, tlsKeyFile_, tlsCertFile_,
			                                           tlsCaCertFile_, masterHostStr_);
			safs::log_info("initiating TLS handshake with SFS master");

			auto startTlsRequest = cstoma::startTls::build();
			ssize_t ret = ::write(socketFD_, startTlsRequest.data(), startTlsRequest.size());
			if (ret < 0) {
				safs::log_error_code(errno, "cannot transmit startTls request to SFS master");
				setMode(ConnectionMode::KILL);
				return;
			} else if (ret != static_cast<int>(startTlsRequest.size())) {
				safs::log_err(
				    "cannot transmit startTls request to SFS master: send(len={} ) returned {}",
				    startTlsRequest.size(), ret);
				setMode(ConnectionMode::KILL);
				return;
			}

			// Proceed to the handshake.
			setMode(ConnectionMode::HANDSHAKE);
			tlsHandshake();
		} catch (const Exception &ex) {
			safs::log_err("MasterConn: TLS handshake setup failed: {}", ex.what());
			setMode(ConnectionMode::KILL);
			return;
		}
	} else {
		setMode(ConnectionMode::CONNECTED);
		sendRegister();
	}
}

// Polling

void MasterConn::providePollDescriptors(std::vector<pollfd> &pdesc, bool doTerminate) {
	pDescPos_ = -1;

	if (mode_ == ConnectionMode::FREE || socketFD_ < 0) { return; }

	if (mode_ == ConnectionMode::CONNECTED) {
		if (!doTerminate && (jobPool_->getJobCount() < kMaxBackgroundJobsThreshold ||
		    replicationJobPool_->getJobCount() < kMaxBackgroundJobsThreshold)) {
			pdesc.emplace_back(socketFD_, POLLIN, 0);
			pDescPos_ = static_cast<int32_t>(pdesc.size() - 1);
		}
	}

	if (mode_ == ConnectionMode::HANDSHAKE) {
		// Let's proceed with the handshake even if doTerminate is true, to avoid leaving a
		// half-open connection. The handshake will be attempted to be completed, but if it fails,
		// the connection will be closed and the thread will be able to terminate.
		short event = 0;
		switch (lastHandshakeError_) {
		case SSL_ERROR_WANT_READ:
			event = POLLIN;
			break;
		case SSL_ERROR_WANT_WRITE:
			event = POLLOUT;
			break;
		default:
			event = POLLIN | POLLOUT;
			break;
		}
		pdesc.emplace_back(socketFD_, event, 0);
		pDescPos_ = static_cast<int32_t>(pdesc.size() - 1);
	}

	if (((mode_ == ConnectionMode::CONNECTED) && !isOutputQueueEmpty()) ||
	    mode_ == ConnectionMode::CONNECTING) {
		if (pDescPos_ >= 0) {
			pdesc[pDescPos_].events |= POLLOUT;
		} else {
			pdesc.emplace_back(socketFD_, POLLOUT, 0);
			pDescPos_ = static_cast<int32_t>(pdesc.size() - 1);
		}
	}
}

void MasterConn::handlePollErrors(const std::vector<pollfd> &pdesc) {
	// Check if the socket has been closed or has an error.
	if (pDescPos_ >= 0 && (pdesc[pDescPos_].revents & (POLLHUP | POLLERR))) {
		if (mode_ == ConnectionMode::CONNECTING) {
			connectTest();
		} else {
			setMode(ConnectionMode::KILL);
		}
	}
}

void MasterConn::servePoll(const std::vector<pollfd> &pdesc) {
	if (mode_ == ConnectionMode::CONNECTING) {
		// Check if the connection has been established.
		if (socketFD_ >= 0 && pDescPos_ >= 0 && (pdesc[pDescPos_].revents & POLLOUT)) {
			connectTest();
		}
	} else {
		if (pDescPos_ >= 0) {
			// Check if there is a TLS handshake in progress
			if (mode_ == ConnectionMode::HANDSHAKE &&
			    (pdesc[pDescPos_].revents & (POLLIN | POLLOUT))) {
				lastRead_.reset();
				lastWrite_.reset();
				tlsHandshake();
			}

			// Check if there is data to read from this connection
			if ((mode_ == ConnectionMode::CONNECTED) && (pdesc[pDescPos_].revents & POLLIN)) {
				lastRead_.reset();
				readFromSocket();
			}

			// Check if there is data to write to this connection
			if ((mode_ == ConnectionMode::CONNECTED) && (pdesc[pDescPos_].revents & POLLOUT)) {
				lastWrite_.reset();
				writeToSocket();
			}

			// Check if the connection has not been used for a while and should be closed
			if ((mode_ == ConnectionMode::CONNECTED) && lastRead_.elapsed_ms() > gTimeout_ms) {
				setMode(ConnectionMode::KILL);
			}

			// Keep the connection alive by sending a NOP packet
			if ((mode_ == ConnectionMode::CONNECTED) &&
			    lastWrite_.elapsed_ms() > (gTimeout_ms / 3) && isOutputQueueEmpty()) {
				createAttachedNoVersionPacket(ANTOAN_NOP, 0);
			}
		}
	}
}

void MasterConn::readFromSocket() {
	ActiveLoopWatchdog watchdog(std::chrono::milliseconds(20));

	watchdog.start();

	while (mode_ != ConnectionMode::KILL) {
		// If any job pool is too busy, do not read more data.
		if (jobPool_->getJobCount() >= kMaxBackgroundJobsThreshold ||
		    replicationJobPool_->getJobCount() >= kMaxBackgroundJobsThreshold) {
			return;
		}

		uint32_t bytesToRead = inputPacket_.bytesToBeRead();

		ssize_t ret = -1;
		if (tlsSession_) {
			ret = ::SSL_read(tlsSession_->session(), inputPacket_.pointerToBeReadInto(),
			                 static_cast<int>(bytesToRead));

			if (ret <= 0) {
				int err = ::SSL_get_error(tlsSession_->session(), static_cast<int>(ret));
				if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
					// Handshake/record layer needs more I/O; poll will drive it.
					return;
				}

				if (ret == 0) {
					safs::log_info("MasterConn(TLS): connection reset by Master: {}",
					               address_.toString());
					handleRegistrationAttempt();
					setMode(ConnectionMode::KILL);
					return;
				}

				safs::log_err("MasterConn(TLS): read error from {}: {}", address_.toString(),
				              opensslErrorString(err));
				setMode(ConnectionMode::KILL);
				return;
			}
		} else {
			ret = ::read(socketFD_, inputPacket_.pointerToBeReadInto(), bytesToRead);

			if (ret == 0) {
				safs::log_info("MasterConn: connection reset by Master: {}", address_.toString());
				handleRegistrationAttempt();
				setMode(ConnectionMode::KILL);
				return;
			}

			if (ret < 0) {
				if (errno != EAGAIN) {
					safs::log_error_code(errno, "MasterConn: read error from {}",
					                     address_.toString());
					setMode(ConnectionMode::KILL);
				}
				return;
			}
		}

		bytesIn_ += ret;

		try {
			inputPacket_.increaseBytesRead(ret);
		} catch (InputPacketTooLongException &ex) {
			safs::log_warn("MasterConn: reading from master: {}", ex.what());
			setMode(ConnectionMode::KILL);
			return;
		}

		if (ret == bytesToRead && !inputPacket_.hasData()) {
			continue;  // there might be more data to read in socket's buffer
		}

		if (!inputPacket_.hasData()) { return; }

		// We have a complete packet in the input buffer, let's process it.
		gotPacket(inputPacket_.getHeader(), inputPacket_.getData());

		inputPacket_.reset();

		if (watchdog.expired()) { break; }
	}
}

void MasterConn::writeToSocket() {
	ActiveLoopWatchdog watchdog(std::chrono::milliseconds(20));
	ssize_t bytesWritten{-1};

	watchdog.start();

	while (!isOutputQueueEmpty()) {
		auto &packets = nextOutputPacketQueue();
		OutputPacket &pack = packets.front();

		if (mode_ == ConnectionMode::CONNECTED && tlsSession_) {
			bytesWritten = ::SSL_write(tlsSession_->session(), pack.packet.data() + pack.bytesSent,
			                           static_cast<int>(pack.packet.size() - pack.bytesSent));
			if (bytesWritten <= 0) {
				int err = ::SSL_get_error(tlsSession_->session(), static_cast<int>(bytesWritten));
				if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
					// OpenSSL may have buffered data even though bytesSent is still zero.
					tlsWriteRetryQueue_ = &packets;
					return;
				}
				tlsWriteRetryQueue_ = nullptr;
				safs::log_err("MasterConn(TLS): write error to {}: {}", address_.toString(),
				              opensslErrorString(err));
				setMode(ConnectionMode::KILL);
				return;
			}
			tlsWriteRetryQueue_ = nullptr;
		} else {
			bytesWritten = ::write(socketFD_, pack.packet.data() + pack.bytesSent,
			                       pack.packet.size() - pack.bytesSent);

			if (bytesWritten < 0) {
				if (errno != EAGAIN) {
					safs::log_error_code(errno, "MasterConn: write to Master error: {}",
					                     address_.toString());
					setMode(ConnectionMode::KILL);
				}
				return;
			}
		}

		bytesOut_ += bytesWritten;
		pack.bytesSent += bytesWritten;

		if (pack.packet.size() != pack.bytesSent) { return; }

		packets.pop();

		if (watchdog.expired()) { break; }
	}
}

void MasterConn::gotPacket(PacketHeader header, const MessageBuffer &message) try {
	switch (header.type) {
	case ANTOAN_NOP:
		break;
	case ANTOAN_UNKNOWN_COMMAND:  // for future use
		break;
	case ANTOAN_BAD_COMMAND_SIZE:  // for future use
		break;
	case SAU_MATOCS_CREATE_CHUNK:
		createChunk(message);
		break;
	case SAU_MATOCS_CREATE_AND_LOCK_CHUNK:
		createAndLockChunk(message);
		break;
	case SAU_MATOCS_DELETE_CHUNK:
		deleteChunk(message);
		break;
	case SAU_MATOCS_PROBE_CHUNK:
		probeChunk(message);
		break;
	case SAU_MATOCS_SET_VERSION:
		setChunkVersion(message);
		break;
	case SAU_MATOCS_SET_VERSION_AND_LOCK:
		setChunkVersionAndLock(message);
		break;
	case SAU_MATOCS_LOCK_CHUNK:
		lockChunk(message);
		break;
	case SAU_MATOCS_UNLOCK_CHUNK:
		unlockChunk(message);
		break;
	case SAU_MATOCS_RELEASE_UNUSED_CHUNK_LOCK:
		releaseUnusedChunkLock(message);
		break;
	case SAU_MATOCS_DUPLICATE_CHUNK:
		duplicateChunk(message);
		break;
	case SAU_MATOCS_DUPLICATE_AND_LOCK_CHUNK:
		duplicateAndLockChunk(message);
		break;
	case SAU_MATOCS_REPLICATE_CHUNK:
		replicateChunk(message);
		break;
	case SAU_MATOCS_MAINTENANCE_FENCE:
		maintenanceFence(message);
		break;
	case SAU_MATOCS_TRUNCATE:
		truncateChunk(message);
		break;
	case SAU_MATOCS_DUPTRUNC_CHUNK:
		duplicateTruncateChunk(message);
		break;
	case SAU_MATOCS_REGISTER_HOST:
		onRegistered(message);
		break;
	case SAU_MATOCS_REQUEST_CHUNKSERVER_ID:
		sendChunkserverId(message);
		break;
	case SAU_MATOCS_CLUSTER_MEMBERS:
		receiveClusterSnapshot(message);
		break;
	case SAU_MATOCS_QUERY_CHUNKS:
		queryChunks(message);
		break;
	case SAU_MATOCS_REGISTER_CHUNKS_START:
		onRegisterChunksStart(message);
		break;
	case SAU_MATOCS_REGISTER_CHUNKS_CREDIT:
		onRegisterChunksCredit(message);
		break;
	default:
		safs::log_info("MasterConn: got unknown message (type: {}): {}", header.type,
		               address_.toString());
		setMode(ConnectionMode::KILL);
	}
} catch (IncorrectDeserializationException &e) {
	safs::log_info("MasterConn: got inconsistent message (type:{}, length:{}), {}, {}", header.type,
	               uint32_t(message.size()), e.what(), address_.toString());
	setMode(ConnectionMode::KILL);
}

// Chunk operations

void MasterConn::queryChunks(const std::vector<uint8_t> &data) {
	uint64_t generation{};
	std::vector<uint64_t> chunkIds;
	matocs::queryChunks::deserialize(data, generation, chunkIds);

	// Read before the lookups: a scan that ends in between still counts as running, so a part it
	// added right after a miss is never answered as absent.
	const bool scanEnded = !hddScansInProgress();

	std::vector<ChunkWithVersionAndType> foundChunks;
	std::vector<ChunkWithType> busyChunks;
	{
		std::lock_guard chunksMapLockGuard(gChunksMapMutex);
		for (const auto chunkId : chunkIds) {
			for (const auto &[chunkType, count] : gPresentChunkTypes) {
				auto chunkIter = gChunksMap.find(makeChunkKey(chunkId, chunkType));
				if (chunkIter == gChunksMap.end()) { continue; }

				IChunk *chunk = chunkIter->second.get();

				// Workers may change metadata while holding a part. Report only its
				// key until it is released; completed deletion is a genuine miss.
				if (chunk->state() != ChunkState::Available) {
					if (chunk->state() != ChunkState::Deleted) {
						busyChunks.emplace_back(chunkId, chunkType);
					}
					continue;
				}

				foundChunks.push_back(hddChunkRegistrationEntry(*chunk));

				// Do not mark query results as swept: no acknowledgement follows
				// this reply, so the master can discard it after its query
				// generation expires. The regular sweep will report it later;
				// duplicate location reports are safe.
			}
		}
	}

	// Prioritize discovery over the inventory backlog, for both metadata backends.
	createAttachedPriorityPacket(cstoma::queryChunks::build(
	    generation, chunkIds, foundChunks, busyChunks, static_cast<uint8_t>(scanEnded)));
}

void MasterConn::createChunk(const std::vector<uint8_t> &data) {
	uint64_t chunkId;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint32_t chunkVersion;

	matocs::createChunk::deserialize(data, chunkId, chunkType, chunkVersion);
	auto *outputPacket = new OutputPacket;
	cstoma::createChunk::serialize(outputPacket->packet, chunkId, chunkType, SAUNAFS_STATUS_OK);
	if (jobPool_) {
		job_create(*jobPool_, sauJobFinished(this), outputPacket, chunkId, chunkVersion, chunkType,
		           listenerId_);
	} else {
		safs::log_err("MasterConn::createChunk: jobPool is null.");
		delete outputPacket;
	}
}

void MasterConn::createAndLockChunk(const std::vector<uint8_t> &data) {
	uint64_t chunkId = 0;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint32_t chunkVersion = 0;

	matocs::createAndLockChunk::deserialize(data, chunkId, chunkType, chunkVersion);
	auto *outputPacket = new OutputPacket;
	cstoma::createChunk::serialize(outputPacket->packet, chunkId, chunkType, SAUNAFS_STATUS_OK);
	if (jobPool_) {
		job_create(*jobPool_, sauJobFinishedAndLock(this, chunkId, chunkType, chunkVersion),
		           outputPacket, chunkId, chunkVersion, chunkType, listenerId_);
	} else {
		safs::log_err("MasterConn::{}: jobPool is null.", __func__);
		delete outputPacket;
	}
}

void MasterConn::deleteChunk(const std::vector<uint8_t> &data) {
	uint64_t chunkId;
	uint32_t chunkVersion;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();

	matocs::deleteChunk::deserialize(data, chunkId, chunkType, chunkVersion);
	auto *outputPacket = new OutputPacket;
	cstoma::deleteChunk::serialize(outputPacket->packet, chunkId, chunkType, 0);
	if (maintenanceFenceRefuses()) {
		safs::log_info(
		    "delete of chunk {:016X} refused: another connection holds the maintenance fence",
		    chunkId);
		sauJobFinished(SAUNAFS_ERROR_NOTDONE, outputPacket);
		return;
	}
	if (jobPool_) {
		job_delete(*jobPool_, sauJobFinished(this), outputPacket, chunkId, chunkVersion, chunkType,
		           listenerId_);
	} else {
		safs::log_err("MasterConn::deleteChunk: jobPool is null.");
		delete outputPacket;
	}
}

void MasterConn::probeChunk(const std::vector<uint8_t> &data) {
	uint64_t chunkId;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();

	matocs::probeChunk::deserialize(data, chunkId, chunkType);
	if (!jobPool_) {
		safs::log_err("MasterConn::probeChunk: jobPool is null.");
		return;
	}
	// The reply is built after the job, so the version can travel with the status. A stale
	// socket drops it like every other late completion.
	auto version = std::make_shared<uint32_t>(0);
	auto finished = [this, active = callbackActive_, chunkId, chunkType, version](
	                    uint8_t status, void * /*extra*/) {
		if (*active && mode_ == ConnectionMode::CONNECTED) {
			createAttachedPacket(cstoma::probeChunk::build(chunkId, chunkType, *version, status));
		}
	};
	job_probe(*jobPool_, std::move(finished), nullptr, chunkId, chunkType, version, listenerId_);
}

void MasterConn::setChunkVersion(const std::vector<uint8_t> &data) {
	uint64_t chunkId;
	uint32_t chunkVersion;
	uint32_t newVersion;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();

	matocs::setVersion::deserialize(data, chunkId, chunkType, chunkVersion, newVersion);
	auto *outputPacket = new OutputPacket;
	cstoma::setVersion::serialize(outputPacket->packet, chunkId, chunkType, 0);
	if (jobPool_) {
		job_version(*jobPool_, sauJobFinishedAndFollowLock(this, chunkId, chunkType, newVersion),
		            outputPacket, chunkId, chunkVersion, chunkType, newVersion, listenerId_);
	} else {
		safs::log_err("MasterConn::setChunkVersion: jobPool is null.");
		delete outputPacket;
	}
}

void MasterConn::setChunkVersionAndLock(const std::vector<uint8_t> &data) {
	uint64_t chunkId = 0;
	uint32_t chunkVersion = 0;
	uint32_t newVersion = 0;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();

	matocs::setVersionAndLock::deserialize(data, chunkId, chunkType, chunkVersion, newVersion);
	auto *outputPacket = new OutputPacket;
	cstoma::setVersion::serialize(outputPacket->packet, chunkId, chunkType, 0);
	if (jobPool_) {
		job_version(*jobPool_, sauJobFinishedAndLock(this, chunkId, chunkType, newVersion),
		            outputPacket, chunkId, chunkVersion, chunkType, newVersion, listenerId_);
	} else {
		safs::log_err("MasterConn::{}: jobPool is null.", __func__);
		delete outputPacket;
	}
}

void MasterConn::lockChunk(const std::vector<uint8_t> &data) {
	uint64_t chunkId = 0;
	uint32_t chunkVersion = 0;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();

	// Today's lock names no version; a lock of the new kind names the version the part must hold
	PacketVersion packetVersion = 0;
	deserializePacketVersionNoHeader(data, packetVersion);
	const bool versioned = packetVersion == matocs::chunkLock::kWithChunkVersion;
	if (versioned) {
		matocs::chunkLock::deserialize(data, chunkId, chunkType, chunkVersion);
	} else {
		matocs::chunkLock::deserialize(data, chunkId, chunkType);
	}

	// A request that cannot be served is answered at once
	auto *chunkLockOutputPacket = new OutputPacket;
	cstoma::chunkLock::serialize(chunkLockOutputPacket->packet, chunkId, chunkType, 0);
	if (!jobPool_) {
		safs::log_err("MasterConn::{}: jobPool is null.", __func__);
		sauJobFinished(SAUNAFS_ERROR_NOTDONE, chunkLockOutputPacket);
		return;
	}
	const uint32_t ownerId = metadataServerId();
	if (!lockOwnerKnown(chunkId, chunkType, ownerId)) {
		sauJobFinished(SAUNAFS_ERROR_NOTDONE, chunkLockOutputPacket);
		return;
	}

	// A lock of the new kind is installed in a pool job that holds the part, so the connection
	// never waits behind a write; today's lock is installed here, as before
	auto install = [jobPool = jobPool_, notice = sauJobFinished(this), chunkId, chunkType, ownerId,
	                chunkVersion, listenerId = listenerId_,
	                epoch = jobPool_->lockConnectionEpoch(listenerId_)]() -> uint8_t {
		return installChunkLock(*jobPool, notice, chunkId, chunkType, ownerId, chunkVersion,
		                        listenerId, epoch);
	};
	if (versioned) {
		job_lock(*jobPool_, sauJobFinished(this), chunkLockOutputPacket, chunkId, chunkType,
		         chunkVersion, std::move(install), listenerId_);
	} else {
		sauJobFinished(install(), chunkLockOutputPacket);
	}
}

void MasterConn::unlockChunk(const std::vector<uint8_t> &data) {
	uint64_t chunkId = 0;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();

	matocs::chunkUnlock::deserialize(data, chunkId, chunkType);
	if (jobPool_) {
		jobPool_->eraseChunkLock(chunkId, chunkType, metadataServerId());
	} else {
		safs::log_err("MasterConn::{}: jobPool is null.", __func__);
	}
}

void MasterConn::releaseUnusedChunkLock(const std::vector<uint8_t> &data) {
	uint64_t chunkId = 0;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint32_t chunkVersion = 0;
	uint32_t lockId = 0;
	matocs::releaseUnusedChunkLock::deserialize(data, chunkId, chunkType, chunkVersion, lockId);
	if (!jobPool_) {
		safs::log_err("MasterConn::{}: jobPool is null.", __func__);
		return;
	}

	// Decided in arrival order, as the lock commands are: a request sent before a newer grant's
	// lock command is answered before that command installs anything
	const auto result =
	    jobPool_->releaseUnusedChunkLock(chunkId, chunkType, metadataServerId(), listenerId_);
	createAttachedPacket(cstoma::releaseUnusedChunkLock::build(
	    chunkId, chunkType, chunkVersion, lockId, static_cast<uint8_t>(result)));
}

void MasterConn::duplicateChunk(const std::vector<uint8_t> &data) {
	uint64_t newChunkId, oldChunkId;
	uint32_t newChunkVersion, oldChunkVersion;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();

	matocs::duplicateChunk::deserialize(data, newChunkId, newChunkVersion, chunkType, oldChunkId,
	                                    oldChunkVersion);
	auto *outputPacket = new OutputPacket;
	cstoma::duplicateChunk::serialize(outputPacket->packet, newChunkId, chunkType, 0);
	if (jobPool_) {
		job_duplicate(*jobPool_, sauJobFinished(this), outputPacket, oldChunkId, oldChunkVersion,
		              oldChunkVersion, chunkType, newChunkId, newChunkVersion, listenerId_);
	} else {
		safs::log_err("MasterConn::duplicateChunk: jobPool is null.");
		delete outputPacket;
	}
}

void MasterConn::duplicateAndLockChunk(const std::vector<uint8_t> &data) {
	uint64_t newChunkId, oldChunkId;
	uint32_t newChunkVersion, oldChunkVersion;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();

	matocs::duplicateAndLockChunk::deserialize(data, newChunkId, newChunkVersion, chunkType,
	                                           oldChunkId, oldChunkVersion);
	auto *outputPacket = new OutputPacket;
	cstoma::duplicateChunk::serialize(outputPacket->packet, newChunkId, chunkType, 0);
	if (jobPool_) {
		job_duplicate(*jobPool_,
		              sauJobFinishedAndLock(this, newChunkId, chunkType, newChunkVersion),
		              outputPacket, oldChunkId, oldChunkVersion, oldChunkVersion, chunkType,
		              newChunkId, newChunkVersion, listenerId_);
	} else {
		safs::log_err("MasterConn::{}: jobPool is null.", __func__);
		delete outputPacket;
	}
}

void MasterConn::truncateChunk(const std::vector<uint8_t> &data) {
	uint64_t chunkId;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint32_t version;
	uint32_t chunkLength;
	uint32_t newVersion;

	matocs::truncateChunk::deserialize(data, chunkId, chunkType, chunkLength, newVersion, version);
	auto *outputPacket = new OutputPacket;
	cstoma::truncate::serialize(outputPacket->packet, chunkId, chunkType, 0);
	if (jobPool_) {
		job_truncate(*jobPool_, sauJobFinishedAndFollowLock(this, chunkId, chunkType, newVersion),
		             outputPacket, chunkId, chunkType, version, newVersion, chunkLength,
		             listenerId_);
	} else {
		safs::log_err("MasterConn::truncateChunk: jobPool is null.");
		delete outputPacket;
	}
}

void MasterConn::duplicateTruncateChunk(const std::vector<uint8_t> &data) {
	uint64_t chunkId, copyChunkId;
	uint32_t chunkVersion, copyChunkVersion;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint32_t newLength;

	matocs::duptruncChunk::deserialize(data, copyChunkId, copyChunkVersion, chunkType, chunkId,
	                                   chunkVersion, newLength);
	auto *outputPacket = new OutputPacket;
	cstoma::duptruncChunk::serialize(outputPacket->packet, copyChunkId, chunkType, 0);
	if (jobPool_) {
		job_duptrunc(*jobPool_, sauJobFinished(this), outputPacket, chunkId, chunkVersion,
		             chunkVersion, chunkType, copyChunkId, copyChunkVersion, newLength,
		             listenerId_);
	} else {
		safs::log_err("MasterConn::duplicateTruncateChunk: jobPool is null.");
		delete outputPacket;
	}
}

void MasterConn::replicateChunk(const std::vector<uint8_t> &data) {
	uint64_t chunkId;
	ChunkPartType chunkType = slice_traits::standard::ChunkPartType();
	uint32_t chunkVersion;
	uint32_t sourcesBufferSize;
	const uint8_t *sourcesBuffer;

	matocs::replicateChunk::deserializePartial(data, chunkId, chunkVersion, chunkType,
	                                           sourcesBuffer);
	sourcesBufferSize = data.size() - (sourcesBuffer - data.data());

	auto *outputPacket = new OutputPacket;
	cstoma::replicateChunk::serialize(outputPacket->packet, chunkId, chunkType, SAUNAFS_STATUS_OK,
	                                  chunkVersion);
	safs::log_debug("cs.matocs.replicate {}", chunkId);

	if (maintenanceFenceRefuses()) {
		safs::log_info(
		    "replication of chunk {:016X} refused: another connection holds the maintenance fence",
		    chunkId);
		sauJobFinished(SAUNAFS_ERROR_NOTDONE, outputPacket);
	} else if (hddScansInProgress()) {
		// Disk scan in progress - replication is not possible
		sauJobFinished(SAUNAFS_ERROR_WAITING, outputPacket);
	} else {
		if (replicationJobPool_) {
			// If replication job pool is available, use it to handle the replication job
			job_replicate(*replicationJobPool_, sauJobFinished(this), outputPacket, chunkId,
			              chunkVersion, chunkType, sourcesBufferSize, sourcesBuffer, listenerId_);
		} else {
			safs::log_err("MasterConn::replicateChunk: replicationJobPool is null.");
			delete outputPacket;
		}
	}
}

void MasterConn::maintenanceFence(const std::vector<uint8_t> &data) {
	uint64_t epoch = 0;
	matocs::maintenanceFence::deserialize(data, epoch);

	// Only a metadata server that records copies by identity maintains behind a fence; a pool
	// without one is a released configuration.
	const auto fence = jobPool_ ? jobPool_->maintenanceFence() : nullptr;
	if (!identityProtocolSelected() || !fence || !fence->trackingEnabled()) {
		createAttachedPacket(cstoma::maintenanceFence::build(epoch, SAUNAFS_ERROR_ENOTSUP));
		return;
	}
	if (!fence->fence(epoch, fence->stamp(listenerId_))) {
		createAttachedPacket(cstoma::maintenanceFence::build(epoch, SAUNAFS_ERROR_WRONGVERSION));
		return;
	}

	// A pending older epoch of this connection is superseded by this one and answered so now, as
	// when another connection's fence supersedes it; nothing else would answer it.
	if (pendingFenceEpoch_ && *pendingFenceEpoch_ != epoch) {
		createAttachedPacket(
		    cstoma::maintenanceFence::build(*pendingFenceEpoch_, SAUNAFS_ERROR_WRONGVERSION));
	}
	// The ack waits for the replicate and delete jobs of other connections still running, so
	// it leaves from the loop (sendPendingMaintenanceFenceAck), never from this handler.
	pendingFenceEpoch_ = epoch;
}

void MasterConn::sendPendingMaintenanceFenceAck() {
	if (!pendingFenceEpoch_ || mode_ != ConnectionMode::CONNECTED) { return; }
	const auto &fence = jobPool_->maintenanceFence();
	const MaintenanceFence::Stamp stamp = fence->stamp(listenerId_);
	const uint64_t epoch = *pendingFenceEpoch_;

	// A newer fence took the pair meanwhile: this one is answered as superseded. The pair's
	// stamp is this connection's current one only while this connection holds the pair.
	const auto pair = fence->pair();
	if (!pair || pair->fenceEpoch != epoch || *pair != stamp) {
		createAttachedPacket(cstoma::maintenanceFence::build(epoch, SAUNAFS_ERROR_WRONGVERSION));
		pendingFenceEpoch_.reset();
		return;
	}

	if (fence->othersRunning(stamp)) { return; }
	createAttachedPacket(cstoma::maintenanceFence::build(epoch, SAUNAFS_STATUS_OK));
	pendingFenceEpoch_.reset();
}

bool MasterConn::maintenanceFenceRefuses() const {
	if (!jobPool_) { return false; }
	const auto &fence = jobPool_->maintenanceFence();
	return fence && fence->trackingEnabled() && !fence->admits(fence->stamp(listenerId_));
}

// Callbacks

std::function<void(uint8_t status, void *packet)> MasterConn::sauJobFinishedAndLock(
    MasterConn *masterConn, uint64_t chunkId, ChunkPartType chunkType, uint32_t chunkVersion) {
	return [masterConn, chunkId, chunkType, chunkVersion, ownerId = masterConn->metadataServerId(),
	        active = masterConn->callbackActive_](uint8_t status, void *packet) {
		if (!*active) {
			deletePacket(packet);
			return;
		}

		// After the original job is finished, the chunk lock is prepared; a refused lock fails
		// the command, as its reply is sent only now. This runs on the requesting socket's thread,
		// so that connection is still open.
		if (status == SAUNAFS_STATUS_OK) {
			auto &jobPool = *masterConn->jobPool_;
			jobPool.followChunkLockVersion(chunkId, chunkType, ownerId, chunkVersion);
			if (masterConn->lockOwnerKnown(chunkId, chunkType, ownerId)) {
				status = installChunkLock(jobPool, masterConn->sauJobFinished(masterConn), chunkId,
				                          chunkType, ownerId, chunkVersion, masterConn->listenerId_,
				                          std::nullopt);
			} else {
				status = SAUNAFS_ERROR_NOTDONE;
			}
		}
		// The original job's output packet is sent as the response to the master's request
		masterConn->sauJobFinished(status, packet);
	};
}

std::function<void(uint8_t status, void *packet)> MasterConn::sauJobFinishedAndFollowLock(
    MasterConn *masterConn, uint64_t chunkId, ChunkPartType chunkType, uint32_t newVersion) {
	return [masterConn, chunkId, chunkType, newVersion, ownerId = masterConn->metadataServerId(),
	        active = masterConn->callbackActive_](uint8_t status, void *packet) {
		if (!*active) {
			deletePacket(packet);
			return;
		}

		// The requester's lock of the part, if it holds one, moves to the version just written
		if (status == SAUNAFS_STATUS_OK) {
			masterConn->jobPool_->followChunkLockVersion(chunkId, chunkType, ownerId, newVersion);
		}
		masterConn->sauJobFinished(status, packet);
	};
}

bool MasterConn::lockOwnerKnown(uint64_t chunkId, ChunkPartType chunkType, uint32_t ownerId) {
	// Under several metadata servers a lock names the one that installed it; the configured
	// connection learns which server it reached from its discovery snapshot
	if (!jobPool_->identityMode() || ownerId != 0) { return true; }
	safs::log_warn(
	    "chunk lock refused: chunkId {:016X}, chunkType {}: the metadata server of {} is not "
	    "identified yet",
	    chunkId, chunkType.toString(), address_.toString());
	return false;
}

std::function<void(uint8_t status, void *packet)> MasterConn::sauJobFinished(
    MasterConn *masterConn) {
	return [masterConn, active = masterConn->callbackActive_](uint8_t status, void *packet) {
		if (*active) {
			masterConn->sauJobFinished(status, packet);
		} else {
			deletePacket(packet);
		}
	};
}

void MasterConn::sauJobFinished(uint8_t status, void *packet) {
	auto *outputPacket = static_cast<OutputPacket *>(packet);

	if (mode_ == ConnectionMode::CONNECTED) {
		cstoma::overwriteStatusField(outputPacket->packet, status);
		attachPacket(packet);
	} else {
		deletePacket(packet);
	}
}

// Termination

void MasterConn::closeSocketQuietly() {
	tlsWriteRetryQueue_ = nullptr;
	if (socketFD_ >= 0) {
		tcpclose(socketFD_);
		socketFD_ = -1;
		inputPacket_.reset();
	}

	// Freeing the session writes nothing to a socket that is already gone, so the peer sees the
	// same thing the released build showed it.
	tlsSession_.reset();
}

void MasterConn::releaseResources() {
	tlsWriteRetryQueue_ = nullptr;
	if (mode_ != ConnectionMode::FREE && mode_ != ConnectionMode::CONNECTING) {
		if (tlsSession_ != nullptr) {
			int ret = SSL_shutdown(tlsSession_->session());
			if (ret < 0) {
				safs::log_warn("TLS shutdown failed: {}",
				               opensslErrorString(SSL_get_error(tlsSession_->session(), ret)));
			}
			tlsSession_.reset();
			safs::log_info("TLS session closed.");
		}

		if (socketFD_ >= 0) {
			tcpclose(socketFD_);
			socketFD_ = -1;
			inputPacket_.reset();
		}
	}
}

void MasterConn::resetPackets() {
	tlsWriteRetryQueue_ = nullptr;
	inputPacket_.reset();
	decltype(outputPackets_){}.swap(outputPackets_);
	decltype(priorityOutputPackets_){}.swap(priorityOutputPackets_);
}

void MasterConn::requeueUnsentReports() {
	tlsWriteRetryQueue_ = nullptr;
	std::vector<ChunkWithVersionAndType> marks;
	while (!outputPackets_.empty()) {
		auto output = std::move(outputPackets_.front());
		outputPackets_.pop();

		if (output.packet.size() < PacketHeader::kSize) { continue; }
		PacketHeader header;
		deserializePacketHeader(output.packet, header);
		if (header.type != SAU_CSTOMA_CHUNK_LOST && header.type != SAU_CSTOMA_CHUNK_DAMAGED &&
		    header.type != SAU_CSTOMA_CHUNK_NEW) {
			continue;
		}

		// Put every entry back on its disk queue, including a packet the socket had begun to
		// send: a report that arrives twice is harmless, one that never arrives is not.
		const std::vector<uint8_t> payload(output.packet.begin() + PacketHeader::kSize,
		                                   output.packet.end());
		if (header.type == SAU_CSTOMA_CHUNK_NEW) {
			std::vector<ChunkWithVersionAndType> packetMarks;
			cstoma::chunkNew::deserialize(payload, packetMarks);
			marks.insert(marks.end(), packetMarks.begin(), packetMarks.end());
			continue;
		}

		std::vector<ChunkWithType> chunks;
		if (header.type == SAU_CSTOMA_CHUNK_LOST) {
			cstoma::chunkLost::deserialize(payload, chunks);
			for (const auto &chunk : chunks) { hddReportLostChunk(chunk.id, chunk.type); }
		} else {
			cstoma::chunkDamaged::deserialize(payload, chunks);
			for (const auto &chunk : chunks) { hddReportDamagedChunk(chunk.id, chunk.type); }
		}
	}

	// Prepending each packet as it is decoded would reverse their order.
	hddRequeueMarkReports(marks);
}
