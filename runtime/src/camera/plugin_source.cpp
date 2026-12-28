#include "camera/plugin_source.h"

#include "core/clock.h"
#include "core/log.h"
#include "platform/steamvr_client.h"

#include <algorithm>
#include <cstring>

namespace {
const babble::log::Logger LOG("source");
}

namespace babble {

namespace {

constexpr uint32_t kMaxSide = 4096;
constexpr size_t kPoolFrames = 12;   // Six frames of a camera with two views, as the USB source has for one view.
constexpr uint32_t kReadTimeoutMs = 200;

bool valid(const babble_image_v1 &i) {
    return i.data && i.width && i.height && i.width <= kMaxSide && i.height <= kMaxSide && i.stride >= i.width;
}

}

PluginSource::PluginSource(const nlohmann::json &cfg, SourceDeps deps)
    : name_(deps.name), cfg_(cfg), thread_spec_(thread_spec(deps.threads, cfg.value("thread", "face"), "bbl-face")),
      out_(deps.out), stats_(deps.stats), steamvr_(deps.steamvr),
      pause_when_absent_(cfg.value("pause_when_absent", true)), tracking_(cfg.value("tracking", true)),
      no_frames_ns_(uint64_t(std::max(0, cfg.value("no_frames_timeout_ms", 2000))) * 1000000ull),
      limiter_(cfg.value("process_fps", 0.0)) {
    const auto backoff = cfg.value("reopen_backoff_ms", nlohmann::json::object());
    const int min_ms = std::max(1, backoff.value("min", 1000));
    backoff_min_ns_ = uint64_t(min_ms) * 1000000ull;
    backoff_max_ns_ = uint64_t(std::max(min_ms, backoff.value("max", 10000))) * 1000000ull;

    stats_.add(name_ + ".fps", &frames_);
    stats_.add(name_ + ".process_fps", &processed_);
    stats_.add(name_ + ".restarts", &restarts_);
    stats_.add(name_ + ".pool_exhausted", &pool_exhausted_);
}

PluginSource::~PluginSource() {
    shutdown();
    if (instance_)
        api_->destroy(instance_);
    stats_.remove_prefix(name_ + ".");
}

bool PluginSource::init() {
    if (!cfg_.value("enabled", true))
        return true;   // A disabled source stays in the Disabled state and does not load its library.
    std::string error;
    set_plugin_error("source", name_, "");
    void *fn = library_.open(cfg_.value("library", ""), BABBLE_SOURCE_PLUGIN_ENTRY, &error);
    if (!fn) {
        set_plugin_error("source", name_, error);
        LOG.error("source %s: %s", name_.c_str(), error.c_str());
        return false;
    }
    api_ = reinterpret_cast<babble_source_plugin_v1_fn>(fn)();
    if (!api_ || api_->abi != BABBLE_SOURCE_ABI || !api_->create || !api_->open || !api_->read || !api_->close ||
        !api_->destroy) {
        LOG.error("source %s: %s is not an ABI %d source plugin", name_.c_str(), library_.path().c_str(),
                  BABBLE_SOURCE_ABI);
        set_plugin_error("source", name_, "Made for another version of Babble");
        return false;
    }
    state_dir_ = make_plugin_state_dir("source", name_);
    host_ = {BABBLE_SOURCE_ABI, this, host_log, host_state_dir, host_stopping, host_submit};
    if (!make_instance())
        return false;
    LOG.info("source %s: plugin %s %s loaded from %s", name_.c_str(), api_->name ? api_->name : "?",
             api_->version ? api_->version : "", library_.path().c_str());
    state_ = State::Waiting;
    return true;
}

bool PluginSource::make_instance() {
    set_thread_error("");
    const std::string config = cfg_.value("config", nlohmann::json::object()).dump();
    instance_ = api_->create(&host_, name_.c_str(), config.c_str());
    if (instance_) {
        last_error_.clear();
        set_plugin_error("source", name_, "");
        return true;
    }
    {
        std::lock_guard lock(error_mutex_);   // The last error line of the plugin.
        last_error_ = thread_error_.empty() ? "The camera part did not start" : thread_error_;
    }
    LOG.error("source %s: plugin %s refused its config", name_.c_str(), api_->name ? api_->name : "?");
    set_plugin_error("source", name_, last_error_);
    return false;
}

bool PluginSource::set_option(const std::string &key, const nlohmann::json &value) {
    if (key != "config" || !value.is_object() || state_ == State::Disabled)
        return false;
    cfg_["config"] = value;
    new_config_ = true;
    return true;
}

void PluginSource::apply_config() {
    new_config_ = false;
    if (instance_)
        api_->destroy(instance_);
    instance_ = nullptr;
    logged_waiting_ = false;
    backoff_ns_ = retry_at_ns_ = 0;
    if (!make_instance())
        state_ = State::Refused;
    else if (state_ != State::Paused)
        state_ = State::Waiting;
    LOG.info("%s: the plugin has its new settings", name_.c_str());
}

void PluginSource::set_process_fps(double fps) {
    limiter_.set_fps(fps);
    LOG.info("%s: process rate %.1f fps", name_.c_str(), fps);
}

void PluginSource::set_tracking(bool on) {
    if (on != tracking_)
        LOG.info("%s: tracking turned %s", name_.c_str(), on ? "on" : "off");
    tracking_ = on;
}

SourceActivity PluginSource::activity() const {
    switch (state_) {
    case State::Disabled: return SourceActivity::Off;
    case State::Waiting: return SourceActivity::Starting;
    case State::Running: return streaming() ? SourceActivity::Streaming : SourceActivity::Starting;
    case State::Refused:
    case State::Backoff: return SourceActivity::Fault;
    case State::Stopping:
    case State::Paused: return tracking_ ? SourceActivity::Paused : SourceActivity::Off;
    }
    return SourceActivity::Fault;
}

const char *PluginSource::state_name() const {
    switch (state_) {
    case State::Disabled: return "Disabled";
    case State::Waiting: return "Waiting";
    // Each search for a device that is not plugged in is a short run, which must not show as a state change.
    case State::Running: return streaming() ? "Streaming" : logged_waiting_ ? "Waiting" : "Starting";
    case State::Stopping: return "Stopping";
    case State::Backoff: return "Backoff";
    case State::Paused: return "Paused";
    case State::Refused: return "Refused";
    }
    return "?";
}

void PluginSource::begin() {
    stop_ = false;
    done_ = false;
    frames_in_run_ = 0;
    limiter_.reset();
    started_ns_ = mono_ns();
    state_ = State::Running;
    thread_ = start_thread(thread_spec_, [this] { run(); });
}

void PluginSource::run() {
    set_thread_error("");
    result_ = capture();
    pool_.reset();
    done_ = true;
}

PluginSource::Result PluginSource::capture() {
    const int opened = api_->open(instance_);
    if (opened <= 0)
        return stop_ ? Result::Stopped : opened == 0 ? Result::NotFound : Result::Failed;
    Result result = Result::Stopped;
    last_frame_ns_ = mono_ns();
    while (!stop_) {
        if (api_->read(instance_, kReadTimeoutMs) != 0) {
            result = Result::Failed;
            break;
        }
        if (no_frames_ns_ && mono_ns() - last_frame_ns_ > no_frames_ns_) {
            set_thread_error("no frames for " + std::to_string(no_frames_ns_ / 1000000) + " ms");
            result = Result::Failed;
            break;
        }
    }
    api_->close(instance_);
    return result;
}

void PluginSource::finish(uint64_t now) {
    thread_.join();
    if (state_ == State::Stopping || result_ == Result::Stopped) {
        LOG.info("%s: stopped", name_.c_str());
        state_ = State::Paused;
        return;
    }
    if (result_ == Result::NotFound) {   // Wait quietly for a device that is not plugged in.
        if (!logged_waiting_)
            LOG.info("%s: waiting for the device", name_.c_str());
        logged_waiting_ = true;
        last_error_ = "waiting for the device";
        backoff_ns_ = 0;
        retry_at_ns_ = now + 1000000000ull;
        state_ = State::Waiting;
        return;
    }
    {
        std::lock_guard lock(error_mutex_);
        last_error_ = thread_error_.empty() ? "the plugin could not read its device" : thread_error_;
    }
    logged_waiting_ = false;
    restarts_.add();
    // A stream that ran for some time starts again at the minimum delay. A stream that fails at once does not.
    const bool ran = frames_in_run_ > 0 && now - started_ns_ > backoff_max_ns_;
    backoff_ns_ = backoff_ns_ && !ran ? std::min(backoff_ns_ * 2, backoff_max_ns_) : backoff_min_ns_;
    retry_at_ns_ = now + backoff_ns_;
    state_ = State::Backoff;
    LOG.warn("%s: %s; trying again in %.1f s", name_.c_str(), last_error_.c_str(), double(backoff_ns_) / 1e9);
}

void PluginSource::tick(uint64_t now) {
    if (state_ == State::Disabled)
        return;
    if (thread_.joinable() && done_)
        finish(now);
    if (new_config_ && !thread_.joinable())
        apply_config();
    // Pause only if SteamVR reports that the headset is not worn.
    const bool absent = pause_when_absent_ && steamvr_ && steamvr_->worn() == Worn::No;
    const bool hold = !tracking_ || absent;
    switch (state_) {
    case State::Disabled:
    case State::Refused:            // Only a new config can help.
    case State::Stopping: return;   // The capture thread is still closing the device.
    case State::Running:
        if (hold || new_config_) {
            LOG.info("%s: stopping (%s)", name_.c_str(),
                     !tracking_ ? "tracking turned off" : absent ? "headset not worn" : "new settings");
            stop_ = true;
            state_ = State::Stopping;
        } else if (frames_in_run_ > 0) {
            last_error_.clear();
            logged_waiting_ = false;
        }
        return;
    case State::Paused:
        if (hold)
            return;
        LOG.info("%s: resuming", name_.c_str());
        logged_waiting_ = false;
        begin();
        return;
    case State::Waiting:
    case State::Backoff:
        if (hold)
            state_ = State::Paused;
        else if (now >= retry_at_ns_)
            begin();
        return;
    }
}

void PluginSource::shutdown() {
    stop_ = true;
    if (thread_.joinable())
        thread_.join();
    if (state_ != State::Disabled)
        state_ = State::Paused;
}

void PluginSource::set_thread_error(const std::string &text) {
    std::lock_guard lock(error_mutex_);
    thread_error_ = text;
}

FramePtr PluginSource::copy_view(const babble_image_v1 &img, FrameOrigin origin, uint64_t capture_ns, uint64_t now) {
    auto frame = pool_->acquire();
    if (!frame)
        return nullptr;
    auto *dst = const_cast<uint8_t *>(frame->data);
    for (uint32_t y = 0; y < img.height; y++)
        memcpy(dst + size_t(y) * img.width, img.data + size_t(y) * img.stride, img.width);
    frame->origin = origin;
    frame->fmt = PixelFormat::Gray8;
    frame->width = img.width;
    frame->height = img.height;
    frame->stride = img.width;
    frame->size = size_t(img.width) * img.height;
    frame->capture_ns = capture_ns;
    frame->arrival_ns = now;
    frame->seq = seq_;
    return frame;
}

void PluginSource::host_submit(void *ctx, const babble_image_v1 *left, const babble_image_v1 *right,
                               uint64_t capture_ns) {
    auto *self = static_cast<PluginSource *>(ctx);
    const bool stereo = right && right->data;
    if (!left || !valid(*left) || (stereo && !valid(*right))) {
        if (!self->warned_image_)
            LOG.warn("%s: the plugin gave a frame with a bad size or no pixels; ignoring such frames",
                     self->name_.c_str());
        self->warned_image_ = true;
        return;
    }
    const uint64_t now = mono_ns();
    self->last_frame_ns_ = now;
    self->frames_.tick();
    self->frames_in_run_++;
    self->seq_++;
    if (!capture_ns || capture_ns > now)
        capture_ns = now;
    // The frame tap gets all frames, but tracking gets only the frames that the limiter accepts.
    IFrameTap *tap = self->tap_.load(std::memory_order_relaxed);
    const bool want_tap = tap && tap->tap_wanted();
    const bool forward = self->limiter_.accept(now);
    if (!forward && !want_tap)
        return;
    const size_t bytes = std::max(size_t(left->width) * left->height, stereo ? size_t(right->width) * right->height : 0);
    if (!self->pool_ || self->pool_->buffer_bytes() < bytes)
        self->pool_ = FramePool::create_owned(kPoolFrames, bytes);   // Frames in use keep the old pool alive.
    StereoFrame sf;
    sf.left = self->copy_view(*left, FrameOrigin::Face, capture_ns, now);
    if (stereo)
        sf.right = self->copy_view(*right, FrameOrigin::FaceR, capture_ns, now);
    if (!sf.left || (stereo && !sf.right)) {
        self->pool_exhausted_.add();
        return;
    }
    sf.capture_ns = capture_ns;
    if (want_tap)
        tap->tap_frames(self->name_, sf);
    if (!forward)
        return;
    self->processed_.tick();
    self->out_.put(std::move(sf));
}

void PluginSource::host_log(void *ctx, int level, const char *message) {
    auto *self = static_cast<PluginSource *>(ctx);
    if (level == BABBLE_LOG_ERROR)
        self->set_thread_error(message ? message : "");
    log_plugin_line(self->name_, level, message);
}

const char *PluginSource::host_state_dir(void *ctx) { return static_cast<PluginSource *>(ctx)->state_dir_.c_str(); }

int PluginSource::host_stopping(void *ctx) { return static_cast<PluginSource *>(ctx)->stop_ ? 1 : 0; }

}
