timeout_set '2 minutes'

# A and B hold goal-2 files; C is an empty spare. While B registers, repair
# asks B before copying, so C receives no copy of a file B already holds.
# Repair must still copy to C when B cannot cover the shortfall.

FILE_COUNT=10
disconnect_delay=$(timeout_rescale_seconds 180)

master_extra_config='CHUNK_REGISTRATION_CHUNKS_PER_SECOND = 100'
master_extra_config+='|CHUNK_REGISTRATION_BULK_SIZE = 1'
master_extra_config+='|CHUNK_REGISTRATION_MAX_BULKS_IN_FLIGHT_PER_CS = 1'
master_extra_config+='|CHUNKS_LOOP_MIN_TIME = 1|CHUNKS_LOOP_MAX_CPU = 90'
master_extra_config+='|ACCEPTABLE_DIFFERENCE = 1.0|OPERATIONS_DELAY_INIT = 0'
master_extra_config+="|OPERATIONS_DELAY_DISCONNECT = ${disconnect_delay}"

CHUNKSERVERS=3 \
	MOUNTS=1 \
	USE_RAMDISK=YES \
	AUTO_SHADOW_MASTER=NO \
	MASTER_EXTRA_CONFIG="${master_extra_config}" \
	CHUNKSERVER_EXTRA_CONFIG='MASTER_RECONNECTION_DELAY = 1' \
	MOUNT_EXTRA_CONFIG='sfscachemode=NEVER' \
	setup_local_empty_saunafs info

# Reuse the existing statistics probe to observe two completed maintenance
# passes, rather than assuming a sleep gave every chunk a chance to run.
wait_for_maintenance_passes() {
	PYTHONPATH="${SOURCE_DIR}/tests/tools" python3 - "$(get_ip_addr)" \
		"${info[matocl]}" "$(timeout_rescale_seconds 20)" <<'PY'
import sys
import time

from registration_space_proxy import maintenance_loop_end

host, port, timeout = sys.argv[1:]
previous = maintenance_loop_end(host, int(port))
deadline = time.monotonic() + float(timeout)
completed = 0

while completed < 2 and time.monotonic() < deadline:
    time.sleep(0.1)
    current = maintenance_loop_end(host, int(port))
    if current != previous:
        completed += 1
        previous = current

if completed != 2:
    raise RuntimeError(f"only {completed} maintenance passes completed")
print("MAINTENANCE_PASSES: 2", flush=True)
PY
}

chunk_on_server() {
	local csid="${1}" chunk_key="${2}" metadata
	metadata=$(find_chunkserver_metadata_chunks "${csid}" \
		-name "chunk_${chunk_key}${chunk_metadata_extension}")
	[[ -n "${metadata}" ]]
}

normal_chunks_on_spare() {
	local chunk_key count=0
	for chunk_key in "${normal_chunks[@]}"; do
		if chunk_on_server 2 "${chunk_key}"; then
			count=$((count + 1))
		fi
	done
	printf '%s\n' "${count}"
}

inventory_converged() {
	local i
	for ((i = 0; i < FILE_COUNT; ++i)); do
		[[ "$(count_registered_parts "${data_dir}/file_${i}")" -eq 2 ]] || return 1
	done
	[[ "$(count_registered_parts "${urgent_file}")" -eq 3 ]]
}

# Keep C empty so all initial replicas are placed on A (0) and B (1).
saunafs_chunkserver_daemon 2 stop
saunafs_wait_for_ready_chunkservers 2

data_dir="${info[mount0]}/goal2"
mkdir "${data_dir}"
assert_success saunafs setgoal 2 "${data_dir}"

normal_chunks=()
for ((i = 0; i < FILE_COUNT; ++i)); do
	file="${data_dir}/file_${i}"
	FILE_SIZE=4K file-generate "${file}"
	assert_eventually_equals 'echo 2' "count_registered_parts '${file}'"
	normal_chunks+=("$(saunafs fileinfo "${file}" | awk '$1 == "chunk" { print $3 }')")
done

urgent_file="${data_dir}/needs_third_copy"
FILE_SIZE=4K file-generate "${urgent_file}"
assert_eventually_equals 'echo 2' "count_registered_parts '${urgent_file}'"
urgent_chunk=$(saunafs fileinfo "${urgent_file}" | awk '$1 == "chunk" { print $3 }')

# B is offline, but C is fully registered and eligible to receive repair.
# The unexpired disconnect grace must preserve B's place in goal-2 files.
disconnect_start=$(date +%s)
saunafs_chunkserver_daemon 1 stop
saunafs_wait_for_ready_chunkservers 1
saunafs_chunkserver_daemon 2 start
saunafs_wait_for_ready_chunkservers 2
wait_for_chunkserver_pull_registration 2

assert_eventually_equals 'echo 1' "count_registered_parts '${data_dir}/file_0'"
assert_success wait_for_maintenance_passes
offline_copies=$(normal_chunks_on_spare)
echo "REPAIR_WHILE_B_OFFLINE: normal_copies_on_C=${offline_copies}"
assert_equals 0 "${offline_copies}"
assert_failure chunk_on_server 2 "${urgent_chunk}"

# Hold only B's inventory credits. Queries and space reports stay live.
get_next_port_number proxy_port
ready_marker="${TEMP_DIR}/gate-ready"
held_marker="${TEMP_DIR}/credits-held"
release_marker="${TEMP_DIR}/release-registration"
end_marker="${TEMP_DIR}/registration-ended"
query_marker="${TEMP_DIR}/query-forwarded"

python3 "${SOURCE_DIR}/tests/tools/registration_credit_gate.py" \
	--host "$(get_ip_addr)" --listen-port "${proxy_port}" --master-port "${info[matocs]}" \
	--initial-credits 0 --ready-marker "${ready_marker}" --held-marker "${held_marker}" \
	--release-marker "${release_marker}" --end-marker "${end_marker}" \
	--query-marker "${query_marker}" > "${TEMP_DIR}/registration-credit-gate.log" 2>&1 &
proxy_pid=$!
trap 'kill "${proxy_pid}" 2>/dev/null || true; wait "${proxy_pid}" 2>/dev/null || true' EXIT
assert_eventually 'test -f "${ready_marker}"'

add_lines_sfschunkserver_cfg_ "MASTER_HOST = $(get_ip_addr)|MASTER_PORT = ${proxy_port}" 1
saunafs_chunkserver_daemon 1 start
assert_eventually 'test -f "${held_marker}"'
saunafs_wait_for_all_ready_chunkservers
assert_failure test -f "${end_marker}"

# Inspect disk metadata directly, without discovering B's copies in the master.
for chunk_key in "${normal_chunks[@]}" "${urgent_chunk}"; do
	assert_success chunk_on_server 1 "${chunk_key}"
done

# One returning server cannot account for two missing copies. C must receive
# this genuinely needed third replica while B's inventory remains incomplete.
assert_success saunafs setgoal 3 "${urgent_file}"
MESSAGE='necessary repair onto C must continue while B registers' \
	assert_eventually 'chunk_on_server 2 "${urgent_chunk}"' '15 seconds'
echo 'REPAIR_REQUIRED_DURING_REGISTRATION: copy_on_C=1'
assert_success wait_for_maintenance_passes

elapsed=$(( $(date +%s) - disconnect_start ))
MESSAGE='the disconnect grace must still be active during the inventory hold' \
	assert_less_than "${elapsed}" "${disconnect_delay}"
assert_success kill -0 "${proxy_pid}"
assert_failure test -f "${end_marker}"

# B's answers show its unreported copies, so repair must not duplicate them on C.
copies_during_registration=$(normal_chunks_on_spare)
echo "REPAIR_WHILE_B_REGISTERING: normal_copies_on_C=${copies_during_registration}," \
	"elapsed=${elapsed}s"
saunafs fileinfo "${data_dir}/file_0" "${urgent_file}"
MESSAGE='repair must not copy replicas that B holds but has not reported' \
	assert_equals 0 "${copies_during_registration}"

# Allow maintenance to remove extra copies, then inspect inventory before reads.
touch "${release_marker}"
assert_eventually 'test -f "${end_marker}"'
assert_eventually 'inventory_converged' '15 seconds'
for ((i = 0; i < FILE_COUNT; ++i)); do
	assert_success check_file_chunk_inventory "${data_dir}/file_${i}" 1 2
done
assert_success check_file_chunk_inventory "${urgent_file}" 1 3

for ((i = 0; i < FILE_COUNT; ++i)); do
	assert_success file-validate "${data_dir}/file_${i}"
done
assert_success file-validate "${urgent_file}"
