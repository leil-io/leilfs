timeout_set '4 minutes'

# Two upgraded servers satisfy goal 2 while a real 4.1.0 server keeps an old
# extra replica unreported. Its late report must cause physical stale-copy
# deletion, preserving the current replicas and the file's overwritten data.
if [[ "${METADATA_BACKEND:-FILE}" == FDB ]]; then test_end; fi

create_bdb_name_storage_entry_() {
	echo 'USE_BDB_FOR_NAME_STORAGE = 0'
}

# Pause maintenance until the controlled version change has completed.
master_extra_config='OPERATIONS_DELAY_INIT = 3600|OPERATIONS_DELAY_DISCONNECT = 3600'
master_extra_config+='|CHUNKS_LOOP_MIN_TIME = 1|CHUNKS_LOOP_MAX_CPU = 90'
master_extra_config+='|ACCEPTABLE_DIFFERENCE = 1.0|USE_CHUNKSERVER_SIDE_CHUNK_LOCK = 0'

CHUNKSERVERS=3 \
	DISK_PER_CHUNKSERVER=1 \
	MOUNTS=2 \
	USE_RAMDISK=YES \
	AUTO_SHADOW_MASTER=NO \
	START_WITH_LEGACY_SAUNAFS=YES \
	MASTER_EXTRA_CONFIG="${master_extra_config}" \
	CHUNKSERVER_EXTRA_CONFIG='MASTER_RECONNECTION_DELAY = 1' \
	MOUNT_EXTRA_CONFIG='sfscachemode=NEVER,sfsioretries=1' \
	setup_local_empty_saunafs info

# Upgrade only the master, two storage servers and both mounts. Server 2 and
# its eventual delete acknowledgement come from the actual legacy executable.
saunafs_master_daemon restart
for csid in 0 1; do
	saunafs_chunkserver_daemon "${csid}" restart
done
for mount_id in 0 1; do
	saunafs_mount_unmount "${mount_id}"
	saunafs_mount_start "${mount_id}"
done
saunafs_wait_for_all_ready_chunkservers

target_dir="${info[mount0]}/legacy_cleanup"
target_file="${target_dir}/target"
observer_file="${info[mount1]}/legacy_cleanup/target"
mkdir "${target_dir}"
assert_success saunafs setgoal 3 "${target_dir}"
FILE_SIZE=1M file-generate "${target_file}"
assert_eventually_equals 'echo 3' "count_registered_parts '${target_file}'"

chunk_key() {
	saunafs fileinfo "${target_file}" | awk '/chunk 0:/ { print $3; exit }'
}

physical_copy() {
	local csid=${1} key=${2}
	# Include legacy disk formats as well as today's separate metadata/data files.
	find "$(get_chunkserver_hdds_ "${csid}")" -type f -name "chunk_${key}.*"
}

original_key=$(chunk_key)
assert_success test -n "${original_key}"
original_version=$((16#${original_key##*_}))
for csid in 0 1 2; do
	assert_eventually 'test -n "$(physical_copy "${csid}" "${original_key}")"'
done
cp "${observer_file}" "${TEMP_DIR}/expected"
dd if=/dev/zero of="${TEMP_DIR}/expected" bs=4096 count=1 conv=notrunc status=none

# Remove the legacy peer from the known inventory before reducing the goal.
# Its physical replica stays at N; the two current peers now satisfy goal 2.
saunafsXX_chunkserver_daemon 2 stop
assert_eventually_equals 'echo 2' "count_registered_parts '${target_file}'"
assert_success saunafs setgoal 2 "${target_file}"
mapfile -t legacy_files < <(physical_copy 2 "${original_key}")
assert_less_than 0 "${#legacy_files[@]}"
sha256sum "${legacy_files[@]}" > "${TEMP_DIR}/legacy-copy.sha256"

get_next_port_number proxy_port
prefix="${TEMP_DIR}/legacy-cleanup"
python3 "${SOURCE_DIR}/tests/tools/registration_legacy_cleanup_proxy.py" \
	--host "$(get_ip_addr)" --listen-port "${proxy_port}" --master-port "${info[matocs]}" \
	--target-chunk "0x${original_key%%_*}" --expected-version "${original_version}" \
	--prefix "${prefix}" > "${prefix}.log" 2>&1 &
proxy_pid=$!
trap 'kill "${proxy_pid}" 2>/dev/null || true; wait "${proxy_pid}" 2>/dev/null || true' EXIT
assert_eventually 'test -f "${prefix}-ready"'

add_lines_sfschunkserver_cfg_ "MASTER_HOST = $(get_ip_addr)|MASTER_PORT = ${proxy_port}" 2
saunafsXX_chunkserver_daemon 2 start
legacy_pid=$(saunafsXX_chunkserver_daemon 2 test | awk '/pid:/ { print $NF }')
assert_eventually 'test -f "${prefix}-legacy-host" && test -f "${prefix}-target-held" && test -f "${prefix}-space-held"'
assert_equals 2 "$(count_registered_parts "${target_file}")"

# This is the regression assertion: the old peer's incomplete inventory must
# not block a version move on the two known, fully redundant destinations.
assert_success dd if=/dev/zero of="${target_file}" bs=4096 count=1 \
	conv=notrunc,fsync status=none
current_key=$(chunk_key)
assert_equals "${original_key%%_*}" "${current_key%%_*}"
assert_equals "$((original_version + 1))" "$((16#${current_key##*_}))"
assert_files_equal "${TEMP_DIR}/expected" "${observer_file}"
assert_success sha256sum --check "${TEMP_DIR}/legacy-copy.sha256"
for csid in 0 1; do
	assert_eventually 'test -n "$(physical_copy "${csid}" "${current_key}")"'
done
assert_failure test -f "${prefix}-space-forwarded"
assert_success kill -0 "${proxy_pid}"

# Deliver N only after the current replicas reached N+1. Keep SPACE held until
# the real old server receives deletion, removes its files and answers OK.
add_lines_master_cfg_ 'OPERATIONS_DELAY_INIT = 0'
saunafs_master_daemon reload
touch "${prefix}-reports-release"
assert_eventually 'test -f "${prefix}-reports-forwarded"'
assert_eventually 'test -f "${prefix}-delete-acknowledged"' '30 seconds'
assert_equals 1 "$(cat "${prefix}-delete-count")"
for file in "${legacy_files[@]}"; do
	assert_failure test -e "${file}"
done
assert_empty "$(physical_copy 2 "${original_key}")"
assert_empty "$(physical_copy 2 "${current_key}")"
assert_equals "${current_key}" "$(chunk_key)"
assert_equals 2 "$(count_registered_parts "${target_file}")"
assert_files_equal "${TEMP_DIR}/expected" "${observer_file}"
assert_failure test -f "${prefix}-space-forwarded"

# Finish registration on the same connection. The stale replica must remain
# absent, and the known current replicas must survive normal inventory handling.
touch "${prefix}-finish-release"
space_report="chunkserver registration space report received - ip: $(get_ip_addr), port: ${info[chunkserver2_port]},"
assert_eventually 'test -f "${prefix}-space-forwarded"'
assert_eventually 'grep -Fq "${space_report}" "${ERROR_DIR}/syslog.log"'
assert_equals "${legacy_pid}" "$(saunafsXX_chunkserver_daemon 2 test | awk '/pid:/ { print $NF }')"
assert_success kill -0 "${proxy_pid}"
assert_equals 2 "$(count_registered_parts "${target_file}")"
for csid in 0 1; do
	assert_success test -n "$(physical_copy "${csid}" "${current_key}")"
done

# Two completed maintenance passes must not retry the acknowledged deletion.
# This observes master-side retirement without adding production instrumentation.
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
PY
assert_success kill -0 "${proxy_pid}"
assert_equals 1 "$(cat "${prefix}-delete-count")"

# Read after losing one current server: the stale replica cannot mask loss or
# supply old data. Repair remains delayed, so the surviving real replica serves it.
saunafs_chunkserver_daemon 0 stop
assert_eventually_equals 'echo 1' "count_registered_parts '${target_file}'"
assert_files_equal "${TEMP_DIR}/expected" "${observer_file}"
assert_empty "$(physical_copy 2 "${original_key}")"
cat "${prefix}.log"
echo "LEGACY_STALE_COPY_CLEANUP: legacy=4.1.0 old=${original_key} current=${current_key} physical_deleted=1 data_preserved=1"
