# Set up saunafs environment
MOUNTS=1
USE_RAMDISK=YES
setup_local_empty_saunafs info

cd "${info[mount0]}"

echo "Alicia starts testing this program." > alicia.txt

echo "List of sessions before test:"
saunafs-admin list-sessions localhost "${info[matocl]}"

sessions=$(saunafs-admin list-sessions localhost "${info[matocl]}")
session=$(awk '/^Session ID: / {print $3; exit}' <<< "${sessions}")
assert_matches '^[0-9]+$' "${session}"
num_files=$(grep "Open files: " <<< "${sessions}" | sed 's/^.*: //')

echo "Number of open files before test: $num_files"

expected_file_count=1

# Check if the number of open files decreased by 1 using expect_equals
expect_equals "$expected_file_count" "$num_files" "Integration test: Session count"

# Delete the original session; the mount may reconnect with a new session.
reply=$(saunafs-admin delete-session localhost "${info[matocl]}" "${session}")
assert_awk_finds '$0 == "Session deleted successfully"' "${reply}"

# The mount reconnects asynchronously and creates a replacement session.
assert_eventually_prints 1 \
	"saunafs-admin list-sessions localhost ${info[matocl]} | grep -c '^Session ID: '"

echo "List of sessions after test:"
updated_sessions=$(saunafs-admin list-sessions localhost "${info[matocl]}")
echo "${updated_sessions}"
assert_awk_finds_no "/^Session ID: ${session}$/" "${updated_sessions}"
num_files_after=$(grep "Open files: " <<< "${updated_sessions}" | sed 's/^.*: //')
expect_equals 0 "${num_files_after}" "Integration test: Session count"
