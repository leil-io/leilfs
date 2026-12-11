function goal_to_part_count() {
	local goal="${1}"
	echo $(($(echo ${goal} | sed -e 's/xor/1/g' | tr -d [a-z] | sed -e 's/\B/+/g')))
}

function filesize_to_chunk_count() {
	local filesize=${1}
	filesize=$(parse_si_suffix ${filesize})
	local chunksize=$(parse_si_suffix 64M)
	local chunksize_complement=$((chunksize - 1))
	local chunk_count=$(((filesize + chunksize_complement) / chunksize))
	echo ${chunk_count}
}

function redundant_parts() {
	local goal=${1}
	local rp=""
	case "${goal}" in
		ec*)
			rp="${goal: -1}"
		;;
		xor*)
			rp="1"
		;;
		*)
			rp=$((goal - 1))
		;;
	esac
	echo "${rp}"
}

function minimum_number_of_parts() {
	local goal="${1}"
	local total_number_of_parts="$(goal_to_part_count ${goal})"
	local redundant_part_count="$(redundant_parts ${goal})"
	echo "$((total_number_of_parts - redundant_part_count))"
}

function check_one_file_part_coverage_impl_() {
	local path="${1}"
	local expected_number_of_parts="${2}"
	local size=$(size_of "${path}")
	local n_chunks="$(filesize_to_chunk_count ${size})"
	local goal="$(saunafs getgoal "${path}" | awk '{print $2}')"
	local fileinfo="$(saunafs fileinfo ${path})"
	# echo "DEBUG: ${FUNCNAME[0]} pwd=$(pwd), path=${path}, n_chunks=${n_chunks}, goal=${goal}, expected_number_of_parts=${expected_number_of_parts}"
	if [[ "${goal}" =~ ^(xor|ec) ]] ; then
		for n in $(seq ${n_chunks}); do
			local unique_parts="$(echo "${fileinfo}" | sed -n "/chunk $((n - 1))\\>/,/chunk ${n}\\>/p" | awk '/copy/{print $5}' | sort -u | wc -l)"
			[[ "${unique_parts}" != "${expected_number_of_parts}" ]] && return 1
		done
	else
		for n in $(seq ${n_chunks}); do
			local copies="$(echo "${fileinfo}" | sed -n "/chunk $((n - 1))\\>/,/chunk ${n}\\>/p" | grep -c copy)"
			[[ "${copies}" != "${expected_number_of_parts}" ]] && return 1
		done
	fi
	return 0
}

function check_one_file_part_coverage() {
	local path="${1}"
	local expected_number_of_parts="${2}"
	local replication_timeout="${3}"
	assert_eventually 'check_one_file_part_coverage_impl_ "${path}" "${expected_number_of_parts}"' "${replication_timeout}"
}

function check_one_file_replicated() {
	local path="${1}"
	local replication_timeout="${2}"
	local goal="$(saunafs getgoal "${path}" | awk '{print $2}')"
	local expected_number_of_parts=$(goal_to_part_count ${goal})
	assert_eventually 'check_one_file_part_coverage_impl_ "${path}" "${expected_number_of_parts}"' "${replication_timeout}"
}


# Generation the server at port $1 answers with: zero before the first measurement, empty when it
# prints no measurement row or the command failed, so it is read only inside a wait that retries.
function chunk_health_measurement_generation_() {
	saunafs-admin chunks-health --porcelain localhost "${1}" \
		| awk '/^MEA /{print $2}'
}

# Waits until the report at port $1 covers the cluster as it is now, on a backend that measures in
# the background; elsewhere it returns at once. A server that prints no measurement row keeps its
# counters current, and a measuring server always answers the measured request, so an absent row
# is its own statement. Two measurements, not one: one already in flight may describe the cluster
# before the caller changed it.
function wait_for_chunk_health_measurement() {
	local port="${1}"
	local timeout="${2:-}"
	[[ "${METADATA_BACKEND:-}" == "FDB" ]] || return 0
	# The no-row decision needs the command's own status: the harness runs without pipefail, so
	# a pipeline into awk would turn a failed command into an empty, successful answer.
	local report
	report="$(saunafs-admin chunks-health --porcelain localhost "${port}")" \
		|| test_fail "saunafs-admin chunks-health failed against port ${port}"
	local generation
	generation="$(awk '/^MEA /{print $2}' <<< "${report}")"
	[[ -n "${generation}" ]] || return 0

	# Only the value read with the command's status is trusted; a failed read inside the retry is
	# empty, fails the comparison and is retried.
	assert_eventually \
		'test "$(chunk_health_measurement_generation_ "${port}")" -ge "$((generation + 2))"' \
		"${timeout}"
}

# count_registered_parts <path>
# Prints registered copies or XOR/EC parts across all chunks in a file, or 0
# if none. Safe to poll during registration because fileinfo uses the
# non-deferring chunks-info path.
function count_registered_parts() {
	local path="${1}"
	saunafs fileinfo "${path}" 2>/dev/null | awk '$1 == "copy" { parts++ } END { print parts + 0 }'
}

# check_file_chunk_inventory <path> <expected_chunks> <parts_per_chunk>
# Check each chunk independently without reads or on-demand discovery.
function check_file_chunk_inventory() {
	local fileinfo
	fileinfo=$(saunafs fileinfo "${1}") || return 1

	awk -v expected_chunks="${2}" -v expected_parts="${3}" '
		BEGIN { chunks = 0 }
		function check_chunk() {
			if (chunks > 0 && parts != expected_parts) {
				printf "chunk %d: expected %d parts, found %d\n", \
					chunks - 1, expected_parts, parts > "/dev/stderr"
				failed = 1
			}
		}
		$1 == "chunk" {
			check_chunk()
			if ($2 != chunks ":") { failed = 1 }
			chunks++
			parts = 0
		}
		$1 == "copy" { parts++ }
		END {
			check_chunk()
			if (chunks != expected_chunks) {
				printf "expected %d chunks, found %d\n", expected_chunks, chunks > "/dev/stderr"
				failed = 1
			}
			exit failed
		}' <<< "${fileinfo}"
}

# Wait for the current process's pull inventory, not just advertised capacity.
function wait_for_chunkserver_pull_registration() {
	local id="$1" pid
	pid=$(saunafs_chunkserver_daemon "$id" test | awk '/pid:/ { print $NF }')
	assert_success test -n "$pid"
	assert_eventually 'grep -Eq "chunkserver_${id}\[${pid}\].*master-driven chunk registration complete" "$ERROR_DIR/syslog.log"' '2 minutes'
}
