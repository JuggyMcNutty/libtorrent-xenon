/*

Copyright (c) 2026, xqbittorrent
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

// The open-file cache behind fp_open_cached (aux_/file_pointer.hpp), used by
// posix_storage when TORRENT_FD_FILE_POINTER is on (the Xbox 360 build).
//
// posix_storage opens a FILE around every 16 KiB block. On the console's FATX
// drive an open costs little near the start of a big file, but reaching a far
// offset through a fresh handle costs 20-45 ms (the kernel walks the file's
// cluster chain from the start; measured with tests/console/bench.cpp of
// xqbittorrent), against 3-9 ms through a handle kept open. So descriptors are
// kept open here, a few at a time, least recently used closed first.

#include "libtorrent/config.hpp"

#if TORRENT_FD_FILE_POINTER

#include "libtorrent/aux_/file_pointer.hpp"

#include <algorithm>
#include <list>
#include <mutex>

namespace libtorrent { namespace aux {

namespace {

struct cached_file
{
	std::string path;
	bool writable = false;
	std::shared_ptr<int> fd;
};

std::mutex g_mutex;
std::list<cached_file> g_files; // most recently used first
int g_capacity = 8;

// Closes a cached descriptor once its last user lets go.
std::shared_ptr<int> share(int fd)
{
	return std::shared_ptr<int>(new int(fd), [](int* p) {
		if (*p >= 0) ::close(*p);
		delete p;
	});
}

void trim()
{
	while (static_cast<int>(g_files.size()) > g_capacity)
		g_files.pop_back();
}

bool under(std::string const& path, std::string const& prefix)
{
	if (path == prefix) return true;
	if (path.size() <= prefix.size() || path.compare(0, prefix.size(), prefix) != 0) return false;
	char const c = path[prefix.size()];
	return c == '/' || c == '\\' || prefix.back() == '/' || prefix.back() == '\\';
}

} // anonymous namespace

file_pointer fp_open_cached(std::string const& path, char const* mode)
{
	bool const create = mode[0] == 'w';
	bool const write = create || std::strchr(mode, '+') != nullptr;
	std::lock_guard<std::mutex> l(g_mutex);
	if (!create)
	{
		auto it = std::find_if(g_files.begin(), g_files.end()
			, [&](cached_file const& f) { return f.path == path; });
		if (it != g_files.end())
		{
			if (it->writable || !write)
			{
				g_files.splice(g_files.begin(), g_files, it);
				return file_pointer(g_files.front().fd, 0);
			}
			// cached for reading only: reopen for writing below
			g_files.erase(it);
		}
	}
	else
	{
		g_files.remove_if([&](cached_file const& f) { return f.path == path; });
	}
	int flags = write ? O_RDWR : O_RDONLY;
	if (create) flags |= O_CREAT | O_TRUNC;
	int fd = ::open(path.c_str(), flags, 0666);
	if (fd < 0 && (errno == EMFILE || errno == ENFILE) && !g_files.empty())
	{
		// out of descriptors (the console has 32 for the whole title): give
		// some back and try again
		while (g_files.size() > 1) g_files.pop_back();
		fd = ::open(path.c_str(), flags, 0666);
	}
	if (fd < 0) return file_pointer{};
	g_files.push_front(cached_file{path, write, share(fd)});
	trim();
	return file_pointer(g_files.front().fd, 0);
}

void fp_close_cached(std::string const& path)
{
	std::lock_guard<std::mutex> l(g_mutex);
	g_files.remove_if([&](cached_file const& f) { return under(f.path, path); });
}

void fp_cache_capacity(int const n)
{
	std::lock_guard<std::mutex> l(g_mutex);
	g_capacity = std::max(1, n);
	trim();
}

}}

#endif // TORRENT_FD_FILE_POINTER
