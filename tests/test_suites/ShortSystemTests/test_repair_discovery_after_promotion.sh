timeout_set '4 minutes'

# After promotion the new leader learns every part location again, while repair
# may already run. No EC(3,2) part is lost, so repair must ask the registering
# chunkservers instead of copying parts that are only unreported. Every chunk
# must keep its five fragments on five distinct chunkservers.

FILE_COUNT=${FILE_COUNT:-30}
CHUNKSERVER_COUNT=6
REGISTRATION_PARTS_PER_SECOND=10

# Pace registration so it lasts well beyond the start of repair, and run the
# maintenance loop quickly with no startup delay.
master_extra_config="CHUNK_REGISTRATION_CHUNKS_PER_SECOND = ${REGISTRATION_PARTS_PER_SECOND}"
master_extra_config+='|CHUNK_REGISTRATION_BULK_SIZE = 1'
master_extra_config+='|CHUNK_REGISTRATION_MAX_BULKS_IN_FLIGHT_PER_CS = 1'
master_extra_config+='|CHUNKS_LOOP_MIN_TIME = 1|CHUNKS_LOOP_MAX_CPU = 90'
master_extra_config+='|OPERATIONS_DELAY_INIT = 0|ACCEPTABLE_DIFFERENCE = 1.0'

# Keep name storage consistent when promotion reloads the generated configs.
create_bdb_name_storage_entry_() {
	echo 'USE_BDB_FOR_NAME_STORAGE = 0'
}

# A trace-level file per chunkserver records each replication it is asked to do.
for ((cs = 0; cs < CHUNKSERVER_COUNT; ++cs)); do
	export "CHUNKSERVER_${cs}_EXTRA_CONFIG=MAGIC_DEBUG_LOG = ${TEMP_DIR}/chunkserver_${cs}.log|LOG_FLUSH_ON = TRACE"
done

MASTERSERVERS=2 \
	CHUNKSERVERS=${CHUNKSERVER_COUNT} \
	DISK_PER_CHUNKSERVER=1 \
	MOUNTS=1 \
	USE_RAMDISK=YES \
	AUTO_SHADOW_MASTER=NO \
	MASTER_CUSTOM_GOALS="10 ec32: \$ec(3,2)" \
	MASTER_EXTRA_CONFIG="${master_extra_config}" \
	CHUNKSERVER_EXTRA_CONFIG='MASTER_RECONNECTION_DELAY = 1' \
	MOUNT_EXTRA_CONFIG='sfscachemode=NEVER' \
	setup_local_empty_saunafs info

ec_dir="${info[mount0]}/ec32"

file_path() {
	echo "${ec_dir}/$(printf 'file_%03d' "$1")"
}

replication_requests() {
	cat "${TEMP_DIR}"/chunkserver_*.log 2>/dev/null | grep -ac 'cs.matocs.replicate' || true
}

all_parts_known() {
	local i
	for ((i = 0; i < FILE_COUNT; ++i)); do
		[[ "$(count_registered_parts "$(file_path "$i")")" -eq 5 ]] || return 1
	done
}

registration_in_progress() {
	local i
	for ((i = 0; i < FILE_COUNT; ++i)); do
		[[ "$(count_registered_parts "$(file_path "$i")")" -lt 5 ]] && return 0
	done
	return 1
}

# Lists "server part key" for every EC(3,2) fragment stored on disk.
stored_fragments() {
	local cs file name
	for ((cs = 0; cs < CHUNKSERVER_COUNT; ++cs)); do
		while IFS= read -r file; do
			name=$(basename "${file}" "${chunk_data_extension}")
			# chunk_ec2_<part>_of_3_2_<key>
			awk -v cs="${cs}" -F_ '{ print cs, $3, $7 "_" $8 }' <<< "${name}"
		done < <(find_chunkserver_chunks "${cs}" -name "chunk_ec2_*_of_3_2_*${chunk_data_extension}")
	done
}

# Every chunk has each of its five fragments exactly once, on five distinct servers.
fragments_on_distinct_servers() {
	stored_fragments | awk -v expected="${FILE_COUNT}" '
		{
			copies[$3]++
			part[$3, $2]++
			if (!(($3, $1) in server)) { servers[$3]++ }
			server[$3, $1] = 1
		}
		END {
			for (key in copies) {
				chunks++
				if (copies[key] != 5 || servers[key] != 5) {
					printf "chunk %s: %d fragments on %d servers\n", key, copies[key], servers[key]
					failed = 1
				}
				for (p = 1; p <= 5; ++p) {
					if (part[key, p] != 1) {
						printf "chunk %s: fragment %d stored %d times\n", key, p, part[key, p]
						failed = 1
					}
				}
			}
			if (chunks != expected) {
				printf "expected %d chunks, found %d\n", expected, chunks
				failed = 1
			}
			exit failed
		}'
}

mkdir "${ec_dir}"
assert_success saunafs setgoal ec32 "${ec_dir}"
for ((i = 0; i < FILE_COUNT; ++i)); do
	FILE_SIZE=256K file-generate "$(file_path "$i")"
done
assert_eventually 'all_parts_known'
assert_success fragments_on_distinct_servers
echo "PHASE: ${FILE_COUNT} EC(3,2) chunks with five fragments on distinct servers"

saunafs_master_n 1 start
assert_eventually 'saunafs_shadow_synchronized 1'
replications_before=$(replication_requests)

# Promote the shadow; chunkservers keep their scanned inventories and reconnect.
saunafs_master_daemon kill
saunafs_make_conf_for_shadow 0
saunafs_make_conf_for_master 1
saunafs_master_daemon reload

assert_eventually 'registration_in_progress'
echo 'PHASE: promoted, inventories incomplete while repair runs'

MESSAGE='every fragment must be known again after registration' \
	assert_eventually 'all_parts_known' '2 minutes'

# Let maintenance act on the complete inventory before inspecting the result.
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
print("MAINTENANCE_PASSES_AFTER_REGISTRATION: 2", flush=True)
PY

replications=$(( $(replication_requests) - replications_before ))
echo "REPAIR_AFTER_PROMOTION: replications=${replications}"
stored_fragments | sort -k3,3 -k2,2n > "${TEMP_DIR}/fragments-after-promotion"

MESSAGE='repair must not copy parts that were only unreported' \
	assert_equals 0 "${replications}"
MESSAGE='EC fragments must stay on distinct chunkservers' \
	assert_success fragments_on_distinct_servers

for ((i = 0; i < FILE_COUNT; ++i)); do
	assert_success file-validate "$(file_path "$i")"
done
