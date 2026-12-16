timeout_set '3 minutes'

# Keep one parity fragment unreported while another is genuinely lost.
# Repair must progress without placing two different EC(3,2) fragments on the
# registering server. Count servers as well as fragments, then test two failures.

master_extra_config='CHUNK_REGISTRATION_CHUNKS_PER_SECOND = 100'
master_extra_config+='|CHUNK_REGISTRATION_BULK_SIZE = 1'
master_extra_config+='|CHUNK_REGISTRATION_MAX_BULKS_IN_FLIGHT_PER_CS = 1'
master_extra_config+='|CHUNKS_LOOP_MIN_TIME = 1|CHUNKS_LOOP_MAX_CPU = 90'
master_extra_config+='|OPERATIONS_DELAY_INIT = 0|OPERATIONS_DELAY_DISCONNECT = 0'
# Ordinary load balancing must not hide a placement mistake made by repair.
master_extra_config+='|ACCEPTABLE_DIFFERENCE = 1.0|LOAD_FACTOR_PENALTY = 0'

CHUNKSERVERS=6 \
	DISK_PER_CHUNKSERVER=1 \
	MOUNTS=1 \
	USE_RAMDISK=YES \
	AUTO_SHADOW_MASTER=NO \
	CHUNKSERVER_LABELS='0:dataa|1:datab|2:datac|3,4:parity|5:spare' \
	MASTER_CUSTOM_GOALS='10 ec32: $ec(3,2) {dataa datab datac parity parity}' \
	MASTER_EXTRA_CONFIG="${master_extra_config}" \
	CHUNKSERVER_EXTRA_CONFIG='MASTER_RECONNECTION_DELAY = 1' \
	CHUNKSERVER_5_EXTRA_CONFIG='HDD_LEAVE_SPACE_DEFAULT = 256MiB' \
	MOUNT_EXTRA_CONFIG='sfscachemode=NEVER,sfsioretries=1' \
	setup_local_empty_saunafs info

part_data_path() {
	find_chunkserver_chunks "${1}" \
		-name "chunk_ec2_${2}_of_3_2_${chunk_key}${chunk_data_extension}"
}

physical_layout() {
	local csid part data_path
	for ((csid = 0; csid < 6; ++csid)); do
		for ((part = 1; part <= 5; ++part)); do
			data_path=$(part_data_path "${csid}" "${part}")
			[[ -n "${data_path}" ]] && printf 'server=%s part=%s\n' "${csid}" "${part}"
		done
	done
	return 0
}

missing_part_repaired() {
	[[ -n "$(part_data_path "${returning_server}" 4)" || -n "$(part_data_path 5 4)" ]] \
		&& [[ "$(count_registered_parts "${target_file}")" -ge 4 ]]
}

distributed_inventory() {
	local inventory
	inventory=$(saunafs fileinfo "${target_file}") || return 1
	# All local servers share an IP; $3 includes the port and distinguishes them.
	awk '
		$1 == "copy" {
			copies++
			servers[$3] = 1
			for (i = 1; i < NF; ++i) {
				if ($i == "part") { parts[$(i + 1)]++ }
			}
		}
		END {
			if (copies != 5 || length(servers) != 5) { exit 1 }
			for (i = 1; i <= 5; ++i) {
				if (parts[i "/5"] != 1) { exit 1 }
			}
		}' <<< "${inventory}"
}

# Labels put the data fragments on servers 0-2 and the parity fragments on 3-4.
target_file="${info[mount0]}/target"
expected_file="${TEMP_DIR}/expected-target"
touch "${target_file}"
assert_success saunafs setgoal ec32 "${target_file}"
SEED=123 FILE_SIZE=768K file-generate "${target_file}" "${expected_file}"
assert_eventually 'distributed_inventory'
assert_success cmp "${expected_file}" "${target_file}"
chunk_key=$(saunafs fileinfo "${target_file}" | awk '$1 == "chunk" { print $3 }')
assert_success test -n "${chunk_key}"
for ((part = 1; part <= 3; ++part)); do
	assert_success test -n "$(part_data_path "$((part - 1))" "${part}")"
done

returning_server=3
lost_server=4
if [[ -n "$(part_data_path 3 4)" ]]; then
	returning_server=4
	lost_server=3
fi
assert_success test -n "$(part_data_path "${returning_server}" 5)"
assert_success test -n "$(part_data_path "${lost_server}" 4)"
echo "INITIAL_EC_LAYOUT: returning=${returning_server}, lost=${lost_server}"
physical_layout

# Pause maintenance while changing availability, so repair starts only after
# scanning has finished and both candidate destinations are ready.
add_lines_master_cfg_ 'OPERATIONS_DELAY_INIT = 3600'
saunafs_master_daemon reload
# Remove the empty destination before disconnecting either source: a maintenance
# pass admitted before the reload can still finish after it.
saunafs_chunkserver_daemon 5 stop
saunafs_chunkserver_daemon "${returning_server}" stop
saunafs_chunkserver_daemon "${lost_server}" stop
saunafs_wait_for_ready_chunkservers 3

original_part=$(part_data_path "${returning_server}" 5)
snapshot="${TEMP_DIR}/original-parity"
assert_success cp "${original_part}" "${snapshot}"

# Remove only the stopped server's target fragment, including its metadata.
# The returning server's different parity fragment remains intact on disk.
lost_files=()
while IFS= read -r lost_file; do
	lost_files+=("${lost_file}")
done < <(find_chunkserver_chunks "${lost_server}" -name "chunk_ec2_4_of_3_2_${chunk_key}.*")
assert_equals 2 "${#lost_files[@]}"
assert_success rm -- "${lost_files[@]}"

# Reuse the credit gate: queries and replication stay live, inventory stays held.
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

add_lines_sfschunkserver_cfg_ "MASTER_HOST = $(get_ip_addr)|MASTER_PORT = ${proxy_port}" \
	"${returning_server}"
saunafs_chunkserver_daemon "${returning_server}" start
peer_pid=$(saunafs_chunkserver_daemon "${returning_server}" test | awk '/pid:/ { print $NF }')
assert_success test -n "${peer_pid}"
assert_eventually 'test -f "${held_marker}"'
scan_pattern="chunkserver_${returning_server}\[${peer_pid}\].*scanning disk .*: complete"
assert_eventually 'grep -Eq "${scan_pattern}" "${ERROR_DIR}/syslog.log"'

# The spare reserves 256 MiB instead of the default 128 MiB. This makes its
# reported usage higher even though all test disks share one filesystem, so
# repair prefers the registering server. Both have ample capacity for a part.
add_lines_sfschunkserver_cfg_ 'LABEL = parity' 5
saunafs_chunkserver_daemon 5 start
saunafs_wait_for_ready_chunkservers 5
wait_for_chunkserver_pull_registration 5
assert_eventually_equals 'echo 3' "count_registered_parts '${target_file}'"
assert_success cmp "${snapshot}" "${original_part}"
assert_failure test -f "${query_marker}"

# No client reads occur in this window. Any discovery performed by repair itself
# is allowed; client discovery must not pre-populate its placement information.
add_lines_master_cfg_ 'OPERATIONS_DELAY_INIT = 0'
saunafs_master_daemon reload
MESSAGE='the genuinely missing parity fragment must be repaired before inventory completion' \
	assert_eventually 'missing_part_repaired' '15 seconds'
assert_success kill -0 "${proxy_pid}"
assert_failure test -f "${end_marker}"
assert_success cmp "${snapshot}" "${original_part}"

colocated=0
[[ -n "$(part_data_path "${returning_server}" 4)" ]] && colocated=1
echo "EC_REPAIR_BEFORE_END: completed=1, colocated=${colocated}, original_data_preserved=1"
physical_layout
saunafs fileinfo "${target_file}"

# Check whether completed inventory and ordinary cleanup restore five failure
# domains. Save the outcome so the data and two-server-failure checks run too.
touch "${release_marker}"
assert_eventually 'test -f "${end_marker}"'

# Observe completed maintenance passes before accepting the layout. Otherwise a
# transient good layout could pass just before cleanup deletes the spare's copy.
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
print("MAINTENANCE_PASSES_AFTER_END: 2", flush=True)
PY

distributed=0
if wait_for 'distributed_inventory' "$(timeout_rescale '15 seconds')"; then
	distributed=1
fi
echo "EC_LAYOUT_AFTER_END: five_distinct_servers=${distributed}"
physical_layout
saunafs fileinfo "${target_file}"
assert_success cmp "${expected_file}" "${target_file}"
echo 'EC_DATA_BEFORE_FAILURES: valid=1'

# Stop maintenance before failing the returning server and one data server.
# EC(3,2) must still read after any two server failures, without repair or cache
# hiding a loss of failure domains. Reconnect the mount only to clear its cache.
add_lines_master_cfg_ 'OPERATIONS_DELAY_INIT = 3600'
saunafs_master_daemon reload
saunafs_mount_unmount 0
saunafs_chunkserver_daemon "${returning_server}" stop
saunafs_chunkserver_daemon 0 stop
saunafs_wait_for_ready_chunkservers 3
saunafs_mount_start 0

read_status=0
timeout "$(timeout_rescale_seconds 10)s" cmp "${expected_file}" "${target_file}" \
	|| read_status=${?}
echo "EC_READ_AFTER_TWO_FAILURES: status=${read_status}"

MESSAGE='repair must preserve distinct servers for different EC fragments' \
	assert_equals 0 "${colocated}"
MESSAGE='completed inventory must restore five distinct EC fragment locations' \
	assert_equals 1 "${distributed}"
MESSAGE='EC(3,2) must preserve data after two server failures' \
	assert_equals 0 "${read_status}"
