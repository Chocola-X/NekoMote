#include <nekomote/audio/device.hpp>

#include <poll.h>
#include <pulse/pulseaudio.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace nekomote::audio
{
namespace
{
constexpr std::size_t kCommands = 32;
constexpr int kUntilEvent = -1;
constexpr int kInitialClockRetryMs = 4;
constexpr int kConnectionCheckMs = 100;
constexpr std::uint32_t kRefillsPerSecond = 25;
void release(pa_operation* operation) noexcept
{
    if (operation)
        pa_operation_unref(operation);
}
} // namespace
struct Device::Impl
{
    std::shared_ptr<const model::AudioBank> clips;
    struct QueuedCommand
    {
        application::AudioCommand value;
        std::uint64_t epoch;
    };
    std::array<QueuedCommand, kCommands> commands{};
    std::atomic<std::uint64_t> epoch{0};
    std::atomic<bool> requested_pause{false};
    std::atomic<std::size_t> read{0}, write{0};
    std::atomic<bool> quitting{false};
    std::mutex retry_mutex;
    std::condition_variable retry_wakeup;
    std::atomic<DeviceState> state{DeviceState::Connecting};
    std::atomic<float> rms{0};
    std::atomic<float> volume{1.0f};
    std::atomic<int> error{0};
    std::thread worker;
    // Immutable endpoint after construction; the producer only calls wakeup.
    // Its RAII lifetime extends past worker join, including failed connections.
    std::unique_ptr<pa_mainloop, decltype(&pa_mainloop_free)> loop{nullptr, pa_mainloop_free};
    // Worker-owned, never accessed from the evaluation thread.
    pa_context* context{nullptr};
    pa_stream* stream{nullptr};
    const model::AudioClip* clip{nullptr};
    std::size_t sample_offset{0};
    bool paused{false}, stream_paused{false};
    bool connected_once{false};
    int wait_ms{kUntilEvent};
    explicit Impl(std::shared_ptr<const model::AudioBank> data) : clips(std::move(data))
    {
        if (!clips)
            throw std::invalid_argument("null decoded audio bank");
        for (const auto& value : *clips)
        {
            if (value.sample_rate < 8000 || value.sample_rate > 192000 || value.channels < 1 ||
                value.channels > 2 || value.samples.empty() ||
                value.samples.size() % value.channels != 0 ||
                value.rms.size() !=
                    (value.samples.size() / value.channels + model::kAudioRmsFrames - 1) /
                        model::kAudioRmsFrames ||
                std::any_of(value.samples.begin(), value.samples.end(),
                            [](float v) { return !std::isfinite(v) || v < -1 || v > 1; }) ||
                std::any_of(value.rms.begin(), value.rms.end(),
                            [](float v) { return !std::isfinite(v) || v < 0 || v > 1; }))
                throw std::invalid_argument("invalid decoded audio bank");
        }
        // Keep the wakeup endpoint alive from before publication until after join.
        loop.reset(pa_mainloop_new());
        if (!loop)
        {
            fail(PA_ERR_INTERNAL);
            return;
        }
        worker = std::thread([this] { run(); });
    }
    ~Impl()
    {
        {
            std::lock_guard lock(retry_mutex);
            quitting.store(true, std::memory_order_release);
        }
        retry_wakeup.notify_one();
        if (loop)
            pa_mainloop_wakeup(loop.get());
        if (worker.joinable())
            worker.join();
    }
    void fail(int code) noexcept
    {
        error.store(code == 0 ? PA_ERR_INTERNAL : code, std::memory_order_relaxed);
        rms.store(0, std::memory_order_relaxed);
        state.store(DeviceState::Failed, std::memory_order_release);
        epoch.fetch_add(1, std::memory_order_acq_rel);
    }
    void close_stream() noexcept
    {
        if (stream)
        {
            pa_stream_set_write_callback(stream, nullptr, nullptr);
            pa_stream_disconnect(stream);
            pa_stream_unref(stream);
            stream = nullptr;
        }
        clip = nullptr;
        sample_offset = 0;
        rms.store(0, std::memory_order_relaxed);
    }
    void write_pcm(std::size_t requested) noexcept
    {
        if (!stream || !clip || paused || sample_offset == clip->samples.size())
            return;
        const auto frame_bytes = clip->channels * sizeof(float);
        const auto count = std::min(requested / frame_bytes * clip->channels,
                                    clip->samples.size() - sample_offset);
        if (count == 0)
            return;
        const float vol = volume.load(std::memory_order_relaxed);
        // Write directly when volume is effectively 1.0 to avoid buffer copy.
        if (std::abs(vol - 1.0f) < 0.001f)
        {
            if (pa_stream_write(stream, clip->samples.data() + sample_offset, count * sizeof(float),
                                nullptr, 0, PA_SEEK_RELATIVE) < 0)
                fail(pa_context_errno(context));
            else
                sample_offset += count;
            return;
        }
        // Apply volume scaling using a fixed stack buffer.
        constexpr std::size_t kBufFloats = 4096;
        std::array<float, kBufFloats> buf;
        std::size_t written_total = 0;
        while (written_total < count)
        {
            const std::size_t batch = std::min(count - written_total, kBufFloats);
            for (std::size_t i = 0; i < batch; ++i)
                buf[i] = clip->samples[sample_offset + written_total + i] * vol;
            if (pa_stream_write(stream, buf.data(), batch * sizeof(float), nullptr, 0,
                                PA_SEEK_RELATIVE) < 0)
            {
                fail(pa_context_errno(context));
                return;
            }
            written_total += batch;
        }
        sample_offset += count;
    }
    static void requested(pa_stream*, std::size_t bytes, void* userdata) noexcept
    {
        static_cast<Impl*>(userdata)->write_pcm(bytes);
    }
    void command(application::AudioCommand value) noexcept
    {
        using application::AudioCommandKind;
        if (value.kind == AudioCommandKind::Stop)
        {
            close_stream();
            state.store(DeviceState::Ready, std::memory_order_release);
        }
        else if (value.kind == AudioCommandKind::Play)
        {
            close_stream();
            clip = &(*clips)[value.clip.value - 1];
            const pa_sample_spec spec{PA_SAMPLE_FLOAT32NE, clip->sample_rate,
                                      static_cast<std::uint8_t>(clip->channels)};
            stream = pa_stream_new(context, "NekoMote voice", &spec, nullptr);
            if (!stream)
            {
                fail(pa_context_errno(context));
                return;
            }
            pa_stream_set_write_callback(stream, requested, this);
            // Keep the 200 ms target and 400 ms limit. Asking for at least
            // 40 ms of PCM per refill avoids waking for every lip-sync bin
            // on high-rate streams. Small clips can still end on a partial bin.
            const auto frame_bytes = clip->channels * sizeof(float);
            const auto length = static_cast<std::uint32_t>(clip->sample_rate * frame_bytes / 5);
            const auto minimum_frames =
                std::max(model::kAudioRmsFrames, clip->sample_rate / kRefillsPerSecond);
            const pa_buffer_attr attr{length * 2, length, 0,
                                      static_cast<std::uint32_t>(minimum_frames * frame_bytes), 0};
            const auto flags = static_cast<pa_stream_flags_t>(
                PA_STREAM_AUTO_TIMING_UPDATE | PA_STREAM_INTERPOLATE_TIMING |
                PA_STREAM_ADJUST_LATENCY | (paused ? PA_STREAM_START_CORKED : PA_STREAM_NOFLAGS));
            if (pa_stream_connect_playback(stream, nullptr, &attr, flags, nullptr, nullptr) < 0)
                fail(pa_context_errno(context));
            else
            {
                stream_paused = paused;
                state.store(paused ? DeviceState::Paused : DeviceState::Playing,
                            std::memory_order_release);
            }
        }
        else
        {
            paused = value.kind == AudioCommandKind::Pause;
            if (stream && pa_stream_get_state(stream) == PA_STREAM_READY)
            {
                const auto operation =
                    pa_stream_cork(stream, paused ? 1 : 0, operation_result, this);
                if (!operation)
                    fail(pa_context_errno(context));
                release(operation);
                stream_paused = paused;
            }
            if (state.load(std::memory_order_relaxed) == DeviceState::Failed)
                return;
            rms.store(0, std::memory_order_relaxed);
            state.store(stream ? (paused ? DeviceState::Paused : DeviceState::Playing)
                               : DeviceState::Ready,
                        std::memory_order_release);
        }
    }
    static void operation_result(pa_stream* stream, int success, void* userdata) noexcept
    {
        auto& self = *static_cast<Impl*>(userdata);
        if (stream == self.stream && !success)
            self.fail(pa_context_errno(self.context));
    }
    // Delay until the next lip-sync sample, in ms. The server and commands may
    // wake the loop earlier. A stopped or paused stream needs no timer.
    int observe() noexcept
    {
        if (!stream || !clip)
            return kUntilEvent;
        const auto stream_state = pa_stream_get_state(stream);
        if (stream_state == PA_STREAM_FAILED || stream_state == PA_STREAM_TERMINATED)
        {
            fail(pa_context_errno(context));
            return kUntilEvent;
        }
        if (stream_state != PA_STREAM_READY)
            return kUntilEvent;
        // Pause commands can arrive while a stream is still connecting.
        if (stream_paused != paused)
        {
            const auto operation = pa_stream_cork(stream, paused ? 1 : 0, operation_result, this);
            if (!operation)
                fail(pa_context_errno(context));
            release(operation);
            stream_paused = paused;
        }
        if (paused)
            return kUntilEvent;
        const auto writable = pa_stream_writable_size(stream);
        if (writable != static_cast<std::size_t>(-1))
            write_pcm(writable);
        if (state.load(std::memory_order_relaxed) == DeviceState::Failed)
            return kUntilEvent;
        pa_usec_t usec = 0;
        if (pa_stream_get_time(stream, &usec) != 0)
            return kInitialClockRetryMs;
        const auto frame =
            static_cast<std::uint64_t>(static_cast<double>(usec) * clip->sample_rate / 1000000);
        if (frame >= clip->samples.size() / clip->channels)
        {
            close_stream();
            state.store(DeviceState::Ready, std::memory_order_release);
            return kUntilEvent;
        }
        const auto bin = static_cast<std::size_t>(frame / model::kAudioRmsFrames);
        rms.store(clip->rms[bin], std::memory_order_relaxed);
        const auto next =
            std::min((bin + 1) * model::kAudioRmsFrames, clip->samples.size() / clip->channels);
        const auto remaining = static_cast<std::uint64_t>(next) - frame;
        return static_cast<int>((remaining * 1000 + clip->sample_rate - 1) / clip->sample_rate);
    }
    static int wait_for_io(pollfd* fds, unsigned long count, int timeout_ms,
                           void* userdata) noexcept
    {
        auto& self = *static_cast<Impl*>(userdata);
        // The mainloop drains old wakeups while preparing the poll set.
        // Recheck work here. A subsequent submit will wake poll itself.
        if (self.quitting.load(std::memory_order_acquire) ||
            (self.connected_once && self.read.load(std::memory_order_relaxed) !=
                                        self.write.load(std::memory_order_acquire)))
            timeout_ms = 0;
        else if (self.wait_ms >= 0 && (timeout_ms < 0 || self.wait_ms < timeout_ms))
            timeout_ms = self.wait_ms;
        return ::poll(fds, count, timeout_ms);
    }
    void run_connection() noexcept
    {
        context = pa_context_new(pa_mainloop_get_api(loop.get()), "NekoMote");
        if (!context || pa_context_connect(context, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0)
            fail(context ? pa_context_errno(context) : PA_ERR_INTERNAL);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        wait_ms = 0;
        while (!quitting.load(std::memory_order_acquire) &&
               state.load(std::memory_order_acquire) != DeviceState::Failed)
        {
            if (pa_mainloop_iterate(loop.get(), 1, nullptr) < 0)
            {
                fail(PA_ERR_INTERNAL);
                break;
            }
            if (state.load(std::memory_order_acquire) == DeviceState::Failed)
                break;
            const auto connection = pa_context_get_state(context);
            if (connection == PA_CONTEXT_FAILED || connection == PA_CONTEXT_TERMINATED)
            {
                fail(pa_context_errno(context));
                break;
            }
            if (connection == PA_CONTEXT_READY)
            {
                if (state.load(std::memory_order_relaxed) == DeviceState::Connecting)
                {
                    connected_once = true;
                    std::fputs("[audio] connected\n", stderr);
                    paused = requested_pause.load(std::memory_order_acquire);
                    error.store(0, std::memory_order_relaxed);
                    state.store(DeviceState::Ready, std::memory_order_release);
                }
                auto position = read.load(std::memory_order_relaxed);
                const auto end = write.load(std::memory_order_acquire);
                while (position != end)
                {
                    const auto queued = commands[position % kCommands];
                    if (queued.epoch == epoch.load(std::memory_order_acquire))
                        command(queued.value);
                    ++position;
                    read.store(position, std::memory_order_release);
                    if (state.load(std::memory_order_relaxed) == DeviceState::Failed)
                        break;
                }
                const bool desired_pause = requested_pause.load(std::memory_order_acquire);
                if (state.load(std::memory_order_acquire) != DeviceState::Failed &&
                    paused != desired_pause)
                    command({desired_pause ? application::AudioCommandKind::Pause
                                           : application::AudioCommandKind::Resume,
                             {}});
                if (state.load(std::memory_order_acquire) != DeviceState::Failed)
                    wait_ms = observe();
            }
            else if (std::chrono::steady_clock::now() > deadline)
                fail(PA_ERR_TIMEOUT);
            if (state.load(std::memory_order_relaxed) == DeviceState::Connecting)
                wait_ms = kConnectionCheckMs;
        }
        close_stream();
        if (context)
        {
            pa_context_disconnect(context);
            pa_context_unref(context);
            context = nullptr;
        }
    }
    void run() noexcept
    {
        // poll(2) units are milliseconds, including on older libpulse.
        pa_mainloop_set_poll_func(loop.get(), wait_for_io, this);
        unsigned delay = 1;
        bool reported_unavailable = false;
        while (!quitting.load(std::memory_order_acquire))
        {
            connected_once = false;
            state.store(DeviceState::Connecting, std::memory_order_release);
            run_connection();
            if (connected_once)
                delay = 1;
            if (state.load(std::memory_order_relaxed) == DeviceState::Failed &&
                (connected_once || !reported_unavailable))
            {
                std::fprintf(stderr, "[audio] %s (Pulse error %d)\n",
                             connected_once ? "disconnected" : "unavailable",
                             error.load(std::memory_order_relaxed));
                reported_unavailable = true;
            }
            if (quitting.load(std::memory_order_acquire))
                break;
            // After disconnect, Pulse may retain immediate housekeeping events.
            // Use an interruptible timer instead of dispatching that loop during
            // backoff. This mutex is never acquired by submit/snapshot/set_volume.
            std::unique_lock lock(retry_mutex);
            retry_wakeup.wait_for(lock, std::chrono::seconds(delay),
                                  [this] { return quitting.load(std::memory_order_acquire); });
            delay = std::min(delay * 2, 30u);
        }
    }
};
Device::Device(std::shared_ptr<const model::AudioBank> clips)
    : impl_(std::make_unique<Impl>(std::move(clips)))
{
}
Device::~Device() = default;
bool Device::submit(application::AudioCommand command) noexcept
{
    const auto kind = command.kind;
    if (kind != application::AudioCommandKind::Play &&
        kind != application::AudioCommandKind::Stop &&
        kind != application::AudioCommandKind::Pause &&
        kind != application::AudioCommandKind::Resume)
        return false;
    if (kind == application::AudioCommandKind::Play &&
        (!command.clip.valid() || command.clip.value > impl_->clips->size()))
        return false;
    if (kind == application::AudioCommandKind::Pause ||
        kind == application::AudioCommandKind::Resume)
        impl_->requested_pause.store(kind == application::AudioCommandKind::Pause,
                                     std::memory_order_release);
    const auto epoch = impl_->epoch.load(std::memory_order_acquire);
    const auto state = impl_->state.load(std::memory_order_acquire);
    if (!impl_->loop || state == DeviceState::Failed || state == DeviceState::Connecting)
        return kind == application::AudioCommandKind::Pause ||
               kind == application::AudioCommandKind::Resume;
    const auto position = impl_->write.load(std::memory_order_relaxed);
    if (position - impl_->read.load(std::memory_order_acquire) == kCommands)
        return false;
    impl_->commands[position % kCommands] = {command, epoch};
    impl_->write.store(position + 1, std::memory_order_release);
    pa_mainloop_wakeup(impl_->loop.get());
    return true;
}
Snapshot Device::snapshot() const noexcept
{
    const auto state = impl_->state.load(std::memory_order_acquire);
    return {state, state == DeviceState::Playing ? impl_->rms.load(std::memory_order_relaxed) : 0,
            impl_->error.load(std::memory_order_relaxed)};
}
void Device::set_volume(float v) noexcept
{
    impl_->volume.store(std::clamp(v, 0.0f, 1.0f), std::memory_order_relaxed);
}
} // namespace nekomote::audio
