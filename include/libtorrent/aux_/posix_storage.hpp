/*

Copyright (c) 2016, 2019-2020, 2022, Arvid Norberg
Copyright (c) 2018, Steven Siloti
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

#ifndef TORRENT_POSIX_STORAGE
#define TORRENT_POSIX_STORAGE

#include "libtorrent/config.hpp"
#include "libtorrent/time.hpp"
#include "libtorrent/stat_cache.hpp"
#include "libtorrent/file_storage.hpp"
#include "libtorrent/storage_defs.hpp"
#include "libtorrent/aux_/storage_utils.hpp" // for iovec_t
#include "libtorrent/hex.hpp" // to_hex
#include "libtorrent/aux_/open_mode.hpp" // for aux::open_mode_t
#include "libtorrent/aux_/file_pointer.hpp"
#include "libtorrent/aux_/posix_part_file.hpp"
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace libtorrent {
namespace aux {

	struct session_settings;

	struct TORRENT_EXTRA_EXPORT posix_storage
	{
		explicit posix_storage(storage_params const& p);
		file_storage const& files() const;
		~posix_storage();

		int read(settings_interface const& sett
			, span<char> bufs
			, piece_index_t const piece, int const offset
			, storage_error& error);

		int write(settings_interface const& sett
			, span<char> bufs
			, piece_index_t const piece, int const offset
			, storage_error& error);

		bool has_any_file(storage_error& error);
		void set_file_priority(settings_interface const&
			, aux::vector<download_priority_t, file_index_t>& prio
			, storage_error& ec);
		bool verify_resume_data(add_torrent_params const& rd
			, aux::vector<std::string, file_index_t> const& links
			, storage_error& ec);

		void release_files();

		void delete_files(remove_flags_t options, storage_error& error);

		std::pair<status_t, std::string> move_storage(std::string const& sp
			, move_flags_t const flags, storage_error& ec);

		void rename_file(file_index_t const index, std::string const& new_filename, storage_error& ec);

		status_t initialize(settings_interface const&, storage_error& ec);

	private:

		file_pointer open_file(file_index_t idx, open_mode_t mode, std::int64_t offset
			, storage_error& ec);

		void need_partfile();
#if TORRENT_FD_FILE_POINTER
		// Lets go of this torrent's files in the open-file cache (before a
		// move, rename or delete: the console can't do those to an open file).
		void close_cached_files();

		// Write-behind for unaligned blocks. The console's disk writes a block
		// that isn't 4 KiB-aligned in its file (every block of a v1 torrent's
		// file after a small one: no pad files) at a fraction of the speed of
		// an aligned one. Aligned blocks go straight to disk; unaligned ones
		// gather into runs of contiguous data per file, and a run goes to
		// disk as one write from a 4 KiB boundary once it holds flush_bytes (its
		// unaligned end kept for the next block), when it reaches the file's end,
		// and otherwise when it's max_pending_age_s old, before anything that
		// needs the files as they are (release, move, rename, delete, priorities,
		// close), and oldest first past max_pending_bytes. Reads lay what's held
		// over what's on disk. As an OS's write-back cache, a power cut can lose
		// the last few seconds.
		struct pending_run
		{
			std::vector<char> data;
			time_point since;
			std::uint64_t seq = 0;
		};
		int write_buffered(file_index_t file, std::int64_t offset, span<char const> buf
			, storage_error& ec);
		bool write_raw(file_index_t file, std::int64_t offset, char const* data
			, std::size_t n, storage_error& ec);
		bool write_run(file_index_t file, std::int64_t start, char const* data
			, std::size_t n, storage_error& ec);
		bool has_pending(file_index_t file, std::int64_t from, std::int64_t to) const;
		int read_with_pending(file_index_t file, std::int64_t offset, span<char> buf
			, storage_error& ec);
		bool flush_pending(file_index_t file, std::int64_t from, std::int64_t to
			, storage_error& ec);
		bool flush_all_pending(storage_error& ec);
		bool flush_old_pending(storage_error& ec);
		// runs by (file, start)
		std::map<std::pair<file_index_t, std::int64_t>, pending_run> m_pending;
		std::size_t m_pending_bytes = 0;
		std::uint64_t m_pending_seq = 0;
		time_point m_last_age_check;
		static constexpr std::int64_t align_bytes = 4096;
		static constexpr std::size_t flush_bytes = 64 * 1024;
		static constexpr std::size_t max_pending_bytes = 2 * 1024 * 1024;
		static constexpr int max_pending_age_s = 5;
#endif
		bool use_partfile(file_index_t index) const;
		void use_partfile(file_index_t index, bool b);

		file_storage const& m_files;
		std::unique_ptr<file_storage> m_mapped_files;
		std::string m_save_path;
		stat_cache m_stat_cache;

		aux::vector<download_priority_t, file_index_t> m_file_priority;

		// this this is an array indexed by file-index. Each slot represents
		// whether this file has the part-file enabled for it. This is used for
		// backwards compatibility with pre-partfile versions of libtorrent. If
		// this vector is empty, the default is that files *do* use the partfile.
		// on startup, any 0-priority file that's found in it's original location
		// is expected to be an old-style (pre-partfile) torrent storage, and
		// those files have their slot set to false in this vector.
		// note that the vector is *sparse*, it's only allocated if a file has its
		// entry set to false, and only indices up to that entry.
		aux::vector<bool, file_index_t> m_use_partfile;

		std::string m_part_file_name;
		std::unique_ptr<posix_part_file> m_part_file;
	};
}
}
#endif

