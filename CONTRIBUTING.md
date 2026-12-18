# Contributing to VLink

Thank you for your interest in contributing to **VLink**!
You do not need a ready-made PR to get started — feel free to reach out first to discuss ideas or claim a task.

> A comprehensive Chinese engineering specification (test architecture, branch rules, static checks, and release process) is maintained in [doc/15-contributing.md](doc/15-contributing.md). This document provides a concise English entry guide.

---

## 1. Ways to Get in Touch

- **Contributor / Collaboration Issue**: Open an issue with the [Contributor template](https://github.com/thun-res/vlink/issues/new?template=contributor.yml) to introduce yourself, pick a direction, or discuss partnership.
- **GitHub Discussions**: Ask questions or propose designs in [Discussions](https://github.com/thun-res/vlink/discussions).
- **Email**: Contact the maintainer directly at [`thun.lu@zohomail.cn`](mailto:thun.lu@zohomail.cn).

### Good Areas to Start
- Stabilizing and testing Beta backends (`shm2://`, `zenoh://`, `someip://`, `vsomeip://`, `mqtt://`, `fdbus://`, and `ddsr://` with an RTI Connext license)
- CLI tools (`cli/`) and visualization (`viz/`: Qt/OSG Viewer, Foxglove & Rerun WebViz bridges)
- Zero-copy containers (`CameraFrame` / `PointCloud`) and recording/replay (`Bag` / `MCAP`)
- Python / C API bindings, examples, and documentation translations
- Packaging & ecosystem integrations (`conanfile.py`, `pyproject.toml`, `packup/`, ROS 2 / AUTOSAR integrations)
- Unit tests, edge-case coverage, benchmarks, and real-world scenario feedback

---

## 2. Development Environment

### Option A: CI Docker Image (Recommended)
The CI image `ghcr.io/thun-res/vlink-ubuntu22:latest` pre-installs CMake, Ninja, `clang-format` (22), `clang-tidy` (21), `cmake-format`, `cpplint`, `actionlint`, and `nanobind`. Prefer this option if local tool versions produce formatting or `clang-tidy` diffs against CI:

```bash
docker run --rm -it --shm-size=2g -v "$PWD:/work" -w /work \
  ghcr.io/thun-res/vlink-ubuntu22:latest bash
```

### Option B: Local Build & Test
Minimum requirements: **CMake >= 3.15**, **C++17** compiler (GCC 9+ / Clang 10+ / MSVC 2019+ / Apple Clang 12+), and **clang-format / clang-tidy 14+** (CI runs `clang-format 22` and `clang-tidy 21`).

```bash
# Core C++ build & unit tests (add -DENABLE_CPM=ON if system deps are not pre-installed)
cmake -B build -DCMAKE_BUILD_TYPE=Debug \
  -DENABLE_TEST=ON -DENABLE_TEST_WARN=ON -DENABLE_C_API=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

To mirror CI on Linux/macOS (starts `vlink-proxy` and binds `VLINK_DDS_IP=127.0.0.1`), run:

```bash
BUILD_DIR=build bash .github/scripts/run-posix-ci-tests.sh
```

C API and Python binding tests are **not** registered in CTest and must be run separately when touched (`ENABLE_PYTHON_API=ON` requires `pip install nanobind`):

```bash
# C API test
VLINK_DDS_IP=127.0.0.1 LD_LIBRARY_PATH="$PWD/build/output/lib:${LD_LIBRARY_PATH:-}" \
  ./build/output/bin/vlink-c-test

# Python API tests (after configuring with -DENABLE_PYTHON_API=ON)
VLINK_DDS_IP=127.0.0.1 PYTHONPATH="$PWD/build/output/lib" \
  LD_LIBRARY_PATH="$PWD/build/output/lib:${LD_LIBRARY_PATH:-}" \
  python3 src/external/python_api/test/test_vlink.py
```

See [doc/15-contributing.md](doc/15-contributing.md#-155-编译与运行) for the full set of Python test scripts (`test_vlink_full.py`, `test_vlink_coverage.py`) and macOS/Windows commands.

---

## 3. Pull Request Checklist

Before opening a PR, please ensure:
1. **Branch, Commits & PR Title**: Branch from `master` (`feat/...`, `fix/...`, `docs/...`, etc.) and follow [Conventional Commits](https://www.conventionalcommits.org/) (`type(scope): subject`, imperative English, <= 72 chars). Use the same Conventional format for the PR title (English or Simplified Chinese).
2. **Formatting, Lint & Static Analysis**: All 5 CI lint gates must pass with zero warnings:
   - Format only the files you touched (`clang-format -i <file>`, and `cmake-format -i <file>` for CMake edits; CI checks the whole tree via `bash tools/format.sh .`).
   - Pass `cpplint`: `bash tools/check.sh .` (the `.` directory argument is required).
   - Pass `actionlint .github/workflows/*.yml` when editing GitHub workflows.
   - Zero `clang-tidy` warnings (`WarningsAsErrors: '*'`; configure with `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON` and run `clang-tidy -p build <changed.cc>`).
3. **Comments, Doxygen & License Header**: New first-party VLink C/C++ files must keep the standard 22-line Apache 2.0 header (copy from an adjacent VLink `.h`/`.cc` file or [doc/15-contributing.md](doc/15-contributing.md#-15134-license-header)). Add English Doxygen comments for new public header APIs; do not add explanatory comments or leftover `TODO`/`FIXME` markers in `.cc` files.
4. **Tests & Build Cleanliness**: New features include normal and boundary/error test cases; bug fixes include a regression test; changes touching C/Python APIs run the standalone binding tests above. Do not commit `build/` or binary artifacts.
5. **AI-Assisted Contributions**: AI-assisted changes follow the same quality bar — contributors must understand the implementation, review changes line by line, and provide real verification evidence. See [AI-POLICY.md](AI-POLICY.md).
6. **Security & Secrets**: Never commit real keys, certificates, tokens, or credentials. Report security vulnerabilities privately via [`thun.lu@zohomail.cn`](mailto:thun.lu@zohomail.cn) instead of opening a public issue.
7. **PR Description**: Fill out [.github/PULL_REQUEST_TEMPLATE.md](.github/PULL_REQUEST_TEMPLATE.md) when opening your PR.
