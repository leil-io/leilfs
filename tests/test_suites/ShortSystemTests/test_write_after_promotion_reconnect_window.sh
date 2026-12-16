timeout_set '4 minutes'

# The MDS backend does not arm the master's promotion mutation guard.
if [[ "${METADATA_BACKEND:-FILE}" == FDB ]]; then test_end; fi

# @generator
# _wrapper() {
#     local scenario failed=0
#     for scenario in inside_1 inside_30 expired_1 expired_30; do
#         @callback@ "RECONNECT_CASE=${scenario}"
#         if (( status != 0 )); then failed=1; fi
#     done
#     status=${failed}
# }
# @endgenerator

# Keep one chunkserver's live inventory away from the promoted master briefly.
# A peer returning inside the window must join the eventual write. A peer
# held past expiry must not prevent normal degraded-write progress.

create_bdb_name_storage_entry_() {
	echo 'USE_BDB_FOR_NAME_STORAGE = 0'
}

RECONNECT_SCENARIO=${RECONNECT_CASE%_*}
RECONNECT_IO_RETRIES=${RECONNECT_CASE##*_}
master_extra_config='CHUNK_REGISTRATION_CHUNKS_PER_SECOND = 100'
master_extra_config+='|CHUNK_REGISTRATION_BULK_SIZE = 1'
master_extra_config+='|CHUNK_REGISTRATION_MAX_BULKS_IN_FLIGHT_PER_CS = 1'
# Do not let background repair hide which copies the original write updated.
master_extra_config+='|OPERATIONS_DELAY_INIT = 3600|OPERATIONS_DELAY_DISCONNECT = 3600'

MASTERSERVERS=2 \
	CHUNKSERVERS=2 \
	MOUNTS=1 \
	USE_RAMDISK=YES \
	AUTO_SHADOW_MASTER=NO \
	MASTER_EXTRA_CONFIG="${master_extra_config}" \
	CHUNKSERVER_EXTRA_CONFIG="MASTER_RECONNECTION_DELAY = 1" \
	MOUNT_EXTRA_CONFIG="sfscachemode=NEVER,sfsioretries=${RECONNECT_IO_RETRIES}" \
	setup_local_empty_saunafs info

target_dir="${info[mount0]}/target_dir"
mkdir "${target_dir}"
assert_success saunafs setgoal 2 "${target_dir}"
target_file="${target_dir}/target"
FILE_SIZE=1M file-generate "${target_file}"
assert_eventually_equals 'echo 2' "count_registered_parts '${target_file}'"

expected_file="${TEMP_DIR}/expected"
cp "${target_file}" "${expected_file}"
cp "${target_file}" "${TEMP_DIR}/original"
dd if=/dev/zero of="${expected_file}" bs=4096 count=1 conv=notrunc status=none

saunafs_master_n 1 start
assert_eventually "saunafs_shadow_synchronized 1"

# Route chunkserver 1 through a proxy before failover. It forwards normally
# until armed, then delays its next upstream connection without restarting it.
control="${TEMP_DIR}/reconnect-window"
mkdir "${control}"
get_next_port_number proxy_port
proxy_log="${TEMP_DIR}/reconnect-delay-proxy.log"
python3 "${SOURCE_DIR}/tests/tools/registration_reconnect_delay_proxy.py" \
	--host "$(get_ip_addr)" --listen-port "${proxy_port}" \
	--master-port "${info[matocs]}" --control "${control}" > "${proxy_log}" 2>&1 &
proxy_pid=$!
trap 'kill "${proxy_pid}" 2>/dev/null || true; wait "${proxy_pid}" 2>/dev/null || true' EXIT
assert_eventually 'test -f "${control}/ready"'
add_lines_sfschunkserver_cfg_ "MASTER_HOST = $(get_ip_addr)|MASTER_PORT = ${proxy_port}" 1
saunafs_chunkserver_daemon 1 restart
assert_eventually 'test -f "${control}/registered"'
assert_eventually_equals 'echo 2' "count_registered_parts '${target_file}'"

peer_pid=$(saunafs_chunkserver_daemon 1 test | awk '/pid:/ {print $NF}')

# Arm only after both inventories are complete. Promotion closes the old
# master sockets and starts the delayed peer's reconnect attempt.
touch "${control}/armed"
promotion_log_offset=$(wc -c < "${ERROR_DIR}/syslog.log")
saunafs_master_daemon kill
saunafs_make_conf_for_shadow 0
saunafs_make_conf_for_master 1
promotion_started=$(date +%s)
saunafs_master_daemon reload
# Capture the activation duration before the mount read and remaining setup.
read -r promotion_window_seconds promotion_observed_at <<< \
	"$(read_promotion_version_window_timing "${ERROR_DIR}/syslog.log" "${promotion_log_offset}")"
assert_eventually 'test -f "${control}/reconnect-held"'
assert_eventually_equals 'echo 1' "count_registered_parts '${target_file}'"

# Establish mount reconnection with a real read before testing mutation waiting.
assert_eventually 'cmp "${TEMP_DIR}/original" "${target_file}"'
write_result="${control}/write.result"
(
	if dd if=/dev/zero of="${target_file}" bs=4096 count=1 conv=notrunc,fsync status=none; then
		echo 0 > "${write_result}"
	else
		echo 1 > "${write_result}"
	fi
) &
writer_pid=$!
trap 'kill "${writer_pid}" "${proxy_pid}" 2>/dev/null || true; wait "${writer_pid}" 2>/dev/null || true; wait "${proxy_pid}" 2>/dev/null || true' EXIT

if [[ "${RECONNECT_SCENARIO}" == inside ]]; then
	# Return the peer early enough to observe whether the guard still blocks writes.
	wait_until_promotion_window_offset "${promotion_observed_at}" "$((promotion_window_seconds / 3))"
	touch "${control}/release"
	assert_eventually 'test -f "${control}/registered"'

	# A peer that returns during the window must not let the write proceed early.
	assert_promotion_window_remaining "${promotion_observed_at}" \
		"${promotion_window_seconds}" "$((promotion_window_seconds / 3))"
	sleep 1
	if [[ -f "${write_result}" ]]; then
		test_fail "write completed before the ${promotion_window_seconds}s activation window expired"
	fi
	wait_until_promotion_window_offset "${promotion_observed_at}" "${promotion_window_seconds}"
	assert_eventually 'test -f "${write_result}"' '30 seconds'
else
	# Once the window expires, the remaining copy may accept a degraded write.
	wait_until_promotion_window_offset "${promotion_observed_at}" "$((promotion_window_seconds + 1))"
	assert_eventually 'test -f "${write_result}"' '30 seconds'
	assert_equals 1 "$(count_registered_parts "${target_file}")"
	touch "${control}/release"
	assert_eventually 'test -f "${control}/registered"'
fi

assert_eventually 'test -f "${write_result}"' '90 seconds'
wait "${writer_pid}"
writer_pid=''
assert_equals 0 "$(cat "${write_result}")"

assert_equals "${peer_pid}" "$(saunafs_chunkserver_daemon 1 test | awk '/pid:/ {print $NF}')"
assert_success cmp "${expected_file}" "${target_file}"

if [[ "${RECONNECT_SCENARIO}" == inside ]]; then
	assert_eventually_equals 'echo 2' "count_registered_parts '${target_file}'"
	# Prove the returning copy contains the overwrite, not just its version.
	saunafs_chunkserver_daemon 0 stop
	assert_success cmp "${expected_file}" "${target_file}"
else
	# The fixed deadline permits degraded progress even while the peer is absent.
	assert_equals 1 "$(count_registered_parts "${target_file}")"
fi

elapsed_seconds=$(( $(date +%s) - promotion_started ))
assert_less_than "${elapsed_seconds}" 90
echo "RECONNECT_WINDOW: scenario=${RECONNECT_SCENARIO} retries=${RECONNECT_IO_RETRIES} elapsed_seconds=${elapsed_seconds}"
cat "${proxy_log}"
