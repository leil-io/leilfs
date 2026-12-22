timeout_set 45 seconds

# A client gets the grant on a new chunk, cannot reach one of its chunkservers and gives up, so no
# write session ever ends the lock of the part there. The next writer of the file must still
# complete, without a metadata server restart.
#
# Only clients lose the chunkserver: it listens behind a relay the test stops, while the metadata
# server keeps its own connection to it. A failure that starts with "No verdict" means that the
# first client did not end this way, not that the next writer failed.
CHUNKSERVERS=3 \
	MOUNTS=2 \
	USE_RAMDISK=YES \
	CHUNKSERVER_EXTRA_CONFIG="LOG_FLUSH_ON = TRACE" \
	CHUNKSERVER_0_EXTRA_CONFIG="MAGIC_DEBUG_LOG = ${TEMP_DIR}/chunkserver_0.log" \
	CHUNKSERVER_1_EXTRA_CONFIG="MAGIC_DEBUG_LOG = ${TEMP_DIR}/chunkserver_1.log" \
	CHUNKSERVER_2_EXTRA_CONFIG="MAGIC_DEBUG_LOG = ${TEMP_DIR}/chunkserver_2.log" \
	MOUNT_EXTRA_CONFIG="sfscachemode=NEVER" \
	MOUNT_0_EXTRA_CONFIG="sfsioretries=3" \
	MASTER_CUSTOM_GOALS="10 ec21: \$ec(2,1)" \
	MASTER_EXTRA_CONFIG="OPERATIONS_DELAY_INIT = 0|OPERATIONS_DELAY_DISCONNECT = 0" \
	setup_local_empty_saunafs info
assert_success grep -q '^USE_CHUNKSERVER_SIDE_CHUNK_LOCK = 1' "${info[master_cfg]}"
source "${SOURCE_DIR}/tests/tools/chunk_lock_helpers.sh"
# Mount 0, the client that gives up, retries 3 times (sfsioretries) so it gives up in seconds

### Clients reach chunkserver 2 only through a relay

unreached_port=${info[chunkserver2_port]}
relay_start() {
	socat "TCP-LISTEN:${unreached_port},fork,reuseaddr" \
		"TCP:$(get_ip_addr):$((unreached_port + 1000))" &
	assert_success wait_for "nc -z $(get_ip_addr) ${unreached_port}" '15 seconds'
}
relay_stop() {
	pkill -f "TCP-LISTEN:${unreached_port}," || true
	assert_success wait_for "! nc -z $(get_ip_addr) ${unreached_port}" '15 seconds'
}
test_error_cleanup() {
	pkill -f "TCP-LISTEN:${unreached_port}," || true
}
trap test_error_cleanup EXIT

# The chunkserver registers its usual port and listens 1000 above it; the relay fills the gap
saunafs_chunkserver_daemon 2 stop
relay_start
LD_PRELOAD="${SAUNAFS_INSTALL_FULL_LIBDIR}/libredirect_bind.so" saunafs_chunkserver_daemon 2 start
saunafs_wait_for_all_ready_chunkservers

head -c $((SAUNAFS_BLOCK_SIZE * 16)) /dev/urandom > "${TEMP_DIR}/data"
mkdir "${info[mount0]}/dir"
assert_success leil setgoal ec21 "${info[mount0]}/dir"

### A client gets the grant on a new chunk, cannot reach chunkserver 2 and gives up

relay_stop
dd if="${TEMP_DIR}/data" of="${info[mount0]}/dir/file" bs=64K conv=fsync status=none \
	2>/dev/null &
first_writer=$!
if ! wait_for "! kill -0 ${first_writer} 2>/dev/null" '120 seconds'; then
	test_fail "No verdict: the first client did not give up its write within 120 s"
fi
if wait "${first_writer}"; then
	test_fail "No verdict: the first client wrote without reaching chunkserver 2"
fi

# Every chunkserver locked its part of the file's new chunk, chunkserver 2 included, and the
# metadata server ended the grant: from here on only a release of the lock unlocks the chunk
file="${info[mount1]}/dir/file"
chunk=$(first_chunk_id_of "${file}")
if [[ -z "${chunk}" ]]; then
	test_fail "No verdict: the first client left the file without a chunk"
fi
for csid in 0 1 2; do
	if ! chunk_lock_installed "${csid}" "${chunk}"; then
		test_fail "No verdict: chunkserver ${csid} installed no lock on chunk ${chunk}"
	fi
done
MESSAGE="No verdict: the first client's grant was not ended" \
	assert_success wait_for "chunk_unlock_in_changelog ${chunk}" '10 seconds'

### The relay is back, and another client writes the same file and completes

# The grant ended, so only a release of the lock lets this writer through, within seconds
relay_start
dd if="${TEMP_DIR}/data" of="${file}" bs=64K conv=notrunc,fsync status=none &
MESSAGE="The next writer of the file did not get through" wait_for_writer_success $! '60 seconds'
assert_files_equal "${TEMP_DIR}/data" "${file}"
test_error_cleanup
trap - EXIT
