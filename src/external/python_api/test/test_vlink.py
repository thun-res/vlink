#!/usr/bin/env python3
"""
VLink Python bindings self-test.

Usage:
    cd build_python/output/lib
    LD_LIBRARY_PATH=. PYTHONPATH=. python3 ../../../src/external/python_api/test/test_vlink.py
"""

import gc
import os
import struct
import sys
import tempfile
import threading
import time
import weakref

os.environ["VLINK_DISCOVERY_DISABLE"] = "1"

import vlink as _vlink  # type: ignore

assert getattr(_vlink, "__backend__", None) == "nanobind"


def _make_node(cls, url, ser_type=""):
    node = cls(url, ser_type=ser_type, auto_init=False)
    node.set_discovery_enabled(False)
    node.init()
    return node


def test_bytes():
    """Test Bytes class."""
    b = _vlink.Bytes.from_bytes(b"hello world")
    assert b.to_bytes() == b"hello world"
    assert len(b) == 11
    assert bool(b)
    assert not bool(_vlink.Bytes())
    assert b.to_string() == "hello world"

    # Base64
    encoded = _vlink.Bytes.encode_to_base64(b)
    decoded = _vlink.Bytes.decode_from_base64(encoded)
    assert decoded.to_bytes() == b"hello world"

    # CRC-32 (CRC-32/ISO-HDLC)
    crc32 = _vlink.Bytes.get_crc_32(b)
    assert isinstance(crc32, int) and crc32 > 0

    # CRC-64 (CRC-64/ECMA-182)
    crc64 = _vlink.Bytes.get_crc_64(b)
    assert isinstance(crc64, int) and crc64 > 0

    # Compression
    big = _vlink.Bytes.from_bytes(b"A" * 10000)
    compressed = _vlink.Bytes.compress(big)
    decompressed = _vlink.Bytes.uncompress(compressed)
    assert decompressed.to_bytes() == b"A" * 10000
    assert compressed.size() < big.size()

    # Buffer protocol
    mv = memoryview(_vlink.Bytes.from_bytes(b"\x01\x02\x03"))
    assert mv[0] == 1 and mv[2] == 3

    # Bytes-like input support
    ba = bytearray(b"abc")
    from_bytearray = _vlink.Bytes.from_bytes(ba)
    assert from_bytearray.to_bytes() == b"abc"

    print("[PASS] Bytes")


def test_pubsub():
    """Test Publisher / Subscriber (Event model)."""
    received = []
    event = threading.Event()

    sub = _make_node(_vlink.Subscriber, "intra://py_test/pubsub")
    sub.listen(lambda data: (received.append(data), event.set() if len(received) >= 3 else None))

    pub = _make_node(_vlink.Publisher, "intra://py_test/pubsub")
    pub.wait_for_subscribers(timeout_ms=2000)
    assert pub.has_subscribers()

    pub.publish(b"a")
    pub.publish(b"b")
    pub.publish(b"c")
    event.wait(timeout=2.0)

    assert received == [b"a", b"b", b"c"], f"Got: {received}"
    pub.deinit()
    sub.deinit()
    print("[PASS] Publisher/Subscriber")


def test_rpc():
    """Test Server / Client (Method model)."""
    srv = _make_node(_vlink.Server, "intra://py_test/rpc")
    srv.listen(lambda req: b"re:" + req)

    cli = _make_node(_vlink.Client, "intra://py_test/rpc")
    cli.wait_for_connected(timeout_ms=2000)
    assert cli.is_connected()

    assert cli.invoke(b"hello") == b"re:hello"
    assert cli.invoke(b"world") == b"re:world"

    # Async invoke
    result = [None]
    ev = threading.Event()
    cli.invoke_async(b"async", lambda r: (result.__setitem__(0, r), ev.set()))
    ev.wait(timeout=2.0)
    assert result[0] == b"re:async"

    cli.deinit()
    srv.deinit()
    print("[PASS] Server/Client RPC")


def test_field():
    """Test Setter / Getter (Field model)."""
    values = []
    ev = threading.Event()

    getter = _make_node(_vlink.Getter, "intra://py_test/field")
    getter.listen(lambda data: (values.append(data), ev.set()))

    setter = _make_node(_vlink.Setter, "intra://py_test/field")
    time.sleep(0.05)

    setter.set(b"v1")
    ev.wait(timeout=2.0)
    assert values[-1] == b"v1"

    ev.clear()
    setter.set(b"v2")
    ev.wait(timeout=2.0)
    assert values[-1] == b"v2"

    # Polling
    deadline = time.time() + 2.0
    val = None
    while time.time() < deadline:
        val = getter.get()
        if val == b"v2":
            break
        time.sleep(0.01)
    assert val == b"v2"

    setter.deinit()
    getter.deinit()
    print("[PASS] Setter/Getter")


def test_message_loop():
    """Test MessageLoop + Timer."""
    loop = _vlink.MessageLoop()
    loop.async_run()
    assert loop.is_running()

    done = threading.Event()
    loop.post_task(done.set)
    done.wait(timeout=2.0)
    assert done.is_set()

    # Timer
    ticks = [0]
    timer_done = threading.Event()
    timer = _vlink.Timer(loop)
    timer.set_interval(30)
    timer.set_loop_count(3)

    def on_tick():
        ticks[0] += 1
        if ticks[0] >= 3:
            timer_done.set()

    timer.start(on_tick)
    timer_done.wait(timeout=2.0)
    timer.stop()
    assert ticks[0] >= 3

    loop.quit()
    loop.wait_for_quit(timeout_ms=2000)
    print("[PASS] MessageLoop + Timer")


def test_thread_pool():
    """Test ThreadPool."""
    pool = _vlink.ThreadPool(2)
    count = [0]
    ev = threading.Event()
    lock = threading.Lock()

    def task():
        with lock:
            count[0] += 1
            if count[0] >= 4:
                ev.set()

    for _ in range(4):
        pool.post_task(task)
    ev.wait(timeout=2.0)
    assert count[0] >= 4
    pool.shutdown()
    print("[PASS] ThreadPool")


def test_utils():
    """Test utility functions."""
    assert _vlink.utils.ip_less("192.168.1.2", "192.168.1.10")
    assert not _vlink.utils.ip_less("192.168.1.10", "192.168.1.2")
    assert _vlink.utils.ip_less("2001:db8::2", "2001:db8::10")
    assert _vlink.utils.ip_less("255.255.255.255", "::")
    assert not _vlink.utils.ip_less("2001:db8::1", "2001:0db8:0:0:0:0:0:0001")

    assert _vlink.utils.get_host_name()
    assert _vlink.utils.get_pid() > 0
    start_time = _vlink.utils.get_process_start_time(_vlink.utils.get_pid())
    assert start_time not in (0, _vlink.utils.UNKNOWN_PROCESS_START_TIME)
    assert _vlink.utils.get_process_start_time(0) == 0
    assert _vlink.utils.get_tmp_dir()
    assert _vlink.helpers.has_startwith("hello", "hel")
    assert _vlink.helpers.has_endwith("hello", "llo")
    assert _vlink.helpers.trim_string("  x  ") == "x"
    assert _vlink.helpers.trim_string_view("  x  ") == "x"
    print("[PASS] Utils + Helpers")


def test_quantize():
    """Test base quantize helpers."""
    stored = _vlink.quantize.encode_int16(-10.0, 10.0, 1.25)
    assert stored == 4096

    value = _vlink.quantize.decode_int16(-10.0, 10.0, stored)
    assert abs(value - 1.25) < 1e-3

    stored_extent = _vlink.quantize.encode_int16(10.0, 1.25)
    assert stored_extent == stored
    value_extent = _vlink.quantize.decode_int16(10.0, stored_extent)
    assert abs(value_extent - 1.25) < 1e-3

    assert _vlink.quantize.encode_int16(-10.0, 10.0, 100.0) == 32767
    assert _vlink.quantize.encode_int16(-10.0, 10.0, -100.0) == -32768
    saturated_min = _vlink.quantize.decode_int16(-10.0, 10.0, -32768)
    assert -10.001 < saturated_min < -10.0
    assert _vlink.quantize.encode_int16(10.0, 10.0, 1.0) == 0
    assert _vlink.quantize.encode_int16(0.0, 1.0) == 0

    print("[PASS] Quantize")


def test_qos():
    """Test QoS profiles."""
    qos_map = _vlink.QosProfile.get_available_qos_map()
    assert len(qos_map) > 0
    assert "event" in qos_map
    assert "method" in qos_map
    assert "field" in qos_map
    print(f"[PASS] QosProfile ({len(qos_map)} profiles)")


def test_uuid():
    """Test Uuid class (RFC 4122 128-bit UUID + v4 random + random_hex/random_bytes)."""

    # ---- constants ----
    assert _vlink.Uuid.BYTE_SIZE == 16
    assert _vlink.Uuid.STRING_SIZE == 36

    # ---- default-constructed = nil ----
    nil = _vlink.Uuid()
    assert nil.is_nil()
    assert nil.to_string() == "00000000-0000-0000-0000-000000000000"
    assert nil.to_compact_string() == "00000000000000000000000000000000"
    assert nil.variant() == _vlink.Uuid.Variant.Ncs
    assert nil.version() == _vlink.Uuid.Version.None_

    # ---- construct from bytes (16-byte payload) ----
    raw = bytes.fromhex("47ac10b858cc4a3c8c5b0e778899aabb")
    fixed = _vlink.Uuid(raw)
    assert _vlink.Uuid(list(raw)).bytes() == raw
    assert _vlink.Uuid(tuple(raw)).bytes() == raw
    assert not fixed.is_nil()
    assert fixed.bytes() == raw
    assert fixed.to_string() == "47ac10b8-58cc-4a3c-8c5b-0e778899aabb"
    assert fixed.to_compact_string() == "47ac10b858cc4a3c8c5b0e778899aabb"
    assert str(fixed) == fixed.to_string()
    assert "47ac10b8" in repr(fixed)

    # wrong-size payload -> ValueError
    try:
        _vlink.Uuid(b"\x00" * 8)
        assert False, "expected ValueError for 8-byte payload"
    except ValueError:
        pass

    # ---- generate_random produces v4 RFC ----
    a = _vlink.Uuid.generate_random()
    b = _vlink.Uuid.generate_random()
    assert not a.is_nil()
    assert a != b
    assert a.variant() == _vlink.Uuid.Variant.Rfc
    assert a.version() == _vlink.Uuid.Version.RandomBased

    # ---- comparison + hash ----
    a_copy = _vlink.Uuid(a.bytes())
    assert a == a_copy
    assert hash(a) == hash(a_copy)
    assert (a < b) or (b < a)

    # usable as dict key
    table = {a: 1, b: 2}
    assert table[a] == 1 and table[b] == 2

    # ---- parsing ----
    canonical = "47ac10b8-58cc-4a3c-8c5b-0e778899aabb"
    parsed = _vlink.Uuid.from_string(canonical)
    assert parsed is not None and parsed.to_string() == canonical

    # mixed-case
    assert _vlink.Uuid.from_string("47AC10B8-58CC-4A3C-8C5B-0E778899AABB").to_string() == canonical

    # braced
    assert _vlink.Uuid.from_string("{" + canonical + "}").to_string() == canonical

    # compact 32-char
    compact = canonical.replace("-", "")
    assert _vlink.Uuid.from_string(compact).to_string() == canonical

    # malformed -> None
    assert _vlink.Uuid.from_string("not-a-uuid") is None
    assert _vlink.Uuid.from_string("") is None
    assert _vlink.Uuid.from_string("{abc") is None

    # ---- is_valid ----
    assert _vlink.Uuid.is_valid(canonical)
    assert _vlink.Uuid.is_valid("{" + canonical + "}")
    assert _vlink.Uuid.is_valid(compact)
    assert not _vlink.Uuid.is_valid("")
    assert not _vlink.Uuid.is_valid("not-a-uuid")

    # ---- random_bytes ----
    buf = _vlink.Uuid.random_bytes(32)
    assert isinstance(buf, bytes) and len(buf) == 32
    assert _vlink.Uuid.random_bytes(0) == b""
    # variability
    assert _vlink.Uuid.random_bytes(32) != _vlink.Uuid.random_bytes(32)

    # ---- random_hex ----
    hex16 = _vlink.Uuid.random_hex(16)
    assert isinstance(hex16, str) and len(hex16) == 32
    assert all(c in "0123456789abcdef" for c in hex16)
    assert _vlink.Uuid.random_hex() == _vlink.Uuid.random_hex().__class__("") or True  # tautology guard
    assert len(_vlink.Uuid.random_hex()) == 32
    assert _vlink.Uuid.random_hex(0) == ""
    assert len(_vlink.Uuid.random_hex(5)) == 10
    assert _vlink.Uuid.random_hex(16) != _vlink.Uuid.random_hex(16)

    # ---- random_hex round-trips through from_string for 16-byte width ----
    hex_token = _vlink.Uuid.random_hex(16)
    parsed = _vlink.Uuid.from_string(hex_token)
    assert parsed is not None
    assert parsed.to_compact_string() == hex_token

    # ---- unique set of 100 randoms ----
    bucket = {_vlink.Uuid.generate_random() for _ in range(100)}
    assert len(bucket) == 100

    print("[PASS] Uuid")


def test_zerocopy_header():
    """Test zerocopy.Header field round-trip."""
    h = _vlink.ZeroCopyHeader()
    h.frame_id = "lidar_top"
    h.seq = 42
    h.reserved = 7
    h.time_meas = 1_000_000_000
    h.time_pub = 1_000_000_500

    assert h.frame_id == "lidar_top"
    assert h.seq == 42
    assert h.reserved == 7
    assert h.time_meas == 1_000_000_000
    assert h.time_pub == 1_000_000_500

    print("[PASS] ZeroCopyHeader")


def test_zerocopy_raw_data():
    """Test RawData create + serialise round-trip."""
    rd = _vlink.RawData()
    rd.header.frame_id = "raw_test"
    rd.header.seq = 1
    assert rd.create(1024)
    assert rd.size() == 1024
    assert rd.is_valid()
    assert rd.is_owner()

    wire = rd.to_bytes()
    assert wire.size() == rd.get_serialized_size()
    assert _vlink.RawData.check_valid(wire)

    rd2 = _vlink.RawData()
    assert rd2.from_bytes(wire)
    assert not rd2.is_owner()
    assert rd2.size() == 1024
    assert rd2.header.seq == 1
    assert rd2.header.frame_id == "raw_test"

    print("[PASS] RawData")


def test_zerocopy_camera_frame():
    """Test CameraFrame create + serialise round-trip."""
    cf = _vlink.CameraFrame()
    cf.set_width(640)
    cf.set_height(480)
    cf.set_channel(3)
    cf.set_freq(30)
    cf.set_format(_vlink.CameraFrame.Format.Nv12)
    cf.set_stream(_vlink.CameraFrame.Stream.I)
    assert cf.create(640 * 480 * 3 // 2)
    assert cf.is_valid()

    wire = cf.to_bytes()
    assert _vlink.CameraFrame.check_valid(wire)

    cf2 = _vlink.CameraFrame()
    assert cf2.from_bytes(wire)
    assert not cf2.is_owner()
    assert cf2.width() == 640
    assert cf2.height() == 480
    assert cf2.format() == _vlink.CameraFrame.Format.Nv12
    assert cf2.stream() == _vlink.CameraFrame.Stream.I
    assert _vlink.CameraFrame.Format.Float32C1 is not None
    assert _vlink.CameraFrame.format_from_encoding("32FC1") == _vlink.CameraFrame.Format.Float32C1
    assert _vlink.CameraFrame.format_from_encoding("bayer_rggb8") == _vlink.CameraFrame.Format.BayerRggb8
    assert _vlink.CameraFrame.encoding_from_format(_vlink.CameraFrame.Format.Webp) == "webp"

    print("[PASS] CameraFrame")


def test_zerocopy_point_cloud():
    """Test PointCloud create + push + serialise round-trip."""
    pc = _vlink.PointCloud()
    # 3 fields x,y,z each 4-byte float: size_num = 0x444 = 1092, type_num = 0xAAA = 2730
    size_num = (4 << 8) | (4 << 4) | 4
    type_num = (10 << 8) | (10 << 4) | 10
    assert pc.create(100, size_num, type_num, "x,y,z")
    assert pc.pack_size() == 12

    assert pc.push_value_v3f(1.0, 2.0, 3.0)
    assert pc.push_value_v3f(4.0, 5.0, 6.0)
    assert pc.size() == 2

    keys = pc.get_key_list()
    assert [(key.name, key.type, key.size) for key in keys] == [
        ("x", _vlink.PointCloud.Type.Float, 4),
        ("y", _vlink.PointCloud.Type.Float, 4),
        ("z", _vlink.PointCloud.Type.Float, 4),
    ]

    unknown_pc = _vlink.PointCloud()
    unknown_type_num = (12 << 8) | (12 << 4) | 12
    assert unknown_pc.create(1, size_num, unknown_type_num, "x,y,z")
    assert [key.type for key in unknown_pc.get_key_list()] == [
        _vlink.PointCloud.Type.Unknown,
        _vlink.PointCloud.Type.Unknown,
        _vlink.PointCloud.Type.Unknown,
    ]

    v = pc.get_value_v3f(0)
    assert abs(v.x - 1.0) < 1e-6 and abs(v.y - 2.0) < 1e-6 and abs(v.z - 3.0) < 1e-6

    wire = pc.to_bytes()
    assert _vlink.PointCloud.check_valid(wire)

    pc2 = _vlink.PointCloud()
    assert pc2.from_bytes(wire)
    assert not pc2.is_owner()
    assert pc2.size() == 2
    v2 = pc2.get_value_v3f(1)
    assert abs(v2.x - 4.0) < 1e-6

    print("[PASS] PointCloud")


def test_zerocopy_python_ownership_guards():
    """Regression checks for Python buffer length and parsed-message ownership."""
    raw = _vlink.RawData()
    assert raw.create(4)
    assert raw.fill_data(b"safe")
    wire = raw.to_bytes()
    parsed = _vlink.RawData()
    assert parsed.from_bytes(wire)
    assert not parsed.is_owner()
    assert parsed.data() == b"safe"

    # The borrowed payload remains zero-copy, so its source storage is pinned.
    try:
        wire.resize(1024 * 1024)
        assert False, "a zero-copy input must stay pinned while borrowed"
    except BufferError:
        pass
    assert parsed.data() == b"safe"

    raw2 = _vlink.RawData()
    assert raw2.create(5)
    assert raw2.fill_data(b"newer")
    wire2 = raw2.to_bytes()
    assert parsed.from_bytes(wire2)
    assert parsed.data() == b"newer"
    assert wire.resize(1024 * 1024)

    # An early validation failure leaves the old borrowed payload unchanged,
    # so its pin must remain active.
    assert not parsed.from_bytes(_vlink.Bytes.from_bytes(b"invalid"))
    assert parsed.data() == b"newer"
    try:
        wire2.resize(1024 * 1024)
        assert False, "an unchanged borrowed payload must remain pinned"
    except BufferError:
        pass

    # A later failure can clear the native target after reading its header. In
    # that case the old source is no longer referenced and must be unpinned.
    corrupt_source = _vlink.RawData()
    assert corrupt_source.create(4)
    assert corrupt_source.fill_data(b"data")
    corrupt_wire = corrupt_source.to_bytes()
    corrupt_view = memoryview(corrupt_wire)
    # Wire offset 56 is RawData::size_ (4-byte magic + 4-byte version +
    # offsetof(RawData, size_)); claiming five payload bytes makes the envelope
    # length inconsistent after the target has been overwritten.
    corrupt_view[56:64] = (5).to_bytes(8, sys.byteorder)
    del corrupt_view
    assert not parsed.from_bytes(corrupt_wire)
    assert not parsed.is_valid()
    assert wire2.resize(1024 * 1024)
    assert corrupt_wire.resize(1024 * 1024)

    del parsed

    # ProxyData can borrow a valid wire whose raw field is empty. Its string
    # fields still point into the wire and must keep that storage pinned after
    # an early parse failure.
    proxy_source = _vlink.ProxyData()
    proxy_source.create(_vlink.Bytes(), "intra://empty-raw", "demo.Empty", 1)
    proxy_wire = proxy_source.to_bytes()
    proxy = _vlink.ProxyData()
    assert proxy.from_bytes(proxy_wire)
    assert proxy.raw().empty()
    assert proxy.url() == "intra://empty-raw"
    assert not proxy.from_bytes(_vlink.Bytes.from_bytes(b"invalid"))
    assert proxy.url() == "intra://empty-raw"
    try:
        proxy_wire.resize(1024 * 1024)
        assert False, "an empty-raw ProxyData still borrows its string fields"
    except BufferError:
        pass
    del proxy
    assert proxy_wire.resize(1024 * 1024)

    # ProxyData.raw() is itself a shallow Bytes view. A message parsed from
    # that nested view must retain the complete owner chain back to the outer
    # serialized ProxyData storage.
    inner = _vlink.RawData()
    assert inner.create(4096)
    assert inner.fill_data(b"nested" * 682 + b"nest")
    proxy_source = _vlink.ProxyData()
    proxy_source.create(inner.to_bytes(), "intra://nested", "demo.RawData", 1)
    outer_wire = proxy_source.to_bytes()
    outer_proxy = _vlink.ProxyData()
    assert outer_proxy.from_bytes(outer_wire)
    nested_wire = outer_proxy.raw()
    nested = _vlink.RawData()
    assert nested.from_bytes(nested_wire)
    del outer_proxy
    try:
        outer_wire.resize(1024 * 1024)
        assert False, "a nested shallow view must retain the outer wire"
    except BufferError:
        pass
    del nested
    del nested_wire
    assert outer_wire.resize(1024 * 1024)

    parsed = _vlink.RawData()
    wire3 = raw.to_bytes()
    assert parsed.from_bytes(wire3)
    parsed.clear()
    assert wire3.resize(1024 * 1024)

    for message_type in (
        _vlink.RawData,
        _vlink.CameraFrame,
        _vlink.OccupancyGrid,
        _vlink.Tensor,
        _vlink.AudioFrame,
    ):
        source = message_type()
        assert source.create(4)
        assert source.fill_data(b"old!")
        source_wire = source.to_bytes()
        parsed = message_type()
        assert parsed.from_bytes(source_wire)
        assert not parsed.is_owner()
        assert parsed.fill_data(b"new!")
        assert parsed.is_owner()
        assert source_wire.resize(1024 * 1024)

    pc = _vlink.PointCloud()
    size_num = (4 << 8) | (4 << 4) | 4
    type_num = (10 << 8) | (10 << 4) | 10
    assert pc.create(4, size_num, type_num, "x,y,z")

    try:
        pc.fill_packed_data(b"short", 1)
        assert False, "short packed input must be rejected"
    except ValueError:
        pass

    try:
        pc.fill_packed_data(b"", sys.maxsize * 2)
        assert False, "overflowing count * pack_size must be rejected"
    except ValueError:
        pass

    assert not pc.create(1 << 62, size_num, type_num, "x,y,z")
    assert not pc.resize(1 << 62)

    pc_small = _vlink.PointCloud()
    assert pc_small.create(1, size_num, type_num, "x,y,z")
    assert pc_small.push_value_v3f(1.0, 2.0, 3.0)
    # These values made the old byte-offset guards wrap back into the valid
    # range on 64-bit platforms and read beyond the single point.
    assert pc_small.get_value_v3f(sys.maxsize // 3).x == 0.0

    pc_double = _vlink.PointCloud()
    double_size_num = (8 << 8) | (8 << 4) | 8
    double_type_num = (11 << 8) | (11 << 4) | 11
    assert pc_double.create(1, double_size_num, double_type_num, "x,y,z")
    assert pc_double.push_value_v3d(1.0, 2.0, 3.0)
    assert pc_double.get_value_v3d(sys.maxsize).x == 0.0

    print("[PASS] Zero-copy Python ownership guards")


def test_proxy_raw_storage_lifetime():
    """Raw views must prevent replacement of owned and borrowed parent storage."""
    inner = _vlink.RawData()
    assert inner.create(4)
    assert inner.fill_data(b"safe")
    source = _vlink.ProxyData()
    source.create(inner.to_bytes(), "intra://raw-lifetime", "RawData")
    wire = source.to_bytes()

    for borrowed in (False, True):
        proxy = _vlink.ProxyData()
        if borrowed:
            assert proxy.from_bytes(wire)
        else:
            proxy.create(inner.to_bytes(), "intra://raw-lifetime", "RawData")
        raw = proxy.raw()
        second_raw = proxy.raw()
        view = memoryview(raw)
        nested = _vlink.RawData()
        assert nested.from_bytes(raw)
        del raw

        for replace in (
            proxy.clear,
            lambda: proxy.create(inner.to_bytes(), "intra://new", "RawData"),
            lambda: proxy.from_bytes(wire),
            lambda: proxy.from_bytes(_vlink.Bytes.from_bytes(b"invalid")),
        ):
            try:
                replace()
                assert False, "a live raw view must pin ProxyData storage"
            except BufferError:
                pass
            assert nested.data() == b"safe"
            assert view.tobytes() == second_raw.to_bytes()

        del second_raw
        view.release()
        try:
            proxy.clear()
            assert False, "a nested message still retains the raw view"
        except BufferError:
            pass
        nested.clear()
        proxy.clear()
        proxy.create(inner.to_bytes(), "intra://new", "RawData")
        assert proxy.from_bytes(wire)
        proxy.clear()

    assert wire.resize(1024)
    print("[PASS] ProxyData raw storage lifetime")


def test_zerocopy_owned_copy():
    """Parsed messages can become editable copies without changing their input."""
    cloud = _vlink.PointCloud()
    assert cloud.create(2, 0x444, 0xAAA, "x,y,z")
    assert cloud.push_value_v3f(1, 2, 3)
    cloud.header.seq = 42
    cloud.reserved = 17
    objects = _vlink.ObjectArray()
    assert objects.create(2)
    obj = _vlink.ObjectArray.Object()
    obj.label = "original"
    assert objects.push_value(obj)
    objects.header.seq = 42
    objects.set_source_id("fusion")

    for source in (cloud, objects):
        wire = source.to_bytes()
        parsed = type(source)()
        assert parsed.from_bytes(wire)
        assert not parsed.is_owner()
        assert not parsed.deep_copy(parsed)
        try:
            wire.resize(4096)
            assert False, "failed self-copy must retain the borrowed input"
        except BufferError:
            pass

        old_wire = source.to_bytes()
        copied = type(source)()
        assert copied.from_bytes(old_wire)
        assert copied.deep_copy(parsed)
        assert copied.is_owner()
        assert copied.header.seq == 42
        assert copied.data() == parsed.data()
        assert old_wire.resize(4096)
        if isinstance(copied, _vlink.PointCloud):
            assert copied.reserved == 17
            assert copied.get_protocol_name_str() == parsed.get_protocol_name_str()
            assert copied.get_protocol_size_num() == parsed.get_protocol_size_num()
            assert copied.get_protocol_type_num() == parsed.get_protocol_type_num()
            assert copied.set_value_v3f(0, 4, 5, 6)
            assert parsed.get_value_v3f(0).x == 1
        else:
            assert copied.source_id() == "fusion"
            obj.label = "edited"
            assert copied.set_value(0, obj)
            assert parsed.get_value(0).label == "original"
        if isinstance(parsed, _vlink.PointCloud):
            parsed.clear(True)
        else:
            parsed.clear()
        assert wire.resize(4096)
        assert copied.is_valid()
        assert not copied.deep_copy(copied)
        assert copied.deep_copy(type(source)())
        assert not copied.is_valid()

    for source in (cloud, objects):
        assert source.resize(0)
        wire = source.to_bytes()
        first = type(source)()
        second = type(source)()
        assert first.from_bytes(wire)
        assert second.from_bytes(wire)
        assert first.deep_copy(second)
        assert second.deep_copy(first)
        assert first.header.seq == second.header.seq == 42
        assert wire.resize(4096)

    quantized = _vlink.PointCloud()
    assert quantized.create(2, 0x444, 0xAAA, "x,y,z", 10)
    assert quantized.push_value_v3f(1, 2, 3)
    borrowed = _vlink.PointCloud()
    assert borrowed.from_bytes(quantized.to_bytes())
    assert not borrowed.downsample(1)
    owned = _vlink.PointCloud()
    assert owned.deep_copy(borrowed)
    assert owned.downsample(1)

    print("[PASS] Zero-copy owned copy")


def test_zerocopy_point_cloud_compress():
    """Test PointCloud compression: int16 quantize + vertical layout round-trip."""
    pc = _vlink.PointCloud()
    size_num = (4 << 8) | (4 << 4) | 4
    type_num = (10 << 8) | (10 << 4) | 10
    # extent 10 -> XYZ in [-10, 10] stored as int16 (pack 12 -> 6); vertical -> SoA on the wire.
    assert pc.create(1000, size_num, type_num, "x,y,z", 10, False)
    assert pc.get_extent() == 10
    assert pc.get_vertical() is False
    pc.set_vertical(True)
    assert pc.get_vertical() is True
    assert pc.pack_size() == 6

    assert pc.push_value_v3f(1.234, -5.678, 9.012)
    qx, qy, qz = struct.unpack("hhh", pc.data()[:6])
    assert qx == _vlink.quantize.encode_int16(10.0, 1.234)
    assert qy == _vlink.quantize.encode_int16(10.0, -5.678)
    assert qz == _vlink.quantize.encode_int16(10.0, 9.012)

    v = pc.get_value_v3f(0)
    assert abs(v.x - 1.234) < 1e-3 and abs(v.y + 5.678) < 1e-3 and abs(v.z - 9.012) < 1e-3

    wire = pc.to_bytes()
    assert _vlink.PointCloud.check_valid(wire)

    rx = _vlink.PointCloud()
    assert rx.from_bytes(wire)
    assert rx.is_owner()
    assert rx.get_extent() == 10
    assert rx.get_vertical() is True
    v2 = rx.get_value_v3f(0)
    assert abs(v2.x - 1.234) < 1e-3 and abs(v2.y + 5.678) < 1e-3 and abs(v2.z - 9.012) < 1e-3
    assert wire.resize(1024 * 1024)

    rx.set_vertical(False)
    assert rx.get_vertical() is False
    wire2 = rx.to_bytes()
    rx2 = _vlink.PointCloud()
    assert rx2.from_bytes(wire2)
    assert rx2.get_vertical() is False
    v3 = rx2.get_value_v3f(0)
    assert abs(v3.x - 1.234) < 1e-3 and abs(v3.y + 5.678) < 1e-3 and abs(v3.z - 9.012) < 1e-3

    print("[PASS] PointCloud compression")


def test_zerocopy_proxy_data():
    """Test ProxyData create + serialise round-trip."""
    pd = _vlink.ProxyData()
    pd.set_control_id(99)
    pd.set_seq(123)
    pd.set_timestamp(1_700_000_000)
    pd.set_schema(int(_vlink.SchemaType.Raw))
    raw = _vlink.Bytes.from_bytes(b"hello-payload")
    pd.create(raw, "intra://test/proxy", "demo.RawBytes", int(_vlink.SchemaType.Raw), "host01")

    assert pd.is_valid()
    assert pd.url() == "intra://test/proxy"
    assert pd.ser() == "demo.RawBytes"
    assert pd.hostname() == "host01"
    assert pd.control_id() == 99
    assert pd.seq() == 123

    wire = pd.to_bytes()
    assert _vlink.ProxyData.check_valid(wire)

    pd2 = _vlink.ProxyData()
    assert pd2.from_bytes(wire)
    assert not pd2.is_owner()
    assert pd2.url() == "intra://test/proxy"
    assert pd2.ser() == "demo.RawBytes"
    assert pd2.hostname() == "host01"
    assert pd2.control_id() == 99

    print("[PASS] ProxyData")


def test_zerocopy_occupancy_grid():
    """Test OccupancyGrid create + serialise round-trip."""
    og = _vlink.OccupancyGrid()
    og.set_width(40)
    og.set_height(40)
    og.set_resolution(0.05)
    og.set_cell_type(_vlink.OccupancyGrid.CellType.Int8)
    og.set_default_value(-1)
    og.set_map_id("lvl_1")
    assert og.create(40 * 40)
    assert og.cell_size() == 1
    assert og.is_valid()

    wire = og.to_bytes()
    assert _vlink.OccupancyGrid.check_valid(wire)

    og2 = _vlink.OccupancyGrid()
    assert og2.from_bytes(wire)
    assert not og2.is_owner()
    assert og2.width() == 40
    assert og2.height() == 40
    assert og2.cell_type() == _vlink.OccupancyGrid.CellType.Int8
    assert og2.default_value() == -1
    assert og2.map_id() == "lvl_1"

    print("[PASS] OccupancyGrid")


def test_zerocopy_tensor():
    """Test Tensor shape + dtype + serialise round-trip."""
    t = _vlink.Tensor()
    t.set_name("image")
    t.set_layout("NCHW")
    t.set_dtype(_vlink.Tensor.DataType.Float32)
    t.set_shape([1, 3, 224, 224])
    expected_elements = 1 * 3 * 224 * 224
    assert t.rank() == 4
    assert t.num_elements() == expected_elements
    assert t.element_size() == 4
    assert t.create(expected_elements * 4)
    assert t.is_valid()

    wire = t.to_bytes()
    assert _vlink.Tensor.check_valid(wire)

    t2 = _vlink.Tensor()
    assert t2.from_bytes(wire)
    assert not t2.is_owner()
    assert t2.rank() == 4
    assert t2.num_elements() == expected_elements
    assert t2.shape() == [1, 3, 224, 224]
    assert t2.dtype() == _vlink.Tensor.DataType.Float32
    assert t2.name() == "image"
    assert t2.layout() == "NCHW"

    many_dims = _vlink.Tensor()
    many_dims.set_shape([1] * 300)
    assert many_dims.rank() == _vlink.Tensor.kMaxRank
    assert many_dims.shape() == [1] * _vlink.Tensor.kMaxRank

    print("[PASS] Tensor")


def test_zerocopy_object_array():
    """Test ObjectArray push + objects(i) + serialise round-trip."""
    arr = _vlink.ObjectArray()
    assert arr.create(8)
    arr.set_source_id("fusion")

    obj = _vlink.ObjectArray.Object()
    obj.label = "car"
    obj.position = [1.0, 2.0, 3.0]
    obj.size = [4.5, 1.8, 1.6]
    obj.yaw = 0.1
    obj.velocity = [8.5, 0.0, 0.0]
    obj.class_id = 1
    obj.track_id = 42
    obj.motion_state = _vlink.ObjectArray.MotionState.Moving
    obj.source_type = _vlink.ObjectArray.SourceType.Fusion
    assert arr.push_value(obj)
    assert arr.count() == 1

    wire = arr.to_bytes()
    assert _vlink.ObjectArray.check_valid(wire)

    arr2 = _vlink.ObjectArray()
    assert arr2.from_bytes(wire)
    assert not arr2.is_owner()
    assert arr2.count() == 1
    assert arr2.source_id() == "fusion"
    got = arr2.objects(0)
    assert got is not None
    assert got.label == "car"
    assert got.class_id == 1
    assert got.track_id == 42
    assert got.motion_state == _vlink.ObjectArray.MotionState.Moving
    pos = got.position
    assert abs(pos[0] - 1.0) < 1e-6 and abs(pos[1] - 2.0) < 1e-6 and abs(pos[2] - 3.0) < 1e-6

    print("[PASS] ObjectArray")


def test_zerocopy_message_parser():
    """Test unified zero-copy metadata and indexed-field parsing."""
    arr = _vlink.ObjectArray()
    arr.header.frame_id = "fusion_map"
    arr.header.time_meas = (1 << 53) + 17
    assert arr.create(1)

    obj = _vlink.ObjectArray.Object()
    obj.label = "pedestrian"
    obj.position = [1.25, -2.5, 0.75]
    obj.track_id = 42
    assert arr.push_value(obj)

    wire = arr.to_bytes()
    replacement_wire = arr.to_bytes()
    parser = _vlink.ZeroCopyMessageParser()
    parser_type = _vlink.ZeroCopyMessageParser.Type.ObjectArray

    wire_box = (wire, replacement_wire)

    wire_refcount = sys.getrefcount(wire_box[0])
    replacement_refcount = sys.getrefcount(wire_box[1])

    assert parser.parse_type(parser_type, wire)
    assert sys.getrefcount(wire_box[0]) == wire_refcount + 1
    assert parser.valid
    assert parser.type == parser_type
    assert parser.value("header.frame_id") == "fusion_map"
    assert parser.value("header.time_meas") == (1 << 53) + 17
    assert parser.collection_size("data") == 1
    assert parser.value_at("data", 0, "label") == "pedestrian"
    assert abs(parser.value_at("data", 0, "position_x") - 1.25) < 1e-9
    assert parser.value_at("data", 0, "track_id") == 42
    assert parser.value_at("data", 1, "label") is None
    assert parser.value("missing") is None

    fields = {field.name: field for field in parser.fields()}
    element_fields = {field.name: field for field in parser.element_fields("data")}
    assert "header.frame_id" in fields
    assert fields["header.time_meas"].is_time
    assert not fields["header.time_meas"].is_bool
    assert fields["header.time_meas"].enum_kind == _vlink.ZeroCopyMessageParser.EnumKind.NoEnum
    assert "track_id" in element_fields
    assert parser.value_at("data", 0, element_fields["track_id"]) == 42
    assert parser.value_at("data", 1, element_fields["track_id"]) is None
    assert hasattr(element_fields["track_id"], "storage_size")
    assert hasattr(element_fields["track_id"], "byte_offset")
    assert hasattr(element_fields["track_id"], "element_index")

    try:
        wire.clear()
        assert False, "wire.clear() should fail while ZeroCopyMessageParser pins the input"
    except BufferError:
        pass
    assert parser.valid

    assert parser.parse_type(parser_type, replacement_wire)
    gc.collect()
    assert sys.getrefcount(wire_box[0]) == wire_refcount
    assert sys.getrefcount(wire_box[1]) == replacement_refcount + 1
    wire.clear()

    detected = _vlink.ZeroCopyMessageParser.detect_type("vlink::zerocopy::ObjectArray")
    assert detected == parser_type
    assert _vlink.ZeroCopyMessageParser.type_name(detected) == "ObjectArray"

    parser.clear()
    gc.collect()
    assert not parser.valid
    assert parser.type == _vlink.ZeroCopyMessageParser.Type.Unknown
    assert parser.value("header.frame_id") is None
    assert sys.getrefcount(wire_box[1]) == replacement_refcount
    replacement_wire.clear()

    print("[PASS] ZeroCopyMessageParser")


def test_zerocopy_audio_frame():
    """Test AudioFrame create + serialise round-trip."""
    af = _vlink.AudioFrame()
    af.set_sample_rate(48000)
    af.set_num_channels(2)
    af.set_num_samples(960)
    af.set_bit_depth(16)
    af.set_format(_vlink.AudioFrame.Format.PcmS16)
    af.set_layout(_vlink.AudioFrame.Layout.Interleaved)
    af.set_codec("PCM")
    af.set_language("en")
    assert af.create(960 * 2 * 2)
    assert af.is_valid()

    wire = af.to_bytes()
    assert _vlink.AudioFrame.check_valid(wire)

    af2 = _vlink.AudioFrame()
    assert af2.from_bytes(wire)
    assert not af2.is_owner()
    assert af2.sample_rate() == 48000
    assert af2.num_channels() == 2
    assert af2.format() == _vlink.AudioFrame.Format.PcmS16
    assert af2.layout() == _vlink.AudioFrame.Layout.Interleaved
    assert af2.codec() == "PCM"
    assert af2.language() == "en"

    print("[PASS] AudioFrame")



def test_zerocopy_fast_buffer():
    """Test owned metadata, host serialization and parser fields without a GPU plugin."""
    source = _vlink.FastBuffer()
    content = _vlink.Bytes.from_bytes(b"fast-buffer-data")
    metadata = _vlink.Bytes.from_bytes(b"tensor:u8:16")
    assert source.create(content.size())
    assert source.copy_from_host(content)
    assert source.set_metadata(metadata)
    source.reserved = 1
    source.reserved2 = 2
    assert source.memory_type() == _vlink.FastBuffer.MemoryType.Host

    retained = _vlink.FastBuffer()
    assert retained.shallow_copy(source)
    source.clear()
    assert retained.get_metadata() == b"tensor:u8:16"
    wire = retained.to_bytes()
    assert wire.size() == retained.get_serialized_size()
    assert wire.size() == 100 + content.size() + metadata.size()
    parser = _vlink.ZeroCopyMessageParser()
    assert parser.parse("vlink::zerocopy::FastBuffer", wire)
    assert parser.value("storage") == 2
    assert parser.value("memory_type") == 1
    assert parser.collection_size("reserved") == 0
    assert parser.value("reserved2") == 2
    assert parser.value("reserved3") is None
    assert parser.value("reserved[2]") is None

    restored = _vlink.FastBuffer()
    assert restored.from_bytes(wire)
    retained.clear()
    parser.clear()
    wire.clear()
    result = _vlink.Bytes()
    assert restored.copy_to_host(result)
    assert result.to_bytes() == b"fast-buffer-data"
    assert restored.get_metadata() == b"tensor:u8:16"
    assert restored.reserved == 1
    assert restored.reserved2 == 2
    assert "memory_type=1" in repr(restored)

    pool = _vlink.FastBufferPool()
    assert not pool.create(0, 1)
    assert pool.create(16, 2)
    assert pool.depth() == 2 and pool.size() == 16
    first = _vlink.FastBuffer()
    second = _vlink.FastBuffer()
    third = _vlink.FastBuffer()
    assert pool.acquire(first) and pool.acquire(second)
    assert first.address() != second.address()
    assert not pool.acquire(third)
    first_address = first.address()
    first.clear()
    assert pool.acquire(third)
    assert third.address() == first_address
    pool.clear()
    assert pool.depth() == 0 and third.is_valid()
    third.clear()
    print("[PASS] FastBuffer")


def test_time_synchronizer():
    """Test multi-channel TimeSynchronizer (Exact & Approximate, zerocopy & Subscriber.bind)."""
    # 1. Approximate 3-channel fusion: CameraFrame + PointCloud + dict IMU
    matched = []
    sync = _vlink.TimeSynchronizer(
        3,
        queue_size=16,
        max_interval_ns=15_000_000,
        policy=_vlink.TimeSyncPolicy.Approximate,
        callback=lambda cam, pc, imu: matched.append((cam, pc, imu)),
    )
    assert sync.get_channel_count() == 3
    assert sync.get_queue_size() == 16
    assert sync.get_policy() == _vlink.TimeSyncPolicy.Approximate
    assert sync.empty()

    cam1 = _vlink.CameraFrame()
    cam1.header.time_meas = 99_000_000
    cam1.set_width(4)
    cam1.set_height(4)
    cam1.set_format(_vlink.CameraFrame.Format.Nv12)
    assert cam1.create(24)

    pc1 = _vlink.PointCloud()
    pc1.header.time_meas = 101_000_000
    size_num = (4 << 8) | (4 << 4) | 4
    type_num = (10 << 8) | (10 << 4) | 10
    assert pc1.create(2, size_num, type_num, "x,y,z")

    cam2 = _vlink.CameraFrame()
    cam2.header.time_meas = 132_000_000
    cam2.set_width(4)
    cam2.set_height(4)
    cam2.set_format(_vlink.CameraFrame.Format.Nv12)
    assert cam2.create(24)

    for ts_ms in range(0, 115, 5):
        sync.push(2, {"timestamp": ts_ms * 1_000_000, "az": 9.8})

    sync.push(0, cam1)
    sync.push(1, pc1)
    assert len(matched) == 0
    sync.push(0, cam2)
    assert len(matched) == 1

    out_cam, out_pc, out_imu = matched[0]
    # Owned zero-copy objects are retained by reference without copying payload bytes.
    assert out_cam is cam1
    assert out_pc is pc1
    assert out_imu["timestamp"] == 100_000_000
    assert sync.get_stats().matched == 1
    assert sync.get_stats().dropped > 0

    # 2. Both policies across the inline and overflow paths
    for count, policy in ((5, _vlink.TimeSyncPolicy.Exact), (17, _vlink.TimeSyncPolicy.Exact),
                          (9, _vlink.TimeSyncPolicy.Approximate)):
        cfg = _vlink.TimeSynchronizer.Config(policy, 8, 0)
        matched = []
        multi = _vlink.TimeSynchronizer(count, cfg, lambda *items: matched.append(items))
        for ch in range(count):
            multi.push(ch, 500_000, ch)
        assert matched == [tuple(range(count))]

    borrowed = _vlink.CameraFrame()
    assert cam1.fill_data(b"x" * 24)
    assert borrowed.from_bytes(cam1.to_bytes())
    assert not borrowed.is_owner()
    retained = []
    pair = _vlink.TimeSynchronizer(2, callback=lambda left, right: retained.append(left))
    assert pair.push(0, 1, borrowed)
    borrowed.clear()
    assert pair.push(1, 1, "right")
    assert retained[0].is_owner() and retained[0].data() == b"x" * 24

    empty = _vlink.ObjectArray()
    assert empty.create(1)
    empty.header.time_meas = 123
    view = _vlink.ObjectArray()
    assert view.from_bytes(empty.to_bytes()) and not view.is_owner()
    assert pair.push(0, view)
    view.clear()
    assert pair.push(1, 123, "right")
    assert retained[-1].header.time_meas == 123

    proxy = _vlink.ProxyData()
    for payload in (b"", b"data"):
        proxy.create(_vlink.Bytes.from_bytes(payload), "intra://time_sync/raw", "Bytes")
        assert pair.push(0, 124, proxy.raw())
        proxy.clear()
        assert pair.push(1, 124, "right")
        assert retained[-1].to_bytes() == payload

    pair.set_timestamp_extractor(1, lambda value: value)
    for stamp, error in ((True, TypeError), (1.5, TypeError), (-1, ValueError), (1 << 64, ValueError)):
        for args in ((0, {"timestamp": stamp}), (0, stamp, "left"), (1, stamp)):
            try:
                pair.push(*args)
                raise AssertionError("expected invalid timestamp rejection")
            except error:
                pass
    assert pair.empty()

    # 3. Direct bind() with live intra Subscribers + custom timestamp extractor
    synced_packets = []
    ev = threading.Event()
    sub_sync = _vlink.TimeSynchronizer(2, queue_size=8, max_interval_ns=5_000)
    sub_sync.set_timestamp_extractor(0, lambda data: struct.unpack("<Q", data[:8])[0])
    sub_sync.set_timestamp_extractor(1, lambda data: struct.unpack("<Q", data[:8])[0])
    sub_sync.set_inter_message_lower_bound(0, 20_000)
    sub_sync.set_callback(lambda a, b: (synced_packets.append((a[8:], b[8:])), ev.set()))

    class Source:
        callback = None

        def listen(self, callback):
            if self.callback is not None:
                return False
            self.callback = callback
            return True

    stale = Source()
    assert not sub_sync.bind(stale, stale)
    sub_a = _make_node(_vlink.Subscriber, "intra://py_test/time_sync_a")
    sub_b = _make_node(_vlink.Subscriber, "intra://py_test/time_sync_b")
    assert sub_sync.bind(sub_a, sub_b)
    stale.callback(struct.pack("<Q", 100_000))
    assert sub_sync.empty()

    pub_a = _make_node(_vlink.Publisher, "intra://py_test/time_sync_a")
    pub_b = _make_node(_vlink.Publisher, "intra://py_test/time_sync_b")
    pub_a.wait_for_subscribers(timeout_ms=2000)
    pub_b.wait_for_subscribers(timeout_ms=2000)

    pub_a.publish(struct.pack("<Q", 100_000) + b"cam")
    pub_b.publish(struct.pack("<Q", 101_000) + b"lidar")
    assert ev.wait(timeout=2.0)
    assert synced_packets == [(b"cam", b"lidar")]

    pub_a.deinit()
    pub_b.deinit()
    sub_sync.clear()
    assert sub_sync.empty()
    ref = weakref.ref(sub_sync)
    del sub_sync
    assert ref() is None
    sub_a.deinit()
    sub_b.deinit()

    # 4. Frame microsecond-to-nanosecond conversion and negative timestamp rejection
    frame_matched = []
    frame_sync = _vlink.TimeSynchronizer(
        2, queue_size=4, max_interval_ns=5_000_000, callback=lambda f, c: frame_matched.append((f.timestamp, c))
    )
    bad_frame = _vlink.Frame()
    bad_frame.timestamp = -1
    try:
        frame_sync.push(0, bad_frame)
        raise AssertionError("expected ValueError for negative Frame.timestamp")
    except ValueError:
        pass

    good_frame = _vlink.Frame()
    good_frame.timestamp = 100_000  # 100,000 us == 100,000,000 ns
    frame_sync.push(0, good_frame)
    frame_sync.push(1, 102_000_000, "rhs")
    assert frame_sync.flush() == 1
    assert frame_matched == [(100_000, "rhs")]

    class Sample:
        stamps = iter([123, 456])

        @property
        def timestamp(self):
            return next(self.stamps)

    class PartialHeader:
        time_meas = 0

    class HeaderSample:
        header = PartialHeader()

    exact = _vlink.TimeSynchronizer(2, policy=_vlink.TimeSyncPolicy.Exact)
    assert exact.push(0, HeaderSample())
    assert exact.push(1, 0, "rhs")
    PartialHeader.timestamp = 123
    assert exact.push(0, HeaderSample())
    assert exact.push(1, 123, "rhs")

    def unexpected_access(self):
        raise RuntimeError("unexpected time_pub access")

    PartialHeader.time_meas = 999
    PartialHeader.time_pub = property(unexpected_access)
    assert exact.push(0, HeaderSample())
    assert exact.push(1, 999, "rhs")
    assert exact.get_stats().matched == 3

    sample = Sample()
    assert frame_sync.push(0, sample)
    assert next(sample.stamps) == 456
    try:
        frame_sync.push(0, sample)
        raise AssertionError("expected timestamp getter to raise StopIteration")
    except StopIteration:
        pass
    frame_sync.clear()

    def replace_callback(_left, _right):
        frame_sync.set_callback(
            lambda a, b, owner=frame_sync: frame_matched.append((a, b, owner.get_stats().matched))
        )
        raise RuntimeError("sync callback failed")

    frame_sync.set_callback(replace_callback)
    payload_ref = weakref.ref(sample)
    frame_sync.push(0, 1, sample)
    del sample
    try:
        frame_sync.push(1, 1, "right")
        raise AssertionError("expected callback failure")
    except RuntimeError as exc:
        assert str(exc) == "sync callback failed"
    assert payload_ref() is None
    frame_sync.push(0, 2, "next")
    frame_sync.push(1, 2, "pair")
    assert frame_matched[-1] == ("next", "pair", 3)
    ref = weakref.ref(frame_sync)
    del frame_sync
    gc.collect()
    assert ref() is None
    print("[PASS] TimeSynchronizer")


def test_clock():
    """Test pluggable simulation Clock driving Timer, WheelTimer and BagReader."""
    try:
        _vlink.Clock.use_system_clock()
        assert _vlink.Clock.get_mode() == _vlink.ClockMode.System
        assert not _vlink.Clock.is_sim_active()
        assert not _vlink.Clock.is_paused()
        assert _vlink.Clock.get_rate() == 1.0
        assert not _vlink.Clock.load_plugin("")

        _vlink.Clock.use_sim_clock(0, 1.0, True)
        assert _vlink.Clock.get_mode() == _vlink.ClockMode.Sim
        assert _vlink.Clock.is_sim_active()
        assert _vlink.Clock.is_paused()
        assert _vlink.Clock.now_ns() == _vlink.Clock.system_now_ns() == 0
        assert _vlink.Clock.steady_now_ns() > 0
        assert _vlink.Clock.set_rate(0.0)
        assert _vlink.Clock.resume()
        assert not _vlink.Clock.is_paused()
        _vlink.Clock.notify_all()
        assert _vlink.Clock.pause()
        assert _vlink.Clock.set_rate(1.0)

        loop = _vlink.MessageLoop()
        assert not loop.is_sim_lock()
        loop.set_sim_lock(True)
        assert loop.is_sim_lock()
        assert loop.async_run()

        steady_loop = _vlink.MessageLoop()
        assert not steady_loop.is_sim_lock()
        assert steady_loop.async_run()
        steady_ev = threading.Event()
        steady_timer = _vlink.Timer(steady_loop, 15, 1, steady_ev.set)
        steady_timer.start()
        assert steady_ev.wait(timeout=1.0)
        steady_timer.stop()
        steady_loop.quit()
        steady_loop.wait_for_quit()
        fired = []
        ev = threading.Event()
        timer = _vlink.Timer(loop, 50, 2, lambda: (fired.append(_vlink.Clock.now_ns()), len(fired) == 2 and ev.set()))
        timer.set_strict(True)
        timer.start()
        assert timer.is_active()

        wheel = _vlink.WheelTimer(32, 10)
        wheel_ev = threading.Event()
        wheel.start()
        wheel.add(60, lambda _k: wheel_ev.set())

        time.sleep(0.02)
        assert len(fired) == 0
        assert not wheel_ev.is_set()

        assert _vlink.Clock.advance_ns(100_000_000)
        assert ev.wait(timeout=1.0)
        assert wheel_ev.wait(timeout=1.0)
        assert len(fired) == 2

        epoch_before = _vlink.Clock.get_epoch()
        assert _vlink.Clock.set_now_ns(10_000_000)
        assert _vlink.Clock.get_epoch() > epoch_before

        wheel.stop()
        timer.stop()
        loop.quit()
        loop.wait_for_quit()

        with tempfile.TemporaryDirectory() as tmpdir:
            bag_file = f"{tmpdir}/sim_clock.vcap"
            _vlink.Clock.use_sim_clock(2_000_000_000, 1.0, True)
            wcfg = _vlink.BagWriter.Config()
            wcfg.sync_mode = True
            wcfg.start_timestamp = _vlink.BagWriter.Config.EPOCH_START
            writer = _vlink.BagWriter.create(bag_file, wcfg)
            for idx in range(2):
                frame = _vlink.Frame()
                frame.timestamp = -1
                frame.url = "intra://py_test/clock_bag"
                frame.ser_type = "Bytes"
                frame.schema_type = _vlink.SchemaType.Raw
                frame.action_type = _vlink.ActionType.Publish
                frame.data = bytes([idx])
                assert writer.push(frame) >= 0
                if idx == 0:
                    _vlink.Clock.advance_ns(40_000_000)
            writer.close()
            assert not writer.fail()

            _vlink.Clock.use_system_clock()
            reader = _vlink.BagReader.create(bag_file)
            try:
                frames_seen = []
                done_ev = threading.Event()
                reader.register_output_callback(lambda f: frames_seen.append(f.timestamp))
                reader.register_finish_callback(lambda _interrupted: done_ev.set())
                assert reader.async_run()
                rcfg = _vlink.BagReader.Config()
                rcfg.force_delay = 0
                rcfg.auto_quit = True
                reader.set_drive_clock(True)
                reader.play(rcfg)
                assert done_ev.wait(timeout=2.0)
                assert reader.wait_for_quit(2000)
                assert len(frames_seen) == 2
                assert _vlink.Clock.get_mode() == _vlink.ClockMode.Sim
                assert reader.has_start_timestamp()
                assert reader.get_info().start_timestamp == 0
                assert _vlink.Clock.now_ns() == 40_000_000
            finally:
                reader.quit(True)
                reader.wait_for_quit(2000)
                reader = None
    finally:
        _vlink.Clock.use_system_clock()

    print("[PASS] Clock")


if __name__ == "__main__":
    _vlink.Logger.init("py_test")
    print(f"VLink Python Bindings Test - v{_vlink.VERSION}")
    print("=" * 50)

    test_bytes()
    test_uuid()
    test_pubsub()
    test_rpc()
    test_field()
    test_message_loop()
    test_thread_pool()
    test_utils()
    test_quantize()
    test_qos()
    test_zerocopy_header()
    test_zerocopy_raw_data()
    test_zerocopy_camera_frame()
    test_zerocopy_point_cloud()
    test_zerocopy_python_ownership_guards()
    test_proxy_raw_storage_lifetime()
    test_zerocopy_owned_copy()
    test_zerocopy_point_cloud_compress()
    test_zerocopy_proxy_data()
    test_zerocopy_occupancy_grid()
    test_zerocopy_tensor()
    test_zerocopy_object_array()
    test_zerocopy_message_parser()
    test_zerocopy_audio_frame()
    test_zerocopy_fast_buffer()
    test_time_synchronizer()
    test_clock()

    print("=" * 50)
    print("ALL TESTS PASSED!")
