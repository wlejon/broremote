// Server lifecycle and the host-facing API.
#include "server_impl.h"
#include "broremote/stream.h"

#include <algorithm>

namespace broremote {

std::unique_ptr<Server> Server::create(const ServerConfig& cfg, std::string* err) {
    auto impl = std::make_unique<Impl>();
    impl->text_hub->impl = impl.get();
    impl->cfg = cfg;
    if (impl->cfg.max_frames_in_flight == 0) impl->cfg.max_frames_in_flight = 1;
    if (impl->cfg.fps == 0) impl->cfg.fps = 60;
    const std::vector<Codec> available = brovideo::codecs(brovideo::Direction::Encode);
    for (Codec c : cfg.codecs) {
        const bool can = std::find(available.begin(), available.end(), c) != available.end();
        const bool dup = std::find(impl->server_codecs.begin(), impl->server_codecs.end(), c) !=
                         impl->server_codecs.end();
        if (can && !dup) impl->server_codecs.push_back(c);
    }
    if (impl->server_codecs.empty()) {
        if (err) {
            *err = "none of the configured codecs (";
            for (size_t i = 0; i < cfg.codecs.size(); ++i) *err += std::string(i ? ", " : "") + codec_name(cfg.codecs[i]);
            *err += ") can be encoded in this build or on this machine";
        }
        return nullptr;
    }
    impl->want_codec = impl->server_codecs.front();
    impl->want_kbps = impl->cfg.bitrate_kbps;

    impl->path = broremote::socket_path(cfg.socket_name, err);
    if (impl->path.empty()) return nullptr;
    impl->loop = brolink::EventLoop::create(*impl);
    if (!impl->loop) {
        if (err) *err = "failed to create event loop";
        return nullptr;
    }
    impl->waker.loop = impl->loop.get();
    std::string lerr;
    bool in_use = false;
    if (!impl->loop->listen(impl->path, lerr, in_use)) {
        if (err) *err = in_use ? "a server is already listening at " + impl->path : lerr;
        return nullptr;
    }

    Impl* p = impl.get();
    p->io_thread = std::thread([p] { p->io_loop(); });
    p->encode_thread = std::thread([p] { p->encode_loop(); });
    p->audio_thread = std::thread([p] { p->audio_loop(); });
    return std::unique_ptr<Server>(new Server(std::move(impl)));
}

Server::Server(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Server::~Server() {
    Impl& s = *impl_;
    // Text replies still to come (from the host's threads) are dropped from
    // here on, and the handler is never called again.
    {
        std::lock_guard<std::mutex> lk(s.text_hub->mu);
        s.text_hub->impl = nullptr;
    }
    set_text_handler({});
    {
        std::lock_guard<std::mutex> lk(s.m);
        s.stop = true;
    }
    s.encode_cv.notify_all();
    s.audio_stop.store(true);
    {
        std::lock_guard<std::mutex> lk(s.audio_wake_m);  // the audio thread is waiting, or will see the flag
    }
    s.audio_cv.notify_all();
    if (s.audio_thread.joinable()) s.audio_thread.join();
    s.waker.wake();
    // The encode thread finishes any encode in progress (releasing its frame)
    // and exits; the I/O thread says goodbye to the clients and closes them.
    if (s.encode_thread.joinable()) s.encode_thread.join();
    if (s.io_thread.joinable()) s.io_thread.join();
    std::optional<Pending> held;
    {
        std::lock_guard<std::mutex> lk(s.m);
        held.swap(s.pending);
    }
    if (held && held->release) held->release();
    // The I/O thread closed the listener (removing the endpoint) and every
    // connection; the loop goes once nothing else can reach it.
    s.waker.loop = nullptr;
    s.loop.reset();
}

namespace {

// More rects than this from merging replaced frames become their bounding
// box: the encoder merges them down to a handful of regions anyway.
constexpr size_t kMaxDamageRects = 64;

// `next` replaces `older` unencoded, so what the encoder sees change is
// both frames' damage.
void merge_damage(Frame& next, const Frame& older) {
    if (!next.damage_known) return;
    if (!older.damage_known) {
        next.damage_known = false;
        next.damage.clear();
        return;
    }
    next.damage.insert(next.damage.end(), older.damage.begin(), older.damage.end());
    if (next.damage.size() <= kMaxDamageRects) return;
    uint64_t x0 = UINT64_MAX, y0 = UINT64_MAX, x1 = 0, y1 = 0;
    for (const brovideo::Rect& r : next.damage) {
        if (r.width == 0 || r.height == 0) continue;
        x0 = std::min<uint64_t>(x0, r.x);
        y0 = std::min<uint64_t>(y0, r.y);
        x1 = std::max<uint64_t>(x1, uint64_t(r.x) + r.width);
        y1 = std::max<uint64_t>(y1, uint64_t(r.y) + r.height);
    }
    if (x0 >= x1 || y0 >= y1) {
        next.damage.clear();
        return;
    }
    const uint32_t bx = uint32_t(std::min<uint64_t>(x0, UINT32_MAX));
    const uint32_t by = uint32_t(std::min<uint64_t>(y0, UINT32_MAX));
    const uint32_t bw = uint32_t(std::min<uint64_t>(x1 - x0, UINT32_MAX));
    const uint32_t bh = uint32_t(std::min<uint64_t>(y1 - y0, UINT32_MAX));
    next.damage.assign(1, brovideo::Rect{bx, by, bw, bh});
}

}  // namespace

void Server::submit(const Frame& frame, std::function<void()> release) {
    Impl& s = *impl_;
    std::optional<Pending> old;
    bool now = false;
    {
        std::lock_guard<std::mutex> lk(s.m);
        ++s.stats.submitted;
        if (s.stop || s.attached.load() == 0) {
            ++s.stats.unwatched;
            s.damage_gap = true;
            now = true;
        } else {
            Pending p{frame, std::move(release), Clock::now()};
            if (s.pending) {
                ++s.stats.replaced;
                merge_damage(p.frame, s.pending->frame);
                old.swap(s.pending);
            }
            if (s.paused()) ++s.stats.window_waits;
            s.pending = std::move(p);
        }
    }
    if (now) {
        if (release) release();
        return;
    }
    s.encode_cv.notify_one();
    if (old && old->release) old->release();
}

void Server::drain_input(std::vector<InputEvent>& out) {
    Impl& s = *impl_;
    std::lock_guard<std::mutex> lk(s.input_m);
    out.insert(out.end(), s.input.begin(), s.input.end());
    s.input.clear();
}

void Server::set_cursor(const CursorState& cursor) {
    Impl& s = *impl_;
    {
        std::lock_guard<std::mutex> lk(s.m);
        if (s.cursor_set && s.cursor == cursor) return;
        s.cursor = cursor;
        s.cursor_set = true;
        s.queue_attached(std::make_shared<const std::string>(CursorMsg{cursor}.encode()));
    }
    s.waker.wake();
}

void Server::set_text_handler(std::function<void(TextRequest)> handler) {
    std::function<void(TextRequest)> old;
    {
        std::lock_guard<std::mutex> lk(impl_->text_m);
        old.swap(impl_->text_handler);
        impl_->text_handler = std::move(handler);
    }
    // `old` (and whatever it holds) goes here, outside text_m.
}

size_t Server::client_count() const { return impl_->attached.load(); }

size_t Server::text_session_count() const { return impl_->text_sessions.load(); }

bool Server::wants_frames() const { return impl_->attached.load() > 0; }

const std::string& Server::socket_path() const { return impl_->path; }

std::optional<Server::StreamInfo> Server::stream() const {
    std::lock_guard<std::mutex> lk(impl_->m);
    if (!impl_->stream) return std::nullopt;
    StreamInfo info;
    info.codec = impl_->stream->codec;
    info.width = impl_->stream->width;
    info.height = impl_->stream->height;
    info.bitrate_kbps = impl_->stream_kbps;
    return info;
}

Server::Stats Server::stats() const {
    Stats s;
    {
        std::lock_guard<std::mutex> lk(impl_->m);
        s = impl_->stats;
    }
    std::lock_guard<std::mutex> ilk(impl_->input_m);
    s.lane_inputs = impl_->lane_inputs;
    return s;
}

// ---- shared helpers -------------------------------------------------------------------

bool Server::Impl::paused() const {
    for (const auto& c : clients) {
        if (c->watching() && c->unacked.size() >= cfg.max_frames_in_flight) return true;
    }
    return false;
}

void Server::Impl::queue(ClientConn& c, SharedMessage msg) {
    if (c.dead || c.closing) return;
    c.out_bytes += msg->size();
    c.out.push_back(std::move(msg));
    if (c.out_bytes > kMaxQueuedOutput) c.dead = true;
}

void Server::Impl::queue_attached(const SharedMessage& msg) {
    for (auto& c : clients) {
        if (c->watching()) queue(*c, msg);
    }
}

}  // namespace broremote
