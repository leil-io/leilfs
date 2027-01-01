timeout_set 1 minute

# When the only copy of a chunk is reported damaged, the metadata server keeps the copy in the chunk
# for a manual repair and stops handing it out. The chunk counts as lost, a block the damage did not
# touch no longer reads, a write or a truncate of the chunk fails as lost, and the chunkserver keeps
# the file.

source test_suites/TestTemplates/test_chunk_damaged_report_last_copy.inc

setupFileWithOneCopy
damageCopy

# The copy is no longer handed out, and nothing moves it to another version.
assert_eventually 'saunafs fileinfo file | grep -q "no valid copies"'
assertClientsGetNoCopy

# The chunk counts as lost: checkfile counts no copy, the file test lists the file as unavailable,
# and the health report has, for goal 1, no safe chunk, no endangered chunk and one lost chunk.
assert_eventually 'saunafs checkfile file | grep -q "chunks with 0 copies: *1$"'
assert_eventually_prints 1 \
	"saunafs_admin_master list-defective-files --unavailable --porcelain | wc -l"
assert_eventually_prints "AVA 1 0 0 1" \
	'saunafs-admin chunks-health --porcelain localhost "${info[matocl]}" | grep "^AVA 1 "'

# The chunk loop of the in-memory backend logs the copy as an invalid part on every pass and leaves
# it alone: two passes later the chunkserver still keeps the file.
if [[ "${METADATA_BACKEND:-FILE}" == FILE ]]; then
	passes=$(grep -c "invalid part on" "${ERROR_DIR}/syslog.log")
	assert_eventually '(( $(grep -c "invalid part on" "${ERROR_DIR}/syslog.log") >= passes + 2 ))'
fi
assert_success test -f "${dataFile}"

# The manual repair brings the copy back.
restoreCopy
repairFile
