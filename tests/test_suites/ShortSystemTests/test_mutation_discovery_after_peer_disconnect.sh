timeout_set '2 minutes'

# A disconnected query target must not keep a mutation waiting for the full timeout.
# An answered target must not retire another peer's outstanding reply.

# @generator
# _wrapper() {
#     local mode failed=0
#     for mode in last remaining answered; do
#         @callback@ "DISCONNECT_MODE=$mode"
#         if (( status != 0 )); then failed=1; fi
#     done
#     status=$failed
# }
# @endgenerator

create_bdb_name_storage_entry_() {
	echo 'USE_BDB_FOR_NAME_STORAGE = 0'
}

query_timeout_ms=$((1000 * $(timeout_rescale_seconds 10)))
MASTER_EXTRA_CONFIG="ON_DEMAND_CHUNK_QUERY_TIMEOUT_MS = $query_timeout_ms" \
	MASTERSERVERS=2 \
	CHUNKSERVERS=1 \
	MOUNTS=1 \
	USE_RAMDISK=YES \
	AUTO_SHADOW_MASTER=NO \
	MOUNT_EXTRA_CONFIG='sfscachemode=NEVER,sfsioretries=1' \
	setup_local_empty_saunafs info

target_dir="${info[mount0]}/target_dir"
mkdir "$target_dir"
# One real copy stays below goal 2, so the write still needs discovery.
assert_success saunafs setgoal 2 "$target_dir"
target_file="$target_dir/target"
FILE_SIZE=1M file-generate "$target_file"
cp "$target_file" "$TEMP_DIR/expected"
dd if=/dev/zero of="$TEMP_DIR/expected" bs=4096 count=1 conv=notrunc status=none
assert_eventually_equals 'echo 1' "count_registered_parts '$target_file'"

chunk_version() {
	saunafs fileinfo "$target_file" | awk '/chunk 0:/ {print $3; exit}'
}
original_version=$(chunk_version)

# Promotion makes an in-place write require a version change and discovery.
saunafs_master_n 1 start
assert_eventually 'saunafs_shadow_synchronized 1'
promotion_log_offset=$(wc -c < "${ERROR_DIR}/syslog.log")
saunafs_master_daemon kill
saunafs_make_conf_for_shadow 0
saunafs_make_conf_for_master 1
saunafs_master_daemon reload
# Observe discovery behavior after the separately tested activation window.
wait_for_promotion_version_window "${ERROR_DIR}/syslog.log" "${promotion_log_offset}"
assert_eventually_equals 'echo 1' "count_registered_parts '$target_file'"

# Observe when the master replies to the mount's write request.
get_next_port_number client_proxy_port
client_prefix="$TEMP_DIR/client"
python3 "$SOURCE_DIR/tests/tools/registration_truncate_client_proxy.py" \
	--host "$(get_ip_addr)" --listen-port "$client_proxy_port" \
	--master-port "${info[matocl]}" --prefix "$client_prefix" \
	> "$TEMP_DIR/client-proxy.log" 2>&1 &
client_proxy_pid=$!
echo "sfsport=$client_proxy_port" >> "${info[mount0_cfg]}"
assert_eventually 'test -f "$client_prefix-ready"'
saunafs_mount_unmount 0
saunafs_mount_start 0

peer_prefix="$TEMP_DIR/peer"
peer_pid=''
other_prefix="$TEMP_DIR/other"
other_pid=''
writer_pid=''
cleanup_disconnect_test() {
	touch "$peer_prefix-release"
	touch "$other_prefix-release"
	for pid in "$peer_pid" "$other_pid" "$client_proxy_pid" "$writer_pid"; do
		if [[ -n "$pid" ]]; then
			kill "$pid" 2>/dev/null || true
			wait "$pid" 2>/dev/null || true
		fi
	done
}
trap cleanup_disconnect_test EXIT

get_next_port_number service_port
python3 "$SOURCE_DIR/tests/tools/registration_incomplete_peer.py" \
	--host "$(get_ip_addr)" --master-port "${info[matocs]}" \
	--service-port "$service_port" --prefix "$peer_prefix" \
	--query-release-marker "$peer_prefix-answer" \
	> "$peer_prefix.log" 2>&1 &
peer_pid=$!
assert_eventually 'test -f "$peer_prefix-ready"'

if [[ "$DISCONNECT_MODE" != last ]]; then
	# Hold a second target so disconnecting one peer cannot finish the query alone.
	get_next_port_number other_port
	python3 "$SOURCE_DIR/tests/tools/registration_incomplete_peer.py" \
		--host "$(get_ip_addr)" --master-port "${info[matocs]}" \
		--service-port "$other_port" --prefix "$other_prefix" \
		--query-release-marker "$other_prefix-answer" \
		> "$other_prefix.log" 2>&1 &
	other_pid=$!
	assert_eventually 'test -f "$other_prefix-ready"'
fi

dd if=/dev/zero of="$target_file" bs=4096 count=1 conv=notrunc,fsync \
	> "$TEMP_DIR/write.log" 2>&1 &
writer_pid=$!

# Hold the peer's query reply, then disconnect it before the query deadline.
assert_eventually 'test -f "$peer_prefix-query"'
if [[ "$DISCONNECT_MODE" != last ]]; then
	assert_eventually 'test -f "$other_prefix-query"'
fi
if [[ "$DISCONNECT_MODE" == answered ]]; then
	# This reply already retired the first target; its disconnect must not do so again.
	touch "$peer_prefix-answer"
	assert_eventually 'test -f "$peer_prefix-queries-released"'
fi

kill "$peer_pid"
wait "$peer_pid" 2>/dev/null || true
peer_pid=''

if [[ "$DISCONNECT_MODE" != last ]]; then
	# Allow the disconnect to be processed while the second answer stays held.
	assert_eventually 'grep -q "chunkserver disconnected .*port: $service_port," "$ERROR_DIR/syslog.log"'
	sleep 0.5
	assert_failure test -f "$client_prefix-write-status"
	touch "$other_prefix-answer"
fi

# Keep the response bound below the query timeout even on slower CI runners.
assert_eventually 'test -f "$client_prefix-write-status"' '3 seconds'
if [[ "$DISCONNECT_MODE" == answered ]]; then
	# Both targets answered. A bounded generation retry may now use the remaining peer.
	assert_equals 0 "$(cat "$client_prefix-write-status")"
	assert_success wait "$writer_pid"
	writer_pid=''
	assert_success cmp "$TEMP_DIR/expected" "$target_file"
else
	MESSAGE='a missing peer reply must not authorize the version-changing write' \
		assert_equals 12 "$(cat "$client_prefix-write-status")" # SAUNAFS_ERROR_NOCHUNKSERVERS
	assert_failure wait "$writer_pid"
	writer_pid=''
	assert_equals "$original_version" "$(chunk_version)"
fi

cat "$TEMP_DIR/write.log" "$TEMP_DIR/client-proxy.log" "$peer_prefix.log"
echo "DISCONNECT_VERIFIED: $DISCONNECT_MODE"
