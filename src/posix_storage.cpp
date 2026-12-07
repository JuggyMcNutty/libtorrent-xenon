/*

Copyright (c) 2016, 2019-2022, Arvid Norberg
Copyright (c) 2020, pavel-pimenov
Copyright (c) 2021, Alden Torres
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

#include "libtorrent/config.hpp"
#include <iterator>
#include <cstring>
#include <algorithm>
#include "libtorrent/settings_pack.hpp"
#include "libtorrent/aux_/posix_storage.hpp"
#include "libtorrent/aux_/path.hpp"
#include "libtorrent/aux_/open_mode.hpp"
#include "libtorrent/aux_/file_pointer.hpp"
#include "libtorrent/torrent_status.hpp"
#ifdef TORRENT_WINDOWS
#include "libtorrent/utf8.hpp"
#endif

using namespace libtorrent::flags; // for flag operators

#if !defined TORRENT_WINDOWS && !TORRENT_XSDK
// make sure the _FILE_OFFSET_BITS define worked
// on this platform. It's supposed to make file
// related functions support 64-bit offsets.
#if TORRENT_HAS_FTELLO
static_assert(sizeof(ftello(std::declval<FILE*>())) >= 8, "64 bit file operations are required");
#endif
static_assert(sizeof(off_t) >= 8, "64 bit file operations are required");
#endif

namespace libtorrent {
namespace aux {

	posix_storage::posix_storage(storage_params const& p)
		: m_files(p.files)
		, m_save_path(p.path)
		, m_file_priority(p.priorities)
#if TORRENT_XSDK
		// FATX holds names of at most 42 bytes; ".<40 hex digits>.parts" is 47. 32 digits (128 bits) keep it unique.
		, m_part_file_name("." + to_hex(p.info_hash).substr(0, 32) + ".parts")
#else
		, m_part_file_name("." + to_hex(p.info_hash) + ".parts")
#endif
	{
		if (p.mapped_files) m_mapped_files.reset(new file_storage(*p.mapped_files));
	}

	file_storage const& posix_storage::files() const { return m_mapped_files ? *m_mapped_files.get() : m_files; }

	posix_storage::~posix_storage()
	{
#if TORRENT_FD_FILE_POINTER
		storage_error ignore;
		flush_all_pending(ignore);
		close_cached_files();
#endif
		error_code ec;
		if (m_part_file) m_part_file->flush_metadata(ec);
	}

	void posix_storage::need_partfile()
	{
		if (m_part_file) return;

		m_part_file = std::make_unique<posix_part_file>(
			m_save_path, m_part_file_name
			, files().num_pieces(), files().piece_length());
	}

	void posix_storage::set_file_priority(settings_interface const&
		, aux::vector<download_priority_t, file_index_t>& prio
		, storage_error& ec)
	{
		// extend our file priorities in case it's truncated
		// the default assumed priority is 4 (the default)
		if (prio.size() > m_file_priority.size())
			m_file_priority.resize(prio.size(), default_priority);

		file_storage const& fs = files();
#if TORRENT_FD_FILE_POINTER
		if (!flush_all_pending(ec))
		{
			prio = m_file_priority;
			return;
		}
#endif
		for (file_index_t i(0); i < prio.end_index(); ++i)
		{
			// pad files always have priority 0.
			if (fs.pad_file_at(i)) continue;

			download_priority_t const old_prio = m_file_priority[i];
			download_priority_t new_prio = prio[i];
			if (old_prio == dont_download && new_prio != dont_download)
			{
				if (m_part_file && use_partfile(i))
				{
					m_part_file->export_file([this, i, &ec](std::int64_t file_offset, span<char> buf)
					{
						// move stuff out of the part file
						file_pointer const f = open_file(i, open_mode::write, file_offset, ec);
						if (ec) return;
						int const r = static_cast<int>(fp_write(f, buf.data(), static_cast<std::size_t>(buf.size())));
						if (r != buf.size())
						{
							if (fp_error(f)) ec.ec.assign(errno, generic_category());
							else ec.ec.assign(errors::file_too_short, libtorrent_category());
							return;
						}
					}, fs.file_offset(i), fs.file_size(i), ec.ec);

					if (ec)
					{
						ec.file(i);
						ec.operation = operation_t::partfile_write;
						prio = m_file_priority;
						return;
					}
				}
			}
			else if (old_prio != dont_download && new_prio == dont_download)
			{
				// move stuff into the part file
				// this is not implemented yet.
				// so we just don't use a partfile for this file

				std::string const fp = fs.file_path(i, m_save_path);
				bool const file_exists = exists(fp, ec.ec);
				if (ec.ec)
				{
					ec.file(i);
					ec.operation = operation_t::file_stat;
					prio = m_file_priority;
					return;
				}
				use_partfile(i, !file_exists);
			}
			ec.ec.clear();
			m_file_priority[i] = new_prio;

			if (m_file_priority[i] == dont_download && use_partfile(i))
			{
				need_partfile();
			}
		}
		if (m_part_file) m_part_file->flush_metadata(ec.ec);
		if (ec)
		{
			ec.file(torrent_status::error_file_partfile);
			ec.operation = operation_t::partfile_write;
		}
	}

	int posix_storage::read(settings_interface const&
		, span<char> buffer
		, piece_index_t const piece, int const offset
		, storage_error& error)
	{
#ifdef TORRENT_SIMULATE_SLOW_READ
		std::this_thread::sleep_for(milliseconds(rand() % 2000));
#endif
		return readwrite(files(), buffer, piece, offset, error
			, [this](file_index_t const file_index
				, std::int64_t const file_offset
				, span<char> buf, storage_error& ec)
		{
			// reading from a pad file yields zeroes
			if (files().pad_file_at(file_index)) return aux::read_zeroes(buf);

			if (file_index < m_file_priority.end_index()
				&& m_file_priority[file_index] == dont_download
				&& use_partfile(file_index))
			{
				TORRENT_ASSERT(m_part_file);

				error_code e;
				peer_request map = files().map_file(file_index, file_offset, 0);
				int const ret = m_part_file->read(buf, map.piece, map.start, e);

				if (e)
				{
					ec.ec = e;
					ec.operation = operation_t::partfile_read;
					return -1;
				}
				return ret;
			}

#if TORRENT_FD_FILE_POINTER
			if (!m_pending.empty() && has_pending(file_index, file_offset, file_offset + buf.size()))
				return read_with_pending(file_index, file_offset, buf, ec);
#endif
			file_pointer const f = open_file(file_index, open_mode::read_only
				, file_offset, ec);
			if (ec.ec) return -1;

			// set this unconditionally in case the upper layer would like to treat
			// short reads as errors
			ec.operation = operation_t::file_read;

			int ret = 0;
			int const r = static_cast<int>(fp_read(f, buf.data(), static_cast<std::size_t>(buf.size())));
			if (r == 0)
			{
				if (fp_error(f)) ec.ec.assign(errno, generic_category());
				else ec.ec.assign(errors::file_too_short, libtorrent_category());
			}
			ret += r;

			// we either get an error or 0 or more bytes read
			TORRENT_ASSERT(ec.ec || ret > 0);
			TORRENT_ASSERT(ret <= buf.size());
			return ret;
		});
	}

	int posix_storage::write(settings_interface const&
		, span<char> buffer
		, piece_index_t const piece, int const offset
		, storage_error& error)
	{
#ifdef TORRENT_SIMULATE_SLOW_WRITE
		std::this_thread::sleep_for(milliseconds(rand() % 800));
#endif
		return readwrite(files(), buffer, piece, offset, error
			, [this](file_index_t const file_index
				, std::int64_t const file_offset
				, span<char> buf, storage_error& ec)
		{
			if (files().pad_file_at(file_index))
			{
				// writing to a pad-file is a no-op
				return int(buf.size());
			}

			if (file_index < m_file_priority.end_index()
				&& m_file_priority[file_index] == dont_download
				&& use_partfile(file_index))
			{
				TORRENT_ASSERT(m_part_file);

				error_code e;
				peer_request map = files().map_file(file_index
					, file_offset, 0);
				int const ret = m_part_file->write(buf, map.piece, map.start, e);

				if (e)
				{
					ec.ec = e;
					ec.operation = operation_t::partfile_write;
				}
				return ret;
			}

#if TORRENT_FD_FILE_POINTER
			int const written = write_buffered(file_index, file_offset, buf, ec);
			// invalidate our stat cache for this file, since
			// we're writing to it
			m_stat_cache.set_dirty(file_index);
			return written;
#else
			file_pointer const f = open_file(file_index, open_mode::write
				, file_offset, ec);
			if (ec.ec) return -1;

			// set this unconditionally in case the upper layer would like to treat
			// short reads as errors
			ec.operation = operation_t::file_write;

			int ret = 0;
			auto const r = static_cast<int>(fp_write(f, buf.data(), static_cast<std::size_t>(buf.size())));
			if (r != buf.size())
			{
				if (fp_error(f)) ec.ec.assign(errno, generic_category());
				else ec.ec.assign(errors::file_too_short, libtorrent_category());
			}
			ret += r;

			// invalidate our stat cache for this file, since
			// we're writing to it
			m_stat_cache.set_dirty(file_index);
			return ret;
#endif
		});
	}

	bool posix_storage::has_any_file(storage_error& error)
	{
		m_stat_cache.reserve(files().num_files());
		return aux::has_any_file(files(), m_save_path, m_stat_cache, error);
	}

	bool posix_storage::verify_resume_data(add_torrent_params const& rd
		, vector<std::string, file_index_t> const& links
		, storage_error& ec)
	{
		return aux::verify_resume_data(rd, links, files()
			, m_file_priority, m_stat_cache, m_save_path, ec);
	}

	void posix_storage::release_files()
	{
#if TORRENT_FD_FILE_POINTER
		storage_error ignore;
		flush_all_pending(ignore);
		close_cached_files();
#endif
		m_stat_cache.clear();
		if (m_part_file)
		{
			error_code ignore;
			m_part_file->flush_metadata(ignore);
		}
	}

	void posix_storage::delete_files(remove_flags_t const options, storage_error& error)
	{
		// if there's a part file open, make sure to destruct it to have it
		// release the underlying part file. Otherwise we may not be able to
		// delete it
		if (m_part_file) m_part_file.reset();
#if TORRENT_FD_FILE_POINTER
		// what's held is for files about to go
		m_pending.clear();
		m_pending_bytes = 0;
		close_cached_files();
#endif
		aux::delete_files(files(), m_save_path, m_part_file_name, options, error);
	}

	std::pair<status_t, std::string> posix_storage::move_storage(std::string const& sp
		, move_flags_t const flags, storage_error& ec)
	{
		lt::status_t ret;
		auto move_partfile = [&](std::string const& new_save_path, error_code& e)
		{
			if (!m_part_file) return;
			m_part_file->move_partfile(new_save_path, e);
		};
#if TORRENT_FD_FILE_POINTER
		if (!flush_all_pending(ec)) return { status_t::fatal_disk_error, m_save_path };
		// the console can't move or rename an open file
		close_cached_files();
#endif
		std::tie(ret, m_save_path) = aux::move_storage(files(), m_save_path, sp
			, std::move(move_partfile), flags, ec);

		// clear the stat cache in case the new location has new files
		m_stat_cache.clear();

		return { ret, m_save_path };
	}

	void posix_storage::rename_file(file_index_t const index, std::string const& new_filename, storage_error& ec)
	{
		if (index < file_index_t(0) || index >= files().end_file()) return;
		std::string const old_name = files().file_path(index, m_save_path);
#if TORRENT_FD_FILE_POINTER
		if (!flush_pending(index, 0, files().file_size(index), ec))
		{
			ec.file(index);
			return;
		}
		fp_close_cached(old_name);
#endif

		if (exists(old_name, ec.ec))
		{
			std::string new_path;
			if (is_complete(new_filename)) new_path = new_filename;
			else new_path = combine_path(m_save_path, new_filename);
			std::string new_dir = parent_path(new_path);

			error_code best_effort;
			if (exists(new_path, best_effort))
			{
				// We don't want to overwrite an existing file
				ec.ec = error_code(boost::system::errc::file_exists, generic_category());
				ec.file(index);
				ec.operation = operation_t::file_rename;
				return;
			}

			// create any missing directories that the new filename
			// lands in
			create_directories(new_dir, ec.ec);
			if (ec.ec)
			{
				ec.file(index);
				ec.operation = operation_t::file_rename;
				return;
			}

			rename(old_name, new_path, ec.ec);

			if (ec.ec == boost::system::errc::no_such_file_or_directory)
				ec.ec.clear();

			if (ec)
			{
				ec.file(index);
				ec.operation = operation_t::file_rename;
				return;
			}
		}
		else if (ec.ec)
		{
			// if exists fails, report that error
			ec.file(index);
			ec.operation = operation_t::file_rename;
			return;
		}

		if (!m_mapped_files)
		{
			m_mapped_files.reset(new file_storage(files()));
		}
		m_mapped_files->rename_file(index, new_filename);
	}

	status_t posix_storage::initialize(settings_interface const&, storage_error& ec)
	{
#if TORRENT_FD_FILE_POINTER
		if (!flush_all_pending(ec)) return status_t::fatal_disk_error;
#endif
		m_stat_cache.reserve(files().num_files());

		file_storage const& fs = files();
		// if some files have priority 0, we need to check if they exist on the
		// filesystem, in which case we won't use a partfile for them.
		// this is to be backwards compatible with previous versions of
		// libtorrent, when part files were not supported.
		status_t ret{};
		for (file_index_t i(0); i < m_file_priority.end_index(); ++i)
		{
			if (m_file_priority[i] != dont_download || fs.pad_file_at(i))
				continue;

			file_status s;
			std::string const file_path = fs.file_path(i, m_save_path);
			error_code err;
			stat_file(file_path, &s, err);

			if (s.file_size > fs.file_size(i))
				ret = ret | status_t::oversized_file;

			if (!err)
			{
				use_partfile(i, false);
			}
			else
			{
				need_partfile();
			}
		}

		aux::initialize_storage(fs, m_save_path, m_stat_cache, m_file_priority
			, [this](file_index_t const file_index, storage_error& e)
			{ open_file(file_index, aux::open_mode::write, 0, e); }
			, aux::create_symlink
			, [&ret](file_index_t, std::int64_t) { ret = ret | status_t::oversized_file; }
			, ec);
		return ret;
	}

	file_pointer posix_storage::open_file(file_index_t idx, open_mode_t const mode
		, std::int64_t const offset, storage_error& ec)
	{
		std::string const fn = files().file_path(idx, m_save_path);

		auto const* mode_str = (mode & open_mode::write)
#ifdef TORRENT_WINDOWS
			? L"rb+" : L"rb";
#else
			? "rb+" : "rb";
#endif

#ifdef TORRENT_WINDOWS
		FILE* f = ::_wfopen(convert_to_native_path_string(fn).c_str(), mode_str);
#elif TORRENT_FD_FILE_POINTER
		file_pointer f = fp_open_cached(fn, mode_str);
#else
		FILE* f = std::fopen(fn.c_str(), mode_str);
#endif
#if TORRENT_FD_FILE_POINTER
		if (!f.is_open())
#else
		if (f == nullptr)
#endif
		{
			ec.ec.assign(errno, generic_category());

			// if we fail to open a file for writing, and the error is ENOENT,
			// it is likely because the directory we're creating the file in
			// does not exist. Create the directory and try again.
			if ((mode & aux::open_mode::write)
				&& (ec.ec == boost::system::errc::no_such_file_or_directory
#ifdef TORRENT_WINDOWS
					// this is a workaround for improper handling of files on windows shared drives.
					// if the directory on a shared drive does not exist,
					// windows returns ERROR_IO_DEVICE instead of ERROR_FILE_NOT_FOUND
					|| ec.ec == error_code(ERROR_IO_DEVICE, system_category())
#endif
			))
			{
				// this means the directory the file is in doesn't exist.
				// so create it
				ec.ec.clear();
				create_directories(parent_path(fn), ec.ec);

				if (ec.ec)
				{
					ec.file(idx);
					ec.operation = operation_t::mkdir;
					return file_pointer{};
				}

				// now that we've created the directories, try again
				// and make sure we create the file this time ("r+") opens for
				// reading and writing, but doesn't create the file. "w+" creates
				// the file and truncates it
#ifdef TORRENT_WINDOWS
				f = ::_wfopen(convert_to_native_path_string(fn).c_str(), L"wb+");
#elif TORRENT_FD_FILE_POINTER
				f = fp_open_cached(fn, "wb+");
#else
				f = std::fopen(fn.c_str(), "wb+");
#endif
#if TORRENT_FD_FILE_POINTER
				if (!f.is_open())
#else
				if (f == nullptr)
#endif
				{
					ec.ec.assign(errno, generic_category());
					ec.file(idx);
					ec.operation = operation_t::file_open;
					return file_pointer{};
				}
			}
			else
			{
				ec.file(idx);
				ec.operation = operation_t::file_open;
				return file_pointer{};
			}
		}

		if (offset != 0)
		{
#if TORRENT_FD_FILE_POINTER
			if (fp_seek(f, offset) != 0)
#else
			if (portable_fseeko(f, offset, SEEK_SET) != 0)
#endif
			{
				ec.ec.assign(errno, generic_category());
				ec.file(idx);
				ec.operation = operation_t::file_seek;
				return file_pointer{};
			}
		}

#if TORRENT_FD_FILE_POINTER
		return f;
#else
		return file_pointer{f};
#endif
	}

#if TORRENT_FD_FILE_POINTER
	void posix_storage::close_cached_files()
	{
		file_storage const& fs = files();
		for (file_index_t i : fs.file_range())
			if (!fs.pad_file_at(i)) fp_close_cached(fs.file_path(i, m_save_path));
	}

	bool posix_storage::write_raw(file_index_t const file, std::int64_t const offset
		, char const* const data, std::size_t const n, storage_error& ec)
	{
		file_pointer const f = open_file(file, open_mode::write, offset, ec);
		if (ec.ec) return false;
		if (fp_write(f, data, n) != n)
		{
			if (fp_error(f)) ec.ec.assign(errno, generic_category());
			else ec.ec.assign(errors::file_too_short, libtorrent_category());
			ec.file(file);
			ec.operation = operation_t::file_write;
			return false;
		}
		return true;
	}

	// a run's bytes: up to the first 4 KiB boundary by themselves, then the rest as one aligned write
	bool posix_storage::write_run(file_index_t const file, std::int64_t const start
		, char const* const data, std::size_t const n, storage_error& ec)
	{
		std::size_t head = 0;
		if (start % align_bytes != 0)
			head = std::min(n, std::size_t(align_bytes - start % align_bytes));
		if (head > 0 && !write_raw(file, start, data, head, ec)) return false;
		if (head < n && !write_raw(file, start + std::int64_t(head), data + head, n - head, ec)) return false;
		return true;
	}

	int posix_storage::write_buffered(file_index_t const file, std::int64_t const offset
		, span<char const> const buf, storage_error& ec)
	{
		std::int64_t const end = offset + buf.size();
		// A write that's already in whole 4 KiB units (every block of a v2 or hybrid torrent, and of a v1 torrent whose
		// files sit aligned) goes straight to disk, as before: holding it gained nothing and cost ~8% on the console.
		// What's held over its range is written first, to keep the order.
		if (offset % align_bytes == 0
			&& (std::int64_t(buf.size()) % align_bytes == 0 || end >= files().file_size(file)))
		{
			if (!m_pending.empty() && has_pending(file, offset, end) && !flush_pending(file, offset, end, ec))
				return -1;
			if (!write_raw(file, offset, buf.data(), std::size_t(buf.size()), ec)) return -1;
			if (!flush_old_pending(ec)) return -1;
			return int(buf.size());
		}
		auto flush = [&](auto it) -> bool
		{
			bool const ok = write_run(it->first.first, it->first.second, it->second.data.data()
				, it->second.data.size(), ec);
			m_pending_bytes -= it->second.data.size();
			m_pending.erase(it);
			return ok;
		};

		// runs this write lands in, other than one it carries on, are written first (a block written again)
		for (auto it = m_pending.lower_bound({file, offset});
			it != m_pending.end() && it->first.first == file && it->first.second < end;
			it = m_pending.lower_bound({file, offset}))
			if (!flush(it)) return -1;
		auto run = m_pending.end();
		auto it = m_pending.lower_bound({file, offset});
		if (it != m_pending.begin())
		{
			auto const prev = std::prev(it);
			if (prev->first.first == file)
			{
				std::int64_t const prev_end = prev->first.second + std::int64_t(prev->second.data.size());
				if (prev_end == offset) run = prev;
				else if (prev_end > offset && !flush(prev)) return -1;
			}
		}
		if (run == m_pending.end())
		{
			run = m_pending.try_emplace({file, offset}).first;
			run->second.since = clock_type::now();
		}
		run->second.seq = ++m_pending_seq;
		run->second.data.insert(run->second.data.end(), buf.begin(), buf.end());
		m_pending_bytes += std::size_t(buf.size());

		std::int64_t const start = run->first.second;
		std::int64_t const run_end = start + std::int64_t(run->second.data.size());
		if (run_end >= files().file_size(file))
		{
			// the file's last bytes: nothing will follow to align them
			if (!flush(run)) return -1;
		}
		else if (run->second.data.size() >= flush_bytes)
		{
			// up to the last 4 KiB boundary; what's past it starts the next run, aligned
			std::int64_t const cut = run_end / align_bytes * align_bytes;
			if (cut > start)
			{
				pending_run rest;
				rest.since = clock_type::now();
				rest.seq = run->second.seq;
				rest.data.assign(run->second.data.begin() + (cut - start), run->second.data.end());
				bool const ok = write_run(file, start, run->second.data.data(), std::size_t(cut - start), ec);
				m_pending_bytes -= run->second.data.size();
				m_pending.erase(run);
				if (!ok) return -1;
				if (!rest.data.empty())
				{
					m_pending_bytes += rest.data.size();
					m_pending.emplace(std::make_pair(file, cut), std::move(rest));
				}
			}
		}

		if (!flush_old_pending(ec)) return -1;
		while (m_pending_bytes > max_pending_bytes)
		{
			auto oldest = std::min_element(m_pending.begin(), m_pending.end()
				, [](auto const& x, auto const& y) { return x.second.seq < y.second.seq; });
			if (!flush(oldest)) return -1;
		}
		return int(buf.size());
	}

	bool posix_storage::has_pending(file_index_t const file, std::int64_t const from, std::int64_t const to) const
	{
		auto it = m_pending.lower_bound({file, from});
		if (it != m_pending.end() && it->first.first == file && it->first.second < to) return true;
		if (it == m_pending.begin()) return false;
		auto const prev = std::prev(it);
		return prev->first.first == file && prev->first.second + std::int64_t(prev->second.data.size()) > from;
	}

	int posix_storage::read_with_pending(file_index_t const file, std::int64_t const offset
		, span<char> const buf, storage_error& ec)
	{
		std::int64_t const end = offset + buf.size();
		ec.operation = operation_t::file_read;
		// what's on disk; the file may not be there yet, or end short of what's held
		std::int64_t got = 0;
		{
			file_pointer const f = open_file(file, open_mode::read_only, offset, ec);
			if (ec.ec == boost::system::errc::no_such_file_or_directory) ec.ec.clear();
			else if (ec.ec) return -1;
			else
			{
				got = std::int64_t(fp_read(f, buf.data(), std::size_t(buf.size())));
				if (got < buf.size() && fp_error(f))
				{
					ec.ec.assign(errno, generic_category());
					return -1;
				}
			}
		}
		// what's held over it, and how far from what the disk gave the held bytes carry on without a gap
		std::int64_t reach = offset + got;
		auto it = m_pending.lower_bound({file, offset});
		if (it != m_pending.begin() && std::prev(it)->first.first == file) --it;
		for (; it != m_pending.end() && it->first.first == file && it->first.second < end; ++it)
		{
			std::int64_t const start = it->first.second;
			std::int64_t const lo = std::max(offset, start);
			std::int64_t const hi = std::min(end, start + std::int64_t(it->second.data.size()));
			if (lo >= hi) continue;
			std::memcpy(buf.data() + (lo - offset), it->second.data.data() + (lo - start), std::size_t(hi - lo));
			if (lo <= reach && hi > reach) reach = hi;
		}
		int const ret = int(std::min(reach, end) - offset);
		// as a plain read: nothing at all is an error, a short read returns what it got
		if (ret == 0) ec.ec.assign(errors::file_too_short, libtorrent_category());
		return ret;
	}

	bool posix_storage::flush_pending(file_index_t const file, std::int64_t const from
		, std::int64_t const to, storage_error& ec)
	{
		auto it = m_pending.lower_bound({file, from});
		if (it != m_pending.begin() && std::prev(it)->first.first == file) --it;
		while (it != m_pending.end() && it->first.first == file && it->first.second < to)
		{
			if (it->first.second + std::int64_t(it->second.data.size()) <= from) { ++it; continue; }
			bool const ok = write_run(it->first.first, it->first.second, it->second.data.data()
				, it->second.data.size(), ec);
			m_pending_bytes -= it->second.data.size();
			it = m_pending.erase(it);
			if (!ok) return false;
		}
		return true;
	}

	bool posix_storage::flush_all_pending(storage_error& ec)
	{
		for (auto it = m_pending.begin(); it != m_pending.end();)
		{
			bool const ok = write_run(it->first.first, it->first.second, it->second.data.data()
				, it->second.data.size(), ec);
			m_pending_bytes -= it->second.data.size();
			it = m_pending.erase(it);
			if (!ok) return false;
		}
		return true;
	}

	bool posix_storage::flush_old_pending(storage_error& ec)
	{
		time_point const now = clock_type::now();
		if (m_pending.empty() || now - m_last_age_check < seconds(1)) return true;
		m_last_age_check = now;
		for (auto it = m_pending.begin(); it != m_pending.end();)
		{
			if (now - it->second.since < seconds(max_pending_age_s)) { ++it; continue; }
			bool const ok = write_run(it->first.first, it->first.second, it->second.data.data()
				, it->second.data.size(), ec);
			m_pending_bytes -= it->second.data.size();
			it = m_pending.erase(it);
			if (!ok) return false;
		}
		return true;
	}
#endif

	bool posix_storage::use_partfile(file_index_t const index) const
	{
		TORRENT_ASSERT_VAL(index >= file_index_t{}, index);
		if (index >= m_use_partfile.end_index()) return true;
		return m_use_partfile[index];
	}

	void posix_storage::use_partfile(file_index_t const index, bool const b)
	{
		if (index >= m_use_partfile.end_index())
		{
			// no need to extend this array if we're just setting it to "true",
			// that's default already
			if (b) return;
			m_use_partfile.resize(static_cast<int>(index) + 1, true);
		}
		m_use_partfile[index] = b;
	}

}
}
