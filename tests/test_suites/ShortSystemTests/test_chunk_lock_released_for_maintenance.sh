timeout_set 4 minutes 30 seconds

# A client leaves while the metadata server still waits for one chunkserver before it answers the
# client's requests to write, which leaves chunks whose parts stay locked although the client's
# grants ended. Such a chunk must still be maintained, each case on its own file and without a
# metadata server restart: (A) once its file is deleted, its parts leave the chunkservers; (B) once
# it loses a part, the part is rebuilt on another chunkserver.

# The left client's session must end within the test, so that its deleted file stops being
# reserved (kept for the session that still has it open). The chunk loop is what asks the
# chunkservers about the locks when no writer comes; its pass lasts 300 s by default, so the test
# shortens it.
master_config="OPERATIONS_DELAY_INIT = 0|OPERATIONS_DELAY_DISCONNECT = 0|SESSION_SUSTAIN_TIME = 60"
master_config+="|CHUNKS_LOOP_MIN_TIME = 10"

CHUNKSERVERS=4 \
	MOUNTS=2 \
	USE_RAMDISK=YES \
	CHUNKSERVER_EXTRA_CONFIG="LOG_FLUSH_ON = TRACE" \
	CHUNKSERVER_0_EXTRA_CONFIG="MAGIC_DEBUG_LOG = ${TEMP_DIR}/chunkserver_0.log" \
	CHUNKSERVER_1_EXTRA_CONFIG="MAGIC_DEBUG_LOG = ${TEMP_DIR}/chunkserver_1.log" \
	CHUNKSERVER_2_EXTRA_CONFIG="MAGIC_DEBUG_LOG = ${TEMP_DIR}/chunkserver_2.log" \
	MOUNT_EXTRA_CONFIG="sfscachemode=NEVER" \
	MASTER_CUSTOM_GOALS="10 ec21: \$ec(2,1)" \
	MASTER_EXTRA_CONFIG="${master_config}" \
	setup_local_empty_saunafs info
assert_success grep -q '^USE_CHUNKSERVER_SIDE_CHUNK_LOCK = 1' "${info[master_cfg]}"
source "${SOURCE_DIR}/tests/tools/chunk_lock_helpers.sh"
# For session_release_reserved_files, which counts the files reserved for open sessions
source "${SOURCE_DIR}/tests/tools/session_release_helpers.sh"

# This replaces the cleanup session_release_helpers.sh installs, so it runs that one too
test_error_cleanup() {
	resume_frozen_chunkserver 2>/dev/null || true
	session_release_cleanup KILL
}
trap test_error_cleanup EXIT

# Chunkserver 3 stays out until both chunks are locked, so the three parts of each chunk land on
# chunkservers 0 to 2 and case B has a chunkserver left to rebuild a part on
saunafs_chunkserver_daemon 3 stop
saunafs_wait_for_ready_chunkservers 3

head -c $((SAUNAFS_BLOCK_SIZE * 16)) /dev/urandom > "${TEMP_DIR}/data"
mkdir "${info[mount0]}/dir"
assert_success leil setgoal ec21 "${info[mount0]}/dir"
assert_success leil settrashtime 0 "${info[mount0]}/dir"

### A client leaves before its requests to write two files are answered

abandon_write_starts dir/file_a dir/file_b
chunk_a=${abandoned_chunks[0]}
chunk_b=${abandoned_chunks[1]}

### Case A: the file of chunk_a is deleted, and its parts leave the chunkservers

# The left client's session still holds file_a, so the unlink moves it to reserved; only when
# that session ends is the file removed and its chunk left without a file
rm -f "${info[mount1]}/dir/file_a"
assert_success wait_for '[[ "$(session_release_reserved_files)" == 0 ]]' '180 seconds'
if ! wait_for "[[ -z \"\$(chunk_part_files ${chunk_a} 0 1 2)\" ]]" '120 seconds'; then
	test_fail "parts of chunk ${chunk_a}, whose file is deleted, were still kept after 120 s"
fi

### Case B: chunk_b loses its part on chunkserver 0, and chunkserver 3 rebuilds it

saunafs_chunkserver_daemon 3 start
saunafs_wait_for_all_ready_chunkservers
saunafs_chunkserver_daemon 0 stop
saunafs_wait_for_ready_chunkservers 3
# The metadata server lists the new part only once it is complete; its file exists before that
if ! wait_for "leil fileinfo '${info[mount1]}/dir/file_b' | grep -q ':${info[chunkserver3_port]}'" \
	'120 seconds'; then
	test_fail "chunk ${chunk_b} lost a part and had none rebuilt after 120 s"
fi
trap - EXIT
