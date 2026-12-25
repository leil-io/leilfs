timeout_set 2 minutes

# A uRaft cluster of one metadata server (node 0) and two electors (nodes 1
# and 2). An elector votes, but it runs no metadata server and never leads.

CHUNKSERVERS=0 \
	MOUNTS=0 \
	USE_RAMDISK=YES \
	AUTO_SHADOW_MASTER=NO \
	MASTER_EXTRA_CONFIG="PERSONALITY=ha-cluster-managed" \
	MASTER_START_PARAM="-o ha-cluster-managed -o initial-personality=master" \
	setup_local_empty_saunafs info

# As on a node of a uRaft cluster: the master looks for the leading metadata
# server at the address all nodes share, here its own, and starts as a shadow
echo "MASTER_HOST = $(get_ip_addr)" >> "${info[master0_cfg]}"
echo "MASTER_PORT = ${info[matoml]}" >> "${info[master0_cfg]}"
assert_success saunafs_master_daemon restart -o ha-cluster-managed -o initial-personality=shadow

uraft_setup 2

master_personality() {
	saunafs-admin metadataserver-status --porcelain localhost "${info[matocl]}" | cut -f1
}

assert_no_leader_among() {
	local node
	for node in "$@"; do
		assert_not_equal LEADER "$(uraft_status "${node}" state)"
	done
}

assert_equals shadow "$(master_personality)"

# Alone, the metadata server has one vote of three and cannot lead
uraft_start 0
sleep 3
assert_no_leader_among 0
assert_equals shadow "$(master_personality)"

# The vote of one elector gives it a majority: it leads, promotes its master
# and takes the floating IP
uraft_start 1
assert_eventually_prints LEADER 'uraft_status 0 state' "20 seconds"
assert_eventually_prints master 'master_personality' "20 seconds"
assert_eventually 'uraft_has_floating_ip 0' "20 seconds"

uraft_start 2
assert_eventually_prints 0 'uraft_status 2 leader_id' "20 seconds"
assert_no_leader_among 1 2

# Without the metadata server the electors still hold two votes of three,
# but neither of them stands for election
uraft_stop 0
assert_success uraft_helper 0 demote
assert_eventually_prints shadow 'master_personality' "20 seconds"
assert_failure uraft_has_floating_ip 0
sleep 5
assert_no_leader_among 1 2
assert_failure uraft_has_floating_ip 1
assert_failure uraft_has_floating_ip 2

# An elector has no leil-master.cfg. What the unit of a package runs after a
# stop, demote in an RPM and drop-ip in a DEB, has to work without it, and
# must not start a metadata server.
for node in 1 2; do
	uraft_stop "${node}"
	assert_success uraft_helper "${node}" demote
	assert_success uraft_helper "${node}" drop-ip
done
assert_equals 1 "$(pgrep -u saunafstest -c -x 'sfsmaster|leil-master')"
assert_equals shadow "$(master_personality)"
