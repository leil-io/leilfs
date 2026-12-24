/*
   Copyright 2023      Leil Storage OÜ

   This file is part of LeilFS.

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

#pragma once

#include "common/platform.h"

#include "fdb/fdb.h"
#include "kv/itransaction.h"

namespace fdb {

/// Provides an implementation of a read-write transaction for FoundationDB, compatible with the
/// kv::IReadWriteTransaction interface, to be used with the kv::IKVEngine interface.
/// Wraps a fdb::Transaction to provide the necessary methods for key-value operations.
/// The adapter adds no guards to data operations: wrong-state calls (an absent backend
/// handle in the wrapped transaction) propagate std::logic_error from fdb::Transaction,
/// and backend failures throw the kv::TransactionError family, per the error-domain rules
/// in kv/ifuture.h. The diagnostic getApproximateSize() query is the deliberate exception:
/// it returns std::nullopt when no estimate can be reported.
class FDBTransaction final : public kv::IReadWriteTransaction {
public:
	/// Constructs a FDBTransaction wrapping a new fdb::Transaction on the given
	/// database (constructed in place: fdb::Transaction is non-movable because its
	/// futures hold pointers into it).
	/// @param db The database to create the wrapped transaction on; may be null,
	///   which yields a handle-less transaction (see operator bool).
	explicit FDBTransaction(fdb::DB *db) : tr_(db) {}

	/// True when the wrapped transaction has a backend handle to operate on.
	explicit operator bool() const { return static_cast<bool>(tr_); }

	// Non-copyable, non-movable (base class is non-movable)
	FDBTransaction(const FDBTransaction &) = delete;
	FDBTransaction &operator=(const FDBTransaction &) = delete;
	FDBTransaction(FDBTransaction &&) = delete;
	FDBTransaction &operator=(FDBTransaction &&) = delete;

	/// Default destructor. The members are RAII or simple.
	~FDBTransaction() = default;

	/// Retrieves the value for a given key.
	/// @param key The key to retrieve the value for.
	/// @return The value, or std::nullopt only when the key does not exist.
	/// @throws kv::RetryableTransactionError / kv::TransactionError on a backend failure.
	std::optional<kv::Value> get(const kv::Key &key) override;

	/// Retrieves the value for a given key without adding it to the
	/// transaction's read conflict range (snapshot read).
	/// @warning Snapshot reads do not participate in conflict checking and
	///          must not be used for correctness-critical read-modify-write
	///          logic. They are intended for advisory reads (e.g. observing
	///          a hot counter) where occasional anomalies are acceptable.
	/// @param key The key to retrieve the value for.
	/// @return The value, or std::nullopt only when the key does not exist.
	/// @throws kv::RetryableTransactionError / kv::TransactionError on a backend failure.
	std::optional<kv::Value> getSnapshot(const kv::Key &key) override;

	/// Retrieves the value for a given key asynchronously.
	/// @param key The key to retrieve the value for.
	/// @return A future that will contain the value when ready.
	/// @note The transaction must remain alive until the future's get() method is called.
	/// @note Backend failures are reported by the future's get() as
	///   kv::RetryableTransactionError / kv::TransactionError.
	std::unique_ptr<kv::IFuture> getAsync(const kv::Key &key) override;

	/// Retrieves the value for a given key asynchronously as a snapshot read.
	/// @see kv::IReadOnlyTransaction::getSnapshotAsync.
	std::unique_ptr<kv::IFuture> getSnapshotAsync(const kv::Key &key) override;

	/// Retrieves a range of keys and values
	/// @param start The starting key for the range.
	/// @param end The ending key for the range.
	/// @param limit The maximum number of key-value pairs to retrieve.
	/// @return The range result; empty only when no keys fall in the range.
	/// @throws kv::RetryableTransactionError / kv::TransactionError on a backend failure.
	kv::GetRangeResult getRange(const kv::KeySelector &start, const kv::KeySelector &end,
	                            int limit = kv::kDefaultGetRangeLimit) override;

	/// Retrieves a range of keys and values asynchronously.
	/// @param start The starting key for the range.
	/// @param end The ending key for the range.
	/// @param limit The maximum number of key-value pairs to retrieve.
	/// @return A future that will contain the range when ready.
	/// @note Backend failures are reported by the future's get() as
	///   kv::RetryableTransactionError / kv::TransactionError.
	/// @note The transaction must remain alive until the future's get() method is called.
	std::unique_ptr<kv::IRangeFuture> getRangeAsync(const kv::KeySelector &start,
	                                                const kv::KeySelector &end,
	                                                int limit = kv::kDefaultGetRangeLimit) override;

	/// Reads the bounded range in descending key order.
	/// @see kv::IReadOnlyTransaction::getRangeReverseAsync
	std::unique_ptr<kv::IRangeFuture> getRangeReverseAsync(
	    const kv::KeySelector &start, const kv::KeySelector &end,
	    int limit = kv::kDefaultGetRangeLimit) override;

	/// Sets a value for a given key.
	/// @param key The key to set the value for.
	/// @param value The value to set for the key.
	void set(const kv::Key &key, const kv::Value &value) override;

	/// Atomically adds a delta value to the existing value for a given key.
	/// @param key The key to add the delta to.
	/// @param delta The delta value to add (must be little-endian).
	void atomicAdd(const kv::Key &key, const kv::Value &delta) override;

	/// Atomically sets the value to max(existing, value) as little-endian unsigned
	/// integers (FDB MAX, not lexicographic BYTE_MAX). Conflict-free.
	/// @see kv::IReadWriteTransaction::atomicMax.
	void atomicMax(const kv::Key &key, const kv::Value &value) override;

	/// @see kv::IReadWriteTransaction::setVersionstampedValue
	void setVersionstampedValue(const kv::Key &key, const kv::Value &value,
	                            uint32_t versionstampOffset) override;

	/// Removes a key from the database.
	/// @param key The key to remove.
	void remove(const kv::Key &key) override;

	/// Removes a half-open key range [start, end) from the database.
	void removeRange(const kv::Key &start, const kv::Key &end) override;

	/// Adds a key to the transaction's read-conflict set without reading it,
	/// turning a blind write into a conflict-checked one.
	/// @see kv::IReadWriteTransaction::addReadConflictKey.
	void addReadConflictKey(const kv::Key &key) override;

	/// Commits the transaction, making all changes permanent.
	/// @return True if the commit succeeded and is durable, false on a backend failure.
	/// @throws std::logic_error when the wrapped transaction has no backend handle.
	bool commit() override;

	/// True when the wrapped transaction's last commit outcome is unknown (maybe
	/// committed). @see kv::IReadWriteTransaction::commitOutcomeUnknown.
	bool commitOutcomeUnknown() const override {
		return tr_.state() == TransactionState::kIndeterminate;
	}

	/// Submits the commit asynchronously and returns a pollable future.
	/// @throws std::logic_error when the wrapped transaction has no backend handle.
	std::unique_ptr<kv::ICommitFuture> commitAsync() override;

	/// Returns the committed version of the transaction, if available.
	std::optional<int64_t> getCommittedVersion() const override;

	/// Begins FDB-managed recovery (fdb_transaction_on_error) so this SAME transaction
	/// can be replayed with the backend's accumulating backoff. Resets mutationCount().
	/// @see kv::IReadWriteTransaction::recoverAsync for the full contract.
	std::unique_ptr<kv::IVoidFuture> recoverAsync(int backendErrorCode) override;

	/// Bounds the transaction's total blocking time (FDB TIMEOUT option); sticky across
	/// recoverAsync() retries. @see kv::IReadWriteTransaction::setTimeoutMs.
	void setTimeoutMs(int ms) override;

	/// Number of buffered mutations issued on this transaction so far.
	uint64_t mutationCount() const override { return mutationCount_; }

	/// Approximate byte size of the buffered writes so far (client-side estimate).
	/// @return The estimate, or std::nullopt when it cannot be reported. This diagnostic
	///   query deliberately does not throw for a missing backend handle.
	std::optional<uint64_t> getApproximateSize() const override;

	/// Returns the error state recorded by the wrapped transaction; see
	/// fdb::Transaction::error() for the sync/async distinction.
	fdb_error_t error() const { return tr_.error(); }

	/// TEST-ONLY: attaches a fault-injection script to the wrapped transaction.
	/// @see fdb::Transaction::setFaultInjection for the contract.
	void setFaultInjection(FaultInjection *fault) { tr_.setFaultInjection(fault); }

private:
	fdb::Transaction tr_;
	uint64_t mutationCount_{0};
};

}  // namespace fdb
