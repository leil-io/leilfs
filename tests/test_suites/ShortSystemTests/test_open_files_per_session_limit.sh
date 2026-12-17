timeout_set 2 minutes

# A session may hold at most MAX_OPEN_FILES_PER_SESSION files open. At the limit, opening a file it
# does not hold, or creating one, fails with ENOMEM and creates nothing, while the files it holds
# can still be opened. Once files are closed and reported, opening works again, and a reload
# applies a new limit.

# start_holder and stop_holder hold files open and close them; count_open_files counts the open
# files of all sessions.
source "${SOURCE_DIR}/tests/tools/open_file_helpers.sh"

limit=100

MOUNTS=1 \
	USE_RAMDISK=YES \
	MASTER_EXTRA_CONFIG="MAX_OPEN_FILES_PER_SESSION = ${limit}" \
	MOUNT_EXTRA_CONFIG="sfsreportreservedperiod=1" \
	setup_local_empty_saunafs info

cd "${info[mount0]}"
echo "closed before the limit" > closed_file
# A closed file counts against the limit until the next report: wait for it, so the holder gets
# the whole limit.
assert_eventually_prints 0 count_open_files '30 seconds'

start_holder held "${limit}"

assert_matches 'Cannot allocate memory' "$(cat closed_file 2>&1 || true)"
assert_matches 'Cannot allocate memory' "$(touch new_file 2>&1 || true)"
assert_file_not_exists new_file
assert_success cat held/file_0

# A higher limit applies to the connected session after a reload.
sed -i -re "s/(MAX_OPEN_FILES_PER_SESSION).*/\1 = $((limit + 1))/" "${info[master_cfg]}"
saunafs_master_daemon reload
assert_eventually 'cat closed_file' '30 seconds'

stop_holder

assert_success touch new_file
assert_success cat closed_file
