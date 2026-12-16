// Adversarial, fuzz, and concurrency hardening tests for broremote.
#include "broremote/audio.h"
#include "broremote/audio_client.h"
#include "broremote/audio_device.h"
#include "broremote/client.h"
#include "broremote/connect.h"
#include "broremote/latency.h"
#include "broremote/protocol.h"
#include "broremote/server.h"
#include "broremote/stream.h"
#include "broremote/text_client.h"
#include "broremote/viewer.h"
#include "broremote/wire.h"
#include "check.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace broremote;

namespace {

std::string unique_socket(const char* tag) {
    static std::atomic<uint32_t> seq{0};
    static const uint32_t seed = std::random_device{}() % 100000;
    return std::string("t-hard-") + tag + "-" + std::to_string(seed) + "-" + std::to_string(seq.fetch_add(1));
}

// In-memory bidirectional byte stream for feeding arbitrary/malicious bytes to clients.
class MemoryPipe {
public:
    struct Half {
        std::mutex m;
        std::condition_variable cv;
        std::deque<char> buf;
        bool closed = false;
    };

    class End final : public Stream {
    public:
        End(std::shared_ptr<Half> rx, std::shared_ptr<Half> tx) : rx_(std::move(rx)), tx_(std::move(tx)) {}
        ~End() override { shutdown(); }

        size_t read(char* out, size_t n) override {
            std::unique_lock<std::mutex> lk(rx_->m);
            rx_->cv.wait(lk, [&] { return !rx_->buf.empty() || rx_->closed; });
            const size_t k = std::min(n, rx_->buf.size());
            for (size_t i = 0; i < k; ++i) {
                out[i] = rx_->buf.front();
                rx_->buf.pop_front();
            }
            return k;
        }

        bool write(std::string_view data) override {
            {
                std::lock_guard<std::mutex> lk(tx_->m);
                if (tx_->closed) return false;
                tx_->buf.insert(tx_->buf.end(), data.begin(), data.end());
            }
            tx_->cv.notify_all();
            return true;
        }

        void shutdown() override {
            {
                std::lock_guard<std::mutex> lk(rx_->m);
                rx_->closed = true;
            }
            rx_->cv.notify_all();
            {
                std::lock_guard<std::mutex> lk(tx_->m);
                tx_->closed = true;
            }
            tx_->cv.notify_all();
        }

    private:
        std::shared_ptr<Half> rx_, tx_;
    };

    static std::pair<std::unique_ptr<Stream>, std::unique_ptr<Stream>> make() {
        auto a = std::make_shared<Half>();
        auto b = std::make_shared<Half>();
        return {std::make_unique<End>(a, b), std::make_unique<End>(b, a)};
    }
};

void test_protocol_adversarial() {
    check::phase("protocol: adversarial and full-surface fuzz");
    // Hostile AudioStart / AudioStarted / AudioData / AudioStats / TextRequest / TextReply.
    {
        AudioStartMsg bad;
        wire::Writer w;
        w.str("host");
        w.boolean(true);
        w.varint(0);  // invalid rate 0
        w.u8(2);
        w.u8(1);
        w.boolean(true);
        w.varint(48000);
        w.u8(1);
        w.u8(1);
        CHECK(!bad.decode(w.data()));
    }
    {
        // AudioData exceeding kMaxAudioBytes must fail cleanly.
        AudioDataMsg d;
        wire::Writer w;
        w.varint(1);
        w.u64(12345);
        w.varint(kMaxAudioBytes + 1);
        w.raw("abcd");
        CHECK(!d.decode(w.data(), MsgType::AudioUp));
    }
    {
        // TextRequest with out_arg == argv.size() or huge count.
        TextRequestMsg r;
        wire::Writer w;
        w.varint(1);
        w.varint(kMaxTextArgs + 1);
        CHECK(!r.decode(w.data()));
        TextRequestMsg bad_out{1, {"cmd"}, 1};
        const std::string framed = bad_out.encode();
        CHECK(!r.decode(std::string_view(framed).substr(wire::kHeaderBytes)));
    }
    {
        // InputMsg with +Inf, -Inf, NaN, out-of-range varint32.
        for (float bad_f : {std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(),
                            std::numeric_limits<float>::quiet_NaN()}) {
            wire::Writer w;
            w.u8(uint8_t(InputKind::RelativeMotion));
            w.f32(bad_f);
            w.f32(0.0f);
            InputMsg m;
            CHECK(!m.decode(w.data()));
        }
    }

    // Fuzz every message decoder with deterministic pseudo-random payloads.
    std::mt19937 rng(0xB07E57u);
    for (int i = 0; i < 15000; ++i) {
        std::string body(size_t(rng() % 96), '\0');
        for (char& c : body) c = char(rng());
        HelloMsg().decode(body);
        WelcomeMsg().decode(body);
        AckMsg().decode(body);
        RequestKeyframeMsg().decode(body);
        InputMsg().decode(body);
        SetCodecMsg().decode(body);
        PingMsg().decode(body);
        PongMsg().decode(body);
        FrameSentMsg().decode(body);
        JoinMsg().decode(body);
        JoinedMsg().decode(body);
        StreamConfig().decode(body);
        VideoPacket().decode(body);
        CursorMsg().decode(body);
        ErrorMsg().decode(body);
        AudioStartMsg().decode(body);
        AudioStartedMsg().decode(body);
        AudioDataMsg().decode(body, MsgType::AudioUp);
        AudioDataMsg().decode(body, MsgType::AudioDown);
        AudioControlMsg().decode(body);
        AudioStatsMsg().decode(body);
        TextRequestMsg().decode(body);
        TextReplyMsg().decode(body);
    }
    CHECK(true);
}

void test_audio_core_adversarial() {
    check::phase("audio core: NaN/Inf PCM, extreme timestamps, WAV fuzz, JitterBuffer TSan");
    // encode_pcm with NaN / +-Inf must not trigger UB.
    const float hostile[4] = {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                              -std::numeric_limits<float>::infinity(), 0.5f};
    std::string encoded;
    audio::Format s16{48000, 2, audio::SampleFormat::S16};
    audio::encode_pcm(hostile, 2, s16, encoded);
    CHECK_EQ(encoded.size(), size_t(8));
    std::vector<float> decoded;
    CHECK(audio::decode_pcm(reinterpret_cast<const uint8_t*>(encoded.data()), encoded.size(), s16, decoded));
    CHECK_EQ(decoded.size(), size_t(4));
    for (float v : decoded) CHECK(std::isfinite(v));

    // decode_pcm rejects misaligned sizes and zero channels.
    CHECK(!audio::decode_pcm(reinterpret_cast<const uint8_t*>(encoded.data()), 3, s16, decoded));
    audio::Format zero_ch{48000, 0, audio::SampleFormat::S16};
    CHECK(!audio::decode_pcm(reinterpret_cast<const uint8_t*>(encoded.data()), 4, zero_ch, decoded));

    // F32 decode sanitizes NaN/Inf.
    std::string f32_bytes;
    audio::Format f32{48000, 2, audio::SampleFormat::F32};
    audio::encode_pcm(hostile, 2, f32, f32_bytes);
    CHECK(audio::decode_pcm(reinterpret_cast<const uint8_t*>(f32_bytes.data()), f32_bytes.size(), f32, decoded));
    CHECK_EQ(decoded[0], 0.0f);
    CHECK_EQ(decoded[1], 0.0f);
    CHECK_EQ(decoded[2], 0.0f);

    // convert_channels & analyze & first_onset handle zero / null safely.
    audio::convert_channels(nullptr, 0, 0, nullptr, 0);
    auto ta = audio::analyze(nullptr, 10, 2, 48000);
    CHECK_EQ(ta.frequency_hz, 0.0);
    CHECK_EQ(audio::first_onset(nullptr, 10, 2, 0.1f), SIZE_MAX);

    // PcmRing with INT64_MAX timestamp: reading across multiple chunks must not overflow signed int64.
    audio::PcmRing ring(2, 48000, 1024);
    std::vector<float> zeros(256 * 2, 0.0f);
    CHECK(ring.write(zeros.data(), 256, std::numeric_limits<int64_t>::max()));
    int64_t stamp = 0;
    std::vector<float> out(128 * 2);
    CHECK_EQ(ring.read(out.data(), 128, &stamp), 128u);
    CHECK_EQ(ring.read(out.data(), 128, &stamp), 128u);

    // JitterBuffer with inverted/extreme target_ms > max_ms and concurrent push/pull/stats under TSan.
    audio::JitterBuffer jb_extreme(2, 48000, 500000, 10);
    CHECK(jb_extreme.max_frames() >= jb_extreme.target_frames());

    audio::JitterBuffer jb(2, 48000, 10, 40);
    std::atomic<bool> stop{false};
    std::thread producer([&] {
        std::vector<float> blk(240 * 2, 0.25f);
        int64_t ts = 1000;
        for (int i = 0; i < 400; ++i) {
            jb.push(blk.data(), 240, ts);
            ts += 5000;
            if ((i & 15) == 0) std::this_thread::yield();
        }
        stop.store(true, std::memory_order_release);
    });
    std::thread consumer([&] {
        std::vector<float> blk(240 * 2, 0.0f);
        int64_t out_ts = 2000;
        while (!stop.load(std::memory_order_acquire)) {
            jb.pull(blk.data(), 240, out_ts);
            out_ts += 5000;
            std::this_thread::yield();
        }
    });
    std::thread observer([&] {
        while (!stop.load(std::memory_order_acquire)) {
            const auto st = jb.stats();
            (void)st.played;
            std::this_thread::yield();
        }
    });
    producer.join();
    consumer.join();
    observer.join();
    CHECK(jb.stats().played > 0 || jb.stats().underruns > 0 || jb.stats().overflow > 0);

    // Malformed WAV files must fail cleanly.
    const std::string wav_path = "/tmp/broremote_bad_wav_" + unique_socket("wav") + ".wav";
    const std::vector<std::string> bad_wavs = {
        "",
        "RIFF\x00\x00\x00\x00WAVE",
        std::string("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x00\x00\x80\xbb\x00\x00\x00\x00\x00\x00\x04\x00\x10\x00data\x04\x00\x00\x00\x00\x00\x00\x00", 44),
        std::string("RIFF\x24\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x02\x00\x01\x00\x00\x00\x00\x00\x00\x00\x04\x00\x10\x00data\xff\xff\xff\xff\x00\x00", 42),
    };
    for (const std::string& bytes : bad_wavs) {
        FILE* f = std::fopen(wav_path.c_str(), "wb");
        if (f) {
            std::fwrite(bytes.data(), 1, bytes.size(), f);
            std::fclose(f);
        }
        audio::WavData wd;
        std::string err;
        CHECK(!audio::read_wav(wav_path, wd, &err));
    }
    std::remove(wav_path.c_str());
}

void test_latency_adversarial_and_tsan() {
    check::phase("latency: read_marker bounds, hostile timestamps, concurrent probing");
    // Truncated / bogus stride CPU frames must never OOB read.
    {
        DecodedFrame f;
        f.memory = brovideo::PictureMemory::Cpu;
        f.format = PixelFormat::RGBA8;
        f.width = 1920;
        f.height = 1080;
        f.stride = 1920 * 4;
        f.data.resize(64, 0xFF);  // far too small
        CHECK_EQ(read_marker(f), int64_t(-1));

        f.format = PixelFormat::NV12;
        f.stride = 1920;
        CHECK_EQ(read_marker(f), int64_t(-1));

        f.stride = 0;
        CHECK_EQ(read_marker(f), int64_t(-1));
    }

    // Hostile Pong / VideoPacket timing / FrameSent values must not trigger UBSan.
    LatencyTracker lt;
    const auto now = Clock::now();
    lt.on_pong(now + std::chrono::seconds(5), now, 100);  // received < sent: ignored
    lt.on_pong(now, now + std::chrono::milliseconds(2), std::numeric_limits<uint64_t>::max());
    VideoPacket vp;
    vp.frame_id = 1;
    vp.timing.valid = true;
    vp.timing.submit_us = std::numeric_limits<uint64_t>::max();
    vp.timing.queue_us = std::numeric_limits<uint64_t>::max();
    vp.timing.encode_us = std::numeric_limits<uint64_t>::max();
    lt.on_video(vp, now);
    lt.on_frame_sent(FrameSentMsg{1, std::numeric_limits<uint64_t>::max(), std::numeric_limits<uint64_t>::max()});
    lt.on_decoded(1, now, now + std::chrono::milliseconds(1), 0);
    lt.on_presented(1, now + std::chrono::milliseconds(2));

    // Concurrent probing flag & tracking under TSan.
    std::atomic<bool> done{false};
    std::thread t1([&] {
        for (int i = 0; i < 2000; ++i) {
            lt.set_probing((i & 1) != 0);
            lt.on_pong(now, now + std::chrono::milliseconds(1), uint64_t(100000 + i));
        }
        done.store(true, std::memory_order_release);
    });
    std::thread t2([&] {
        uint64_t fid = 10;
        while (!done.load(std::memory_order_acquire)) {
            (void)lt.probing();
            VideoPacket p;
            p.frame_id = fid++;
            p.timing.valid = true;
            p.timing.submit_us = 100000;
            lt.on_video(p, now);
            lt.on_decoded(p.frame_id, now, now, 1);
            lt.on_presented(p.frame_id, now);
            (void)lt.take_window();
        }
    });
    t1.join();
    t2.join();
    CHECK(true);
}

void test_malicious_audio_server_format_mismatch() {
    check::phase("audio session: malicious server mismatched mic/playback formats and bogus Pong/Stats");
    auto [client_end, server_end] = MemoryPipe::make();
    brolink::lanes::Grant grant{1, *brolink::lanes::Token::generate()};

    // Malicious server thread: answers Joined, then AudioStarted with mismatched
    // mic_format (1 ch instead of viewer's 2 ch) and playback_format (1 ch instead of 2 ch),
    // then sends hostile Pong + AudioStats + malformed AudioDown.
    std::thread srv([s = std::move(server_end)]() mutable {
        wire::MessageSplitter sp;
        char buf[4096];
        bool got_join = false, got_start = false;
        while (!got_start) {
            size_t n = s->read(buf, sizeof buf);
            if (n == 0) return;
            sp.feed(buf, n);
            wire::MessageSplitter::Message m;
            while (sp.next(m)) {
                if (MsgType(m.type) == MsgType::Join && !got_join) {
                    got_join = true;
                    s->write(JoinedMsg{}.encode());
                } else if (MsgType(m.type) == MsgType::AudioStart && !got_start) {
                    got_start = true;
                    AudioStartedMsg reply;
                    reply.playback = true;
                    reply.playback_format = audio::Format{48000, 1, audio::SampleFormat::S16};
                    reply.mic = true;
                    reply.mic_format = audio::Format{48000, 1, audio::SampleFormat::S16};
                    reply.mic_node = "malicious-mic";
                    s->write(reply.encode());
                }
            }
        }
        // Hostile Pong (UINT64_MAX token & server_time_us) and AudioStats.
        s->write(PongMsg{std::numeric_limits<uint64_t>::max(), std::numeric_limits<uint64_t>::max()}.encode());
        s->write(PongMsg{0, std::numeric_limits<uint64_t>::max()}.encode());
        AudioStatsMsg sm;
        sm.mic_valid = true;
        sm.mic_capture_us = std::numeric_limits<uint64_t>::max();
        sm.mic_out_us = 1;
        sm.mic_buffer_us = std::numeric_limits<uint32_t>::max();
        s->write(sm.encode());
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        // Unaligned AudioDown PCM (1 byte for S16) closes the audio lane cleanly.
        s->write(AudioDataMsg::encode_message(MsgType::AudioDown, 1, 1000, std::string(1, '\x7f')));
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        s->shutdown();
    });

    auto backend = std::make_shared<audio::PacedBackend>();
    AudioSessionOptions opt;
    opt.backend = backend;
    opt.lane.mic = true;
    opt.lane.mic_format = audio::Format{48000, 2, audio::SampleFormat::S16};  // viewer asks for 2 ch
    opt.lane.playback = true;
    opt.lane.playback_format = audio::Format{48000, 2, audio::SampleFormat::S16};  // viewer asks for 2 ch
    opt.mic_generator = [](float* out, uint32_t frames) { std::memset(out, 0, size_t(frames) * 2 * sizeof(float)); };

    std::string err;
    auto session = AudioSession::start(std::move(client_end), grant, opt, &err);
    CHECK(session != nullptr);
    if (session) {
        const auto st = session->stats();
        // Both mismatched directions must have been disabled safely.
        CHECK(!st.mic);
        CHECK(!st.playback);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        (void)session->stats();
        session.reset();
    }
    srv.join();
}

void test_server_adversarial_churn_tsan() {
    check::phase("server: malformed clients, damage overflow, concurrent churn under TSan");
    const std::string sock = unique_socket("srv");
    ServerConfig cfg;
    cfg.socket_name = sock;
    cfg.codecs = {Codec::Raw};
    cfg.fps = 60;
    cfg.audio.enabled = false;
    std::string err;
    auto server = Server::create(cfg, &err);
    CHECK(server != nullptr);
    if (!server) return;

    server->set_text_handler([](TextRequest r) { r.reply(true, "ok", {}); });

    // Background frame feeder submitting extreme/overflowing damage rects (> 64 rects).
    std::atomic<bool> stop_feed{false};
    std::thread feeder([&] {
        std::vector<uint8_t> px(64 * 32 * 4, 0x55);
        for (int i = 0; !stop_feed.load(std::memory_order_acquire) && i < 200; ++i) {
            Frame f;
            f.width = 64;
            f.height = 32;
            f.cpu = px.data();
            f.damage_known = true;
            for (int r = 0; r < 40; ++r) {
                f.damage.push_back(brovideo::Rect{UINT32_MAX - 5, UINT32_MAX - 5, 20, 20});
            }
            server->submit(f, [] {});
            CursorState cur;
            cur.x = i;
            cur.y = -i;
            cur.shape = (i & 1) ? "default" : "text";
            server->set_cursor(cur);
            std::vector<InputEvent> evs;
            server->drain_input(evs);
            (void)server->stats();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });

    // Attacker thread sending malformed/truncated/oversized frames and disconnecting mid-frame.
    std::thread attacker([&] {
        const std::vector<std::string> payloads = {
            std::string("\xff\xff\xff\xff\x01\x01", 6),                                // oversized length
            std::string("\x01\x00\x00\x00\x00", 5),                                    // length < 2
            std::string("\x10\x00\x00\x00\x01\x01BRR", 9),                             // truncated mid-frame
            wire::make_message(uint16_t(MsgType::Input), "\x01\x01\x01"),              // before Hello
            wire::make_message(uint16_t(MsgType::Join), "garbage"),                    // malformed Join
            wire::make_message(uint16_t(MsgType::Hello), "XXXX\x01\x00\x06\x00\x00"),  // bad magic
        };
        for (const std::string& p : payloads) {
            if (auto s = connect_local(sock)) {
                s->write(p);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                s->shutdown();
            }
        }
    });

    // Legitimate clients rapidly connecting, sending input/pings/text, and disconnecting.
    std::thread churn([&] {
        for (int i = 0; i < 8; ++i) {
            ClientHandlers h;
            h.on_video = [](const VideoPacket&) {};
            std::string cerr;
            auto c = Client::connect(connect_local(sock, &cerr), std::move(h), &cerr);
            if (!c) continue;
            c->ping();
            c->send_input(InputEvent::key(30, true));
            c->send_input(InputEvent::motion(10.0f, 20.0f));
            c->request_keyframe();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            c->close();
        }
    });

    attacker.join();
    churn.join();
    stop_feed.store(true, std::memory_order_release);
    feeder.join();
    server.reset();
    CHECK(true);
}

void test_connect_target_validation() {
    check::phase("connect: hostile ssh/socket targets refused");
    std::string err;
    const std::vector<std::string> bad_socks = {"", ".", "..", "../escape", "a/b", std::string(65, 'a'),
                                                std::string("a\0b", 3)};
    for (const std::string& bad_sock : bad_socks) {
        ConnectTarget t;
        t.socket = bad_sock;
        CHECK(open_stream(t, &err) == nullptr);
    }
    const std::vector<std::string> bad_hosts = {"-oProxyCommand=evil", "host name", "host\nnewline",
                                                std::string("a\0b", 3)};
    for (const std::string& bad_host : bad_hosts) {
        ConnectTarget t;
        t.ssh_host = bad_host;
        CHECK(open_stream(t, &err) == nullptr);
    }
    {
        ConnectTarget t;
        t.ssh_host = "valid.example";
        t.ssh_command = "broremote proxy\nrm -rf /";
        t.command_given = true;
        CHECK(open_stream(t, &err) == nullptr);
    }
}

}  // namespace

int main() {
    check::watchdog(60);
    test_protocol_adversarial();
    test_audio_core_adversarial();
    test_latency_adversarial_and_tsan();
    test_malicious_audio_server_format_mismatch();
    test_server_adversarial_churn_tsan();
    test_connect_target_validation();
    return check::finish();
}
