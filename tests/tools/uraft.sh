# uRaft nodes for system tests.
#
# All nodes run on this machine, so only node 0 can have a metadata server:
# it manages master 0 of the installation made by setup_local_empty_saunafs.
# Every other node is an elector. Each node has a directory with its
# configuration and a bin/ directory that comes first in the PATH of its
# leil-uraft:
#   leil-uraft-helper  the installed helper, made to read the files of this node
#   leil-master        node 0 only: the master, started with the configuration of master 0
#   sudo, ip           stand-ins that keep the floating IP in a file: the tests
#                      have no root and must not change the network

declare -gA uraft_info_

# uraft_setup <electors>
# Prepares node 0 for master 0 and that many electors. To be called after
# setup_local_empty_saunafs, with the master started as an HA-managed shadow.
uraft_setup() {
	local electors=$1
	local node_count=$((electors + 1))
	local helper helper_etc helper_data node other dir data

	helper="$(command -v leil-uraft-helper)"
	# The directories the installed helper was built to look into
	helper_etc="$(sed -n 's|^SAUNAFS_URAFT_CONFIG="\(.*\)/leil-uraft.cfg"$|\1|p' "${helper}")"
	helper_data="$(sed -n 's|^SAUNAFS_DATA_DIR="\(.*\)"$|\1|p' "${helper}")"
	if [[ -z "${helper_etc}" || -z "${helper_data}" ]]; then
		test_fail "Cannot find the configuration and data directories in ${helper}"
	fi

	uraft_info_[node_count]=${node_count}
	# An address from a block reserved for documentation, never on an interface
	uraft_info_[floating_ip]=192.0.2.1
	for ((node = 0; node < node_count; ++node)); do
		get_next_port_number "uraft_info_[node${node}_port]"
		get_next_port_number "uraft_info_[node${node}_status_port]"
		uraft_info_[node${node}_dir]="${TEMP_DIR}/saunafs/uraft${node}"
	done

	for ((node = 0; node < node_count; ++node)); do
		dir=${uraft_info_[node${node}_dir]}
		data="${dir}/data"
		mkdir -p "${dir}/bin" "${dir}/etc" "${data}"
		{
			for ((other = 0; other < node_count; ++other)); do
				echo "URAFT_NODE_ADDRESS = 127.0.0.1:${uraft_info_[node${other}_port]}"
			done
			echo "URAFT_ID = ${node}"
			echo "URAFT_STATUS_PORT = ${uraft_info_[node${node}_status_port]}"
			echo "LOCAL_MASTER_ADDRESS = 127.0.0.1"
			echo "LOCAL_MASTER_MATOCL_PORT = ${saunafs_info_[matocl]}"
			echo "URAFT_FLOATING_IP = ${uraft_info_[floating_ip]}"
			echo "URAFT_FLOATING_NETMASK = 255.255.255.255"
			echo "URAFT_FLOATING_IFACE = lo"
			echo "URAFT_ELECTOR_MODE = $((node > 0 ? 1 : 0))"
		} > "${dir}/etc/leil-uraft.cfg"

		if ((node == 0)); then
			ln -s "${saunafs_info_[master0_cfg]}" "${dir}/etc/leil-master.cfg"
			data=${saunafs_info_[master0_data_path]}
			cat > "${dir}/bin/leil-master" <<-END
				#!/usr/bin/env bash
				exec sfsmaster -c "${saunafs_info_[master0_cfg]}" "\$@"
			END
		fi

		sed -e "s|${helper_etc}|${dir}/etc|g" -e "s|${helper_data}|${data}|g" \
			"${helper}" > "${dir}/bin/leil-uraft-helper"

		cat > "${dir}/bin/sudo" <<-'END'
			#!/usr/bin/env bash
			exec "$@"
		END
		# ip [-f inet] addr add|delete <ip>/<mask> dev <iface>, ip addr show ...
		cat > "${dir}/bin/ip" <<-END
			#!/usr/bin/env bash
			state="${dir}/floating_ips"
			touch "\${state}"
			case " \$* " in
				*" addr add "*)
					address=\$(grep -oE '[0-9.]+/[0-9.]+' <<< "\$*")
					grep -qxF "\${address%%/*}" "\${state}" || echo "\${address%%/*}" >> "\${state}"
					;;
				*" addr delete "*)
					address=\$(grep -oE '[0-9.]+/[0-9.]+' <<< "\$*")
					sed -i "/^\${address%%/*}\$/d" "\${state}"
					;;
				*" addr show "*)
					sed 's|^|    inet |; s|\$|/32 scope global lo|' "\${state}"
					;;
				*)
					echo "ip stand-in: unexpected arguments: \$*" >&2
					exit 1
					;;
			esac
		END
		chmod +x "${dir}"/bin/*
	done
}

# uraft_start <node>
uraft_start() {
	local node=$1
	local dir=${uraft_info_[node${node}_dir]}
	PATH="${dir}/bin:${PATH}" leil-uraft -c "${dir}/etc/leil-uraft.cfg" &>> "${dir}/leil-uraft.log" &
	uraft_info_[node${node}_pid]=$!
}

# uraft_stop <node>
# Stops leil-uraft only. What the unit of a package runs after the stop is
# left to the test, see uraft_helper.
uraft_stop() {
	local node=$1
	local pid=${uraft_info_[node${node}_pid]:-}
	if [[ -n "${pid}" ]]; then
		kill "${pid}" 2>/dev/null || true
		wait "${pid}" 2>/dev/null || true
		unset "uraft_info_[node${node}_pid]"
	fi
}

# uraft_helper <node> <command> [argument]...
# Runs leil-uraft-helper the way leil-uraft of that node runs it.
uraft_helper() {
	local node=$1
	shift
	PATH="${uraft_info_[node${node}_dir]}/bin:${PATH}" leil-uraft-helper "$@"
}

# uraft_status <node> <field>
# Prints a value from the status port of the node, e.g. state or leader_id,
# and nothing when the node does not answer.
uraft_status() {
	local node=$1 field=$2
	(exec 3<> "/dev/tcp/127.0.0.1/${uraft_info_[node${node}_status_port]}" &&
		timeout 2 cat <&3) 2>/dev/null | sed -n "s/^${field}=//p"
}

# uraft_has_floating_ip <node>
uraft_has_floating_ip() {
	local node=$1
	grep -qxF "${uraft_info_[floating_ip]}" "${uraft_info_[node${node}_dir]}/floating_ips" 2>/dev/null
}

# Stops every leil-uraft of the test user. Called at the end of a test:
# the name of the process does not match the pattern the daemons are
# stopped by.
uraft_stop_all() {
	pkill -TERM -u saunafstest -x leil-uraft || true
	for i in {1..25}; do
		if ! pgrep -u saunafstest -x leil-uraft >/dev/null; then
			return
		fi
		sleep 0.2
	done
	pkill -KILL -u saunafstest -x leil-uraft || true
}
