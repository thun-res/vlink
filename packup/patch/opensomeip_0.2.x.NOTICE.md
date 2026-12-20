# OpenSOMEIP — VLink modification notice (Apache License 2.0 §4(b))

> *Upstream*: vtz / OpenSOMEIP, <https://github.com/vtz/opensomeip>
> *Upstream version*: v0.2.2 (fetched by CPM, see `cmake/cpm_thirdparty.cmake`)
> *Upstream license*: Apache License, Version 2.0
> *Modifier*: VLink contributors (<https://github.com/thun-res/vlink>)
> *Modifier license*: Apache License, Version 2.0 (same as upstream)

This document is the §4(b) "prominent notice" required by the Apache License,
Version 2.0 for the modifications VLink applies to OpenSOMEIP v0.2.2 source at
build time, via `packup/patch/opensomeip_0.2.x.patch`. The Apache 2.0 license
text covering both the original work and these modifications is shipped at
`licenses/opensomeip/LICENSE` in this distribution.

## Files modified

| Path | Purpose of modification |
|------|-------------------------|
| `CMakeLists.txt` | Lower `cmake_minimum_required` from `3.20` to `3.16`, default `CMAKE_BUILD_TYPE` to `Release` when unset, and disable standalone defaults for tests, examples, dev tools, and C API (`_someip_default_build_*`, `SOMEIP_DEV_TOOLS`, `BUILD_CAPI`) so dependency builds stay minimal and release-optimized by default. |
| `src/CMakeLists.txt` | Comment out `CXX_VISIBILITY_PRESET hidden` and `VISIBILITY_INLINES_HIDDEN ON` under `BUILD_SHARED_LIBS` so C++ symbols remain exported when linked as a shared library. |
| `include/platform/win32/net_impl.h` | Implement `someip_enable_recv_dest()`, `someip_query_wsarecvmsg()`, and `someip_recvfrom_with_dest()` via Winsock2 `IP_PKTINFO` + `WSARecvMsg` so Windows reports UDP destination addresses on par with Linux (`IP_PKTINFO`) and macOS (`IP_RECVDSTADDR`) for SOME/IP-SD unicast/multicast filtering without per-packet `WSAIoctl` overhead. |
| `include/someip/message.h`, `src/someip/message.cpp` | Raise `Message::MAX_TCP_PAYLOAD_SIZE` from `65535` to `16 MiB` (`16 * 1024 * 1024`) for dynamic builds while preserving `SOMEIP_MAX_TCP_PAYLOAD_SIZE` under `SOMEIP_STATIC_ALLOC`, and accept AUTOSAR application return codes `0x20..0x5E` on `RESPONSE`/`ERROR` messages (`PRS_SOMEIP_00191`, `PRS_SOMEIP_00901`). |
| `include/tp/tp_types.h` | Raise `TpConfig::max_message_size` to `16 MiB` for dynamic builds (preserving `SOMEIP_MAX_TP_REASSEMBLY_SIZE` under `SOMEIP_STATIC_ALLOC`), replace `Vector<bool, ...>` in `TpReassemblyBuffer::received_segments` with `Vector<uint8_t, ...>`, and track `received_byte_count` in `O(1)`. |
| `include/transport/udp_transport.h`, `src/transport/udp_transport.cpp` | Raise default kernel socket buffer hints to `2 MiB` for dynamic builds, cap the receive buffer at `65536` bytes, unpack concatenated messages per AUTOSAR `PRS_SOMEIP_00140`, bound blocking receives (using `select()` on Windows to avoid `SO_RCVTIMEO` datagram loss), join the receiver before closing the UDP socket, and disable `SIO_UDP_CONNRESET` / ignore `WSAECONNRESET` on Windows UDP sockets. |
| `src/sd/sd_client.cpp`, `src/sd/sd_server.cpp` | Set `FindService` minor version to wildcard `0xFFFFFFFF` (`PRS_SOMEIPSD_00351`), use discovered service `major_version` in `subscribe_eventgroup()`/`unsubscribe_eventgroup()`, match service/instance/major/minor wildcards outside Initial Wait in `handle_find_service()` (`PRS_SOMEIPSD_00825`, `PRS_SOMEIPSD_00839`), and validate exact major version and transport protocol before acknowledging `SubscribeEventgroup` while preserving the delivery protocol (`PRS_SOMEIPSD_00828`). |
| `include/transport/tcp_transport.h`, `src/transport/tcp_transport.cpp` | Align `TcpTransport::MAX_MESSAGE_SIZE` (`16 MiB + 8` wire Length) and `TcpTransportConfig::max_receive_buffer` (`16 MiB + 16` frame) under dynamic builds, enable `SO_REUSEADDR` on POSIX/non-lwIP listening/bound TCP sockets for rapid `TIME_WAIT` rebinds, and release oversized (> `64 KiB`) receive buffers back to the allocator when closing or resetting peer slots. |
| `include/transport/event_driven_tcp_transport.h`, `src/transport/event_driven_tcp_transport.cpp` | Align `EventDrivenTcpTransport::MAX_MESSAGE_SIZE` (`16 MiB + 8`) and `max_receive_buffer` (`16 MiB + 16`) under dynamic builds, verify receive-buffer append growth on pool-backed builds (reporting `BUFFER_OVERFLOW` instead of silently dropping stream bytes), and release oversized receive buffers on disconnect. |
| `src/tp/tp_reassembler.cpp` | Vectorize `TpReassemblyBuffer` copy/mark/check paths via `std::memchr`/`std::memcpy`/`std::memset` with `O(1)` completion tracking, verify backing buffers before copying even on `known_total` transfers, use overflow-safe subtraction bounds in `is_segment_received()` / `mark_segment_received()`, and validate `LAST_SEGMENT` finality metadata before duplicate suppression and against already-accepted bytes. |
| `src/tp/tp_segmenter.cpp` | Pre-reserve the per-segment output `ByteBuffer` in `TpSegmenter::create_multi_segments()` to eliminate repeated intermediate reallocations. |
| `tests/test_message.cpp` | Update `MessageTest.TryDeserializeDistinguishesRejectionClasses` so `65536`-byte payloads pass on dynamic builds while `(limit + 1)` still validates `Result::BUFFER_OVERFLOW`. |

## Why the modification

VLink statically links OpenSOMEIP into `libvlink-someip.so`. In upstream
v0.2.2:

1. `Message::MAX_TCP_PAYLOAD_SIZE` (`65535`) and TCP frame limits capped
   business payloads below `64 KiB` (`65536` bytes), blocking common
   sensor/point-cloud payloads over both TCP and UDP-TP.
2. `TpReassemblyBuffer` scanned and wrote a byte-unpacked `std::vector<bool>`
   element-by-element on every segment and progress/completion query, limiting
   UDP-TP throughput and inflating CPU usage.
3. Sequential TCP service restarts could fail to rebind while the previous
   listening port remained in `TIME_WAIT` on POSIX hosts.

All VLink modifications are authored by VLink contributors under the same
Apache License, Version 2.0 as upstream OpenSOMEIP, with original copyright
headers preserved intact.

## Where to obtain the corresponding source

* Upstream tag: <https://github.com/vtz/opensomeip/archive/refs/tags/v0.2.2.zip>
* VLink modifications applied: `packup/patch/opensomeip_0.2.x.patch`
