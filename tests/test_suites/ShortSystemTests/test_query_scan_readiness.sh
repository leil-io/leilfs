timeout_set '3 minutes'

# An unreported copy arrives with old-format, scanning, busy or ready evidence.
# Once found, it fulfils goal 1. Below goal 2, the master permits a degraded
# write after the scan wait. Busy or old replies refuse.
# Hold inventory reports so reads cannot learn the copy through registration.

# @generator
# _wrapper() {
#     local goal failed=0
#     for goal in 1 2; do
#         @callback@ "QUERY_READINESS_GOAL=${goal}"
#         if (( status != 0 )); then failed=1; fi
#     done
#     status=${failed}
# }
# @endgenerator

CHUNKSERVERS=1 \
	MOUNTS=1 \
	USE_RAMDISK=YES \
	AUTO_SHADOW_MASTER=NO \
	MOUNT_EXTRA_CONFIG='sfscachemode=NEVER,sfsioretries=1' \
	setup_local_empty_saunafs info

mkdir "${info[mount0]}/data"
assert_success saunafs setgoal "${QUERY_READINESS_GOAL}" "${info[mount0]}/data"
target="${info[mount0]}/data/target"
FILE_SIZE=1M file-generate "$target"
cp "$target" "$TEMP_DIR/original"
cp "$target" "$TEMP_DIR/expected"
dd if=/dev/zero of="$TEMP_DIR/expected" bs=4096 count=1 conv=notrunc status=none
assert_eventually_equals 'echo 1' "count_registered_parts '$target'"

proxy_pid=''
prefix=''
cleanup_readiness_test() {
	[[ -z "$prefix" ]] || touch "$prefix-release"
	if [[ -n "$proxy_pid" ]]; then
		kill "$proxy_pid" 2>/dev/null || true
		wait "$proxy_pid" 2>/dev/null || true
	fi
}
trap cleanup_readiness_test EXIT

for mode in legacy scanning busy ready; do
	# Reload metadata without any cached locations, then hold the returning copy.
	saunafs_chunkserver_daemon 0 stop
	saunafs_master_daemon restart
	get_next_port_number proxy_port
	prefix="$TEMP_DIR/$mode"
	python3 "$SOURCE_DIR/tests/tools/registration_query_readiness_proxy.py" \
		--host "$(get_ip_addr)" --listen-port "$proxy_port" \
		--master-port "${info[matocs]}" --prefix "$prefix" --mode "$mode" \
		> "$prefix.log" 2>&1 &
	proxy_pid=$!
	assert_eventually 'test -f "$prefix-ready"'
	echo "MASTER_PORT = $proxy_port" >> "${info[chunkserver0_cfg]}"
	saunafs_chunkserver_daemon 0 start
	assert_eventually 'test -f "$prefix-held"'
	assert_eventually_equals 'echo 0' "count_registered_parts '$target'"

	write_allowed=0
	if [[ "${mode}" == ready ||
	      ( "${mode}" == scanning && "${METADATA_BACKEND:-FILE}" != FDB ) ||
	      ( "${QUERY_READINESS_GOAL}" == 1 && "${mode}" != busy ) ]]; then
		write_allowed=1
		assert_success dd if=/dev/zero of="$target" bs=4096 count=1 \
			conv=notrunc,fsync status=none
		assert_eventually 'test -f "$prefix-mutation"'
		expect_files_equal "$TEMP_DIR/expected" "$target"
	else
		# The expected failed write must leave the entire file unchanged.
		assert_failure dd if=/dev/zero of="$target" bs=4096 count=1 \
			conv=notrunc,fsync status=none
		expect_failure test -f "$prefix-mutation"
		# Clear the mount's recorded write error before checking data through reads.
		saunafs_mount_unmount 0
		saunafs_mount_start 0
		if [[ "$mode" != busy ]]; then
			expect_files_equal "$TEMP_DIR/original" "$target"
		fi
	fi
	assert_success test -f "$prefix-query"
	touch "$prefix-release"
	assert_eventually_equals 'echo 1' "count_registered_parts '$target'"
	if (( write_allowed == 0 )); then
		expect_files_equal "$TEMP_DIR/original" "$target"
	fi

	# Each mode starts from identical bytes, including after an allowed write.
	assert_success dd if="${TEMP_DIR}/original" of="${target}" bs=1M conv=fsync status=none
	expect_files_equal "${TEMP_DIR}/original" "${target}"
	echo "QUERY_READINESS: goal=${QUERY_READINESS_GOAL} mode=${mode} passed"
	saunafs_chunkserver_daemon 0 stop
	cleanup_readiness_test
	proxy_pid=''
done
