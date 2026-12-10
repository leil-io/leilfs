# The timeout watchdog forks before setup and must inherit this array.
declare -gA saunafs_info_

# Read the activation-window duration and monotonic observation time from a new
# master's log entry. Capture the byte count before promotion to skip older entries.
read_promotion_version_window_timing() {
	local log_file="${1}" offset="${2}"
	python3 - "${log_file}" "${offset}" "$(timeout_rescale_seconds 30)" <<'PY'
from pathlib import Path
import re
import sys
import time

log = Path(sys.argv[1])
offset = int(sys.argv[2])
deadline = time.monotonic() + float(sys.argv[3])
pattern = rb"existing-chunk version changes held for (\d+) s after master activation"
while time.monotonic() < deadline:
    with log.open("rb") as stream:
        stream.seek(offset)
        match = re.search(pattern, stream.read())
    if match:
        # Observation follows arming, so adding the full duration safely overshoots expiry.
        print(int(match.group(1)), f"{time.monotonic():.9f}")
        break
    time.sleep(0.1)
else:
    raise SystemExit("new master's version-change activation message not observed")
PY
}

# Wait out the activation window before testing discovery independently.
wait_for_promotion_version_window() {
	local log_file="${1}" offset="${2}"
	# Identity backends use their own admission policy and do not arm this guard.
	if [[ "${saunafs_info_[metadata_backend]:-FILE}" == FDB ]]; then return; fi
	local duration observed_at
	read -r duration observed_at <<< "$(read_promotion_version_window_timing "${log_file}" "${offset}")"
	python3 - "${observed_at}" "${duration}" <<'PY'
import sys
import time

until = float(sys.argv[1]) + int(sys.argv[2])
while time.monotonic() < until:
    time.sleep(min(0.1, max(0, until - time.monotonic())))
PY
}

# Wait until an offset from the observed activation entry, using its reported duration.
wait_until_promotion_window_offset() {
	local observed_at="${1}" offset_seconds="${2}"
	python3 - "${observed_at}" "${offset_seconds}" <<'PY'
import sys
import time

until = float(sys.argv[1]) + float(sys.argv[2])
while time.monotonic() < until:
    time.sleep(min(0.1, max(0, until - time.monotonic())))
PY
}

# Fail if slow test setup would place the assertion too close to window expiry.
assert_promotion_window_remaining() {
	local observed_at="${1}" duration="${2}" minimum_remaining="${3}"
	python3 - "${observed_at}" "${duration}" "${minimum_remaining}" <<'PY'
import sys
import time

remaining = float(sys.argv[1]) + int(sys.argv[2]) - time.monotonic()
minimum = float(sys.argv[3])
if remaining < minimum:
    raise SystemExit(
        f"only {remaining:.2f}s remain in the promotion window. Need {minimum:.2f}s"
    )
PY
}

# Usage: setup_local_empty_saunafs out_var
# Configures and starts master, chunkserver and mounts
# If out_var provided an associative array with name $out_var
# is created and it contains information about the filestystem
setup_local_empty_saunafs() {
	local use_legacy=${USE_LEGACY:-}
	local use_saunafsXX=${START_WITH_LEGACY_SAUNAFS:-}
	local metadata_backend=${METADATA_BACKEND:-FILE}
	# The master's empty metadata file is named metadata.<this>: "leil" as packaged since the
	# data file rebrand, "sfs" (the default) as it was before, which old binaries also need
	local master_data_file_extension=${MASTER_DATA_FILE_EXTENSION:-sfs}
	local use_ramdisk=${USE_RAMDISK:-}
	local use_zoned_disks=${USE_ZONED_DISKS:-}
	local zone_size_mb=${ZONE_SIZE_MB:-256}
	local number_of_conv_zones=${NUMBER_OF_CONV_ZONES:-9}
	local number_of_seq_zones=${NUMBER_OF_SEQ_ZONES:-16}
	local use_loop=${USE_LOOP_DISKS:-}
	local number_of_masterservers=${MASTERSERVERS:-1}
	local number_of_chunkservers=${CHUNKSERVERS:-1}
	local number_of_mounts=${MOUNTS:-1}
	local number_of_api_servers=${API_SERVERS:-0}
	local disks_per_chunkserver=${DISK_PER_CHUNKSERVER:-1}
	local auto_shadow_master=${AUTO_SHADOW_MASTER:-YES}
	# Shadow masters are not used with the FDB metadata backend
	if [[ ${metadata_backend} == "FDB" ]]; then
		auto_shadow_master="NO"
	fi
	local cgi_server=${CGI_SERVER:-NO}
	local ip_address=$(get_ip_addr)
	local etcdir=$TEMP_DIR/saunafs/etc
	local vardir=$TEMP_DIR/saunafs/var
	local mntdir=$TEMP_DIR/mnt
	local master_start_param=${MASTER_START_PARAM:-}
	local shadow_start_param=${SHADOW_START_PARAM:-}
	local user_id=${USER_ID:=$(id -u)}
	local group_id=${GROUP_ID:=$(id -g)}
	saunafs_info_[api_server_count]=0
	saunafs_info_[chunkserver_count]=$number_of_chunkservers
	saunafs_info_[admin_password]=${ADMIN_PASSWORD:-password}
	saunafs_info_[metadata_backend]="${metadata_backend}"
	saunafs_info_[mount_use_write_flush_packet]=${MOUNT_USE_WRITE_FLUSH_PACKET:-NOT_SET}

	local random_seed=${RANDOM_SEED:-$RANDOM}
	RANDOM=$random_seed
	echo "Using random seed: $random_seed"

	declare -g mds_command="sfsmaster"

	if [[ ${metadata_backend} == "FDB" ]]; then
		mds_command="leil-mds"
	fi

	if is_windows_system; then
		saunafs_info_[is_windows_system]=1
	else
		saunafs_info_[is_windows_system]=0
	fi

	init_metadata_backend

	# Enable always ramdisk for zoned devices
	if parse_true "${use_zoned_disks}"; then
		use_ramdisk="true"
	fi

	declare -g ZONED_DISKS="${use_zoned_disks}"
	export ZONED_DISKS

	# Try to enable core dumps if possible
	if [[ $(ulimit -c) == 0 ]]; then
		ulimit -c unlimited || ulimit -c 100000000 || ulimit -c 1000000 || ulimit -c 10000 || :
	fi

	# Prepare directories for SaunaFS
	mkdir -p "$etcdir" "$vardir"

	use_new_goal_config="true"
	local oldpath="$PATH"
	if [[ $use_legacy ]]; then
		use_new_goal_config="false"
		export PATH="$LEGACY_DIR/bin:$LEGACY_DIR/sbin:$PATH"
		build_legacy
	fi

	if [[ $use_saunafsXX ]]; then
		SAUNAFSXX_DIR=${SAUNAFSXX_DIR_BASE}/install/usr
		export PATH="${SAUNAFSXX_DIR}/bin:${SAUNAFSXX_DIR}/sbin:$PATH"
		install_saunafsXX
	fi

	# Prepare configuration for metadata servers
	use_new_format=$use_new_goal_config prepare_common_metadata_server_files_
	add_metadata_server_ 0 "master"
	for ((msid = 1; msid < number_of_masterservers; ++msid)); do
		add_metadata_server_ $msid "shadow"
	done
	saunafs_info_[current_master]=0
	saunafs_info_[master_cfg]=${saunafs_info_[master0_cfg]}
	saunafs_info_[master_data_path]=${saunafs_info_[master0_data_path]}
	saunafs_info_[masterserver_count]=$number_of_masterservers

	# Start one masterserver with personality master
	saunafs_master_daemon start ${master_start_param}

	# Prepare the metalogger, so that any test can start it
	prepare_metalogger_

	# Start chunkservers, but first check if he have enough disks
	if [[ ! $use_ramdisk ]]; then
		if [[ $use_loop ]]; then
			local disks=($SAUNAFS_LOOP_DISKS)
		else
			local disks=($SAUNAFS_DISKS)
		fi
		local disks_needed=$((number_of_chunkservers * disks_per_chunkserver))
		local disks_available=${#disks[@]}
		if ((disks_available < disks_needed)); then
			test_fail "Test needs $disks_needed disks" \
				"but only $disks_available (${disks[@]-}) are available"
		fi
	fi

	for ((csid = 0; csid < number_of_chunkservers; ++csid)); do
		add_chunkserver_ $csid
	done

	# Mount the filesystem
	for ((mntid = 0; mntid < number_of_mounts; ++mntid)); do
		add_mount_ $mntid $user_id $group_id
	done

	export PATH="$oldpath"

	# Add shadow master if not present (and not disabled); wait for it to synchronize
	if [[ $auto_shadow_master == YES && $number_of_masterservers == 1 ]]; then
		add_metadata_server_ auto "shadow"
		saunafs_master_n auto start ${shadow_start_param}
		if ! [[ ${saunafs_info_[is_windows_system]} -eq 1 ]]; then
			assert_eventually 'saunafs_shadow_synchronized auto'
		fi
	fi

	if [[ $cgi_server == YES ]]; then
		add_cgi_server_
	fi

	# Wait for chunkservers (use saunafs-admin only for SaunaFS -- MooseFS doesn't support it)
	if [[ ! $use_legacy ]]; then
		saunafs_wait_for_all_ready_chunkservers
	else
		sleep 3 # A reasonable fallback
	fi

	# Start leilfs-api servers (opt-in via API_SERVERS). Done last, once the
	# cluster is up, so each server's /readyz (which probes the master) passes.
	# add_api_server_ bumps api_server_count itself as each daemon is started,
	# so a server that fails to become ready is still counted for teardown.
	for ((apiid = 0; apiid < number_of_api_servers; ++apiid)); do
		add_api_server_ "${apiid}"
	done

	# Return array containing information about the installation
	local out_var=$1
	unset "$out_var"
	declare -gA "$out_var" # Create global associative array, requires bash 4.2
	for key in "${!saunafs_info_[@]}"; do
		eval "$out_var['$key']='${saunafs_info_[$key]}'"
	done
}

init_metadata_backend() {
	case ${saunafs_info_[metadata_backend]} in
		"FDB"|"FORKLESS")
			start_fdb_cluster
			;;
	esac
}

saunafs_admin_command() {
	if [[ ${saunafs_info_[is_windows_system]} -eq 1 ]]; then
		${SAFS_ADMIN_COMMAND} "$@" | tr -d '\r'
	else
		saunafs-admin "$@"
	fi
	return ${PIPESTATUS[0]}
}

saunafs_command() {
	if [[ ${saunafs_info_[is_windows_system]} -eq 1 ]]; then
		${SAFS_SAUNAFS_COMMAND} "$@" | tr -d '\r'
	else
		saunafs "$@"
	fi
	return ${PIPESTATUS[0]}
}

saunafs_fusermount() {
	fusermount3 "$@"
}

# windows_wait_for_exit_ <server_command> <timeout> -- waits until no process runs
# <server_command>, failing if one still does after <timeout> (rescaled)
windows_wait_for_exit_() {
	local server_command=$1
	local timeout=$2
	if ! wait_for "! pgrep -f \"${server_command}\" >/dev/null" "$(timeout_rescale "${timeout}")"; then
		echo "'${server_command}' did not exit within ${timeout} (rescaled)" >&2
		return 1
	fi
}

# Under WSL1 the daemon's own stop cannot find its process through the lock file, so the signal
# is sent here, then stop, restart and kill wait until the process exited. Like on Linux, stop
# and restart never send SIGKILL, so the master can store its metadata. Runs from / because under
# WSL1 a shell on the Windows mount can hang starting processes once the master is gone.
windows_server_aux(){
	local server_command=$1
	local command=$2
	(
		cd /
		local pids
		pids=$(pgrep -f "${server_command}" || true)
		if [[ "${command}" == "reload" ]]; then
			[[ -z ${pids} ]] || kill -s SIGHUP ${pids} 2>/dev/null || true
		elif [[ "${command}" == "kill" ]]; then
			[[ -z ${pids} ]] || kill -s SIGKILL ${pids} 2>/dev/null || true
			windows_wait_for_exit_ "${server_command}" '10 seconds' || exit 1
		elif [[ "${command}" == "stop" ]] || [[ "${command}" == "restart" ]]; then
			[[ -z ${pids} ]] || kill -s SIGTERM ${pids} 2>/dev/null || true
			windows_wait_for_exit_ "${server_command}" '60 seconds' || exit 1
		fi
		${server_command} ${command} | cat
	)
}

# saunafs_chunkserver_daemon <id> start|stop|restart|kill|tests|isalive|...
saunafs_chunkserver_daemon() {
	local id=$1
	shift
	if [[ ${saunafs_info_[is_windows_system]} -eq 1 ]]; then
		windows_server_aux "sfschunkserver -c ${saunafs_info_[chunkserver${id}_cfg]}" "$@"
	else
		sfschunkserver -c "${saunafs_info_[chunkserver${id}_cfg]}" "$@" | cat
	fi
	return ${PIPESTATUS[0]}
}

saunafs_master_daemon() {
	if [[ ${saunafs_info_[is_windows_system]} -eq 1 ]]; then
		windows_server_aux "${mds_command} -c ${saunafs_info_[master${saunafs_info_[current_master]}_cfg]}" "$@"
	else
		${mds_command} -c "${saunafs_info_[master${saunafs_info_[current_master]}_cfg]}" "$@" | cat
	fi
	return ${PIPESTATUS[0]}
}

# saunafs_master_daemon start|stop|restart|kill|tests|isalive|...
saunafs_master_n() {
	local id=$1
	shift
	if [[ ${saunafs_info_[is_windows_system]} -eq 1 ]]; then
		windows_server_aux "${mds_command} -c ${saunafs_info_[master${id}_cfg]}" "$@"
	else
		${mds_command} -c "${saunafs_info_[master${id}_cfg]}" "$@" | cat
	fi
	return ${PIPESTATUS[0]}
}

# saunafs_metalogger_daemon start|stop|restart|kill|tests|isalive|...
saunafs_metalogger_daemon() {
	if [[ ${saunafs_info_[is_windows_system]} -eq 1 ]]; then
		windows_server_aux "sfsmetalogger -c ${saunafs_info_[metalogger_cfg]}" "$@"
	else
		sfsmetalogger -c "${saunafs_info_[metalogger_cfg]}" "$@" | cat
	fi
	return ${PIPESTATUS[0]}
}

# leilfs-api is a foreground HTTP server with no built-in start/stop framework
# (unlike the C++ daemons), so its lifecycle is managed here directly via a
# pidfile. Config comes from the env file written by add_api_server_
# (leilfs-api is configured entirely through LEILFS_* env vars).
# leilfs_api_daemon <id> start|stop|restart|kill|isalive
leilfs_api_daemon() {
	local id=$1
	shift
	local action=$1
	local env_file=${saunafs_info_[api${id}_env]}
	local pidfile=${saunafs_info_[api${id}_pidfile]}
	local logfile=${saunafs_info_[api${id}_log]}
	case "${action}" in
		start)
			# Export the generated env and exec the server in the background; the
			# subshell PID becomes leilfs-api's PID via exec, so it can be signalled.
			( set -a; source "${env_file}"; set +a; exec leilfs-api ) >>"${logfile}" 2>&1 &
			local pid=$!
			echo "${pid}" >"${pidfile}"
			;;
		stop) api_signal_ "${pidfile}" TERM ;;
		kill) api_signal_ "${pidfile}" KILL ;;
		restart)
			leilfs_api_daemon "${id}" stop
			leilfs_api_daemon "${id}" start
			;;
		isalive)
			local pid
			pid=$(cat "${pidfile}" 2>/dev/null) || return 1
			[[ -n "${pid}" ]] && kill -0 "${pid}" 2>/dev/null
			;;
		*)
			echo "leilfs_api_daemon: unknown action '${action}'" >&2
			return 2
			;;
	esac
}

# api_signal_ <pidfile> <signal>: signal the recorded PID and wait for it to
# exit; escalate to SIGKILL if it outlives the graceful window, and drop the
# pidfile only once the process is really gone (a premature removal would make
# isalive lie and let a restart race the old listener on the same port). The
# window is rescaled by the test timeout multiplier and sized above leilfs-api's
# own graceful-shutdown budget (server.go shutdownTimeout = 10s). This mirrors
# terminate_fs_processes' TERM-then-KILL escalation for the C++ daemons.
api_signal_() {
	local pidfile=$1 sig=$2 pid i deadline
	pid=$(cat "${pidfile}" 2>/dev/null) || return 0
	if [[ -n "${pid}" ]] && kill -0 "${pid}" 2>/dev/null; then
		kill -"${sig}" "${pid}" 2>/dev/null || true
		deadline=$(( $(timeout_rescale_seconds 12) * 10 ))  # tenths of a second
		for ((i = 0; i < deadline; ++i)); do
			kill -0 "${pid}" 2>/dev/null || break
			sleep 0.1
		done
		if kill -0 "${pid}" 2>/dev/null; then
			kill -KILL "${pid}" 2>/dev/null || true
			for ((i = 0; i < 20; ++i)); do
				kill -0 "${pid}" 2>/dev/null || break
				sleep 0.1
			done
		fi
	fi
	rm -f "${pidfile}"
}

# leilfs_stop_all_api_servers: kill every leilfs-api daemon started via
# API_SERVERS. Invoked from the test teardown (terminate_fs_processes) so the
# API is reaped by name like the C++ daemons, not only by the coarse user-wide
# pkill backstop. A no-op when no API servers were started.
leilfs_stop_all_api_servers() {
	local count=${saunafs_info_[api_server_count]:-0}
	local id
	for ((id = 0; id < count; ++id)); do
		leilfs_api_daemon "${id}" kill 2>/dev/null || true
	done
}

# leilfs_api_ready <id>: true once the API answers /readyz.
leilfs_api_ready() {
	local id=$1
	curl -fsS -o /dev/null "http://localhost:${saunafs_info_[api${id}_port]}/readyz" 2>/dev/null
}

# saunafs_mount_unmount_async <id>
saunafs_mount_unmount_async() {
	local mount_id=$1
	local mount_dir=${saunafs_info_[mount${mount_id}]}
	if [[ ${saunafs_info_[is_windows_system]} -eq 1 ]]; then
		${saunafs_info_[umountcall${mount_id}]}
	else
		saunafs_fusermount -u ${mount_dir}
	fi
}

# saunafs_mount_unmount <id> <timeout>
saunafs_mount_unmount() {
	local mount_id=$1
	local timeout=${2:-'5 seconds'}
	local mount_cmd="${saunafs_info_[mnt${mount_id}_command]}"
	local mount_dir="${saunafs_info_[mount${mount_id}]}"
	local test_cmd="! pgrep -f -u saunafstest '\\<${mount_cmd}\\>.*${mount_dir}' >/dev/null"
	sync "${mount_dir}"
	saunafs_mount_unmount_async ${mount_id}
	wait_for "${test_cmd}" "$timeout"
	local test_mount="grep -q '${mount_dir}' /proc/mounts"
	assert_failure "${test_mount}"
}

# saunafs_mount_start <id> <mount_cmd>
saunafs_mount_start() {
	local mount_id=$1
	local mount_cmd=${2:-}
	if [[ $mount_cmd ]]; then
		configure_mount_ ${mount_id} ${mount_cmd}
	fi
	if [[ ${saunafs_info_[is_windows_system]} -eq 1 ]]; then
		${saunafs_info_[mntcall${mount_id}]}
	else
		do_mount_ ${mount_id}
	fi
}

# A bunch of private function of this module

create_sfsexports_cfg_() {
	local base="* / rw,alldirs,maproot=0"
	local meta_base="* . rw"
	local additional=${SFSEXPORTS_EXTRA_OPTIONS-}
	local meta_additional=${SFSEXPORTS_META_EXTRA_OPTIONS-}
	if [[ $additional ]]; then
		additional=",$additional"
	fi
	if [[ $meta_additional ]]; then
		meta_additional=",$meta_additional"
	fi
	# general entries
	echo "${base}${additional}"
	echo "${meta_base}${meta_additional}"
	# per-mount entries
	for ((mntid = 0; mntid < number_of_mounts; ++mntid)); do
		local this_mount_exports_variable="MOUNT_${mntid}_EXTRA_EXPORTS"
		local this_mount_exports=${!this_mount_exports_variable-}
		if [[ ${this_mount_exports} ]]; then
			echo "${base},password=${mntid}${additional},${this_mount_exports}"
		fi
	done
}

create_sfsgoals_cfg_() {
	local goal_name

	for i in {1..5}; do
		echo "${MASTER_CUSTOM_GOALS:-}" | tr '|' '\n' | grep "^$i " | cat
	done
	for i in {6..20}; do
		wildcards=
		for ((j = 0; j < i; j++)); do
			wildcards="$wildcards _"
		done
		(echo "${MASTER_CUSTOM_GOALS:-}" | tr '|' '\n' | grep "^$i ") || echo "$i $i: $wildcards"
	done
	if [[ $use_new_format == "true" ]]; then
		for i in {2..9}; do
			echo "$((21 + $i)) xor$i: \$xor$i"
		done
		for i in {2..4}; do
			echo "$((31 + 2 * (i - 2) + 0)) ec$i$((i - 1)): \$ec($i,$((i - 1)))"
			echo "$((31 + 2 * (i - 2) + 1)) ec$i$i: \$ec($i,$i)"
		done
	fi
}

create_sfstopology_cfg_() {
	echo '# empty topology...'
}

# Creates MAGIC_DEBUG_LOG which will cause test to fail is some error is logged by any daemon
create_magic_debug_log_entry_() {
	local servername=$1

	# By default, fail on all prefixes passed in DEBUG_LOG_FAIL_ON
	local prefixes=${DEBUG_LOG_FAIL_ON:-}

	local prefix
	# Create MAGIC_DEBUG_LOG_C config entry from all requested prefixes
	if [[ $prefixes ]]; then
		echo -n "MAGIC_DEBUG_LOG_C = "
		for prefix in $prefixes; do
			echo -n "$prefix:$ERROR_DIR/debug_log_errors_${servername}.log,"
		done
		echo
	fi | sed -e 's/,$//'
}

# Sometimes use Berkeley DB name storage
create_bdb_name_storage_entry_() {
	if (($RANDOM % 2)); then
		echo "USE_BDB_FOR_NAME_STORAGE = 0"
	else
		echo "USE_BDB_FOR_NAME_STORAGE = 1"
	fi
}

create_mds_common_cfg_() {
	local this_module_cfg_variable="MASTER_${masterserver_id}_EXTRA_CONFIG"
	echo "PERSONALITY = master"
	echo "SYSLOG_IDENT = master_${masterserver_id}"
	echo "WORKING_USER = $(id -nu)"
	echo "WORKING_GROUP = $(id -ng)"
	echo "EXPORTS_FILENAME = ${saunafs_info_[master_exports]}"
	echo "TOPOLOGY_FILENAME = ${saunafs_info_[master_topology]}"
	echo "CUSTOM_GOALS_FILENAME = ${saunafs_info_[master_custom_goals]}"
	echo "DATA_PATH = ${masterserver_data_path}"
	echo "ADMIN_PASSWORD = ${saunafs_info_[admin_password]}"
	echo "USE_CHUNKSERVER_SIDE_CHUNK_LOCK = 1"
	create_magic_debug_log_entry_ "master_${masterserver_id}"
	echo "${MASTER_EXTRA_CONFIG-}" | tr '|' '\n'
	echo "${!this_module_cfg_variable-}" | tr '|' '\n'
	create_bdb_name_storage_entry_
	echo "METADATA_BACKEND = ${saunafs_info_[metadata_backend]}"
}

add_lines_master_cfg_() {
	lines=$1
	lines_with_newline=$(echo "${lines}" | tr '|' '\n')
	echo "${lines_with_newline}" >> "${saunafs_info_[master${saunafs_info_[current_master]}_cfg]}"
}

create_sfsmaster_master_cfg_() {
	create_mds_common_cfg_
	echo "MATONT_LISTEN_PORT = ${saunafs_info_[matont]}"
	echo "MATOML_LISTEN_PORT = ${saunafs_info_[matoml]}"
	echo "MATOCS_LISTEN_PORT = ${saunafs_info_[matocs]}"
	echo "MATOCL_LISTEN_PORT = ${saunafs_info_[matocl]}"
	echo "MATOTS_LISTEN_PORT = ${saunafs_info_[matots]}"
	echo "METADATA_CHECKSUM_INTERVAL = 1"
}

create_sfsmds_cfg_() {
	create_mds_common_cfg_
	# MDS 0 uses global ports (for client/chunkserver connections)
	# Other MDSs will use their own local ports (like shadows do)
	if [[ ${masterserver_id} -eq 0 ]]; then
		echo "MATONT_LISTEN_PORT = ${saunafs_info_[matont]}"
		echo "MATOML_LISTEN_PORT = ${saunafs_info_[matoml]}"
		echo "MATOCS_LISTEN_PORT = ${saunafs_info_[matocs]}"
		echo "MATOCL_LISTEN_PORT = ${saunafs_info_[matocl]}"
		echo "MATOTS_LISTEN_PORT = ${saunafs_info_[matots]}"
	else
		echo "MATONT_LISTEN_PORT = ${masterserver_matont_port}"
		echo "MATOML_LISTEN_PORT = ${masterserver_matoml_port}"
		echo "MATOCS_LISTEN_PORT = ${masterserver_matocs_port}"
		echo "MATOCL_LISTEN_PORT = ${masterserver_matocl_port}"
		echo "MATOTS_LISTEN_PORT = ${masterserver_matots_port}"
	fi

	echo "FDB_CLUSTER_FILE = /tmp/leil-fdb-test/conf/fdb.cluster"
	# The default listen host is the wildcard, which is not a dialable address; without a
	# concrete address to advertise in the cluster registry, an MDS refuses to start.
	echo "MDS_ADVERTISE_HOST = 127.0.0.1"
	# Test-only: every answer from an MDS's saved directory rows is read from FDB again.
	echo "MDS_DEBUG_CHECK_DIRECTORY_ROWS = 1"
}

create_sfsmaster_shadow_cfg_() {
	local this_module_cfg_variable="MASTER_${masterserver_id}_EXTRA_CONFIG"
	echo "PERSONALITY = shadow"
	echo "SYSLOG_IDENT = shadow_${masterserver_id}"
	echo "WORKING_USER = $(id -nu)"
	echo "WORKING_GROUP = $(id -ng)"
	echo "EXPORTS_FILENAME = ${saunafs_info_[master_exports]}"
	echo "TOPOLOGY_FILENAME = ${saunafs_info_[master_topology]}"
	echo "CUSTOM_GOALS_FILENAME = ${saunafs_info_[master_custom_goals]}"
	echo "DATA_PATH = ${masterserver_data_path}"
	echo "MATONT_LISTEN_PORT = ${masterserver_matont_port}"
	echo "MATOML_LISTEN_PORT = ${masterserver_matoml_port}"
	echo "MATOCS_LISTEN_PORT = ${masterserver_matocs_port}"
	echo "MATOCL_LISTEN_PORT = ${masterserver_matocl_port}"
	echo "MATOTS_LISTEN_PORT = ${masterserver_matots_port}"
	echo "MASTER_HOST = $(get_ip_addr)"
	echo "MASTER_PORT = ${saunafs_info_[matoml]}"
	echo "METADATA_CHECKSUM_INTERVAL = 1"
	echo "ADMIN_PASSWORD = ${saunafs_info_[admin_password]}"
	create_magic_debug_log_entry_ "shadow_${masterserver_id}"
	echo "${MASTER_EXTRA_CONFIG-}" | tr '|' '\n'
	echo "${!this_module_cfg_variable-}" | tr '|' '\n'
	create_bdb_name_storage_entry_
	echo "METADATA_BACKEND = ${saunafs_info_[metadata_backend]}"
}

saunafs_make_conf_for_shadow() {
	local target=$1
	cp -f "${saunafs_info_[master${target}_shadow_cfg]}" "${saunafs_info_[master${target}_cfg]}"
}

saunafs_make_conf_for_master() {
	local new_master=$1
	local old_master=${saunafs_info_[current_master]}
	# move master responsibility to new masterserver
	cp -f "${saunafs_info_[master${new_master}_master_cfg]}" "${saunafs_info_[master${new_master}_cfg]}"
	saunafs_info_[master_cfg]=${saunafs_info_[master${new_master}_master_cfg]}
	saunafs_info_[master_data_path]=${saunafs_info_[master${new_master}_data_path]}
	saunafs_info_[current_master]=$new_master
}

saunafs_current_master_id() {
	echo ${saunafs_info_[current_master]}
}

prepare_common_metadata_server_files_() {
	create_sfsexports_cfg_ >"$etcdir/sfsexports.cfg"
	create_sfstopology_cfg_ >"$etcdir/sfstopology.cfg"
	create_sfsgoals_cfg_ >"$etcdir/sfsgoals.cfg"
	saunafs_info_[master_exports]="$etcdir/sfsexports.cfg"
	saunafs_info_[master_topology]="$etcdir/sfstopology.cfg"
	saunafs_info_[master_custom_goals]="$etcdir/sfsgoals.cfg"
	get_next_port_number "saunafs_info_[matont]"
	get_next_port_number "saunafs_info_[matoml]"
	get_next_port_number "saunafs_info_[matocl]"
	get_next_port_number "saunafs_info_[matocs]"
	get_next_port_number "saunafs_info_[matots]"
}

add_metadata_server_() {
	local masterserver_id=$1
	local personality=$2

	local masterserver_matont_port
	local masterserver_matoml_port
	local masterserver_matocl_port
	local masterserver_matocs_port
	local masterserver_matots_port
	local masterserver_data_path=$vardir/master${masterserver_id}
	local masterserver_master_cfg=$etcdir/sfsmaster${masterserver_id}_master.cfg
	local masterserver_mds_cfg=$etcdir/sfsmaster${masterserver_id}_mds.cfg
	local masterserver_shadow_cfg=$etcdir/sfsmaster${masterserver_id}_shadow.cfg
	local masterserver_cfg=$etcdir/sfsmaster${masterserver_id}.cfg

	get_next_port_number masterserver_matont_port
	get_next_port_number masterserver_matoml_port
	get_next_port_number masterserver_matocl_port
	get_next_port_number masterserver_matocs_port
	get_next_port_number masterserver_matots_port
	mkdir "$masterserver_data_path"
	create_sfsmaster_master_cfg_ >"$masterserver_master_cfg"
	create_sfsmaster_shadow_cfg_ >"$masterserver_shadow_cfg"

	if [[ "${saunafs_info_[metadata_backend]}" == "FILE" ]]; then
		if [[ "$personality" == "master" ]]; then
			cp "$masterserver_master_cfg" "$masterserver_cfg"
			echo -n 'SFSM NEW' >"$masterserver_data_path/metadata.${master_data_file_extension}"
		elif [[ "$personality" == "shadow" ]]; then
			cp "$masterserver_shadow_cfg" "$masterserver_cfg"
		else
			test_fail "Wrong personality $personality"
		fi
	elif [[ "${saunafs_info_[metadata_backend]}" == "FDB" ]]; then
		create_sfsmds_cfg_ >"$masterserver_mds_cfg"
		cp "$masterserver_mds_cfg" "$masterserver_cfg"
	elif [[ "${saunafs_info_[metadata_backend]}" == "FORKLESS" ]]; then
		if [[ "$personality" == "master" ]]; then
			cp "$masterserver_master_cfg" "$masterserver_cfg"
		elif [[ "$personality" == "shadow" ]]; then
			cp "$masterserver_shadow_cfg" "$masterserver_cfg"
		else
			test_fail "Wrong personality $personality"
		fi
		echo "FDB_CLUSTER_FILE = /tmp/leil-fdb-test/conf/fdb.cluster" >>"$masterserver_cfg"
	fi

	saunafs_info_[master${masterserver_id}_shadow_cfg]=$masterserver_shadow_cfg
	saunafs_info_[master${masterserver_id}_master_cfg]=$masterserver_master_cfg
	saunafs_info_[master${masterserver_id}_cfg]=$masterserver_cfg
	saunafs_info_[master${masterserver_id}_data_path]=$masterserver_data_path
	saunafs_info_[master${masterserver_id}_matont]=$masterserver_matont_port
	saunafs_info_[master${masterserver_id}_matoml]=$masterserver_matoml_port
	saunafs_info_[master${masterserver_id}_matocl]=$masterserver_matocl_port
	saunafs_info_[master${masterserver_id}_matocs]=$masterserver_matocs_port
	saunafs_info_[master${masterserver_id}_matots]=$masterserver_matots_port
}

create_sfsmetalogger_cfg_() {
	echo "WORKING_USER = $(id -nu)"
	echo "WORKING_GROUP = $(id -ng)"
	echo "DATA_PATH = ${saunafs_info_[master_data_path]}"
	echo "MASTER_HOST = $(get_ip_addr)"
	echo "MASTER_PORT = ${saunafs_info_[matoml]}"
	create_magic_debug_log_entry_ "sfsmetalogger"
	echo "${METALOGGER_EXTRA_CONFIG-}" | tr '|' '\n'
}

prepare_metalogger_() {
	create_sfsmetalogger_cfg_ >"$etcdir/sfsmetalogger.cfg"
	saunafs_info_[metalogger_cfg]="$etcdir/sfsmetalogger.cfg"
}

baseMetadataPath="/mnt/ramdisk/metadata/sauna_nullb"
baseDataPath="/mnt/zoned/sauna_nullb"

# Creates the needed emulated zoned devices for a given chunkserver number.
#
# The function also creates the needed directories for the metadata and data
# paths of the chunkserver. The metadata path is created in the ramdisk and the
# data path is created in the zoned device. The function also formats and mounts
# the zoned device using the zonefs filesystem.
#
# Parameters:
# - chunkserver_index (optional): The chunkserver number.
#   Defaults to "chunkserver_id".
#
# Usage:
# create_emulated_devices_for_cs_number_ [chunkserver_index]
#
create_emulated_zoned_devices_for_cs_number_() {
	if [[ ! $use_zoned_disks || ! $use_ramdisk ]]; then
        return
    fi

	local chunkserver_index=${1:-chunkserver_id}
	local n=${disks_per_chunkserver}
	local zoned_prefix="zonefs:"
	local firstDisk=$(echo "${chunkserver_index} * ${n}" | bc)
	local lastDisk=$(echo "${firstDisk} + ${n} - 1" | bc)

	for disk_number in $(seq -w ${firstDisk} ${lastDisk}); do
		if mount | grep "sauna_nullb${disk_number}" &>/dev/null; then
			sudo umount -l "${baseDataPath}${disk_number}" &>/dev/null
		fi

		create_zoned_nullb 4096 $zone_size_mb $number_of_conv_zones \
			$number_of_seq_zones ${disk_number}

		if [ -b /dev/sauna_nullb${disk_number} ]; then
			local devPath="/dev/sauna_nullb${disk_number}"
		elif [ -b /dev/nullb${disk_number} ]; then
			local devPath="/dev/nullb${disk_number}"
		fi

		sudo mkzonefs -f -o perm=666 "${devPath}" &>/dev/null

		local metadataPath="${baseMetadataPath}${disk_number}"
		local dataPath="${baseDataPath}${disk_number}"

		if [ ! -d "${metadataPath}" ]; then
			mkdir -pm 777 "${metadataPath}"
		fi

		# Mount point
		if [ ! -d "${dataPath}" ]; then
			sudo mkdir -pm 777 "${dataPath}"
		fi

		sudo mount -t zonefs "${devPath}" "${dataPath}"
	done
}

disable_chunkserver_disk() {
	chunkserver_id=$1
	disk_id=$2
	hdd_file="${saunafs_info_[chunkserver${chunkserver_id}_hdd]}"
	line_num=$((disk_id + 1))
	sed -i "${line_num}s/^/# /" "$hdd_file"
	saunafs_chunkserver_daemon "${chunkserver_id}" reload || {
		echo "Failed to reload chunkserver ${chunkserver_id} after disabling disk ${disk_id}"
		return 1
	}
	echo "Disabled disk ${disk_id} for chunkserver ${chunkserver_id}"
}

reenable_chunkserver_disk() {
	chunkserver_id=$1
	disk_id=$2
	hdd_file="${saunafs_info_[chunkserver${chunkserver_id}_hdd]}"
	line_num=$((disk_id + 1))
	# Remove "# " at the start of the line
	sed -i "${line_num}s/^# //" "$hdd_file"
	saunafs_chunkserver_daemon "${chunkserver_id}" reload || {
		echo "Failed to reload chunkserver ${chunkserver_id} after re-enabling disk ${disk_id}"
		return 1
	}
	echo "Re-enabled disk ${disk_id} for chunkserver ${chunkserver_id}"
}

create_sfshdd_cfg_() {
	local n=$disks_per_chunkserver
	local zoned_prefix=""

	if [[ $use_zoned_disks && $use_ramdisk ]]; then
		zoned_prefix="zonefs:"
		local firstDisk=$(echo "${chunkserver_id} * ${n}" | bc)
		local lastDisk=$(echo "${firstDisk} + ${n} - 1" | bc)

		for disk_number in $(seq -w ${firstDisk} ${lastDisk}); do
			local metadataPath="${baseMetadataPath}${disk_number}"
			local dataPath="${baseDataPath}${disk_number}"

			echo "${zoned_prefix}${metadataPath} | ${dataPath}"
		done
	elif [[ $use_ramdisk ]]; then
		local disk_number
		for ((disk_number = 0; disk_number < n; disk_number++)); do
			# Use path provided in env variable, if present generate some pathname otherwise.
			local this_disk_variable="CHUNKSERVER_${chunkserver_id}_DISK_${disk_number}"
			if [[ ${!this_disk_variable-} ]]; then
				local disk_dir=${!this_disk_variable}
			else
				local disk_dir=$RAMDISK_DIR/hdd_${chunkserver_id}_${disk_number}
			fi
			mkdir -pm 777 "${disk_dir}"
			echo "${zoned_prefix}${disk_dir}"
		done
	else
		for d in "${disks[@]:$((n * chunkserver_id)):$n}"; do
			echo "${zoned_prefix}${d}/meta | ${d}/data"
		done
	fi
}

# Creates LABEL entry for chunkserver's config from CHUNKSERVER_LABELS variable which is in a form:
# 0,1,2,3:hdd|4,5,6,7:ssd
# Usage: create_chunkserver_label_entry_ <chunkserver_id>
create_chunkserver_label_entry_() {
	local csid=$1
	tr '|' "\n" <<<"${CHUNKSERVER_LABELS-}" | awk -F: '$1~/(^|,)'$csid'(,|$)/ {print "LABEL = "$2}'
}

add_lines_sfschunkserver_cfg_() {
	lines=$1
	chunkserver_id=$2
	lines_with_newline=$(echo "${lines}" | tr '|' '\n')
	echo "${lines_with_newline}" >> "${saunafs_info_[chunkserver${chunkserver_id}_cfg]}"
}

create_sfschunkserver_cfg_() {
	local this_module_cfg_variable="CHUNKSERVER_${chunkserver_id}_EXTRA_CONFIG"
	echo "SYSLOG_IDENT = chunkserver_${chunkserver_id}"
	echo "WORKING_USER = $(id -nu)"
	echo "WORKING_GROUP = $(id -ng)"
	echo "DATA_PATH = $chunkserver_data_path"
	echo "HDD_CONF_FILENAME = $hdd_cfg"
	echo "HDD_LEAVE_SPACE_DEFAULT = 128MiB"
	echo "MASTER_HOST = $ip_address"
	echo "MASTER_PORT = ${saunafs_info_[matocs]}"
	echo "CSSERV_LISTEN_PORT = $csserv_port"
	echo "WRITE_BUFFERING_SIZE_MB = 64"
	create_chunkserver_label_entry_ "${chunkserver_id}"
	create_magic_debug_log_entry_ "chunkserver_${chunkserver_id}"
	echo "${CHUNKSERVER_EXTRA_CONFIG-}" | tr '|' '\n'
	echo "${!this_module_cfg_variable-}" | tr '|' '\n'
}

add_chunkserver_() {
	local chunkserver_id=$1
	local csserv_port
	local chunkserver_data_path=$vardir/chunkserver_$chunkserver_id
	local hdd_cfg=$etcdir/sfshdd_$chunkserver_id.cfg
	local chunkserver_cfg=$etcdir/sfschunkserver_$chunkserver_id.cfg

	create_emulated_zoned_devices_for_cs_number_ ${chunkserver_id}

	# Allow custom hdd file content directly from the tests
	local custom_hdd_variable="CHUNKSERVER${chunkserver_id}_HDD_CONTENT"

	if [[ ${!custom_hdd_variable-} ]]; then
		echo "${!custom_hdd_variable}" > "${hdd_cfg}"
	else
		create_sfshdd_cfg_ > "${hdd_cfg}"
	fi

	get_next_port_number csserv_port
	create_sfschunkserver_cfg_ >"$chunkserver_cfg"
	mkdir -p "$chunkserver_data_path"
	sfschunkserver -c "$chunkserver_cfg" start

	saunafs_info_[chunkserver${chunkserver_id}_port]=$csserv_port
	saunafs_info_[chunkserver${chunkserver_id}_cfg]=$chunkserver_cfg
	saunafs_info_[chunkserver${chunkserver_id}_hdd]=$hdd_cfg
}

# create_leilfs_api_env_ <id> <port>: emit the LEILFS_* environment for one
# leilfs-api instance pointed at the running master. Tests may inject extra
# "KEY=VALUE" lines via API_EXTRA_CONFIG or API_<id>_EXTRA_CONFIG (pipe-
# separated), matching the *_EXTRA_CONFIG convention of the other daemons.
create_leilfs_api_env_() {
	local api_id=$1
	local api_port=$2
	local this_api_cfg_variable="API_${api_id}_EXTRA_CONFIG"
	# localhost is fine here: same as the CGI server below.
	echo "LEILFS_MASTER_ENDPOINTS=localhost:${saunafs_info_[matocl]}"
	echo "LEILFS_API_HOST=localhost"
	echo "LEILFS_API_PORT=${api_port}"
	echo "LEILFS_ADMIN_ENABLED=true"
	echo "LEILFS_RATE_LIMIT_ENABLED=false"
	echo "LEILFS_LOG_LEVEL=debug"
	echo "${API_EXTRA_CONFIG-}" | tr '|' '\n'
	echo "${!this_api_cfg_variable-}" | tr '|' '\n'
}

# add_api_server_ <id>: allocate a port, write the env, start the leilfs-api
# daemon and wait until it is ready. Mirrors add_chunkserver_/add_metadata_server_.
add_api_server_() {
	local api_id=$1
	local api_port
	local api_data_path=${vardir}/api_${api_id}
	local api_env=${etcdir}/leilfs_api_${api_id}.env

	command -v leilfs-api >/dev/null \
		|| test_fail "leilfs-api not found on PATH (build/install it; it lives in \$SAUNAFS_ROOT/sbin)"
	command -v curl >/dev/null \
		|| test_fail "curl not found (required to probe the leilfs-api /readyz endpoint)"

	get_next_port_number api_port
	mkdir -p "${api_data_path}"
	create_leilfs_api_env_ "${api_id}" "${api_port}" >"${api_env}"

	saunafs_info_[api${api_id}_port]=${api_port}
	saunafs_info_[api${api_id}_env]=${api_env}
	saunafs_info_[api${api_id}_pidfile]=${api_data_path}/leilfs-api.pid
	saunafs_info_[api${api_id}_log]=${api_data_path}/leilfs-api.log

	leilfs_api_daemon "${api_id}" start
	# Bump the count as soon as the daemon is launched (not after readiness
	# succeeds), so a server that never becomes ready is still reaped by
	# leilfs_stop_all_api_servers at teardown instead of being leaked.
	saunafs_info_[api_server_count]=$(( ${saunafs_info_[api_server_count]:-0} + 1 ))
	# Wait for readiness; on failure surface the daemon log (which test_cleanup
	# would otherwise wipe) before failing, so the cause is diagnosable on CI.
	if ! wait_for "leilfs_api_ready ${api_id}" "$(timeout_rescale_seconds 30) seconds"; then
		echo "leilfs-api ${api_id} did not become ready; log follows:" >&2
		cat "${saunafs_info_[api${api_id}_log]}" >&2 || true
		test_fail "leilfs-api ${api_id} did not become ready"
	fi
}

function validate_and_append_fuse_options() {
	local prefix=$1
	local mount_cmd=$2
	local this_fuse_options_variable="FUSE_${prefix}_EXTRA_CONFIG"
	local fuse_options=""

	for fuse_option in $(echo ${FUSE_EXTRA_CONFIG-} | tr '|' '\n'); do
		fuse_option_name=$(echo $fuse_option | cut -f1 -d'=' |
			tr '[:upper:]' '[:lower:]')
		${mount_cmd} --help |& grep " -o ${fuse_option_name}[ =]" >/dev/null ||
			test_fail "Your libfuse doesn't support $fuse_option_name flag"
		fuse_options+="-o $fuse_option "
	done

	for fuse_option in $(echo ${!this_fuse_options_variable-} | tr '|' '\n'); do
		fuse_option_name=$(echo $fuse_option | cut -f1 -d'=' |
			tr '[:upper:]' '[:lower:]')
		${mount_cmd} --help |& grep " -o ${fuse_option_name}[ =]" >/dev/null ||
			test_fail "Your libfuse doesn't support $fuse_option_name flag"
		fuse_options+="-o $fuse_option "
	done

	echo $fuse_options
}

create_sfsmount_cfg_() {
	local this_mount_cfg_variable="MOUNT_${1}_EXTRA_CONFIG"
	local this_mount_exports_variable="MOUNT_${1}_EXTRA_EXPORTS"

	# Make the tests more robust by randomizing write flush packet usage if not set by the test.
	if [[ ${saunafs_info_[mount_use_write_flush_packet]} == NOT_SET ]]; then
		echo "sfsusewriteflushpacket=$((RANDOM % 2))"
	else
		echo "sfsusewriteflushpacket=${saunafs_info_[mount_use_write_flush_packet]}"
	fi

	# General config for all mounts
	echo "sfsmaster=$ip_address"
	echo "sfsport=${saunafs_info_[matocl]}"
	echo "${MOUNT_EXTRA_CONFIG-}" | tr '|' '\n'

	# Mount specific config and exports
	echo "${!this_mount_cfg_variable-}" | tr '|' '\n'
	if [[ ${!this_mount_exports_variable-} ]]; then
		# we want custom exports options, so we need to identify with a password
		echo "sfspassword=${1}"
	fi
}

windows_do_mount_() {
	local mount_cfg=$1
	local drive=$2
	local mount_dir=$3
	local user_id=$4
	local group_id=$5
	local mount_id=$6
	local fuse_options=$(validate_and_append_fuse_options "${mount_id}" "${SAFS_MOUNT_COMMAND}")
	${SAFS_MOUNT_COMMAND} -c ${mount_cfg} -D ${drive}: --uid $user_id --gid $group_id ${fuse_options} &
	disown $!

	local counter=0
	while cmd.exe /C "IF EXIST ${drive}: EXIT 1" ; do
		counter=$((counter + 1))
		if ((counter > 5)); then
			return 1
		fi
		sleep 3
	done

	sudo mount -t drvfs ${drive}: $mount_dir
}

windows_do_umount_() {
	sudo umount -l $2
	${SAFS_MOUNT_COMMAND} -u ${1}:
}

do_mount_() {
	local mount_id=$1
	local workingdir=$TEMP_DIR/var/mount$mount_id
	# Make sure mount process is in a writable directory (for core dumps)
	mkdir -p $workingdir
	cd $workingdir
	for try in $(seq 1 $max_tries); do
		${saunafs_info_[mntcall${mount_id}]} && return 0
		echo "Retrying in 1 second ($try/$max_tries)..."
		sleep 1
	done
	echo "Cannot mount in $mount_dir, exiting"
	cd -
	exit 2
}

configure_mount_() {
	local mount_id=$1
	local mount_cmd=$2
	local mount_cfg=${saunafs_info_[mount${mount_id}_cfg]}
	local mount_dir=${saunafs_info_[mount${mount_id}]}
	local fuse_options=$(validate_and_append_fuse_options "${mount_id}" "${mount_cmd}")
	local call="${command_prefix} ${mount_cmd} -c ${mount_cfg} ${mount_dir} ${fuse_options}"
	saunafs_info_[mntcall${mount_id}]=$call
	saunafs_info_[mnt${mount_id}_command]=${mount_cmd}
}

windows_prepare_mount_() {
	local mount_id=$1
	local mount_dir_letter=$(echo -n $mount_id | tr '[0-9]' '[f-o]')
	local mount_big_dir_letter=$(echo -n $mount_id | tr '[0-9]' '[F-O]')
	local mount_dir="/mnt/$mount_dir_letter"
	local mount_cfg=$etcdir/sfsmount${mount_id}.cfg
	local user_id=$2
	local group_id=$3
	create_sfsmount_cfg_ ${mount_id} > "$mount_cfg"

	local mount_call="windows_do_mount_ $mount_cfg ${mount_big_dir_letter} ${mount_dir} $user_id $group_id ${mount_id}"
	local umount_call="windows_do_umount_ ${mount_big_dir_letter} ${mount_dir}"

	if [ ! -d "$mount_dir" ]; then
		sudo mkdir "$mount_dir"
	fi

	saunafs_info_[mount${mount_id}]=$mount_dir
	saunafs_info_[mount${mount_id}_cfg]=$mount_cfg
	saunafs_info_[mntcall${mount_id}]=$mount_call
	saunafs_info_[mnt${mount_id}_command]="${SAFS_MOUNT_COMMAND}"
	saunafs_info_[umountcall${mount_id}]=$umount_call
	saunafs_info_[mount_win_path${mount_id}]=${mount_big_dir_letter}:
}

unix_prepare_mount_() {
	local mount_id=$1
	local mount_dir=$mntdir/sfs${mount_id}
	local mount_cfg=$etcdir/sfsmount${mount_id}.cfg
	local sfsmount_available=false
	if $(which sfsmount &>/dev/null); then sfsmount_available=true; fi
	create_sfsmount_cfg_ ${mount_id} >"$mount_cfg"
	mkdir -p "$mount_dir"
	saunafs_info_[mount${mount_id}]="$mount_dir"
	saunafs_info_[mount${mount_id}_cfg]="$mount_cfg"
	max_tries=30

	if [ -z ${SAFS_MOUNT_COMMAND+x} ]; then
		if [ "$sfsmount_available" = true ]; then
			SAFS_MOUNT_COMMAND=sfsmount
			echo "Using libfuse3 for mounting filesystem."
		else
			echo "No sfsmount executable available, exiting"
			exit 2
		fi
	fi

	configure_mount_ ${mount_id} ${SAFS_MOUNT_COMMAND}
}

add_mount_() {
	local mount_id=$1
	local user_id=$2
	local group_id=$3

	if [[ ${saunafs_info_[is_windows_system]} -eq 1 ]]; then
		windows_prepare_mount_ $mount_id $user_id $group_id
	else
		unix_prepare_mount_ $mount_id
	fi

	max_tries=30
	do_mount_ ${mount_id}
}

add_cgi_server_() {
	local cgi_server_port
	local pidfile="$vardir/saunafs-cgiserver.pid"
	get_next_port_number cgi_server_port
	saunafs-cgiserver -P "$cgi_server_port" -p "$pidfile"
	saunafs_info_[cgi_pidfile]=$pidfile
	saunafs_info_[cgi_port]=$cgi_server_port
	saunafs_info_[cgi_url]="http://localhost:$cgi_server_port/leil.cgi?masterhost=localhost&masterport=${saunafs_info_[matocl]}"
	echo "CGI URL: ${saunafs_info_[cgi_url]}"
}

# Some helper functions for tests to manipulate the existing installation

sfs_dir_info() {
	if (($# != 2)); then
		echo "Incorrect usage of saunafs dir_info with args $*"
		exit 2
	fi
	field=$1
	file=$2
	saunafs_command dirinfo "$file" | grep -w "$field" | grep -o '[0-9]*'
}

find_first_chunkserver_with_chunks_matching() {
	local pattern=$1
	local count=${saunafs_info_[chunkserver_count]}
	local chunkserver
	for ((chunkserver = 0; chunkserver < count; ++chunkserver)); do
		local hdds=$(get_metadata_path "${saunafs_info_[chunkserver${chunkserver}_hdd]}")
		if [[ $(find $hdds -type f -name "$pattern") ]]; then
			echo $chunkserver
			return 0
		fi
	done
	return 1
}

readonly chunk_metadata_extension=".met"
readonly chunk_data_extension=".dat"

get_metadata_path() {
	echo $(cat $1 | sed -e 's/*//' -e 's/zonefs://' | cut -d '|' -f 1)
}

get_data_path() {
	echo $(cat $1 | sed -e 's/*//' -e 's/zonefs://' | cut -d '|' -f 2)
}

get_current_master_sessions_file() {
  echo "${saunafs_info_[master${saunafs_info_[current_master]}_data_path]}/sessions.sfs"
}

# print enabled chunkserver hdd paths on selected server, one per line
get_chunkserver_hdds_() {
	local chunkserver_number=$1

	sed -E \
		-e '/^[[:space:]]*#/d' \
		-e '/^[[:space:]]*$/d' \
		-e 's/\*//g' \
		-e 's/^zonefs://' \
		-e 's/\|.*$//' \
		-e 's/[[:space:]]+$//' \
		"${saunafs_info_[chunkserver${chunkserver_number}_hdd]}"
}

# print absolute paths of all chunk files on selected server, one per line
find_chunkserver_chunks() {
	local chunkserver_number=$1
	local chunk_metadata_pattern="chunk*${chunk_metadata_extension}"
	local chunk_data_pattern="chunk*${chunk_data_extension}"
	shift

	local hdds
	hdds=$(get_chunkserver_hdds_ ${chunkserver_number})

	if [[ -z ${hdds} ]]; then
		return 0
	fi

	if (($# > 0)); then
		find ${hdds} "(" -name "${chunk_data_pattern}" \
			-o -name "${chunk_metadata_pattern}" ")" -a "(" "$@" ")"
	else
		find ${hdds} "(" -name "${chunk_data_pattern}" \
			-o -name "${chunk_metadata_pattern}" ")"
	fi
}

# print absolute paths of all metadata chunk files on selected server, one per line
find_chunkserver_metadata_chunks() {
	local chunkserver_number=$1
	local chunk_metadata_pattern="chunk*${chunk_metadata_extension}"
	shift

	local hdds
	hdds=$(get_chunkserver_hdds_ ${chunkserver_number})

	if [[ -z ${hdds} ]]; then
		return 0
	fi

	local -a extended_args=()
	if (($# > 0)); then
		extended_args+=(-a "(" "$@" ")")
	fi

	find ${hdds} "(" -name "${chunk_metadata_pattern}" ")" "${extended_args[@]}"
}

# print absolute paths of all chunk files on all servers used in test, one per line
find_all_chunks() {
	local count=${saunafs_info_[chunkserver_count]}
	local chunkserver
	for ((chunkserver = 0; chunkserver < count; ++chunkserver)); do
		find_chunkserver_chunks ${chunkserver} "$@"
	done
}

# print absolute paths of all metadata chunk files on all servers used in test, one per line
find_all_metadata_chunks() {
	local count=${saunafs_info_[chunkserver_count]}
	local chunkserver
	for ((chunkserver = 0; chunkserver < count; ++chunkserver)); do
		find_chunkserver_metadata_chunks ${chunkserver} "$@"
	done
}

# print absolute paths of all trashed chunk files on selected server, one per
# line
find_chunkserver_trashed_chunks() {
	local chunkserver_number=$1
	local chunk_metadata_pattern="chunk*${chunk_metadata_extension}.*"
	local chunk_data_pattern="chunk*${chunk_data_extension}.*"
	shift

	local trash_bins
	trash_bins=$(
		get_chunkserver_hdds_ ${chunkserver_number} | sed -E \
			-e 's@/?$@/.trash.bin/@'
	)

	if [[ -z ${trash_bins} ]]; then
		return 0
	fi

	if (($# > 0)); then
		find ${trash_bins} "(" -name "${chunk_data_pattern}" \
			-o -name "${chunk_metadata_pattern}" ")" -a "(" "$@" ")"
	else
		find ${trash_bins} "(" -name "${chunk_data_pattern}" \
			-o -name "${chunk_metadata_pattern}" ")"
	fi
}

# print absolute paths of all trashed chunk files on all servers used in test,
# one per line
find_all_trashed_chunks() {
	local count=${saunafs_info_[chunkserver_count]}
	local chunkserver
	for ((chunkserver = 0; chunkserver < count; ++chunkserver)); do
		find_chunkserver_trashed_chunks ${chunkserver} "$@"
	done
}

# A useful shortcut for saunafs-admin
# Usage: saunafs_admin_master_no_password <command> [option...]
# Calls saunafs-admin with the given command and and automatically adds address
# of the master server
saunafs_admin_master_no_password() {
	local command="$1"
	shift
	saunafs-admin "$command" localhost "${saunafs_info_[matocl]}" --porcelain "$@"
}

# A useful shortcut for saunafs-admin commands which require authentication
# Usage: saunafs_admin_master <command> [option...]
# Calls saunafs-admin with the given command and and automatically adds address
# of the master server and authenticates
saunafs_admin_master() {
	local command="$1"
	shift
	local port=${saunafs_info_[matocl]}
	saunafs-admin "$command" localhost "$port" "$@" <<<"${saunafs_info_[admin_password]}"
}

# A generic function to run old SaunaFS admin commands.
#
# Usage examples:
# saunafs_old_admin_master info
# saunafs_old_admin_master list-chunkservers
# saunafs_old_admin_master list-mounts
saunafs_old_admin_master() {
	local command="$1"
	shift
	local port=${saunafs_info_[matocl]}
	"$SAUNAFSXX_DIR/bin/saunafs-admin" "$command" localhost "$port" "$@"
}

# A useful shortcut for saunafs-admin commands which require authentication
# Usage: saunafs_admin_shadow <n> <command> [option...]
# Calls saunafs-admin with the given command and and automatically adds address
# of the n'th shadow master server and authenticates
saunafs_admin_shadow() {
	local id="$1"
	local command="$2"
	shift 2
	local port=${saunafs_info_[master${id}_matocl]}
	saunafs-admin "$command" localhost "$port" "$@" <<<"${saunafs_info_[admin_password]}"
}

# Stops the active master server without dumping metadata
saunafs_stop_master_without_saving_metadata() {
	saunafs_admin_master stop-master-without-saving-metadata
	assert_eventually "! sfsmaster -c ${saunafs_info_[master_cfg]} isalive"
}

# print the number of fully operational chunkservers
saunafs_ready_chunkservers_count() {
	saunafs-admin ready-chunkservers-count localhost ${saunafs_info_[matocl]}
}

# saunafs_wait_for_ready_chunkservers <num> -- waits until <num> chunkservers are fully operational
saunafs_wait_for_ready_chunkservers() {
	local chunkservers=$1
	local port=${saunafs_info_[matocl]}
	while [[ "$(saunafs-admin ready-chunkservers-count localhost $port 2>/dev/null | cat)" != "$chunkservers" ]]; do
		sleep 0.1
	done
}

saunafs_wait_for_all_ready_chunkservers() {
	saunafs_wait_for_ready_chunkservers ${saunafs_info_[chunkserver_count]}
}

# saunafs_shadow_synchronized <num> -- check if shadow <num> is fully synchronized with master
saunafs_shadow_synchronized() {
	local num=$1
	local port1=${saunafs_info_[matocl]}
	local port2=${saunafs_info_[master${num}_matocl]}
	local admin1="saunafs-admin metadataserver-status --porcelain localhost $port1"
	local admin2="saunafs-admin metadataserver-status --porcelain localhost $port2"
	if [[ "$($admin1 | cut -f3)" == "$($admin2 | cut -f3)" ]]; then
		return 0
	else
		return 1
	fi
}

# Prints number of chunks on each chunkserver in the following form:
# <ip1>:<port1>:<label> <chunks1>
# <ip2>:<port2>:<label> <chunks2>
# ...
saunafs_rebalancing_status() {
	saunafs_admin_master_no_password \
		list-chunkservers | sort | awk '$2 == "'$SAUNAFS_VERSION'" {print $1":"$10,$3}'
}

# Prints the master's cluster-wide reconstructible-copy count, not EC part count.
# An EC chunk with too few registered parts counts as zero, as if none were known.
# Inspect per-file parts when testing partial registration.
count_chunk_copies() {
	get_value_from_dirinfo_and_admin_info \
		"$(saunafs-admin info localhost "${saunafs_info_[matocl]}" 2>/dev/null)" "Chunk copies"
}

# Tells if the hdd configuration line is for a zoned disk
function is_zoned_device() {
	if [[ "${1}" = *zonefs* ]]; then
		echo true
	else
		echo false
	fi
}

# Checks no iobuffers are in use in the chunkservers.
# Adds around 15s to the test.
sfschunkserver_check_no_buffer_in_use() {
	# Make sure some time passes to get dead csentries cleaned up
	add_lines_master_cfg_ "CHUNKS_WRITE_REP_LIMIT = 1|CHUNKS_READ_REP_LIMIT = 1|`
		`CHUNKS_LOOP_MIN_TIME = 10000"
	saunafs_master_daemon reload
	sleep 10

	chunkserver_count=${saunafs_info_[chunkserver_count]}
	# Add the MAGIC_DEBUG_LOG option to the chunkservers and reload
	for ((i=0; i<chunkserver_count; ++i)); do
		add_lines_sfschunkserver_cfg_ "MAGIC_DEBUG_LOG=${TEMP_DIR}/log|`
			`LOG_LEVEL=debug|LOG_FLUSH_ON=DEBUG|HDD_TEST_FREQ=10000" ${i}
		saunafs_chunkserver_daemon ${i} reload
	done

	sleep 5

	# Assert that the last 5 seconds of log contains chunkserver_count lines with:
	# "Current total buffer blocks per operation: read 0, write 0, chunk copy 0"
	# Plus, the last chunkserver_count lines should be unique disregarding the timestamp.
	# The difference should be the CS pid. This means that the buffers were released correctly.
	last_total_entries=$(
		grep '(releaseOldIoBuffers) Current total' "${TEMP_DIR}/log" | tail -n \
			${chunkserver_count} | awk '{for(i=4;i<=NF;++i) printf "%s%s", $i, (i<NF?" ":"\n")}'
	)
	full_zeroes=$(echo "${last_total_entries}" | grep -c 'read 0, write 0, chunk copy 0')
	unique_count=$(echo "${last_total_entries}" | sort | uniq | wc -l)

	assert_equals "${chunkserver_count}" "${full_zeroes}"
	assert_equals "${chunkserver_count}" "${unique_count}"
}

# The output lines from `dirinfo` and `admin info` are formatted as:
# "key (possibly with spaces): value"
# For example: "FS objects: 5"
# Uses awk (instead of grep/cut) to match the label exactly in field 1.
# This avoids collisions like "size" matching "realsize" and trims whitespace safely.
function get_value_from_dirinfo_and_admin_info() {
	local content="${1}"
	local key="${2}"
	echo "${content}" | awk -F: -v key="${key}" '
		/:/ {
			label = $1
			sub(/^[[:space:]]+/, "", label)
			sub(/[[:space:]]+$/, "", label)

			# Exact key match on label (left side of ":").
			if (label == key) {
				value = $0
				sub(/^[^:]*:[[:space:]]*/, "", value)
				sub(/[[:space:]]*$/, "", value)
				print value
				exit
			}
		}
	'
}
