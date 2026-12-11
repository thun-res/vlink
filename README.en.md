# VLink

![](doc/images/vlink.svg)

![](https://img.shields.io/badge/version-v2.5.0-informational.svg) ![](https://img.shields.io/badge/language-C++17-informational.svg) ![](https://img.shields.io/badge/license-Apache%202.0-informational.svg) ![](https://img.shields.io/badge/platform-Linux%20|%20QNX%20|%20Android%20|%20macOS%20|%20Windows-informational.svg)

[![CI Lint](https://img.shields.io/github/actions/workflow/status/thun-res/vlink/ci-lint.yml?branch=master&label=CI%20Lint)](https://github.com/thun-res/vlink/actions/workflows/ci-lint.yml) [![CI Test](https://img.shields.io/github/actions/workflow/status/thun-res/vlink/ci-test.yml?branch=master&label=CI%20Test)](https://github.com/thun-res/vlink/actions/workflows/ci-test.yml) [![coverage](https://img.shields.io/endpoint?url=https://thun-res.github.io/vlink/coverage/badge.json)](https://thun-res.github.io/vlink/coverage/) [![benchmark](https://img.shields.io/endpoint?url=https://thun-res.github.io/vlink/bench/badge.json)](https://thun-res.github.io/vlink/bench/)

English | [中文](README.md) · [Website](https://vlink.work) · [Documentation](doc/00-overview.md)

VLink is high-performance communication middleware for autonomous driving and embodied intelligence, positioned as a full-scenario alternative to ROS 2. A single type-safe API covers intra-process, shared-memory, automotive-Ethernet, and cross-machine communication. The URL selects the backend; switching may require backend-specific addressing and parameters, while the communication primitives and main application logic remain unchanged.

The current source covers multiple transport backends, mainstream serialization formats, and Event / Method / Field communication models, plus security, recording/playback, service discovery, a CLI toolchain, and Foxglove / Rerun visualization bridges.

![VLink architecture](doc/images/readme-architecture.png)

---

## 🧩 Core Abstraction: the URL as a Communication Contract

VLink's design centers on one abstraction: a communication is defined by a model, a URL, and a core method. The URL scheme selects the backend, while the complete URL carries that backend's address and parameters.

```text
<scheme>://<topic_name>[?params]
```

The `scheme` selects the backend. Topic-style backends with compatible addressing can usually be switched by changing the scheme while preserving the communication primitive and message-handling logic; specialized backends require a supported address format:

```cpp
vlink::Publisher<Imu> pub("intra://sensor/imu");  // intra-process
vlink::Publisher<Imu> pub("shm://sensor/imu");    // same-host shared memory (loan-capable)
vlink::Publisher<Imu> pub("dds://sensor/imu");    // cross-machine
```

This yields three engineering benefits: application logic is decoupled from transport; end-to-end tests run in a single process over `intra://`; deployment topology is determined by configuration rather than source.

---

## 📡 Communication Models

VLink provides three communication models with six core primitives, chosen by communication semantics independent of the backend.

![Three communication models](doc/images/readme-communication-models.png)

**Event — publish / subscribe**

```cpp
vlink::Publisher<Imu> publisher("dds://sensor/imu");
publisher.publish(msg);

vlink::Subscriber<Imu> subscriber("dds://sensor/imu");
subscriber.listen([](const Imu& msg) { process(msg); });
```

**Method — request / response**

```cpp
vlink::Server<Req, Resp> server("dds://calc/add");
server.listen([](const Req& req, Resp& resp) { resp.set_sum(req.left() + req.right()); });

vlink::Client<Req, Resp> client("dds://calc/add");
auto resp = client.invoke(req, std::chrono::seconds(3));
if (resp) { use(*resp); }
```

**Field — state synchronization**

```cpp
vlink::Setter<Status> setter("shm://vehicle/status");
setter.set(status);

vlink::Getter<Status> getter("shm://vehicle/status");
getter.listen([](const Status& s) { use(s); });
```

| Model | Semantics | Primitives | Typical use |
| --- | --- | --- | --- |
| Event | publish/subscribe | `Publisher<T>` / `Subscriber<T>` | sensor streams, perception broadcast |
| Method | request/response | `Client<Req,Resp>` / `Server<Req,Resp>` | map queries, parameter access, services |
| Field | state sync | `Setter<T>` / `Getter<T>` | vehicle state, configuration, calibration |

---

## 🚌 Transport Backends

| Scheme | Underlying | Scope | Zero-copy | Status |
| --- | --- | --- | :---: | :---: |
| `intra://` | built-in queue | intra-process | conditional (direct shared-pointer path) | stable |
| `shm://` | Iceoryx | same-host | conditional (transport loan) | stable |
| `dds://` | Fast-DDS | cross-machine | no | stable |
| `ddsc://` | CycloneDDS | cross-machine | no | stable |
| `shm2://` | Iceoryx2 | same-host | yes | beta |
| `ddsr://` | RTI Connext | cross-machine | no | beta |
| `zenoh://` | Zenoh | cross-machine / edge | conditional | beta |
| `someip://` / `osomeip://` | OpenSOMEIP | automotive Ethernet (default SOME/IP) | no | beta |
| `vsomeip://` | vsomeip | automotive Ethernet | no | beta |
| `mqtt://` | Paho MQTT | cloud | no | beta |
| `fdbus://` | FDBus | same-host | no | stable on QNX, beta overall |

URL syntax, query parameters, and per-backend notes are in [Transport Backends and URL](doc/04-transport.md).

---

## 🚀 Getting Started

![Quick Start](doc/images/quickstart-workflow.gif)

Building with [VKit](https://github.com/thun-res/vkit) is recommended. VKit integrates multi-repository source fetching, cross-platform toolchain distribution, layered component orchestration, and packaging into a single pipeline that builds VLink with identical commands on Linux / QNX / Android / macOS / Windows, depending only on Bash and CMake.

```bash
git clone https://github.com/thun-res/vkit.git && cd vkit
make import_full      # fetch middleware sources: vmsgs and vlink
make                  # build, deploy, and produce a runtime package
```

VLink can also be integrated into an existing CMake project:

```cmake
find_package(vlink REQUIRED COMPONENTS shm dds)
target_link_libraries(my_app PRIVATE vlink::vlink vlink::shm vlink::dds)
```

**Python (pip)**

```bash
pip install vlink
```

**Ubuntu ([PPA](https://launchpad.net/~thunlu/+archive/ubuntu/vlink))**

```bash
sudo add-apt-repository ppa:thunlu/vlink
sudo apt update
sudo apt install libvlink-dev vlink
```

Full build, cross-compilation, and integration details are in [Build and Integration](doc/01-started.md).

---

## 🧰 Ecosystem

VLink comprises three coordinated repositories:

| Repository | Role | URL |
| --- | --- | --- |
| VLink | the communication middleware (this repository) | <https://github.com/thun-res/vlink> |
| VKit | cross-platform build and release toolkit | <https://github.com/thun-res/vkit> |
| VMsgs | standard message definitions for perception / planning / localization / map, etc. (Protobuf / FlatBuffers) | <https://github.com/thun-res/vmsgs> |

---

## 📚 Documentation

> 📄 **[VLink Whitepaper](doc/00-whitepaper.md)** — a full academic treatment of industry background, technical argumentation, comparison, and performance analysis.

The following is a 17-part learning path, best read in order.

**Introduction**

| Document | Content |
| --- | --- |
| [0. Overview and Design Philosophy](doc/00-overview.md) | positioning, core abstraction (URL as contract), architecture, capabilities |
| [1. Getting Started](doc/01-started.md) | VKit build, first program, examples guide |

**Core**

| Document | Content |
| --- | --- |
| [2. Communication Models](doc/02-communication.md) | node base and the Event / Method / Field models |
| [3. Serialization](doc/03-serialization.md) | type-driven automatic serialization |

**Transport and Capabilities**

| Document | Content |
| --- | --- |
| [4. Transport and URL](doc/04-transport.md) | Transport backends and URL specification |
| [5. QoS](doc/05-qos.md) | quality-of-service policies and profiles |
| [6. Zero-Copy](doc/06-zerocopy.md) | loan interface and perception data containers |
| [7. Security](doc/07-security.md) | message-level encryption and key management |
| [8. Base Library](doc/08-base-library.md) | Logger / MessageLoop / Timer / ThreadPool, etc. |
| [9. Recording and Playback](doc/09-recording.md) | Bag / MCAP formats and API |

**Tools and Operations**

| Document | Content |
| --- | --- |
| [10. CLI Tools](doc/10-cli-tools.md) | 11 command-line tools |
| [11. Visualization (Viewer / WebViz)](doc/11-visualization.md) | desktop Viewer and Foxglove / Rerun bridges |
| [12. Discovery and Proxy Monitoring](doc/12-observability.md) | topology discovery and cross-segment observation |

**Integration and Reference**

| Document | Content |
| --- | --- |
| [13. Integration and Extension](doc/13-integration.md) | C API, plugin system, environment variables |
| [14. Cheatsheet and Troubleshooting](doc/14-reference.md) | single-page API/URL/QoS/CLI reference and symptom index |
| [15. Testing and Contributing](doc/15-contributing.md) | test framework and contribution workflow |
| [16. Launcher and Scheduler](doc/16-launcher.md) | lightweight module/process orchestration, seamless plugin/process switching, deterministic scheduling, and watchdog supervision |

---

## 📊 Project Reports

VLink automatically runs benchmarks and coverage analysis on every release and publishes the full reports.

| Report | Online report | Wiki summary |
| --- | --- | --- |
| 🚀 Benchmarks (vlink-bench) | [View online](https://thun-res.github.io/vlink/bench/) | [Benchmarks](https://github.com/thun-res/vlink/wiki/Benchmarks) |
| VLink 2.4.0 vs ROS 2 Humble benchmarks | [View online](https://thun-res.github.io/vlink/perf/vlink_vs_ros2_report.html) | — |
| 🧪 Code coverage | [View online](https://thun-res.github.io/vlink/coverage/) | [Coverage](https://github.com/thun-res/vlink/wiki/Coverage) |

---

## 💻 Platform Support

| Platform | Architecture | Compiler | Status |
| --- | --- | --- | :---: |
| Linux | x86_64 / aarch64 | GCC 9+ / Clang 10+ | stable |
| QNX 7.x / 8.x | aarch64 / x86_64 | QCC (QNX SDP) | stable |
| Android | aarch64 / x86_64 | NDK Clang r25+ | stable |
| Windows 10+ | x86_64 | MSVC 2019+ / MinGW | stable |
| macOS 10.15+ | x86_64 / arm64 | AppleClang 12+ | beta |

---

## 📁 Project Layout

```text
vlink/
├── include/         public headers
├── src/             core library and transport backends
├── cli/             command-line tools
├── viz/             visualization tools
├── examples/        usage examples
├── test/            test suite
├── doc/             documentation
├── cmake/           CMake modules and templates
├── thirdparty/      vendored dependencies
├── tools/           development tools and toolchains
├── packup/          packaging scripts and installer assets
├── CMakeLists.txt   top-level CMake entry
├── Android.bp       Android Soong build configuration
├── conanfile.py     Conan package recipe
├── version.txt      project version
├── README.md        Chinese project overview
├── README.en.md     English project overview
├── CONTRIBUTING.md  English contribution guide
├── CHANGELOG.md     changelog
├── LICENSE          project license
├── AGENTS.md        agent instructions
└── AI-POLICY.md     policy for AI-assisted contributions
```

---

## 🤝 Contributing & Contact

VLink is maintained by Thun Lu, and we welcome individual contributors as well as enterprise teams. Whether you'd like to help stabilize Beta backends (`zenoh://`, `shm2://`, `someip://`, etc.), expand Python/C APIs and examples, or improve documentation and tests, feel free to reach out first to align on ideas:

- **Open an Issue**: Use the [Contributor / Collaboration template](https://github.com/thun-res/vlink/issues/new?template=contributor.yml) to introduce yourself or claim a task
- **Email**: Reach out at [`thun.lu@zohomail.cn`](mailto:thun.lu@zohomail.cn) for contributions or collaboration inquiries
- **Discussions**: Start a thread on [GitHub Discussions](https://github.com/thun-res/vlink/discussions)
- **Guidelines**: Please read [CONTRIBUTING.md](CONTRIBUTING.md) (or the full Chinese guide in [doc/15-contributing.md](doc/15-contributing.md)) before submitting a PR

### 👥 Contributors

Thanks to everyone who has contributed to VLink (automatically updated from repository history):

[![Contributors](https://contrib.rocks/image?repo=thun-res/vlink)](https://github.com/thun-res/vlink/graphs/contributors)

---

## 🏢 Partners

We welcome autonomous driving, embodied AI, robotics, and industry partners to collaborate with VLink on real-world validation and ecosystem building. If your organization uses VLink or would like to partner with us, please reach out via [Issue](https://github.com/thun-res/vlink/issues/new?template=contributor.yml) or [`thun.lu@zohomail.cn`](mailto:thun.lu@zohomail.cn) — we'd be glad to showcase partner names and logos here.

---

## 📜 License

[Apache License 2.0](LICENSE) — free for commercial use.

Copyright (C) 2026 Thun Lu. All rights reserved.
