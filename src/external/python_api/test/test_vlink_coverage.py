#!/usr/bin/env python3
"""Coverage test for VLink Python bindings.

Targets binding surface NOT exercised by test_vlink.py / test_vlink_full.py:
  * Node __repr__ output for plain and Security* variants
  * SpinLock (lock/try_lock/unlock + context manager)
  * CpuProfiler + CpuProfilerGuard
  * MemoryPool direct API (Config/TierStats/OversizedStats/clear/trim/global_instance)
  * MultiLoop construction
  * Logger level setters + file_handler + is_busy
  * Helpers leftover: to_int/to_long/format_milliseconds/format_file_size/format_rate_size/
                       split/split_any/get_hash_code
  * Quantize helper submodule visibility and int16 path
  * Utils leftover: get_app_dir/get_app_name/get_env/set_env/unset_env/yield_cpu/
                    try_release_sys_memory/set_thread_priority/set_thread_stick/
                    set_console_utf8_output/get_all_ipv6_address/get_interface_name_by_ipv4
  * Bytes leftover: from_string/init_memory_pool guard/__getitem__ positive/negative bounds/
                    convert_to_hex_str (static)/__bytes__/copy via deep_copy_self
  * ElapsedTimer extra ctors + restart + get_cpu_timestamp
  * DeadlineTimer set_deadline + has_expired
  * ThreadPool set_name/get_name/get_task_count/is_in_work_thread
  * Process get_max_buffer_size/set_max_buffer_size/get_pid+is_running
  * Bytes::Bytes(loan) is_loaned helpers / capacity / clear / __bool__
"""

import os
import subprocess
import sys
import threading
import time
import tempfile
from pathlib import Path

os.environ["VLINK_DISCOVERY_DISABLE"] = "1"

import vlink as _vlink  # type: ignore

assert getattr(_vlink, "__backend__", None) == "nanobind"


def test_node_repr_uses_python_class_name():
    """Verify __repr__ shows the correct class name (regression for Security* variants)."""
    pub = _vlink.Publisher("intra://test/repr_pub", auto_init=False)
    pub.set_discovery_enabled(False)
    pub.init()
    assert repr(pub).startswith("Publisher(")
    pub.deinit()

    sub = _vlink.Subscriber("intra://test/repr_sub", auto_init=False)
    sub.set_discovery_enabled(False)
    sub.init()
    assert repr(sub).startswith("Subscriber(")
    sub.deinit()

    setter = _vlink.Setter("intra://test/repr_setter", auto_init=False)
    setter.set_discovery_enabled(False)
    setter.init()
    assert repr(setter).startswith("Setter(")
    setter.deinit()

    getter = _vlink.Getter("intra://test/repr_getter", auto_init=False)
    getter.set_discovery_enabled(False)
    getter.init()
    assert repr(getter).startswith("Getter(")
    getter.deinit()

    srv = _vlink.Server("intra://test/repr_srv", auto_init=False)
    srv.set_discovery_enabled(False)
    srv.init()
    assert repr(srv).startswith("Server(")
    srv.deinit()

    cli = _vlink.Client("intra://test/repr_cli", auto_init=False)
    cli.set_discovery_enabled(False)
    cli.init()
    assert repr(cli).startswith("Client(")
    cli.deinit()

    ffs = _vlink.FireForgetServer("intra://test/repr_ffs", auto_init=False)
    ffs.set_discovery_enabled(False)
    ffs.init()
    assert repr(ffs).startswith("FireForgetServer(")
    ffs.deinit()

    ffc = _vlink.FireForgetClient("intra://test/repr_ffc", auto_init=False)
    ffc.set_discovery_enabled(False)
    ffc.init()
    assert repr(ffc).startswith("FireForgetClient(")
    ffc.deinit()

    cfg = _vlink.SecurityConfig()
    cfg.key = "coverage-key"

    sec_pub = _vlink.SecurityPublisher("shm://test/repr_sec_pub", cfg, auto_init=False)
    assert repr(sec_pub).startswith("SecurityPublisher(")

    sec_sub = _vlink.SecuritySubscriber("shm://test/repr_sec_sub", cfg, auto_init=False)
    assert repr(sec_sub).startswith("SecuritySubscriber(")

    sec_srv = _vlink.SecurityServer("shm://test/repr_sec_srv", cfg, auto_init=False)
    assert repr(sec_srv).startswith("SecurityServer(")

    sec_cli = _vlink.SecurityClient("shm://test/repr_sec_cli", cfg, auto_init=False)
    assert repr(sec_cli).startswith("SecurityClient(")

    sec_ffs = _vlink.SecurityFireForgetServer("shm://test/repr_sec_ffs", cfg, auto_init=False)
    assert repr(sec_ffs).startswith("SecurityFireForgetServer(")

    sec_ffc = _vlink.SecurityFireForgetClient("shm://test/repr_sec_ffc", cfg, auto_init=False)
    assert repr(sec_ffc).startswith("SecurityFireForgetClient(")

    sec_set = _vlink.SecuritySetter("shm://test/repr_sec_set", cfg, auto_init=False)
    assert repr(sec_set).startswith("SecuritySetter(")

    sec_get = _vlink.SecurityGetter("shm://test/repr_sec_get", cfg, auto_init=False)
    assert repr(sec_get).startswith("SecurityGetter(")

    print("[PASS] Node __repr__ for plain and Security* variants")


def test_spin_lock():
    sl = _vlink.SpinLock()
    sl.lock()
    sl.unlock()

    assert sl.try_lock() is True
    sl.unlock()

    # Keep a possible GIL deadlock contained so a regression fails by timeout
    # instead of hanging the complete test process.
    contention_check = """
import threading
import time
import vlink

lock = vlink.SpinLock()
lock.lock()
acquired = threading.Event()

def wait_for_lock():
    lock.lock()
    acquired.set()
    lock.unlock()

waiter = threading.Thread(target=wait_for_lock)
waiter.start()
time.sleep(0.02)
lock.unlock()
waiter.join(timeout=1.0)
assert acquired.is_set()
"""
    subprocess.run(
        [sys.executable, "-c", contention_check],
        check=True,
        capture_output=True,
        text=True,
        timeout=3.0,
    )

    fired = []
    with sl as guarded:
        assert guarded is sl
        fired.append(1)
    assert fired == [1]
    assert sl.try_lock() is True
    sl.unlock()

    print("[PASS] SpinLock lock/try_lock/unlock + context manager")


def test_cpu_profiler():
    profiler = _vlink.CpuProfiler()
    profiler.begin()
    for _ in range(1000):
        pass
    profiler.end()
    profiler.get()
    profiler.restart()

    assert isinstance(_vlink.CpuProfiler.is_global_enabled(), bool)

    with profiler as entered:
        assert entered is profiler
        time.sleep(0.001)

    guard = _vlink.CpuProfilerGuard(profiler)
    del guard
    print("[PASS] CpuProfiler + CpuProfilerGuard")


def test_memory_pool_direct():
    cfg = _vlink.MemoryPool.get_default_config()
    assert cfg.prealloc in (True, False)
    assert isinstance(cfg.tiers, list)

    pool = _vlink.MemoryPool()
    tier_count = pool.get_tier_count()
    assert tier_count >= 0

    stats_list = pool.get_stats()
    assert isinstance(stats_list, list)
    assert len(stats_list) == tier_count
    for stats in stats_list:
        assert stats.max_size >= 0
        assert stats.blocks_per_chunk >= 0
        assert stats.in_use_blocks >= 0
        assert stats.chunk_count >= 0
        assert stats.hit_count >= 0
        assert stats.deallocate_count >= 0
        assert stats.upstream_alloc_count >= 0
        assert stats.upstream_alloc_bytes >= 0

    oversized = pool.get_oversized_stats()
    assert oversized.alloc_count >= 0
    assert oversized.alloc_bytes >= 0
    assert oversized.dealloc_count >= 0

    pool.reset_stats()
    pool.trim()
    pool.clear()

    pool_lv = _vlink.MemoryPool(1, prealloc=False)
    assert pool_lv.get_tier_count() >= 0

    pool_cfg = _vlink.MemoryPool(cfg)
    assert pool_cfg.get_tier_count() >= 0

    global_pool = _vlink.MemoryPool.global_instance()
    assert global_pool is not None
    assert global_pool.get_tier_count() >= 0

    assert _vlink.MemoryPool.kBlockAlignment > 0
    print("[PASS] MemoryPool direct (config/stats/global/clear/trim)")


def test_memory_pool_tier_config():
    tier = _vlink.MemoryPool.Tier(64, 16)
    assert tier.max_size == 64
    assert tier.blocks_per_chunk == 16

    cfg = _vlink.MemoryPool.Config()
    assert cfg.batch_size == 16
    assert cfg.lazy_scale is False
    cfg.tiers = [tier]
    cfg.prealloc = False
    cfg.batch_size = 1
    cfg.lazy_scale = True
    pool = _vlink.MemoryPool(cfg)
    assert pool.get_tier_count() == 1
    s = pool.get_stats()
    assert len(s) == 1
    assert s[0].max_size == 64
    assert s[0].blocks_per_chunk == 16
    print("[PASS] MemoryPool Tier/Config build")


def test_multi_loop():
    loop = _vlink.MultiLoop(2)
    assert isinstance(loop, _vlink.MessageLoop)
    loop.set_name("py_multi")
    assert loop.get_name() == "py_multi"
    assert loop.get_pending_worker_tasks() == 0

    done = threading.Event()
    counter = [0]
    lock = threading.Lock()

    def task():
        with lock:
            counter[0] += 1

        if counter[0] >= 4:
            done.set()

    loop.async_run()
    for _ in range(4):
        loop.post_task(task)
    done.wait(2.0)
    assert counter[0] >= 4

    loop.quit()
    loop.wait_for_quit(2000)

    loop2 = _vlink.MultiLoop(2, _vlink.MessageLoopType.Lockfree)
    assert loop2.get_type() == _vlink.MessageLoopType.Lockfree
    print("[PASS] MultiLoop")


def test_logger_levels_and_file_handler():
    orig_console = _vlink.Logger.get_console_level()
    _vlink.Logger.set_console_level(_vlink.LogLevel.Debug)
    assert _vlink.Logger.get_console_level() == _vlink.LogLevel.Debug
    _vlink.Logger.set_console_level(orig_console)

    orig_file = _vlink.Logger.get_file_level()
    _vlink.Logger.set_file_level(_vlink.LogLevel.Warn)
    assert _vlink.Logger.get_file_level() == _vlink.LogLevel.Warn
    _vlink.Logger.set_file_level(orig_file)

    assert isinstance(_vlink.Logger.is_busy(), bool)

    captured = []

    _vlink.Logger.register_file_handler(lambda lv, msg: captured.append((lv, msg)))
    _vlink.log_warn("file-handler-test-message")
    _vlink.Logger.flush()
    for _ in range(20):
        if captured:
            break

        time.sleep(0.01)
    _vlink.Logger.register_file_handler(None)

    inst = _vlink.Logger.get()
    assert inst is not None
    print("[PASS] Logger levels + file handler + is_busy + get")


def test_helpers_leftover():
    assert _vlink.helpers.to_int("42") == 42
    assert _vlink.helpers.to_int("not-a-number", 99) == 99

    assert _vlink.helpers.to_long("12345678901") == 12345678901
    assert _vlink.helpers.to_long("nope", 7) == 7

    assert isinstance(_vlink.helpers.format_milliseconds(125000, show_millis=True), str)
    assert isinstance(_vlink.helpers.format_milliseconds(125000, show_millis=False), str)

    assert isinstance(_vlink.helpers.format_file_size(1536), str)
    assert isinstance(_vlink.helpers.format_rate_size(1024 * 1024), str)

    parts = _vlink.helpers.split("a,b,c,d", ",")
    assert parts == ["a", "b", "c", "d"]
    assert _vlink.helpers.split("a,b,c") == ["a", "b", "c"]

    filter_parts = _vlink.helpers.split_any(" 192.168.1.1,10.0.0.2  172.16.0.1 ")
    assert filter_parts == ["192.168.1.1", "10.0.0.2", "172.16.0.1"]
    assert _vlink.helpers.split_any("a;b,c") == ["a;b", "c"]
    assert _vlink.helpers.split_any("a|b/c", "|/") == ["a", "b", "c"]
    assert _vlink.helpers.split_any(" a,b c ", "") == ["a,b c"]

    filter_view_parts = _vlink.helpers.split_any_view("192.168.1.1|10.0.0.2,172.16.0.1")
    assert filter_view_parts == ["192.168.1.1|10.0.0.2", "172.16.0.1"]
    assert _vlink.helpers.split_any_view("a;b,c") == ["a;b", "c"]
    assert _vlink.helpers.split_any_view(" \t\r\n ") == []
    assert _vlink.helpers.split_any_view("a|b/c", "|/") == ["a", "b", "c"]
    assert _vlink.helpers.split_any_view(" a,b c ", "") == ["a,b c"]

    h = _vlink.helpers.get_hash_code("vlink")
    assert isinstance(h, int) and h > 0

    assert _vlink.helpers.has_startwith("prefix-x", "prefix")
    assert _vlink.helpers.has_endwith("x-suffix", "suffix")
    assert _vlink.helpers.trim_string_view("  view  ") == "view"
    print("[PASS] Helpers leftover (to_int/to_long/format_*/split/split_any/get_hash_code)")


def test_quantize_submodule():
    assert hasattr(_vlink, "quantize")
    assert _vlink.quantize.encode_int16(-10.0, 10.0, 0.0) == 0
    assert _vlink.quantize.encode_int16(-10.0, 10.0, 10.0) == 32767
    assert abs(_vlink.quantize.decode_int16(-10.0, 10.0, 32767) - 10.0) < 1e-6
    assert _vlink.quantize.encode_int16(10.0, 10.0) == 32767
    assert abs(_vlink.quantize.decode_int16(10.0, 32767) - 10.0) < 1e-6
    print("[PASS] Quantize submodule")


def test_utils_leftover():
    assert isinstance(_vlink.utils.get_app_dir(), str)
    assert isinstance(_vlink.utils.get_app_name(), str)
    assert isinstance(_vlink.utils.get_host_name(), str)
    assert isinstance(_vlink.utils.get_pid_str(), str)
    assert isinstance(_vlink.utils.get_tmp_dir(), str)

    _vlink.utils.set_env("VLINK_PY_TEST_VAR", "hello", True)
    assert _vlink.utils.get_env("VLINK_PY_TEST_VAR", "fallback") == "hello"
    _vlink.utils.unset_env("VLINK_PY_TEST_VAR")
    assert _vlink.utils.get_env("VLINK_PY_TEST_VAR", "fallback") == "fallback"

    _vlink.utils.yield_cpu()
    _vlink.utils.try_release_sys_memory()
    _vlink.utils.set_console_utf8_output()

    # Best-effort: these may return False without permissions or on unsupported platforms.
    thread_results = []

    def configure_thread():
        thread_results.append(_vlink.utils.set_thread_priority(0))
        thread_results.append(_vlink.utils.set_thread_stick(0x1))

    worker = threading.Thread(target=configure_thread)
    worker.start()
    worker.join()
    assert len(thread_results) == 2 and all(isinstance(result, bool) for result in thread_results)

    addrs6 = _vlink.utils.get_all_ipv6_address()
    assert isinstance(addrs6, list)

    addrs4 = _vlink.utils.get_all_ipv4_address()
    assert isinstance(addrs4, list)
    if addrs4:
        name = _vlink.utils.get_interface_name_by_ipv4(addrs4[0])
        assert isinstance(name, str)

    print("[PASS] Utils leftover (env/yield/threads/network/console)")


def test_bytes_leftover():
    s = _vlink.Bytes.from_string("hello")
    assert s.to_string() == "hello"
    assert s.size() == 5

    raw = _vlink.Bytes.from_bytes(b"\xde\xad\xbe\xef")
    assert _vlink.Bytes.convert_to_hex_str(raw) in ("DE AD BE EF", "deadbeef", "de ad be ef", "DEADBEEF")

    assert bytes(raw) == b"\xde\xad\xbe\xef"
    assert raw[0] == 0xDE
    assert raw[-1] == 0xEF
    assert raw[-len(raw)] == 0xDE

    try:
        _ = raw[100]
        assert False, "expected IndexError"
    except IndexError:
        pass

    try:
        _ = raw[-len(raw) - 1]
        assert False, "expected IndexError"
    except IndexError:
        pass

    empty = _vlink.Bytes()
    assert not bool(empty)
    assert empty.size() == 0
    empty.clear()
    assert empty.size() == 0

    big = _vlink.Bytes.create(64)
    cap = big.capacity()
    assert cap >= 64
    big.shrink_to(8)
    assert big.size() == 8

    # deep_copy_self on an existing owner is a no-op but should not throw
    owner = _vlink.Bytes.from_bytes(b"abc")
    assert owner.is_owner()
    owner.deep_copy_self()
    assert owner.to_bytes() == b"abc"

    # static init/release pool calls must be reentrant-safe
    _vlink.Bytes.init_memory_pool()
    _vlink.Bytes.init_memory_pool()
    _vlink.Bytes.release_memory_pool()

    print("[PASS] Bytes leftover (from_string/convert_to_hex_str/__bytes__/bounds/clear/static-pool)")


def test_elapsed_timer_extra_ctors():
    default = _vlink.ElapsedTimer()
    default.start()
    default.stop()
    default.restart()
    assert default.is_active()
    default.stop()

    method_only = _vlink.ElapsedTimer(_vlink.TimerMethod.CpuActiveTime)
    assert method_only.get_method() == _vlink.TimerMethod.CpuActiveTime

    accuracy_only = _vlink.ElapsedTimer(_vlink.TimerAccuracy.Nano)
    assert accuracy_only.get_accuracy() == _vlink.TimerAccuracy.Nano

    cpu_ts = _vlink.ElapsedTimer.get_cpu_timestamp(_vlink.TimerAccuracy.Milli, True)
    assert cpu_ts >= 0
    print("[PASS] ElapsedTimer extra ctors / get_cpu_timestamp")


def test_deadline_timer_extra():
    dt = _vlink.DeadlineTimer()
    assert not dt.is_valid()
    dt.set_deadline(50)
    assert dt.is_valid()
    assert isinstance(dt.has_expired(), bool)
    time.sleep(0.1)
    assert dt.has_expired()
    print("[PASS] DeadlineTimer set_deadline / has_expired")


def test_thread_pool_management():
    pool = _vlink.ThreadPool(2)
    pool.set_name("py_audit_pool")
    assert pool.get_name() == "py_audit_pool"
    assert isinstance(pool.is_in_work_thread(), bool)
    assert pool.get_task_count() >= 0
    pool.shutdown()
    print("[PASS] ThreadPool management (set_name/get_name/get_task_count/is_in_work_thread)")


def test_process_buffer_and_pid():
    p = _vlink.Process()
    p.set_max_buffer_size(64 * 1024)
    assert p.get_max_buffer_size() == 64 * 1024
    assert p.get_process_id() == -1
    assert not p.is_running()
    assert p.get_state() == _vlink.Process.State.NotRunning
    assert p.get_error() == _vlink.Process.Error.NoError
    assert isinstance(p.get_exit_code(), int)

    state_changes = []
    p.register_state_changed_callback(lambda s: state_changes.append(s))
    p.set_inherit_environment(True)
    p.set_process_mode(_vlink.Process.Mode.Merged)
    p.start(sys.executable, ["-c", "pass"])
    assert p.wait_for_finished(5000)
    assert p.get_exit_code() == 0
    # After wait_for_finished, get_process_id may be reset to -1; only assert it's an int.
    assert isinstance(p.get_process_id(), int)
    time.sleep(0.1)
    # state changes captured at some point
    assert state_changes
    print("[PASS] Process buffer/pid/state-changed callback")


def test_uuid_engine_overload_smoke():
    # Verify the no-engine static overload selection succeeded (already used in test_vlink.py
    # but we additionally check that consecutive generations are distinct under threads).
    seen = set()
    lock = threading.Lock()

    def worker():
        for _ in range(50):
            u = _vlink.Uuid.generate_random()
            with lock:
                seen.add(u)

    threads = [threading.Thread(target=worker) for _ in range(4)]
    for t in threads:
        t.start()

    for t in threads:
        t.join()
    assert len(seen) >= 199  # tolerate the rare hash collision
    print("[PASS] Uuid thread-safe generate_random")


def test_schema_data_default_bool():
    s = _vlink.SchemaData()
    assert not s
    s.encoding = "protobuf"
    assert s

    raw = _vlink.RawData()
    assert raw.create(4096)
    assert raw.fill_data(b"A" * 4096)
    s.data = raw.to_bytes()
    wire = s.data
    parsed = _vlink.RawData()
    assert parsed.from_bytes(wire)

    # Replacing a Bytes-valued member used to bypass Bytes.resize/clear guards
    # and leave parsed pointing at freed storage.
    try:
        s.data = _vlink.Bytes.from_bytes(b"replacement")
        assert False, "SchemaData.data must not replace pinned storage"
    except BufferError:
        pass
    assert parsed.data() == b"A" * 4096

    # Assigning the exact same member is a true no-op and remains valid.
    s.data = wire
    del parsed
    s.data = _vlink.Bytes.from_bytes(b"replacement")
    assert s.data.to_bytes() == b"replacement"
    print("[PASS] SchemaData __bool__ / pinned data replacement")


def test_sample_lost_info():
    info = _vlink.SampleLostInfo()
    info.total = 100
    info.lost = 5
    assert info.total == 100
    assert info.lost == 5
    assert "100" in repr(info)
    print("[PASS] SampleLostInfo")


def test_status_helpers():
    assert _vlink.Status.is_for_writer(_vlink.StatusType.PublicationMatched)
    assert _vlink.Status.is_for_reader(_vlink.StatusType.SubscriptionMatched)
    assert not _vlink.Status.is_for_writer(_vlink.StatusType.SubscriptionMatched)
    assert not _vlink.Status.is_for_reader(_vlink.StatusType.PublicationMatched)
    print("[PASS] Status writer/reader classification")


def test_qos_profile_constants():
    for name in ("Event", "Method", "Field", "Sensor", "Parameter", "Service",
                 "Clock", "Static", "Light", "Poor", "Better", "Best", "Stream",
                 "Alarm", "Command", "Log"):
        assert hasattr(_vlink.QosProfile, name)
        qos = getattr(_vlink.QosProfile, name)
        assert isinstance(qos, _vlink.Qos)
        assert qos.deadline.period == -1
        assert qos.lifespan.duration == -1

    # The runtime lookup map must expose every preset by its string name.
    qos_map = _vlink.QosProfile.get_available_qos_map()
    for key in ("event", "method", "field", "sensor", "parameter", "service",
                "clock", "static", "light", "poor", "better", "best", "stream",
                "alarm", "command", "log"):
        assert key in qos_map, f"missing preset: {key}"
    assert len(qos_map) >= 16

    # Spot-check a couple of fields on the newly added presets.
    assert _vlink.QosProfile.Alarm.additions.is_express is True
    assert _vlink.QosProfile.Log.history.depth == 100
    print("[PASS] QosProfile constants")


def test_version_helpers():
    a = _vlink.Version(1, 0, 0)
    b = _vlink.Version(1, 0, 0)
    c = _vlink.Version(2, 0, 0)
    assert a == b
    assert a != c
    assert a < c
    assert c > a
    assert a.is_valid()
    s = a.to_string()
    assert "1" in s
    print("[PASS] Version comparison + to_string")


def test_publish_force_and_loan_query():
    pub = _vlink.Publisher("intra://test/force_publish", auto_init=False)
    pub.set_discovery_enabled(False)
    pub.init()
    # No subscribers -> publish without force returns False; with force returns True.
    assert pub.publish(b"x") is False
    assert pub.publish(b"x", force=True) is True
    # Loan API is queryable even on transports that don't support it.
    assert isinstance(pub.is_support_loan(), bool)
    pub.deinit()
    print("[PASS] Publisher.publish force + is_support_loan")


def test_subscriber_latency_and_lost_flags():
    """intra:// doesn't actually track latency, but the binding surface must be callable."""
    sub = _vlink.Subscriber("intra://test/latency_flags", auto_init=False)
    sub.set_discovery_enabled(False)
    sub.init()
    sub.set_latency_and_lost_enabled(True)
    assert isinstance(sub.is_latency_and_lost_enabled(), bool)
    assert isinstance(sub.get_latency(), int)
    lost = sub.get_lost()
    assert isinstance(lost.total, int)
    assert isinstance(lost.lost, int)
    sub.set_latency_and_lost_enabled(False)
    sub.deinit()
    print("[PASS] Subscriber latency-and-lost flags (binding callable)")


def test_getter_latency_flags():
    g = _vlink.Getter("intra://test/getter_latency", auto_init=False)
    g.set_discovery_enabled(False)
    g.init()
    g.set_latency_and_lost_enabled(True)
    assert isinstance(g.is_latency_and_lost_enabled(), bool)
    assert isinstance(g.get_latency(), int)
    info = g.get_lost()
    assert isinstance(info.total, int)
    g.set_latency_and_lost_enabled(False)
    g.deinit()
    print("[PASS] Getter latency-and-lost flags (binding callable)")


def test_message_loop_post_task_failure_after_quit():
    loop = _vlink.MessageLoop()
    loop.async_run()
    loop.quit()
    loop.wait_for_quit(1000)
    # post_task on a quit loop should return False
    assert loop.post_task(lambda: None) is False
    print("[PASS] MessageLoop post_task returns False after quit")


def test_bytes_buffer_protocol_roundtrip():
    b = _vlink.Bytes.from_bytes(b"abc123")
    mv = memoryview(b)
    assert bytes(mv) == b"abc123"
    assert len(mv) == 6

    assert b.resize(b.size())
    assert b.reserve(b.capacity())
    assert b.shrink_to(b.size())
    assert b.deep_copy_self() is b

    for mutate in (
        lambda: b.clear(),
        lambda: b.resize(1024),
        lambda: b.reserve(1024),
        lambda: b.shrink_to(1),
    ):
        try:
            mutate()
            assert False, "buffer-invalidating mutation must reject an active memoryview"
        except BufferError:
            pass

    del mv
    assert b.resize(1024)
    print("[PASS] Bytes buffer-protocol round-trip")


def test_url_remap_reload_and_errors():
    remap = _vlink.UrlRemap()
    tmp = tempfile.mkdtemp()
    p1 = os.path.join(tmp, "r1.json")
    p2 = os.path.join(tmp, "r2.json")
    with open(p1, "w") as f:
        f.write('{"a://t1": "b://target1"}')

    with open(p2, "w") as f:
        f.write('{"x://t2": "y://target2"}')
    assert remap.load(p1)
    assert remap.convert("a://t1") == "b://target1"
    assert remap.reload(p2)
    assert remap.convert("x://t2") == "y://target2"

    bad = os.path.join(tmp, "missing.json")
    err_remap = _vlink.UrlRemap()
    assert not err_remap.load(bad)
    assert isinstance(err_remap.get_error_string(), str)
    print("[PASS] UrlRemap reload + load-error path")


def test_launcher_bindings():
    import gc
    import weakref

    proc = _vlink.Process()
    assert not proc.get_create_group()
    proc.set_create_group(True)
    assert proc.get_create_group()

    if not hasattr(_vlink, "Launcher"):
        print("[SKIP] Launcher bindings disabled in build")
        return

    assert not _vlink.LauncherNotify.is_active()
    assert not _vlink.LauncherNotify.stop_requested()
    assert _vlink.LauncherNotify.watchdog_ms() == 0

    def expect_launcher_error(request, *args, match):
        try:
            request(*args)
        except RuntimeError as exc:
            assert match in str(exc), exc
        else:
            raise AssertionError(f"{request.__name__} should have raised RuntimeError")

    plugin_dir = Path(_vlink.__file__).resolve().parents[1]
    if os.name == "nt":
        plugin_dir = plugin_dir.parent / "bin"
    manifest = (
        '[launcher]\nname = "py-step"\nplugin_dirs = ["${this_dir}"]\n'
        '[proxy]\nenabled = false\n'
        '[scheduler]\nmode = "deterministic"\n'
        '[[scheduler_group]]\nname = "control"\nmode = "deterministic"\n'
        '[[module]]\nname = "sensor"\nlib = "vlink_launcher_test_plugin"\nclass = "ProbeModule"\n'
    )
    motor = (
        '[[module]]\nname = "motor"\nlib = "vlink_launcher_test_plugin"\nclass = "ProbeModule"\n'
        'scheduler_group = "control"\n'
    )
    with _vlink.Launcher() as launcher:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "stack.toml"
            layer = Path(directory) / "model.toml"
            root.write_text(manifest, encoding="utf-8")
            layer.write_text(motor, encoding="utf-8")
            assert launcher.load_file(str(root), overlays=[str(layer)]), launcher.last_error()
            assert launcher.startup_order() == ["sensor", "motor"]
            assert launcher.load_toml(manifest, plugin_dir.as_posix(), overlays=[str(layer)]), launcher.last_error()

        tasks = launcher.export_dot(schedulers=True)
        assert "sensor" in tasks and "motor" in tasks and "scheduler_group" in tasks
        assert "scheduler_group" not in launcher.export_dot()
        assert launcher.validate() == (True, "")
        if any(plugin_dir.glob("*vlink_launcher_test_plugin.*")):
            modules = _vlink.Launcher.list_modules("vlink_launcher_test_plugin", [plugin_dir.as_posix()])
            assert "ProbeModule" in modules
            assert launcher.start(), launcher.last_error()
            assert not launcher.step("missing")
            assert launcher.step(scheduler_group="control")
            schedulers = launcher.scheduler_diagnostics()
            control = next(d for d in schedulers if d.config.name == "control")
            units = launcher.status()
            assert launcher.unit_status("missing") is None
            assert [units[i].name for i in control.unit_indices] == ["motor"]
            assert control.stats.running and control.stats.steps == 1
            assert {t.name: t.runs for t in launcher.dag_diagnostics()} == {"sensor": 0, "motor": 1}
            assert launcher.step()
            assert {t.name: t.runs for t in launcher.dag_diagnostics()} == {"sensor": 1, "motor": 1}
        else:
            print("[SKIP] Launcher.step execution requires the C++ test plugin")

    config = _vlink.Launcher.Config()
    config.proxy.enabled = False
    bridge = _vlink.Launcher.ProxyConfig.BridgeConfig()
    bridge.domain_id = 42
    config.proxy.bridge = bridge
    saved_bridge = config.proxy.bridge
    config.proxy.bridge = None
    assert saved_bridge.domain_id == 42

    module = _vlink.Launcher.ModuleSpec()
    module.name = "planner"
    module.process_name = "planner-host"
    module.lib = "vlink_launcher_test_plugin"
    module.class_name = "ProbeModule"
    override = _vlink.Launcher.SchedulerOverride()
    override.mode = _vlink.LauncherScheduler.Mode.Deterministic
    module.scheduler = override
    config.modules = [module]
    config.start_groups = {"controller-b": "business"}
    config.log_center_url = "dds://launcher/log"
    with _vlink.Launcher() as launcher:
        assert launcher.set_config(config), launcher.last_error()
        assert launcher.startup_order() == ["planner"]
        tasks = launcher.export_dot(schedulers=True)
        assert "planner" in tasks and "dedicated" in tasks
        snapshot = launcher.config()
        assert snapshot.start_groups == config.start_groups and snapshot.log_center_url == config.log_center_url
        saved = snapshot.modules[0]
        assert saved.process_name == "planner-host"
        snapshot.modules = []
        assert launcher.config().modules[0].name == "planner"
        module.params_json = "[]"
        config.modules = [module]
        assert saved.params_json == "{}"
        assert not launcher.set_config(config)
        assert "params_json" in launcher.last_error()
        assert launcher.export_dot(schedulers=True) == tasks

    cfg = _vlink.LauncherScheduler.Config()
    cfg.name = "py-det-sched"
    cfg.mode = _vlink.LauncherScheduler.Mode.Deterministic
    cfg.queue = _vlink.MessageLoopType.Priority

    order = []
    with _vlink.LauncherScheduler(cfg) as sched:
        assert sched.add_task("sense", lambda: order.append("sense"), [], 300)
        assert sched.add_task("plan", lambda: order.append("plan"), ["sense"], 200)
        assert sched.validate_graph() == (True, "")
        assert sched.start()
        assert sched.step()
        assert sched.step_count() == 1
        assert order == ["sense", "plan"]
        assert sched.stats().steps == 1
        assert sched.task_stats(perf=True)[0].sample_count == 0
        for _ in range(4):
            assert sched.step()
        sample = sched.task_stats(perf=True)[0]
        assert sample.sample_count == 4 and sample.p50_us <= sample.p95_us <= sample.p99_us
        assert sched.task_stats()[0].sample_count == 0
        assert sched.set_task_enabled("sense", False)
        assert sched.set_task_enabled("sense", True)
        assert sched.task_stats(perf=True)[0].sample_count == 0

        done = threading.Event()

        def on_delayed():
            expect_launcher_error(sched.stop, match="own callback")
            expect_launcher_error(sched.wait_for_idle, 100, match="own callback")
            done.set()

        timer_id = sched.post_delayed(15, on_delayed, 100, _vlink.LauncherScheduler.TimerBackend.Wheel)
        assert timer_id > 0
        assert done.wait(timeout=2.0)
        assert sched.wait_for_idle(2000)

    # Error logging may re-enter the scheduler from Python.
    with _vlink.LauncherScheduler(cfg) as err_sched:
        def _boom():
            raise ValueError("expected task failure")

        invalid_sched = _vlink.LauncherScheduler()
        assert invalid_sched.add_task("blocked", lambda: None, ["missing"])
        graph_errors = []
        rejected = []
        capacity = []

        def on_scheduler_error(level, message):
            if "Timer is full" in message:
                capacity.append(err_sched.stats().running)
            elif "Invalid DAG" in message:
                graph_errors.append(len(invalid_sched.task_stats()))
            elif "DAG task" in message:
                expect_launcher_error(err_sched.stop, match="own callback")
                rejected.append("stop")

        assert err_sched.add_task("boom", _boom, [], 100)
        assert err_sched.start()
        console_level = _vlink.Logger.get_console_level()
        _vlink.Logger.set_console_level(_vlink.LogLevel.Error)
        _vlink.Logger.register_console_handler(on_scheduler_error)
        try:
            assert not invalid_sched.start()
            assert graph_errors == [1]
            assert err_sched.step()
            assert rejected == ["stop"]
            _vlink.Logger.set_console_level(_vlink.LogLevel.Warn)
            timers = [err_sched.add_timer(60000, lambda: None) for _ in range(100)]
            assert all(timers) and not err_sched.add_timer(60000, lambda: None)
            assert capacity == [True]
            assert all(err_sched.cancel_timer(timer) for timer in timers)
        finally:
            _vlink.Logger.register_console_handler(None)
            _vlink.Logger.set_console_level(console_level)

        err_stats = err_sched.task_stats()
        assert len(err_stats) == 1
        assert err_stats[0].runs == 0 and err_stats[0].failures == 1

    # remove_task must release the callable outside the graph lock.
    reentrant_sched = _vlink.LauncherScheduler()
    del_called = []

    class ReentrantTask:
        def __call__(self):
            pass

        def __del__(self):
            del_called.append(len(reentrant_sched.task_stats()))

    assert reentrant_sched.add_task("temp", ReentrantTask(), [], 100)
    assert reentrant_sched.remove_task("temp")
    assert del_called == [0]

    # Clearing the DAG releases the callable even if it refers back to the scheduler.
    def cyclic_task():
        return reentrant_sched.step_count()

    task_ref = weakref.ref(cyclic_task)
    assert reentrant_sched.add_task("self_ref", cyclic_task)
    del cyclic_task
    assert task_ref() is not None
    assert reentrant_sched.clear_tasks()
    assert task_ref() is None

    # A callback can release the last Python owner of its own worker.
    gate = threading.Event()
    dropped = threading.Event()
    holder = [_vlink.LauncherScheduler()]
    scheduler_ref = weakref.ref(holder[0])
    assert holder[0].start()

    def drop_self():
        assert gate.wait(timeout=3.0)
        holder[0] = None
        dropped.set()

    callback_ref = weakref.ref(drop_self)
    assert holder[0].post(drop_self)
    del drop_self
    gate.set()
    assert dropped.wait(timeout=3.0)
    for _ in range(40):
        gc.collect()
        if scheduler_ref() is None and callback_ref() is None:
            break
        time.sleep(0.02)
    assert scheduler_ref() is None and callback_ref() is None

    invalid_transport = _vlink.Launcher.TransportConfig()
    invalid_transport.announce_url = "intra://"
    target = "nonexistent-py-inst"
    expect_launcher_error(_vlink.Launcher.list_instances, invalid_transport, match="announce_url")
    expect_launcher_error(_vlink.Launcher.query_instance, target, invalid_transport, match="announce_url")
    expect_launcher_error(_vlink.Launcher.stop_instance, target, 5000, invalid_transport, match="announce_url")
    with _vlink.LauncherClient(target, invalid_transport) as invalid_client:
        expect_launcher_error(invalid_client.query, match="announce_url")

    missing_plugin = f"missing_launcher_plugin_{os.getpid()}"
    expect_launcher_error(_vlink.Launcher.list_modules, missing_plugin, match=missing_plugin)

    tr = _vlink.Launcher.TransportConfig()
    tr.domain_id = 193
    tr.native_mode = True
    tr.security = False

    group = _vlink.Launcher.GroupSpec()
    assert group.autostart and not group.colocate
    group.name = "typed_workers"
    group.required = True
    group.policy.restart = _vlink.Launcher.RestartPolicy.OnFailure
    group.policy.max_restarts = 2

    worker = _vlink.Launcher.ProcessSpec()
    worker.name = "typed_worker"
    worker.group = group.name
    worker.policy = group.policy
    worker.cmd = sys.executable
    worker.notify_ready = True
    argument = 'say "hello" ${this_dir}'
    env_value = 'value "quoted" ${HOME}'
    worker.args = [
        "-c",
        "import os, signal, sys, time, vlink\n"
        "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
        "vlink.LauncherNotify.set_status(sys.argv[1] + '|' + os.environ['PY_WORKER_VALUE'])\n"
        "vlink.LauncherNotify.ready()\n"
        "while not vlink.LauncherNotify.stop_requested():\n"
        "    time.sleep(0.01)\n",
        argument,
    ]
    worker.env = {"PY_WORKER_VALUE": env_value}

    config = _vlink.Launcher.Config()
    config.name = f"py-typed-{os.getpid()}"
    config.proxy.enabled = False
    config.transport = tr
    config.groups = [group]
    config.processes = [worker]
    with _vlink.Launcher() as launcher:
        if not launcher.set_config(config):
            err = launcher.last_error()
            assert "Effective 'intra://' notify channel cannot supervise cross-process unit" in err, err
            print("[SKIP] Cross-process Launcher tests require a non-intra transport")
            return

        assert not config.processes[0].required
        assert not launcher.config().processes[0].required
        ok, items, err = launcher.validate_deployment()
        assert ok and items and items[0].ok, err

        results = []
        server = threading.Thread(target=lambda: results.append(launcher.serve()), daemon=True)
        server.start()
        try:
            ready = _vlink.Launcher.wait_instance_ready(config.name, worker.name, 6000, tr)
            assert ready.ready and not ready.timed_out, ready.detail
            assert not launcher.set_config(config)
            assert "running" in launcher.last_error()

            with _vlink.LauncherClient(config.name, tr) as client:
                snapshot = client.query()
                assert snapshot.running and snapshot.pid == os.getpid()
                status = snapshot.units[0]
                assert status.ready and not status.required and status.max_restarts == 2
                assert status.colocated_count == 0 and status.colocated_units == []
                assert status.status_text == f"{argument}|{env_value}"
                assert not client.query(max_events=0, include_dag=False).events
                processes = client.query(processes=True).processes
                assert {p.pid for p in processes} == {snapshot.pid, status.pid}
                assert _vlink.Launcher.wait_instance_ready(
                    config.name, timeout_ms=4000, transport=tr, group_filter=group.name, stable_ms=50
                ).ready
                cursor = snapshot.events[-1].seq
                plan = client.control(_vlink.Launcher.ControlOp.RestartGroup, group.name, dry_run=True)
                assert plan.ok and plan.dry_run and plan.start_order == plan.stop_order == [worker.name]
                assert not client.query(events_only=True, since_seq=cursor).events
                assert client.query().units[0].pid == status.pid
                failed = client.control(_vlink.Launcher.ControlOp.StopUnit, "missing", 3000)
                assert not failed.ok and failed.code == "NOT_FOUND" and failed.message

            expect_launcher_error(client.query, match="closed")
            client.close()
            expect_launcher_error(client.control, _vlink.Launcher.ControlOp.StopInstance, match="closed")

            with _vlink.LauncherClient(str(os.getpid()), tr) as by_pid:
                assert by_pid.query().name == config.name

            stopped = _vlink.Launcher.control_instance(
                config.name, _vlink.Launcher.ControlOp.StopGroup, group.name, 6000, tr
            )
            assert stopped.ok and stopped.request_id, stopped.message
            assert _vlink.Launcher.query_instance(config.name, tr).units[0].manually_stopped
            assert _vlink.Launcher.stop_instance(config.name, 5000, tr) is None
        finally:
            launcher.request_stop()
            server.join(timeout=8.0)
            assert not server.is_alive(), "Launcher.serve() thread did not exit"
        assert results == [0], launcher.last_error()

    print("[PASS] Launcher, LauncherNotify, LauncherClient, LauncherScheduler & Process.set_create_group")


if __name__ == "__main__":
    _vlink.Logger.init("py_coverage")
    print(f"VLink Coverage Test - v{_vlink.VERSION}")
    print("=" * 60)

    test_node_repr_uses_python_class_name()
    test_spin_lock()
    test_cpu_profiler()
    test_memory_pool_direct()
    test_memory_pool_tier_config()
    test_multi_loop()
    test_logger_levels_and_file_handler()
    test_helpers_leftover()
    test_quantize_submodule()
    test_utils_leftover()
    test_bytes_leftover()
    test_elapsed_timer_extra_ctors()
    test_deadline_timer_extra()
    test_thread_pool_management()
    test_process_buffer_and_pid()
    test_uuid_engine_overload_smoke()
    test_schema_data_default_bool()
    test_sample_lost_info()
    test_status_helpers()
    test_qos_profile_constants()
    test_version_helpers()
    test_publish_force_and_loan_query()
    test_subscriber_latency_and_lost_flags()
    test_getter_latency_flags()
    test_message_loop_post_task_failure_after_quit()
    test_bytes_buffer_protocol_roundtrip()
    test_url_remap_reload_and_errors()
    test_launcher_bindings()

    print("=" * 60)
    print("ALL COVERAGE TESTS PASSED!")
