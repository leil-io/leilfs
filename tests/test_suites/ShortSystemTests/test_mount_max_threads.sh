timeout_set 2 minutes

# libfuse before 3.12 rejects max_threads during mount startup.
fuse_version=$(leil-mount --version | sed -n 's/^FUSE library version: //p')
if [[ "${fuse_version}" =~ ^3\.([0-9]+) ]] && (( ${BASH_REMATCH[1]} < 12 )); then
	echo "Skipping worker limit test with libfuse ${fuse_version}"
	test_end
fi

# A mount started with -o max_threads=2 can serve a create with one pending flock. With two
# pending flocks, the create must wait until the holder releases the lock.
CHUNKSERVERS=1 \
	MOUNTS=2 \
	USE_RAMDISK=YES \
	MOUNT_EXTRA_CONFIG="enablefilelocks=1" \
	FUSE_0_EXTRA_CONFIG="max_threads=2" \
	setup_local_empty_saunafs info

source "${SOURCE_DIR}/tests/tools/session_lock_helpers.sh"

# The holder runs on mount 1, so unlocking it needs no worker of mount 0.
assert_success touch "${info[mount1]}/lockfile"
lock_inode=$(stat -c %i "${info[mount1]}/lockfile")
lock_kinds[lockfile]=flock
session_lock_start_process lockfile 1 w holder
holder_pid="${lock_started_process}"
assert_eventually_prints 1 "session_lock_count ${info[matocl]} flock active ${lock_inode}"

# With one worker blocked, the other can still serve a create.
session_lock_start_process lockfile 0 w first_waiter
assert_eventually_prints 1 "session_lock_count ${info[matocl]} flock pending ${lock_inode}"
assert_success touch "${info[mount0]}/created_with_a_free_worker"

# The second waiter takes the last worker. An uncapped mount could still finish the create
# while both waiters are pending.
session_lock_start_process lockfile 0 w second_waiter
assert_eventually_prints 2 "session_lock_count ${info[matocl]} flock pending ${lock_inode}"
touch "${info[mount0]}/created_after_a_grant" &
create_pid=$!
wait_for '! kill -0 "${create_pid}" 2>/dev/null' "$(timeout_rescale_seconds 3) seconds" || true
assert_file_not_exists "${info[mount1]}/created_after_a_grant"

# Release the holder from mount 1 so the pending create can finish on mount 0.
assert_success kill -s SIGUSR1 "${holder_pid}"
wait "${create_pid}" || test_fail "the create waiting for a free worker failed"
assert_file_exists "${info[mount1]}/created_after_a_grant"
cleanup_session_locks
