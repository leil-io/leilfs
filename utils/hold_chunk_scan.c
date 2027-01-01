/*
   Copyright 2026      Leil Storage OÜ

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

/* Test helper, loaded with LD_PRELOAD into one chunkserver: holds its disk scan.
 * opendir() of a path containing $HOLD_CHUNK_SCAN_PATH waits while the file
 * $HOLD_CHUNK_SCAN_FILE exists. The scan opens each chunk subfolder with opendir(), so it reads
 * no folder meanwhile; registration and the answers to the metadata server keep running.
 * It creates $HOLD_CHUNK_SCAN_FILE.held before waiting so tests can confirm the hold.
 *
 * readdir() at the end of such a folder waits while the file $HOLD_CHUNK_SCAN_END_FILE exists,
 * and then lists the folder once more, so that the scan meets the files renamed meanwhile. It
 * creates $HOLD_CHUNK_SCAN_END_FILE.held when it starts to wait: a test that waits for that file
 * notices if the scan no longer goes through here. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef DIR *(*opendir_t)(const char *name);
typedef struct dirent *(*readdir_t)(DIR *dir);

/* With 64-bit file offsets glibc's headers make readdir() refer to readdir64(). */
#ifdef __USE_FILE_OFFSET64
#define READDIR_SYMBOL "readdir64"
#else
#define READDIR_SYMBOL "readdir"
#endif

/* The folder this thread opened last that contains $HOLD_CHUNK_SCAN_PATH, until its end. */
static _Thread_local DIR *held_dir = NULL;

DIR *opendir(const char *name) {
	/* Per thread: the scan of each disk runs in its own thread. */
	static _Thread_local opendir_t real_opendir = NULL;
	const char *held_path = getenv("HOLD_CHUNK_SCAN_PATH");
	const char *hold_file = getenv("HOLD_CHUNK_SCAN_FILE");

	if (!real_opendir) { real_opendir = (opendir_t)dlsym(RTLD_NEXT, "opendir"); }

	if (held_path && hold_file && strstr(name, held_path)) {
		if (access(hold_file, F_OK) == 0) {
			char held_file[PATH_MAX];
			snprintf(held_file, sizeof(held_file), "%s.held", hold_file);
			int fd = open(held_file, O_CREAT | O_WRONLY, 0644);
			if (fd >= 0) { close(fd); }
		}
		while (access(hold_file, F_OK) == 0) { usleep(50000); }
	}

	DIR *dir = real_opendir(name);
	if (held_path && strstr(name, held_path)) {
		held_dir = dir;
	} else if (dir == held_dir) {
		held_dir = NULL; /* The held folder was closed before its end, and its DIR reused. */
	}
	return dir;
}

struct dirent *readdir(DIR *dir) {
	static _Thread_local readdir_t real_readdir = NULL;
	const char *hold_file = getenv("HOLD_CHUNK_SCAN_END_FILE");

	if (!real_readdir) { real_readdir = (readdir_t)dlsym(RTLD_NEXT, READDIR_SYMBOL); }

	struct dirent *entry = real_readdir(dir);
	if (entry || dir != held_dir) { return entry; }

	held_dir = NULL; /* List it again only once. */
	if (!hold_file || access(hold_file, F_OK) != 0) { return NULL; }

	char held_file[PATH_MAX];
	snprintf(held_file, sizeof(held_file), "%s.held", hold_file);
	int fd = open(held_file, O_CREAT | O_WRONLY, 0644);
	if (fd >= 0) { close(fd); }

	while (access(hold_file, F_OK) == 0) { usleep(50000); }
	rewinddir(dir);
	return real_readdir(dir);
}
