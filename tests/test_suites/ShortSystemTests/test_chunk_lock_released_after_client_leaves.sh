# A client leaves while the metadata server still waits for one chunkserver before it answers the
# client's request to write, so no write session ever ends the locks of the parts. The next writer
# of the file must still complete, without a metadata server restart.
CHUNKSERVERS=3 \
	MOUNTS=2 \
	USE_RAMDISK=YES \
	CHUNKSERVER_EXTRA_CONFIG="LOG_FLUSH_ON = TRACE" \
	CHUNKSERVER_0_EXTRA_CONFIG="MAGIC_DEBUG_LOG = ${TEMP_DIR}/chunkserver_0.log" \
	CHUNKSERVER_1_EXTRA_CONFIG="MAGIC_DEBUG_LOG = ${TEMP_DIR}/chunkserver_1.log" \
	CHUNKSERVER_2_EXTRA_CONFIG="MAGIC_DEBUG_LOG = ${TEMP_DIR}/chunkserver_2.log" \
	MOUNT_EXTRA_CONFIG="sfscachemode=NEVER" \
	MASTER_CUSTOM_GOALS="10 ec21: \$ec(2,1)" \
	MASTER_EXTRA_CONFIG="OPERATIONS_DELAY_INIT = 0|OPERATIONS_DELAY_DISCONNECT = 0" \
	setup_local_empty_saunafs info
assert_success grep -q '^USE_CHUNKSERVER_SIDE_CHUNK_LOCK = 1' "${info[master_cfg]}"
source "${SOURCE_DIR}/tests/tools/chunk_lock_helpers.sh"

test_error_cleanup() {
	resume_frozen_chunkserver 2>/dev/null || true
}
trap test_error_cleanup EXIT

head -c $((SAUNAFS_BLOCK_SIZE * 16)) /dev/urandom > "${TEMP_DIR}/data"
mkdir "${info[mount0]}/dir"
assert_success leil setgoal ec21 "${info[mount0]}/dir"

### A client leaves before its request to write is answered

abandon_write_starts dir/file
file="${info[mount1]}/dir/file"

# The next write must meet the locked chunk, not a file that lost it
assert_equals "${abandoned_chunks[0]}" "$(first_chunk_id_of "${file}")"

### Another client writes the same file and completes

# The grant ended, so only a release of the locks lets this writer through, within seconds
dd if="${TEMP_DIR}/data" of="${file}" bs=64K conv=notrunc,fsync status=none &
MESSAGE="The next writer of the file did not get through" wait_for_writer_success $! '60 seconds'
assert_files_equal "${TEMP_DIR}/data" "${file}"
trap - EXIT
