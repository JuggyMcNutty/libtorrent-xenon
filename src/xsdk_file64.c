#if defined __XSDK__
// 64-bit file calls on the kernel's own (include/libtorrent/aux_/xsdk_file64.h). They use xsdk's internal helpers to find a
// descriptor's handle and to resolve paths, the same ones its POSIX calls use (xsdk src/file_private.h).
#include "libtorrent/aux_/xsdk_file64.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>

#include "xsdk/kernel.h"

// xsdk's internals (src/file_private.h, src/time_private.h); stable since milestone 54.
enum { XSDK64_PATH_BYTES = 29 + 519 + 1 };
extern HANDLE xsdk_file_handle(int fd);
extern int xsdk_file_errno(NTSTATUS status);
extern NTSTATUS xsdk_file_set_size(HANDLE handle, uint64_t size_bytes);
extern int xsdk_path_resolve(int dir_fd, const char *path, char resolved[XSDK64_PATH_BYTES]);
extern void xsdk_path_attributes(const char *resolved, ANSI_STRING *name, OBJECT_ATTRIBUTES *attributes);

// NT times are 100 ns since 1601.
static int64_t unix_from_nt(uint64_t nt) { return (int64_t)(nt / 10000000ULL) - 11644473600LL; }

static HANDLE handle_or_fail(int fd)
{
	const HANDLE h = xsdk_file_handle(fd);
	if (!h)
		errno = EBADF;
	return h;
}

ssize_t xsdk64_pread(int fd, void *buffer, size_t length, int64_t offset)
{
	const HANDLE h = handle_or_fail(fd);
	if (!h)
		return -1;
	if (offset < 0) {
		errno = EINVAL;
		return -1;
	}
	uint64_t position = (uint64_t)offset;
	IO_STATUS_BLOCK io;
	const NTSTATUS status = NtReadFile(h, 0, NULL, NULL, &io, buffer, (uint32_t)length, &position);
	if (status == STATUS_END_OF_FILE)
		return 0;
	if (!NT_SUCCESS(status)) {
		errno = xsdk_file_errno(status);
		return -1;
	}
	return (ssize_t)io.information;
}

ssize_t xsdk64_pwrite(int fd, const void *buffer, size_t length, int64_t offset)
{
	const HANDLE h = handle_or_fail(fd);
	if (!h)
		return -1;
	if (offset < 0) {
		errno = EINVAL;
		return -1;
	}
	uint64_t position = (uint64_t)offset;
	IO_STATUS_BLOCK io;
	const NTSTATUS status = NtWriteFile(h, 0, NULL, NULL, &io, buffer, (uint32_t)length, &position);
	if (!NT_SUCCESS(status)) {
		errno = xsdk_file_errno(status);
		return -1;
	}
	return (ssize_t)io.information;
}

int64_t xsdk64_fsize(int fd)
{
	const HANDLE h = handle_or_fail(fd);
	if (!h)
		return -1;
	FILE_NETWORK_OPEN_INFORMATION info;
	IO_STATUS_BLOCK io;
	const NTSTATUS status =
		NtQueryInformationFile(h, &io, &info, sizeof info, FILE_NETWORK_OPEN_INFORMATION_CLASS);
	if (!NT_SUCCESS(status)) {
		errno = xsdk_file_errno(status);
		return -1;
	}
	return (int64_t)info.end_of_file;
}

int xsdk64_ftruncate(int fd, int64_t size)
{
	const HANDLE h = handle_or_fail(fd);
	if (!h)
		return -1;
	if (size < 0) {
		errno = EINVAL;
		return -1;
	}
	const NTSTATUS status = xsdk_file_set_size(h, (uint64_t)size);
	if (!NT_SUCCESS(status)) {
		errno = xsdk_file_errno(status);
		return -1;
	}
	return 0;
}

int xsdk64_stat(const char *path, struct xsdk64_stat *out)
{
	char resolved[XSDK64_PATH_BYTES];
	const int error = xsdk_path_resolve(AT_FDCWD, path, resolved);
	if (error) {
		errno = error;
		return -1;
	}
	ANSI_STRING name;
	OBJECT_ATTRIBUTES attributes;
	xsdk_path_attributes(resolved, &name, &attributes);
	FILE_NETWORK_OPEN_INFORMATION info;
	const NTSTATUS status = NtQueryFullAttributesFile(&attributes, &info);
	if (!NT_SUCCESS(status)) {
		errno = xsdk_file_errno(status);
		return -1;
	}
	memset(out, 0, sizeof *out);
	out->size = (int64_t)info.end_of_file;
	out->atime = unix_from_nt(info.last_access_time);
	out->mtime = unix_from_nt(info.last_write_time);
	out->ctime = unix_from_nt(info.change_time);
	out->is_directory = (info.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
	return 0;
}
#endif // __XSDK__
