timeout_set 3 minutes

# Closing a file must release the inode it was opened on, even when its path no longer leads
# there: the file may have been deleted through the handle being closed, deleted or replaced
# while another handle still holds it, or renamed while open. A mount that missed such files
# would keep them open for good and keep reporting them to the master, which then never frees
# them. The path also stops leading there when its directory is renamed or another mount changes
# the file, and cannot be looked up at all while the master is unreachable. After every case,
# once nothing is held open, no session may have open files. Reads, writes, size queries,
# truncation and syncing through a handle kept open must likewise reach the file it was opened on.

# Open files of all sessions together, or "unavailable" when the master cannot be asked, so a
# master that is still starting never reads as zero open files.
check_open_files() {
	saunafs-admin list-sessions localhost "${info[matocl]}" 2>/dev/null |
		awk -F': ' '/Open files: / {sum += $2; n++} END {print (n ? sum : "unavailable")}'
}

# Holds the given number of files open in a new directory until stop_holder.
start_holder() {
	local directory=$1
	local count=$2
	local ready_file="${TEMP_DIR}/ready_${directory##*/}"
	hold-open-files "${directory}" "${count}" "${ready_file}" &
	holder_pid=$!
	assert_eventually "test -e '${ready_file}'" '1 minute'
	assert_eventually_prints "${count}" check_open_files '30 seconds'
}

# Closes the files held by start_holder and checks the session has none open afterwards.
stop_holder() {
	kill "${holder_pid}"
	local holder_status=0
	wait "${holder_pid}" || holder_status=$?
	assert_equals 0 "${holder_status}"
	assert_eventually_prints 0 check_open_files '30 seconds'
}

# Writes a line to the given descriptor. A function so that expect_success can check the write:
# a redirection after expect_success would apply to expect_success itself.
write_to_descriptor() {
	echo "$2" >&"$1"
}

# Prints the given file (or standard input), followed by "(read failed)" if reading fails, so
# the check comparing the output fails rather than the failed read stopping the test.
read_file() {
	cat "$@" || echo '(read failed)'
}

# Size, truncation and syncing through an open descriptor, which bash cannot do itself. Python
# works on the same descriptor, inherited from the shell.
descriptor_size() {
	python3 -c 'import os, sys; print(os.fstat(int(sys.argv[1])).st_size)' "$1"
}
truncate_descriptor() {
	python3 -c 'import os, sys; os.ftruncate(int(sys.argv[1]), int(sys.argv[2]))' "$1" "$2"
}
sync_descriptor() {
	python3 -c 'import os, sys; os.fsync(int(sys.argv[1]))' "$1"
}

# Opens a new file twice, to write and to read, then renames, deletes or replaces it through this
# mount or the other one. Through the descriptors still open it then writes, syncs, checks the
# size, truncates and reads. All of it must reach the opened file, while its path leads nowhere
# or to the file that took its name. Failures are recorded without stopping, so every case
# reports its result, each named by MESSAGE.
check_open_handles() {
	local side=$1
	local change=$2
	local mount=${info[mount0]}
	if [[ ${side} == other ]]; then mount=${other}; fi
	local MESSAGE="${change} through ${side} mount"
	local file="handles/${change}_through_${side}"
	local data="written through the open descriptor"
	local kept="written"
	# Longer than the data written, so data written into it by mistake shows in its size too.
	local replacement="replacement, longer than the data written through the open descriptor"
	local write_fd read_fd
	exec {write_fd}<>"${file}" {read_fd}<"${file}"
	case "${change}" in
		renamed)
			expect_success mv "${mount}/${file}" "${mount}/${file}_moved"
			;;
		deleted)
			expect_success rm "${mount}/${file}"
			;;
		replaced)
			expect_success mv "${mount}/${file}" "${mount}/${file}_moved"
			echo "${replacement}" > "${mount}/${file}"
			;;
	esac
	# Lets cached directory entries and file attributes expire, as they would for a file kept
	# open a while, so the calls below reach the mount.
	sleep 2
	expect_success write_to_descriptor "${write_fd}" "${data}"
	expect_success sync_descriptor "${write_fd}"
	expect_equals "$((${#data} + 1))" "$(descriptor_size "${write_fd}" || echo '(fstat failed)')"
	expect_success truncate_descriptor "${write_fd}" "${#kept}"
	expect_equals "${kept}" "$(read_file <&"${read_fd}")"
	exec {write_fd}>&- {read_fd}<&-
	if [[ ${change} != deleted ]]; then
		expect_equals "${kept}" "$(read_file "${mount}/${file}_moved")"
	fi
	if [[ ${change} == replaced ]]; then
		expect_equals "${replacement}" "$(read_file "${mount}/${file}")"
	fi
}

MOUNTS=2 \
	USE_RAMDISK=YES \
	MOUNT_EXTRA_CONFIG="sfsreportreservedperiod=1" \
	setup_local_empty_saunafs info

cd "${info[mount0]}"
other="${info[mount1]}"

held_count=10

# Deleted after being closed.
for ((i = 0; i < 100; i++)); do
	echo "data ${i}" > "deleted_${i}"
done
assert_success rm deleted_*
assert_eventually_prints 0 check_open_files '30 seconds'

# Overwritten: opened again with truncation, several times each.
for ((round = 0; round < 3; round++)); do
	for ((i = 0; i < 50; i++)); do
		echo "round ${round}" > "overwritten_${i}"
	done
done
assert_eventually_prints 0 check_open_files '30 seconds'

# Opened and closed by several processes at once.
parallel_pids=()
for ((job = 0; job < 8; job++)); do
	(
		for ((i = 0; i < 50; i++)); do
			echo "job ${job}" > "parallel_${job}_${i}"
			cat "parallel_${job}_${i}" > /dev/null
		done
	) &
	parallel_pids+=($!)
done
for pid in "${parallel_pids[@]}"; do
	job_status=0
	wait "${pid}" || job_status=$?
	assert_equals 0 "${job_status}"
done
assert_eventually_prints 0 check_open_files '30 seconds'

# Renamed while open.
start_holder renamed "${held_count}"
for ((i = 0; i < held_count; i++)); do
	assert_success mv "renamed/file_${i}" "renamed/moved_${i}"
done
stop_holder

# Deleted while another handle still holds them: they stay open until closed.
start_holder held_deleted "${held_count}"
assert_success rm held_deleted/file_*
assert_eventually_prints "${held_count}" check_open_files '30 seconds'
stop_holder

# Replaced by a rename while held, and renamed over an existing file while held.
start_holder replaced "${held_count}"
for ((i = 0; i < held_count; i++)); do
	echo "new ${i}" > "replaced/source_${i}"
	echo "old ${i}" > "replaced/target_${i}"
done
for ((i = 0; i < held_count / 2; i++)); do
	assert_success mv "replaced/source_${i}" "replaced/file_${i}"
done
for ((i = held_count / 2; i < held_count; i++)); do
	assert_success mv "replaced/file_${i}" "replaced/target_${i}"
done
# The sources and targets written above are released at the next report; the held files stay.
assert_eventually_prints "${held_count}" check_open_files '30 seconds'
stop_holder

# The directory holding the open files renamed through the other mount. The wait lets this
# mount's cached directory entries expire, as they would for a file kept open a while.
start_holder in_directory "${held_count}"
assert_success mv "${other}/in_directory" "${other}/moved_directory"
sleep 2
stop_holder

# Held files deleted and renamed through the other mount.
start_holder changed_elsewhere "${held_count}"
for ((i = 0; i < held_count / 2; i++)); do
	assert_success rm "${other}/changed_elsewhere/file_${i}"
done
for ((i = held_count / 2; i < held_count; i++)); do
	assert_success mv "${other}/changed_elsewhere/file_${i}" "${other}/changed_elsewhere/moved_${i}"
done
stop_holder

# Read and written through handles kept open after the file was renamed, deleted or replaced,
# through this mount and through the other one.
mkdir handles
for side in this other; do
	for change in renamed deleted replaced; do
		check_open_handles "${side}" "${change}"
	done
done
assert_eventually_prints 0 check_open_files '30 seconds'

# Closed while the master is down: the mount releases them once it is connected again. The shell
# leaves the mount first, as commands started from inside it would wait on the mount for minutes
# while the master is down.
cd "${TEMP_DIR}"
start_holder "${info[mount0]}/master_down" "${held_count}"
saunafs_master_daemon stop
sleep 5
kill "${holder_pid}"
holder_status=0
wait "${holder_pid}" || holder_status=$?
assert_equals 0 "${holder_status}"
saunafs_master_daemon start
assert_eventually_prints 0 check_open_files '1 minute'
