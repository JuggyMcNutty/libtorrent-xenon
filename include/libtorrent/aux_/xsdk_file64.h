#ifndef TORRENT_XSDK_FILE64_H
#define TORRENT_XSDK_FILE64_H
// 64-bit file calls for the console. newlib's off_t, fseeko and st_size are 32 bits on xsdk, so a file past 2 GB
// can't be reached through them; these go straight to the kernel's 64-bit offsets (NtReadFile, NtWriteFile,
// NtQueryInformationFile) on descriptors xsdk's open() made. Used by libtorrent-xenon's posix storage, file, path and copy_file code.
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#ifdef __cplusplus
extern "C" {
#endif
// Each returns bytes moved (0 at end of file for a read) or -1 with errno.
ssize_t xsdk64_pread(int fd, void *buffer, size_t length, int64_t offset);
// Writing past the end grows the file without zeroing the gap: those bytes read back as whatever the disk held
// until they're written (libtorrent only reads back pieces it wrote and hashed, so stale bytes fail the hash).
ssize_t xsdk64_pwrite(int fd, const void *buffer, size_t length, int64_t offset);
// The file's size, or -1 with errno.
int64_t xsdk64_fsize(int fd);
// Sets the file's size; bytes it adds read back as zeros (xsdk writes them).
int xsdk64_ftruncate(int fd, int64_t size);
struct xsdk64_stat {
	int64_t size;
	int64_t atime, mtime, ctime; // unix seconds
	int is_directory;
};
// 0, or -1 with errno (ENOENT for a missing file).
int xsdk64_stat(const char *path, struct xsdk64_stat *info);
#ifdef __cplusplus
}
#endif
#endif
