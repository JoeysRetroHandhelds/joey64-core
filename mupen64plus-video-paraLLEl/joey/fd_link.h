// A pack the app hands over as /proc/self/fd/<n>, or a symlink to it (a file opened through Android's storage access),
// is read through that descriptor: opening the path reopens the file through the storage layer, which some devices
// refuse (EACCES on an AYANEO Pocket S2, Android 14). Anything else is opened by its path.
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static inline int joey_fd_link(const char *path)
{
	static const char pre[] = "/proc/self/fd/";
	char t[64];
	if (strncmp(path, pre, sizeof(pre) - 1) == 0)
	{
		if (strlen(path) >= sizeof(t))
			return -1;
		strcpy(t, path);
	}
	else
	{
		ssize_t n = readlink(path, t, sizeof(t) - 1);
		if (n <= 0)
			return -1;
		t[n] = 0;
		if (strncmp(t, pre, sizeof(pre) - 1) != 0)
			return -1;
	}
	char *end;
	long fd = strtol(t + sizeof(pre) - 1, &end, 10);
	return (end == t + sizeof(pre) - 1 || *end || fd < 0) ? -1 : int(fd);
}

// A file of its own (a dup of the descriptor, at the start), so fclose leaves the app's descriptor open.
static inline FILE *joey_fopen_read(const char *path)
{
	int fd = joey_fd_link(path);
	if (fd < 0)
		return fopen(path, "rb");
	int d = dup(fd);
	if (d < 0)
		return nullptr;
	FILE *f = fdopen(d, "rb");
	if (!f)
	{
		close(d);
		return nullptr;
	}
	if (fseeko(f, 0, SEEK_SET) != 0)
	{
		fclose(f);
		return nullptr;
	}
	return f;
}

static inline int joey_stat(const char *path, struct stat *st)
{
	int fd = joey_fd_link(path);
	return fd < 0 ? stat(path, st) : fstat(fd, st);
}
