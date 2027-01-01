timeout_set '5 minutes'

# The MDS backend owns its discovery policy rather than using the master's guard.
if [[ "${METADATA_BACKEND:-FILE}" == FDB ]]; then test_end; fi

# @generator
# _wrapper() {
#     local goal retries failed=0
#     for goal in 2 ec21; do
#         for retries in 1 30; do
#             @callback@ "SCAN_WRITE_GOAL=${goal} SCAN_WRITE_RETRIES=${retries} SCAN_WRITE_REDUNDANCY=0"
#             if (( status != 0 )); then failed=1; fi
#         done
#         @callback@ "SCAN_WRITE_GOAL=${goal} SCAN_WRITE_RETRIES=1 SCAN_WRITE_REDUNDANCY=1"
#         if (( status != 0 )); then failed=1; fi
#     done
#     status=${failed}
# }
# @endgenerator

# A returning peer's unfinished scan must not indefinitely prevent a degraded
# write that succeeds while that peer is offline, subject to REDUNDANCY_LEVEL.
part_count=2
if [[ "${SCAN_WRITE_GOAL}" == ec21 ]]; then part_count=3; fi
returning_peer=$((part_count - 1))
known_parts=$((part_count - 1))
master_extra_config="REDUNDANCY_LEVEL = ${SCAN_WRITE_REDUNDANCY}"
master_extra_config+='|OPERATIONS_DELAY_INIT = 3600|OPERATIONS_DELAY_DISCONNECT = 3600'

CHUNKSERVERS="${part_count}" \
	MOUNTS=2 \
	USE_RAMDISK=YES \
	AUTO_SHADOW_MASTER=NO \
	MASTER_CUSTOM_GOALS='10 ec21: $ec(2,1)' \
	MASTER_EXTRA_CONFIG="${master_extra_config}" \
	CHUNKSERVER_EXTRA_CONFIG='MASTER_RECONNECTION_DELAY = 1' \
	MOUNT_EXTRA_CONFIG="sfscachemode=NEVER,sfsioretries=${SCAN_WRITE_RETRIES}" \
	setup_local_empty_saunafs info

target_dir="${info[mount0]}/data"
mkdir "${target_dir}"
assert_success saunafs setgoal "${SCAN_WRITE_GOAL}" "${target_dir}"

# Separate files ensure the offline write does not remove the need for the
# scanning case's first version increase. An independent mount verifies bytes
# even when the writer records the expected error at REDUNDANCY_LEVEL=1.
offline_target="${target_dir}/offline"
scanning_target="${target_dir}/scanning"
offline_observer="${info[mount1]}/data/offline"
scanning_observer="${info[mount1]}/data/scanning"
for target in "${offline_target}" "${scanning_target}"; do
	FILE_SIZE=1M file-generate "${target}"
	assert_eventually_equals "echo ${part_count}" "count_registered_parts '${target}'"
done

cp "${offline_target}" "${TEMP_DIR}/offline-expected"
cp "${scanning_target}" "${TEMP_DIR}/scanning-expected"
if (( SCAN_WRITE_REDUNDANCY == 0 )); then
	for expected in offline-expected scanning-expected; do
		assert_success dd if=/dev/zero of="${TEMP_DIR}/${expected}" bs=4096 count=1 \
			conv=notrunc status=none
	done
fi

write_first_block() {
	if (( SCAN_WRITE_REDUNDANCY == 0 )); then
		assert_success dd if=/dev/zero of="${1}" bs=4096 count=1 \
			conv=notrunc,fsync status=none
	else
		assert_failure dd if=/dev/zero of="${1}" bs=4096 count=1 \
			conv=notrunc,fsync status=none
	fi
}

initial_chunk=$(saunafs fileinfo "${scanning_target}" | awk '/chunk 0:/ {print $3}')
initial_chunk_id=${initial_chunk%%_*}
initial_version=${initial_chunk##*_}
scanning_part=$(find_chunkserver_metadata_chunks "${returning_peer}" -name "*_${initial_chunk}.met")
assert_success test -n "${scanning_part}"
scan_directory=$(dirname "${scanning_part}")

# Keep the master running throughout. With C offline, A alone is writable at
# REDUNDANCY_LEVEL=0. No spare chunkserver can repair the files in the meantime.
saunafs_chunkserver_daemon "${returning_peer}" stop
for target in "${offline_target}" "${scanning_target}"; do
	assert_eventually_equals "echo ${known_parts}" "count_registered_parts '${target}'"
done

echo 'DEGRADED_SCAN_WRITE: writing while C is offline'
write_first_block "${offline_target}"
assert_files_equal "${TEMP_DIR}/offline-expected" "${offline_observer}"

# Hold C before it opens the target's chunk directory, leaving that copy
# unreported while the connection and query handlers continue running.
hold_file="${TEMP_DIR}/hold-scan"
touch "${hold_file}"
trap 'rm -f "${hold_file}"' EXIT
HOLD_CHUNK_SCAN_PATH="${scan_directory}/" \
	HOLD_CHUNK_SCAN_FILE="${hold_file}" \
	LD_PRELOAD="${SAUNAFS_INSTALL_FULL_LIBDIR}/libhold_chunk_scan.so" \
	saunafs_chunkserver_daemon "${returning_peer}" start

assert_eventually 'test -f "${hold_file}.held"'
peer_pid=$(saunafs_chunkserver_daemon "${returning_peer}" test | awk '/pid:/ {print $NF}')
assert_success test -n "${peer_pid}"

peer_log_contains() {
	grep -Eq "chunkserver_${returning_peer}\[${peer_pid}\].*${1}" "${ERROR_DIR}/syslog.log"
}

assert_eventually 'peer_log_contains "MasterConn: registered to MDS"'
assert_equals "${known_parts}" "$(count_registered_parts "${scanning_observer}")"
assert_failure peer_log_contains 'master-driven chunk registration complete'

# The scan wait must fit in one request, including with a single client retry.
# Configured redundancy must still refuse both writes without changing any bytes.
echo 'DEGRADED_SCAN_WRITE: writing while C is connected and scanning'
write_started=$(date +%s)
write_first_block "${scanning_target}"
echo "DEGRADED_SCAN_WRITE: completed in $(($(date +%s) - write_started)) seconds"

assert_success test -f "${hold_file}"
assert_failure peer_log_contains 'master-driven chunk registration complete'
assert_files_equal "${TEMP_DIR}/scanning-expected" "${scanning_observer}"

current_chunk=$(saunafs fileinfo "${scanning_observer}" | awk '/chunk 0:/ {print $3}')
assert_equals "${initial_chunk_id}" "${current_chunk%%_*}"
version_increase=$((SCAN_WRITE_REDUNDANCY == 0))
assert_equals "$((16#${initial_version} + version_increase))" "$((16#${current_chunk##*_}))"

# A late old-version copy must not replace the updated copy on A. Repair is
# delayed so that it cannot hide a version rollback or repair the fixture first.
rm "${hold_file}"
assert_eventually 'peer_log_contains "scanning disk .*: complete"'
assert_eventually 'peer_log_contains "master-driven chunk registration complete"'
assert_equals "${current_chunk}" \
	"$(saunafs fileinfo "${scanning_observer}" | awk '/chunk 0:/ {print $3}')"
expected_parts=$((part_count - version_increase))
assert_equals "${expected_parts}" "$(count_registered_parts "${scanning_observer}")"
assert_files_equal "${TEMP_DIR}/scanning-expected" "${scanning_observer}"
assert_files_equal "${TEMP_DIR}/offline-expected" "${offline_observer}"
echo "DEGRADED_SCAN_WRITE: goal=${SCAN_WRITE_GOAL} retries=${SCAN_WRITE_RETRIES} redundancy=${SCAN_WRITE_REDUNDANCY} passed"
