/*

 Copyright 2023 Leil Storage OÜ

 This file is part of LeilFS.

 LeilFS is free software: you can redistribute it and/or modify
 it under the terms of the GNU General Public License as published by
 the Free Software Foundation, version 3.

 LeilFS is distributed in the hope that it will be useful,
 but WITHOUT ANY WARRANTY; without even the implied warranty of
 MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 GNU General Public License for more details.

 You should have received a copy of the GNU General Public License
 along with LeilFS. If not, see <http://www.gnu.org/licenses/>.
 */

#include "common/platform.h"

#include "common/type_defs.h"

#include <map>
#include <mutex>
#include <string>
#include <thread>

struct InodePathInfo {
#ifdef _WIN32
	// WinFsp's open looks the path up in the same thread. The process cannot be used: a file
	// server, such as the one of WSL2, opens the files of many programs at the same time.
	using Requester = std::thread::id;
	static Requester requester(pid_t /*pid*/) { return std::this_thread::get_id(); }
#else
	using Requester = pid_t;
	static Requester requester(pid_t pid) { return pid; }
#endif

	// Path found by the last lookup of each requester, taken by its next open
	std::map<Requester, std::string> lastPath;
	std::mutex mtx;
};

inline InodePathInfo gInodePathInfo;
