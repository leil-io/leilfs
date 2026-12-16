timeout_set '2 minutes'

# B is the only destination for a replica it genuinely lacks. Hold its inventory
# after scanning completes: repair must not wait for the full registration.
# Existing replicas on B must survive any duplicate replication attempts.

FILE_COUNT=10
target_seed=123

master_extra_config='CHUNK_REGISTRATION_CHUNKS_PER_SECOND = 100'
master_extra_config+='|CHUNK_REGISTRATION_BULK_SIZE = 1'
master_extra_config+='|CHUNK_REGISTRATION_MAX_BULKS_IN_FLIGHT_PER_CS = 1'
master_extra_config+='|CHUNKS_LOOP_MIN_TIME = 1|CHUNKS_LOOP_MAX_CPU = 90'
# Isolate destination admission from the existing startup/disconnect delays.
master_extra_config+='|OPERATIONS_DELAY_INIT = 0|OPERATIONS_DELAY_DISCONNECT = 0'

CHUNKSERVERS=2 \
	DISK_PER_CHUNKSERVER=1 \
	MOUNTS=1 \
	USE_RAMDISK=YES \
	AUTO_SHADOW_MASTER=NO \
	MASTER_EXTRA_CONFIG="${master_extra_config}" \
	CHUNKSERVER_EXTRA_CONFIG='MASTER_RECONNECTION_DELAY = 1' \
	MOUNT_EXTRA_CONFIG='sfscachemode=NEVER' \
	setup_local_empty_saunafs info

chunk_data_path() {
	find_chunkserver_chunks "${1}" -name "chunk_${2}${chunk_data_extension}"
}

existing_replicas_unchanged() {
	local chunk_key data_path
	for chunk_key in "${existing_chunks[@]}"; do
		data_path=$(chunk_data_path 1 "${chunk_key}")
		[[ -n "${data_path}" ]] || return 1
		cmp "${snapshot_dir}/${chunk_key}" "${data_path}" || return 1
	done
}

target_replicated() {
	[[ -n "$(chunk_data_path 1 "${target_chunk}")" ]] || return 1
	[[ "$(count_registered_parts "${target_file}")" -eq 2 ]]
}

# Seed distinct contents on A (0) and B (1), so B has a nonempty inventory.
data_dir="${info[mount0]}/goal2"
mkdir "${data_dir}"
assert_success saunafs setgoal 2 "${data_dir}"

existing_chunks=()
for ((i = 0; i < FILE_COUNT; ++i)); do
	file="${data_dir}/existing_${i}"
	SEED=${i} FILE_SIZE=4K file-generate "${file}"
	assert_eventually_equals 'echo 2' "count_registered_parts '${file}'"
	existing_chunks+=("$(saunafs fileinfo "${file}" | awk '$1 == "chunk" { print $3 }')")
done

# Snapshot B's data after a clean stop has flushed its pending writes.
saunafs_chunkserver_daemon 1 stop
saunafs_wait_for_ready_chunkservers 1
snapshot_dir="${TEMP_DIR}/existing-replicas"
mkdir "${snapshot_dir}"

for chunk_key in "${existing_chunks[@]}"; do
	data_path=$(chunk_data_path 1 "${chunk_key}")
	assert_success test -n "${data_path}"
	assert_success cp "${data_path}" "${snapshot_dir}/${chunk_key}"
done

# This chunk is created while B is offline, so its second replica is truly absent.
target_file="${data_dir}/missing_replica"
expected_file="${TEMP_DIR}/expected-target"
SEED=${target_seed} FILE_SIZE=4K file-generate "${target_file}" "${expected_file}"
SEED=${target_seed} assert_success file-validate "${target_file}"
assert_equals 1 "$(count_registered_parts "${target_file}")"
target_chunk=$(saunafs fileinfo "${target_file}" | awk '$1 == "chunk" { print $3 }')
assert_failure test -n "$(chunk_data_path 1 "${target_chunk}")"

# Withhold inventory credits while allowing queries, space reports and repair.
get_next_port_number proxy_port
ready_marker="${TEMP_DIR}/gate-ready"
held_marker="${TEMP_DIR}/credits-held"
release_marker="${TEMP_DIR}/release-registration"
end_marker="${TEMP_DIR}/registration-ended"

python3 "${SOURCE_DIR}/tests/tools/registration_credit_gate.py" \
	--host "$(get_ip_addr)" --listen-port "${proxy_port}" --master-port "${info[matocs]}" \
	--initial-credits 0 --ready-marker "${ready_marker}" --held-marker "${held_marker}" \
	--release-marker "${release_marker}" --end-marker "${end_marker}" \
	> "${TEMP_DIR}/registration-credit-gate.log" 2>&1 &
proxy_pid=$!
trap 'kill "${proxy_pid}" 2>/dev/null || true; wait "${proxy_pid}" 2>/dev/null || true' EXIT
assert_eventually 'test -f "${ready_marker}"'

add_lines_sfschunkserver_cfg_ "MASTER_HOST = $(get_ip_addr)|MASTER_PORT = ${proxy_port}" 1
saunafs_chunkserver_daemon 1 start
peer_pid=$(saunafs_chunkserver_daemon 1 test | awk '/pid:/ { print $NF }')
assert_success test -n "${peer_pid}"
assert_eventually 'test -f "${held_marker}"'
saunafs_wait_for_all_ready_chunkservers

# This is a fully scanned, usable disk. Only the inventory transfer is held.
assert_eventually 'grep -Eq "chunkserver_1\[${peer_pid}\].*scanning disk .*: complete" "${ERROR_DIR}/syslog.log"'
assert_failure test -f "${end_marker}"
assert_success existing_replicas_unchanged

# Save the result instead of failing yet: after release, prove the same repair
# succeeds and verify data integrity before reporting the admission regression.
repair_before_inventory_complete=0
if wait_for 'target_replicated' "$(timeout_rescale '15 seconds')"; then
	repair_before_inventory_complete=1
fi

assert_success kill -0 "${proxy_pid}"
assert_failure test -f "${end_marker}"
assert_success existing_replicas_unchanged
echo "REPAIR_BEFORE_END: completed=${repair_before_inventory_complete}," \
	'scanning_complete=1, inventory_held=1, existing_data_preserved=1'
saunafs fileinfo "${target_file}"

# Registration completion must not be required to make the destination usable.
# This control also rules out a broken source, disk or repair configuration.
touch "${release_marker}"
assert_eventually 'test -f "${end_marker}"'
MESSAGE='the missing replica must be recoverable on the same destination' \
	assert_eventually 'target_replicated' '15 seconds'
assert_success existing_replicas_unchanged

# Check B's new replica directly, so a client read from A cannot hide corruption.
target_data_path=$(chunk_data_path 1 "${target_chunk}")
assert_success cmp -n 4096 "${expected_file}" "${target_data_path}"
for ((i = 0; i < FILE_COUNT; ++i)); do
	assert_success check_file_chunk_inventory "${data_dir}/existing_${i}" 1 2
	SEED=${i} assert_success file-validate "${data_dir}/existing_${i}"
done
assert_success check_file_chunk_inventory "${target_file}" 1 2
SEED=${target_seed} assert_success file-validate "${target_file}"
echo 'REPAIR_AFTER_END: copies=2, existing_data_preserved=1, target_data_valid=1'

MESSAGE='a scanned chunkserver must accept a missing replica before its inventory completes' \
	assert_equals 1 "${repair_before_inventory_complete}"
