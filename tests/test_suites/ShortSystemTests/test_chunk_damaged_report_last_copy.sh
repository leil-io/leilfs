# When the only copy of a chunk is reported damaged, Master keeps the copy in the chunk, marked
# invalid, and stops handing it out. The chunk counts as lost, a block the damage did not touch no
# longer reads, a write or a truncate of the chunk fails as lost, and the chunkserver keeps the file
# for a manual repair.

# The chunkserver tests a chunk every second, the chunk loop runs from the start and the file test
# every second; reads reach the chunkserver (no cache), and a read or write that no copy can serve
# fails after a few retries.
CHUNKSERVERS=1 \
	USE_RAMDISK=YES \
	MOUNT_EXTRA_CONFIG="sfscachemode=NEVER,sfsioretries=4" \
	CHUNKSERVER_EXTRA_CONFIG="HDD_TEST_FREQ = 1" \
	MASTER_EXTRA_CONFIG="CHUNKS_LOOP_MIN_TIME = 1 \
		|OPERATIONS_DELAY_INIT = 0 \
		|FILE_TEST_LOOP_MIN_TIME = 1" \
	setup_local_empty_saunafs info

cd "${info[mount0]}"
FILE_SIZE=1M file-generate file
assert_equals 1 "$(saunafs fileinfo file | grep -c copy)"
mapfile -t dataFiles < <(find_all_chunks -name "*.dat")
assert_equals 1 "${#dataFiles[@]}"
damagedData=${dataFiles[0]}
cp "${damagedData}" "${TEMP_DIR}/undamaged.dat"

# Corrupt the first data block; the periodic self-test of the chunkserver reports the copy damaged.
dd if=/dev/urandom of="${damagedData}" bs=1 seek=4096 count=64 conv=notrunc status=none
assert_eventually 'grep -q "crc error on block: 0" "${ERROR_DIR}/syslog.log"'

# Master no longer hands out the copy and counts the chunk as lost: fileinfo and checkfile count no
# copy, the file test lists the file as unavailable, and the health report has, for goal 1, no safe
# chunk, no endangered chunk and one lost chunk.
assert_eventually 'saunafs fileinfo file | grep -q "no valid copies"'
assert_awk_finds '/chunks with 0 copies: *1$/' "$(saunafs checkfile file)"
assert_eventually_prints 1 \
	"saunafs_admin_master list-defective-files --unavailable --porcelain | wc -l"
assert_equals "AVA 1 0 0 1" \
	"$(saunafs-admin chunks-health --porcelain localhost "${info[matocl]}" | grep "^AVA 1 ")"

# Readers get no copy, so even a block the damage did not touch fails to read.
assert_failure dd if=file of=/dev/null bs=64K skip=15 count=1 iflag=fullblock status=none
assert_eventually 'grep -q "read file error.*no valid copies" "${ERROR_DIR}/syslog.log"'

# A write to the chunk fails as lost, and so does a truncate inside it, so the chunk keeps its
# version.
version=$(saunafs fileinfo file | grep -o "ver:[0-9]*")
assert_matches '^ver:[0-9]+$' "${version}"
assert_failure dd if=/dev/urandom of=file bs=64K seek=2 count=1 conv=notrunc status=none
assert_eventually 'grep -q "write file error.*Chunk lost" "${ERROR_DIR}/syslog.log"'
assert_failure truncate -s 512K file
assert_eventually 'grep -q "truncate file.*Chunk lost" "${ERROR_DIR}/syslog.log"'
assert_equals "${version}" "$(saunafs fileinfo file | grep -o "ver:[0-9]*")"

# The chunk loop logs the copy as an invalid part on every pass and leaves it alone: two passes
# later the chunkserver still keeps the file for a manual repair.
passes=$(grep -c "invalid part on" "${ERROR_DIR}/syslog.log")
assert_eventually '(( $(grep -c "invalid part on" "${ERROR_DIR}/syslog.log") >= passes + 2 ))'
assert_success test -f "${damagedData}"

# The manual repair: with the original bytes back on disk and the chunkserver restarted, the copy
# counts again. A file repair does not erase the chunk, and the file reads and takes a write.
assert_success dd if="${TEMP_DIR}/undamaged.dat" of="${damagedData}" conv=notrunc status=none
assert_success saunafs_chunkserver_daemon 0 restart
saunafs_wait_for_all_ready_chunkservers
assert_success saunafs filerepair file
assert_eventually 'file-validate file'
assert_success dd if=/dev/urandom of=file bs=64K seek=2 count=1 conv=notrunc status=none
