# Steps shared by the tests that damage the only copy of a chunk and then repair it by hand. The
# damaged copy is the one of "file", a file of one chunk with goal 1 on the only chunkserver.

chunkVersion() {
	saunafs fileinfo file | grep -o "ver:[0-9]*"
}

# Starts the cluster and writes the file. Sets ${version}, the version of its chunk, and
# ${dataFile}, the data file of the copy on the chunkserver, and saves the undamaged bytes for the
# repair.
#
# The chunkserver tests a chunk every second, the chunk loop runs from the start and the file test
# every second; reads reach the chunkserver (no cache), and a read or write that no copy can serve
# fails after a few retries.
setupFileWithOneCopy() {
	CHUNKSERVERS=1 \
		USE_RAMDISK=YES \
		MOUNT_EXTRA_CONFIG="sfscachemode=NEVER,sfsioretries=4" \
		CHUNKSERVER_EXTRA_CONFIG="HDD_TEST_FREQ = 1" \
		MASTER_EXTRA_CONFIG="CHUNKS_LOOP_MIN_TIME = 1 \
			|OPERATIONS_DELAY_INIT = 0 \
			|FILE_TEST_LOOP_MIN_TIME = 1" \
		setup_local_empty_saunafs info

	cd "${info[mount0]}" || test_fail "Cannot enter the mount"
	FILE_SIZE=1M file-generate file
	assert_eventually_prints 1 "saunafs fileinfo file | grep -c copy"
	version=$(chunkVersion)
	assert_matches '^ver:[0-9]+$' "${version}"

	local dataFiles
	mapfile -t dataFiles < <(find_all_chunks -name "*.dat")
	assert_equals 1 "${#dataFiles[@]}"
	dataFile=${dataFiles[0]}
	assert_success cp "${dataFile}" "${TEMP_DIR}/undamaged.dat"
}

# Corrupts the first data block of the copy and waits until the periodic self-test of the
# chunkserver finds the damage, which the chunkserver then reports.
damageCopy() {
	assert_success dd if=/dev/urandom of="${dataFile}" bs=1 seek=4096 count=64 conv=notrunc \
		status=none
	assert_eventually 'grep -q "crc error on block: 0" "${ERROR_DIR}/syslog.log"'
}

# Waits until the client has logged an error that matches ${2} at or after byte ${1} of the syslog.
assertClientErrorSince() {
	assert_eventually "tail -c '+${1}' '${ERROR_DIR}/syslog.log' | grep '${2}' >/dev/null"
}

# Readers get no copy, so even a block the damage did not touch fails to read. A write to the chunk
# and a truncate inside it fail as lost, so the chunk keeps the version it had before the damage.
# Only what the client logs from here on counts.
assertClientsGetNoCopy() {
	local logStart
	logStart=$(($(wc -c < "${ERROR_DIR}/syslog.log") + 1))

	assert_failure dd if=file of=/dev/null bs=64K skip=15 count=1 iflag=fullblock status=none
	assertClientErrorSince "${logStart}" "read file error.*no valid copies"

	assert_failure dd if=/dev/urandom of=file bs=64K seek=2 count=1 conv=notrunc status=none
	assertClientErrorSince "${logStart}" "write file error.*Chunk lost"

	assert_failure truncate -s 512K file
	assertClientErrorSince "${logStart}" "truncate file.*Chunk lost"

	assert_equals "${version}" "$(chunkVersion)"
}

# First half of the manual repair: puts the original bytes back on disk and restarts the
# chunkserver, so that the copy counts again.
restoreCopy() {
	assert_success dd if="${TEMP_DIR}/undamaged.dat" of="${dataFile}" conv=notrunc status=none
	assert_success saunafs_chunkserver_daemon 0 restart
}

# Second half of the manual repair: a file repair does not erase the chunk, and the file reads and
# takes a write.
repairFile() {
	saunafs_wait_for_all_ready_chunkservers
	assert_success saunafs filerepair file
	assert_eventually 'file-validate file'
	assert_success dd if=/dev/urandom of=file bs=64K seek=2 count=1 conv=notrunc status=none
}
