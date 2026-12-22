# Helpers for tests of the locks chunkservers keep on the parts of a chunk that a client writes.
#
# The metadata server gives one writer at a time a grant on the chunk, and has each chunkserver
# lock its part for that writer. The write session, the client's connection that writes the part,
# ends the part's lock. A part that no session opened keeps its lock after the grant ended, and the
# chunk stays locked, until the metadata server asks the chunkserver to release it: when the next
# writer comes, or when its chunk loop visits the chunk.
#
# A test that sources this file starts chunkserver <n> with LOG_FLUSH_ON = TRACE and
# MAGIC_DEBUG_LOG = ${TEMP_DIR}/chunkserver_<n>.log, where the chunkserver logs each lock. A chunk
# id is the one in those logs and in the names of the part files: 16 hex digits.

# What chunkserver ${1} logged so far
chunkserver_log() {
	cat "${TEMP_DIR}/chunkserver_${1}.log" 2>/dev/null
}

# "<id>_<version>" of the first chunk of file ${1}, empty while the file has no chunk
first_chunk_and_version_of() {
	leil fileinfo "${1}" | awk '/chunk 0:/ {print $3}'
}

# The id of the first chunk of file ${1}, empty while the file has no chunk
first_chunk_id_of() {
	local chunk
	chunk=$(first_chunk_and_version_of "${1}")
	echo "${chunk%%_*}"
}

# Waits until file ${1}, which a client is starting to write, exists and has a chunk
wait_for_first_chunk_of() {
	assert_success wait_for "[[ -n \"\$(first_chunk_id_of '${1}' 2>/dev/null)\" ]]" '60 seconds'
}

# The data files of the parts of chunk ${1} on the chunkservers named after it
chunk_part_files() {
	local chunk="${1}" csid
	shift
	for csid in "${@}"; do
		find_chunkserver_chunks "${csid}" -name "*_${chunk}_*${chunk_data_extension}"
	done
}

# Whether chunkserver ${1} installed a lock on its part of chunk ${2}
chunk_lock_installed() {
	chunkserver_log "${1}" | grep -q "chunk lock installed: chunkId ${2},"
}

# Whether the metadata server ended a grant on chunk ${1}. A grant that only expires (after 120 s)
# logs nothing and unlocks the chunk by itself; once it is ended, the locks of the parts keep the
# chunk locked. The changelog names the chunk by its decimal id.
chunk_unlock_in_changelog() {
	grep -qF "|UNLOCK($((16#${1})))" "${info[master_data_path]}/changelog.sfs"
}

# Stops chunkserver ${1} without closing its connections, so that whoever asks it something waits
# until resume_frozen_chunkserver
frozen_chunkserver=""
freeze_chunkserver() {
	frozen_chunkserver=$(saunafs_chunkserver_daemon "${1}" test | sed 's/.*pid: //')
	assert_success test -n "${frozen_chunkserver}"
	kill -STOP "${frozen_chunkserver}"
}

resume_frozen_chunkserver() {
	kill -CONT "${frozen_chunkserver}"
}

# Whether the metadata server logged after byte ${1} of the syslog that a client, whichever it is,
# closed its connection
client_left_since() {
	tail -c "+$((${1} + 1))" /var/log/syslog |
		grep -q 'connection with client .* has been closed by peer'
}

# Kills the client of mount ${1} and its writers, the processes named after it, and waits until the
# metadata server saw the client leave
kill_client() {
	local mount_point="${info[mount${1}]}" syslog_size
	shift
	syslog_size=$(stat -c %s /var/log/syslog)
	kill -9 "${@}" 2>/dev/null || true
	pkill -9 -f "${mount_point}" || true
	saunafs_fusermount -u -z "${mount_point}" 2>/dev/null || true
	assert_success wait_for "! pgrep -f '${mount_point}' > /dev/null" '10 seconds'
	assert_success wait_for "client_left_since ${syslog_size}" '30 seconds'
}

# Waits up to ${2} for the background writer ${1} to end, and checks that it succeeded
wait_for_writer_success() {
	local status=0
	assert_success wait_for "! kill -0 ${1} 2>/dev/null" "${2}"
	wait "${1}" || status=$?
	assert_equals 0 "${status}"
}

# Leaves chunk locks that no write session used. The client of mount 0 starts to write
# ${TEMP_DIR}/data to each of the files ${@} (paths below the mount point, in an EC(2,1) directory)
# while chunkserver 2 is frozen, and is killed before the metadata server answers it. The parts on
# chunkservers 0 to 2 are then locked for a client that is gone, and the grants have ended. The ids
# of the chunks go to ${abandoned_chunks}, in the order of the files.
abandon_write_starts() {
	local file chunk csid
	local -a writers=()
	freeze_chunkserver 2
	for file in "${@}"; do
		dd if="${TEMP_DIR}/data" of="${info[mount0]}/${file}" bs=64K conv=fsync status=none &
		writers+=($!)
	done

	# Chunkservers 0 and 1 locked their parts: only the frozen one keeps the client waiting
	abandoned_chunks=()
	for file in "${@}"; do
		wait_for_first_chunk_of "${info[mount1]}/${file}"
		chunk=$(first_chunk_id_of "${info[mount1]}/${file}")
		abandoned_chunks+=("${chunk}")
		for csid in 0 1; do
			assert_success wait_for "chunk_lock_installed ${csid} ${chunk}" '60 seconds'
		done
	done

	kill_client 0 "${writers[@]}"

	# The frozen chunkserver locks its parts too, and with its answers the metadata server ends the
	# grants. From here on only a release of the locks unlocks the chunks.
	resume_frozen_chunkserver
	for chunk in "${abandoned_chunks[@]}"; do
		assert_success wait_for "chunk_lock_installed 2 ${chunk}" '60 seconds'
		MESSAGE="No verdict: the grant on chunk ${chunk} was not ended" \
			assert_success wait_for "chunk_unlock_in_changelog ${chunk}" '10 seconds'
	done
}
