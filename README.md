# broremote

Remote desktop as a reusable C++20 library: a host submits composited frames,
`broremote` encodes them on the GPU and streams them to viewers, and viewers
send keyboard and pointer input back. Transport security is SSH's: the server
listens only on a local socket (named pipe on Windows), reached via
`ssh host broremote proxy`.

Part of the **[bro ecosystem](https://github.com/wlejon/bro/blob/main/docs/ecosystem.md)**,
remoting `helm` without depending on `bro` or `bronze`. Codecs come from
[brovideo](https://github.com/wlejon/brovideo) (VA-API encode/decode, Media
Foundation encode/decode, VideoToolbox encode/decode, and Raw);
`broremote` owns codec selection, keyframes, and pacing.

## Status

| Part | State |
|------|-------|
| Wire primitives, protocol, streams (local socket, ssh child, stdio) | done, tested on Linux, Windows, and macOS |
| Server (I/O + encode threads, ack window, keyframes, input, cursor) & Client | done, tested on Linux, Windows, and macOS |
| CLI tools: `broremote proxy`, `serve-test`, `codecs`, `encode`, `record`, `probe`, `tone`, `wav-info`, `mic-check`, `audio-devices` | done |
| Codecs: Raw, VA-API (encode/decode: HEVC, H.264, AV1), Media Foundation (encode/decode: H.264, HEVC, AV1), VideoToolbox (encode/decode: H.264, HEVC) | in `brovideo` |
| `ViewerSession` & `bro.remote.connect` (1.4: relative motion, pointer lock) | done (`<remoteview>`, `broremote probe`) |
| Audio lane (1.3): bidirectional raw PCM (PipeWire host <-> WASAPI viewer) | done, tested Windows to Linux |
| Text lane (1.6): control commands over text-only or `text` lane (`TextClient`, `session.request()`) | done (`bro-ctl --remote`) |
| `bro` host adapter (Linux / Windows) | done (`helm --remote`) |

Measured: 1920x1080 at 60 fps over SSH to a Windows viewer runs at 60 fps with
2–3 ms decode and 2.5–3.5 ms packet-to-screen (see [docs/design.md](docs/design.md)).

## Trying It

```bash
# Host (Linux with VA-API; use --codec raw --size 1280x720 locally anywhere)
broremote serve-test --codec h264 --size 1920x1080

# Scripted viewer checks with no window (use `helm ../helmapps/remote HOST` or `helm helm.remote HOST` for a live window)
broremote probe --ssh HOST --frames 600 --check-pattern --dump-png last.png
broremote probe --ssh HOST --ssh-command "~/broremote/build/broremote proxy" --frames 60
broremote probe --ssh HOST --stats --seconds 10
broremote probe --socket default --frames 60          # local server
broremote codecs                                      # available encoders/decoders
broremote record --ssh HOST --frames 60 --out s.h264  # capture stream
```

End-to-end latency (host: `broremote serve-test --codec hevc --size 1920x1080 --latency --socket lat`):
```bash
broremote probe --ssh HOST --socket lat --latency-test 100
```

- **Transport & sockets**: Linux sockets live at
  `$XDG_RUNTIME_DIR/broremote/<name>.sock` (0600 in a 0700 dir, same-user peer
  check; `--socket NAME`, default `default`). Windows test hosts use
  `\\.\pipe\broremote-<SID>-<name>` (same-user ACL).
- **Input lane & SSH**: Input uses a second connection (protocol 1.2) so it
  never queues behind video (`--no-input-lane` disables it). On Windows,
  `broremote` uses system OpenSSH by default because Git's MSYS `ssh` adds ~5 ms
  per input event.

## Building

Requires CMake 3.24+ and a C++20 compiler. Standalone `broremote` builds and
tests on Linux, Windows, and macOS (with VideoToolbox via `brovideo`, while
`bro`'s `remote` pack is Linux/Windows). Siblings (`brolink` and `brovideo`,
which brings `brodmabuf` on Linux) resolve automatically via `bro_dependency()`
(`../<name>` or fetched at configure; override with
`-DFETCHCONTENT_SOURCE_DIR_<NAME>=<path>`).

```bash
# Linux / macOS
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build
```

```powershell
# Windows (Visual Studio 2022)
cmake -B build
cmake --build build --config Release
ctest --test-dir build -C Release
```

- **Options**: `BROREMOTE_BUILD_TESTS` (on; built when top-level or `BRO_BUILD_TESTS=ON`), `BROREMOTE_BUILD_TOOLS`
  (on), `BROREMOTE_PIPEWIRE` (Linux, on; uses `libpipewire-0.3` when found),
  `BROREMOTE_ENABLE_API` (off; `bro.remote` JS binding adding `bronze` /
  `brass`). Codecs follow `brovideo` (`BROVIDEO_WITH_VAAPI`,
  `BROVIDEO_WITH_MF`, `BROVIDEO_WITH_VT`).
- **Tests**: Use `ffmpeg` on `PATH` as an oracle when present (never linked).
  No viewer window lives here; `bro`'s `<remoteview>` renders the UI.

## Documentation

- [Design & Architecture](docs/design.md) — system contract, latency measurements, and component roles.
- [Wire Protocol Catalogue](docs/protocol.md) — framing, lanes, and message specifications.

## License

[MIT](LICENSE)
