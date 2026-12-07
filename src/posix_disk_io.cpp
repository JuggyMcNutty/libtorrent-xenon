/*

Copyright (c) 2016, 2019-2022, Arvid Norberg
Copyright (c) 2017-2018, Steven Siloti
Copyright (c) 2020, Alden Torres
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
#include "libtorrent/posix_disk_io.hpp"
#include "libtorrent/disk_interface.hpp"
#include "libtorrent/aux_/disk_buffer_pool.hpp"
#include "libtorrent/io_context.hpp"
#include "libtorrent/performance_counters.hpp"
#include "libtorrent/aux_/session_settings.hpp"
#include "libtorrent/aux_/path.hpp"
#include "libtorrent/aux_/numeric_cast.hpp"
#include "libtorrent/aux_/posix_storage.hpp"
#include "libtorrent/aux_/file_pointer.hpp"
#include "libtorrent/stat_cache.hpp"
#include "libtorrent/file_storage.hpp"
#include "libtorrent/hasher.hpp"
#include "libtorrent/add_torrent_params.hpp"
#include "libtorrent/aux_/storage_free_list.hpp"

#include "libtorrent/aux_/throw.hpp"

#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace libtorrent {

namespace {

	using aux::posix_storage;

	// what the disk thread runs as it starts (set_disk_thread_start_hook)
	std::function<void()>& disk_thread_start_hook();

} // anonymous namespace

	struct TORRENT_EXTRA_EXPORT posix_disk_io final
		: disk_interface
	{
		// threaded: every storage job (reads, writes, hashes, checks, moves) runs in
		// order on one disk thread of its own, the network thread only queueing
		// them. One thread keeps each torrent's files, part file and stat cache
		// single-threaded as before; the buffer pool, the open-file cache, the
		// counters and the settings are locked already. A hash queued after a
		// piece's writes runs after them. Written for the Xbox 360 (xsdk), where the
		// network thread spent ~90% of a 9 MB/s download writing and hashing.
		posix_disk_io(io_context& ios, settings_interface const& sett, counters& cnt, bool threaded)
			: m_settings(sett)
			, m_buffer_pool(ios)
			, m_stats_counters(cnt)
			, m_ios(ios)
			, m_threaded(threaded)
		{
			settings_updated();
			if (m_threaded) m_thread = std::thread([this]{ thread_fun(); });
		}

		~posix_disk_io() override { stop_thread(); }

		void settings_updated() override
		{
			m_buffer_pool.set_settings(m_settings);
#if TORRENT_FD_FILE_POINTER
			aux::fp_cache_capacity(m_settings.get_int(settings_pack::file_pool_size));
#endif
		}

		storage_holder new_torrent(storage_params const& params
			, std::shared_ptr<void> const&) override
		{
			std::lock_guard<std::mutex> l(m_torrents_mutex);
			// make sure we can remove this torrent without causing a memory
			// allocation, by causing the allocation now instead
			storage_index_t const idx = m_free_slots.new_index(m_torrents.end_index());
			auto storage = std::make_shared<posix_storage>(params);
			if (idx == m_torrents.end_index()) m_torrents.emplace_back(std::move(storage));
			else m_torrents[idx] = std::move(storage);
			return storage_holder(idx, *this);
		}

		void remove_torrent(storage_index_t const idx) override
		{
			// jobs already queued for it hold their own reference
			std::lock_guard<std::mutex> l(m_torrents_mutex);
			m_torrents[idx].reset();
			m_free_slots.add(idx);
		}

		void abort(bool) override { stop_thread(); }

		void async_read(storage_index_t storage, peer_request const& r
			, std::function<void(disk_buffer_holder block, storage_error const& se)> handler
			, disk_job_flags_t) override
		{
			disk_buffer_holder buffer = disk_buffer_holder(m_buffer_pool, m_buffer_pool.allocate_buffer("send buffer"), default_block_size);
			if (!buffer)
			{
				storage_error error;
				error.ec = errors::no_memory;
				error.operation = operation_t::alloc_cache_piece;
				post(m_ios, [this, error, h = std::move(handler)]{ h(disk_buffer_holder(m_buffer_pool, nullptr, 0), error); });
				return;
			}
			run([this, st = get(storage), r, h = std::move(handler), buffer = std::move(buffer)] () mutable
			{
				time_point const start_time = clock_type::now();
				storage_error error;
				span<char> const buf = {buffer.data(), r.length};
				st->read(m_settings, buf, r.piece, r.start, error);
				if (!error.ec)
				{
					std::int64_t const read_time = total_microseconds(clock_type::now() - start_time);
					m_stats_counters.inc_stats_counter(counters::num_blocks_read);
					m_stats_counters.inc_stats_counter(counters::num_read_ops);
					m_stats_counters.inc_stats_counter(counters::disk_read_time, read_time);
					m_stats_counters.inc_stats_counter(counters::disk_job_time, read_time);
				}
				post(m_ios, [h = std::move(h), b = std::move(buffer), error] () mutable
					{ h(std::move(b), error); });
			});
		}

		bool async_write(storage_index_t storage, peer_request const& r
			, char const* buf, std::shared_ptr<disk_observer> o
			, std::function<void(storage_error const&)> handler
			, disk_job_flags_t) override
		{
			if (!m_threaded)
			{
				span<char> const b = { const_cast<char*>(buf), r.length };
				storage_error const error = do_write(*get(storage), b, r);
				post(m_ios, [=, h = std::move(handler)]{ h(error); });
				return false;
			}
			// the caller's buffer only lives through this call: copy it into the
			// pool, which tells the caller (exceeded) to hold off when it's full
			bool exceeded = false;
			disk_buffer_holder buffer(m_buffer_pool, m_buffer_pool.allocate_buffer(
				exceeded, o, "receive buffer"), default_block_size);
			if (!buffer) aux::throw_ex<std::bad_alloc>();
			std::memcpy(buffer.data(), buf, aux::numeric_cast<std::size_t>(r.length));
			run([this, st = get(storage), r, h = std::move(handler), buffer = std::move(buffer)] () mutable
			{
				storage_error const error = do_write(*st, {buffer.data(), r.length}, r);
				buffer.reset();
				post(m_ios, [error, h = std::move(h)]{ h(error); });
			});
			return exceeded;
		}

		void async_hash(storage_index_t storage, piece_index_t const piece
			, span<sha256_hash> block_hashes, disk_job_flags_t flags
			, std::function<void(piece_index_t, sha1_hash const&, storage_error const&)> handler) override
		{
			disk_buffer_holder buffer = disk_buffer_holder(m_buffer_pool, m_buffer_pool.allocate_buffer("hash buffer"), default_block_size);
			if (!buffer)
			{
				storage_error error;
				error.ec = errors::no_memory;
				error.operation = operation_t::alloc_cache_piece;
				post(m_ios, [=, h = std::move(handler)]{ h(piece, sha1_hash{}, error); });
				return;
			}
			run([this, st = get(storage), piece, block_hashes, flags, h = std::move(handler)
				, buffer = std::move(buffer)] () mutable
			{
				time_point const start_time = clock_type::now();
				bool const v1 = bool(flags & disk_interface::v1_hash);
				bool const v2 = !block_hashes.empty();
				hasher ph;
				storage_error error;

				int const piece_size = v1 ? st->files().piece_size(piece) : 0;
				int const piece_size2 = v2 ? st->files().piece_size2(piece) : 0;
				int const blocks_in_piece = v1 ? (piece_size + default_block_size - 1) / default_block_size : 0;
				int const blocks_in_piece2 = v2 ? st->files().blocks_in_piece2(piece) : 0;

				TORRENT_ASSERT(!v2 || int(block_hashes.size()) >= blocks_in_piece2);

				int offset = 0;
				int const blocks_to_read = std::max(blocks_in_piece, blocks_in_piece2);
				for (int i = 0; i < blocks_to_read; ++i)
				{
					bool const v2_block = i < blocks_in_piece2;

					auto const len = v1 ? std::min(default_block_size, piece_size - offset) : 0;
					auto const len2 = v2_block ? std::min(default_block_size, piece_size2 - offset) : 0;

					span<char> const b = {buffer.data(), std::max(len, len2)};
					int const ret = st->read(m_settings, b, piece, offset, error);
					offset += default_block_size;
					if (ret <= 0) break;
					if (v1)
						ph.update(b.first(std::min(ret, len)));
					if (v2_block)
						block_hashes[i] = hasher256(b.first(std::min(ret, len2))).final();
				}

				sha1_hash const hash = v1 ? ph.final() : sha1_hash();

				if (!error.ec)
				{
					std::int64_t const read_time = total_microseconds(clock_type::now() - start_time);
					m_stats_counters.inc_stats_counter(counters::num_read_back, blocks_to_read);
					m_stats_counters.inc_stats_counter(counters::num_blocks_read, blocks_to_read);
					m_stats_counters.inc_stats_counter(counters::num_read_ops, blocks_to_read);
					m_stats_counters.inc_stats_counter(counters::disk_hash_time, read_time);
					m_stats_counters.inc_stats_counter(counters::disk_job_time, read_time);
				}
				buffer.reset();
				post(m_ios, [=, h = std::move(h)]{ h(piece, hash, error); });
			});
		}

		void async_hash2(storage_index_t storage, piece_index_t const piece, int offset, disk_job_flags_t
			, std::function<void(piece_index_t, sha256_hash const&, storage_error const&)> handler) override
		{
			disk_buffer_holder buffer = disk_buffer_holder(m_buffer_pool, m_buffer_pool.allocate_buffer("hash buffer"), 0x4000);
			if (!buffer)
			{
				storage_error error;
				error.ec = errors::no_memory;
				error.operation = operation_t::alloc_cache_piece;
				post(m_ios, [=, h = std::move(handler)]{ h(piece, sha256_hash{}, error); });
				return;
			}
			run([this, st = get(storage), piece, offset, h = std::move(handler), buffer = std::move(buffer)] () mutable
			{
				time_point const start_time = clock_type::now();
				storage_error error;
				int const piece_size = st->files().piece_size2(piece);
				std::ptrdiff_t const len = std::min(default_block_size, piece_size - offset);

				hasher256 ph;
				span<char> const b = {buffer.data(), len};
				int const ret = st->read(m_settings, b, piece, offset, error);
				if (ret > 0)
					ph.update(b.first(ret));

				sha256_hash const hash = ph.final();

				if (!error.ec)
				{
					std::int64_t const read_time = total_microseconds(clock_type::now() - start_time);
					m_stats_counters.inc_stats_counter(counters::num_read_back);
					m_stats_counters.inc_stats_counter(counters::num_blocks_read);
					m_stats_counters.inc_stats_counter(counters::num_read_ops);
					m_stats_counters.inc_stats_counter(counters::disk_hash_time, read_time);
					m_stats_counters.inc_stats_counter(counters::disk_job_time, read_time);
				}
				buffer.reset();
				post(m_ios, [=, h = std::move(h)]{ h(piece, hash, error); });
			});
		}

		void async_move_storage(storage_index_t const storage, std::string p
			, move_flags_t const flags
			, std::function<void(status_t, std::string const&, storage_error const&)> handler) override
		{
			run([this, st = get(storage), p = std::move(p), flags, h = std::move(handler)] () mutable
			{
				storage_error ec;
				status_t ret;
				std::tie(ret, p) = st->move_storage(p, flags, ec);
				post(m_ios, [=, h = std::move(h)]{ h(ret, p, ec); });
			});
		}

		void async_release_files(storage_index_t storage, std::function<void()> handler) override
		{
			run([this, st = get(storage), h = std::move(handler)] () mutable
			{
				st->release_files();
				if (!h) return;
				post(m_ios, std::move(h));
			});
		}

		void async_delete_files(storage_index_t storage, remove_flags_t const options
			, std::function<void(storage_error const&)> handler) override
		{
			run([this, st = get(storage), options, h = std::move(handler)] () mutable
			{
				storage_error error;
				st->delete_files(options, error);
				post(m_ios, [=, h = std::move(h)]{ h(error); });
			});
		}

		void async_check_files(storage_index_t storage
			, add_torrent_params const* resume_data
			, aux::vector<std::string, file_index_t> links
			, std::function<void(status_t, storage_error const&)> handler) override
		{
			// resume_data lives until the handler has run
			run([this, st = get(storage), resume_data, links = std::move(links), h = std::move(handler)] () mutable
			{
				add_torrent_params tmp;
				add_torrent_params const* rd = resume_data ? resume_data : &tmp;

				storage_error error;
				status_t const ret = [&]
				{
					auto const ret_flag = st->initialize(m_settings, error);
					if (error) return status_t::fatal_disk_error | ret_flag;

					bool const verify_success = st->verify_resume_data(*rd
						, std::move(links), error);

					if (m_settings.get_bool(settings_pack::no_recheck_incomplete_resume))
						return status_t::no_error | ret_flag;

					if (!aux::contains_resume_data(*rd))
					{
						// if we don't have any resume data, we still may need to trigger a
						// full re-check, if there are *any* files.
						storage_error ignore;
						return ((st->has_any_file(ignore))
							? status_t::need_full_check
							: status_t::no_error)
							| ret_flag;
					}

					return (verify_success
						? status_t::no_error
						: status_t::need_full_check)
						| ret_flag;
				}();

				post(m_ios, [error, ret, h = std::move(h)]{ h(ret, error); });
			});
		}

		void async_rename_file(storage_index_t const storage
			, file_index_t const idx
			, std::string name
			, std::function<void(std::string const&, file_index_t, storage_error const&)> handler) override
		{
			run([this, st = get(storage), idx, name = std::move(name), h = std::move(handler)] () mutable
			{
				storage_error error;
				st->rename_file(idx, name, error);
				post(m_ios, [idx, error, h = std::move(h), n = std::move(name)] () mutable
					{ h(std::move(n), idx, error); });
			});
		}

		void async_stop_torrent(storage_index_t, std::function<void()> handler) override
		{
			if (!handler) return;
			// after the jobs queued before it, as callers expect writes to be done
			run([this, h = std::move(handler)] () mutable { post(m_ios, std::move(h)); });
		}

		void async_set_file_priority(storage_index_t const storage
			, aux::vector<download_priority_t, file_index_t> prio
			, std::function<void(storage_error const&
				, aux::vector<download_priority_t, file_index_t>)> handler) override
		{
			run([this, st = get(storage), prio = std::move(prio), h = std::move(handler)] () mutable
			{
				storage_error error;
				st->set_file_priority(m_settings, prio, error);
				post(m_ios, [p = std::move(prio), h = std::move(h), error] () mutable
					{ h(error, std::move(p)); });
			});
		}

		void async_clear_piece(storage_index_t, piece_index_t index
			, std::function<void(piece_index_t)> handler) override
		{
			run([this, index, h = std::move(handler)] () mutable
				{ post(m_ios, [=, h = std::move(h)]{ h(index); }); });
		}

		void update_stats_counters(counters& c) const override
		{
			std::lock_guard<std::mutex> l(m_job_mutex);
			c.set_value(counters::queued_disk_jobs, std::int64_t(m_jobs.size()));
		}

		std::vector<open_file_state> get_status(storage_index_t) const override
		{ return {}; }

		void submit_jobs() override {}

	private:

		using job = std::move_only_function<void()>;

		std::shared_ptr<posix_storage> get(storage_index_t const storage)
		{
			std::lock_guard<std::mutex> l(m_torrents_mutex);
			return m_torrents[storage];
		}

		storage_error do_write(posix_storage& st, span<char> const b, peer_request const& r)
		{
			time_point const start_time = clock_type::now();
			storage_error error;
			st.write(m_settings, b, r.piece, r.start, error);
			if (!error.ec)
			{
				std::int64_t const write_time = total_microseconds(clock_type::now() - start_time);
				m_stats_counters.inc_stats_counter(counters::num_blocks_written);
				m_stats_counters.inc_stats_counter(counters::num_write_ops);
				m_stats_counters.inc_stats_counter(counters::disk_write_time, write_time);
				m_stats_counters.inc_stats_counter(counters::disk_job_time, write_time);
			}
			return error;
		}

		// runs j now (single-threaded), or queues it for the disk thread
		void run(job j)
		{
			if (!m_threaded) { j(); return; }
			{
				std::lock_guard<std::mutex> l(m_job_mutex);
				m_jobs.push_back(std::move(j));
			}
			m_job_cv.notify_one();
		}

		void thread_fun()
		{
			if (auto const& hook = disk_thread_start_hook()) hook();
			std::unique_lock<std::mutex> l(m_job_mutex);
			for (;;)
			{
				m_job_cv.wait(l, [this]{ return m_stop || !m_jobs.empty(); });
				// what's queued when asked to stop still runs: its handlers are
				// posted, and the storages it holds released here
				if (m_jobs.empty()) return;
				job j = std::move(m_jobs.front());
				m_jobs.pop_front();
				l.unlock();
				j();
				j = nullptr;
				l.lock();
			}
		}

		void stop_thread()
		{
			if (!m_thread.joinable()) return;
			{
				std::lock_guard<std::mutex> l(m_job_mutex);
				m_stop = true;
			}
			m_job_cv.notify_one();
			m_thread.join();
		}

		mutable std::mutex m_torrents_mutex;
		aux::vector<std::shared_ptr<posix_storage>, storage_index_t> m_torrents;

		// slots that are unused in the m_torrents vector
		aux::storage_free_list m_free_slots;

		settings_interface const& m_settings;

		// disk cache
		aux::disk_buffer_pool m_buffer_pool;

		counters& m_stats_counters;

		// callbacks are posted on this
		io_context& m_ios;

		bool const m_threaded;
		mutable std::mutex m_job_mutex;
		std::condition_variable m_job_cv;
		std::deque<job> m_jobs;
		bool m_stop = false;
		std::thread m_thread;
	};

namespace {
	std::function<void()>& disk_thread_start_hook()
	{
		static std::function<void()> hook;
		return hook;
	}
}

	TORRENT_EXPORT std::unique_ptr<disk_interface> posix_disk_io_constructor(
		io_context& ios, settings_interface const& sett, counters& cnt)
	{
		return std::make_unique<posix_disk_io>(ios, sett, cnt, false);
	}

	TORRENT_EXPORT std::unique_ptr<disk_interface> posix_disk_io_threaded_constructor(
		io_context& ios, settings_interface const& sett, counters& cnt)
	{
		return std::make_unique<posix_disk_io>(ios, sett, cnt, true);
	}

	TORRENT_EXPORT void set_disk_thread_start_hook(std::function<void()> hook)
	{
		disk_thread_start_hook() = std::move(hook);
	}
}

