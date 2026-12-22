timeout_set 2 minutes

# A usual upgrade path: a new shadow is installed on the current version and joins a cluster whose
# master still runs a release from before the data file rebrand, on *.sfs. Deployment seeds the
# new shadow with metadata.leil (from metadata.leil.empty), so it runs on *.leil while the master
# is on *.sfs. Data files are transferred by number, not by name, so this must work: the shadow
# synchronizes metadata, changelogs and sessions under its own names, takes over with the same
# state, and the former master, upgraded, rejoins as a shadow on its *.sfs files.

legacy_version="5.13.0"

CHUNKSERVERS=1 \
	MASTERSERVERS=2 \
	USE_RAMDISK=YES \
	START_WITH_LEGACY_SAUNAFS=YES \
	SAUNAFSXX_TAG="${legacy_version}" \
	SAUNAFSXX_TAG_APT="${legacy_version}-1" \
	MOUNT_EXTRA_CONFIG="sfscachemode=NEVER" \
	setup_local_empty_saunafs info

saunafs_wait_for_all_ready_chunkservers

old_master_path="${info[master0_data_path]}"
new_shadow_path="${info[master1_data_path]}"

write_files() {
	for ((i = $1; i <= $2; i++)); do
		echo "content $i" > "${info[mount0]}/file$i"
	done
}

check_contents() {
	local last="$1"
	assert_eventually "grep -qx 'content $last' '${info[mount0]}/file$last'"
	for ((i = 1; i <= last; i++)); do
		assert_equals "content $i" "$(cat "${info[mount0]}/file$i")"
	done
}

# Lists the data files in $1 under the names other than the expected ones ($2)
unexpected_files() {
	local other=leil
	[[ $2 == leil ]] && other=sfs
	find "$1" -regextype posix-egrep \
		-regex ".*/(metadata|changelog|sessions|stats)\.${other}([.].*)?" ! -name '*.empty'
}

# The state of the file system as seen through the mount, to compare it across a promotion
fs_state() {
	( cd "${info[mount0]}" && find . | sort | while read -r file; do
		stat -c '%i %F %n %a %u %g %s %Y' "$file"
		if [[ -f $file ]]; then
			md5sum < "$file"
		fi
	done )
}

# Promotes shadow $1 after killing the active master, as uRaft does
promote_shadow() {
	local old_master new_master="$1"
	old_master=$(saunafs_current_master_id)
	assert_success saunafs_master_daemon kill
	saunafs_make_conf_for_shadow "${old_master}"
	saunafs_make_conf_for_master "${new_master}"
	assert_success saunafs_master_daemon reload
	assert_eventually "saunafs-admin info localhost ${info[matocl]} >/dev/null"
}

# The cluster runs the released version, on the old names
assert_success test "${SAUNAFS_VERSION}" != "${legacy_version}"
assert_equals 1 "$(saunafs_old_admin_master info | grep -c "v${legacy_version//./\\.}$")"
write_files 1 10
assert_success saunafs_old_admin_master save-metadata <<<"${info[admin_password]}"
assert_file_exists "${old_master_path}/metadata.sfs"
assert_equals "" "$(unexpected_files "${old_master_path}" sfs)"

# A new shadow on the current version, seeded with metadata.leil as deployment does
assert_equals "" "$(ls -A "${new_shadow_path}")"
echo -n 'SFSM NEW' > "${new_shadow_path}/metadata.leil"
assert_success saunafs_master_n 1 start
assert_eventually 'saunafs_shadow_synchronized 1'
write_files 11 20
assert_eventually 'saunafs_shadow_synchronized 1'

# It keeps the new names for everything it received, and the master keeps the old ones. The
# metadata it downloaded replaced the seeded empty file.
assert_file_exists "${new_shadow_path}/metadata.leil"
assert_not_equal 'SFSM NEW' "$(head -c 8 "${new_shadow_path}/metadata.leil")"
assert_file_exists "${new_shadow_path}/sessions.leil"
assert_not_equal "" "$(ls "${new_shadow_path}" | grep '^changelog\.leil')"
assert_equals "" "$(unexpected_files "${new_shadow_path}" leil)"
assert_equals "" "$(unexpected_files "${old_master_path}" sfs)"

# It takes over with the same state: files and metadata, without remounting
state_before=$(fs_state)
promote_shadow 1
check_contents 20
assert_no_diff "${state_before}" "$(fs_state)"
write_files 21 30
check_contents 30
assert_success saunafs_admin_master save-metadata
assert_file_exists "${new_shadow_path}/metadata.leil.1"
assert_equals "" "$(unexpected_files "${new_shadow_path}" leil)"

# The former master, upgraded, rejoins as a shadow and stays on its old names
assert_success saunafs_master_n 0 start
assert_eventually 'saunafs_shadow_synchronized 0'
write_files 31 40
assert_eventually 'saunafs_shadow_synchronized 0'
assert_file_exists "${old_master_path}/metadata.sfs"
assert_file_exists "${old_master_path}/sessions.sfs"
assert_not_equal "" "$(ls "${old_master_path}" | grep '^changelog\.sfs')"
assert_equals "" "$(unexpected_files "${old_master_path}" sfs)"
assert_equals "" "$(unexpected_files "${new_shadow_path}" leil)"
check_contents 40
