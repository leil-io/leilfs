/*
   Copyright 2025      Leil Storage OÜ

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

#include "master/filesystem_operation_context.h"

#include <stdexcept>

#include "kv/itransaction.h"

FilesystemOperationContext::FilesystemOperationContext(
    std::unique_ptr<kv::IReadOnlyTransaction> txn)
    : roTransaction_(std::move(txn)), transactionType_(TransactionType::kReadOnly) {}

FilesystemOperationContext::FilesystemOperationContext(
    std::unique_ptr<kv::IReadWriteTransaction> txn)
    : rwTransaction_(std::move(txn)), transactionType_(TransactionType::kReadWrite) {}

FilesystemOperationContext::FilesystemOperationContext(
    FilesystemOperationContext &&other) noexcept = default;

FilesystemOperationContext &FilesystemOperationContext::operator=(
    FilesystemOperationContext &&other) noexcept {
	if (this == &other) { return *this; }
	if (transactionEffects_ != nullptr && !transactionEffectsFinished_) {
		transactionEffects_->finish(FilesystemTransactionOutcome::kAborted);
	}
	assert(deferredChangelogEntries_.empty() || !commitConfirmed_);

	chunkMutationCheck_ = std::move(other.chunkMutationCheck_);
	rwTransaction_ = std::move(other.rwTransaction_);
	roTransaction_ = std::move(other.roTransaction_);
	transactionType_ = other.transactionType_;
	nodeArena_ = std::move(other.nodeArena_);
	bucketRowCache_ = std::move(other.bucketRowCache_);
	deferChangelog_ = other.deferChangelog_;
	deferredChangelogEntries_ = std::move(other.deferredChangelogEntries_);
	groupCommitBatch_ = other.groupCommitBatch_;
	commitConfirmed_ = other.commitConfirmed_;
	versionstampedKeys_ = std::move(other.versionstampedKeys_);
	rememberedReads_ = std::move(other.rememberedReads_);
	transactionEffects_ = std::move(other.transactionEffects_);
	transactionEffectsFinished_ = other.transactionEffectsFinished_;

	other.transactionType_ = TransactionType::kNone;
	other.deferChangelog_ = false;
	other.groupCommitBatch_ = false;
	other.commitConfirmed_ = false;
	other.transactionEffectsFinished_ = true;
	return *this;
}

FilesystemOperationContext::~FilesystemOperationContext() {
	if (transactionEffects_ != nullptr && !transactionEffectsFinished_) {
		transactionEffects_->finish(FilesystemTransactionOutcome::kAborted);
	}
	assert(deferredChangelogEntries_.empty() || !commitConfirmed_);
}

bool FilesystemOperationContext::hasTransaction() const {
	return rwTransaction_ != nullptr || roTransaction_ != nullptr;
}

bool FilesystemOperationContext::hasReadWriteTransaction() const {
	return rwTransaction_ != nullptr;
}

kv::IReadOnlyTransaction *FilesystemOperationContext::getReadOnlyTransaction() const {
	if (rwTransaction_) {
		// Read-write transaction can be used as read-only
		return rwTransaction_.get();
	}

	return roTransaction_.get();
}

kv::IReadWriteTransaction *FilesystemOperationContext::getReadWriteTransaction() const {
	return rwTransaction_.get();
}

void FilesystemOperationContext::rememberRead(const kv::Key &key,
                                              std::optional<kv::Value> value) const {
	const auto entry = std::ranges::find(rememberedReads_, key, &RememberedRead::key);
	if (entry != rememberedReads_.end()) {
		entry->value = std::move(value);
		return;
	}
	rememberedReads_.push_back({.key = key, .value = std::move(value)});
}

const std::optional<kv::Value> *FilesystemOperationContext::rememberedRead(
    const kv::Key &key) const {
	if (versionstampWritten(key)) { return nullptr; }
	const auto entry = std::ranges::find(rememberedReads_, key, &RememberedRead::key);
	return entry != rememberedReads_.end() ? &entry->value : nullptr;
}

std::unique_ptr<kv::IReadWriteTransaction>
FilesystemOperationContext::releaseReadWriteTransaction() {
	if (rwTransaction_ != nullptr) { transactionType_ = TransactionType::kNone; }
	return std::move(rwTransaction_);
}

void FilesystemOperationContext::setTransactionEffects(
    std::unique_ptr<FilesystemTransactionEffects> effects) const {
	if (effects == nullptr) { throw std::invalid_argument("transaction effects must not be null"); }
	if (transactionEffects_ != nullptr || transactionEffectsFinished_) {
		throw std::logic_error("transaction effects already attached or finished");
	}
	transactionEffects_ = std::move(effects);
}

void FilesystemOperationContext::finishTransactionEffects(
    FilesystemTransactionOutcome outcome) const noexcept {
	if (transactionEffectsFinished_) { return; }
	if (transactionEffects_ != nullptr) { transactionEffects_->finish(outcome); }
	transactionEffectsFinished_ = true;
}

bool FilesystemOperationContext::commitTransaction() const {
	if (rwTransaction_ == nullptr) { return true; }
	const bool committed = rwTransaction_->commit();
	finishTransactionEffectsAfterCommit(committed);
	return committed;
}

void FilesystemOperationContext::finishTransactionEffectsAfterCommit(
    bool committed) const noexcept {
	if (committed) {
		finishTransactionEffects(FilesystemTransactionOutcome::kCommitted);
	} else if (rwTransaction_ != nullptr && rwTransaction_->commitOutcomeUnknown()) {
		finishTransactionEffects(FilesystemTransactionOutcome::kIndeterminate);
	} else {
		finishTransactionEffects(FilesystemTransactionOutcome::kAborted);
	}
}
