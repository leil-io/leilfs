timeout_set '15 minutes'

# One mount holds open more files than the master's general packet limit (1000000 bytes, so
# 250000 inodes of 4 bytes) lets it report in CLTOMA_FUSE_RESERVED_INODES, but fewer than
# MAX_OPEN_FILES_PER_SESSION (1000000 by default). The master must accept the longer list. It
# learns about closed files only from that list, so closing one file while all the others stay open
# lowers the open file count only when the master accepts it. Closing every file proves less: the
# list is then empty, which any master accepts.
file_count=300000

# count_open_files counts the open files of all sessions. This test holds its files with its own
# holder, as creating this many takes longer than start_holder waits.
source "${SOURCE_DIR}/tests/tools/open_file_helpers.sh"

MOUNTS=1 \
	USE_RAMDISK=YES \
	MOUNT_EXTRA_CONFIG="sfsreportreservedperiod=1" \
	setup_local_empty_saunafs info

cd "${info[mount0]}"

ready_file="${TEMP_DIR}/files_open"
hold-open-files dir "${file_count}" "${ready_file}" &
holder_pid=$!

assert_eventually "test -e '${ready_file}'" '10 minutes'

assert_eventually_prints "${file_count}" count_open_files '2 minutes'
# Several reports go out meanwhile; each must keep every file open.
sleep 10
assert_equals "${file_count}" "$(count_open_files)"

# A second holder opens one more file and closes it, while the list stays too long for the general
# limit.
extra_ready_file="${TEMP_DIR}/extra_file_open"
hold-open-files extra_dir 1 "${extra_ready_file}" &
extra_holder_pid=$!
assert_eventually "test -e '${extra_ready_file}'" '1 minute'
assert_eventually_prints "$((file_count + 1))" count_open_files '2 minutes'

kill "${extra_holder_pid}"
extra_holder_status=0
wait "${extra_holder_pid}" || extra_holder_status=$?
assert_equals 0 "${extra_holder_status}"
assert_eventually_prints "${file_count}" count_open_files '2 minutes'

# Closing all the others releases them in bounded steps.
kill "${holder_pid}"
holder_status=0
wait "${holder_pid}" || holder_status=$?
assert_equals 0 "${holder_status}"

assert_eventually_prints 0 count_open_files '2 minutes'
