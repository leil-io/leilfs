# Exercise the master's own dump child, without invoking metarestore.
CHUNKSERVERS=0 MOUNTS=0 METADATA_BACKEND=FILE \
	MASTER_EXTRA_CONFIG="MAGIC_PREFER_BACKGROUND_DUMP = 0" \
	LD_PRELOAD="${SAUNAFS_INSTALL_FULL_LIBDIR}/libchunk_operations_eio.so" \
	setup_local_empty_saunafs info

cd "${info[master_data_path]}"
assert_success saunafs_admin_master save-metadata
cp metadata.sfs "$TEMP_DIR/checkpoint"

# The fault injector matches the resolved descriptor path. Only the temporary dump fails.
ln -s chunk_fsync_EIO metadata.sfs.tmp
assert_failure saunafs_admin_master save-metadata
assert_success test -s chunk_fsync_EIO
assert_file_not_exists metadata.sfs.tmp
assert_success test ! -L metadata.sfs
assert_files_equal "$TEMP_DIR/checkpoint" metadata.sfs
assert_success test -s metadata.sfs.emergency

assert_success saunafs_admin_master save-metadata
