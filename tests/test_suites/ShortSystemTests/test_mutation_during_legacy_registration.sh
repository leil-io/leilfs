timeout_set '3 minutes'

# Identity backends do not register inventories or use this admission policy.
if [[ "${METADATA_BACKEND:-FILE}" == FDB ]]; then test_end; fi

# An unrelated legacy inventory must allow mutations with the full goal present.
# Under-goal version changes remain refused until that inventory finishes.

# @generator
# _wrapper() {
#     local scheme failed=0
#     for scheme in replicated ec21; do
#         @callback@ "LEGACY_MUTATION_SCHEME=${scheme}"
#         if (( status != 0 )); then failed=1; fi
#     done
#     status=${failed}
# }
# @endgenerator

create_bdb_name_storage_entry_() {
	echo 'USE_BDB_FOR_NAME_STORAGE = 0'
}

parts_per_chunk=2
file_goal=2
if [[ "${LEGACY_MUTATION_SCHEME}" == ec21 ]]; then
	parts_per_chunk=3
	file_goal=ec21
fi

# Suppress repair so it cannot hide a degraded layout or an incomplete write.
# Redundancy level 0 permits ordinary writes with one copy or two EC(2,1) parts.
master_extra_config='OPERATIONS_DELAY_INIT = 3600|OPERATIONS_DELAY_DISCONNECT = 3600'
master_extra_config+='|REDUNDANCY_LEVEL = 0|USE_CHUNKSERVER_SIDE_CHUNK_LOCK = 0'
master_extra_config+='|ON_DEMAND_CHUNK_QUERY_TIMEOUT_MS = 1000'

MASTERSERVERS=2 \
	CHUNKSERVERS=${parts_per_chunk} \
	MOUNTS=2 \
	USE_RAMDISK=YES \
	AUTO_SHADOW_MASTER=NO \
	MASTER_CUSTOM_GOALS='10 ec21: $ec(2,1)' \
	MASTER_EXTRA_CONFIG="${master_extra_config}" \
	CHUNKSERVER_EXTRA_CONFIG='MASTER_RECONNECTION_DELAY = 1' \
	MOUNT_EXTRA_CONFIG='sfscachemode=NEVER,sfsioretries=1' \
	setup_local_empty_saunafs info

peer_pids=()
client_proxy_pid=''
legacy_prefix=''
cleanup_legacy_mutations() {
	local pid
	for pid in "${peer_pids[@]}" "${client_proxy_pid}"; do
		[[ -n "${pid}" ]] || continue
		kill "${pid}" 2>/dev/null || true
		wait "${pid}" 2>/dev/null || true
	done
}
trap cleanup_legacy_mutations EXIT

# Observe actual master replies, rather than inferring them from dd's errno.
# This mount stays running through the observations and the subsequent recovery.
get_next_port_number client_proxy_port
client_prefix="${TEMP_DIR}/legacy-client"
python3 "${SOURCE_DIR}/tests/tools/registration_truncate_client_proxy.py" \
	--host "$(get_ip_addr)" --listen-port "${client_proxy_port}" \
	--master-port "${info[matocl]}" --prefix "${client_prefix}" \
	> "${client_prefix}.log" 2>&1 &
client_proxy_pid=$!
assert_eventually 'test -f "${client_prefix}-ready"'

saunafs_mount_unmount 0
echo "sfsport=${client_proxy_port}" >> "${info[mount0_cfg]}"
saunafs_mount_start 0

target_dir="${info[mount0]}/legacy"
observer_dir="${info[mount1]}/legacy"
mkdir "${target_dir}"
assert_success saunafs setgoal "${file_goal}" "${target_dir}"

original="${TEMP_DIR}/original"
expected="${TEMP_DIR}/expected"
FILE_SIZE=1M file-generate "${original}" "${target_dir}/unchanged" \
	"${target_dir}/source" "${target_dir}/full" "${target_dir}/degraded" \
	"${target_dir}/mixed" "${target_dir}/truncate"
cp "${original}" "${expected}"
dd if=/dev/zero of="${expected}" bs=4096 count=1 conv=notrunc status=none
assert_success saunafs makesnapshot "${target_dir}/source" "${target_dir}/cow"

chunk_key() {
	saunafs fileinfo "${1}" | awk '/chunk 0:/ { print $3; exit }'
}

assert_part_count() {
	local file=${1} count=${2}
	assert_eventually_equals "echo ${count}" "count_registered_parts '${file}'"
}

for name in unchanged source cow full degraded mixed truncate; do
	assert_part_count "${target_dir}/${name}" "${parts_per_chunk}"
done

start_legacy_peer() {
	legacy_prefix="${TEMP_DIR}/legacy-${1}"
	get_next_port_number legacy_service_port
	python3 "${SOURCE_DIR}/tests/tools/registration_incomplete_peer.py" \
		--host "$(get_ip_addr)" --master-port "${info[matocs]}" \
		--service-port "${legacy_service_port}" --prefix "${legacy_prefix}" --legacy \
		> "${legacy_prefix}.log" 2>&1 &
	legacy_pid=$!
	peer_pids+=("${legacy_pid}")
	assert_eventually 'test -f "${legacy_prefix}-ready"'
}

assert_legacy_incomplete() {
	assert_success kill -0 "${legacy_pid}"
	assert_failure test -f "${legacy_prefix}-completed"
	assert_failure test -f "${legacy_prefix}-query"
}

finish_legacy_peer() {
	touch "${legacy_prefix}-release"
	assert_eventually 'test -f "${legacy_prefix}-completed"'
	# The marker means sent; this log proves the master processed the final space report.
	local space_report="chunkserver registration space report received - ip: $(get_ip_addr), port: ${legacy_service_port},"
	assert_eventually 'grep -Fq "${space_report}" "${ERROR_DIR}/syslog.log"'
}

overwrite() {
	local label=${1} file=${2}
	rm -f "${client_prefix}-write-status" "${client_prefix}-write-request-count"
	write_exit=0
	timeout "$(timeout_rescale_seconds 15)s" \
		dd if=/dev/zero of="${file}" bs=4096 count=1 conv=notrunc,fsync status=none \
		> "${TEMP_DIR}/${label}-write.log" 2>&1 || write_exit=${?}
	assert_not_equal 124 "${write_exit}"
	assert_eventually 'test -f "${client_prefix}-write-status"'
	write_status=$(cat "${client_prefix}-write-status")
}

observe_version_change() {
	local label=${3:-${1}} file="${target_dir}/${1}" observer="${observer_dir}/${1}"
	local expected_status=${2}
	local before after
	before=$(chunk_key "${file}")
	assert_success test -n "${before}"
	assert_legacy_incomplete
	overwrite "${label}" "${file}"
	after=$(chunk_key "${file}")
	assert_equals "${before%%_*}" "${after%%_*}"
	assert_equals "${expected_status}" "${write_status}"

	case "${write_status}" in
		0)
			assert_equals 0 "${write_exit}"
			assert_equals "$((16#${before##*_} + 1))" "$((16#${after##*_}))"
			assert_files_equal "${expected}" "${observer}"
			;;
		12) # NOCHUNKSERVERS: the goal or discovery confirmation is incomplete.
			assert_not_equal 0 "${write_exit}"
			assert_equals "${before}" "${after}"
			assert_files_equal "${original}" "${observer}"
			;;
		*)
			cat "${TEMP_DIR}/${label}-write.log" "${client_prefix}.log"
			test_fail "unexpected write status ${write_status} in ${label}"
			;;
	esac

	assert_legacy_incomplete
	echo "LEGACY_MUTATION: scheme=${LEGACY_MUTATION_SCHEME} case=${label}" \
		"status=${write_status} exit=${write_exit} before=${before} after=${after}"
}

# With a warm master, the existing chunk does not need another version increase.
start_legacy_peer warm
unchanged_before=$(chunk_key "${target_dir}/unchanged")
overwrite unchanged "${target_dir}/unchanged"
assert_equals 0 "${write_status}"
assert_equals 0 "${write_exit}"
assert_equals "${unchanged_before}" "$(chunk_key "${target_dir}/unchanged")"
assert_files_equal "${expected}" "${observer_dir}/unchanged"
echo "LEGACY_MUTATION: scheme=${LEGACY_MUTATION_SCHEME} case=unchanged status=0 version_unchanged=1"

# New allocation and copy-on-write do not strand an older version of the same ID.
FILE_SIZE=1M file-generate "${target_dir}/new"
assert_part_count "${target_dir}/new" "${parts_per_chunk}"
assert_files_equal "${original}" "${observer_dir}/new"
echo "LEGACY_MUTATION: scheme=${LEGACY_MUTATION_SCHEME} case=new status=0"

source_key=$(chunk_key "${target_dir}/source")
assert_equals "${source_key}" "$(chunk_key "${target_dir}/cow")"
overwrite cow "${target_dir}/cow"
assert_equals 0 "${write_status}"
assert_equals 0 "${write_exit}"
cow_key=$(chunk_key "${target_dir}/cow")
assert_not_equal "${source_key%%_*}" "${cow_key%%_*}"
assert_equals "${source_key}" "$(chunk_key "${target_dir}/source")"
assert_files_equal "${original}" "${observer_dir}/source"
assert_files_equal "${expected}" "${observer_dir}/cow"
assert_legacy_incomplete
echo "LEGACY_MUTATION: scheme=${LEGACY_MUTATION_SCHEME} case=cow status=0 new_chunk_id=1"

# EC uses client-side zeroing before TRUNCATE_END; it needs the same full-goal
# exception before that work starts. Replicated truncate exercises the direct path.
truncate_length=$((300 * 1024))
head -c "${truncate_length}" "${original}" > "${TEMP_DIR}/truncated"
assert_success truncate -s "${truncate_length}" "${target_dir}/truncate"
assert_files_equal "${TEMP_DIR}/truncated" "${observer_dir}/truncate"
assert_legacy_incomplete
echo "LEGACY_MUTATION: scheme=${LEGACY_MUTATION_SCHEME} case=truncate status=0"

finish_legacy_peer
kill "${legacy_pid}"
wait "${legacy_pid}" 2>/dev/null || true

# Promotion restores existing chunks as needing a version change. Wait for all
# real inventories and the activation guard, so neither explains a later refusal.
saunafs_master_n 1 start
assert_eventually 'saunafs_shadow_synchronized 1'
promotion_log_offset=$(wc -c < "${ERROR_DIR}/syslog.log")
saunafs_master_daemon kill
saunafs_make_conf_for_shadow 0
saunafs_make_conf_for_master 1
saunafs_master_daemon reload
wait_for_promotion_version_window "${ERROR_DIR}/syslog.log" "${promotion_log_offset}"
assert_part_count "${target_dir}/full" "${parts_per_chunk}"
assert_part_count "${target_dir}/degraded" "${parts_per_chunk}"
assert_files_equal "${original}" "${observer_dir}/full"

start_legacy_peer promoted
observe_version_change full 0
assert_part_count "${target_dir}/full" "${parts_per_chunk}"

# A modern peer still has to answer discovery, even when the full goal is known
# and the unrelated legacy peer remains incomplete throughout both attempts.
modern_prefix="${TEMP_DIR}/modern"
get_next_port_number modern_service_port
python3 "${SOURCE_DIR}/tests/tools/registration_incomplete_peer.py" \
	--host "$(get_ip_addr)" --master-port "${info[matocs]}" \
	--service-port "${modern_service_port}" --prefix "${modern_prefix}" \
	--query-release-marker "${modern_prefix}-answer" > "${modern_prefix}.log" 2>&1 &
peer_pids+=("${!}")
assert_eventually 'test -f "${modern_prefix}-ready"'

observe_version_change mixed 12 mixed_unconfirmed
assert_success test -f "${modern_prefix}-query"
touch "${modern_prefix}-answer"
assert_eventually 'test -f "${modern_prefix}-queries-released"'
observe_version_change mixed 0 mixed_confirmed
assert_failure test -f "${modern_prefix}-completed"

touch "${modern_prefix}-release"
modern_finished="chunkserver finished master-driven chunk registration - ip: $(get_ip_addr), port: ${modern_service_port},"
assert_eventually 'grep -Fq "${modern_finished}" "${ERROR_DIR}/syslog.log"'

# Leave enough parts for the normal write policy, but one fewer than the goal.
saunafs_chunkserver_daemon "$((parts_per_chunk - 1))" stop
assert_part_count "${target_dir}/degraded" "$((parts_per_chunk - 1))"
assert_files_equal "${original}" "${observer_dir}/degraded"
observe_version_change degraded 12
assert_part_count "${target_dir}/degraded" "$((parts_per_chunk - 1))"

# Complete only the unrelated legacy inventory. The same mount must now write
# both files successfully, including with the real server still offline.
finish_legacy_peer
for name in full degraded; do
	overwrite "${name}-recovered" "${target_dir}/${name}"
	assert_equals 0 "${write_status}"
	assert_equals 0 "${write_exit}"
	assert_files_equal "${expected}" "${observer_dir}/${name}"
	echo "LEGACY_MUTATION: scheme=${LEGACY_MUTATION_SCHEME} case=${name}_recovered status=0"
done
