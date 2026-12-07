# broremote — Agent Guide

## Role & API Surface
- **Role**: Reusable C++20 remote desktop library and headless `broremote` CLI: hardware-encoded video streaming (via `brovideo`), input lane, bidirectional PCM audio lane (PipeWire host ↔ WASAPI viewer), text control lane, and SSH stdio proxy relay (via `brolink`).
- **Namespace**: `broremote` (headers under `include/broremote/`).
- **JS API status**: Ships optional `broremote_api` (`BROREMOTE_ENABLE_API`, default `OFF`; `bro` turns it `ON`), exposing `bro.remote` via `<broremote/api.h>` and `src/api/`.
- **Consumers**: `bro` (`<remoteview>`, `helm --remote`, `bro-ctl --remote`) and `helmapps`.

## Build & Test
```bash
# Linux / macOS (Ninja)
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure

# Windows (MSVC / Visual Studio 2022)
cmake -B build
cmake --build build --config Release --parallel 4
ctest --test-dir build -C Release --output-on-failure
```
- Portable ctests: `test_wire`, `test_server`, `test_audio`, `test_viewer`, `test_proxy` (when `BROREMOTE_BUILD_TOOLS=ON`). Linux also builds `test_hw_stream` (skips exit 77 without hardware VA-API encoder).
- Enabling `-DBROREMOTE_ENABLE_API=ON` builds `broremote_api` and registers `broremote_test_api` (when `BRASS_HOST_BACKEND` is available).

## CMake Targets & Options
- **Targets**: `broremote` (alias `broremote::broremote`, static library), `broremote_cli` (output binary `broremote`), and optional `broremote_api`.
- **Options**:
  - `BROREMOTE_BUILD_TESTS` (`ON` top-level or when `BRO_BUILD_TESTS` is set) — build ctest suite.
  - `BROREMOTE_BUILD_TOOLS` (`ON`) — build `broremote` CLI (`proxy`, `serve-test`, `codecs`, `encode`, `record`, `probe`, `tone`, `wav-info`, `mic-check`, `audio-devices`).
  - `BROREMOTE_PIPEWIRE` (Linux, `ON`) — build PipeWire host audio backend when `libpipewire-0.3` is found.
  - `BROREMOTE_ENABLE_API` (`OFF`) — build `broremote_api` (`bro.remote`).

## Dependencies
- Resolved via `cmake/bro_deps.cmake` (existing target → sibling `../<name>` → GitHub `main` head; no git submodules or commit pins):
  - `brolink` (`GITHUB wlejon/brolink`, `PUBLIC`) — local IPC, wire framing, lanes, SSH proxy.
  - `brovideo` (`GITHUB wlejon/brovideo`, `PUBLIC`) — VA-API, Media Foundation, VideoToolbox, and Raw codecs (pulls `brodmabuf` on Linux).
  - `bronze` (`GITHUB wlejon/bronze`, pulling `brass`) — required only when `BROREMOTE_ENABLE_API=ON`.
- System: `Threads::Threads`; Linux optional `libpipewire-0.3`; Windows `ole32`, `avrt`.

## Directory Map
- `include/broremote/` — public headers (`server.h`, `client.h`, `viewer.h`, `text_client.h`, `connect.h`, `protocol.h`, `wire.h`, `stream.h`, `frame.h`, `codec.h`, `latency.h`, `audio.h`, `audio_device.h`, `audio_client.h`, `api.h`).
- `src/` — server/client/viewer/text/latency/protocol, `src/audio/` (PipeWire, WASAPI, paced), and `src/api/`.
- `tools/` — `broremote_cli` sources (`broremote.cpp`, `connect.cpp`, `test_pattern.cpp`, `probe.cpp`, `png.cpp`, `picture.h`).
- `tests/` — `test_wire`, `test_server`, `test_audio`, `test_viewer`, `test_proxy`, `test_hw_stream`, `test_api`.
- `docs/` — `design.md` and `protocol.md`.

## Invariants
- Keep every source and documentation file strictly under 1,000 lines; decompose oversized files.
- Edit sibling dependencies in `../brolink`, `../brovideo`, `../brodmabuf`, `../bronze`, or `../brass`, never inside `_deps/<name>-src`.
- Keep `broremote` strictly headless (no windows, no custom crypto, no network listener — local socket/pipe + `ssh host broremote proxy` only).
- Keep `COMPILE_PDB_NAME broremote_lib` and `ARCHIVE_OUTPUT_NAME broremote_cli` for MSVC, and switch top-level MSVC CRT to DLL (`/MD`/`/MDd`) whenever `BROREMOTE_ENABLE_API=ON`.
