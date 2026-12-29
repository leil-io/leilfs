timeout_set 1 minute

# A chunkserver scans its disks while it serves requests, and a write that raises a chunk's version
# renames the files of the part it changes. The scan can then meet the new name of a part it has
# already registered: it must not take that file for a leftover copy and delete it.
#
# The scan is held at the end of the folder with the parts and then lists the folder again, so it
# meets the new names whatever the timing and the filesystem. A failure that starts with "No
# verdict" means that this did not happen, not that the scan deleted a part.
CHUNKSERVERS=1 \
	DISK_PER_CHUNKSERVER=1 \
	USE_RAMDISK=YES \
	CHUNKSERVER_EXTRA_CONFIG="MAGIC_DEBUG_LOG = ${TEMP_DIR}/chunkserver.log|LOG_FLUSH_ON = INFO" \
	MOUNT_EXTRA_CONFIG="sfscachemode=NEVER" \
	setup_local_empty_saunafs info

number_of_files=20
cd "${info[mount0]}"
for i in $(seq ${number_of_files}); do
	FILE_SIZE=100K assert_success file-generate "file${i}"
done
assert_equals ${number_of_files} $(find_chunkserver_metadata_chunks 0 | wc -l)

### Restart the chunkserver, and hold its scan once it has registered every part

saunafs_chunkserver_daemon 0 stop
: > "${TEMP_DIR}/chunkserver.log"
hold_file="${TEMP_DIR}/hold_scan"
touch "${hold_file}"
HOLD_CHUNK_SCAN_PATH="/chunks00/" \
	HOLD_CHUNK_SCAN_END_FILE="${hold_file}" \
	LD_PRELOAD="${SAUNAFS_INSTALL_FULL_LIBDIR}/libhold_chunk_scan.so" \
	saunafs_chunkserver_daemon 0 start
MESSAGE="No verdict: the scan was not held at the end of the folder" \
	assert_success wait_for "[[ -e '${hold_file}.held' ]]" '15 seconds'

### Overwrite the files: the first write after the restart raises the version of each chunk

for i in $(seq ${number_of_files}); do
	assert_success file-overwrite "file${i}"
done
MESSAGE="No verdict: the writes did not rename every part" \
	assert_equals 0 $(find_chunkserver_metadata_chunks 0 -name '*_00000001.met' | wc -l)

### Let the scan list the folder again, now with the new names

rm "${hold_file}"
MESSAGE="No verdict: the scan did not finish" \
	assert_success wait_for \
	"grep -q 'scanning disk .*: complete' '${TEMP_DIR}/chunkserver.log'" '15 seconds'

assert_equals ${number_of_files} $(find_chunkserver_metadata_chunks 0 | wc -l)
drop_caches
for i in $(seq ${number_of_files}); do
	MESSAGE="Reading file${i} after the scan" assert_success file-validate "file${i}"
done
