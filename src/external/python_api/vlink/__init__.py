"""
VLink nanobind wrapper.
"""

from ._vlink_nanobind import *  # noqa: F401,F403
from ._vlink_nanobind import (
    ImplType, TransportType, InitType, SecurityType, ActionType, SchemaType, LogLevel, StatusType,
    TimerMethod, TimerAccuracy, MessageLoopType, MessageLoopStrategy, TaskPriority,
    ThreadPoolType, ThreadPoolStrategy, ClockMode, TimeSyncPolicy,
    Bytes, Frame, Uuid, Version, SchemaData, SampleLostInfo,
    ZeroCopyHeader, RawData, CameraFrame, PointCloud, ProxyData,
    OccupancyGrid, Tensor, ObjectArray, AudioFrame, FastBuffer, FastBufferPool, ZeroCopyMessageParser,
    Logger, Clock, ElapsedTimer, DeadlineTimer, MessageLoop, MultiLoop, Timer, WheelTimer,
    ThreadPool, SpinLock, CpuProfiler, CpuProfilerGuard, MemoryPool, TimeSynchronizer,
    Process, UrlRemap,
    Qos, SslOptions, Security, SecurityConfig, SecurityConfigAdvanced,
    Publisher, Subscriber, Server, Client, FireForgetServer, FireForgetClient, Setter, Getter,
    SecurityPublisher, SecuritySubscriber, SecurityServer, SecurityClient, SecuritySetter, SecurityGetter,
    SecurityFireForgetServer, SecurityFireForgetClient,
    DiscoveryViewer, BagPluginInterface, TriggerPluginInterface, Plugin, BagWriter, BagReader, TriggerRecorder,
    utils, helpers, quantize, QosProfile, Status,
    log_trace, log_debug, log_info, log_warn, log_error, log_fatal,
    TIMER_INFINITE, VERSION, VERSION_MAJOR, VERSION_MINOR, VERSION_PATCH,
)

try:
    from ._vlink_nanobind import MemoryResource  # noqa: F401
    _HAS_MEMORY_RESOURCE = True
except ImportError:
    _HAS_MEMORY_RESOURCE = False

try:
    from ._vlink_nanobind import ProxyAPI, ProxyServer  # noqa: F401
    _HAS_PROXY = True
except ImportError:
    _HAS_PROXY = False

try:
    from ._vlink_nanobind import Launcher, LauncherClient, LauncherNotify, LauncherScheduler  # noqa: F401
    _HAS_LAUNCHER = True
except ImportError:
    _HAS_LAUNCHER = False

if _HAS_LAUNCHER:
    import os as _os
    from pathlib import Path as _Path

    _pkg_dir = _Path(__file__).resolve().parent
    if _os.name == "nt":
        _libs_dir = _pkg_dir.parent / "vlink.libs"
        if _libs_dir.is_dir():
            _libs_str = str(_libs_dir)
            _cur_path = _os.environ.get("PATH", "")
            if _libs_str not in _cur_path.split(_os.pathsep):
                _os.environ["PATH"] = f"{_libs_str}{_os.pathsep}{_cur_path}" if _cur_path else _libs_str

    if not _os.environ.get("VLINK_LAUNCHER_HOST_BIN"):
        _exe_name = "vlink-launcher.exe" if _os.name == "nt" else "vlink-launcher"
        _candidates = (
            _pkg_dir / "bin" / _exe_name,
            _pkg_dir / _exe_name,
            _pkg_dir.parent / "bin" / _exe_name,
            _pkg_dir.parent.parent / "bin" / _exe_name,
        )
        for _candidate in _candidates:
            if _candidate.is_file() and (_os.name == "nt" or _os.access(_candidate, _os.X_OK)):
                _os.environ["VLINK_LAUNCHER_HOST_BIN"] = str(_candidate)
                break

__backend__ = "nanobind"
__version__ = VERSION
__all__ = [
    "ImplType", "TransportType", "InitType", "SecurityType", "ActionType", "SchemaType", "LogLevel", "StatusType",
    "TimerMethod", "TimerAccuracy", "MessageLoopType", "MessageLoopStrategy", "TaskPriority",
    "ThreadPoolType", "ThreadPoolStrategy", "ClockMode", "TimeSyncPolicy",
    "Bytes", "Frame", "Uuid", "Version", "SchemaData", "SampleLostInfo",
    "ZeroCopyHeader", "RawData", "CameraFrame", "PointCloud", "ProxyData",
    "OccupancyGrid", "Tensor", "ObjectArray", "AudioFrame", "FastBuffer", "FastBufferPool", "ZeroCopyMessageParser",
    "Logger", "Clock", "ElapsedTimer", "DeadlineTimer", "MessageLoop", "MultiLoop", "Timer", "WheelTimer",
    "ThreadPool", "SpinLock", "CpuProfiler", "CpuProfilerGuard", "MemoryPool", "TimeSynchronizer",
    "Process", "UrlRemap",
    "Qos", "SslOptions", "Security", "SecurityConfig", "SecurityConfigAdvanced",
    "Publisher", "Subscriber", "Server", "Client", "FireForgetServer", "FireForgetClient", "Setter", "Getter",
    "SecurityPublisher", "SecuritySubscriber", "SecurityServer", "SecurityClient", "SecuritySetter", "SecurityGetter",
    "SecurityFireForgetServer", "SecurityFireForgetClient",
    "DiscoveryViewer", "BagPluginInterface", "TriggerPluginInterface", "Plugin", "BagWriter", "BagReader",
    "TriggerRecorder",
    "utils", "helpers", "quantize", "QosProfile", "Status",
    "log_trace", "log_debug", "log_info", "log_warn", "log_error", "log_fatal",
    "TIMER_INFINITE", "VERSION", "VERSION_MAJOR", "VERSION_MINOR", "VERSION_PATCH",
    "__backend__",
]
if _HAS_MEMORY_RESOURCE:
    __all__.insert(__all__.index("MemoryPool") + 1, "MemoryResource")
if _HAS_PROXY:
    __all__.extend(["ProxyAPI", "ProxyServer"])
if _HAS_LAUNCHER:
    __all__.extend(["Launcher", "LauncherClient", "LauncherNotify", "LauncherScheduler"])
