/*

Copyright (c) 2020-2021, Arvid Norberg
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

    * Redistributions of source code must retain the above copyright
      notice, this list of conditions and the following disclaimer.
    * Redistributions in binary form must reproduce the above copyright
      notice, this list of conditions and the following disclaimer in
      the documentation and/or other materials provided with the distribution.
    * Neither the name of the author nor the names of its
      contributors may be used to endorse or promote products derived
      from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.

*/

#ifndef TORRENT_FILE_POINTER_HPP
#define TORRENT_FILE_POINTER_HPP

#include <cstdio>
#include <utility> // for swap
#include <cstdint>

#include "libtorrent/config.hpp"

#if TORRENT_FD_FILE_POINTER
#include <cerrno>
#include <cstring>
#include <memory>
#include <string>
#include <fcntl.h>
#include <unistd.h>
#if TORRENT_XSDK
#include "libtorrent/aux_/xsdk_file64.h"
#endif
#endif

namespace libtorrent {
namespace aux {

#if TORRENT_FD_FILE_POINTER
// A file_pointer is a descriptor and a 64-bit position, read and written with
// positioned calls: on the console the kernel's 64-bit ones (newlib's FILE and
// off_t are 32 bits there, aux_/xsdk_file64.h), elsewhere pread/pwrite. The
// fp_* helpers below hide the difference from posix_storage and
// posix_part_file. A descriptor from the open-file cache (fp_open_cached) is
// shared: the cache, and every file_pointer using it, hold a reference, and it
// is closed when the last one lets go.
struct file_pointer
{
	file_pointer() = default;
	file_pointer(int fd, std::int64_t pos) : m_fd(fd), m_pos(pos) {}
	file_pointer(std::shared_ptr<int> shared, std::int64_t pos)
		: m_fd(*shared), m_pos(pos), m_shared(std::move(shared)) {}
	~file_pointer() { if (m_fd >= 0 && !m_shared) ::close(m_fd); }
	file_pointer(file_pointer const&) = delete;
	file_pointer(file_pointer&& f)
		: m_fd(f.m_fd), m_pos(f.m_pos), m_error(f.m_error), m_shared(std::move(f.m_shared))
	{ f.m_fd = -1; }
	file_pointer& operator=(file_pointer const&) = delete;
	file_pointer& operator=(file_pointer&& f)
	{
		std::swap(m_fd, f.m_fd);
		std::swap(m_pos, f.m_pos);
		std::swap(m_error, f.m_error);
		std::swap(m_shared, f.m_shared);
		return *this;
	}
	bool is_open() const { return m_fd >= 0; }
	int fd() const { return m_fd; }
	int m_fd = -1;
	std::int64_t m_pos = 0;
	bool m_error = false;
	std::shared_ptr<int> m_shared;
};

// The open-file cache (src/fd_file_cache.cpp): up to a few descriptors kept
// open across reads and writes, least recently used closed first. mode is
// fopen's, as libtorrent uses them: "rb", "rb+", "wb+" (create). A file cached
// for reading is reopened for writing when asked. Returns a closed
// file_pointer, with errno set, on failure.
TORRENT_EXTRA_EXPORT file_pointer fp_open_cached(std::string const& path, char const* mode);
// Closes (drops the cache's reference to) the cached descriptors of path, and
// of everything under it if it's a folder. Needed before a file is renamed,
// moved or deleted: the console can't do that to an open file.
TORRENT_EXTRA_EXPORT void fp_close_cached(std::string const& path);
// How many files the cache keeps open (default 8). The console has 32
// descriptors for the whole title.
TORRENT_EXTRA_EXPORT void fp_cache_capacity(int n);

inline std::int64_t fp_pread(int fd, void* buf, std::size_t n, std::int64_t off)
{
#if TORRENT_XSDK
	return ::xsdk64_pread(fd, buf, n, off);
#else
	return ::pread(fd, buf, n, static_cast<off_t>(off));
#endif
}

inline std::int64_t fp_pwrite(int fd, void const* buf, std::size_t n, std::int64_t off)
{
#if TORRENT_XSDK
	return ::xsdk64_pwrite(fd, buf, n, off);
#else
	return ::pwrite(fd, buf, n, static_cast<off_t>(off));
#endif
}

// fopen's modes, as libtorrent uses them: "rb", "rb+" and "wb+".
inline file_pointer fp_open(char const* path, char const* mode)
{
	int flags = O_RDONLY;
	if (mode[0] == 'w') flags = O_RDWR | O_CREAT | O_TRUNC;
	else if (std::strchr(mode, '+') != nullptr) flags = O_RDWR;
	int const fd = ::open(path, flags, 0666);
	return fd < 0 ? file_pointer{} : file_pointer{fd, 0};
}

inline int fp_seek(file_pointer& f, std::int64_t const offset)
{
	if (offset < 0) { errno = EINVAL; return -1; }
	f.m_pos = offset;
	return 0;
}

// Like fread/fwrite: the count moved; short on error or end of file, with
// fp_error telling them apart.
inline std::size_t fp_read(file_pointer const& cf, void* buf, std::size_t const n)
{
	file_pointer& f = const_cast<file_pointer&>(cf);
	std::size_t done = 0;
	while (done < n)
	{
		auto const r = fp_pread(f.m_fd, static_cast<char*>(buf) + done, n - done, f.m_pos);
		if (r < 0) { f.m_error = true; break; }
		if (r == 0) break;
		done += std::size_t(r);
		f.m_pos += r;
	}
	return done;
}

inline std::size_t fp_write(file_pointer const& cf, void const* buf, std::size_t const n)
{
	file_pointer& f = const_cast<file_pointer&>(cf);
	std::size_t done = 0;
	while (done < n)
	{
		auto const r = fp_pwrite(f.m_fd, static_cast<char const*>(buf) + done, n - done, f.m_pos);
		if (r <= 0) { f.m_error = true; break; }
		done += std::size_t(r);
		f.m_pos += r;
	}
	return done;
}

inline bool fp_error(file_pointer const& f) { return f.m_error; }

#else

struct file_pointer
{
	file_pointer() : ptr(nullptr) {}
	explicit file_pointer(FILE* p) : ptr(p) {}
	~file_pointer() { if (ptr != nullptr) ::fclose(ptr); }
	file_pointer(file_pointer const&) = delete;
	file_pointer(file_pointer&& f) : ptr(f.ptr) { f.ptr = nullptr; }
	file_pointer& operator=(file_pointer const&) = delete;
	file_pointer& operator=(file_pointer&& f)
	{
		std::swap(ptr, f.ptr);
		return *this;
	}
	FILE* file() const { return ptr; }
	bool is_open() const { return ptr != nullptr; }
private:
	FILE* ptr;
};

inline int portable_fseeko(FILE* const f, std::int64_t const offset, int const whence)
{
#ifdef TORRENT_WINDOWS
	return ::_fseeki64(f, offset, whence);
#elif TORRENT_HAS_FSEEKO
	return ::fseeko(f, offset, whence);
#else
	int const fd = ::fileno(f);
	return ::lseek64(fd, offset, whence) == -1 ? -1 : 0;
#endif
}

inline int fp_seek(file_pointer& f, std::int64_t const offset)
{ return portable_fseeko(f.file(), offset, SEEK_SET); }
inline std::size_t fp_read(file_pointer const& f, void* buf, std::size_t const n)
{ return std::fread(buf, 1, n, f.file()); }
inline std::size_t fp_write(file_pointer const& f, void const* buf, std::size_t const n)
{ return std::fwrite(buf, 1, n, f.file()); }
inline bool fp_error(file_pointer const& f) { return std::ferror(f.file()) != 0; }

#endif // TORRENT_FD_FILE_POINTER

}
}

#endif
