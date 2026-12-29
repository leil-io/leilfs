# Helpers for tests of files kept open while they are renamed, deleted or replaced. A test that
# sources them runs in a directory of its first mount and names the same directory, seen through
# its second mount, in ${other}. start_holder names its files file_0 to file_<count - 1>, and
# check_open_handles works in a directory named handles, which the test creates.

# Open files of all sessions together, or "unavailable" when the master cannot be asked, so a
# master that is still starting never reads as zero open files.
count_open_files() {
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
	assert_eventually_prints "${count}" count_open_files '30 seconds'
}

# Closes the files held by start_holder and checks the session has none open afterwards.
stop_holder() {
	kill "${holder_pid}"
	local holder_status=0
	wait "${holder_pid}" || holder_status=$?
	assert_equals 0 "${holder_status}"
	assert_eventually_prints 0 count_open_files '30 seconds'
}

# Writes a line to the given descriptor. A function so that expect_success can check the write:
# a redirection after expect_success would apply to expect_success itself.
write_to_descriptor() {
	echo "$2" >&"$1"
}

# Prints the given file (or standard input), followed by "(read failed)" if reading fails, so
# the check comparing the output fails rather than the failed read stopping the test.
read_or_mark_failed() {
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

WINDOWS_POWERSHELL=/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe

# Opens a new file twice, to write and to read, then renames, deletes or replaces it through this
# mount or the other one. Through the descriptors still open it then writes, syncs, checks the
# size, truncates and reads. All of it must reach the opened file, while its path leads nowhere
# or to the file that took its name. Failures are recorded without stopping, so every case
# reports its result, each named by MESSAGE.
check_open_handles() {
	local side=$1
	local change=$2
	local mount=.
	if [[ ${side} == other ]]; then mount=${other}; fi
	local MESSAGE="${change} through ${side} mount"
	local file="handles/${change}_through_${side}"
	local data="written through the open descriptor"
	local kept="written"
	# Longer than the data written, so data written into it by mistake shows in its size too.
	local replacement="replacement, longer than the data written through the open descriptor"
	local write_fd read_fd holder_out holder_in windows_holder_pid
	if is_windows_system; then
		# Keep the file open in a Windows process, as the programs of a real client do. Through
		# WSL2 the size and truncate requests would go by the name the file was opened with, on
		# any Windows drive, and never reach the handle kept open.
		coproc WINDOWS_HOLDER { "${WINDOWS_POWERSHELL}" -NoProfile -ExecutionPolicy Bypass \
			-File "$(wslpath -w "${SOURCE_DIR}/tests/tools/windows/use_open_file.ps1")" \
			"$(wslpath -w .)\\${file//\//\\}" "${data}" "${#kept}"; }
		windows_holder_pid=${WINDOWS_HOLDER_PID}
		exec {holder_out}<&"${WINDOWS_HOLDER[0]}" {holder_in}>&"${WINDOWS_HOLDER[1]}"
		local ready=
		read -r -t "$(timeout_rescale_seconds 10)" ready <&"${holder_out}" || true
		assert_equals ready "${ready%$'\r'}"
	else
		exec {write_fd}<>"${file}" {read_fd}<"${file}"
	fi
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
	if is_windows_system; then
		echo >&"${holder_in}"
		expect_equals "$(printf '%s\n' write=ok sync=ok "size=$((${#data} + 1))" truncate=ok "read=${kept}")" \
			"$(tr -d '\r' <&"${holder_out}")"
		exec {holder_out}<&- {holder_in}>&-
		wait "${windows_holder_pid}" || true
	else
		expect_success write_to_descriptor "${write_fd}" "${data}"
		expect_success sync_descriptor "${write_fd}"
		expect_equals "$((${#data} + 1))" "$(descriptor_size "${write_fd}" || echo '(fstat failed)')"
		expect_success truncate_descriptor "${write_fd}" "${#kept}"
		expect_equals "${kept}" "$(read_or_mark_failed <&"${read_fd}")"
		exec {write_fd}>&- {read_fd}<&-
	fi
	if [[ ${change} != deleted ]]; then
		expect_equals "${kept}" "$(read_or_mark_failed "${mount}/${file}_moved")"
	fi
	if [[ ${change} == replaced ]]; then
		expect_equals "${replacement}" "$(read_or_mark_failed "${mount}/${file}")"
	fi
}
