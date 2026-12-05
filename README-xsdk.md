# libtorrent-xenon

libtorrent-rasterbar 2.0.16 ported to the Xbox 360 through [xsdk](https://github.com/xenosworks/xsdk), for
[xqbittorrent](https://github.com/JuggyMcNutty/xqbittorrent). Branch `xenon`, from tag `v2.0.16`. Every change is
under `TORRENT_XSDK` (set by `__XSDK__` in `config.hpp`), so other platforms build as upstream does.

Boost.Asio comes from [boost-xenon](https://github.com/JuggyMcNutty/boost-xenon); the POSIX names xsdk hasn't got
(`sys/ioctl.h`, `sys/uio.h`, `sendmsg`, `getnameinfo`, IPv6 types, …) from xqbittorrent's `src/compat`.

## What changed

- **Platform block in `config.hpp`:** no mmap (the posix disk I/O back end does the storage), no sysctl, netlink or
  ifconf; `getifaddrs` for interfaces; `getentropy` (the kernel's RNG) for random bytes; no symlinks, no fallocate,
  no I2P.
- **64-bit files.** newlib's `off_t`, `fseeko`/`ftello` and `st_size` are 32 bits on xsdk, so files past 2 GB
  can't be reached through them. `aux_/xsdk_file64.h` (`src/xsdk_file64.c`) reads, writes, sizes and stats through
  the kernel's 64-bit calls on xsdk's descriptors. `aux_/file_pointer.hpp` becomes a descriptor and a 64-bit
  position there, with `fp_open/fp_seek/fp_read/fp_write/fp_error` used by `posix_storage.cpp` and
  `posix_part_file.cpp` on every platform (plain stdio elsewhere). `path.cpp` (`stat_file`), `file.cpp`,
  `copy_file.cpp`, `truncate.cpp` and `torrent_info.cpp` (`load_file`) use them on the console.
- **Routes (`enum_net.cpp`):** the console has no routing table to read, so `enum_routes` reports a default route on
  each IPv4 interface (eth0), as the simulator build does; that marks it as reaching the internet, so trackers and
  the DHT are used. The interface flags libtorrent reads that xsdk hasn't got are skipped.
- **`random.cpp`:** a `TORRENT_USE_GETENTROPY` source (256 bytes a call).
- **TLS on wolfSSL** (`TORRENT_USE_OPENSSL` + `TORRENT_USE_WOLFSSL`, on every platform xqbittorrent builds): wolfSSL's
  OpenSSL layer reports an old `OPENSSL_VERSION_NUMBER` but has the 1.1 calls used, so `ssl.hpp` accepts it; its
  `mp_clear` macro is undefined after the OpenSSL headers (it collides with Boost.MP11); `torrent.cpp` casts away a
  const wolfSSL's `X509_NAME_ENTRY_get_data` doesn't take.

## Building

xqbittorrent's `cmake/libtorrent.cmake` builds it from these sources for the console and the host (no upstream
CMake: its probes look for OpenSSL and Boost installs). On the console `mmap*.cpp` and `file_view_pool.cpp` are left
out and `src/xsdk_file64.c` is added.

## Licence

BSD-3-Clause, as upstream (`LICENSE`).
