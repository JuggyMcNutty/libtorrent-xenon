/*

Copyright (c) 2016-2017, 2019, Arvid Norberg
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

#ifndef TORRENT_POSIX_DISK_IO
#define TORRENT_POSIX_DISK_IO

#include "libtorrent/config.hpp"
#include "libtorrent/io_context.hpp"

#include <functional>
#include <memory>

namespace libtorrent {

	struct counters;
	struct disk_interface;
	struct settings_interface;

	// this is a simple posix disk I/O back-end, used for systems that don't
	// have a 64 bit virtual address space or don't support memory mapped files.
	// It's implemented using portable C file functions and is single-threaded.
	TORRENT_EXPORT std::unique_ptr<disk_interface> posix_disk_io_constructor(
		io_context& ios, settings_interface const&, counters& cnt);

	// the same back-end with its jobs (reads, writes, hashes, checks) run in
	// order on one disk thread of its own, so the network thread only queues
	// them; each piece the disk thread reads for its hash is hashed on one of
	// hashing_threads (1 to 4) more, taken when the session is made. Writes are copied into the disk buffer pool, whose limit
	// (max_queued_disk_bytes) holds peers back when the disk falls behind.
	TORRENT_EXPORT std::unique_ptr<disk_interface> posix_disk_io_threaded_constructor(
		io_context& ios, settings_interface const&, counters& cnt);

	// runs on the threaded back-end's disk thread (with 0) and its hash threads
	// (with 1, 2, ...) as they start (to place them on cores, say); set before
	// the session is made.
	TORRENT_EXPORT void set_disk_thread_start_hook(std::function<void(int)> hook);
}

#endif

