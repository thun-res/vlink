#!/usr/bin/env python3
"""Comprehensive test for ALL VLink Python bindings including newly added APIs."""

import concurrent.futures
import gc
import os
import signal
import subprocess
import sys
import threading
import time
import tempfile
import uuid
import weakref

os.environ["VLINK_DISCOVERY_DISABLE"] = "1"

import vlink as _vlink  # type: ignore

assert getattr(_vlink, "__backend__", None) == "nanobind"


def _make_node(cls, url, ser_type=""):
    node = cls(url, ser_type=ser_type, auto_init=False)
    node.set_discovery_enabled(False)
    node.init()
    return node


def _bag_frame(url, ser_type, schema_type, action_type, data, timestamp=-1):
    frame = _vlink.Frame()
    frame.timestamp = timestamp
    frame.url = url
    frame.ser_type = ser_type
    frame.schema_type = schema_type
    frame.action_type = action_type
    frame.data = data
    return frame


def test_bytes_extended():
    _vlink.Bytes.init_memory_pool()

    b = _vlink.Bytes.from_bytes(b"hello")
    assert b.size() == 5
    assert b.real_size() == 5
    assert b.capacity() >= 5
    assert b.offset() == 0
    assert b.is_owner()
    assert not b.is_loaned()
    assert not b.is_ptr()
    assert b[0] == ord('h')
    assert b[4] == ord('o')

    # resize / reserve / shrink
    b2 = _vlink.Bytes.create(100)
    assert b2.size() == 100
    b2_offset = _vlink.Bytes.create(4, offset=2)
    assert b2_offset.size() == 4
    assert b2_offset.offset() == 2
    assert b2_offset.real_size() == 6
    b2.resize(50)
    assert b2.size() == 50
    b2.reserve(200)
    assert b2.capacity() >= 200
    b2.shrink_to(10)
    assert b2.size() == 10

    # deep_copy_self
    b3 = _vlink.Bytes.from_bytes(b"abc")
    b3.deep_copy_self()
    assert b3.to_bytes() == b"abc"
    assert b3.is_owner()

    # to_raw_data
    raw = _vlink.Bytes.from_bytes(b"\x01\x02\x03").to_raw_data()
    assert raw == [1, 2, 3]

    # equality
    a = _vlink.Bytes.from_bytes(b"test")
    b = _vlink.Bytes.from_bytes(b"test")
    c = _vlink.Bytes.from_bytes(b"other")
    assert a == b
    assert not (a == c)
    assert a != c

    # is_compress_data
    compressed = _vlink.Bytes.compress(_vlink.Bytes.from_bytes(b"X" * 1000))
    assert _vlink.Bytes.is_compress_data(compressed)
    assert not _vlink.Bytes.is_compress_data(_vlink.Bytes.from_bytes(b"hello"))

    # reverse_order
    rev = _vlink.Bytes.reverse_order(_vlink.Bytes.from_bytes(b"\x01\x02\x03"))
    assert rev.to_bytes() == b"\x03\x02\x01"

    # endianness
    assert isinstance(_vlink.Bytes.is_little_endian(), bool)
    assert isinstance(_vlink.Bytes.is_big_endian(), bool)
    assert _vlink.Bytes.is_little_endian() != _vlink.Bytes.is_big_endian()

    # stack_size
    assert _vlink.Bytes.stack_size() == 96

    # from_user_input (hex with spaces)
    b4 = _vlink.Bytes.from_user_input("48 65 6C 6C 6F")
    assert b4.to_string() == "Hello"

    # bytes-like object compatibility
    assert _vlink.Bytes.from_bytes(memoryview(b"xyz")).to_bytes() == b"xyz"

    # CRC-32/ISO-HDLC: same payload, different buffer-protocol kinds must match.
    crc32_a = _vlink.Bytes.get_crc_32(b"hello")
    crc32_b = _vlink.Bytes.get_crc_32(bytearray(b"hello"))
    crc32_c = _vlink.Bytes.get_crc_32(memoryview(b"hello"))
    crc32_d = _vlink.Bytes.get_crc_32(_vlink.Bytes.from_bytes(b"hello"))
    assert crc32_a == crc32_b == crc32_c == crc32_d
    # Canonical reference vector for CRC-32/ISO-HDLC: "123456789" -> 0xCBF43926.
    assert _vlink.Bytes.get_crc_32(b"123456789") == 0xCBF43926
    assert _vlink.Bytes.get_crc_32(b"") == 0x00000000

    # CRC-64/ECMA-182: same payload, different buffer-protocol kinds must match.
    crc64_a = _vlink.Bytes.get_crc_64(b"hello")
    crc64_b = _vlink.Bytes.get_crc_64(bytearray(b"hello"))
    crc64_c = _vlink.Bytes.get_crc_64(memoryview(b"hello"))
    crc64_d = _vlink.Bytes.get_crc_64(_vlink.Bytes.from_bytes(b"hello"))
    assert crc64_a == crc64_b == crc64_c == crc64_d
    # Canonical reference vector for CRC-64/ECMA-182: "123456789" -> 0x6C40DF5F0B497347.
    assert _vlink.Bytes.get_crc_64(b"123456789") == 0x6C40DF5F0B497347
    assert _vlink.Bytes.get_crc_64(b"") == 0x0000000000000000

    base64_a = _vlink.Bytes.encode_to_base64(b"raw-input")
    base64_b = _vlink.Bytes.encode_to_base64(_vlink.Bytes.from_bytes(b"raw-input"))
    assert base64_a == base64_b

    big = b"X" * 5000
    c1 = _vlink.Bytes.compress(big)
    assert _vlink.Bytes.is_compress_data(c1)
    assert _vlink.Bytes.uncompress(c1).to_bytes() == big
    assert _vlink.Bytes.uncompress(c1, check_valid=False).to_bytes() == big
    assert _vlink.Bytes.from_string("hi", offset=1).offset() == 1
    assert _vlink.Bytes.from_bytes(b"hi", offset=1).offset() == 1
    assert _vlink.Bytes.convert_to_hex_str(b"\x0a\xff").lower() == "0a ff"

    rev = _vlink.Bytes.reverse_order(b"\x01\x02\x03")
    assert rev.to_bytes() == b"\x03\x02\x01"

    print("[PASS] Bytes extended")


def test_logger_extended():
    _vlink.Logger.init("full_test")

    # Level checks
    assert _vlink.Logger.is_writable(_vlink.LogLevel.Info)
    assert _vlink.Logger.is_writable(_vlink.LogLevel.Error)

    # Console format
    orig = _vlink.Logger.get_console_fmt_enable()
    _vlink.Logger.set_console_fmt_enable(False)
    assert not _vlink.Logger.get_console_fmt_enable()
    _vlink.Logger.set_console_fmt_enable(orig)

    orig_precision = _vlink.Logger.get_stream_precision()
    orig_width = _vlink.Logger.get_stream_width()
    _vlink.Logger.set_stream_precision(6)
    _vlink.Logger.set_stream_width(4)
    assert _vlink.Logger.get_stream_precision() == 6
    assert _vlink.Logger.get_stream_width() == 4
    assert isinstance(_vlink.Logger.get_stream_flag(), int)
    _vlink.Logger.set_stream_precision(orig_precision)
    _vlink.Logger.set_stream_width(orig_width)

    # Backtrace
    _vlink.Logger.enable_backtrace(10)
    _vlink.log_debug("backtrace msg 1")
    _vlink.log_debug("backtrace msg 2")
    _vlink.Logger.dump_backtrace()
    _vlink.Logger.disable_backtrace()

    # Custom console handler
    captured = []
    _vlink.Logger.register_console_handler(lambda lv, msg: captured.append((lv, msg)))
    _vlink.log_info("custom handler test")
    _vlink.Logger.flush()
    for _ in range(20):
        if captured:
            break
        time.sleep(0.01)
    assert captured
    level, message = captured[-1]
    assert level == _vlink.LogLevel.Info
    assert type(level) is type(_vlink.LogLevel.Info)
    assert "custom handler test" in message
    _vlink.Logger.register_console_handler(None)

    replacement_check = r'''
import ctypes
import os
import threading
import vlink

entered = threading.Event()

def slow_handler(level, message):
    entered.set()
    if os.name == "nt":
        ctypes.CDLL("kernel32").Sleep(400)
    else:
        ctypes.CDLL(None).usleep(400_000)

vlink.Logger.set_console_level(vlink.LogLevel.Info)
vlink.Logger.register_console_handler(slow_handler)
worker = threading.Thread(target=lambda: vlink.log_info("handler replacement"))
worker.start()
assert entered.wait(2.0)
vlink.Logger.register_console_handler(lambda level, message: None)
worker.join(2.0)
assert not worker.is_alive()

replaced = []

def self_replacing_handler(level, message):
    replaced.append(message)
    vlink.Logger.register_console_handler(None)

vlink.Logger.register_console_handler(self_replacing_handler)
vlink.log_info("self replacement")
assert replaced == ["self replacement"]
vlink.Logger.set_console_level(vlink.LogLevel.Off)
vlink.Logger.set_file_level(vlink.LogLevel.Info)
vlink.Logger.enable_backtrace(4)
vlink.log_info("python backtrace retained")
vlink.Logger.flush()
replayed = []

def replay_handler(level, message):
    replayed.append(message)
    vlink.Logger.disable_backtrace()

vlink.Logger.register_console_handler(replay_handler)
vlink.Logger.set_console_level(vlink.LogLevel.Info)
vlink.Logger.dump_backtrace()
assert any("python backtrace retained" in message for message in replayed)
vlink.Logger.register_console_handler(None)
'''
    subprocess.run(
        [sys.executable, "-c", replacement_check],
        check=True,
        capture_output=True,
        text=True,
        timeout=4.0,
    )

    print("[PASS] Logger extended")


def test_logger_handler_reset():
    """Removing handlers restores native output and releases Python captures."""
    code = r'''
import gc
import pathlib
import sys
import weakref
import vlink

class Handler:
    def __call__(self, level, message):
        pass

directory = sys.argv[1]
vlink.Logger.init("handler_reset", directory)
vlink.Logger.set_console_level(vlink.LogLevel.Info)
vlink.Logger.set_file_level(vlink.LogLevel.Info)
vlink.log_info("native-handler-baseline")
vlink.Logger.flush()
log_files = [path for path in pathlib.Path(directory).rglob("*")
             if path.is_file() and b"native-handler-baseline" in path.read_bytes()]
for register in (vlink.Logger.register_console_handler, vlink.Logger.register_file_handler):
    handler = Handler()
    ref = weakref.ref(handler)
    register(handler)
    del handler
    assert ref() is not None
    register(None)
    gc.collect()
    assert ref() is None
    try:
        register(42)
        assert False, "non-callable handlers must be rejected"
    except TypeError:
        pass
vlink.log_info("native-handler-restored")
vlink.Logger.flush()
assert all(b"native-handler-restored" in path.read_bytes() for path in log_files)
'''
    with tempfile.TemporaryDirectory() as directory:
        result = subprocess.run(
            [sys.executable, "-c", code, directory], check=True, capture_output=True, text=True, timeout=10.0,
        )
    assert "native-handler-restored" in result.stdout + result.stderr
    print("[PASS] Logger handler reset")


def test_logger_concurrent_handler_replacement():
    """Concurrent registrations retain only the installed handler."""
    code = r'''
import gc
import sys
import threading
import weakref
import vlink

vlink.Logger.init("concurrent_handlers", sys.argv[1])
sys.setswitchinterval(0.00001)
unraisable = []
sys.unraisablehook = unraisable.append
for register, level in (
    (vlink.Logger.register_console_handler, vlink.Logger.set_console_level),
    (vlink.Logger.register_file_handler, vlink.Logger.set_file_level),
):
    vlink.Logger.set_console_level(vlink.LogLevel.Off)
    vlink.Logger.set_file_level(vlink.LogLevel.Off)
    level(vlink.LogLevel.Info)
    refs = [None] * 4
    received = []
    barrier = threading.Barrier(5, timeout=10.0)

    class Handler:
        def __init__(self, index):
            self.index = index
            refs[index] = weakref.ref(self)

        def __call__(self, log_level, message):
            if message == "installed-handler":
                received.append(self.index)

    def replace(index):
        for iteration in range(500):
            barrier.wait()
            if iteration % 2 and index % 2:
                refs[index] = None
                register(None)
            else:
                register(Handler(index))
            barrier.wait()

    workers = [threading.Thread(target=replace, args=(index,), daemon=True)
               for index in range(4)]
    for worker in workers:
        worker.start()
    for iteration in range(500):
        barrier.wait()
        barrier.wait()
        received.clear()
        vlink.log_info("installed-handler")
        assert len(received) <= 1, received
        live = [index for index, ref in enumerate(refs) if ref is not None and ref() is not None]
        assert live == received, (iteration, live, received)
        register(None)
        assert all(ref is None or ref() is None for ref in refs)
    for worker in workers:
        worker.join(2.0)
        assert not worker.is_alive()

    class ReentrantFinalizer:
        def __call__(self, log_level, message):
            pass

        def __del__(self):
            register(None)

    handler = ReentrantFinalizer()
    ref = weakref.ref(handler)
    register(handler)
    del handler
    register(None)
    gc.collect()
    assert ref() is None
assert not unraisable, unraisable
'''
    with tempfile.TemporaryDirectory() as directory:
        subprocess.run(
            [sys.executable, "-c", code, directory], check=True,
            capture_output=True, text=True, timeout=30.0,
        )
    print("[PASS] Logger concurrent handler replacement")


def test_memory_resource_export():
    if not getattr(_vlink, "_HAS_MEMORY_RESOURCE", False):
        assert not sys.platform.startswith("linux"), "Linux nanobind build must export MemoryResource"
        print("[SKIP] MemoryResource export")
        return

    assert hasattr(_vlink, "MemoryResource")
    assert "MemoryResource" in _vlink.__all__
    mr = _vlink.MemoryResource()
    mr_refcount = sys.getrefcount(mr)
    pool = mr.get_memory_pool()
    assert sys.getrefcount(mr) == mr_refcount + 1
    assert pool.get_tier_count() >= 0
    mr.trim()

    global_mr = _vlink.MemoryResource.global_instance()
    assert global_mr is not None
    assert global_mr.get_memory_pool().get_tier_count() >= 0
    print("[PASS] MemoryResource export")


def test_elapsed_timer_extended():
    t = _vlink.ElapsedTimer(_vlink.TimerMethod.CpuTimestamp, _vlink.TimerAccuracy.Micro)
    assert t.get_method() == _vlink.TimerMethod.CpuTimestamp
    assert t.get_accuracy() == _vlink.TimerAccuracy.Micro
    t.start()
    time.sleep(0.01)
    e = t.get()
    assert e > 0
    t.stop()

    # Static methods
    ts = _vlink.ElapsedTimer.get_sys_timestamp()
    assert ts > 0
    cpu = _vlink.ElapsedTimer.get_cpu_active_time()
    assert cpu >= 0

    print("[PASS] ElapsedTimer extended")


def test_deadline_timer_extended():
    dt = _vlink.DeadlineTimer(200)
    assert dt.is_valid()
    assert dt.deadline() > 0
    assert dt.remaining_time() > 0
    dt.set_deadline_abs(dt.deadline() + 1000)
    assert dt.remaining_time() > 0
    dt.reset()
    assert not dt.is_valid()

    micro = _vlink.DeadlineTimer(1000, _vlink.TimerAccuracy.Micro)
    assert micro.get_accuracy() == _vlink.TimerAccuracy.Micro

    print("[PASS] DeadlineTimer extended")


def test_message_loop_extended():
    loop = _vlink.MessageLoop(_vlink.MessageLoopType.Normal)
    loop.set_name("test_ext")
    assert loop.get_name() == "test_ext"
    assert loop.get_type() == _vlink.MessageLoopType.Normal

    # Strategy
    loop.set_strategy(_vlink.MessageLoopStrategy.Block)
    assert loop.get_strategy() == _vlink.MessageLoopStrategy.Block
    loop.set_strategy(_vlink.MessageLoopStrategy.Optimization)

    # Begin/end/idle handlers
    begin_called = [False]
    loop.register_begin_handler(lambda: begin_called.__setitem__(0, True))
    loop.async_run()
    time.sleep(0.05)
    assert begin_called[0]
    assert loop.is_running()
    assert not loop.is_ready_to_quit()

    # Max counters
    assert loop.get_max_task_count() >= 0
    assert loop.get_max_timer_count() >= 0
    assert loop.get_max_elapsed_time() >= 0

    # Wakeup
    loop.wakeup()

    # Wait for idle (timeout_ms, check)
    loop.wait_for_idle(100, True)
    loop.wait_for_idle(100, False)

    # Lockfree capacity reset hook (no-op for Normal type, just ensure binding works)
    lockfree_loop = _vlink.MessageLoop(_vlink.MessageLoopType.Lockfree)
    lockfree_loop.reset_lockfree_capacity()

    # post_task_with_priority (needs Priority type queue)
    ploop = _vlink.MessageLoop(_vlink.MessageLoopType.Priority)
    ploop.async_run()
    prio_done = threading.Event()
    ploop.post_task_with_priority(prio_done.set, _vlink.TaskPriority.Highest)
    prio_done.wait(2.0)
    assert prio_done.is_set()
    ploop.quit()
    ploop.wait_for_quit(2000)

    loop.quit()
    loop.wait_for_quit(2000)
    print("[PASS] MessageLoop extended")


def test_message_loop_blocking_submission():
    """A full Block queue must leave the GIL available to Python consumers."""
    code = r'''
import sys
import threading
import vlink

mode = sys.argv[1]
loop_type = vlink.MessageLoopType.Priority if mode == "priority" else vlink.MessageLoopType.Normal
loop = vlink.MessageLoop(loop_type)
loop.set_strategy(vlink.MessageLoopStrategy.Block)
entered = threading.Event()
gate = threading.Event()
finished = threading.Event()

def hold_consumer():
    entered.set()
    assert gate.wait(5.0)

if mode == "priority":
    submit = lambda callback: loop.post_task_with_priority(callback, vlink.TaskPriority.Highest)
elif mode == "exec":
    submit = lambda callback: loop.exec_task(0, callback)
else:
    submit = loop.post_task

assert loop.async_run()
assert submit(hold_consumer)
assert entered.wait(2.0)
capacity = loop.get_max_task_count()
for _ in range(capacity):
    assert submit(lambda: None)
assert loop.get_task_count() == capacity
timer = threading.Timer(0.1, gate.set)
timer.start()
assert submit(finished.set)
assert finished.wait(5.0)
timer.join()
loop.quit()
assert loop.wait_for_quit(2000)
'''
    for mode in ("normal", "priority", "exec"):
        subprocess.run(
            [sys.executable, "-c", code, mode], check=True, capture_output=True, text=True, timeout=10.0,
        )
    print("[PASS] MessageLoop blocking submission")


def test_timer_extended():
    loop = _vlink.MessageLoop()
    loop.async_run()

    timer = _vlink.Timer(loop)
    timer.set_interval(50)
    timer.set_loop_count(2)
    timer.set_strict(True)
    assert timer.is_strict()
    timer.set_priority(5)
    assert timer.get_priority() == 5
    assert timer.get_message_loop() is not None

    done = threading.Event()
    timer.start(lambda: done.set() if timer.get_invoke_count() >= 2 else None)
    done.wait(2.0)
    timer.stop()

    # set_callback
    cb2_called = [False]
    timer.set_loop_count(1)
    timer.set_callback(lambda: cb2_called.__setitem__(0, True))
    timer.start()
    time.sleep(0.2)
    timer.stop()
    assert cb2_called[0]

    # call_once
    once_done = threading.Event()
    assert _vlink.Timer.call_once(loop, 30, once_done.set)
    once_done.wait(2.0)
    assert once_done.is_set()

    lifetime_check = r'''
import ctypes
import gc
import os
import sys
import threading
import vlink

def native_sleep(milliseconds):
    if os.name == "nt":
        ctypes.CDLL("kernel32").Sleep(milliseconds)
    else:
        ctypes.CDLL(None).usleep(milliseconds * 1000)

# Deleting a timer from another thread while its callback is running must not
# hold the GIL while the native destructor waits for that callback.
loop = vlink.MessageLoop()
assert loop.async_run()
entered = threading.Event()

def slow_callback():
    entered.set()
    native_sleep(500)

timer = vlink.Timer(loop, 1, -1, slow_callback)
timer.start()
assert entered.wait(2.0)
timer = None
gc.collect()
assert loop.quit()
assert loop.wait_for_quit(2000)

# Replacing a callback must release the GIL while Timer waits for the active
# callback's recursive mutex.
for operation in ("set", "start"):
    loop = vlink.MessageLoop()
    assert loop.async_run()
    entered = threading.Event()
    timer = vlink.Timer(loop, 1, -1, slow_callback)
    timer.start()
    assert entered.wait(2.0)
    if operation == "set":
        timer.set_callback(lambda: None)
    else:
        timer.start(lambda: None)
    timer.stop()
    assert loop.quit()
    assert loop.wait_for_quit(2000)

# Deleting the last Python reference inside the callback must defer native
# destruction until the callback has unwound from the loop thread.
loop = vlink.MessageLoop()
assert loop.async_run()
done = threading.Event()
timer = None

def self_delete():
    global timer
    timer = None
    gc.collect()
    done.set()

timer = vlink.Timer(loop, 1, 1, self_delete)
timer.start()
assert done.wait(2.0)
assert loop.quit()
assert loop.wait_for_quit(2000)

# Keep the sole loop owner alive until the deferred timer cleanup has detached
# from it. Releasing the loop on its own callback thread is not a valid teardown.
loop = vlink.MessageLoop()
assert loop.async_run()
done = threading.Event()
timer = None

def delete_timer_and_sole_loop_owner():
    global timer
    timer = None
    gc.collect()
    done.set()

timer = vlink.Timer(loop, 1, 1, delete_timer_and_sole_loop_owner)
loop = None
gc.collect()
timer.start()
assert done.wait(2.0)

loop = vlink.MessageLoop()
assert loop.async_run()
entered = threading.Event()

def detach_while_running():
    entered.set()
    native_sleep(500)

timer = vlink.Timer(loop, 1, -1, detach_while_running)
loop = None
gc.collect()
timer.start()
assert entered.wait(2.0)
assert timer.detach()

loop = vlink.MessageLoop()
assert loop.async_run()
done = threading.Event()
timer = None
process = vlink.Process()
process.set_inherit_environment(True)

def nested_state_callback(state):
    global timer
    if state == vlink.Process.State.Starting:
        timer = None
        gc.collect()

def outer_timer_callback():
    process.start(sys.executable, ["-c", "pass"])
    done.set()

process.register_state_changed_callback(nested_state_callback)
timer = vlink.Timer(loop, 1, 1, outer_timer_callback)
loop = None
gc.collect()
timer.start()
assert done.wait(2.0)
assert process.wait_for_finished(3000)
process = None
gc.collect()
'''
    subprocess.run(
        [sys.executable, "-c", lifetime_check],
        check=True,
        capture_output=True,
        text=True,
        timeout=10.0,
    )

    replacement_check = r'''
import threading
import weakref
import vlink

for operation in ("drop", "detach", "attach"):
    run_gate = threading.Event()
    destroyed = threading.Event()
    released = threading.Event()
    other = vlink.MessageLoop()

    class Owner:
        def tick(self):
            assert run_gate.wait(2.0)
            self.timer.set_callback(lambda: None)

        def __del__(self):
            if operation == "detach":
                assert self.timer.detach()
            elif operation == "attach":
                assert self.timer.attach(other)
            destroyed.set()

    loop = vlink.MessageLoop()
    loop_ref = weakref.ref(loop, lambda _: released.set())
    owner = Owner()
    owner.timer = vlink.Timer(loop, 1, 1, owner.tick)
    assert loop.async_run()
    owner.timer.start()
    del owner, loop
    run_gate.set()
    assert destroyed.wait(2.0)
    assert released.wait(2.0)

saved = []

class Revivable(vlink.MessageLoop):
    def __del__(self):
        saved.append(self)

loop = Revivable()
assert loop.async_run()
timer = vlink.Timer(loop)
del loop
assert timer.detach()
assert saved[0].is_running()
assert saved[0].quit()
assert saved[0].wait_for_quit(2000)
saved.clear()

for phase in ("idle", "pending", "completed"):
    entered = threading.Event()
    run_gate = threading.Event()
    destroying = threading.Event()
    destroy_gate = threading.Event()
    destroyed = threading.Event()

    class Callback:
        def __call__(self):
            entered.set()
            assert run_gate.wait(5.0)

        def __del__(self):
            destroying.set()
            destroy_gate.wait(5.0)
            destroyed.set()

    loop = vlink.MessageLoop()
    timer = vlink.Timer(loop, 1, 1)
    worker = None
    if phase == "pending":
        timer.set_callback(lambda: (entered.set(), run_gate.wait(5.0)))
    else:
        timer.set_callback(Callback())
    if phase != "idle":
        assert loop.async_run()
        timer.start()
        assert entered.wait(5.0)
    if phase == "pending":
        timer.set_callback(Callback())
    if phase == "completed":
        timer.set_callback(lambda: None)
        run_gate.set()
    else:
        worker = threading.Thread(target=lambda: timer.set_callback(lambda: None))
        worker.start()
    assert destroying.wait(5.0)
    timer.restart()
    destroy_gate.set()
    run_gate.set()
    assert destroyed.wait(5.0)
    if worker is not None:
        worker.join(5.0)
        assert not worker.is_alive()
    timer.stop()
    if phase != "idle":
        assert loop.quit()
        assert loop.wait_for_quit(5000)
    del timer, loop
'''
    subprocess.run(
        [sys.executable, "-c", replacement_check],
        check=True,
        capture_output=True,
        text=True,
        timeout=20.0,
    )

    # TIMER_INFINITE constant
    assert _vlink.TIMER_INFINITE == -1

    loop.quit()
    loop.wait_for_quit(2000)
    print("[PASS] Timer extended")


def test_wheel_timer_extended():
    wheel = _vlink.WheelTimer(32, 10)
    assert not wheel.is_running()
    wheel.set_catchup_limit(4)

    pending_key = wheel.add(100, lambda key: None)
    assert isinstance(pending_key, int)
    assert isinstance(wheel.get_remaining_time(pending_key), int)
    assert wheel.remove(pending_key)
    assert wheel.get_remaining_time(pending_key) == 0

    fired = threading.Event()
    wheel.add(10, lambda key: fired.set())
    wheel.start()
    assert fired.wait(1.0)
    wheel.stop()
    assert not wheel.is_running()

    deadlock_check = """
import ctypes
import gc
import os
import vlink

def hold_gil(milliseconds):
    if os.name == "nt":
        ctypes.PyDLL("kernel32").Sleep(milliseconds)
    else:
        ctypes.PyDLL(None).usleep(milliseconds * 1000)

wheel = vlink.WheelTimer(32, 1)
wheel.add(1, lambda key: None)
wheel.start()
hold_gil(50)
wheel.stop()

wheel = vlink.WheelTimer(32, 1)
wheel.add(1, lambda key: None)
wheel.start()
hold_gil(50)
del wheel
gc.collect()
"""
    subprocess.run(
        [sys.executable, "-c", deadlock_check],
        check=True,
        capture_output=True,
        text=True,
        timeout=3.0,
    )
    print("[PASS] WheelTimer extended")


def test_thread_pool_extended():
    pool = _vlink.ThreadPool(2)
    assert pool.get_max_task_count() >= 0
    pool.set_strategy(_vlink.ThreadPoolStrategy.Block)
    assert pool.get_strategy() == _vlink.ThreadPoolStrategy.Block

    done = threading.Event()
    count = [0]
    lock = threading.Lock()

    def task():
        with lock:
            count[0] += 1
            if count[0] >= 4:
                done.set()

    for _ in range(4):
        assert pool.post_task(task) is True
    assert done.wait(2.0)
    assert count[0] >= 4
    assert pool.shutdown() is True
    assert pool.post_task(lambda: None) is False

    pool2 = _vlink.ThreadPool(1, _vlink.ThreadPoolType.Normal)
    assert pool2.get_type() == _vlink.ThreadPoolType.Normal
    assert pool2.shutdown() is True
    print("[PASS] ThreadPool extended")


def test_callback_owner_lifetimes():
    lifetime_check = r'''
import ctypes
import gc
import os
import threading
import time
import weakref
import vlink

def native_sleep(milliseconds):
    if os.name == "nt":
        ctypes.CDLL("kernel32").Sleep(milliseconds)
    else:
        ctypes.CDLL(None).usleep(milliseconds * 1000)

for owner_type in (vlink.MessageLoop, lambda: vlink.MultiLoop(1), lambda: vlink.ThreadPool(1)):
    entered = threading.Event()
    owner = owner_type()
    owner.post_task(lambda: (entered.set(), native_sleep(300)))
    if not isinstance(owner, vlink.ThreadPool):
        assert owner.async_run()
    assert entered.wait(2.0)
    owner = None
    gc.collect()

for owner_type in (vlink.MessageLoop, lambda: vlink.MultiLoop(1), lambda: vlink.ThreadPool(1)):
    done = threading.Event()
    owner = owner_type()
    ref = weakref.ref(owner)

    def self_delete():
        global owner
        owner = None
        gc.collect()
        done.set()

    is_thread_pool = isinstance(owner, vlink.ThreadPool)
    owner.post_task(self_delete)
    if not is_thread_pool:
        assert owner.async_run()
    assert done.wait(2.0)
    for _ in range(100):
        if ref() is None:
            break
        gc.collect()
        time.sleep(0.01)
    assert ref() is None

url = "intra://python/callback-owner-lifetime"
subscriber = vlink.Subscriber(url)
publisher = vlink.Publisher(url)
entered = threading.Event()

def node_callback(data):
    entered.set()
    native_sleep(300)

assert subscriber.listen(node_callback)
subscriber_ref = weakref.ref(subscriber)
thread = threading.Thread(target=lambda: publisher.publish(b"payload"))
thread.start()
assert entered.wait(2.0)
subscriber = None
gc.collect()
thread.join(2.0)
assert not thread.is_alive()
for _ in range(100):
    if subscriber_ref() is None:
        break
    gc.collect()
    time.sleep(0.01)
assert subscriber_ref() is None
time.sleep(0.2)
publisher.deinit()

url = "intra://python/explicit-deinit-lifetime"
subscriber = vlink.Subscriber(url)
publisher = vlink.Publisher(url)
entered = threading.Event()
assert subscriber.listen(lambda data: (entered.set(), native_sleep(300)))
thread = threading.Thread(target=lambda: publisher.publish(b"payload"))
thread.start()
assert entered.wait(2.0)
assert subscriber.deinit()
thread.join(2.0)
assert not thread.is_alive()
publisher.deinit()
'''
    subprocess.run(
        [sys.executable, "-c", lifetime_check],
        check=True,
        timeout=8.0,
    )
    print("[PASS] callback-owner lifetimes")


def test_fixed_utf8_fields():
    def check(obj, setter, getter, fitting, truncated):
        getattr(obj, setter)(fitting)
        assert getattr(obj, getter)() == fitting
        getattr(obj, setter)(truncated)
        assert getattr(obj, getter)() == truncated[:-1]

    check(_vlink.OccupancyGrid(), "set_map_id", "map_id", "a" * 12 + "中", "a" * 13 + "中")
    check(_vlink.Tensor(), "set_name", "name", "a" * 28 + "中", "a" * 29 + "中")
    check(_vlink.Tensor(), "set_model_id", "model_id", "a" * 28 + "中", "a" * 29 + "中")
    check(_vlink.Tensor(), "set_layout", "layout", "a" * 12 + "中", "a" * 13 + "中")
    check(_vlink.ObjectArray(), "set_source_id", "source_id", "a" * 12 + "中", "a" * 13 + "中")
    check(_vlink.AudioFrame(), "set_codec", "codec", "a" * 12 + "中", "a" * 13 + "中")
    check(_vlink.AudioFrame(), "set_language", "language", "a" * 4 + "中", "a" * 5 + "中")

    header = _vlink.ZeroCopyHeader()
    header.frame_id = "a" * 13 + "中"
    assert header.frame_id == "a" * 13

    obj = _vlink.ObjectArray.Object()
    obj.label = "a" * 29 + "中"
    assert obj.label == "a" * 29

    qos = _vlink.Qos()
    qos.name = "a" * 17 + "中"
    assert qos.name == "a" * 17
    print("[PASS] fixed UTF-8 fields")


def test_process():
    py = sys.executable
    tmp_dir = tempfile.gettempdir()

    # Static execute
    ret = _vlink.Process.execute(py, ["-c", "print('hello')"])
    assert ret == 0

    # Instance-based
    p = _vlink.Process()
    assert p.get_state() == _vlink.Process.State.NotRunning

    p.set_working_directory(tmp_dir)
    assert p.get_working_directory() == tmp_dir

    p.set_inherit_environment(True)
    assert p.get_inherit_environment()

    p.set_process_mode(_vlink.Process.Mode.Merged)
    assert p.get_process_mode() == _vlink.Process.Mode.Merged

    # Run a command and read output
    p2 = _vlink.Process()
    p2.set_inherit_environment(True)
    p2.set_process_mode(_vlink.Process.Mode.Merged)
    p2.start(py, ["-c", "print('hello_vlink')"])
    p2.wait_for_finished(5000)
    output = p2.read_all()
    assert b"hello_vlink" in output
    assert p2.get_exit_code() == 0
    assert p2.get_exit_status() == _vlink.Process.ExitStatus.Normal

    # start_command
    p3 = _vlink.Process()
    p3.set_inherit_environment(True)
    p3.set_process_mode(_vlink.Process.Mode.Merged)
    escaped_py = py.replace("\\", "\\\\").replace('"', '\\"')
    p3.start_command(f'"{escaped_py}" -c print(12345)')
    p3.wait_for_finished(5000)
    out3 = p3.read_all()
    assert b"12345" in out3

    # start_detached
    assert _vlink.Process.start_detached(py, ["-c", "pass"])

    # Callbacks
    finished_info = [None]
    p4 = _vlink.Process()
    p4.set_inherit_environment(True)
    p4.register_finished_callback(lambda code, status: finished_info.__setitem__(0, (code, status)))
    p4.start(py, ["-c", "pass"])
    p4.wait_for_finished(5000)
    time.sleep(0.1)
    assert finished_info[0] is not None
    assert finished_info[0][0] == 0

    restart_error = []
    restart_checked = threading.Event()
    p4_restart = _vlink.Process()
    p4_restart.set_inherit_environment(True)

    def reject_restart_from_callback(code, status):
        try:
            p4_restart.start(py, ["-c", "pass"])
        except RuntimeError as exc:
            restart_error.append(str(exc))
        restart_checked.set()

    p4_restart.register_finished_callback(reject_restart_from_callback)
    p4_restart.start(py, ["-c", "pass"])
    assert restart_checked.wait(2.0)
    assert restart_error and "active callback" in restart_error[0]
    p4_restart.close()
    p4_restart.register_finished_callback(lambda code, status: None)

    p5 = _vlink.Process()
    p5.set_inherit_environment(True)
    p5.set_process_mode(_vlink.Process.Mode.Merged)
    p5.start(py, ["-c", "print('line_one')"])
    p5.wait_for_finished(5000)
    assert isinstance(p5.can_read_line_stdout(), bool)
    line = p5.read_line_stdout()
    assert line is None or b"line_one" in line

    p6 = _vlink.Process()
    p6.set_inherit_environment(True)
    p6.set_process_mode(_vlink.Process.Mode.Merged)
    p6.start(py, ["-c", "print('chunk')"])
    p6.wait_for_finished(5000)
    chunk_out = p6.read_stdout(0)
    assert isinstance(chunk_out, bytes)

    p7 = _vlink.Process()
    p7.set_inherit_environment(True)
    p7.set_process_mode(_vlink.Process.Mode.Merged)
    p7.start(py, ["-c", "import sys; sys.stdout.buffer.write(sys.stdin.buffer.read())"])
    assert p7.wait_for_started(5000)
    assert p7.write(bytearray(b"bytes_write_line\n"))
    p7.close_write_channel()
    p7.wait_for_finished(5000)
    assert b"bytes_write_line" in p7.read_all()

    assert _vlink.Process.INFINITE == -1
    assert _vlink.Process.DEFAULT_WAIT_TIMEOUT_MS == 3000

    # Process destruction joins its monitor thread. A ready-read callback can
    # be waiting for the GIL at that point, so exercise the race repeatedly in
    # an isolated subprocess and fail by timeout instead of hanging this suite.
    deadlock_check = r'''
import ctypes
import gc
import os
import sys
import threading
import vlink

entered = threading.Event()

def callback():
    entered.set()
    if os.name == "nt":
        ctypes.CDLL("kernel32").Sleep(500)
    else:
        ctypes.CDLL(None).usleep(500_000)

child_code = "import time\nprint('ready', flush=True)\ntime.sleep(60)"
process = vlink.Process()
process.set_inherit_environment(True)
process.register_ready_read_stdout_callback(callback)
process.start(sys.executable, ["-u", "-c", child_code])
assert process.wait_for_started(3000)
assert entered.wait(2.0)
del process
gc.collect()
'''
    subprocess.run(
        [sys.executable, "-c", deadlock_check],
        check=True,
        capture_output=True,
        text=True,
        timeout=4.0,
    )

    self_delete_check = r'''
import gc
import sys
import threading
import vlink

done = threading.Event()
destroyed = threading.Event()
allow_delete = threading.Event()
process = None

class Callback:
    def __call__(self):
        global process
        assert allow_delete.wait(2.0)
        process = None
        gc.collect()
        done.set()

    def __del__(self):
        destroyed.set()

child_code = "import time\nprint('ready', flush=True)\ntime.sleep(60)"
process = vlink.Process()
process.set_inherit_environment(True)
process.register_ready_read_stdout_callback(Callback())
process.start(sys.executable, ["-u", "-c", child_code])
allow_delete.set()
assert done.wait(2.0)
assert destroyed.wait(2.0)
'''
    subprocess.run(
        [sys.executable, "-c", self_delete_check],
        check=True,
        capture_output=True,
        text=True,
        timeout=4.0,
    )

    restart_check = r'''
import sys
import threading
import vlink

entered = threading.Event()
returned = threading.Event()
allow_return = threading.Event()

def finished(code, status):
    entered.set()
    allow_return.wait(5.0)
    returned.set()

process = vlink.Process()
process.set_inherit_environment(True)
process.register_finished_callback(finished)
process.start(sys.executable, ["-c", "pass"])
assert entered.wait(5.0)
threading.Timer(0.1, allow_return.set).start()
if sys.argv[1] == "start":
    process.start(sys.executable, ["-c", "pass"])
else:
    command = '"' + sys.executable.replace('\\', '\\\\').replace('"', '\\"') + '" -c pass'
    process.start_command(command)
assert returned.is_set()
assert process.wait_for_finished(5000)
process.close()
assert process.get_exit_code() == 0
process = None
'''
    for method in ("start", "start_command"):
        subprocess.run(
            [sys.executable, "-c", restart_check, method],
            check=True,
            capture_output=True,
            text=True,
            timeout=15.0,
        )

    print("[PASS] Process")


def test_utils_extended():
    native_keys = ("VLINK_DDS_NATIVE_IP", "VLINK_DISCOVERY_NATIVE_IP")
    native_values = {key: os.environ.get(key) for key in native_keys}
    try:
        for key in native_keys:
            os.environ.pop(key, None)
        assert _vlink.utils.get_native_ip() == "127.0.0.1"
        os.environ["VLINK_DISCOVERY_NATIVE_IP"] = "192.0.2.10"
        assert _vlink.utils.get_native_ip() == "192.0.2.10"
        os.environ["VLINK_DDS_NATIVE_IP"] = "192.0.2.20"
        assert _vlink.utils.get_native_ip() == "192.0.2.20"
        os.environ["VLINK_DDS_NATIVE_IP"] = ""
        assert _vlink.utils.get_native_ip() == "192.0.2.10"
        os.environ["VLINK_DISCOVERY_NATIVE_IP"] = ""
        assert _vlink.utils.get_native_ip() == "127.0.0.1"
    finally:
        for key, value in native_values.items():
            if value is None:
                os.environ.pop(key, None)
            else:
                os.environ[key] = value

    # New utils
    assert isinstance(_vlink.utils.get_app_path(), str)

    mid = _vlink.utils.get_machine_id()
    assert isinstance(mid, str)

    tid = _vlink.utils.get_native_thread_id()
    assert tid > 0

    tz = _vlink.utils.get_timezone_diff()
    assert isinstance(tz, int)

    cpu = _vlink.utils.get_cpu_usage()
    assert isinstance(cpu, float)

    mem = _vlink.utils.get_memory_usage()
    assert isinstance(mem, float)

    # is_process_running
    assert isinstance(_vlink.utils.is_process_running("nonexistent_12345"), bool)

    # check_singleton
    assert isinstance(_vlink.utils.check_singleton("py_test_singleton_" + str(os.getpid())), bool)

    # filter_available default false: returns full list
    addrs = _vlink.utils.get_all_ipv4_address(filter_available=False)
    assert isinstance(addrs, list)

    # get_dds_default_address respects max_count
    capped = _vlink.utils.get_dds_default_address(max_count=2)
    assert isinstance(capped, list) and len(capped) <= 2

    # set_thread_name without thread arg
    assert isinstance(_vlink.utils.set_thread_name("py_audit_thread"), bool)

    assert _vlink.utils.wait_for_device(tempfile.gettempdir(), 10, 1)

    print("[PASS] Utils extended")


def test_helpers_extended():
    assert _vlink.helpers.double_to_string(3.14159, 2) == "3.14"
    assert _vlink.helpers.hash_combine(123, 456) > 0
    assert _vlink.helpers.contains_substring("hello world", "world")
    assert not _vlink.helpers.contains_substring("hello", "xyz")

    # format_date
    date_str = _vlink.helpers.format_date(1700000000000000000)  # ns since epoch
    assert isinstance(date_str, str) and len(date_str) > 0

    # format_time_diff
    diff = _vlink.helpers.format_time_diff(3661000)
    assert isinstance(diff, str)

    # format_hex_number
    hex_str = _vlink.helpers.format_hex_number(255)
    assert "ff" in hex_str.lower() or "FF" in hex_str

    # convert_date_to_timestamp
    ts = _vlink.helpers.convert_date_to_timestamp("2024-01-01 00:00:00")
    assert isinstance(ts, int)

    # replace_string returns a new string (Python str is immutable)
    replaced = _vlink.helpers.replace_string("a-b-c", "-", "_")
    assert replaced == "a_b_c"
    assert _vlink.helpers.trim_string_view("  a b  ") == "a b"

    # format_hex_number_unsigned overload
    assert isinstance(_vlink.helpers.format_hex_number_unsigned(0xDEADBEEF), str)

    # local <-> utf8 round-trip is a no-op when the source is plain ASCII
    rt = _vlink.helpers.string_utf8_to_local(_vlink.helpers.string_local_to_utf8("ascii-text"))
    assert rt == "ascii-text"

    wide_text = "ascii-text-é"
    assert _vlink.helpers.string_to_wstring(wide_text) == wide_text
    assert _vlink.helpers.wstring_to_string(wide_text) == wide_text
    assert isinstance(_vlink.helpers.path_to_string("/tmp"), str)
    assert _vlink.helpers.split("a,b") == ["a", "b"]
    assert _vlink.helpers.split_view("a,b", ",") == ["a", "b"]
    assert _vlink.helpers.split_view("a,b") == ["a", "b"]
    assert _vlink.helpers.split_any(" a,b  c ") == ["a", "b", "c"]
    assert _vlink.helpers.split_any("a;b,c") == ["a;b", "c"]
    assert _vlink.helpers.split_any("a|b/c", "|/") == ["a", "b", "c"]
    assert _vlink.helpers.split_any_view("a|b, c") == ["a|b", "c"]
    assert _vlink.helpers.split_any_view("a;b,c") == ["a;b", "c"]
    assert _vlink.helpers.split_any_view("a|b/c", "|/") == ["a", "b", "c"]

    print("[PASS] Helpers extended")


def test_qos_enums():
    # Reliability::Kind
    assert _vlink.Qos.Reliability.Kind.BestEffort is not None
    assert _vlink.Qos.Reliability.Kind.Reliable is not None

    # History::Kind
    assert _vlink.Qos.History.Kind.KeepLast is not None
    assert _vlink.Qos.History.Kind.KeepAll is not None

    # Durability::Kind
    assert _vlink.Qos.Durability.Kind.Volatile is not None
    assert _vlink.Qos.Durability.Kind.TransientLocal is not None
    assert _vlink.Qos.Durability.Kind.Transient is not None
    assert _vlink.Qos.Durability.Kind.Persistent is not None

    # PublishMode::Kind
    assert _vlink.Qos.PublishMode.Kind.Sync is not None
    assert _vlink.Qos.PublishMode.Kind.ASync is not None

    # Liveliness::Kind
    assert _vlink.Qos.Liveliness.Kind.Automatic is not None

    # Full QoS construction
    qos = _vlink.Qos()
    qos.reliability.kind = _vlink.Qos.Reliability.Kind.Reliable
    qos.reliability.block_time = 100
    qos.history.kind = _vlink.Qos.History.Kind.KeepLast
    qos.history.depth = 10
    qos.durability.kind = _vlink.Qos.Durability.Kind.TransientLocal
    qos.publish_mode.kind = _vlink.Qos.PublishMode.Kind.ASync
    qos.deadline.period = 1000
    qos.lifespan.duration = 5000
    qos.latency_budget.duration = 50
    qos.resource_limits.max_samples = 100
    qos.additions.priority = _vlink.Qos.Additions.Priority.RealTime
    qos.additions.is_express = True
    qos.valid = True
    assert qos.valid
    qos.additions.priority = _vlink.Qos.Additions.Priority.Normal
    assert qos.additions.priority == _vlink.Qos.Additions.Priority.Normal

    qos.destination_order.kind = _vlink.Qos.DestinationOrder.Kind.SourceTimestamp
    assert qos.destination_order.kind == _vlink.Qos.DestinationOrder.Kind.SourceTimestamp
    qos.ownership.kind = _vlink.Qos.Ownership.Kind.Exclusive
    assert qos.ownership.kind == _vlink.Qos.Ownership.Kind.Exclusive

    qos.name = "py_audit_profile"
    assert qos.name == "py_audit_profile"
    long_name = "x" * 50
    qos.name = long_name
    assert qos.name == long_name[:19]

    print("[PASS] QoS enums & construction")


def test_url_remap():
    remap = _vlink.UrlRemap()
    assert not remap.is_valid()

    # Create a temp remap file
    remap_file = os.path.join(tempfile.mkdtemp(), "remap.json")
    with open(remap_file, "w") as f:
        f.write('{"old://topic": "new://topic"}')

    assert remap.load(remap_file)
    assert remap.is_valid()
    assert remap.convert("old://topic") == "new://topic"
    assert remap.convert("unchanged://topic") == "unchanged://topic"

    remap.set_enable_log(True)
    assert remap.is_enable_log()

    assert remap.unload()
    assert not remap.is_valid()

    os.remove(remap_file)
    print("[PASS] UrlRemap")


def test_node_common_apis():
    """Test Node<> shared methods via Publisher."""
    pub = _vlink.Publisher("intra://test/node_common", auto_init=False)

    # Discovery
    pub.set_discovery_enabled(False)
    assert not pub.get_discovery_enabled()
    pub.set_discovery_enabled(True)
    assert pub.get_discovery_enabled()

    # schema_type
    pub.set_ser_type("demo.proto.NodeCommon", _vlink.SchemaType.Protobuf)
    assert pub.get_ser_type() == "demo.proto.NodeCommon"
    assert pub.get_schema_type() == _vlink.SchemaType.Protobuf
    pub.set_ser_type("demo.proto.NodeCommonV2")
    assert pub.get_ser_type() == "demo.proto.NodeCommonV2"
    assert pub.get_schema_type() == _vlink.SchemaType.Protobuf
    pub.set_ser_type("")
    assert pub.get_ser_type() == ""
    assert pub.get_schema_type() == _vlink.SchemaType.Unknown
    pub.set_ser_type("demo.proto.NodeCommon", _vlink.SchemaType.Protobuf)

    # Safety quit
    pub.set_safety_quit(True)
    assert pub.get_safety_quit()
    pub.set_safety_quit(False)

    pub.init()

    node_loop = _vlink.MessageLoop()
    node_loop_refs = sys.getrefcount(node_loop)
    assert pub.attach(node_loop)
    assert sys.getrefcount(node_loop) == node_loop_refs + 1
    assert pub.detach()
    assert sys.getrefcount(node_loop) == node_loop_refs

    # DDS nodes support MessageLoop attachment. Releasing the node's retained
    # loop from the loop thread must be deferred until the current task exits;
    # otherwise MessageLoop::~MessageLoop attempts to join its own thread.
    node_loop_lifetime_check = r'''
import gc
import sys
import threading
import time
import vlink

loop = vlink.MessageLoop()
refs = sys.getrefcount(loop)
node = vlink.Publisher("dds://python/node-loop-main", auto_init=False)
assert node.attach(loop)
assert sys.getrefcount(loop) == refs + 1
assert node.detach()
assert sys.getrefcount(loop) == refs

# Destruction of an initialized attached node waits for the loop to become
# idle. The binding must release the GIL even when the node has no callbacks of
# its own, so an active Python loop task can finish.
loop = vlink.MessageLoop()
assert loop.async_run()
entered = threading.Event()

def slow_loop_task():
    entered.set()
    time.sleep(0.2)

assert loop.post_task(slow_loop_task)
assert entered.wait(2.0)
node = vlink.Publisher("dds://python/node-loop-external-delete", auto_init=False)
assert node.attach(loop)
assert node.init()
node = None
gc.collect()
assert loop.quit()
assert loop.wait_for_quit(2000)

loop = vlink.MessageLoop()
done = threading.Event()
ended = threading.Event()
loop.register_end_handler(ended.set)
assert loop.async_run()
node = vlink.Publisher("dds://python/node-loop-detach", auto_init=False)
assert node.attach(loop)

def detach_on_loop():
    assert node.detach()
    done.set()

assert loop.post_task(detach_on_loop)
loop = None
gc.collect()
assert done.wait(2.0)
assert ended.wait(2.0)

# Releasing the node's reference must not stop a loop that still has another
# Python owner.
loop = vlink.MessageLoop()
refs = sys.getrefcount(loop)
assert loop.async_run()
node = vlink.Publisher("dds://python/node-loop-shared", auto_init=False)
assert node.attach(loop)
done = threading.Event()

def detach_from_shared_loop():
    assert node.detach()
    done.set()

assert loop.post_task(detach_from_shared_loop)
assert done.wait(2.0)
deadline = time.monotonic() + 2.0
while sys.getrefcount(loop) != refs and time.monotonic() < deadline:
    time.sleep(0.01)
assert sys.getrefcount(loop) == refs
assert loop.is_running()
assert loop.quit()
assert loop.wait_for_quit(2000)

loop = vlink.MessageLoop()
ended = threading.Event()
released = threading.Event()

class EndHandler:
    def __call__(self):
        ended.set()

    def __del__(self):
        released.set()

loop.register_end_handler(EndHandler())
assert loop.async_run()
holder = [vlink.Publisher("dds://python/node-loop-delete", auto_init=False)]
assert holder[0].attach(loop)
done = threading.Event()

def delete_on_loop():
    holder.clear()
    gc.collect()
    done.set()

assert loop.post_task(delete_on_loop)
loop = None
gc.collect()
assert done.wait(2.0)
assert ended.wait(2.0)
assert released.wait(2.0)
'''
    subprocess.run(
        [sys.executable, "-c", node_loop_lifetime_check],
        check=True,
        capture_output=True,
        text=True,
        timeout=5.0,
    )

    # Transport type
    assert pub.get_transport_type() == _vlink.TransportType.Intra
    assert not pub.set_network_priority(6)
    assert _vlink.TransportType.Someip != _vlink.TransportType.VSomeip

    # Properties
    pub.set_property("test_key", "test_val")
    assert pub.get_property("test_key") == "test_val"

    pub.deinit()
    print("[PASS] Node common APIs")


def test_node_wire_meta_validation():
    raw_pub = _vlink.Publisher("intra://test/raw_ser_only", ser_type="raw", auto_init=False)
    assert raw_pub.get_ser_type() == "raw"
    assert raw_pub.get_schema_type() == _vlink.SchemaType.Raw

    try:
        _vlink.Publisher(
            "intra://test/invalid_schema_only",
            schema_type=_vlink.SchemaType.Protobuf,
            auto_init=False,
        )
        assert False, "Expected ValueError for schema_type without ser_type"
    except ValueError:
        pass

    pub = _vlink.Publisher(
        "intra://test/valid_wire_meta",
        ser_type="demo.proto.Valid",
        schema_type=_vlink.SchemaType.Protobuf,
        auto_init=False,
    )
    assert pub.get_ser_type() == "demo.proto.Valid"
    assert pub.get_schema_type() == _vlink.SchemaType.Protobuf

    cfg = _vlink.SecurityConfig()
    cfg.key = "python-api-key"
    sec_pub = _vlink.SecurityPublisher("shm://test/security_raw_ser_only", cfg, ser_type="raw", auto_init=False)
    assert sec_pub.get_ser_type() == "raw"
    assert sec_pub.get_schema_type() == _vlink.SchemaType.Raw
    print("[PASS] Node wire_meta validation")


def test_getter_change_reporting():
    getter = _make_node(_vlink.Getter, "intra://test/cr")
    getter.set_change_reporting(True)
    assert getter.get_change_reporting()
    getter.set_change_reporting(False)
    assert not getter.get_change_reporting()
    getter.deinit()
    print("[PASS] Getter change_reporting")


def test_bag_extended():
    bag_path = os.path.join(tempfile.mkdtemp(), "ext_test.vdb")

    # Writer with split callback
    cfg = _vlink.BagWriter.Config()
    cfg.compress = _vlink.BagWriter.CompressType.LZAV
    cfg.ignore_compress_urls = {"intra://schema_cb"}
    w = _vlink.BagWriter.create(bag_path, cfg)
    w.async_run()

    explicit_schema = _vlink.SchemaData()
    explicit_schema.name = "demo.Explicit"
    explicit_schema.encoding = "protobuf"
    explicit_schema.schema_type = _vlink.SchemaType.Protobuf
    explicit_schema.data = _vlink.Bytes.from_bytes(b"explicit-schema")
    assert w.push_schema(explicit_schema)

    callback_calls = []
    writer_callback_replace_error = []
    writer_ref = weakref.ref(w)

    def schema_callback(ser_type, schema_type):
        callback_calls.append((ser_type, schema_type))
        try:
            writer_ref().register_schema_callback(lambda *_: None)
        except RuntimeError as exc:
            writer_callback_replace_error.append(str(exc))
        schema = _vlink.SchemaData()
        schema.name = ser_type
        schema.encoding = "protobuf"
        schema.schema_type = schema_type
        schema.data = _vlink.Bytes.from_bytes(b"callback-schema")
        return schema

    w.register_schema_callback(schema_callback)
    for i in range(5):
        frame = _bag_frame("intra://t", "raw", _vlink.SchemaType.Raw, _vlink.ActionType.Publish, f"m{i}".encode())
        timestamp = w.push(frame)
        assert isinstance(timestamp, int)
    schema_timestamp = w.push(_bag_frame(
        "intra://schema_cb",
        "demo.Callback",
        _vlink.SchemaType.Protobuf,
        _vlink.ActionType.Publish,
        b"schema-msg",
    ))
    assert isinstance(schema_timestamp, int)
    time.sleep(0.05)
    timestamp = w.push(_bag_frame("intra://t", "raw", _vlink.SchemaType.Raw, _vlink.ActionType.Publish, b"queued"))
    assert isinstance(timestamp, int)
    time.sleep(0.2)
    assert w.wait_for_idle(5000)
    assert writer_callback_replace_error and "active Python callback" in writer_callback_replace_error[0]
    w.quit()
    assert w.wait_for_quit(5000)
    w.close()
    assert not w.fail()
    del w  # release writer before opening reader

    # filter_get (shared instance management) - uses separate file
    filter_path = bag_path + ".filter_test.vdb"
    w2 = _vlink.BagWriter.filter_get(filter_path)
    assert w2 is not None
    del w2  # release before reader opens bag_path
    assert _vlink.BagWriter.create(os.path.join(tempfile.mkdtemp(), "bad.unknown")) is None
    assert _vlink.BagWriter.filter_get(os.path.join(tempfile.mkdtemp(), "bad.unknown")) is None

    # Reader with check/reindex
    r = _vlink.BagReader.create(bag_path)
    reader_refcount = sys.getrefcount(r)
    info = r.get_info()
    assert sys.getrefcount(r) == reader_refcount + 1
    assert info.message_count >= 5
    assert info.storage_type == "SQLite3"
    metas = {meta.url: meta for meta in info.url_metas}
    assert metas["intra://t"].schema_type == _vlink.SchemaType.Raw
    assert r.get_schema_type("intra://t") == _vlink.SchemaType.Raw
    schemas = r.detect_schema()
    schema_names = {schema.name for schema in schemas}
    assert "demo.Explicit" in schema_names

    # Start loop first (check/reindex run async tasks on the loop)
    r.async_run()

    # check integrity
    check_ok = r.check()
    assert isinstance(check_ok, bool)

    # reindex (may return False if already indexed, that's OK)
    reindex_result = r.reindex()
    assert isinstance(reindex_result, bool)

    # Status callback
    statuses = []
    r.register_status_callback(lambda s: statuses.append(s))

    # Playback
    msgs = []
    outputs = []
    reader_callback_replace_error = []
    reader_ref = weakref.ref(r)
    done = threading.Event()

    def on_output(frame):
        if not reader_callback_replace_error:
            try:
                reader_ref().register_output_callback(lambda _: None)
            except RuntimeError as exc:
                reader_callback_replace_error.append(str(exc))
        outputs.append((frame.timestamp, frame.url, frame.action_type, frame.data))
        msgs.append(frame.data)

    r.register_output_callback(on_output)
    r.register_finish_callback(lambda intr: done.set())

    cfg2 = _vlink.BagReader.Config()
    cfg2.rate = 100.0
    cfg2.force_delay = 0
    cfg2.auto_quit = True
    r.play(cfg2)
    done.wait(10.0)

    assert len(msgs) >= 5
    assert reader_callback_replace_error and "active Python callback" in reader_callback_replace_error[0]
    assert b"m0" in msgs
    assert all(type(action) is type(_vlink.ActionType.Publish) for _, _, action, _ in outputs)

    r.quit()
    r.wait_for_quit(5000)
    del info, metas, r
    gc.collect()

    os.remove(bag_path)
    print("[PASS] Bag extended")


def test_bag_writer_explicit_zero_timestamp():
    bag_path = os.path.join(tempfile.mkdtemp(), "zero_ts.vdb")
    cfg = _vlink.BagWriter.Config()
    cfg.sync_mode = True
    w = _vlink.BagWriter.create(bag_path, cfg)
    timestamp = w.push(_bag_frame(
        "intra://zero_ts",
        "raw",
        _vlink.SchemaType.Raw,
        _vlink.ActionType.Publish,
        b"zero-ts",
        timestamp=0,
    ))
    assert timestamp == 0
    del w

    r = _vlink.BagReader.create(bag_path)
    outputs = []
    done = threading.Event()
    r.register_output_callback(
        lambda frame: outputs.append((frame.timestamp, frame.url, frame.action_type, frame.data))
    )
    r.register_finish_callback(lambda intr: done.set())
    r.async_run()
    cfg = _vlink.BagReader.Config()
    cfg.force_delay = 0
    cfg.auto_quit = True
    r.play(cfg)
    done.wait(5.0)

    assert outputs == [(0, "intra://zero_ts", _vlink.ActionType.Publish, b"zero-ts")]
    assert type(outputs[0][2]) is type(_vlink.ActionType.Publish)

    r.quit()
    r.wait_for_quit(5000)
    del r
    gc.collect()
    os.remove(bag_path)
    print("[PASS] BagWriter explicit timestamp=0")


def test_bag_writer_finalizes_prestart_frames():
    code = r'''
import sys
import vlink

writer = vlink.BagWriter.create(sys.argv[1])
schema = vlink.SchemaData()
schema.name = "demo.Prestart"
schema.encoding = "protobuf"
schema.schema_type = vlink.SchemaType.Protobuf
schema.data = vlink.Bytes.from_bytes(b"prestart-schema")
assert writer.push_schema(schema)
frame = vlink.Frame()
frame.url = "intra://prestart"
frame.ser_type = schema.name
frame.schema_type = schema.schema_type
frame.action_type = vlink.ActionType.Publish
frame.data = b"first"
frame.timestamp = 0
assert writer.push(frame) == 0
frame.data = b"second"
frame.timestamp = 1
assert (writer << frame) is writer
frame.data = b"changed"
if sys.argv[2] == "del":
    del writer
'''
    with tempfile.TemporaryDirectory() as directory:
        for suffix in (".vdb", ".vcap"):
            for mode in ("del", "exit"):
                path = os.path.join(directory, mode + suffix)
                subprocess.run([sys.executable, "-c", code, path, mode], check=True, timeout=10.0)
                reader = _vlink.BagReader.create(path, read_only=True)
                schemas = reader.detect_schema()
                assert any(s.name == "demo.Prestart" and bytes(s.data) == b"prestart-schema" for s in schemas)
                assert reader.open_cursor()
                assert [(frame.timestamp, bytes(frame.data)) for frame in reader] == [(0, b"first"), (1, b"second")]
                assert not reader.fail()
                del reader
    print("[PASS] BagWriter finalizes prestart frames")


def test_late_interpreter_cleanup():
    code = r'''
import atexit
import sys
import threading
import time
import weakref

class Handler:
    def __call__(self, *args):
        pass

def late():
    assert ref() is None
    assert timer_loop_ref() is None
    assert timer_handler_ref() is None
    assert callback_retiring.is_set()
    assert active_loop_ref() is None

    for start in (timer.restart, wheel.start, loop.async_run,
                  lambda: process.start(sys.executable, ["-c", "pass"]),
                  lambda: vlink.BagWriter.create(sys.argv[1])):
        try:
            start()
        except RuntimeError as error:
            assert "interpreter shutdown" in str(error)
        else:
            raise AssertionError("resource started after exit cleanup")
    print("late cleanup checked")

late_anchor = Handler()
weakref.finalize(late_anchor, late)
import vlink

def restart_during_cleanup():
    try:
        loop.async_run()
    except RuntimeError as error:
        assert "interpreter shutdown" in str(error)
    else:
        raise AssertionError("loop restarted after its exit hook")
    print("loop restart rejected")

handler = Handler()
ref = weakref.ref(handler)
writer = vlink.BagWriter.global_get()
writer.register_schema_callback(handler)
writer.register_split_callback(handler)
filtered_path = sys.argv[1] + ".filtered.vdb"
node = vlink.Publisher("dds://python/filtered-exit", auto_init=False)
node.set_record_path(filtered_path)
filtered = vlink.BagWriter.filter_get(filtered_path)
filtered.register_schema_callback(handler)
del writer, filtered, handler
assert ref() is not None
timer = vlink.Timer()
wheel = vlink.WheelTimer(16, 1)
loop = vlink.MessageLoop()
anchor = Handler()
weakref.finalize(anchor, restart_during_cleanup)
loop.register_begin_handler(lambda: None)
assert loop.async_run()

timer_loop = vlink.MessageLoop()
assert timer_loop.async_run()
timer_loop_ref = weakref.ref(timer_loop)
attached_timer = vlink.Timer(timer_loop)
del timer_loop
assert timer_loop_ref() is not None

timer_handler = Handler()
timer_handler_ref = weakref.ref(timer_handler)
configured_timer = vlink.Timer(1000, timer_handler)
del timer_handler
assert timer_handler_ref() is not None

callback_entered = threading.Event()
callback_release = threading.Event()
callback_retiring = threading.Event()

class ActiveHandler:
    def __call__(self):
        callback_entered.set()
        assert callback_release.wait(5.0)

    def __del__(self):
        callback_retiring.set()
        while final_timer.get_message_loop() is not None:
            time.sleep(0.001)
        active_timer.detach()
        print("active timer detached")

def release_active_handler():
    callback_release.set()
    assert callback_retiring.wait(2.0)
    if final_timer is not active_timer:
        assert active_timer.detach()

active_loop = vlink.MessageLoop()
active_loop_ref = weakref.ref(active_loop)
active_timer = vlink.Timer(active_loop, 1, 1, ActiveHandler())
final_timer = vlink.Timer(active_loop) if sys.argv[2] == "shared" else active_timer
assert active_loop.async_run()
active_timer.start()
assert callback_entered.wait(2.0)
active_timer.set_callback(lambda: None)
del active_loop
atexit.register(release_active_handler)

process = vlink.Process()
'''
    with tempfile.TemporaryDirectory() as directory:
        for mode in ("single", "shared"):
            late_path = os.path.join(directory, f"late-{mode}.vdb")
            env = dict(os.environ, VLINK_BAG_PATH=os.path.join(directory, f"global-{mode}.vdb"))
            result = subprocess.run([sys.executable, "-c", code, late_path, mode], env=env, check=True,
                                    capture_output=True, text=True, timeout=10.0)
            assert "loop restart rejected" in result.stdout.splitlines(), result.stderr
            assert "active timer detached" in result.stdout.splitlines(), result.stderr
            assert "late cleanup checked" in result.stdout.splitlines(), result.stderr
            assert not os.path.exists(late_path)


def test_bag_cursor_read():
    bag_path = os.path.join(tempfile.mkdtemp(), "cursor.vdb")

    w = _vlink.BagWriter.create(bag_path)
    assert w is not None
    w.async_run()
    for i in range(6):
        w.push(_bag_frame(
            "intra://cursor",
            "raw",
            _vlink.SchemaType.Raw,
            _vlink.ActionType.Publish,
            f"c{i}".encode(),
            timestamp=i * 10_000,
        ))
    assert not w.fail()
    assert bool(w)
    w.wait_for_idle()
    del w

    r = _vlink.BagReader.create(bag_path, read_only=True)
    assert r.open_cursor()
    payloads = [bytes(frame.data) for frame in r]
    assert payloads == [f"c{i}".encode() for i in range(6)], f"got {payloads}"
    assert r.eof()
    assert not r.fail()
    assert not bool(r)

    cfg = _vlink.BagReader.Config()
    cfg.begin_time = 30
    assert r.open_cursor(cfg)
    count = 0
    while True:
        frame = r.read_next()
        if frame is None:
            break
        count += 1
    assert count == 3, f"got {count}"

    del r
    os.remove(bag_path)
    print("[PASS] Bag cursor read")


def test_bag_writer_stream_fail_state():
    bag_path = os.path.join(tempfile.mkdtemp(), "stream_fail.vdb")
    w = _vlink.BagWriter.create(bag_path)
    assert w is not None
    w.async_run()

    assert bool(w)
    assert not w.fail()

    result = w << _bag_frame("", "raw", _vlink.SchemaType.Raw, _vlink.ActionType.Publish, b"x", timestamp=1)
    assert result is w
    assert w.fail()
    assert not bool(w)

    w.clear()
    assert not w.fail()
    assert bool(w)

    w << _bag_frame("intra://ok", "raw", _vlink.SchemaType.Raw, _vlink.ActionType.Publish, b"y", timestamp=2)
    assert not w.fail()

    del w
    del result
    os.remove(bag_path)
    print("[PASS] BagWriter stream fail-state")


def test_register_terminate_signal():
    signal_received = []
    signals = [signal.SIGINT, signal.SIGTERM]
    if hasattr(signal, "SIGHUP"):
        signals.append(signal.SIGHUP)
    previous = {sig: signal.getsignal(sig) for sig in signals}

    passthrough_check = """
import os
import signal
import vlink

def fail_callback(sig):
    raise RuntimeError("expected callback failure")

vlink.utils.register_terminate_signal(fail_callback, False, True)
signal.raise_signal(signal.SIGTERM)
print("still alive")
"""
    passthrough_result = subprocess.run(
        [sys.executable, "-c", passthrough_check],
        capture_output=True,
        text=True,
        timeout=10.0,
    )
    if os.name == "nt":
        assert passthrough_result.returncode != 0
    else:
        assert passthrough_result.returncode == -signal.SIGTERM
    assert "still alive" not in passthrough_result.stdout

    try:
        try:
            _vlink.utils.register_terminate_signal(lambda sig: None, True, True)
            assert False, "async pass-through must be rejected during registration"
        except ValueError:
            pass

        _vlink.utils.register_terminate_signal(signal_received.append)
        signal.raise_signal(signal.SIGTERM)
        assert signal_received == [signal.SIGTERM]
    finally:
        for sig, handler in previous.items():
            signal.signal(sig, handler)

    try:
        _vlink.utils.register_crash_signal(lambda sig: None)
        assert False, "fatal signal callbacks must be rejected for Python"
    except RuntimeError:
        pass

    print("[PASS] register_terminate_signal")


def test_ssl_options():
    ssl = _vlink.SslOptions()
    assert not ssl.is_valid()
    ssl.ca_file = "/tmp/ca.pem"
    assert ssl.is_valid()
    ssl.cert_file = "/tmp/cert.pem"
    ssl.key_file = "/tmp/key.pem"
    ssl.key_password = "secret"
    ssl.server_name = "localhost"
    ssl.ciphers = "AES256"
    ssl.verify_peer = True
    assert ssl.is_valid()
    print("[PASS] SslOptions")


def test_security():
    cfg = _vlink.SecurityConfig()
    cfg.key = "my_secret_key_16"
    cfg.advanced.aad_context = "python/security"
    cfg.advanced.replay_window = 0
    sec = _vlink.Security(cfg)
    plain = b"Hello VLink Security!"
    encrypted = sec.encrypt(plain)
    assert encrypted is not None
    assert encrypted != plain
    decrypted = sec.decrypt(encrypted)
    assert decrypted == plain
    assert sec.decrypt(encrypted) == plain
    print("[PASS] Security")


def test_security_set_callbacks():
    def xor_enc(data):
        return bytes(b ^ 0x5A for b in data)

    def xor_dec(data):
        return bytes(b ^ 0x5A for b in data)

    cfg = _vlink.SecurityConfig()
    cfg.encrypt_callback = xor_enc
    cfg.decrypt_callback = xor_dec
    sec = _vlink.Security(cfg)

    plain = b"custom-cipher-roundtrip"
    encrypted = sec.encrypt(plain)
    assert encrypted is not None and encrypted != plain
    decrypted = sec.decrypt(encrypted)
    assert decrypted == plain

    concurrent_check = r'''
import sys
import threading
import vlink

sys.setswitchinterval(60.0)
for method in ("encrypt", "decrypt", "is_configured", "can_encrypt", "can_decrypt"):
    entered = threading.Event()
    release = threading.Event()
    armed = threading.Event()
    completed = []

    def callback(data):
        if data == b"first":
            entered.set()
            assert release.wait(5.0)
        return data

    cfg = vlink.SecurityConfig()
    cfg.encrypt_callback = callback
    cfg.decrypt_callback = callback
    sec = vlink.Security(cfg)
    worker = threading.Thread(target=lambda: completed.append(sec.encrypt(b"first")))
    worker.start()
    assert entered.wait(5.0)
    payload = bytearray(b"second")

    def unblock():
        assert armed.wait(5.0)
        payload[:] = b"change"
        release.set()

    unblocker = threading.Thread(target=unblock)
    unblocker.start()
    armed.set()
    if method in ("encrypt", "decrypt"):
        assert getattr(sec, method)(payload) == b"second"
    else:
        assert getattr(sec, method)()
    worker.join(5.0)
    unblocker.join(5.0)
    assert not worker.is_alive()
    assert completed == [b"first"]
    sec = None
    cfg = None
'''
    subprocess.run(
        [sys.executable, "-c", concurrent_check],
        check=True,
        capture_output=True,
        text=True,
        timeout=20.0,
    )
    print("[PASS] Security callbacks (concurrency / mutable input)")


def test_server_async_reply():
    """Test Server listen_for_reply + reply binding without leaving a pending client request."""
    srv = _make_node(_vlink.Server, "intra://test/async_srv2")

    def on_request(req_id, req_data):
        assert isinstance(req_id, int)
        assert isinstance(req_data, (bytes, bytearray, memoryview))

    assert srv.listen_for_reply(on_request)
    assert srv.reply(0, b"resp") is False

    srv.deinit()
    print("[PASS] Server async reply (binding verified)")


def test_client_invoke_timeout_arg():
    cli = _vlink.Client("intra://test/client_timeout_arg", auto_init=False)
    cli.set_discovery_enabled(False)
    cli.init()
    try:
        assert cli.invoke(b"no-server", timeout_ms=20) is None
    finally:
        cli.deinit()
    print("[PASS] Client.invoke timeout_ms")


def test_client_async_invoke_future():
    url = "intra://test/client_async_invoke#queue"
    srv = _make_node(_vlink.Server, url)
    release_reply = threading.Event()

    def reply(data):
        if data in (b"cancel", b"interrupt"):
            assert release_reply.wait(5)
        return b"async:" + bytes(data)

    assert srv.listen(reply)
    cli = _make_node(_vlink.Client, url)
    try:
        assert cli.wait_for_connected(2000)
        future = cli.async_invoke(b"request")
        assert future.result(timeout=2.0) == b"async:request"

        cancelled = cli.async_invoke(b"cancel")
        assert cancelled.cancel()
        done, _ = concurrent.futures.wait([cancelled], timeout=0)
        assert cancelled in done
        assert list(concurrent.futures.as_completed([cancelled], timeout=0)) == [cancelled]
        release_reply.set()
        assert cli.async_invoke(b"next").result(timeout=2.0) == b"async:next"

        release_reply.clear()
        interrupted = cli.async_invoke(b"interrupt")
        error = KeyboardInterrupt()

        def interrupt_result(_):
            raise error

        interrupted.set_result = interrupt_result
        release_reply.set()
        assert interrupted.exception(timeout=2.0) is error
    finally:
        release_reply.set()
        cli.deinit()
        srv.deinit()
    print("[PASS] Client.async_invoke Future")


def test_client_pending_futures_on_shutdown():
    url = "intra://test/client_pending_futures"
    loop = _vlink.MessageLoop()
    server = _make_node(_vlink.Server, url)
    client = _vlink.Client(url, auto_init=False)
    client.set_discovery_enabled(False)
    try:
        assert server.attach(loop)
        assert server.listen(bytes)
        assert isinstance(client.async_invoke(b"before init").exception(timeout=0), RuntimeError)
        assert client.init()

        stale = client.async_invoke(b"stale")
        assert server.deinit()
        assert server.init()
        assert server.listen(bytes)
        assert loop.spin_once(False)
        assert stale.cancelled()
        assert concurrent.futures.wait([stale], timeout=0).done == {stale}

        first = client.async_invoke(b"first")
        second = client.async_invoke(b"second")
        next_requests = []
        first.add_done_callback(lambda _: next_requests.append(client.async_invoke(b"next")))
        client.interrupt()
        assert first.cancelled() and second.cancelled()
        assert len(next_requests) == 1 and not next_requests[0].done()

        assert client.deinit()
        assert next_requests[0].cancelled()
        assert isinstance(client.async_invoke(b"after deinit").exception(timeout=0), RuntimeError)
        assert client.init()
        last = client.async_invoke(b"last")
        ref = weakref.ref(client)
        del client
        assert ref() is None and last.cancelled()

        futures = [first, second, next_requests[0], last]
        done, _ = concurrent.futures.wait(futures, timeout=0)
        assert done == set(futures)
    finally:
        loop.quit(True)
        server.deinit()

    def wait_for_reply(target):
        deadline = time.monotonic() + 5.0
        while not target.get_task_count() and time.monotonic() < deadline:
            time.sleep(0.01)
        assert target.get_task_count()

    url = f"dds://python/pending_{uuid.uuid4().hex}"
    loop = _vlink.MessageLoop()
    server = _make_node(_vlink.Server, url)
    client = _make_node(_vlink.Client, url)
    try:
        assert server.listen(bytes)
        assert client.wait_for_connected(5000)
        assert client.attach(loop)
        pending = client.async_invoke(b"pending")
        wait_for_reply(loop)
        assert not pending.done()
        assert client.detach()
        assert pending.cancelled()
        assert client.async_invoke(b"next").result(timeout=5.0) == b"next"

        next_loop = _vlink.MessageLoop()
        replies = []

        def rebind(_):
            assert client.detach()
            assert client.attach(next_loop)
            replies.append(client.async_invoke(b"new"))
            wait_for_reply(next_loop)

        assert loop.spin_once(False)
        assert client.attach(loop)
        assert client.invoke_async(b"old", rebind)
        wait_for_reply(loop)
        assert loop.spin_once(False)
        assert next_loop.get_task_count() and not replies[0].done()
        assert next_loop.spin_once(False)
        assert replies[0].result(timeout=0) == b"new"
    finally:
        client.deinit()
        server.deinit()
    print("[PASS] Client pending Futures on interrupt, detach, deinit and destruction")


def test_security_client_response_decryption():
    url = f"shm2://py_secure_rpc_{uuid.uuid4().hex}?event=call#512"
    config = _vlink.SecurityConfig()
    config.encrypt_callback = bytes
    config.decrypt_callback = bytes
    try:
        server = _vlink.SecurityServer(url, config, auto_init=False)
    except RuntimeError as exc:
        if f"Unsupported url[{url}]." not in str(exc):
            raise
        print("[SKIP] security client response decryption (SHM2 unavailable)")
        return

    rejected = threading.Event()

    def decrypt(data):
        if data == b"bad":
            rejected.set()
            return None
        return data

    config.decrypt_callback = decrypt
    client = _vlink.SecurityClient(url, config, auto_init=False)
    callbacks = []
    try:
        assert server.init()
        assert server.listen(bytes)
        assert client.init()
        assert client.wait_for_connected(2000)
        error = client.async_invoke(b"bad").exception(timeout=2.0)
        assert isinstance(error, RuntimeError) and "decrypt" in str(error)
        rejected.clear()
        assert client.invoke_async(b"bad", callbacks.append)
        assert rejected.wait(2.0)
        assert client.async_invoke(b"ok").result(timeout=2.0) == b"ok"
        assert not callbacks
    finally:
        client.deinit()
        server.deinit()
    print("[PASS] SecurityClient response decryption")


def test_fire_forget_method_bindings():
    received = []
    ev = threading.Event()

    srv = _make_node(_vlink.FireForgetServer, "intra://test/fire_forget_method")
    srv.listen(lambda data: (received.append(bytes(data)), ev.set()))

    cli = _make_node(_vlink.FireForgetClient, "intra://test/fire_forget_method")
    assert cli.wait_for_connected(2000)
    assert cli.send(b"fire-and-forget")

    ev.wait(2.0)
    assert received == [b"fire-and-forget"]

    cli.deinit()
    srv.deinit()
    print("[PASS] FireForgetServer/FireForgetClient")


def test_exec_task():
    """Test MessageLoop exec_task with delay."""
    loop = _vlink.MessageLoop()
    loop.async_run()

    done = threading.Event()
    t_start = time.time()

    ok = loop.exec_task(50, done.set)  # 50ms delay
    assert ok
    done.wait(2.0)
    elapsed = (time.time() - t_start) * 1000
    assert elapsed >= 40, f"exec_task delay too short: {elapsed}ms"

    loop.quit()
    loop.wait_for_quit(2000)
    print("[PASS] exec_task")


def test_clock_environment():
    code = r'''
from vlink import Clock, ClockMode

assert Clock.now_ns() == 123456789
assert Clock.get_mode() == ClockMode.Sim
assert Clock.is_paused()
assert Clock.get_rate() == 2.5
'''
    env = dict(os.environ, VLINK_CLOCK_PLUGIN="sim", VLINK_CLOCK_START_NS="123456789",
               VLINK_CLOCK_PAUSED="1", VLINK_CLOCK_RATE="2.5")
    subprocess.run([sys.executable, "-c", code], env=env, check=True, timeout=15.0)
    print("[PASS] Clock environment")


def test_timer_constructors():
    loop = _vlink.MessageLoop()
    loop.async_run()

    done = threading.Event()
    ticks = [0]

    # Full constructor: Timer(loop, interval_ms, loop_count, callback)
    timer = _vlink.Timer(loop, 50, 3, lambda: (ticks.__setitem__(0, ticks[0] + 1),
                                                 done.set() if ticks[0] >= 3 else None))
    timer.start()
    done.wait(3.0)
    assert ticks[0] >= 3, f"Timer ticked only {ticks[0]} times"
    timer.stop()

    configured_done = threading.Event()
    configured = _vlink.Timer(loop, 20, 1)
    configured.set_callback(configured_done.set)
    configured.start()
    configured_done.wait(2.0)
    assert configured_done.is_set()
    configured.stop()

    detached_configured_done = threading.Event()
    detached_configured = _vlink.Timer(20, 1)
    detached_configured.set_callback(detached_configured_done.set)
    assert detached_configured.attach(loop)
    detached_configured.start()
    detached_configured_done.wait(2.0)
    assert detached_configured_done.is_set()
    detached_configured.stop()

    detached_done = threading.Event()
    detached = _vlink.Timer(20, 1, detached_done.set)
    assert detached.attach(loop)
    detached.start()
    detached_done.wait(2.0)
    assert detached_done.is_set()
    detached.stop()

    shorthand_done = threading.Event()
    shorthand = _vlink.Timer(20, shorthand_done.set)
    shorthand.set_loop_count(1)
    assert shorthand.attach(loop)
    shorthand.start()
    shorthand_done.wait(2.0)
    assert shorthand_done.is_set()
    shorthand.stop()

    # Python must retain exactly the currently attached loop, without keeping
    # every former loop alive after reattach/detach or a failed reattach.
    first_loop = _vlink.MessageLoop()
    second_loop = _vlink.MessageLoop()
    first_refs = sys.getrefcount(first_loop)
    second_refs = sys.getrefcount(second_loop)
    owned_timer = _vlink.Timer(first_loop)
    assert sys.getrefcount(first_loop) == first_refs + 1
    assert owned_timer.attach(second_loop)
    assert sys.getrefcount(first_loop) == first_refs
    assert sys.getrefcount(second_loop) == second_refs + 1
    assert owned_timer.detach()
    assert sys.getrefcount(second_loop) == second_refs

    assert owned_timer.attach(first_loop)
    failed_loop = _vlink.MessageLoop()
    assert failed_loop.async_run()
    assert failed_loop.quit()
    assert failed_loop.wait_for_quit(2000)
    assert not owned_timer.attach(failed_loop)
    assert sys.getrefcount(first_loop) == first_refs

    retained_loop = _vlink.MessageLoop()
    retained_refs = sys.getrefcount(retained_loop)
    temporary_timer = _vlink.Timer(retained_loop)
    assert sys.getrefcount(retained_loop) == retained_refs + 1
    del temporary_timer
    assert sys.getrefcount(retained_loop) == retained_refs

    loop.quit()
    loop.wait_for_quit(2000)
    print("[PASS] Timer constructors")


def test_discovery_viewer_fields():
    try:
        dv = _vlink.DiscoveryViewer()
    except RuntimeError as exc:
        if "DiscoveryViewer: Failed to create socket" in str(exc):
            print("[SKIP] DiscoveryViewer fields (socket unavailable)")
            return
        raise

    info_list = dv.get_info_list()
    # Just verify types - may be empty if no services running
    assert isinstance(info_list, list)

    # Test convert_type_to_view
    view = _vlink.DiscoveryViewer.convert_type_to_view(1)  # kPublisher
    assert isinstance(view, str)
    assert _vlink.DiscoveryViewer.convert_type("Pub") == _vlink.ImplType.Publisher

    # Test get_listen_address
    addr = _vlink.DiscoveryViewer.get_listen_address()
    assert isinstance(addr, str)

    # Test get_listen_domain / get_listen_port
    domain = _vlink.DiscoveryViewer.get_listen_domain()
    assert isinstance(domain, int)
    assert 0 <= domain <= 255
    assert _vlink.DiscoveryViewer.get_listen_port() == 29600 + domain

    print("[PASS] DiscoveryViewer fields")


def test_discovery_viewer_lifecycle():
    """A running Python viewer receives real endpoint announcements."""
    code = r'''
import os
import sys
import threading
import vlink

mode = sys.argv[1]
filter_name = sys.argv[2]
filter_type = getattr(vlink.DiscoveryViewer.FilterType, filter_name)
url = "intra://python/discovery/" + mode + "/" + str(os.getpid())
seen = threading.Event()
viewer = None
publisher = None

try:
    if mode == "publisher_first":
        host = vlink.utils.get_host_name()
        assert host, "utils.get_host_name() returned empty string before socket init"
        publisher = vlink.Publisher(url, ser_type="raw", auto_init=False)
        publisher.set_discovery_enabled(True)
        publisher.init()
        viewer = vlink.DiscoveryViewer(filter_type)
        assert isinstance(viewer, vlink.MessageLoop)
        viewer.register_callback(lambda infos: seen.set() if any(info.url == url for info in infos) else None)
        assert viewer.async_run()
        assert viewer.is_running()
    else:
        viewer = vlink.DiscoveryViewer(filter_type)
        assert isinstance(viewer, vlink.MessageLoop)
        viewer.register_callback(lambda infos: seen.set() if any(info.url == url for info in infos) else None)
        assert viewer.async_run()
        assert viewer.is_running()
        publisher = vlink.Publisher(url, ser_type="raw", auto_init=False)
        publisher.set_discovery_enabled(True)
        publisher.init()
        host = vlink.utils.get_host_name()
        assert host, "utils.get_host_name() returned empty string"

    assert seen.wait(8.0), f"viewer did not receive the endpoint announcement ({mode}/{filter_name})"
    info = next(info for info in viewer.get_info_list() if info.url == url)
    assert len(info.process_list) == 1
    process = info.process_list[0]
    assert process.pid == os.getpid()
    assert process.host and process.name
    if len(host.encode("utf-8")) <= 50:
        assert process.host == host
    assert isinstance(process.ip_list, list) and process.ip_list
    assert all(isinstance(ip, str) and ip for ip in process.ip_list)
    assert process.ip_list == sorted(set(process.ip_list), key=lambda ip: tuple(map(int, ip.split("."))))
    assert not hasattr(process, "ip")
    assert viewer.get_ser_type(url) == "raw"
finally:
    if publisher is not None:
        publisher.deinit()
    if viewer is not None:
        viewer.quit()
        assert viewer.wait_for_quit(2000)
assert not viewer.is_running()
viewer = None
publisher = None
'''
    env = dict(
        os.environ,
        VLINK_DISCOVERY_DISABLE="0",
        VLINK_DISCOVERY_IP=os.environ.get("VLINK_DISCOVERY_IP") or "127.0.0.1",
    )
    cases = [
        ("viewer_first", "Native"),
        ("publisher_first", "Available"),
    ]
    for mode, filter_name in cases:
        try:
            subprocess.run(
                [sys.executable, "-c", code, mode, filter_name],
                env=env, check=True, capture_output=True, text=True, timeout=15.0,
            )
        except subprocess.CalledProcessError as error:
            raise AssertionError(
                f"DiscoveryViewer lifecycle ({mode}/{filter_name}) failed: "
                f"stdout={error.stdout!r} stderr={error.stderr!r}"
            ) from error
    print("[PASS] DiscoveryViewer lifecycle")


def test_discovery_domain_shifts_listen_port():
    """VLINK_DISCOVERY_DOMAIN shifts the listen port and falls back to 0 when invalid."""
    code = r'''
import sys
import vlink

expected = int(sys.argv[1])
assert vlink.DiscoveryViewer.get_listen_domain() == expected, vlink.DiscoveryViewer.get_listen_domain()
assert vlink.DiscoveryViewer.get_listen_port() == 29600 + expected, vlink.DiscoveryViewer.get_listen_port()
assert vlink.DiscoveryViewer.get_listen_address() == "239.255.0.100"
'''
    cases = [("7", 7), ("0", 0), ("255", 255), ("256", 0), ("-1", 0), ("abc", 0), ("1 ", 0), ("", 0)]

    for value, expected in cases:
        env = dict(os.environ, VLINK_DISCOVERY_DOMAIN=value, VLINK_DISCOVERY_DISABLE="1")
        try:
            subprocess.run(
                [sys.executable, "-c", code, str(expected)], env=env, check=True,
                capture_output=True, text=True, timeout=15.0,
            )
        except subprocess.CalledProcessError as error:
            raise AssertionError(
                f"VLINK_DISCOVERY_DOMAIN={value!r} expected domain {expected}: {error.stderr}"
            ) from error

    print("[PASS] DiscoveryViewer domain port shift")


def test_plugin_host_binding_contract():
    config = _vlink.TriggerRecorder.Config()
    assert config.default_pre_ms == 15000
    assert config.default_post_ms == 0
    assert config.max_cache_size == 2 * 1024 * 1024 * 1024
    assert config.max_dump_file_count == 10
    assert config.retention_guard_ms == 500
    assert config.enable_compress is False
    assert config.enable_chunk_crc is False
    config.enable_chunk_crc = True
    assert config.enable_chunk_crc is True
    assert config.overflow == _vlink.TriggerRecorder.OverflowPolicy.DropNewest
    assert not hasattr(config, "dds_ip")
    assert not hasattr(config, "bag_plugin_lib")
    assert not hasattr(config, "bag_plugin_dir")

    loader = _vlink.Plugin()
    missing_name = "__vlink_python_missing_plugin__"
    assert loader.load_bag_plugin(missing_name) is None
    assert loader.load_trigger_plugin(missing_name) is None
    print("[PASS] host-loaded plugin interface contract")


def test_trigger_recorder_lifecycle():
    config = _vlink.TriggerRecorder.Config()
    config.whitelist = ["intra://__python_trigger_test_absent__"]
    config.default_pre_ms = 0
    config.default_post_ms = 0
    config.retention_guard_ms = 0

    with tempfile.TemporaryDirectory() as dump_dir:
        config.dump_dir = dump_dir
        output_path = os.path.join(dump_dir, "python-trigger.vdb")

        try:
            recorder = _vlink.TriggerRecorder(config)
        except RuntimeError as exc:
            if "DiscoveryViewer: Failed to create socket" in str(exc):
                print("[SKIP] TriggerRecorder lifecycle (socket unavailable)")
                return
            raise

        assert not recorder.is_running()
        assert not recorder.is_dumping()
        assert hasattr(recorder, "bind_bag_interface")
        assert hasattr(recorder, "bind_trigger_interface")
        recorder.clear_bag_interface()
        recorder.clear_trigger_interface()
        assert recorder.async_run()
        assert recorder.is_running()

        params = _vlink.TriggerRecorder.TriggerParams()
        assert params.whitelist == set()
        assert params.blacklist == set()
        params.whitelist = {"intra://keep", "intra://drop"}
        params.blacklist = {"intra://drop"}
        assert params.whitelist == {"intra://keep", "intra://drop"}
        assert params.blacklist == {"intra://drop"}
        params.whitelist = set()
        params.blacklist = set()
        params.reason = "python-test"
        params.out_file = output_path
        assert recorder.dump(params)

        deadline = time.monotonic() + 5.0
        while recorder.is_dumping() and time.monotonic() < deadline:
            time.sleep(0.01)

        assert not recorder.is_dumping()
        assert os.path.isfile(output_path)

        recorder.quit()
        assert recorder.wait_for_quit(timeout_ms=5000)
        assert not recorder.is_running()

    print("[PASS] TriggerRecorder lifecycle and dump")


def test_utils_terminal():
    w, h = _vlink.utils.get_terminal_size()
    assert isinstance(w, int)
    assert isinstance(h, int)
    print(f"  Terminal size: {w}x{h}")
    print("[PASS] Utils terminal")


def test_api_surface():
    expected_exports = [
        "ImplType", "TransportType", "InitType", "SecurityType", "ActionType", "SchemaType", "LogLevel", "StatusType",
        "TimerMethod", "TimerAccuracy", "MessageLoopType", "MessageLoopStrategy", "TaskPriority",
        "ThreadPoolType", "ThreadPoolStrategy", "ClockMode", "TimeSyncPolicy",
        "Bytes", "Frame", "Version", "SchemaData", "SampleLostInfo",
        "Logger", "Clock", "ElapsedTimer", "DeadlineTimer", "MessageLoop", "MultiLoop", "Timer", "WheelTimer",
        "ThreadPool", "SpinLock", "CpuProfiler", "CpuProfilerGuard", "MemoryPool", "TimeSynchronizer",
        "Process", "UrlRemap",
        "Qos", "SslOptions", "Security", "SecurityConfig", "SecurityConfigAdvanced",
        "Publisher", "Subscriber", "Server", "Client", "FireForgetServer", "FireForgetClient", "Setter", "Getter",
        "SecurityPublisher", "SecuritySubscriber", "SecurityServer", "SecurityClient", "SecuritySetter",
        "SecurityGetter", "SecurityFireForgetServer", "SecurityFireForgetClient",
        "DiscoveryViewer", "BagPluginInterface", "TriggerPluginInterface", "Plugin", "BagWriter", "BagReader", "TriggerRecorder",
        "utils", "helpers", "quantize", "QosProfile", "Status",
        "log_trace", "log_debug", "log_info", "log_warn", "log_error", "log_fatal",
        "TIMER_INFINITE", "VERSION", "VERSION_MAJOR", "VERSION_MINOR", "VERSION_PATCH",
    ]
    if getattr(_vlink, "_HAS_MEMORY_RESOURCE", False):
        expected_exports.append("MemoryResource")

    for name in expected_exports:
        assert hasattr(_vlink, name), f"Missing module export: {name}"
        assert name in _vlink.__all__, f"Missing __all__ export: {name}"

    node_methods = [
        "init", "deinit", "set_discovery_enabled", "get_url", "get_transport_type",
        "get_schema_type", "set_ser_type", "get_ser_type", "set_property", "get_property",
        "get_discovery_enabled", "set_record_path", "set_ssl_options", "set_safety_quit",
        "get_safety_quit", "get_cpu_usage", "has_inited", "interrupt", "suspend", "resume",
        "is_suspend", "is_support_loan", "loan", "return_loan",
        "attach", "detach", "get_message_loop", "get_abstract_node", "get_status", "register_status_handler",
    ]
    for cls in (
        _vlink.Publisher, _vlink.Subscriber, _vlink.Server, _vlink.Client,
        _vlink.FireForgetServer, _vlink.FireForgetClient, _vlink.Setter, _vlink.Getter,
    ):
        for method in node_methods:
            assert hasattr(cls, method), f"{cls.__name__} missing method: {method}"
        for method in ("set_manual_unloan", "is_manual_unloan"):
            assert not hasattr(cls, method), f"{cls.__name__} still exposes removed method: {method}"

    class_methods = {
        _vlink.Publisher: ["detect_subscribers", "wait_for_subscribers", "has_subscribers", "publish",
                           "publish_fbb", "mark_as_setter"],
        _vlink.Subscriber: ["listen", "set_latency_and_lost_enabled", "is_latency_and_lost_enabled",
                            "get_latency", "get_lost", "mark_as_getter"],
        _vlink.Server: ["listen", "listen_for_reply", "reply"],
        _vlink.Client: ["detect_connected", "wait_for_connected", "is_connected", "invoke", "invoke_async",
                        "async_invoke"],
        _vlink.FireForgetServer: ["listen"],
        _vlink.FireForgetClient: ["detect_connected", "wait_for_connected", "is_connected", "send"],
        _vlink.Setter: ["set", "mark_as_publisher"],
        _vlink.Getter: ["listen", "get", "wait_for_value", "set_change_reporting", "get_change_reporting",
                        "set_latency_and_lost_enabled", "is_latency_and_lost_enabled", "get_latency", "get_lost",
                        "mark_as_subscriber"],
    }
    for cls, methods in class_methods.items():
        for method in methods:
            assert hasattr(cls, method), f"{cls.__name__} missing method: {method}"

    for cls in (
        _vlink.SecurityPublisher, _vlink.SecuritySubscriber, _vlink.SecurityServer, _vlink.SecurityClient,
        _vlink.SecurityFireForgetServer, _vlink.SecurityFireForgetClient, _vlink.SecuritySetter, _vlink.SecurityGetter,
    ):
        for method in node_methods:
            assert hasattr(cls, method), f"{cls.__name__} missing method: {method}"

    helper_exports = ["to_int", "to_long", "trim_string", "trim_string_view", "has_startwith", "has_endwith",
                      "split", "split_view", "split_any", "split_any_view",
                      "path_to_string"]
    for name in helper_exports:
        assert hasattr(_vlink.helpers, name), f"helpers missing function: {name}"

    removed_helper_exports = [
        "get_" + "split_" + "string",
        "get_" + "split_" + "string_view",
        "get_" + "split_" + "filter",
        "get_" + "split_" + "filter_view",
        "get_" + "pair_" + "string",
        "get_" + "pair_" + "string_view",
    ]
    for name in removed_helper_exports:
        assert not hasattr(_vlink.helpers, name), f"helpers still exports removed function: {name}"

    quantize_exports = ["encode_int16", "decode_int16"]
    for name in quantize_exports:
        assert hasattr(_vlink.quantize, name), f"quantize missing function: {name}"

    utils_exports = ["get_app_path", "get_host_name", "get_pid", "get_pid_str", "get_tmp_dir",
                     "register_terminate_signal", "wait_for_device"]
    for name in utils_exports:
        assert hasattr(_vlink.utils, name), f"utils missing function: {name}"

    assert hasattr(_vlink.BagWriter.Config, "ignore_compress_urls")
    assert hasattr(_vlink.BagWriter.Config, "sync_mode")
    writer_config = _vlink.BagWriter.Config()
    assert writer_config.enable_chunk_crc is False
    writer_config.enable_chunk_crc = True
    assert writer_config.enable_chunk_crc is True
    assert hasattr(_vlink.BagWriter.Config, "max_split_count")
    for method in (
        "register_schema_callback", "push_schema", "close", "fail", "clear", "__lshift__", "wait_for_idle",
    ):
        assert hasattr(_vlink.BagWriter, method), f"BagWriter missing method: {method}"
    for method in ("detect_schema", "open_cursor", "read_next", "eof", "fail", "__iter__", "__next__"):
        assert hasattr(_vlink.BagReader, method), f"BagReader missing method: {method}"
    assert hasattr(_vlink.DiscoveryViewer, "convert_type")
    assert not hasattr(_vlink.DiscoveryViewer, "global_get")
    assert hasattr(_vlink.Status, "is_for_writer")
    assert hasattr(_vlink.Status, "is_for_reader")

    print("[PASS] API surface")


def test_node_extended():
    sub = _vlink.Subscriber("intra://test/node_extended", auto_init=False)
    sub.set_discovery_enabled(False)
    sub.init()

    assert sub.get_message_loop() is None or hasattr(sub.get_message_loop(), "is_running")

    status = sub.get_status(_vlink.StatusType.SubscriptionMatched)
    assert status is None or isinstance(status, dict)
    assert _vlink.Status.is_for_reader(_vlink.StatusType.SubscriptionMatched)
    assert _vlink.Status.is_for_writer(_vlink.StatusType.PublicationMatched)
    assert sub.get_abstract_node() is None or isinstance(sub.get_abstract_node(), int)

    sub.deinit()
    print("[PASS] Node extended (get_message_loop / get_status)")


def test_node_role_swaps():
    pub = _vlink.Publisher("intra://test/role_swap_pub", auto_init=False)
    pub.set_discovery_enabled(False)
    pub.mark_as_setter()
    pub.init()
    pub.deinit()

    sub = _vlink.Subscriber("intra://test/role_swap_sub", auto_init=False)
    sub.set_discovery_enabled(False)
    sub.mark_as_getter()
    sub.init()
    sub.deinit()

    setter = _vlink.Setter("intra://test/role_swap_set", auto_init=False)
    setter.set_discovery_enabled(False)
    setter.mark_as_publisher()
    setter.init()
    setter.deinit()

    getter = _vlink.Getter("intra://test/role_swap_get", auto_init=False)
    getter.set_discovery_enabled(False)
    getter.mark_as_subscriber()
    getter.init()
    getter.deinit()
    print("[PASS] Publisher/Subscriber/Setter/Getter role swaps")


def test_explicit_loan_transfer():
    url = f"shm2://py_loan_{uuid.uuid4().hex}?event=data#512"
    try:
        pub = _vlink.Publisher(url, auto_init=False)
    except RuntimeError as exc:
        if f"Unsupported url[{url}]." not in str(exc):
            raise
        print("[SKIP] explicit loan transfer (SHM2 unavailable)")
        return

    sub = _vlink.Subscriber(url, auto_init=False)
    received = []
    event = threading.Event()
    try:
        assert pub.init()
        loan = pub.loan(1)
        assert loan.is_loaned()
        with memoryview(loan):
            assert not pub.publish(loan)
        assert loan.is_loaned() and loan.size() == 1
        assert pub.return_loan(loan)
        loan.clear()

        assert sub.init()
        assert sub.listen(lambda data: (received.append(bytes(data)), event.set()))
        assert pub.wait_for_subscribers(2000)
        loan = pub.loan(1)
        assert loan.is_loaned()
        view = memoryview(loan)
        view[0] = 42
        try:
            try:
                pub.publish(loan)
                assert False, "sending an exported loan must fail"
            except BufferError:
                pass
            assert loan.is_loaned() and loan.size() == 1
        finally:
            view.release()
        assert pub.publish(loan)
        assert loan.empty()
        assert event.wait(2)
        assert received == [b"*"]

        event.clear()
        loan = pub.loan(1)
        assert loan.is_loaned()
        with memoryview(loan) as view:
            view[0] = 43
        assert pub.publish_fbb(loan)
        assert loan.empty()
        assert event.wait(2)
        assert received == [b"*", b"+"]
    finally:
        pub.deinit()
        sub.deinit()

    url = f"shm2://py_loan_{uuid.uuid4().hex}?event=call#512"
    server = _vlink.Server(url, auto_init=False)
    client = _vlink.Client(url, auto_init=False)
    replies = []

    def reply(data):
        if not replies:
            rejected = server.loan(1)
            assert rejected.is_loaned()
            try:
                server.reply(0, rejected)
                assert False, "explicit reply in synchronous mode must fail"
            except RuntimeError:
                pass
            assert rejected.empty()
        loan = server.loan(1)
        assert loan.is_loaned()
        with memoryview(loan) as view:
            view[0] = data[0] + 1
        replies.append(loan)
        return loan

    try:
        assert server.init()
        assert server.listen(reply)
        assert client.init()
        assert client.wait_for_connected(2000)
        for mode in ("sync", "callback", "future") * 16:
            request = client.loan(1)
            assert request.is_loaned()
            with memoryview(request) as view:
                view[0] = 42
            if mode == "sync":
                assert client.invoke(request, timeout_ms=2000) == b"+"
            elif mode == "callback":
                received = []
                event.clear()
                assert client.invoke_async(request, lambda data: (received.append(bytes(data)), event.set()))
                assert event.wait(2)
                assert received == [b"+"]
            else:
                assert client.async_invoke(request).result(timeout=2) == b"+"
            assert request.empty()
            assert replies[-1].empty()
    finally:
        client.deinit()
        server.deinit()
    print("[PASS] explicit loan transfer and exported-view protection")


def test_implicit_recording_roles():
    probe_url = f"shm2://py_role_{uuid.uuid4().hex}?event=value#512"
    try:
        probe = _vlink.Publisher(probe_url, auto_init=False)
    except RuntimeError as exc:
        if f"Unsupported url[{probe_url}]." not in str(exc):
            raise
        print("[SKIP] implicit recording roles (SHM2 unavailable)")
        return
    del probe

    cases = (
        ("plain", False),
        ("before_init", True),
        ("after_init", False),
        ("duplicate_init", False),
        ("reinit", True),
        ("native_reverse", True),
    )
    for suffix in (".vdb", ".vcap"):
        for mode, field in cases:
            with tempfile.TemporaryDirectory() as directory:
                path = os.path.join(directory, "roles" + suffix)
                url = f"shm2://py_role_{uuid.uuid4().hex}?event=value#512"
                native = mode == "native_reverse"
                sender_type = _vlink.Setter if native else _vlink.Publisher
                receiver_type = _vlink.Getter if native else _vlink.Subscriber
                sender = sender_type(url, ser_type="raw", auto_init=False)
                receiver = receiver_type(url, ser_type="raw", auto_init=False)
                writer = None

                def mark():
                    if native:
                        sender.mark_as_publisher()
                        receiver.mark_as_subscriber()
                    else:
                        sender.mark_as_setter()
                        receiver.mark_as_getter()

                try:
                    for node in (sender, receiver):
                        node.set_discovery_enabled(False)
                        node.set_safety_quit(True)

                    if mode in ("before_init", "native_reverse"):
                        mark()
                    assert sender.init()
                    assert receiver.init()

                    if mode in ("after_init", "duplicate_init", "reinit"):
                        mark()
                    if mode == "duplicate_init":
                        assert not sender.init()
                        assert not receiver.init()
                    elif mode == "reinit":
                        assert sender.deinit()
                        assert receiver.deinit()
                        assert sender.init()
                        assert receiver.init()

                    writer = _vlink.BagWriter.filter_get(path)
                    assert writer is not None
                    sender.set_record_path(path)
                    receiver.set_record_path(path)
                    payload = b"role-regression"
                    received = threading.Event()
                    assert receiver.listen(lambda data: received.set() if data == payload else None)

                    deadline = time.monotonic() + 5.0
                    while not received.is_set() and time.monotonic() < deadline:
                        if native:
                            sender.set(payload)
                        else:
                            assert sender.publish(payload, force=True)
                        received.wait(0.02)
                    assert received.is_set(), (mode, suffix)
                finally:
                    sender.deinit()
                    receiver.deinit()
                    sender.set_record_path("")
                    receiver.set_record_path("")
                    if writer is not None:
                        assert writer.wait_for_idle(5000)
                        writer.quit()
                        assert writer.wait_for_quit(5000)
                        writer.close()
                        assert not writer.fail()

                reader = _vlink.BagReader.create(path, read_only=True)
                assert reader is not None
                assert reader.open_cursor()
                frames = list(reader)
                assert reader.eof()
                assert not reader.fail()
                assert frames
                assert all(frame.data == payload for frame in frames)
                expected = (
                    {_vlink.ActionType.Set, _vlink.ActionType.Get} if field else
                    {_vlink.ActionType.Publish, _vlink.ActionType.Subscribe}
                )
                assert {frame.action_type for frame in frames} == expected, (mode, suffix)
                metas = reader.get_info().url_metas
                assert metas
                assert all(meta.url_type == ("Field" if field else "Event") for meta in metas)
                if suffix == ".vcap":
                    assert {meta.action_type for meta in metas} == expected
                del metas, reader, writer, sender, receiver
    print("[PASS] implicit recording roles (init boundaries / VDB / VCAP)")


def test_security_node_bindings():
    def passthrough(data):
        return bytes(data)

    for cls in (
        _vlink.SecurityPublisher, _vlink.SecuritySubscriber, _vlink.SecurityServer, _vlink.SecurityClient,
        _vlink.SecurityFireForgetServer, _vlink.SecurityFireForgetClient, _vlink.SecuritySetter, _vlink.SecurityGetter,
    ):
        cfg = _vlink.SecurityConfig()
        cfg.key = "python-api-key"
        cfg.encrypt_callback = passthrough
        cfg.decrypt_callback = passthrough
        node = cls(
            f"shm://test/security_bindings_{cls.__name__}",
            cfg,
            ser_type="demo.SecurityBinding",
            schema_type=_vlink.SchemaType.Protobuf,
            auto_init=False,
        )
        assert node.get_transport_type() == _vlink.TransportType.Shm
        assert node.get_ser_type() == "demo.SecurityBinding"
        assert node.get_schema_type() == _vlink.SchemaType.Protobuf
        if cls is _vlink.SecurityFireForgetServer:
            assert hasattr(node, "listen")
        if cls is _vlink.SecurityFireForgetClient:
            assert hasattr(node, "send")

    assert _vlink.SecurityType.WithSecurity is not None
    assert _vlink.ActionType.Unknown is not None
    print("[PASS] Security node bindings")


def test_schema_data_and_version():
    schema = _vlink.SchemaData()
    assert not schema
    schema.name = "demo.Schema"
    schema.encoding = "protobuf"
    schema.schema_type = _vlink.SchemaType.Protobuf
    schema.data = _vlink.Bytes.from_bytes(b"schema")
    assert schema
    assert _vlink.SchemaData.is_valid_type(_vlink.SchemaType.Protobuf)
    assert _vlink.SchemaData.is_real_type(_vlink.SchemaType.Protobuf)
    assert _vlink.SchemaData.convert_type(_vlink.SchemaType.Protobuf) == "protobuf"
    assert _vlink.SchemaData.convert_encoding("proto") == _vlink.SchemaType.Protobuf
    assert _vlink.SchemaData.is_valid_type(_vlink.SchemaType.Cdr)
    assert not _vlink.SchemaData.is_real_type(_vlink.SchemaType.Cdr)
    assert _vlink.SchemaData.convert_type(_vlink.SchemaType.Cdr) == "cdr"
    assert _vlink.SchemaData.convert_encoding("cdr") == _vlink.SchemaType.Cdr
    assert _vlink.SchemaData.infer_ser_type("raw") == _vlink.SchemaType.Raw
    assert _vlink.SchemaData.resolve_type(_vlink.SchemaType.Unknown, "raw", "") == _vlink.SchemaType.Raw

    v1 = _vlink.Version.from_string("1.2.3")
    v2 = _vlink.Version(1, 2, 4)
    assert v1.is_valid()
    assert v1 < v2
    assert v2 > v1
    assert v1 != v2
    print("[PASS] SchemaData / Version helpers")


def test_log_fatal():
    assert callable(_vlink.log_fatal)
    try:
        _vlink.log_fatal("python_api regression: log_fatal smoke test")
    except RuntimeError:
        pass
    print("[PASS] log_fatal")


def test_publish_buffer_without_subscribers():
    pub = _make_node(_vlink.Publisher, f"intra://py_publish_empty_{uuid.uuid4().hex}#queue")
    try:
        assert not pub.has_subscribers()
        for send in (pub.publish, pub.publish_fbb):
            for size in (0, 64, 65535, 65536, 65537):
                payload = bytearray(size)
                assert not send(bytes(payload))
                with memoryview(payload) as view:
                    assert not send(view)
                    assert send(view, force=True)
                native = _vlink.Bytes.from_bytes(payload)
                with memoryview(native) as view:
                    assert not send(native)
                    assert send(native, force=True)
                    assert len(view) == size
                native.clear()
                payload.clear()

            with memoryview(bytes(131072))[::2] as strided:
                for invalid, error in ((None, TypeError), (strided, BufferError)):
                    for force in (False, True):
                        try:
                            send(invalid, force=force)
                        except error:
                            pass
                        else:
                            raise AssertionError("publish must validate its input buffer")
    finally:
        pub.deinit()


def test_has_subscribers_during_callback():
    code = r'''
import sys
import threading
import uuid

import vlink

sys.setswitchinterval(60.0)
entered = threading.Event()
querying = threading.Event()
finished = threading.Event()
exported = threading.Event()
loan = None
view = None

def receive(data):
    global view
    entered.set()
    querying.wait()
    if data == b"loan":
        view = memoryview(loan)
        exported.set()
    finished.set()

url = "intra://test/query_during_callback#queue"
pub = vlink.Publisher(url)
sub = vlink.Subscriber(url)
assert sub.listen(receive)
assert pub.publish(b"frame")
assert entered.wait(5.0)

querying.set()
assert pub.has_subscribers()
assert finished.wait(5.0)

pending = vlink.Subscriber(url, auto_init=False)
for action in ("construct", "init", "listen", "destroy"):
    entered.clear()
    querying.clear()
    finished.clear()
    assert pub.publish(b"frame")
    assert entered.wait(5.0)
    querying.set()
    if action == "construct":
        other = vlink.Subscriber(url)
    elif action == "init":
        assert pending.init()
    elif action == "listen":
        assert pending.listen(lambda data: None)
    else:
        del other
    assert finished.wait(5.0)
pending.deinit()

loan_url = f"shm2://py_query_loan_{uuid.uuid4().hex}?event=data#512"
try:
    owner = vlink.Publisher(loan_url, auto_init=False)
except RuntimeError as exc:
    if f"Unsupported url[{loan_url}]." not in str(exc):
        raise
    print("[SKIP] concurrent loan return (SHM2 unavailable)")
else:
    assert owner.init()
    loan = owner.loan(1)
    assert loan.is_loaned()
    entered.clear()
    querying.clear()
    exported.clear()
    assert pub.publish(b"loan")
    assert entered.wait(5.0)
    querying.set()
    assert exported.wait(5.0)
    try:
        owner.return_loan(loan)
    except BufferError:
        pass
    else:
        raise AssertionError("returning an exported loan must fail")
    try:
        pub.publish(loan)
    except BufferError:
        pass
    else:
        raise AssertionError("sending an exported loan must fail")
    assert view is not None
    view.release()
    assert owner.return_loan(loan)
    loan.clear()
    owner.deinit()

pub.deinit()
sub.deinit()
'''
    subprocess.run([sys.executable, "-c", code], check=True, timeout=15.0)


def test_security_publish_borrowed_buffer():
    url = f"shm2://py_security_loan_{uuid.uuid4().hex}?event=data&depth=2#128K"
    cfg = _vlink.SecurityConfig()
    cfg.encrypt_callback = bytes
    cfg.decrypt_callback = bytes
    try:
        pub = _vlink.SecurityPublisher(url, cfg, auto_init=False)
    except RuntimeError as exc:
        if f"Unsupported url[{url}]." not in str(exc):
            raise
        print("[SKIP] security publisher loan input (SHM2 unavailable)")
        return

    owner = _vlink.Publisher(url, auto_init=False)
    sub = _vlink.SecuritySubscriber(url, cfg, auto_init=False)
    expected = bytes(range(256)) * 256
    received = []
    delivered = threading.Event()
    try:
        assert owner.init()
        assert pub.init()
        loan = owner.loan(len(expected))
        assert loan.is_loaned()
        with memoryview(loan) as view:
            view[:] = expected
            assert not pub.publish(loan)
            assert pub.publish(loan, force=True)

        assert sub.init()
        assert sub.listen(lambda data: (received.append(data), delivered.set()))
        assert pub.wait_for_subscribers(2000)
        with memoryview(loan):
            assert pub.publish_fbb(loan)

        assert delivered.wait(2.0)
        assert received == [expected]
        assert loan.is_loaned()
        assert owner.return_loan(loan)
        loan.clear()

        delivered.clear()
        assert pub.publish(expected)
        assert delivered.wait(2.0)
        assert received == [expected, expected]
    finally:
        sub.deinit()
        pub.deinit()
        owner.deinit()


def test_publish_after_buffer_release():
    received = []
    loop = _vlink.MessageLoop()

    sub = _vlink.Subscriber("intra://test/owned_publish", auto_init=False)
    sub.set_discovery_enabled(False)
    sub.init()
    assert sub.attach(loop)
    assert sub.listen(received.append)

    pub = _vlink.Publisher("intra://test/owned_publish?type=queue", auto_init=False)
    pub.set_discovery_enabled(False)
    pub.init()
    try:
        assert pub.wait_for_subscribers(timeout_ms=2000)
        for size in (1, 96, 97, 65535, 65536, 65537):
            expected = (bytes(range(256)) * ((size + 255) // 256))[:size]
            payload = bytearray(expected)
            assert pub.publish(payload)
            payload.clear()
            assert loop.spin_once(False)
            assert received.pop() == expected
    finally:
        pub.deinit()
        sub.deinit()
    print("[PASS] queued delivery preserves bytes after the caller clears the buffer")


def test_publish_fbb_binding():
    received = []
    ev = threading.Event()

    sub = _vlink.Subscriber("intra://test/publish_fbb", auto_init=False)
    sub.set_discovery_enabled(False)
    sub.init()
    sub.listen(lambda data: (received.append(bytes(data)), ev.set()))

    pub = _vlink.Publisher("intra://test/publish_fbb?type=queue", auto_init=False)
    pub.set_discovery_enabled(False)
    pub.init()
    pub.wait_for_subscribers(timeout_ms=2000)

    payload = b"\x08\x00\x00\x00FBB-DATA"
    assert pub.publish_fbb(payload)

    ev.wait(timeout=2.0)
    assert received == [payload]

    pub.deinit()
    sub.deinit()
    print("[PASS] Publisher.publish_fbb")


if __name__ == "__main__":
    _vlink.Logger.init("full_test")
    print(f"VLink Full API Test - v{_vlink.VERSION}")
    print("=" * 60)

    test_bytes_extended()
    test_logger_extended()
    test_logger_handler_reset()
    test_logger_concurrent_handler_replacement()
    test_memory_resource_export()
    test_elapsed_timer_extended()
    test_deadline_timer_extended()
    test_message_loop_extended()
    test_message_loop_blocking_submission()
    test_timer_extended()
    test_wheel_timer_extended()
    test_thread_pool_extended()
    test_callback_owner_lifetimes()
    test_fixed_utf8_fields()
    test_process()
    test_utils_extended()
    test_helpers_extended()
    test_qos_enums()
    test_url_remap()
    test_node_common_apis()
    test_getter_change_reporting()
    test_bag_extended()
    test_bag_writer_explicit_zero_timestamp()
    test_bag_writer_finalizes_prestart_frames()
    test_late_interpreter_cleanup()
    test_bag_cursor_read()
    test_bag_writer_stream_fail_state()
    test_register_terminate_signal()
    test_ssl_options()
    test_security()
    test_security_set_callbacks()
    test_server_async_reply()
    test_client_invoke_timeout_arg()
    test_client_async_invoke_future()
    test_client_pending_futures_on_shutdown()
    test_security_client_response_decryption()
    test_fire_forget_method_bindings()
    test_exec_task()
    test_clock_environment()
    test_timer_constructors()
    test_discovery_viewer_fields()
    test_discovery_viewer_lifecycle()
    test_discovery_domain_shifts_listen_port()
    test_plugin_host_binding_contract()
    test_trigger_recorder_lifecycle()
    test_utils_terminal()
    test_api_surface()
    test_node_wire_meta_validation()
    test_node_extended()
    test_node_role_swaps()
    test_explicit_loan_transfer()
    test_implicit_recording_roles()
    test_security_node_bindings()
    test_schema_data_and_version()
    test_log_fatal()
    test_publish_buffer_without_subscribers()
    test_has_subscribers_during_callback()
    test_security_publish_borrowed_buffer()
    test_publish_after_buffer_release()
    test_publish_fbb_binding()

    print("=" * 60)
    print("ALL TESTS PASSED!")
